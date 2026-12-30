#include "dashboard.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "bsp/esp-bsp.h"
#include "esp_app_desc.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_rmaker_core.h"
#include "esp_rmaker_mqtt.h"
#include "esp_rmaker_ota.h"
#include "esp_rmaker_on_network_chal_resp.h"
#include "esp_rmaker_standard_types.h"
#include "esp_rmaker_time_sync.h"
#include "esp_timer.h"
#include "esp_attr.h"
#include "esp_system.h"
#include "location.h"
#include "widgets.h"
#include "voice/voice.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

static esp_rmaker_param_t *brightness, *city, *ticker[2], *indoor;
#ifdef CONFIG_VOICE_ENABLED
static esp_rmaker_param_t *volume;
#endif
static atomic_bool started, failed;
static atomic_int ota_event;
static atomic_uint last_command_sec;
static bool pairing;
#ifdef CONFIG_ESP_RMAKER_ON_NETWORK_CHAL_RESP_ENABLE
static atomic_bool cancel_pair;
static int64_t error_until;
#endif
static atomic_int selection[2] = {0, 1};
static QueueHandle_t searches;
static lv_obj_t *status, *wifi_status, *remote_status, *pair_button, *code, *ble;
// Only a software restart from the Cloud tab may enter the one-shot pairing boot.
static RTC_NOINIT_ATTR uint32_t ble_request;
#define BLE_REQUEST 0x424c4533U

bool dashboard_ble_requested(void)
{
    bool requested = esp_reset_reason() == ESP_RST_SW && ble_request == BLE_REQUEST;
    ble_request = 0;
    return requested;
}

#ifdef CONFIG_ESP_RMAKER_ENABLE_PROV_LOCAL_CTRL
static void request_ble(lv_event_t *event)
{
    if (!started || pairing) return;
    ble_request = BLE_REQUEST;
    esp_restart();
}
#endif
static const char *symbols[] = {"^NDX", "^NSEI", "^GSPC", "^DJI", "MSFT", "AAPL", "NVDA"};
enum { SYMBOL_COUNT = sizeof(symbols) / sizeof(symbols[0]) };
static market_t options[SYMBOL_COUNT];

const market_t *dashboard_market(int slot)
{
    if (!started) return &markets[slot];
    return &options[selection[slot]];
}

#ifdef CONFIG_ESP_RMAKER_ON_NETWORK_CHAL_RESP_ENABLE
static void pair_worker(void *arg)
{
    char pop[17];
    snprintf(pop, sizeof(pop), "%08lx%08lx", (unsigned long)esp_random(), (unsigned long)esp_random());
    esp_rmaker_on_network_chal_resp_config_t cfg = ESP_RMAKER_ON_NETWORK_CHAL_RESP_DEFAULT_CONFIG();
    cfg.port = 8080;
    cfg.pop = pop;
    bool ok = esp_rmaker_on_network_chal_resp_start(&cfg) == ESP_OK;
    bsp_display_lock(0);
    if (ok) lv_label_set_text_fmt(code, "Proof of possession:\n%s", pop);
    else {
        lv_label_set_text(code, "Pairing unavailable");
        error_until = esp_timer_get_time() + 5000000;
    }
    bsp_display_unlock();
    if (ok) {
        for (int i = 0; i < 180 && !cancel_pair && esp_rmaker_is_mqtt_connected() &&
             esp_rmaker_on_network_chal_resp_is_running(); ++i)
            vTaskDelay(pdMS_TO_TICKS(1000));
        if (esp_rmaker_on_network_chal_resp_is_running()) esp_rmaker_on_network_chal_resp_stop();
    }
    bsp_display_lock(0);
    if (ok) lv_label_set_text(code, "");
    pairing = false;
    lv_label_set_text(lv_obj_get_child(pair_button, 0), "On Network");
    bsp_display_unlock();
    vTaskDelete(NULL);
}

static void toggle_pair(lv_event_t *event)
{
    if (pairing) {
        cancel_pair = true;
        return;
    }
    if (!started || !esp_rmaker_is_mqtt_connected()) return;
    cancel_pair = false;
    pairing = true;
    error_until = 0;
    lv_obj_set_hidden(remote_status, true);
    lv_label_set_text(code, "Starting pairing...");
    if (xTaskCreate(pair_worker, "pair", 6144, NULL, 4, NULL) == pdPASS)
        lv_label_set_text(lv_obj_get_child(pair_button, 0), "Stop pairing");
    else {
        pairing = false;
        lv_label_set_text(code, "Not enough memory");
        error_until = esp_timer_get_time() + 5000000;
    }
}

#endif

static void on_ota(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    ota_event = id;
}

static const char *update_status(void)
{
    switch (atomic_load(&ota_event)) {
    case RMAKER_OTA_EVENT_STARTING:
    case RMAKER_OTA_EVENT_IN_PROGRESS: return "Updating";
    case RMAKER_OTA_EVENT_SUCCESSFUL: return "Updated";
    case RMAKER_OTA_EVENT_FAILED: return "Update failed";
    case RMAKER_OTA_EVENT_REJECTED: return "Update rejected";
    case RMAKER_OTA_EVENT_DELAYED: return "Update delayed";
    case RMAKER_OTA_EVENT_REQ_FOR_REBOOT: return "Restart needed";
    default: return NULL;
    }
}

static void refresh_cloud(lv_timer_t *timer)
{
    bool wifi = widget_has_ip();
    bool ready = started;
    bool connected = wifi && ready && esp_rmaker_is_mqtt_connected();
    const char *state = failed ? "RainMaker unavailable" :
                        !wifi ? "RainMaker offline" :
                        !widget_online() ? "Waiting for clock" :
                        !ready ? "Starting RainMaker" :
                        connected ? "RainMaker online" : "RainMaker connecting";
    if (strcmp(state, lv_label_get_text(status))) {
        lv_label_set_text(status, state);
        lv_obj_set_style_text_color(status, lv_color_hex(connected ? 0x2ED47A : 0xFFBF69), 0);
        ESP_LOGI("dashboard", "%s", state);
    }
    const char *update = update_status();
    char link[64];
    snprintf(link, sizeof(link), "%s%s%s | FW %.16s", wifi ? "Wi-Fi on" : "Wi-Fi off",
             update ? " | " : "", update ? update : "", esp_app_get_description()->version);
    if (strcmp(link, lv_label_get_text(wifi_status))) lv_label_set_text(wifi_status, link);
    int event = ota_event;
    bool updating = event == RMAKER_OTA_EVENT_STARTING || event == RMAKER_OTA_EVENT_IN_PROGRESS;
    lv_obj_set_state(pair_button, LV_STATE_DISABLED, (!connected || updating) && !pairing);
    if (ble) lv_obj_set_state(ble, LV_STATE_DISABLED, !ready || pairing || updating);
#ifdef CONFIG_ESP_RMAKER_ON_NETWORK_CHAL_RESP_ENABLE
    if (error_until && esp_timer_get_time() >= error_until) {
        lv_label_set_text(code, "");
        error_until = 0;
    }
#endif
    lv_obj_set_hidden(remote_status, pairing || lv_label_get_text(code)[0]);
    if (pairing) return;

    // Challenge-response mapping is cloud-side. Only an incoming cloud write proves remote control.
    unsigned last = last_command_sec;
    char text[80];
    if (last) {
        unsigned minutes = ((unsigned)(esp_timer_get_time() / 1000000) - last) / 60;
        if (minutes) snprintf(text, sizeof(text), "Last cloud command\n%u min ago", minutes);
        else strlcpy(text, "Cloud command received\nJust now", sizeof(text));
    } else {
        strlcpy(text, connected ? "Check remote control:\nAdjust brightness in Home" :
                                 "No cloud commands\nsince startup", sizeof(text));
    }
    if (strcmp(text, lv_label_get_text(remote_status))) lv_label_set_text(remote_status, text);
}

void dashboard_create(lv_obj_t *page)
{
    status = lv_label_create(page);
    lv_obj_set_style_text_font(status, &lv_font_montserrat_20, 0);
    lv_label_set_text(status, "RainMaker: waiting");
    lv_obj_align(status, LV_ALIGN_TOP_MID, 0, 4);
    wifi_status = lv_label_create(page);
    lv_obj_set_style_text_font(wifi_status, &lv_font_montserrat_12, 0);
    lv_obj_set_width(wifi_status, lv_pct(100));
    lv_obj_set_style_text_align(wifi_status, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(wifi_status, LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
    lv_obj_align(wifi_status, LV_ALIGN_TOP_MID, 0, 31);
    remote_status = lv_label_create(page);
    lv_obj_set_style_text_align(remote_status, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(remote_status, &lv_font_montserrat_18, 0);
    lv_obj_align(remote_status, LV_ALIGN_TOP_MID, 0, 56);
    lv_obj_t *hint = lv_label_create(page);
#ifdef CONFIG_ESP_RMAKER_ON_NETWORK_CHAL_RESP_ENABLE
    lv_label_set_text(hint, "Pair for 3 min. BLE restarts the device.");
    lv_obj_set_style_text_font(hint, &lv_font_montserrat_12, 0);
#else
    lv_label_set_text(hint, "Registration only - no pairing");
#endif
    lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, 110);
    code = lv_label_create(page);
    lv_obj_set_style_text_align(code, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(code, &lv_font_montserrat_18, 0);
    lv_label_set_text(code, "");
    lv_obj_align(code, LV_ALIGN_TOP_MID, 0, 56);
    pair_button = lv_button_create(page);
    lv_obj_align(pair_button, LV_ALIGN_TOP_MID, -72, 134);
    lv_label_set_text(lv_label_create(pair_button), "On Network");
#ifdef CONFIG_ESP_RMAKER_ENABLE_PROV_LOCAL_CTRL
    ble = lv_button_create(page);
    lv_obj_align(ble, LV_ALIGN_TOP_MID, 77, 134);
    lv_label_set_text(lv_label_create(ble), "Pair BLE");
    lv_obj_add_event_cb(ble, request_ble, LV_EVENT_CLICKED, NULL);
#endif
#ifdef CONFIG_ESP_RMAKER_ON_NETWORK_CHAL_RESP_ENABLE
    lv_obj_add_event_cb(pair_button, toggle_pair, LV_EVENT_CLICKED, NULL);
#else
    lv_obj_set_hidden(pair_button, true);
#endif
    refresh_cloud(NULL);
    lv_timer_create(refresh_cloud, 1000, NULL);
}

static esp_err_t write_setting(const esp_rmaker_device_t *dev, const esp_rmaker_param_t *param,
                               esp_rmaker_param_val_t value, void *data, esp_rmaker_write_ctx_t *ctx)
{
    if (ctx && ctx->src == ESP_RMAKER_REQ_SRC_CLOUD)
        last_command_sec = (unsigned)(esp_timer_get_time() / 1000000);
    if (param == city && value.type == RMAKER_VAL_TYPE_STRING && value.val.s) {
        char query[CITY_QUERY_BYTES] = {0};
        size_t n = strlcpy(query, value.val.s, sizeof(query));
        if (n < 2 || n >= sizeof(query)) return ESP_ERR_INVALID_ARG;
        return xQueueOverwrite(searches, query) == pdPASS ? ESP_OK : ESP_FAIL;
    }
    if (param == ticker[0] || param == ticker[1]) {
        if (value.type != RMAKER_VAL_TYPE_STRING || !value.val.s) return ESP_ERR_INVALID_ARG;
        size_t i = 0;
        while (i < SYMBOL_COUNT && strcmp(symbols[i], value.val.s)) ++i;
        if (i == SYMBOL_COUNT) return ESP_ERR_INVALID_ARG;
        selection[param == ticker[1]] = i;
    } else {
        if (value.type != RMAKER_VAL_TYPE_INTEGER || value.val.i < 0 || value.val.i > 100)
            return ESP_ERR_INVALID_ARG;
#ifdef CONFIG_VOICE_ENABLED
        if (param == volume) {
            if (!esp_rmaker_is_local_only() && !voice_volume(value.val.i)) return ESP_FAIL;
        } else
#endif
        {
            if (param != brightness || value.val.i < 5) return ESP_ERR_INVALID_ARG;
            if (bsp_display_brightness_set(value.val.i) != ESP_OK) return ESP_FAIL;
        }
    }
    if (ctx && ctx->src == ESP_RMAKER_REQ_SRC_INIT) return ESP_OK;
    return esp_rmaker_param_update_and_report(param, value);
}

static esp_rmaker_param_t *slider(const char *name, const char *type, int initial, int min)
{
    esp_rmaker_param_t *p = esp_rmaker_param_create(name, type, esp_rmaker_int(initial),
        PROP_FLAG_READ | PROP_FLAG_WRITE | PROP_FLAG_PERSIST);
    if (!p || esp_rmaker_param_add_bounds(p, esp_rmaker_int(min), esp_rmaker_int(100), esp_rmaker_int(1)) != ESP_OK ||
        esp_rmaker_param_add_ui_type(p, ESP_RMAKER_UI_SLIDER) != ESP_OK) return NULL;
    return p;
}

static bool start_node(bool local)
{
    searches = xQueueCreate(1, CITY_QUERY_BYTES);
    esp_rmaker_config_t cfg = {.enable_time_sync = false, .local_only = local};
    esp_rmaker_node_t *node = esp_rmaker_node_init(&cfg, "BOX-3", "Dashboard");
    if (!node || !searches) return false;
    esp_rmaker_device_t *dev = esp_rmaker_device_create("Dashboard", ESP_RMAKER_DEVICE_OTHER, NULL);
    if (!dev || esp_rmaker_device_add_cb(dev, write_setting, NULL) != ESP_OK) return false;
    brightness = slider("Brightness", ESP_RMAKER_PARAM_BRIGHTNESS, 100, 5);
    if (!brightness || esp_rmaker_device_add_param(dev, brightness) != ESP_OK ||
        esp_rmaker_device_assign_primary_param(dev, brightness) != ESP_OK) return false;
#ifdef CONFIG_VOICE_ENABLED
    volume = slider("Volume", "box.volume", CONFIG_VOICE_VOLUME, 0);
    if (!volume || esp_rmaker_device_add_param(dev, volume) != ESP_OK) return false;
#endif
    location_t loc;
    city = esp_rmaker_param_create("City", "box.city", esp_rmaker_str(location_read(&loc) ? loc.name : ""),
                                  PROP_FLAG_READ | PROP_FLAG_WRITE);
    indoor = esp_rmaker_param_create("Indoor", "box.indoor", esp_rmaker_str("No reading"), PROP_FLAG_READ);
    if (!city || !indoor || esp_rmaker_param_add_ui_type(city, ESP_RMAKER_UI_TEXT) != ESP_OK ||
        esp_rmaker_device_add_param(dev, city) != ESP_OK || esp_rmaker_device_add_param(dev, indoor) != ESP_OK)
        return false;
    for (int i = 0; i < SYMBOL_COUNT; ++i) {
        options[i] = markets[i == 1];
        options[i].symbol = symbols[i];
        options[i].encoded_symbol = i == 2 ? "%5EGSPC" : i == 3 ? "%5EDJI" :
                                    i < 2 ? markets[i].encoded_symbol : symbols[i];
    }
    for (int i = 0; i < 2; ++i) {
        ticker[i] = esp_rmaker_param_create(i ? "Lower" : "Upper", i ? "box.lower" : "box.upper",
            esp_rmaker_str(symbols[i]), PROP_FLAG_READ | PROP_FLAG_WRITE | PROP_FLAG_PERSIST);
        if (!ticker[i] || esp_rmaker_param_add_valid_str_list(ticker[i], symbols, SYMBOL_COUNT) != ESP_OK ||
            esp_rmaker_param_add_ui_type(ticker[i], ESP_RMAKER_UI_DROPDOWN) != ESP_OK ||
            esp_rmaker_device_add_param(dev, ticker[i]) != ESP_OK) return false;
    }
    if (esp_rmaker_node_add_device(node, dev) != ESP_OK) return false;
    char *zone = esp_rmaker_time_get_timezone_posix();
    if (zone) {
        setenv("TZ", zone, 1);
        tzset();
        free(zone);
    } else {
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_rmaker_time_set_timezone("Asia/Kolkata"));
    }
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_rmaker_timezone_service_enable());
    if (!local) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_event_handler_register(RMAKER_OTA_EVENT, ESP_EVENT_ANY_ID, on_ota, NULL));
        if (esp_rmaker_ota_enable(NULL, OTA_USING_TOPICS) != ESP_OK) {
            ESP_LOGE("dashboard", "RainMaker OTA initialization failed");
            ota_event = RMAKER_OTA_EVENT_FAILED;
        }
    }
    return esp_rmaker_start() == ESP_OK;
}

bool dashboard_start_local(void)
{
    return start_node(true);
}

void dashboard_start(void)
{
    if (start_node(false)) {
        started = true;
        return;
    }
    ESP_LOGE("dashboard", "RainMaker initialization failed");
    failed = true;
}

void dashboard_poll(void)
{
    if (!started) return;
    static int64_t next_health;
    bool connected = esp_rmaker_is_mqtt_connected();
    if (esp_timer_get_time() >= next_health) {
        ESP_LOGI("dashboard", "MQTT %s, internal free=%u, largest=%u", connected ? "connected" : "offline",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        next_health = esp_timer_get_time() + 60000000;
    }
#ifndef CONFIG_ESP_RMAKER_ON_NETWORK_CHAL_RESP_ENABLE
    static bool registered;
    if (!registered && connected) {
        registered = true;
        bsp_display_lock(0);
        lv_label_set_text(code, "Install the dashboard app");
        bsp_display_unlock();
    }
#endif
    static uint32_t seen;
    char query[CITY_QUERY_BYTES];
    bool requested = xQueueReceive(searches, query, 0) == pdTRUE;
    if (requested) {
        city_match_t matches[CITY_MATCHES];
        if (location_search(query, matches) > 0) ESP_ERROR_CHECK_WITHOUT_ABORT(location_save(&matches[0].location));
    }
    uint32_t revision = location_revision();
    if (requested || revision != seen) {
        location_t loc;
        esp_rmaker_param_update_and_report(city, esp_rmaker_str(location_read(&loc) ? loc.name : ""));
        seen = revision;
    }
}

void dashboard_indoor(float temperature, float humidity)
{
    static int64_t next;
    if (!started || !esp_rmaker_is_mqtt_connected() || esp_timer_get_time() < next) return;
    char reading[40];
    snprintf(reading, sizeof(reading), "%.1f C, %.0f%% RH", temperature, humidity);
    if (esp_rmaker_param_update_and_report(indoor, esp_rmaker_str(reading)) == ESP_OK)
        next = esp_timer_get_time() + 60000000;
}
