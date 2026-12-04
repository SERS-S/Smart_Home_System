#include <stdio.h>
#include <stdint.h>
#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <string.h>
#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"

#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_idf_version.h"
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 0, 0)
#include "esp_adc/adc_oneshot.h"
#else
#include "driver/adc.h"
#endif

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_rom_sys.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "cJSON.h"

#include "wifi_manager.h"
#include "mqtt_manager.h"
#include "button.h"
#include "control.h"
#include "time_sync.h"
#include "info.h"

static const char *TAG = "motor_controller";

/* ================= Идентификация и MQTT топики ================= */
#define DEVICE_ID               "motor_01"
#define FIRMWARE_VERSION        0.1

#define MQTT_TOPIC_CMD_UP       "motor/home/command/up"
#define MQTT_TOPIC_CMD_DOWN     "motor/home/command/down"
#define MQTT_TOPIC_FEEDBACK     "motor/home/command/feedback"
#define MQTT_TOPIC_INFO         "motor/home/info"
#define MQTT_TOPIC_SIGNAL       "motor/home/signal"

/* ================= Распиновка ESP32 <-> TMC2209 ================= */
#define LED_BUILTIN             GPIO_NUM_2

#define TMC_PIN_EN              GPIO_NUM_25
#define TMC_PIN_STEP            GPIO_NUM_26
#define TMC_PIN_DIR             GPIO_NUM_27

#define TMC_UART_NUM            UART_NUM_2
#define TMC_UART_TX_PIN         GPIO_NUM_17
#define TMC_UART_RX_PIN         GPIO_NUM_16
#define TMC_UART_BAUD           115200
#define TMC_SLAVE_ADDR          0x00

/* ================= Параметры тока и мотора JK42HM34-1334A ================= */
#define TMC_RSENSE_OHM          0.11f
#define MOTOR_IRUN_MA_RMS       720
#define MOTOR_IHOLD_MA_RMS      170
#define MOTOR_IHOLDDELAY        6
#define DISABLE_DRIVER_WHEN_IDLE 1

/* JK42HM34-1334A: 0.9°/шаг = 400 полных шагов/об. При 8 микрошагах (+интерполяция 256) = 3200 мкшагов/об */
#define MICROSTEPS_MRES         5
#define STEPS_PER_REV           (400 * 8)
#define TOTAL_TRAVEL_STEPS      (STEPS_PER_REV * 5)

#define STEP_DELAY_MIN_US       450
#define STEP_DELAY_MAX_US       1600
#define RAMP_STEPS              400
#define DIR_UP_LEVEL            1

/* ================= Батарея (АЦП на GPIO 34) ================= */
#define BAT_ADC_ENABLED         0
#define BAT_ADC_CHANNEL         ADC_CHANNEL_6
#define BAT_DIVIDER_RATIO       4.0f
#define BAT_MIN_MV              6000
#define BAT_MAX_MV              8400

/* ================= Регистры TMC2209 ================= */
#define TMC_REG_GCONF           0x00
#define TMC_REG_IFCNT           0x02
#define TMC_REG_IHOLD_IRUN      0x10
#define TMC_REG_TPOWERDOWN      0x11
#define TMC_REG_CHOPCONF        0x6C
#define TMC_REG_PWMCONF         0x70

/* ================= NVS ================= */
#define NVS_NAMESPACE           "motor_cfg"
#define NVS_KEY_LEVEL           "level"

typedef struct {
    uint64_t operation_id;
    int32_t target_level;
    bool is_up_cmd;
} motor_cmd_t;

static QueueHandle_t s_cmd_queue = NULL;
static SemaphoreHandle_t s_move_done_sem = NULL;
static SemaphoreHandle_t s_state_mutex = NULL;
static SemaphoreHandle_t s_operation_mutex = NULL;
#define MOTOR_OPERATION_HISTORY 32
typedef struct {
    uint64_t id;
    int32_t target_level;
    bool is_up_cmd;
    bool pending;
} motor_operation_t;
static motor_operation_t s_operations[MOTOR_OPERATION_HISTORY];
static size_t s_operation_cursor;

// MQTT retries must not enqueue the same physical movement more than once.
static int remember_operation(const motor_cmd_t *cmd)
{
    xSemaphoreTake(s_operation_mutex, portMAX_DELAY);
    int result = -1;
    for (size_t i = 0; i < MOTOR_OPERATION_HISTORY; ++i) {
        if (s_operations[i].id == cmd->operation_id) {
            result = s_operations[i].target_level == cmd->target_level &&
                     s_operations[i].is_up_cmd == cmd->is_up_cmd ? 0 : -2;
            goto done;
        }
    }
    for (size_t i = 0; i < MOTOR_OPERATION_HISTORY; ++i) {
        size_t slot = (s_operation_cursor + i) % MOTOR_OPERATION_HISTORY;
        if (!s_operations[slot].pending) {
            s_operations[slot] = (motor_operation_t){cmd->operation_id, cmd->target_level, cmd->is_up_cmd, true};
            s_operation_cursor = (slot + 1) % MOTOR_OPERATION_HISTORY;
            result = 1;
            break;
        }
    }
done:
    xSemaphoreGive(s_operation_mutex);
    return result;
}

static void finish_operation(uint64_t id)
{
    xSemaphoreTake(s_operation_mutex, portMAX_DELAY);
    for (size_t i = 0; i < MOTOR_OPERATION_HISTORY; ++i) {
        if (s_operations[i].id == id) { s_operations[i].pending = false; break; }
    }
    xSemaphoreGive(s_operation_mutex);
}
static esp_timer_handle_t s_step_timer = NULL;

static volatile int32_t s_current_steps = 0;
static volatile int32_t s_current_level = 0;
static volatile bool s_control_ready = false;

static volatile int32_t s_step_dir = 1;
static volatile int32_t s_steps_total = 0;
static volatile int32_t s_steps_done = 0;

#if BAT_ADC_ENABLED && (ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 0, 0))
static adc_oneshot_unit_handle_t s_adc_handle = NULL;
#endif

static void load_saved_level(void)
{
    nvs_handle_t handle;
    int32_t level = 0;

    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
        if (nvs_get_i32(handle, NVS_KEY_LEVEL, &level) == ESP_OK) {
            if (level < 0) level = 0;
            if (level > 100) level = 100;
        }
        nvs_close(handle);
    }

    s_current_level = level;
    s_current_steps = (int32_t)(((int64_t)level * TOTAL_TRAVEL_STEPS) / 100);
    ESP_LOGI(TAG, "Restored position: level=%ld%% (%ld steps)",
             (long)s_current_level, (long)s_current_steps);
}

static void save_level_to_nvs(int32_t level)
{
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK) {
        nvs_set_i32(handle, NVS_KEY_LEVEL, level);
        nvs_commit(handle);
        nvs_close(handle);
    }
}

static const char *get_state_string(int32_t level)
{
    return (level >= 50) ? "up" : "down";
}

static void battery_adc_init(void)
{
#if BAT_ADC_ENABLED
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 0, 0)
    adc_oneshot_unit_init_cfg_t unit_cfg = {
        .unit_id = ADC_UNIT_1,
    };
    if (adc_oneshot_new_unit(&unit_cfg, &s_adc_handle) == ESP_OK) {
        adc_oneshot_chan_cfg_t chan_cfg = {
            .bitwidth = ADC_BITWIDTH_DEFAULT,
            .atten = ADC_ATTEN_DB_12,
        };
        adc_oneshot_config_channel(s_adc_handle, BAT_ADC_CHANNEL, &chan_cfg);
    }
#else
    adc1_config_width(ADC_WIDTH_BIT_12);
    adc1_config_channel_atten(ADC1_CHANNEL_6, ADC_ATTEN_DB_11);
#endif
#endif
}

static int read_battery_mv(void)
{
#if BAT_ADC_ENABLED
    int raw = 0;
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 0, 0)
    if (s_adc_handle != NULL) {
        adc_oneshot_read(s_adc_handle, BAT_ADC_CHANNEL, &raw);
    }
#else
    raw = adc1_get_raw(ADC1_CHANNEL_6);
#endif
    float adc_mv = ((float)raw / 4095.0f) * 3300.0f;
    return (int)(adc_mv * BAT_DIVIDER_RATIO);
#else
    return 0;
#endif
}

static int calc_battery_percent(int mv)
{
    if (mv <= 0) return 0;
    if (mv <= BAT_MIN_MV) return 0;
    if (mv >= BAT_MAX_MV) return 100;
    return ((mv - BAT_MIN_MV) * 100) / (BAT_MAX_MV - BAT_MIN_MV);
}

static uint8_t tmc2209_crc8(const uint8_t *data, size_t len)
{
    uint8_t crc = 0;
    for (size_t i = 0; i < len; i++) {
        uint8_t current_byte = data[i];
        for (int j = 0; j < 8; j++) {
            if ((crc >> 7) ^ (current_byte & 0x01)) {
                crc = (uint8_t)((crc << 1) ^ 0x07);
            } else {
                crc = (uint8_t)(crc << 1);
            }
            current_byte >>= 1;
        }
    }
    return crc;
}

static esp_err_t tmc2209_write_reg(uint8_t reg, uint32_t value)
{
    uint8_t frame[8];
    frame[0] = 0x05;
    frame[1] = TMC_SLAVE_ADDR;
    frame[2] = reg | 0x80;
    frame[3] = (uint8_t)((value >> 24) & 0xFF);
    frame[4] = (uint8_t)((value >> 16) & 0xFF);
    frame[5] = (uint8_t)((value >> 8) & 0xFF);
    frame[6] = (uint8_t)(value & 0xFF);
    frame[7] = tmc2209_crc8(frame, 7);

    uart_flush_input(TMC_UART_NUM);
    int written = uart_write_bytes(TMC_UART_NUM, frame, sizeof(frame));
    if (written != sizeof(frame)) {
        return ESP_FAIL;
    }
    uart_wait_tx_done(TMC_UART_NUM, pdMS_TO_TICKS(50));
    esp_rom_delay_us(300);
    uart_flush_input(TMC_UART_NUM);
    return ESP_OK;
}

static esp_err_t tmc2209_read_reg(uint8_t reg, uint32_t *out_val, int *out_rx_len)
{
    uint8_t req[4];
    req[0] = 0x05;
    req[1] = TMC_SLAVE_ADDR;
    req[2] = reg & 0x7F;
    req[3] = tmc2209_crc8(req, 3);

    uart_flush_input(TMC_UART_NUM);
    uart_write_bytes(TMC_UART_NUM, req, sizeof(req));
    uart_wait_tx_done(TMC_UART_NUM, pdMS_TO_TICKS(50));

    uint8_t rx[24] = {0};
    int len = uart_read_bytes(TMC_UART_NUM, rx, sizeof(rx), pdMS_TO_TICKS(50));
    if (out_rx_len) {
        *out_rx_len = len;
    }
    if (len < 8) {
        return ESP_ERR_TIMEOUT;
    }

    for (int i = 0; i <= len - 8; i++) {
        if (rx[i] == 0x05 && rx[i + 1] == 0xFF && rx[i + 2] == (reg & 0x7F)) {
            if (tmc2209_crc8(&rx[i], 7) == rx[i + 7]) {
                *out_val = ((uint32_t)rx[i + 3] << 24) |
                           ((uint32_t)rx[i + 4] << 16) |
                           ((uint32_t)rx[i + 5] << 8)  |
                           ((uint32_t)rx[i + 6]);
                return ESP_OK;
            }
        }
    }

    return ESP_ERR_INVALID_RESPONSE;
}

static uint8_t ma_rms_to_cs(uint16_t ma_rms)
{
    float i_rms = (float)ma_rms / 1000.0f;
    float cs_f = (32.0f * 1.41421356f * i_rms * (TMC_RSENSE_OHM + 0.02f)) / 0.325f - 1.0f;
    int cs = (int)(cs_f + 0.5f);
    if (cs < 0) cs = 0;
    if (cs > 31) cs = 31;
    return (uint8_t)cs;
}

static void tmc2209_set_current(uint16_t irun_ma, uint16_t ihold_ma, uint8_t ihold_delay)
{
    uint8_t irun = ma_rms_to_cs(irun_ma);
    uint8_t ihold = ma_rms_to_cs(ihold_ma);
    uint32_t reg_val = ((uint32_t)(ihold_delay & 0x0F) << 16) |
                       ((uint32_t)(irun & 0x1F) << 8) |
                       (uint32_t)(ihold & 0x1F);

    tmc2209_write_reg(TMC_REG_IHOLD_IRUN, reg_val);
    ESP_LOGI(TAG, "TMC2209 current configured: IRUN=%u (~%u mA RMS), IHOLD=%u (~%u mA RMS)",
             irun, irun_ma, ihold, ihold_ma);
}

static void tmc2209_configure_registers(void)
{
    uint32_t ifcnt_before = 0, ifcnt_after = 0;
    int rx_len = 0;
    esp_err_t err = tmc2209_read_reg(TMC_REG_IFCNT, &ifcnt_before, &rx_len);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "TMC2209 UART read failed (%s, RX bytes=%d). Check PDN_UART, CLK->GND & resistor!",
                 esp_err_to_name(err), rx_len);
    }

    tmc2209_write_reg(TMC_REG_GCONF, (1U << 8) | (1U << 7) | (1U << 6));
    uint32_t chopconf = (1U << 28) | ((uint32_t)(MICROSTEPS_MRES & 0x0F) << 24) | 0x00010053U;
    tmc2209_write_reg(TMC_REG_CHOPCONF, chopconf);
    tmc2209_set_current(MOTOR_IRUN_MA_RMS, MOTOR_IHOLD_MA_RMS, MOTOR_IHOLDDELAY);
    tmc2209_write_reg(TMC_REG_TPOWERDOWN, 20);
    tmc2209_write_reg(TMC_REG_PWMCONF, 0xC10D0024U);

    if (tmc2209_read_reg(TMC_REG_IFCNT, &ifcnt_after, &rx_len) == ESP_OK) {
        ESP_LOGI(TAG, "TMC2209 UART OK (IFCNT: %lu -> %lu)",
                 (unsigned long)ifcnt_before, (unsigned long)ifcnt_after);
    }
}

static void tmc2209_init(void)
{
    gpio_reset_pin(TMC_PIN_EN);
    gpio_reset_pin(TMC_PIN_STEP);
    gpio_reset_pin(TMC_PIN_DIR);

    gpio_set_direction(TMC_PIN_EN, GPIO_MODE_OUTPUT);
    gpio_set_direction(TMC_PIN_STEP, GPIO_MODE_OUTPUT);
    gpio_set_direction(TMC_PIN_DIR, GPIO_MODE_OUTPUT);

    gpio_set_level(TMC_PIN_EN, 1);
    gpio_set_level(TMC_PIN_STEP, 0);
    gpio_set_level(TMC_PIN_DIR, 0);

    uart_config_t uart_cfg = {
        .baud_rate = TMC_UART_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity    = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 0, 0)
        .source_clk = UART_SCLK_DEFAULT,
#else
        .source_clk = UART_SCLK_APB,
#endif
    };
    ESP_ERROR_CHECK(uart_driver_install(TMC_UART_NUM, 256, 0, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(TMC_UART_NUM, &uart_cfg));
    ESP_ERROR_CHECK(uart_set_pin(TMC_UART_NUM, TMC_UART_TX_PIN, TMC_UART_RX_PIN,
                                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));

    tmc2209_configure_registers();

#if !DISABLE_DRIVER_WHEN_IDLE
    gpio_set_level(TMC_PIN_EN, 0);
#endif
}

static uint32_t calc_step_delay_us(int32_t done, int32_t total)
{
    int32_t ramp = RAMP_STEPS;
    if (ramp > total / 2) {
        ramp = total / 2;
    }
    if (ramp <= 0) {
        return STEP_DELAY_MIN_US;
    }

    int32_t dist_from_edge = done;
    int32_t remain = total - done - 1;
    if (remain < dist_from_edge) {
        dist_from_edge = remain;
    }

    if (dist_from_edge >= ramp) {
        return STEP_DELAY_MIN_US;
    }

    int32_t span = STEP_DELAY_MAX_US - STEP_DELAY_MIN_US;
    return (uint32_t)(STEP_DELAY_MAX_US - (span * dist_from_edge) / ramp);
}

static void step_timer_cb(void *arg)
{
    (void)arg;

    if (s_steps_done >= s_steps_total) {
        xSemaphoreGive(s_move_done_sem);
        return;
    }

    gpio_set_level(TMC_PIN_STEP, 1);
    esp_rom_delay_us(4);
    gpio_set_level(TMC_PIN_STEP, 0);

    s_current_steps += s_step_dir;
    s_steps_done++;

    if (s_steps_done >= s_steps_total) {
        xSemaphoreGive(s_move_done_sem);
        return;
    }

    uint32_t next_delay = calc_step_delay_us(s_steps_done, s_steps_total);
    esp_timer_start_once(s_step_timer, next_delay);
}

static void move_to_level(int32_t target_level)
{
    if (target_level < 0) target_level = 0;
    if (target_level > 100) target_level = 100;

    int32_t target_steps = (int32_t)(((int64_t)target_level * TOTAL_TRAVEL_STEPS) / 100);
    int32_t delta = target_steps - s_current_steps;

    if (delta == 0) {
        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
        s_current_level = target_level;
        xSemaphoreGive(s_state_mutex);
        save_level_to_nvs(target_level);
        return;
    }

    bool moving_up = (delta > 0);
    s_step_dir = moving_up ? 1 : -1;
    s_steps_total = moving_up ? delta : -delta;
    s_steps_done = 0;

    gpio_set_level(TMC_PIN_DIR, moving_up ? DIR_UP_LEVEL : !DIR_UP_LEVEL);
    gpio_set_level(TMC_PIN_EN, 0);
    esp_rom_delay_us(150);

    xSemaphoreTake(s_move_done_sem, 0);

    ESP_LOGI(TAG, "Moving %s: %ld%% -> %ld%% (%ld microsteps)",
             moving_up ? "UP" : "DOWN",
             (long)s_current_level,
             (long)target_level,
             (long)s_steps_total);

    ESP_ERROR_CHECK(esp_timer_start_once(s_step_timer, STEP_DELAY_MAX_US));
    xSemaphoreTake(s_move_done_sem, portMAX_DELAY);

#if DISABLE_DRIVER_WHEN_IDLE
    vTaskDelay(pdMS_TO_TICKS(50));
    gpio_set_level(TMC_PIN_EN, 1);
#endif

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    s_current_level = target_level;
    xSemaphoreGive(s_state_mutex);

    save_level_to_nvs(target_level);
}

static void publish_feedback(uint64_t operation_id, bool completed)
{
    char payload[80];
    int length = snprintf(payload, sizeof(payload),
                          "{\"operation_id\":%" PRIu64 ",\"completed\":%s}",
                          operation_id, completed ? "true" : "false");
    if (length < 0 || (size_t)length >= sizeof(payload)) {
        ESP_LOGE(TAG, "Failed to format feedback");
        return;
    }
    int msg_id = mqtt_manager_enqueue(MQTT_TOPIC_FEEDBACK, payload);
    if (msg_id >= 0) {
        ESP_LOGI(TAG, "Feedback -> %s: %s", MQTT_TOPIC_FEEDBACK, payload);
    } else {
        ESP_LOGE(TAG, "Failed to publish feedback");
    }
}

static void publish_motor_info(void)
{
    if (!mqtt_manager_is_connected() || !bits_is_set()) return;

    int32_t level_copy = 0;
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    level_copy = s_current_level;
    xSemaphoreGive(s_state_mutex);

    int bat_mv = read_battery_mv();
    int bat_pct = calc_battery_percent(bat_mv);

    cJSON *root = cJSON_CreateObject();
    if (!root) return;

    cJSON_AddStringToObject(root, "device_id", DEVICE_ID);
    cJSON_AddStringToObject(root, "state", get_state_string(level_copy));
    cJSON_AddNumberToObject(root, "level", level_copy);
    cJSON_AddNumberToObject(root, "battery_mv", bat_mv);
    cJSON_AddNumberToObject(root, "battery", bat_pct);
    cJSON_AddNumberToObject(root, "firmware_version", FIRMWARE_VERSION);

    char *payload = cJSON_PrintUnformatted(root);
    if (payload) {
        int msg_id = mqtt_manager_publish(MQTT_TOPIC_INFO, payload, 1, 0);
        if (msg_id >= 0) {
            ESP_LOGI(TAG, "Info -> %s: %s", MQTT_TOPIC_INFO, payload);
        }
        cJSON_free(payload);
    }
    cJSON_Delete(root);
}

static void publish_signal(const char *signal_str)
{
    if (!mqtt_manager_is_connected()) return;

    cJSON *root = cJSON_CreateObject();
    if (!root) return;

    cJSON_AddStringToObject(root, "signal", signal_str);
    char *payload = cJSON_PrintUnformatted(root);
    if (payload) {
        mqtt_manager_publish(MQTT_TOPIC_SIGNAL, payload, 1, 1);
        cJSON_free(payload);
    }
    cJSON_Delete(root);
}

static void publish_connect(void)
{
    publish_signal("connect");
    gpio_set_level(LED_BUILTIN, 1);
}

static void publish_disconnect(void)
{
    publish_signal("disconnect");
    gpio_set_level(LED_BUILTIN, 0);
}

static void on_mqtt_connection(bool connected)
{
    if (connected) {
        ESP_LOGI(TAG, "MQTT connected, subscribing to command topics...");
        mqtt_manager_subscribe(MQTT_TOPIC_CMD_UP, 1);
        mqtt_manager_subscribe(MQTT_TOPIC_CMD_DOWN, 1);
        if (s_control_ready && bits_is_set()) {
            publish_connect();
        }
    } else {
        ESP_LOGW(TAG, "MQTT disconnected");
        gpio_set_level(LED_BUILTIN, 0);
    }
}

static void on_mqtt_message(const char *topic,
                            const char *data,
                            size_t data_len,
                            bool retained)
{
    if (!topic || !data || data_len == 0) {
        return;
    }

    if (retained) {
        ESP_LOGW(TAG, "Ignoring retained command on %s", topic);
        return;
    }

    bool is_up = (strcmp(topic, MQTT_TOPIC_CMD_UP) == 0);
    bool is_down = (strcmp(topic, MQTT_TOPIC_CMD_DOWN) == 0);
    if (!is_up && !is_down) {
        return;
    }

    char *buf = malloc(data_len + 1);
    if (!buf) {
        ESP_LOGE(TAG, "Out of memory parsing MQTT payload");
        return;
    }
    memcpy(buf, data, data_len);
    buf[data_len] = '\0';

    cJSON *root = cJSON_Parse(buf);
    free(buf);
    if (!root) {
        ESP_LOGE(TAG, "Invalid JSON on topic %s", topic);
        return;
    }

    cJSON *op_item = cJSON_GetObjectItemCaseSensitive(root, "operation_id");
    cJSON *lvl_item = cJSON_GetObjectItemCaseSensitive(root, "level");

    if (!cJSON_IsNumber(op_item) || op_item->valuedouble < 1 ||
        op_item->valuedouble > 9007199254740991.0 ||
        floor(op_item->valuedouble) != op_item->valuedouble) {
        ESP_LOGE(TAG, "Invalid operation_id in payload");
        cJSON_Delete(root);
        return;
    }

    motor_cmd_t cmd = {
        .operation_id = (uint64_t)op_item->valuedouble,
        .target_level = is_up ? 100 : 0,
        .is_up_cmd = is_up,
    };

    if (cJSON_IsNumber(lvl_item)) {
        int lvl = lvl_item->valueint;
        if (lvl < 0) lvl = 0;
        if (lvl > 100) lvl = 100;
        cmd.target_level = lvl;
    }

    cJSON_Delete(root);

    int known = remember_operation(&cmd);
    if (known != 1) {
        if (known < 0) ESP_LOGW(TAG, "Cannot accept operation_id=%" PRIu64 " (reason=%d)", cmd.operation_id, known);
        return;
    }
    if (xQueueSend(s_cmd_queue, &cmd, 0) != pdPASS) {
        ESP_LOGW(TAG, "Command queue full, dropping operation_id=%" PRIu64, cmd.operation_id);
        finish_operation(cmd.operation_id);
        publish_feedback(cmd.operation_id, false);
    }
}

static void motor_task(void *arg)
{
    (void)arg;
    motor_cmd_t cmd;

    while (1) {
        if (xQueueReceive(s_cmd_queue, &cmd, portMAX_DELAY) == pdPASS) {
            if (!s_control_ready || !bits_is_set()) {
                ESP_LOGW(TAG, "Device disabled via button, ignoring operation_id=%" PRIu64, cmd.operation_id);
                finish_operation(cmd.operation_id);
                publish_feedback(cmd.operation_id, false);
                continue;
            }
            move_to_level(cmd.target_level);
            finish_operation(cmd.operation_id);
            publish_feedback(cmd.operation_id, true);
            publish_motor_info();
        }
    }
}

static TaskHandle_t s_info_task_handle;
static void on_info_request(void)
{
    if (s_info_task_handle != NULL) xTaskNotifyGive(s_info_task_handle);
}

static void info_task(void *arg)
{
    (void)arg;

    while (1) {
        wait_bits();
        TickType_t period_start = xTaskGetTickCount();
        publish_motor_info();
        (void)period_start;
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(INFO_PERIOD_MS));
    }
}

static void button_task(void *arg)
{
    (void)arg;

    while (1) {
        do_control(
            button_is_pressed,
            publish_disconnect,
            publish_connect
        );
    }
}

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
        ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ESP_LOGI(TAG, "Starting stepper motor controller (%s)", DEVICE_ID);

    s_cmd_queue = xQueueCreate(8, sizeof(motor_cmd_t));
    s_move_done_sem = xSemaphoreCreateBinary();
    s_state_mutex = xSemaphoreCreateMutex();
    s_operation_mutex = xSemaphoreCreateMutex();
    configASSERT(s_cmd_queue && s_move_done_sem && s_state_mutex && s_operation_mutex);

    const esp_timer_create_args_t timer_args = {
        .callback = &step_timer_cb,
        .name = "stepper_step_timer",
    };
    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &s_step_timer));

    load_saved_level();
    tmc2209_init();
    battery_adc_init();
    button_init();

    gpio_reset_pin(LED_BUILTIN);
    gpio_set_direction(LED_BUILTIN, GPIO_MODE_OUTPUT);
    gpio_set_level(LED_BUILTIN, 0);

    ESP_ERROR_CHECK(wifi_manager_init());
    wifi_manager_wait_connected();

    mqtt_manager_set_last_will(MQTT_TOPIC_SIGNAL, "{\"signal\":\"disconnect\"}");
    mqtt_manager_set_message_callback(on_mqtt_message);
    mqtt_manager_set_connection_callback(on_mqtt_connection);

    mqtt_manager_set_info_request_callback(on_info_request);
    ESP_ERROR_CHECK(mqtt_manager_init());
    mqtt_manager_wait_connected();

    mqtt_manager_subscribe(MQTT_TOPIC_CMD_UP, 1);
    mqtt_manager_subscribe(MQTT_TOPIC_CMD_DOWN, 1);

    time_sync();
    init_event_group(publish_connect);
    s_control_ready = true;

    xTaskCreate(motor_task, "motor_task", 4096, NULL, 6, NULL);
    xTaskCreate(button_task, "button_task", 4096, NULL, 5, NULL);
    xTaskCreate(info_task, "info_task", 4096, NULL, 5, &s_info_task_handle);
}
