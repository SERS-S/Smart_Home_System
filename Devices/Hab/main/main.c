#include <stdio.h>
#include <stdbool.h>
#include <time.h>
#include <math.h>
#include <string.h>

#include "esp_log.h"
#include "esp_err.h"
#include "esp_timer.h"
#include "esp_sntp.h"
#include "nvs_flash.h"

#include "esp_adc/adc_oneshot.h"
#include "esp_websocket_client.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"

#include "driver/gpio.h"

#include "cJSON.h"

#include "wifi_manager.h"
#include "mqtt_manager.h"
#include "button.h"
#include "control.h"
#include "time_sync.h"
#include "publish_connection.h"
#include "info.h"
#include "epaper_display.h"
#include "epaper_ui.h"
#include "mic_sensor.h"

// ---------- Configuration ----------

#define MQTT_TOPIC_FEEDBACK      "hab/home/feedback"
#define MQTT_TOPIC_INFO          "hab/home/info"
#define MQTT_TOPIC_SIGNAL        "hab/home/signal"

#define MQTT_TOPIC_DATA_LIGHT    "hab/home/data/light"
#define MQTT_TOPIC_DATA_TEMP     "hab/home/data/temperature"
#define MQTT_TOPIC_DATA_WEATHER  "api/home/weather"

#define MIC_WS_URI               "ws://188.225.75.15:9001"
#define MIC_PCM_SAMPLE_RATE_HZ   16000
#define MIC_PCM_CHUNK_SAMPLES    800   // 50 мс = 1600 байт (лимит сервера <= 3200 байт)
#define MIC_TASK_STACK_SIZE      4096
#define MIC_TASK_PRIORITY        5

#define MIC_RAW_CAPTURE_SAMPLES  720   // ~49 мс при ~14.7 кГц
#define MIC_PCM_MAX_SAMPLES      1600  // до 3200 байт (лимит сервера)

#define DEVICE_ID                "hab_01"
#define VERSION                  "0.1"

#define PUBLISH_PERIOD_MS        120000
#define N_PROBS                  30
#define SENSOR_PERIOD_MS         ((PUBLISH_PERIOD_MS) / (N_PROBS))

#define ESP_DISCONNECT           0x2001

#define LED_BUILTIN              2

// Пины Waveshare E-Paper (VSPI: MOSI=23, SCLK=18; пины 32 и 33 не трогаем)
#define EPD_PIN_MOSI             23
#define EPD_PIN_SCLK             18
#define EPD_PIN_CS               5
#define EPD_PIN_DC               17
#define EPD_PIN_RST              16
#define EPD_PIN_BUSY             4
#define EPD_PIN_PWR              25

#define GPIO_MIC                 GPIO_NUM_34

#define EPAPER_REFRESH_PERIOD_MS 180000 // Рекомендуемый минимум Waveshare — не чаще раза в 180 с
#define EPAPER_TASK_STACK_SIZE   8192
#define EPAPER_TASK_PRIORITY     4

#define BUTTON_POLL_PERIOD_MS    10

#define MAX_ADC_VALUE            4095
#define VOLT_PER_ADC_COUNT       (3.0f / MAX_ADC_VALUE)


// ---------- State ----------

typedef struct {
    size_t count;
    int16_t samples[MIC_PCM_MAX_SAMPLES];
} mic_pcm_chunk_t;

static mic_pcm_chunk_t s_mic_pool[2];
static QueueHandle_t s_mic_queue = NULL;
static TaskHandle_t s_mic_capture_task_handle = NULL;
static volatile bool s_ws_connected = false;

typedef enum {
    SCREEN_DASHBOARD = 0,
    SCREEN_WEATHER_FULL = 1,
} epaper_screen_t;

static const char *TAG = "hab";

extern adc_oneshot_unit_handle_t adc_handle;

static SemaphoreHandle_t epaper_mutex = NULL;
static SemaphoreHandle_t mic_mutex = NULL;
static SemaphoreHandle_t adc_mutex = NULL;

static TaskHandle_t s_epaper_task_handle = NULL;
static TaskHandle_t s_mic_task_handle = NULL;

static dashboard_state_t s_dash = {
    .dirty = true,
};

static weather_full_state_t s_weather_full = {
    .valid = false,
};

static volatile bool s_hub_online = true;
static epaper_screen_t s_current_screen = SCREEN_DASHBOARD;
static bool s_weather_full_dirty = false;
static bool s_force_redraw = false;

static volatile bool s_mic_enabled = false;


// ---------- Helpers ----------

static void extract_hhmm_from_iso(const char *iso, char *out, size_t out_sz)
{
    if (out_sz == 0) return;

    if (iso != NULL) {
        const char *t = strchr(iso, 'T');
        if (t != NULL && strlen(t + 1) >= 5) {
            snprintf(out, out_sz, "%.5s", t + 1);
            return;
        }
    }
    snprintf(out, out_sz, "--:--");
}


// ---------- Dashboard & Weather MQTT Parsers ----------

static void dashboard_update_temperature_json(const char *payload, size_t len)
{
    cJSON *root = cJSON_ParseWithLength(payload, len);
    if (root == NULL) {
        ESP_LOGW(TAG, "Failed to parse temperature JSON");
        return;
    }

    if (epaper_mutex != NULL && xSemaphoreTake(epaper_mutex, pdMS_TO_TICKS(2000)) == pdTRUE) {
        cJSON *now = cJSON_GetObjectItemCaseSensitive(root, "now_cels");
        if (cJSON_IsNumber(now)) {
            s_dash.temp_now = (float)now->valuedouble;
            s_dash.has_temp = true;
        }

        cJSON *list = cJSON_GetObjectItemCaseSensitive(root, "list_cels");
        if (cJSON_IsArray(list)) {
            int total = cJSON_GetArraySize(list);
            int start = (total > DASHBOARD_HISTORY_MAX) ? (total - DASHBOARD_HISTORY_MAX) : 0;
            size_t cnt = 0;

            for (int i = start; i < total; ++i) {
                cJSON *item = cJSON_GetArrayItem(list, i);
                cJSON *val = cJSON_GetObjectItemCaseSensitive(item, "value");
                if (cJSON_IsNumber(val) && cnt < DASHBOARD_HISTORY_MAX) {
                    s_dash.temp_hist[cnt++] = (float)val->valuedouble;
                }
            }
            s_dash.temp_count = cnt;
        }

        s_dash.dirty = true;
        xSemaphoreGive(epaper_mutex);
    }

    cJSON_Delete(root);
}

static void dashboard_update_light_json(const char *payload, size_t len)
{
    cJSON *root = cJSON_ParseWithLength(payload, len);
    if (root == NULL) {
        ESP_LOGW(TAG, "Failed to parse light JSON");
        return;
    }

    if (epaper_mutex != NULL && xSemaphoreTake(epaper_mutex, pdMS_TO_TICKS(2000)) == pdTRUE) {
        cJSON *now = cJSON_GetObjectItemCaseSensitive(root, "now_lux");
        if (cJSON_IsNumber(now)) {
            s_dash.lux_now = (int)lround(now->valuedouble);
            s_dash.has_lux = true;
        }

        cJSON *list = cJSON_GetObjectItemCaseSensitive(root, "list_lux");
        if (cJSON_IsArray(list)) {
            int total = cJSON_GetArraySize(list);
            int start = (total > DASHBOARD_HISTORY_MAX) ? (total - DASHBOARD_HISTORY_MAX) : 0;
            size_t cnt = 0;

            for (int i = start; i < total; ++i) {
                cJSON *item = cJSON_GetArrayItem(list, i);
                cJSON *val = cJSON_GetObjectItemCaseSensitive(item, "value");
                if (cJSON_IsNumber(val) && cnt < DASHBOARD_HISTORY_MAX) {
                    s_dash.lux_hist[cnt++] = (int)lround(val->valuedouble);
                }
            }
            s_dash.lux_count = cnt;
        }

        s_dash.dirty = true;
        xSemaphoreGive(epaper_mutex);
    }

    cJSON_Delete(root);
}

static void dashboard_update_weather_json(const char *payload, size_t len)
{
    cJSON *root = cJSON_ParseWithLength(payload, len);
    if (root == NULL) {
        ESP_LOGW(TAG, "Failed to parse weather JSON");
        return;
    }

    bool wake_epaper = false;

    if (epaper_mutex != NULL && xSemaphoreTake(epaper_mutex, pdMS_TO_TICKS(2000)) == pdTRUE) {
        cJSON *cond = cJSON_GetObjectItemCaseSensitive(root, "condition");
        if (cJSON_IsString(cond) && cond->valuestring != NULL) {
            s_dash.condition = epaper_ui_parse_condition(cond->valuestring);
            snprintf(s_weather_full.condition, sizeof(s_weather_full.condition), "%s", cond->valuestring);
        }

        cJSON *hum = cJSON_GetObjectItemCaseSensitive(root, "humidity");
        if (cJSON_IsNumber(hum)) {
            s_weather_full.humidity = (int)lround(hum->valuedouble);
        }

        cJSON *press = cJSON_GetObjectItemCaseSensitive(root, "pressure");
        if (cJSON_IsNumber(press)) {
            s_dash.pressure_hpa = (int)lround(press->valuedouble);
            s_dash.has_pressure = true;
            s_weather_full.pressure_hpa = (float)press->valuedouble;
        }

        cJSON *clouds = cJSON_GetObjectItemCaseSensitive(root, "cloudiness");
        if (cJSON_IsNumber(clouds)) {
            s_weather_full.cloudiness = (int)lround(clouds->valuedouble);
        }

        cJSON *vis = cJSON_GetObjectItemCaseSensitive(root, "visibility");
        if (cJSON_IsNumber(vis)) {
            s_weather_full.visibility_m = (int)lround(vis->valuedouble);
        }

        cJSON *wind = cJSON_GetObjectItemCaseSensitive(root, "wind");
        if (cJSON_IsObject(wind)) {
            cJSON *speed = cJSON_GetObjectItemCaseSensitive(wind, "speed");
            if (cJSON_IsNumber(speed)) {
                s_dash.wind_speed = (float)speed->valuedouble;
                s_dash.has_wind_speed = true;
                s_weather_full.wind_speed = (float)speed->valuedouble;
            }

            cJSON *dir = cJSON_GetObjectItemCaseSensitive(wind, "direction");
            if (cJSON_IsNumber(dir)) {
                s_dash.wind_direction = (int)lround(dir->valuedouble);
                s_dash.has_wind_dir = true;
                s_weather_full.wind_direction = (int)lround(dir->valuedouble);
            }

            cJSON *gust = cJSON_GetObjectItemCaseSensitive(wind, "gust");
            if (cJSON_IsNumber(gust)) {
                s_weather_full.wind_gust = (float)gust->valuedouble;
            }
        }

        cJSON *sun = cJSON_GetObjectItemCaseSensitive(root, "sun");
        if (cJSON_IsObject(sun)) {
            cJSON *sunrise = cJSON_GetObjectItemCaseSensitive(sun, "sunrise");
            cJSON *sunset = cJSON_GetObjectItemCaseSensitive(sun, "sunset");
            extract_hhmm_from_iso(
                cJSON_IsString(sunrise) ? sunrise->valuestring : NULL,
                s_weather_full.sunrise,
                sizeof(s_weather_full.sunrise)
            );
            extract_hhmm_from_iso(
                cJSON_IsString(sunset) ? sunset->valuestring : NULL,
                s_weather_full.sunset,
                sizeof(s_weather_full.sunset)
            );
        }

        s_dash.has_weather = true;
        s_dash.dirty = true;

        s_weather_full.valid = true;
        s_weather_full_dirty = true;

        if (s_hub_online && s_current_screen == SCREEN_WEATHER_FULL) {
            wake_epaper = true;
        }

        xSemaphoreGive(epaper_mutex);
    }

    if (wake_epaper && s_epaper_task_handle != NULL) {
        xTaskNotifyGive(s_epaper_task_handle);
    }

    cJSON_Delete(root);
}

static void on_mqtt_message(const char *topic, const char *data, size_t len)
{
    if (strcmp(topic, MQTT_TOPIC_DATA_LIGHT) == 0) {
        dashboard_update_light_json(data, len);
    } else if (strcmp(topic, MQTT_TOPIC_DATA_TEMP) == 0) {
        dashboard_update_temperature_json(data, len);
    } else if (strcmp(topic, MQTT_TOPIC_DATA_WEATHER) == 0) {
        dashboard_update_weather_json(data, len);
    }
}


// ---------- Info & Connection ----------

static void info_task(void *args)
{
    (void)args;

    while (1) {
        wait_bits();

        if (adc_mutex != NULL && xSemaphoreTake(adc_mutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
            if (!s_mic_enabled && adc_handle != NULL) {
                publish_info(
                    DEVICE_ID,
                    VERSION,
                    MQTT_TOPIC_INFO
                );
            }
            xSemaphoreGive(adc_mutex);
        }

        vTaskDelay(pdMS_TO_TICKS(PUBLISH_PERIOD_MS));
    }
}

static void publish_connect(void)
{
    publish_connection(
        1,
        DEVICE_ID,
        MQTT_TOPIC_SIGNAL
    );
    gpio_set_level(LED_BUILTIN, 1);
}

static void publish_disconnect(void)
{
    publish_connection(
        0,
        DEVICE_ID,
        MQTT_TOPIC_SIGNAL
    );
    gpio_set_level(LED_BUILTIN, 0);
}


// ---------- Button Callbacks & Task ----------

static void hub_set_mic_enabled(bool enable)
{
    bool current = false;
    if (mic_mutex != NULL && xSemaphoreTake(mic_mutex, pdMS_TO_TICKS(500)) == pdTRUE) {
        current = s_mic_enabled;
        xSemaphoreGive(mic_mutex);
    }

    if (current == enable) {
        return;
    }

    if (enable) {
        bool ok = false;
        if (adc_mutex != NULL && xSemaphoreTake(adc_mutex, pdMS_TO_TICKS(2000)) == pdTRUE) {
            if (adc_handle != NULL) {
                adc_oneshot_del_unit(adc_handle);
                adc_handle = NULL;
            }
            esp_err_t err = mic_set_enabled(true);
            if (err == ESP_OK) {
                ok = true;
            } else {
                ESP_LOGE(TAG, "mic_set_enabled(true) failed: %s", esp_err_to_name(err));
                if (adc_handle == NULL) {
                    voltage_init();
                }
            }
            xSemaphoreGive(adc_mutex);
        }

        if (mic_mutex != NULL && xSemaphoreTake(mic_mutex, pdMS_TO_TICKS(500)) == pdTRUE) {
            s_mic_enabled = ok;
            xSemaphoreGive(mic_mutex);
        }

        if (s_mic_task_handle != NULL) {
            xTaskNotifyGive(s_mic_task_handle);
        }
        if (s_mic_capture_task_handle != NULL) {
            xTaskNotifyGive(s_mic_capture_task_handle);
        }
    } else {
        if (mic_mutex != NULL && xSemaphoreTake(mic_mutex, pdMS_TO_TICKS(500)) == pdTRUE) {
            s_mic_enabled = false;
            xSemaphoreGive(mic_mutex);
        }

        if (s_mic_task_handle != NULL) {
            xTaskNotifyGive(s_mic_task_handle);
        }
        if (s_mic_capture_task_handle != NULL) {
            xTaskNotifyGive(s_mic_capture_task_handle);
        }

        if (adc_mutex != NULL && xSemaphoreTake(adc_mutex, pdMS_TO_TICKS(2000)) == pdTRUE) {
            mic_set_enabled(false);
            if (adc_handle == NULL) {
                voltage_init();
            }
            xSemaphoreGive(adc_mutex);
        }
    }
}

static void on_button_single_click(void)
{
    if (!s_hub_online) {
        return;
    }

    bool next_state = false;
    if (mic_mutex != NULL && xSemaphoreTake(mic_mutex, pdMS_TO_TICKS(500)) == pdTRUE) {
        next_state = !s_mic_enabled;
        xSemaphoreGive(mic_mutex);
    }

    hub_set_mic_enabled(next_state);
    ESP_LOGI(TAG, "Single click -> Microphone %s", s_mic_enabled ? "ON" : "OFF");
}

static void on_button_double_click(void)
{
    if (!s_hub_online) {
        return;
    }

    epaper_screen_t next_screen = SCREEN_DASHBOARD;

    if (epaper_mutex != NULL && xSemaphoreTake(epaper_mutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
        s_current_screen = (s_current_screen == SCREEN_DASHBOARD)
                           ? SCREEN_WEATHER_FULL
                           : SCREEN_DASHBOARD;
        s_force_redraw = true;
        next_screen = s_current_screen;
        xSemaphoreGive(epaper_mutex);
    }

    ESP_LOGI(TAG, "Double click -> Screen switched to %s",
             (next_screen == SCREEN_DASHBOARD) ? "DASHBOARD" : "WEATHER_FULL");

    if (s_epaper_task_handle != NULL) {
        xTaskNotifyGive(s_epaper_task_handle);
    }
}

static void on_button_hold_3s(void)
{
    hub_set_mic_enabled(false);

    if (s_epaper_task_handle != NULL) {
        xTaskNotifyGive(s_epaper_task_handle);
    }
}

static void button_task(void *arg)
{
    (void)arg;

    while (1) {
        bool online = s_hub_online;

        control_button_fsm(
            button_is_pressed,
            online ? on_button_single_click : NULL,
            online ? on_button_double_click : NULL,
            on_button_hold_3s
        );

        vTaskDelay(pdMS_TO_TICKS(BUTTON_POLL_PERIOD_MS));
    }
}


// ---------- Microphone WebSocket Task ----------

static void ws_event_handler(void *handler_args, esp_event_base_t base,
                             int32_t event_id, void *event_data)
{
    (void)handler_args;
    (void)base;
    esp_websocket_event_data_t *data = (esp_websocket_event_data_t *)event_data;

    switch (event_id) {
        case WEBSOCKET_EVENT_CONNECTED:
            s_ws_connected = true;
            ESP_LOGI(TAG, "Mic WS connected");
            if (s_mic_capture_task_handle != NULL) {
                xTaskNotifyGive(s_mic_capture_task_handle);
            }
            break;
        case WEBSOCKET_EVENT_CLOSED:
            s_ws_connected = false;
            ESP_LOGI(TAG, "Mic WS closed by peer");
            break;
        case WEBSOCKET_EVENT_DISCONNECTED:
        case WEBSOCKET_EVENT_ERROR:
            s_ws_connected = false;
            if (data != NULL) {
                ESP_LOGE(TAG, "Mic WS error: type=%d, http_status=%d, esp_err=%s",
                         data->error_handle.error_type,
                         data->error_handle.esp_ws_handshake_status_code,
                         esp_err_to_name(data->error_handle.esp_tls_last_esp_err));
            } else {
                ESP_LOGE(TAG, "Mic WS disconnected/error");
            }
            break;
        default:
            break;
    }
}

static void mic_capture_task(void *arg)
{
    (void)arg;
    uint8_t idx = 0;

    while (1) {
        if (!s_mic_enabled || !s_hub_online) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(200));
            continue;
        }

        size_t out_cnt = 0;
        esp_err_t err = mic_capture_pcm16_16k(
            s_mic_pool[idx].samples,
            MIC_PCM_MAX_SAMPLES,
            MIC_RAW_CAPTURE_SAMPLES,
            &out_cnt
        );

        if (err == ESP_OK && out_cnt > 0 && s_ws_connected && s_mic_queue != NULL) {
            s_mic_pool[idx].count = out_cnt;
            if (xQueueSend(s_mic_queue, &idx, 0) == pdTRUE) {
                idx ^= 1;
            }
        }
    }
}

static void mic_ws_task(void *arg)
{
    (void)arg;

    esp_websocket_client_handle_t ws_client = NULL;
    uint32_t dbg_cnt = 0;

    while (1) {
        bool enabled = false;
        if (mic_mutex != NULL && xSemaphoreTake(mic_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
            enabled = s_mic_enabled && s_hub_online;
            xSemaphoreGive(mic_mutex);
        }

        if (!enabled) {
            s_ws_connected = false;
            if (s_mic_queue != NULL) {
                xQueueReset(s_mic_queue);
            }

            if (ws_client != NULL) {
                // Короткая пауза, чтобы mic_capture_task гарантированно вышел из цикла
                vTaskDelay(pdMS_TO_TICKS(60));
                if (s_mic_queue != NULL) {
                    xQueueReset(s_mic_queue);
                }

                if (esp_websocket_client_is_connected(ws_client)) {
                    int sent = esp_websocket_client_send_text(
                        ws_client, "stop", 4, pdMS_TO_TICKS(1000)
                    );
                    ESP_LOGI(TAG, "Mic WS send 'stop': ret=%d", sent);

                    // Ждём до 1100 мс (> ENDPOINT_GRACE_MS = 1000) или закрытия со стороны сервера
                    for (int i = 0; i < 22; ++i) {
                        if (!esp_websocket_client_is_connected(ws_client)) {
                            break;
                        }
                        vTaskDelay(pdMS_TO_TICKS(50));
                    }
                } else {
                    ESP_LOGW(TAG, "Mic WS already disconnected before 'stop'");
                }

                esp_websocket_client_stop(ws_client);
                esp_websocket_client_destroy(ws_client);
                ws_client = NULL;
                ESP_LOGI(TAG, "Mic WebSocket stopped");
            }

            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500));
            continue;
        }

        if (ws_client == NULL) {
            const esp_websocket_client_config_t ws_cfg = {
                .uri = MIC_WS_URI,
                .reconnect_timeout_ms = 5000,
                .network_timeout_ms = 10000,
            };
            ws_client = esp_websocket_client_init(&ws_cfg);
            if (ws_client != NULL) {
                esp_websocket_register_events(ws_client, WEBSOCKET_EVENT_ANY, ws_event_handler, NULL);
                esp_err_t err = esp_websocket_client_start(ws_client);
                if (err != ESP_OK) {
                    ESP_LOGE(TAG, "Mic WebSocket start failed: %s", esp_err_to_name(err));
                    esp_websocket_client_destroy(ws_client);
                    ws_client = NULL;
                    vTaskDelay(pdMS_TO_TICKS(1000));
                    continue;
                }
                ESP_LOGI(TAG, "Mic WebSocket started: %s", MIC_WS_URI);
            } else {
                ESP_LOGE(TAG, "Failed to init Mic WebSocket client");
                vTaskDelay(pdMS_TO_TICKS(1000));
                continue;
            }
        }

        uint8_t idx = 0;
        if (s_mic_queue != NULL && xQueueReceive(s_mic_queue, &idx, pdMS_TO_TICKS(200)) == pdTRUE) {
            if (esp_websocket_client_is_connected(ws_client)) {
                size_t cnt = s_mic_pool[idx].count;

                if ((++dbg_cnt % 20) == 0) {
                    int16_t min_s = 32767, max_s = -32768;
                    for (size_t i = 0; i < cnt; ++i) {
                        if (s_mic_pool[idx].samples[i] < min_s) min_s = s_mic_pool[idx].samples[i];
                        if (s_mic_pool[idx].samples[i] > max_s) max_s = s_mic_pool[idx].samples[i];
                    }
                    ESP_LOGI(TAG, "MIC 16k: samples=%u, pcm_min=%d, pcm_max=%d",
                             (unsigned)cnt, (int)min_s, (int)max_s);
                }

                esp_websocket_client_send_bin(
                    ws_client,
                    (const char *)s_mic_pool[idx].samples,
                    (int)(cnt * sizeof(int16_t)),
                    pdMS_TO_TICKS(500)
                );
            }
        }
    }
}


// ---------- E-Paper Task ----------

static void epaper_task(void *arg)
{
    (void)arg;

    epaper_config_t cfg = {
        .mosi_io_num = EPD_PIN_MOSI,
        .sclk_io_num = EPD_PIN_SCLK,
        .cs_io_num   = EPD_PIN_CS,
        .dc_io_num   = EPD_PIN_DC,
        .rst_io_num  = EPD_PIN_RST,
        .busy_io_num = EPD_PIN_BUSY,
        .pwr_io_num  = EPD_PIN_PWR,
    };

    esp_err_t err = epaper_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "E-paper init failed: %s", esp_err_to_name(err));
        vTaskDelete(NULL);
        return;
    }

    // Даём ~2.5 с, чтобы успели прийти retained-сообщения с брокера
    vTaskDelay(pdMS_TO_TICKS(2500));

    char time_buf[16];
    TickType_t last_dash_refresh = 0;
    bool has_drawn_dash_once = false;

    while (1) {
        TickType_t now_ticks = xTaskGetTickCount();
        bool dash_cooldown_ok = !has_drawn_dash_once ||
                                ((now_ticks - last_dash_refresh) >= pdMS_TO_TICKS(EPAPER_REFRESH_PERIOD_MS));

        bool need_refresh = false;
        bool draw_offline = false;
        epaper_screen_t screen_to_draw = SCREEN_DASHBOARD;
        dashboard_state_t dash_snap = {0};
        weather_full_state_t weather_snap = {0};

        if (epaper_mutex != NULL && xSemaphoreTake(epaper_mutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
            screen_to_draw = s_current_screen;

            if (!s_hub_online) {
                if (s_force_redraw) {
                    s_force_redraw = false;
                    draw_offline = true;
                    need_refresh = true;
                }
            } else if (s_current_screen == SCREEN_DASHBOARD) {
                if (s_force_redraw || (dash_cooldown_ok && (s_dash.dirty || !has_drawn_dash_once))) {
                    dash_snap = s_dash;
                    s_dash.dirty = false;
                    s_force_redraw = false;
                    need_refresh = true;
                }
            } else { // SCREEN_WEATHER_FULL: обновляется только при переключении или обновлении на брокере
                if (s_force_redraw || s_weather_full_dirty) {
                    weather_snap = s_weather_full;
                    s_weather_full_dirty = false;
                    s_force_redraw = false;
                    need_refresh = true;
                }
            }

            xSemaphoreGive(epaper_mutex);
        }

        if (need_refresh) {
            time_t now = 0;
            struct tm timeinfo = {0};
            time(&now);
            localtime_r(&now, &timeinfo);

            if (timeinfo.tm_year >= (2024 - 1900)) {
                strftime(time_buf, sizeof(time_buf), "%H:%M", &timeinfo);
            } else {
                snprintf(time_buf, sizeof(time_buf), "--:--");
            }

            if (draw_offline) {
                epaper_ui_draw_offline(time_buf);
            } else if (screen_to_draw == SCREEN_DASHBOARD) {
                epaper_ui_draw_dashboard(&dash_snap, time_buf);
            } else {
                snprintf(weather_snap.time_str, sizeof(weather_snap.time_str), "%.7s", time_buf);
                epaper_ui_draw_weather_fullscreen(&weather_snap);
            }

            err = epaper_flush_and_sleep();
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "E-paper update failed: %s", esp_err_to_name(err));
            } else if (!draw_offline && screen_to_draw == SCREEN_DASHBOARD) {
                last_dash_refresh = xTaskGetTickCount();
                has_drawn_dash_once = true;
            }
        }

        // Сразу просыпаемся по двойному клику, зажатию 3 с или новому сообщению погоды
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
    }
}


// ---------- Application ----------

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();

    if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
        ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }

    ESP_ERROR_CHECK(ret);

    button_init();
    voltage_init();

    mic_config_t mic_cfg = {
        .out_io_num = GPIO_MIC,
        .pwr_io_num = GPIO_NUM_NC,       // или GPIO_NUM_27, если VCC подключён к пину GPIO27
        .shared_adc_handle = adc_handle, // если voltage_init() уже использует ADC1; иначе NULL
        .start_enabled = false,
    };
    ESP_ERROR_CHECK(mic_init(&mic_cfg));
    s_mic_enabled = mic_cfg.start_enabled;

    gpio_reset_pin(LED_BUILTIN);
    gpio_set_direction(LED_BUILTIN, GPIO_MODE_OUTPUT);

    epaper_mutex = xSemaphoreCreateMutex();
    if (epaper_mutex == NULL) {
        ESP_LOGE(TAG, "Failed to create epaper mutex");
    }

    mic_mutex = xSemaphoreCreateMutex();
    if (mic_mutex == NULL) {
        ESP_LOGE(TAG, "Failed to create mic mutex");
    }
    adc_mutex = xSemaphoreCreateMutex();
    if (adc_mutex == NULL) {
        ESP_LOGE(TAG, "Failed to create adc mutex");
    }

    // Network initialization.
    ESP_ERROR_CHECK(wifi_manager_init());

    wifi_manager_wait_connected();

    mqtt_manager_set_message_callback(on_mqtt_message);
    mqtt_manager_subscribe(MQTT_TOPIC_DATA_LIGHT, 0);
    mqtt_manager_subscribe(MQTT_TOPIC_DATA_TEMP, 0);
    mqtt_manager_subscribe(MQTT_TOPIC_DATA_WEATHER, 0);

    ESP_ERROR_CHECK(mqtt_manager_init());

    mqtt_manager_wait_connected();

    time_sync();

    init_event_group(publish_connect);

    if (xTaskCreate(
            epaper_task,
            "epaper",
            EPAPER_TASK_STACK_SIZE,
            NULL,
            EPAPER_TASK_PRIORITY,
            &s_epaper_task_handle
        ) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create epaper task");
    }

    s_mic_queue = xQueueCreate(2, sizeof(uint8_t));

    xTaskCreatePinnedToCore(mic_capture_task, "mic_cap", 4096, NULL, 5, &s_mic_capture_task_handle, 1);
    xTaskCreatePinnedToCore(mic_ws_task,      "mic_ws",  MIC_TASK_STACK_SIZE, NULL, MIC_TASK_PRIORITY, &s_mic_task_handle, 0);

    if (xTaskCreate(
            button_task,
            "button",
            4096,
            NULL,
            5,
            NULL
        ) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create button task");
    }

    if (xTaskCreate(
            info_task,
            "info",
            4096,
            NULL,
            5,
            NULL
        ) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create info task");
    }
}