#include "weather.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bsp/esp-bsp.h"
#include "aht30.h"
#include "cJSON.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "location.h"
#include "widgets.h"

static lv_obj_t *page, *place, *temperature, *details, *source, *setup, *overlay, *indoor;
static TaskHandle_t setup_task;
static bool closing;

static const char *condition(int code)
{
    switch (code) {
    case 0: return "Clear";
    case 1: return "Mostly clear";
    case 2: return "Partly cloudy";
    case 3: return "Overcast";
    case 45: case 48: return "Fog";
    case 51: case 53: case 55: case 56: case 57: return "Drizzle";
    case 61: case 63: case 65: case 66: case 67: return "Rain";
    case 71: case 73: case 75: case 77: case 85: case 86: return "Snow";
    case 80: case 81: case 82: return "Showers";
    case 95: case 96: case 99: return "Thunderstorm";
    default: return "Current weather";
    }
}

static bool forecast(const location_t *loc, char *summary, size_t size, char *info, size_t len)
{
    char url[256];
    snprintf(url, sizeof(url), "https://api.open-meteo.com/v1/forecast?latitude=%.6f&longitude=%.6f"
             "&current=temperature_2m,relative_humidity_2m,weather_code,wind_speed_10m",
             loc->lat_e6 / 1e6, loc->lon_e6 / 1e6);
    char *body = widget_fetch(url);
    if (!body) return false;
    cJSON *root = cJSON_ParseWithOpts(body, NULL, true);
    free(body);
    const cJSON *now = cJSON_GetObjectItemCaseSensitive(root, "current");
    double temp = cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(now, "temperature_2m"));
    double rh = cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(now, "relative_humidity_2m"));
    double wind = cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(now, "wind_speed_10m"));
    double code = cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(now, "weather_code"));
    bool ok = temp >= -100 && temp <= 80 && rh >= 0 && rh <= 100 && wind >= 0 && wind <= 600 &&
              code >= 0 && code <= 99 && code == floor(code);
    if (ok) {
        snprintf(summary, size, "%.1f C", temp);
        snprintf(info, len, "%s\nHumidity %.0f%%   Wind %.0f km/h", condition((int)code), rh, wind);
    }
    cJSON_Delete(root);
    return ok;
}

static void update_indoor(void)
{
    // The BSP initializes the dock on the other I2C controller, not the touch bus.
    static aht30_handle_t sensor;
    i2c_master_bus_handle_t dock;
    char text[64] = "Indoor: sensor dock not detected";
    if (!sensor && i2c_master_get_bus_handle(1 - BSP_I2C_NUM, &dock) == ESP_OK &&
        i2c_master_probe(dock, AHT30_I2C_ADDRESS, 50) == ESP_OK &&
        aht30_create(dock, AHT30_I2C_ADDRESS, &sensor) == ESP_OK) {
        ESP_LOGI("weather", "AHT30 sensor dock detected");
    }
    if (sensor) {
        float temp, humidity;
        if (aht30_get_temperature_humidity_value(sensor, &temp, &humidity) == ESP_OK &&
            temp >= -50 && temp <= 150 && humidity >= 0 && humidity <= 100) {
            snprintf(text, sizeof(text), "Indoor: %.1f C    Humidity %.0f%%", temp, humidity);
        } else {
            aht30_delete(sensor);
            sensor = NULL;
            strlcpy(text, "Indoor: sensor unavailable", sizeof(text));
        }
    }
    bsp_display_lock(0);
    if (strcmp(text, lv_label_get_text(indoor))) lv_label_set_text(indoor, text);
    bsp_display_unlock();
}

static void weather_worker(void *arg)
{
    uint32_t seen = UINT32_MAX;
    int64_t next = 0, next_indoor = 0;
    location_t loc;
    bool saved = false, fresh = false;
    for (;;) {
        if (esp_timer_get_time() >= next_indoor) {
            update_indoor();
            next_indoor = esp_timer_get_time() + 10000000;
        }
        uint32_t revision = location_revision();
        if (revision != seen) {
            seen = revision;
            saved = location_read(&loc);
            fresh = false;
            next = 0;
            bsp_display_lock(0);
            lv_label_set_text(place, saved && loc.name[0] ? loc.name : "Local weather");
            lv_label_set_text(temperature, "");
            lv_label_set_text(details, saved ? "Waiting for network" : "Set your location with your phone");
            lv_label_set_text(source, "Open-Meteo");
            bsp_display_unlock();
        }
        if (saved && widget_online() && esp_timer_get_time() >= next) {
            char summary[32], info[96];
            bool ok = forecast(&loc, summary, sizeof(summary), info, sizeof(info));
            next = esp_timer_get_time() + (ok ? 600 : 60) * INT64_C(1000000);
            if (revision != location_revision()) continue;
            bsp_display_lock(0);
            if (ok) {
                lv_label_set_text(temperature, summary);
                lv_label_set_text(details, info);
                lv_label_set_text(source, "Open-Meteo");
                fresh = true;
            } else if (fresh) {
                lv_label_set_text(source, "Open-Meteo - stale");
            } else {
                lv_label_set_text(details, "Weather unavailable - retrying");
            }
            bsp_display_unlock();
        } else if (fresh && !widget_online()) {
            bsp_display_lock(0);
            lv_label_set_text(source, "Open-Meteo - offline");
            bsp_display_unlock();
            next = 0;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

static lv_obj_t *label(lv_obj_t *parent, int y, const char *text, const lv_font_t *font)
{
    lv_obj_t *obj = lv_label_create(parent);
    lv_obj_set_style_text_font(obj, font, 0);
    lv_obj_set_style_text_align(obj, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(obj, text);
    lv_obj_align(obj, LV_ALIGN_TOP_MID, 0, y);
    return obj;
}

static void cancel_setup(lv_event_t *event)
{
    closing = true;
}

static void setup_worker(void *arg)
{
    char url[128];
    uint32_t start = location_revision();
    esp_err_t result = location_setup(url, sizeof(url));
    bool ready = result == ESP_OK;
    bsp_display_lock(0);
    if (ready && !lv_obj_has_flag(page, LV_OBJ_FLAG_HIDDEN)) {
        overlay = lv_obj_create(page);
        lv_obj_set_size(overlay, 320, 192);
        lv_obj_set_style_pad_all(overlay, 0, 0);
        lv_obj_set_style_bg_color(overlay, lv_color_white(), 0);
        lv_obj_set_style_text_color(overlay, lv_color_black(), 0);
        lv_obj_t *qr = lv_qrcode_create(overlay);
        lv_qrcode_set_size(qr, 148);
        lv_qrcode_update(qr, url, strlen(url));
        lv_obj_align(qr, LV_ALIGN_LEFT_MID, 12, 0);
        lv_obj_t *help = label(overlay, 0, "Scan on the\nsame Wi-Fi\n\nTap to close", LV_FONT_DEFAULT);
        lv_obj_align(help, LV_ALIGN_RIGHT_MID, -20, 0);
        lv_obj_remove_flag(qr, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(overlay, cancel_setup, LV_EVENT_CLICKED, NULL);
    } else if (!ready) {
        lv_label_set_text(source, result == ESP_ERR_WIFI_NOT_CONNECT ? "Waiting for a Wi-Fi address" :
                          result == ESP_ERR_NO_MEM || result == ESP_ERR_HTTPD_TASK ?
                          "Not enough memory for setup" : "Cannot start local setup server");
    }
    bsp_display_unlock();
    for (int i = 0; ready && i < 1500; ++i) {
        vTaskDelay(pdMS_TO_TICKS(200));
        bsp_display_lock(0);
        bool stop = !overlay || closing || lv_obj_has_flag(page, LV_OBJ_FLAG_HIDDEN);
        bsp_display_unlock();
        if (stop || location_revision() != start || !widget_has_ip()) break;
    }
    if (ready) location_stop();
    bsp_display_lock(0);
    if (overlay) lv_obj_delete(overlay);
    overlay = NULL;
    setup_task = NULL;
    bsp_display_unlock();
    vTaskDelete(NULL);
}

static void open_setup(lv_event_t *event)
{
    if (setup_task) return;
    closing = false;
    if (xTaskCreate(setup_worker, "weather_setup", 5120, NULL, 4, &setup_task) != pdPASS)
        lv_label_set_text(source, "Cannot start setup");
}

void weather_create(lv_obj_t *parent)
{
    page = parent;
    place = label(page, 4, "Local weather", &lv_font_montserrat_20);
    lv_obj_set_width(place, 306);
    lv_label_set_long_mode(place, LV_LABEL_LONG_DOT);
    temperature = label(page, 27, "", &lv_font_montserrat_28);
    lv_obj_set_style_text_color(temperature, lv_color_hex(0x62DBFF), 0);
    details = label(page, 63, "", LV_FONT_DEFAULT);
    source = label(page, 101, "Open-Meteo", &lv_font_montserrat_12);
    indoor = label(page, 124, "Indoor: checking sensor dock", LV_FONT_DEFAULT);
    lv_obj_set_style_text_color(indoor, lv_color_hex(0x62DBFF), 0);
    setup = lv_button_create(page);
    lv_obj_set_size(setup, 176, 36);
    lv_obj_align(setup, LV_ALIGN_BOTTOM_MID, 0, -4);
    lv_obj_center(label(setup, 0, "Set location  " LV_SYMBOL_SETTINGS, LV_FONT_DEFAULT));
    lv_obj_add_event_cb(setup, open_setup, LV_EVENT_CLICKED, NULL);
}

void weather_start(void)
{
    if (xTaskCreate(weather_worker, "weather", 9216, NULL, 4, NULL) != pdPASS) {
        bsp_display_lock(0);
        lv_label_set_text(details, "Cannot start weather");
        bsp_display_unlock();
    }
}
