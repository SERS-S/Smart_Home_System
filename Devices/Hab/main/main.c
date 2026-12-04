#include <stdio.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdatomic.h>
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
#include "esp_wifi.h"
#include "esp_heap_caps.h"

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
#include "voice_protocol.h"

// ---------- Configuration ----------

#define MQTT_TOPIC_VOICE_START   "hab/home/voice/command/start"
#define MQTT_TOPIC_VOICE_STOP    "hab/home/voice/command/stop"
#define MQTT_TOPIC_FEEDBACK      "hab/home/voice/command/feedback"
#define MQTT_TOPIC_VOICE_STATE   "hab/home/voice/state"
#define MQTT_TOPIC_INFO          "hab/home/info"
#define MQTT_TOPIC_SIGNAL        "hab/home/signal"

#define MQTT_TOPIC_DATA_LIGHT    "hab/home/data/light"
#define MQTT_TOPIC_DATA_TEMP     "hab/home/data/temperature"
#define MQTT_TOPIC_DATA_WEATHER  "api/home/weather"

#define MIC_WS_URI               "ws://188.225.75.15:9001"
#define MIC_PCM_SAMPLE_RATE_HZ   16000
#define MIC_TASK_STACK_SIZE      4096
#define MIC_TASK_PRIORITY        5

#define MIC_RAW_CAPTURE_SAMPLES  1024  // 8 ms at 128 kHz -> 128 PCM16 samples at 16 kHz
#define MIC_PCM_MAX_SAMPLES      1600 // 100 ms of mono PCM16, as advertised in MQTT
#define MIC_PCM_QUEUE_LENGTH     8    // 6 x 100 ms = up to 600 ms of queued audio
#define MIC_WS_SEND_TIMEOUT_MS   1500
// MAX4466 on the breadboard picks up strong RF bursts at the default TX power.
// Espressif expresses the power limit in quarter-dBm: 44 = 11 dBm.
#define MIC_WIFI_MAX_TX_POWER    44
#define MIC_WIFI_QUIET_TX_POWER  8  // 2 dBm when the access point is nearby
#define MIC_WIFI_QUIET_MIN_RSSI  (-55)

#define DEVICE_ID                "hab_01"
#define VERSION                  "0.1"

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

// The queue owns copies of PCM, so capture cannot overwrite an in-flight send.
static QueueHandle_t s_mic_queue = NULL;
static TaskHandle_t s_mic_capture_task_handle = NULL;
static atomic_bool s_ws_connected = false;
static wifi_ps_type_t s_idle_wifi_ps;
static bool s_restore_wifi_ps = false;
static int8_t s_idle_wifi_tx_power;
static bool s_restore_wifi_tx_power = false;

typedef enum {
    SCREEN_DASHBOARD = 0,
    SCREEN_WEATHER_FULL = 1,
} epaper_screen_t;

static const char *TAG = "hab";

extern adc_oneshot_unit_handle_t adc_handle;

static SemaphoreHandle_t epaper_mutex = NULL;
static SemaphoreHandle_t adc_mutex = NULL;

static TaskHandle_t s_epaper_task_handle = NULL;
static TaskHandle_t s_mic_task_handle = NULL;

static dashboard_state_t s_dash = {
    .dirty = true,
};

static weather_full_state_t s_weather_full = {
    .valid = false,
};

static atomic_bool s_hub_online = true;
static epaper_screen_t s_current_screen = SCREEN_DASHBOARD;
static bool s_weather_full_dirty = false;
static bool s_force_redraw = false;

static atomic_bool s_mic_enabled = false;
static atomic_bool s_stream_allowed = false;
#define WS_STOPPED_BIT BIT0
static EventGroupHandle_t s_voice_events;

typedef enum {
    HUB_START, HUB_STOP, HUB_BUTTON_TOGGLE, HUB_POWER_TOGGLE,
    HUB_SCREEN_NEXT, HUB_BROKER_CHANGED, HUB_WS_CHANGED,
} hub_event_type_t;
typedef struct {
    hub_event_type_t type;
    uint64_t operation_id;
    bool supported;
    bool connected;
} hub_event_t;
static QueueHandle_t s_hub_events;

static void hub_post_event(hub_event_t event)
{
    if (s_hub_events == NULL || xQueueSend(s_hub_events, &event, 0) != pdTRUE) {
        ESP_LOGE(TAG, "Hub event queue full; event=%d", event.type);
    }
}

static void on_mqtt_connection(bool connected)
{
    hub_post_event((hub_event_t){.type = HUB_BROKER_CHANGED, .connected = connected});
}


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

static void on_mqtt_message(const char *topic, const char *data, size_t len, bool retained)
{
    if (strcmp(topic, MQTT_TOPIC_VOICE_START) == 0) {
        if (retained) { ESP_LOGW(TAG, "Ignoring retained voice start"); return; }
        hab_voice_start_t request = hab_voice_parse_start(data, len);
        if (request.operation_id == 0) { ESP_LOGW(TAG, "Voice start has no valid operation_id"); return; }
        hub_post_event((hub_event_t){.type = HUB_START, .operation_id = request.operation_id,
                                     .supported = request.supported});
    } else if (strcmp(topic, MQTT_TOPIC_VOICE_STOP) == 0) {
        if (!retained) hub_post_event((hub_event_t){.type = HUB_STOP});
    } else if (strcmp(topic, MQTT_TOPIC_DATA_LIGHT) == 0) {
        dashboard_update_light_json(data, len);
    } else if (strcmp(topic, MQTT_TOPIC_DATA_TEMP) == 0) {
        dashboard_update_temperature_json(data, len);
    } else if (strcmp(topic, MQTT_TOPIC_DATA_WEATHER) == 0) {
        dashboard_update_weather_json(data, len);
    }
}


// ---------- Info & Connection ----------

static TaskHandle_t s_info_task_handle;
static void on_info_request(void)
{
    if (s_info_task_handle != NULL) xTaskNotifyGive(s_info_task_handle);
}

static void info_task(void *args)
{
    (void)args;

    while (1) {
        wait_bits();
        TickType_t period_start = xTaskGetTickCount();

        bool adc_locked = adc_mutex != NULL && xSemaphoreTake(adc_mutex, pdMS_TO_TICKS(1000)) == pdTRUE;
        if (s_hub_online) {
            // Heartbeat must not depend on microphone/ADC availability.
            publish_info(DEVICE_ID, VERSION, MQTT_TOPIC_INFO, adc_locked && !s_mic_enabled);
        }
        if (adc_locked) {
            xSemaphoreGive(adc_mutex);
        }

        (void)period_start;
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(INFO_PERIOD_MS));
    }
}

static void publish_connect(void)
{
    mqtt_manager_publish(MQTT_TOPIC_SIGNAL,
        "{\"device_id\":\"hab_01\",\"signal\":\"connect\"}", 1, 1);
    gpio_set_level(LED_BUILTIN, 1);
    ESP_LOGI(TAG, "Hub connected (software power on)");
}

static void publish_disconnect(void)
{
    mqtt_manager_publish(MQTT_TOPIC_SIGNAL,
        "{\"device_id\":\"hab_01\",\"signal\":\"disconnect\"}", 1, 1);
    gpio_set_level(LED_BUILTIN, 0);
    ESP_LOGI(TAG, "Hub disconnected (software power off)");
}

static void hub_wake_voice_tasks(void)
{
    if (s_mic_task_handle != NULL) xTaskNotifyGive(s_mic_task_handle);
    if (s_mic_capture_task_handle != NULL) xTaskNotifyGive(s_mic_capture_task_handle);
}

// Only hub_control_task changes microphone/power state. Preparation never starts
// a WebSocket: s_stream_allowed is set only after feedback is acknowledged.
static esp_err_t hub_set_mic_enabled(bool enable)
{
    if (!enable) {
        s_stream_allowed = false;
        s_mic_enabled = false;
        hub_wake_voice_tasks();
    } else if (s_mic_enabled) {
        return ESP_OK;
    }
    if (xSemaphoreTake(adc_mutex, pdMS_TO_TICKS(2000)) != pdTRUE) return ESP_ERR_TIMEOUT;
    if (enable && adc_handle != NULL) {
        adc_oneshot_del_unit(adc_handle);
        adc_handle = NULL;
    }
    if (enable && !s_restore_wifi_ps) {
        // Modem sleep adds latency/bursts to a continuous audio stream.
        if (esp_wifi_get_ps(&s_idle_wifi_ps) == ESP_OK &&
            esp_wifi_set_ps(WIFI_PS_NONE) == ESP_OK) {
            s_restore_wifi_ps = true;
        }
    }
    wifi_ap_record_t audio_ap = {0};
    int8_t audio_tx_limit = MIC_WIFI_MAX_TX_POWER;
    if (enable && esp_wifi_sta_get_ap_info(&audio_ap) == ESP_OK &&
        audio_ap.rssi >= MIC_WIFI_QUIET_MIN_RSSI) {
        audio_tx_limit = MIC_WIFI_QUIET_TX_POWER;
    }
    if (enable && !s_restore_wifi_tx_power &&
        esp_wifi_get_max_tx_power(&s_idle_wifi_tx_power) == ESP_OK &&
        s_idle_wifi_tx_power > audio_tx_limit) {
        if (esp_wifi_set_max_tx_power(audio_tx_limit) == ESP_OK) {
            s_restore_wifi_tx_power = true;
            ESP_LOGI(TAG, "Microphone Wi-Fi TX limited to %d dBm to reduce RF noise (AP RSSI %d dBm)",
                     audio_tx_limit / 4, audio_ap.rssi);
        } else {
            ESP_LOGW(TAG, "Could not reduce Wi-Fi TX power for microphone");
        }
    }
    esp_err_t err = mic_set_enabled(enable);
    if (enable && err == ESP_OK) s_mic_enabled = true;
    if ((!enable || err != ESP_OK) && adc_handle == NULL) voltage_init();
    if ((!enable || err != ESP_OK) && s_restore_wifi_ps) {
        esp_wifi_set_ps(s_idle_wifi_ps);
        s_restore_wifi_ps = false;
    }
    if ((!enable || err != ESP_OK) && s_restore_wifi_tx_power) {
        if (esp_wifi_set_max_tx_power(s_idle_wifi_tx_power) == ESP_OK) {
            s_restore_wifi_tx_power = false;
            ESP_LOGI(TAG, "Idle Wi-Fi TX power restored");
        } else {
            ESP_LOGW(TAG, "Could not restore idle Wi-Fi TX power");
        }
    }
    xSemaphoreGive(adc_mutex);
    if (err != ESP_OK) ESP_LOGE(TAG, "Microphone preparation failed: %s", esp_err_to_name(err));
    return err;
}

static void hub_publish_voice_state(void)
{
    char payload[96];
    bool recording = s_hub_online && s_mic_enabled && s_stream_allowed && s_ws_connected;
    snprintf(payload, sizeof(payload), "{\"device_id\":\"%s\",\"recording\":%s}",
             DEVICE_ID, recording ? "true" : "false");
    mqtt_manager_publish(MQTT_TOPIC_VOICE_STATE, payload, 1, 0);
    ESP_LOGI(TAG, "Recording state: %s", recording ? "on" : "off");
}

static void hub_stop_recording(void)
{
    hub_set_mic_enabled(false);
    if (!(xEventGroupWaitBits(s_voice_events, WS_STOPPED_BIT, pdFALSE, pdTRUE,
                             pdMS_TO_TICKS(3500)) & WS_STOPPED_BIT)) {
        ESP_LOGW(TAG, "Voice socket is still closing");
    }
    hub_publish_voice_state();
}

static void hub_switch_screen(void)
{
    if (!s_hub_online) return;
    xSemaphoreTake(epaper_mutex, portMAX_DELAY);
    s_current_screen = s_current_screen == SCREEN_DASHBOARD ? SCREEN_WEATHER_FULL : SCREEN_DASHBOARD;
    s_force_redraw = true;
    ESP_LOGI(TAG, "Triple click -> %s", s_current_screen == SCREEN_DASHBOARD ? "HOME HUB" : "API WEATHER");
    xSemaphoreGive(epaper_mutex);
    if (s_epaper_task_handle != NULL) xTaskNotifyGive(s_epaper_task_handle);
}

static void hub_toggle_power(void)
{
    s_hub_online = !s_hub_online;
    control_set_online(s_hub_online);
    xSemaphoreTake(epaper_mutex, portMAX_DELAY);
    s_force_redraw = true;
    xSemaphoreGive(epaper_mutex);
    if (s_epaper_task_handle != NULL) xTaskNotifyGive(s_epaper_task_handle);
    if (s_hub_online) {
        hub_publish_voice_state();
        publish_connect();
    } else {
        hub_stop_recording();
        publish_disconnect();
    }
}

static void hub_control_task(void *arg)
{
    (void)arg;
    // Remember recent operation IDs so QoS1/retry duplicates cannot restart a
    // recording that the user has stopped locally in the meantime.
    struct { uint64_t id; bool completed; bool pending; } recent[8] = {0};
    unsigned next = 0;
    hub_event_t event;
    while (xQueueReceive(s_hub_events, &event, portMAX_DELAY) == pdTRUE) {
        if (event.type == HUB_STOP || event.type == HUB_BUTTON_TOGGLE || event.type == HUB_POWER_TOGGLE ||
            (event.type == HUB_BROKER_CHANGED && !event.connected)) {
            for (unsigned i = 0; i < 8; ++i) recent[i].pending = false;
        }
        switch (event.type) {
        case HUB_START: {
            unsigned slot = next;
            bool cached = false, completed = false;
            for (unsigned i = 0; i < 8; ++i) {
                if (recent[i].id == event.operation_id) {
                    cached = true; slot = i; completed = recent[i].completed; break;
                }
            }
            if (!cached) {
                for (unsigned i = 0; i < 8; ++i) recent[i].pending = false;
                completed = s_hub_online && event.supported && hub_set_mic_enabled(true) == ESP_OK;
                recent[slot].id = event.operation_id;
                recent[slot].completed = completed;
                recent[slot].pending = completed;
                next = (next + 1) % 8;
            } else if (recent[slot].pending) {
                completed = s_hub_online && hub_set_mic_enabled(true) == ESP_OK;
                recent[slot].completed = completed;
                recent[slot].pending = completed;
            }
            char feedback[112];
            snprintf(feedback, sizeof(feedback), "{\"operation_id\":%" PRIu64 ",\"completed\":%s}",
                     event.operation_id, completed ? "true" : "false");
            esp_err_t err = mqtt_manager_publish_confirmed(MQTT_TOPIC_FEEDBACK, feedback, 3000);
            ESP_LOGI(TAG, "Voice start operation=%" PRIu64 " completed=%s feedback=%s",
                     event.operation_id, completed ? "true" : "false", esp_err_to_name(err));
            if (completed && err == ESP_OK && recent[slot].pending && s_mic_enabled && s_hub_online) {
                recent[slot].pending = false;
                s_stream_allowed = true;
                hub_wake_voice_tasks();
            } else if (!s_stream_allowed && s_mic_enabled) {
                // No stream may start if the broker did not acknowledge feedback.
                hub_set_mic_enabled(false);
            }
            if ((cached && !s_mic_enabled && !recent[slot].pending) ||
                (completed && err != ESP_OK && !s_stream_allowed)) hub_publish_voice_state();
            break;
        }
        case HUB_STOP:
            hub_stop_recording();
            break;
        case HUB_BUTTON_TOGGLE:
            if (!s_hub_online) break;
            if (s_mic_enabled) {
                hub_stop_recording();
            } else if (hub_set_mic_enabled(true) == ESP_OK) {
                s_stream_allowed = true;
                hub_wake_voice_tasks();
            }
            break;
        case HUB_POWER_TOGGLE:
            hub_toggle_power();
            break;
        case HUB_SCREEN_NEXT:
            hub_switch_screen();
            break;
        case HUB_BROKER_CHANGED:
            if (event.connected) {
                hub_publish_voice_state();
                if (s_hub_online) publish_connect(); else publish_disconnect();
            } else {
                hub_stop_recording();
            }
            break;
        case HUB_WS_CHANGED:
            hub_publish_voice_state();
            break;
        }
    }
}

static void on_button_single_click(void) { hub_post_event((hub_event_t){.type = HUB_BUTTON_TOGGLE}); }
static void on_button_triple_click(void) { hub_post_event((hub_event_t){.type = HUB_SCREEN_NEXT}); }
static void on_button_hold_3s(void) { hub_post_event((hub_event_t){.type = HUB_POWER_TOGGLE}); }

static void button_task(void *arg)
{
    (void)arg;
    while (1) {
        control_button_fsm(button_is_pressed, on_button_single_click, on_button_triple_click, on_button_hold_3s);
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
            ESP_LOGI(TAG, "Voice WebSocket CONNECTED: %s", MIC_WS_URI);
            ESP_LOGI(TAG, "Mic heap: free=%u min=%u largest=%u",
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                     (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
            hub_post_event((hub_event_t){.type = HUB_WS_CHANGED});
            if (s_mic_capture_task_handle != NULL) {
                xTaskNotifyGive(s_mic_capture_task_handle);
            }
            break;
        case WEBSOCKET_EVENT_CLOSED:
            s_ws_connected = false;
            ESP_LOGI(TAG, "Voice WebSocket DISCONNECTED (peer closed)");
            hub_post_event((hub_event_t){.type = HUB_WS_CHANGED});
            break;
        case WEBSOCKET_EVENT_DISCONNECTED:
        case WEBSOCKET_EVENT_ERROR:
            s_ws_connected = false;
            if (data != NULL && data->error_handle.error_type == WEBSOCKET_ERROR_TYPE_TCP_TRANSPORT) {
                ESP_LOGE(TAG, "Mic WS transport error: http_status=%d, esp_err=%s, socket_errno=%d",
                         data->error_handle.esp_ws_handshake_status_code,
                         esp_err_to_name(data->error_handle.esp_tls_last_esp_err),
                         data->error_handle.esp_transport_sock_errno);
            } else if (data != NULL && event_id == WEBSOCKET_EVENT_ERROR &&
                       data->data_ptr != NULL && data->data_len > 0) {
                // This component only initializes the transport error fields
                // for TCP_TRANSPORT. Generic ERROR events carry a text instead.
                ESP_LOGE(TAG, "Mic WS error: %.*s", data->data_len, data->data_ptr);
            } else {
                ESP_LOGE(TAG, "Mic WS disconnected/error");
            }
            ESP_LOGW(TAG, "Voice WebSocket DISCONNECTED: %s", MIC_WS_URI);
            hub_post_event((hub_event_t){.type = HUB_WS_CHANGED});
            break;
        default:
            break;
    }
}

static void mic_capture_task(void *arg)
{
    (void)arg;
    static mic_pcm_chunk_t chunk;
    size_t accumulated = 0;
    uint32_t dropped = 0;
    int64_t last_drop_log_us = 0;

    while (1) {
        if (!s_mic_enabled || !s_hub_online || !s_stream_allowed) {
            accumulated = 0;
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(200));
            continue;
        }

        size_t out_cnt = 0;
        esp_err_t err = mic_capture_pcm16_16k(
            chunk.samples + accumulated,
            MIC_PCM_MAX_SAMPLES - accumulated,
            MIC_RAW_CAPTURE_SAMPLES,
            &out_cnt
        );

        if (err != ESP_OK || !s_ws_connected) {
            accumulated = 0;
            continue;
        }
        accumulated += out_cnt;
        if (accumulated < MIC_PCM_MAX_SAMPLES) continue;
        if (s_ws_connected && s_stream_allowed &&
            s_mic_enabled && s_hub_online && s_mic_queue != NULL) {
            chunk.count = accumulated;
            if (xQueueSend(s_mic_queue, &chunk, 0) != pdTRUE) {
                // Keep draining ADC even if the network is stalled. Never
                // accumulate an unbounded delay or overwrite the sender.
                dropped++;
            }
            int64_t now_us = esp_timer_get_time();
            if (dropped && now_us - last_drop_log_us >= 1000000) {
                ESP_LOGW(TAG, "Mic network queue full: dropped %lu PCM frames",
                         (unsigned long)dropped);
                dropped = 0;
                last_drop_log_us = now_us;
            }
        }
        accumulated = 0;
    }
}

static void mic_ws_task(void *arg)
{
    (void)arg;

    esp_websocket_client_handle_t ws_client = NULL;
    static mic_pcm_chunk_t chunk;
    uint32_t dbg_cnt = 0;

    while (1) {
        // Clear before reading the enable flags. A concurrent stop must wait
        // for this iteration's cleanup, even if a socket has not been created.
        xEventGroupClearBits(s_voice_events, WS_STOPPED_BIT);
        bool enabled = s_mic_enabled && s_hub_online && s_stream_allowed;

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

            xEventGroupSetBits(s_voice_events, WS_STOPPED_BIT);
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500));
            continue;
        }

        if (ws_client == NULL) {
            const esp_websocket_client_config_t ws_cfg = {
                .uri = MIC_WS_URI,
                .reconnect_timeout_ms = 10000,
                .network_timeout_ms = 10000,
                .buffer_size = MIC_PCM_MAX_SAMPLES * sizeof(int16_t),
            };
            ws_client = esp_websocket_client_init(&ws_cfg);
            if (ws_client != NULL) {
                esp_websocket_register_events(ws_client, WEBSOCKET_EVENT_ANY, ws_event_handler, NULL);
                esp_err_t err = esp_websocket_client_start(ws_client);
                if (err != ESP_OK) {
                    ESP_LOGE(TAG, "Mic WebSocket start failed: %s", esp_err_to_name(err));
                    hub_post_event((hub_event_t){.type = HUB_WS_CHANGED});
                    esp_websocket_client_destroy(ws_client);
                    ws_client = NULL;
                    vTaskDelay(pdMS_TO_TICKS(1000));
                    continue;
                }
                ESP_LOGI(TAG, "Mic WebSocket started: %s", MIC_WS_URI);
            } else {
                ESP_LOGE(TAG, "Failed to init Mic WebSocket client");
                hub_post_event((hub_event_t){.type = HUB_WS_CHANGED});
                vTaskDelay(pdMS_TO_TICKS(1000));
                continue;
            }
        }

        if (s_mic_queue != NULL && xQueueReceive(s_mic_queue, &chunk, pdMS_TO_TICKS(200)) == pdTRUE) {
            if (s_stream_allowed && s_mic_enabled && s_hub_online && esp_websocket_client_is_connected(ws_client)) {
                size_t cnt = chunk.count;

                if ((++dbg_cnt % 20) == 0) {
                    int16_t min_s = 32767, max_s = -32768;
                    for (size_t i = 0; i < cnt; ++i) {
                        if (chunk.samples[i] < min_s) min_s = chunk.samples[i];
                        if (chunk.samples[i] > max_s) max_s = chunk.samples[i];
                    }
                    ESP_LOGI(TAG, "MIC 16k: samples=%u, pcm_min=%d, pcm_max=%d",
                             (unsigned)cnt, (int)min_s, (int)max_s);
                }

                int expected = (int)(cnt * sizeof(int16_t));
                int sent = esp_websocket_client_send_bin(
                    ws_client,
                    (const char *)chunk.samples,
                    expected,
                    pdMS_TO_TICKS(MIC_WS_SEND_TIMEOUT_MS)
                );
                if (sent != expected) {
                    ESP_LOGE(TAG, "Mic PCM send failed: sent=%d expected=%d; reconnecting",
                             sent, expected);
                    s_ws_connected = false;
                    hub_post_event((hub_event_t){.type = HUB_WS_CHANGED});
                    xQueueReset(s_mic_queue);
                    // A transport failure already makes the client close its
                    // socket and reconnect. Reuse that client and its buffers;
                    // recreating it rapidly under an outage exhausts TCP/heap.
                    if (esp_websocket_client_is_connected(ws_client)) {
                        esp_websocket_client_stop(ws_client);
                        esp_websocket_client_destroy(ws_client);
                        ws_client = NULL;
                        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10000));
                    }
                }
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

    mic_set_low_frequency_filter(true);
    esp_err_t err = epaper_init(&cfg);
    mic_set_low_frequency_filter(false);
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
            err = epaper_begin_frame();
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Cannot prepare display frame: %s", esp_err_to_name(err));
                xSemaphoreTake(epaper_mutex, portMAX_DELAY);
                s_force_redraw = true;
                xSemaphoreGive(epaper_mutex);
                vTaskDelay(pdMS_TO_TICKS(5000));
                continue;
            }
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
                // E-paper keeps its last image without power. Flush white first,
                // then the existing driver puts the controller into deep sleep.
                epaper_clear(EPAPER_COLOR_WHITE);
            } else if (screen_to_draw == SCREEN_DASHBOARD) {
                epaper_ui_draw_dashboard(&dash_snap, time_buf);
            } else {
                snprintf(weather_snap.time_str, sizeof(weather_snap.time_str), "%.7s", time_buf);
                epaper_ui_draw_weather_fullscreen(&weather_snap);
            }

            mic_set_low_frequency_filter(true);
            err = epaper_flush_and_sleep();
            mic_set_low_frequency_filter(false);
            epaper_end_frame();
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "E-paper update failed: %s", esp_err_to_name(err));
                xSemaphoreTake(epaper_mutex, portMAX_DELAY);
                s_force_redraw = true;
                xSemaphoreGive(epaper_mutex);
            } else if (!draw_offline && screen_to_draw == SCREEN_DASHBOARD) {
                last_dash_refresh = xTaskGetTickCount();
                has_drawn_dash_once = true;
            }
        }

        // Просыпаемся по тройному клику, удержанию 3 с или обновлению погоды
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

    adc_mutex = xSemaphoreCreateMutex();
    if (adc_mutex == NULL) {
        ESP_LOGE(TAG, "Failed to create adc mutex");
    }

    s_hub_events = xQueueCreate(16, sizeof(hub_event_t));
    s_voice_events = xEventGroupCreate();
    if (s_hub_events == NULL || s_voice_events == NULL || adc_mutex == NULL || epaper_mutex == NULL) {
        ESP_ERROR_CHECK(ESP_ERR_NO_MEM);
    }
    xEventGroupSetBits(s_voice_events, WS_STOPPED_BIT);

    // Network initialization.
    ESP_ERROR_CHECK(wifi_manager_init());

    wifi_manager_wait_connected();

    mqtt_manager_set_message_callback(on_mqtt_message);
    mqtt_manager_set_connection_callback(on_mqtt_connection);
    mqtt_manager_set_last_will(MQTT_TOPIC_SIGNAL,
        "{\"device_id\":\"hab_01\",\"signal\":\"disconnect\"}");
    mqtt_manager_subscribe(MQTT_TOPIC_VOICE_START, 1);
    mqtt_manager_subscribe(MQTT_TOPIC_VOICE_STOP, 1);
    mqtt_manager_subscribe(MQTT_TOPIC_DATA_LIGHT, 0);
    mqtt_manager_subscribe(MQTT_TOPIC_DATA_TEMP, 0);
    mqtt_manager_subscribe(MQTT_TOPIC_DATA_WEATHER, 0);

    mqtt_manager_set_info_request_callback(on_info_request);
    ESP_ERROR_CHECK(mqtt_manager_init());

    mqtt_manager_wait_connected();

    time_sync();

    init_event_group(NULL);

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

    s_mic_queue = xQueueCreate(MIC_PCM_QUEUE_LENGTH, sizeof(mic_pcm_chunk_t));

    if (s_mic_queue == NULL ||
        xTaskCreatePinnedToCore(mic_capture_task, "mic_cap", 4096, NULL, 5, &s_mic_capture_task_handle, 1) != pdPASS ||
        xTaskCreatePinnedToCore(mic_ws_task, "mic_ws", MIC_TASK_STACK_SIZE, NULL, MIC_TASK_PRIORITY, &s_mic_task_handle, 0) != pdPASS) {
        ESP_ERROR_CHECK(ESP_ERR_NO_MEM);
    }

    if (xTaskCreate(hub_control_task, "hub_control", 6144, NULL, 5, NULL) != pdPASS) {
        ESP_ERROR_CHECK(ESP_ERR_NO_MEM);
    }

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
            &s_info_task_handle
        ) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create info task");
    }
}
