#include "mic_sensor.h"

#include <math.h>
#include <stdatomic.h>
#include <string.h>

#include "esp_adc/adc_continuous.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "soc/soc_caps.h"

#define MIC_PWR_SETTLE_MS       150
#define MIC_CONT_SAMPLE_RATE_HZ 128000
#define MIC_PCM_SAMPLE_RATE_HZ  16000
#define MIC_DECIMATION         (MIC_CONT_SAMPLE_RATE_HZ / MIC_PCM_SAMPLE_RATE_HZ)
#define MIC_CONT_FRAME_SIZE     1024    // 512 ADC samples = 4 ms; average 8 -> 64 PCM samples
#define MIC_CONT_STORE_BUF_SIZE (MIC_CONT_FRAME_SIZE * 12)
#define MIC_READ_TIMEOUT_MS     60

#define MIC_GAIN_MULT           8
#define MIC_RAW_LOG_INTERVAL_US 1000000LL

static const char *TAG = "mic_sensor";

static mic_config_t s_cfg;
static adc_continuous_handle_t s_cont_handle = NULL;
static bool s_adc_running = false;
static adc_unit_t s_unit = ADC_UNIT_1;
static adc_channel_t s_channel = ADC_CHANNEL_6;
static SemaphoreHandle_t s_mutex = NULL;

static atomic_bool s_initialized = false;
static atomic_bool s_enabled = false;

static float s_dc_offset = 2048.0f;
static bool s_dc_initialized = false;
static uint32_t s_raw_sum = 0;
static unsigned s_decimation_count = 0;
static atomic_bool s_low_frequency_filter = false;
static float s_filter_x1, s_filter_x2, s_filter_y1, s_filter_y2;
static float s_filter_mix = 0.0f;

static int64_t s_last_raw_log_us = 0;
static int s_log_min = 4095;
static int s_log_max = 0;
static int64_t s_log_sum = 0;
static uint32_t s_log_count = 0;
static uint32_t s_log_zeros = 0;
static uint32_t s_log_rails = 0;
static uint32_t s_log_cur_zero_run = 0;
static uint32_t s_log_max_zero_run = 0;

static __attribute__((aligned(4))) uint8_t s_dma_buf[MIC_CONT_FRAME_SIZE];

static inline int16_t clamp_int16(int32_t v)
{
    if (v > 32767) {
        return 32767;
    }
    if (v < -32768) {
        return -32768;
    }
    return (int16_t)v;
}

static void reset_stats_and_dc(void)
{
    s_dc_offset = 2048.0f;
    s_dc_initialized = false;
    s_raw_sum = 0;
    s_decimation_count = 0;
    s_filter_x1 = s_filter_x2 = s_filter_y1 = s_filter_y2 = 0.0f;
    s_filter_mix = s_low_frequency_filter ? 1.0f : 0.0f;
    s_last_raw_log_us = esp_timer_get_time();
    s_log_min = 4095;
    s_log_max = 0;
    s_log_sum = 0;
    s_log_count = 0;
    s_log_zeros = 0;
    s_log_rails = 0;
    s_log_cur_zero_run = 0;
    s_log_max_zero_run = 0;
}

static void lock_mic(void)
{
    if (s_mutex != NULL) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
    }
}

static void unlock_mic(void)
{
    if (s_mutex != NULL) {
        xSemaphoreGive(s_mutex);
    }
}

static esp_err_t apply_power_state(bool enable)
{
    if (s_cfg.pwr_io_num != GPIO_NUM_NC) {
        esp_err_t err = gpio_set_level(s_cfg.pwr_io_num, enable ? 1 : 0);
        if (err != ESP_OK) {
            return err;
        }
        if (enable && !s_enabled) {
            vTaskDelay(pdMS_TO_TICKS(MIC_PWR_SETTLE_MS));
        }
    }
    return ESP_OK;
}

static esp_err_t prepare_continuous_adc(void)
{
    if (s_cont_handle != NULL) {
        return ESP_OK;
    }

    adc_continuous_handle_cfg_t handle_cfg = {
        .max_store_buf_size = MIC_CONT_STORE_BUF_SIZE,
        .conv_frame_size = MIC_CONT_FRAME_SIZE,
        .flags.flush_pool = true, // Keep recent audio while awaiting the start feedback/connection.
    };
    esp_err_t err = adc_continuous_new_handle(&handle_cfg, &s_cont_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "adc_continuous_new_handle failed: %s", esp_err_to_name(err));
        s_cont_handle = NULL;
        return err;
    }

    adc_digi_pattern_config_t pattern = {
        .atten = ADC_ATTEN_DB_12,
        .channel = (uint8_t)s_channel,
        .unit = (uint8_t)s_unit,
        .bit_width = SOC_ADC_DIGI_MAX_BITWIDTH,
    };

    adc_continuous_config_t dig_cfg = {
        .pattern_num = 1,
        .adc_pattern = &pattern,
        .sample_freq_hz = MIC_CONT_SAMPLE_RATE_HZ,
        .conv_mode = (s_unit == ADC_UNIT_1) ? ADC_CONV_SINGLE_UNIT_1 : ADC_CONV_SINGLE_UNIT_2,
        .format = ADC_DIGI_OUTPUT_FORMAT_TYPE1,
    };

    err = adc_continuous_config(s_cont_handle, &dig_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "adc_continuous_config failed: %s", esp_err_to_name(err));
        adc_continuous_deinit(s_cont_handle);
        s_cont_handle = NULL;
        return err;
    }

    ESP_LOGI(TAG, "ADC DMA reserved: internal_free=%u largest=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    return ESP_OK;
}

static esp_err_t start_continuous_adc(void)
{
    if (s_adc_running) return ESP_OK;
    esp_err_t err = prepare_continuous_adc();
    if (err != ESP_OK) return err;
    err = adc_continuous_flush_pool(s_cont_handle);
    if (err != ESP_OK) return err;
    err = adc_continuous_start(s_cont_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "adc_continuous_start failed: %s", esp_err_to_name(err));
        return err;
    }
    s_adc_running = true;
    return ESP_OK;
}

static void stop_continuous_adc(void)
{
    if (s_cont_handle != NULL && s_adc_running) {
        adc_continuous_stop(s_cont_handle);
        s_adc_running = false;
    }
}

static void release_continuous_adc(void)
{
    stop_continuous_adc();
    if (s_cont_handle != NULL) {
        adc_continuous_deinit(s_cont_handle);
        s_cont_handle = NULL;
    }
}

esp_err_t mic_init(const mic_config_t *cfg)
{
    if (cfg == NULL || cfg->out_io_num < 0) {
        return ESP_ERR_INVALID_ARG;
    }

    if (s_initialized) {
        ESP_LOGW(TAG, "Already initialized");
        return ESP_OK;
    }

    esp_err_t err = adc_continuous_io_to_channel((int)cfg->out_io_num, &s_unit, &s_channel);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "GPIO %d is not a valid ADC pin: %s",
                 (int)cfg->out_io_num, esp_err_to_name(err));
        return err;
    }

    if (s_unit != ADC_UNIT_1) {
        ESP_LOGW(TAG, "GPIO %d belongs to ADC2 (conflicts with Wi-Fi); prefer GPIO32-39",
                 (int)cfg->out_io_num);
    }

    if (s_mutex == NULL) {
        s_mutex = xSemaphoreCreateMutex();
        if (s_mutex == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    s_cfg = *cfg;

    if (cfg->pwr_io_num != GPIO_NUM_NC) {
        gpio_config_t pwr_cfg = {
            .pin_bit_mask = 1ULL << cfg->pwr_io_num,
            .mode = GPIO_MODE_OUTPUT,
            .pull_up_en = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        err = gpio_config(&pwr_cfg);
        if (err != ESP_OK) {
            goto fail;
        }
        gpio_set_level(cfg->pwr_io_num, 0);
    }

    // Reserve ADC/DMA before Wi-Fi, display framebuffer and voice tasks fragment
    // internal RAM. Keep this handle while disabled; only start/stop conversions.
    err = prepare_continuous_adc();
    if (err != ESP_OK) goto fail;
    s_initialized = true;
    s_enabled = false;
    reset_stats_and_dc();

    if (cfg->start_enabled) {
        err = mic_set_enabled(true);
        if (err != ESP_OK) {
            goto fail;
        }
    }

    ESP_LOGI(TAG, "Initialized on GPIO%d (DMA ADC unit=%d ch=%d @ %d Hz), pwr_pin=%d, enabled=%d",
             (int)cfg->out_io_num, (int)s_unit + 1, (int)s_channel,
             MIC_CONT_SAMPLE_RATE_HZ, (int)cfg->pwr_io_num, (int)s_enabled);

    return ESP_OK;

fail:
    s_initialized = false;
    s_enabled = false;
    release_continuous_adc();

    if (s_mutex != NULL) {
        vSemaphoreDelete(s_mutex);
        s_mutex = NULL;
    }

    return err;
}

void mic_deinit(void)
{
    s_enabled = false;
    lock_mic();

    if (s_initialized) {
        release_continuous_adc();
        if (s_cfg.pwr_io_num != GPIO_NUM_NC) {
            gpio_set_level(s_cfg.pwr_io_num, 0);
        }
    }

    s_initialized = false;
    unlock_mic();

    if (s_mutex != NULL) {
        vSemaphoreDelete(s_mutex);
        s_mutex = NULL;
    }
}

esp_err_t mic_set_enabled(bool enable)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    if (!enable) {
        // Сигнализируем задаче захвата до взятия s_mutex, чтобы она вышла из цикла чтения
        s_enabled = false;
    }

    lock_mic();

    esp_err_t err = ESP_OK;
    if (enable) {
        err = apply_power_state(true);
        if (err == ESP_OK) {
            err = start_continuous_adc();
        }
        if (err == ESP_OK) {
            reset_stats_and_dc();
            s_enabled = true;
            ESP_LOGI(TAG, "Microphone ENABLED (DMA %d Hz)", MIC_CONT_SAMPLE_RATE_HZ);
        } else {
            stop_continuous_adc();
            (void)apply_power_state(false);
            s_enabled = false;
        }
    } else {
        stop_continuous_adc();
        err = apply_power_state(false);
        reset_stats_and_dc();
        s_enabled = false;
        ESP_LOGI(TAG, "Microphone DISABLED");
    }

    unlock_mic();
    return err;
}

bool mic_is_enabled(void)
{
    return s_initialized && s_enabled;
}

void mic_set_low_frequency_filter(bool enabled)
{
    s_low_frequency_filter = enabled;
}

esp_err_t mic_read_level(mic_reading_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t mic_read_pcm16(int16_t *out_samples, size_t sample_count, uint32_t sample_rate_hz)
{
    (void)out_samples;
    (void)sample_count;
    (void)sample_rate_hz;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t mic_capture_pcm16_16k(
    int16_t *out_samples,
    size_t max_out_samples,
    size_t raw_capture_count,
    size_t *out_count)
{
    (void)raw_capture_count;

    if (out_samples == NULL || out_count == NULL || max_out_samples == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_count = 0;

    if (!s_initialized || !s_enabled) {
        return ESP_ERR_INVALID_STATE;
    }

    size_t max_bytes = max_out_samples * MIC_DECIMATION * SOC_ADC_DIGI_RESULT_BYTES;
    uint32_t read_len = sizeof(s_dma_buf);
    if (max_bytes < (size_t)read_len) {
        read_len = (uint32_t)max_bytes;
    }
    read_len -= read_len % SOC_ADC_DIGI_RESULT_BYTES;
    if (read_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    uint32_t ret_num = 0;
    esp_err_t err = ESP_ERR_INVALID_STATE;

    lock_mic();
    if (s_enabled && s_cont_handle != NULL) {
        err = adc_continuous_read(s_cont_handle, s_dma_buf, read_len, &ret_num, MIC_READ_TIMEOUT_MS);
    }
    if (err != ESP_OK) {
        unlock_mic();
        return err;
    }

    size_t out_idx = 0;

    for (uint32_t off = 0; off + SOC_ADC_DIGI_RESULT_BYTES <= ret_num; off += SOC_ADC_DIGI_RESULT_BYTES) {
        adc_digi_output_data_t item;
        memcpy(&item, &s_dma_buf[off], sizeof(item));

        if (item.type1.channel != (uint16_t)s_channel) {
            continue;
        }

        int raw = (int)item.type1.data;
        if (raw < 0) {
            raw = 0;
        } else if (raw > 4095) {
            raw = 4095;
        }

        if (raw <= 10) {
            s_log_zeros++;
            s_log_cur_zero_run++;
            if (s_log_cur_zero_run > s_log_max_zero_run) {
                s_log_max_zero_run = s_log_cur_zero_run;
            }
        } else {
            s_log_cur_zero_run = 0;
            if (raw >= 4085) {
                s_log_rails++;
            }
        }

        if (raw < s_log_min) {
            s_log_min = raw;
        }
        if (raw > s_log_max) {
            s_log_max = raw;
        }
        s_log_sum += raw;
        s_log_count++;

        // Oversample before converting to PCM: averaging independent ADC
        // readings reduces input noise without amplifying it along with speech.
        s_raw_sum += (uint32_t)raw;
        if (++s_decimation_count < MIC_DECIMATION) continue;
        float avg_raw = (float)s_raw_sum / MIC_DECIMATION;
        s_raw_sum = 0;
        s_decimation_count = 0;

        if (!s_dc_initialized) {
            s_dc_offset = avg_raw;
            s_dc_initialized = true;
        }
        s_dc_offset = s_dc_offset * 0.995f + avg_raw * 0.005f;

        float centered_raw = avg_raw - s_dc_offset;
        // 150 Hz, second-order Butterworth high-pass at 16 kHz. Bench
        // measurements found a strong ~65 Hz disturbance during panel refresh.
        // Maintain history continuously, and crossfade over 50 ms when toggled.
        float filtered = 0.95920315f * centered_raw - 1.91840630f * s_filter_x1 +
                         0.95920315f * s_filter_x2 + 1.91674122f * s_filter_y1 -
                         0.92007138f * s_filter_y2;
        s_filter_x2 = s_filter_x1; s_filter_x1 = centered_raw;
        s_filter_y2 = s_filter_y1; s_filter_y1 = filtered;
        if (s_low_frequency_filter) {
            s_filter_mix = fminf(1.0f, s_filter_mix + 0.00125f);
        } else {
            s_filter_mix = fmaxf(0.0f, s_filter_mix - 0.00125f);
        }
        int32_t centered = (int32_t)lroundf(centered_raw +
                                          s_filter_mix * (filtered - centered_raw));
        out_samples[out_idx++] = clamp_int16(centered * MIC_GAIN_MULT);

        if (out_idx >= max_out_samples) {
            break;
        }
    }

    int64_t now_us = esp_timer_get_time();
    if (s_log_count > 0 && (now_us - s_last_raw_log_us) >= MIC_RAW_LOG_INTERVAL_US) {
        int raw_avg = (int)(s_log_sum / (int64_t)s_log_count);
        ESP_LOGI(TAG,
                 "DMA RAW (128k->16k): min=%d max=%d avg=%d p2p=%d zeros=%u (max_run=%u) rails=%u n=%u",
                 s_log_min, s_log_max, raw_avg, s_log_max - s_log_min,
                 (unsigned)s_log_zeros, (unsigned)s_log_max_zero_run,
                 (unsigned)s_log_rails, (unsigned)s_log_count);

        s_last_raw_log_us = now_us;
        s_log_min = 4095;
        s_log_max = 0;
        s_log_sum = 0;
        s_log_count = 0;
        s_log_zeros = 0;
        s_log_rails = 0;
        s_log_max_zero_run = 0;
    }

    *out_count = out_idx;
    // Stop/restart also resets the decimator and DC filter. Keep that state
    // protected until this entire frame has been converted.
    unlock_mic();
    return ESP_OK;
}
