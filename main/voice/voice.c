#include "voice.h"
#ifdef CONFIG_VOICE_ENABLED
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "internal.h"
#include "bsp/esp-box-3.h"
#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_vad.h"
#include "esp_afe_sr_models.h"
#include "esp_wn_models.h"
#include "model_path.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"

voice_io_t voice_io;
static portMUX_TYPE status_lock = portMUX_INITIALIZER_UNLOCKED;
static voice_status_t link_status;
static int64_t code_expires;
static esp_codec_dev_handle_t input, output;
static const esp_wn_iface_t *wake;
static model_iface_data_t *detector;
static int16_t *window;
static int window_size, used;
static const esp_afe_sr_iface_t *afe;
static esp_afe_sr_data_t *frontend;
static int16_t *feed_buffer;
static int feed_samples;
static atomic_bool reference_present;
enum { PRE_ROLL = 16, FOLLOWUP_SECONDS = 10 };
static pcm_frame_t *history;
static atomic_uint capture_end_ms, interrupt_ms;

void voice_link_status(const char *text)
{
    portENTER_CRITICAL(&status_lock);
    strlcpy(link_status.text, text, sizeof(link_status.text));
    link_status.user_code[0] = 0;
    portEXIT_CRITICAL(&status_lock);
}

void voice_signin_code(const char *code, int64_t expires)
{
    portENTER_CRITICAL(&status_lock);
    strlcpy(link_status.text, "Tap for Google sign-in", sizeof(link_status.text));
    strlcpy(link_status.user_code, code, sizeof(link_status.user_code));
    code_expires = expires;
    portEXIT_CRITICAL(&status_lock);
}

void voice_status(voice_status_t *out)
{
    portENTER_CRITICAL(&status_lock);
    *out = link_status;
    int64_t expires = code_expires;
    portEXIT_CRITICAL(&status_lock);
    if (out->user_code[0] && esp_timer_get_time() >= expires) {
        out->user_code[0] = 0;
        strlcpy(out->text, "Sign-in code expired", sizeof(out->text));
    }
    if (!voice_io.paired) return;
    if (voice_io.active) strlcpy(out->text, voice_io.finished ? "Sending..." : "Listening...", sizeof(out->text));
    else if (voice_io.buffering) strlcpy(out->text, "Buffering...", sizeof(out->text));
    else if (voice_io.speaking) strlcpy(out->text, "Speaking", sizeof(out->text));
    else if (voice_io.answering) strlcpy(out->text, "Thinking...", sizeof(out->text));
    else if (voice_io.followup_seconds)
        snprintf(out->text, sizeof(out->text), "Listening for follow-up (%ds)", (int)voice_io.followup_seconds);
}

bool voice_volume(int percent)
{
    return output && percent >= 0 && percent <= 100 && esp_codec_dev_set_out_vol(output, percent) == ESP_OK;
}

static bool open_recognition(void)
{
    srmodel_list_t *models = esp_srmodel_init("model");
    char *name = models ? esp_srmodel_filter(models, ESP_WN_PREFIX, "hiesp") : NULL;
    wake = name ? esp_wn_handle_from_name(name) : NULL;
    detector = wake ? wake->create(name, DET_MODE_95) : NULL;
    if (!detector || wake->get_samp_rate(detector) != 16000 ||
        wake->get_channel_num(detector) != 1) return false;
    window_size = wake->get_samp_chunksize(detector);
    if (window_size <= 0) return false;
    window = heap_caps_aligned_alloc(16, window_size * sizeof(*window), MALLOC_CAP_8BIT);
    return window != NULL;
}

static bool detect_word(const int16_t *samples)
{
    for (int i = 0; i < 320; ++i) {
        window[used++] = samples[i];
        if (used != window_size) continue;
        used = 0;
        if (wake->detect(detector, window) > 0) return true;
    }
    return false;
}

static bool init_conversation(void)
{
    history = heap_caps_calloc(PRE_ROLL, sizeof(pcm_frame_t), MALLOC_CAP_SPIRAM);
    if (!history) return false;
    afe_config_t *cfg = afe_config_init("MR", NULL, AFE_TYPE_FD, AFE_MODE_LOW_COST);
    if (!cfg) return false;
    cfg->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;
    cfg->wakenet_init = false; // Keep the existing Hi ESP detector idle during conversation.
    cfg->aec_init = true;
    cfg->aec_mode = AEC_MODE_FD_LOW_COST;
    cfg->aec_nlp_level = AEC_NLP_LEVEL_VERYAGGR;
    cfg->ns_init = cfg->agc_init = false;
    cfg->vad_init = true;
    cfg->vad_mode = VAD_MODE_2;
    cfg->vad_min_speech_ms = 96;
    cfg->vad_min_noise_ms = 96;
    cfg->vad_delay_ms = 0;
    cfg->vad_mute_playback = false;
    afe = esp_afe_handle_from_config(cfg);
    frontend = afe ? afe->create_from_config(cfg) : NULL;
    afe_config_free(cfg);
    if (!frontend || afe->get_feed_channel_num(frontend) != 2 || afe->get_samp_rate(frontend) != 16000)
        return false;
    feed_samples = afe->get_feed_chunksize(frontend);
    if (feed_samples <= 0 || feed_samples % 2) return false;
    feed_buffer = heap_caps_aligned_alloc(16, 2 * feed_samples * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    ESP_LOGI("voice", "AFE MR feed=%d fetch=%d", feed_samples, afe->get_fetch_chunksize(frontend));
    return feed_buffer != NULL;
}

static void feed_audio(void *unused)
{
    int16_t pair[2 * PCM_SAMPLES];
    int filled = 0, recent = 0;
    while (true) {
        if (esp_codec_dev_read(input, pair, sizeof(pair)) != ESP_OK) {
            filled = recent = 0;
            reference_present = false;
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        // Resample both slots with the same phase, preserving interleaved MR order.
        int peak = 0;
        for (int i = 0; i < 2 * PCM_SAMPLES; i += 6) {
            for (int ch = 0; ch < 2; ++ch) {
                const int16_t *s = pair + i + ch;
                feed_buffer[filled + ch] = (2 * s[0] + s[2]) / 3;
                feed_buffer[filled + 2 + ch] = (s[2] + 2 * s[4]) / 3;
            }
            if (abs(pair[i + 1]) > peak) peak = abs(pair[i + 1]);
            filled += 4;
            if (filled == 2 * feed_samples) {
                afe->feed(frontend, feed_buffer);
                filled = 0;
            }
        }
        if (!voice_io.speaking) recent = 0;
        else if (peak >= 128) recent = 10;
        else if (recent) --recent;
        reference_present = recent > 0;
    }
}

static bool read_clean_frame(int16_t *local, bool *speech)
{
    static afe_fetch_result_t *result;
    static int offset;
    int copied = 0, voiced = 0;
    while (copied < 320) {
        if (!result) {
            result = afe->fetch(frontend);
            offset = 0;
            if (!result || result->ret_value == ESP_FAIL || !result->data || result->data_size < 2) {
                result = NULL;
                return false;
            }
        }
        int left = result->data_size / sizeof(int16_t) - offset;
        int take = left < 320 - copied ? left : 320 - copied;
        memcpy(local + copied, result->data + offset, take * sizeof(int16_t));
        if (result->vad_state == VAD_SPEECH) voiced += take;
        copied += take;
        offset += take;
        if (take == left) result = NULL;
    }
    *speech = voiced >= 160;
    return true;
}

static void speaker(void *unused)
{
    enum { START_MS = 320, REFILL_MS = 640 };
    pcm_frame_t block;
    while (true) {
        size_t bytes = xStreamBufferReceive(voice_io.playback, block, sizeof(block), pdMS_TO_TICKS(60));
        if (voice_io.active || voice_io.interrupt) {
            voice_io.speaking = voice_io.buffering = false;
            if (interrupt_ms) {
                unsigned start = atomic_exchange(&interrupt_ms, 0);
                ESP_LOGI("voice", "Interrupt detection to playback discard: %u ms",
                         (unsigned)(esp_timer_get_time() / 1000) - start);
            }
            continue;
        }
        if (!bytes) {
            if (voice_io.speaking && voice_io.answering) {
                ESP_LOGW("voice", "Playback underrun; refilling");
                voice_io.buffering = true;
            }
            if (!voice_io.answering) voice_io.buffering = false;
            voice_io.speaking = false;
            continue;
        }
        if (!voice_io.speaking) {
            // Absorb bursty delivery in the existing PSRAM stream. Drain short completed replies immediately.
            int target_ms = voice_io.buffering ? REFILL_MS : START_MS;
            size_t target = sizeof(block) * target_ms / FRAME_MS;
            int64_t until = esp_timer_get_time() + target_ms * 1000;
            voice_io.buffering = true;
            while (voice_io.answering && !voice_io.active && !voice_io.interrupt &&
                   bytes + xStreamBufferBytesAvailable(voice_io.playback) < target &&
                   esp_timer_get_time() < until) {
                vTaskDelay(pdMS_TO_TICKS(10));
            }
            voice_io.buffering = false;
            if (voice_io.active || voice_io.interrupt) continue;
            voice_io.speaking = true;
        }
        if (esp_codec_dev_write(output, block, bytes) != ESP_OK) {
            ESP_LOGW("voice", "Speaker write failed");
        } else if (capture_end_ms && !voice_io.active) {
            unsigned end = atomic_exchange(&capture_end_ms, 0);
            if (end) ESP_LOGI("voice", "Capture end to first speaker write: %u ms, internal free=%u",
                              (unsigned)(esp_timer_get_time() / 1000) - end,
                              (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        }
    }
}

static void upsample(const int16_t *local, pcm_frame_t frame)
{
    for (int i = 0, j = 0; i < 320; i += 2) {
        frame[j++] = local[i];
        frame[j++] = (local[i] + local[i + 1]) / 2;
        frame[j++] = local[i + 1];
    }
}

static void microphone(void *unused)
{
    int16_t local[320];
    bool held = false, manual = false, recording = false;
    int frames = 0, quiet = 0, voiced = 0, cooldown = 0;
    int64_t stop_at = 0;
    int64_t follow_until = 0, echo_until = 0, speech_after = 0;
    int buffered = 0, next = 0, speech_run = 0;
    bool heard_reply = false;
    while (true) {
        bool speech;
        if (!read_clean_frame(local, &speech)) {
            if (recording) voice_io.finished = true;
            recording = heard_reply = false;
            follow_until = 0;
            voice_io.followup_seconds = 0;
            ESP_LOGW("voice", "AFE capture stalled");
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        bool down = !gpio_get_level(GPIO_NUM_0);
        bool pressed = down && !held;
        held = down;
        int64_t now = esp_timer_get_time();
        bool playing = voice_io.speaking || voice_io.buffering || xStreamBufferBytesAvailable(voice_io.playback);
        bool busy = playing || voice_io.answering;
        if (playing) echo_until = now + 240000;
        if (!voice_io.ready) {
            heard_reply = false;
            follow_until = 0;
            voice_io.followup_seconds = 0;
        }
        if (!recording && (voice_io.active || !voice_io.paired)) continue;
        if (!recording) {
            if (voice_io.speaking && !heard_reply && voice_io.ready && history) {
                heard_reply = true;
                follow_until = 0;
                speech_after = now + 400000;
                buffered = speech_run = 0;
            }
            if (heard_reply && !busy && now >= echo_until) {
                heard_reply = false;
                follow_until = now + FOLLOWUP_SECONDS * INT64_C(1000000);
                buffered = speech_run = cooldown = 0;
                ESP_LOGI("voice", "Follow-up window open");
            }
            bool follow = !busy && now < follow_until;
            voice_io.followup_seconds = follow ? (int)((follow_until - now + 999999) / 1000000) : 0;
            bool barge = heard_reply && voice_io.speaking && now >= speech_after && voice_io.ready;
            bool automatic = !pressed && (follow || barge);
            if (automatic) {
                upsample(local, history[next]);
                next = (next + 1) % PRE_ROLL;
                if (buffered < PRE_ROLL) ++buffered;
                speech_run = speech && (!barge || reference_present) ? speech_run + 1 : 0;
                if (speech_run < (barge ? 5 : 2)) continue;
            } else if (!pressed) {
                if (busy || now < echo_until) continue;
                if (cooldown) {
                    --cooldown;
                    continue;
                }
                if (!detect_word(local)) continue;
            }
            // WakeNet9 Hi ESP faults in model_clean; discard only our partial input window.
            used = 0;
            manual = pressed;
            recording = true;
            frames = quiet = voiced = 0;
            if (automatic) {
                for (int i = 0; i < buffered; ++i)
                    memcpy(voice_io.frames[i], history[(next + PRE_ROLL - buffered + i) % PRE_ROLL], sizeof(pcm_frame_t));
                frames = buffered;
                voiced = 5;
            }
            heard_reply = false;
            follow_until = 0;
            voice_io.followup_seconds = 0;
            stop_at = now + 12000000;
            voice_io.count = frames;
            voice_io.finished = false;
            capture_end_ms = 0;
            interrupt_ms = playing && (pressed || barge) ? (unsigned)(now / 1000) : 0;
            voice_io.interrupt = pressed || barge;
            voice_io.active = true;
            ESP_LOGI("voice", "Capture started by %s", manual ? "BOOT" : barge ? "barge-in" :
                     follow ? "follow-up" : "WakeNet");
            continue;
        }

        if (pressed) manual = true;
        if (!manual) {
            if (speech) {
                ++voiced;
                quiet = 0;
            } else {
                ++quiet;
            }
        }
        if (!manual || down) {
            upsample(local, voice_io.frames[frames++]);
            if ((manual && frames >= 7) || voiced >= 5) voice_io.count = frames;
        }
        bool end = manual ? !down : (voiced >= 5 ? quiet >= 400 / FRAME_MS : frames >= 175);
        if (end || frames >= MAX_FRAMES || esp_timer_get_time() >= stop_at) {
            recording = false;
            cooldown = 10;
            capture_end_ms = (unsigned)(esp_timer_get_time() / 1000);
            voice_io.finished = true;
        }
    }
}

void voice_start(void)
{
    const char *base = CONFIG_VOICE_RELAY_URL;
    if (strncmp(base, "https://", 8) || !base[8] || strlen(base) > 180 ||
        base[strlen(base) - 1] == '/') {
        voice_link_status("Set HTTPS voice relay");
        return;
    }
    voice_link_status("Starting voice...");
    if (!open_recognition()) {
        voice_link_status("Check Hi ESP model");
        return;
    }
    gpio_config_t key = {.mode = GPIO_MODE_INPUT, .pin_bit_mask = 1ULL << GPIO_NUM_0,
                         .pull_up_en = GPIO_PULLUP_ENABLE};
    if (gpio_config(&key) != ESP_OK || !voice_open_audio(&input, &output)) {
        voice_link_status("Voice hardware error");
        return;
    }
    if (!init_conversation()) {
        voice_link_status("Voice AFE unavailable");
        return;
    }
    static StaticStreamBuffer_t control;
    voice_io.frames = heap_caps_malloc(MAX_FRAMES * sizeof(pcm_frame_t), MALLOC_CAP_SPIRAM);
    size_t capacity = 2 * 1024 * 1024;
    uint8_t *storage = NULL;
    while (voice_io.frames && capacity >= 256 * 1024) {
        storage = heap_caps_malloc(capacity + 1, MALLOC_CAP_SPIRAM);
        if (storage) break;
        capacity /= 2;
    }
    if (!storage) {
        free(voice_io.frames);
        voice_io.frames = NULL;
        voice_link_status("Voice: audio buffer unavailable");
        ESP_LOGE("voice", "Largest PSRAM block: %u", (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
        return;
    }
    voice_io.playback = xStreamBufferCreateStatic(capacity + 1, 1, storage, &control);
    // Audio workers never write flash. Keep the relay stack internal for NVS commits.
    TaskHandle_t out_task = NULL, in_task = NULL, feed_task = NULL;
    const uint32_t caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    if (xTaskCreatePinnedToCoreWithCaps(speaker, "voice_out", 4608, NULL, 11, &out_task, 1, caps) != pdPASS ||
        xTaskCreatePinnedToCoreWithCaps(feed_audio, "voice_feed", 8192, NULL, 13, &feed_task, 1, caps) != pdPASS ||
        xTaskCreatePinnedToCoreWithCaps(microphone, "voice_in", 16384, NULL, 12, &in_task, 1, caps) != pdPASS ||
        xTaskCreatePinnedToCore(voice_relay, "voice_link", 12288, NULL, 6, NULL, 0) != pdPASS) {
        const char *error = !out_task ? "Speaker task failed" : !feed_task ? "AFE feed task failed" :
                            !in_task ? "Mic task failed" : "Relay task failed";
        voice_link_status(error);
        ESP_LOGE("voice", "%s, largest internal block: %u", error,
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        return;
    }
    ESP_LOGI("voice", "Audio tasks started, playback=%u, internal free=%u", (unsigned)capacity,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
}
#endif
