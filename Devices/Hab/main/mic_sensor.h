#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "driver/gpio.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    gpio_num_t out_io_num;                  // Например GPIO_NUM_34 (ADC1)
    gpio_num_t pwr_io_num;                  // GPIO_NUM_NC если VCC на постоянных 3V3, иначе GPIO (напр. GPIO_NUM_27)
    adc_oneshot_unit_handle_t shared_adc_handle; // Существующий handle ADC1 или NULL
    bool start_enabled;                     // true -> включить сразу при инициализации
} mic_config_t;

typedef struct {
    int dc_offset_raw;   // Среднее смещение (около ~2048 при 3.3 В)
    int peak_to_peak;    // Размах сигнала (max - min) в единицах АЦП (0..4095)
    float rms_raw;       // Среднеквадратичная амплитуда (RMS) в единицах АЦП
    uint8_t level_pct;   // Оценка громкости 0..100 %
} mic_reading_t;

esp_err_t mic_init(const mic_config_t *cfg);
void mic_deinit(void);

esp_err_t mic_set_enabled(bool enable);
bool mic_is_enabled(void);

// Enable the low-frequency interference filter during noisy peripheral activity.
// Switching is smoothed so it does not introduce clicks into the PCM stream.
void mic_set_low_frequency_filter(bool enabled);

/*
 * Снимает окно отсчётов и считает амплитуду звука.
 * Возвращает ESP_ERR_INVALID_STATE, если микрофон выключен или не инициализирован.
 */
esp_err_t mic_read_level(mic_reading_t *out);

esp_err_t mic_read_pcm16(int16_t *out_samples, size_t sample_count, uint32_t sample_rate_hz);

esp_err_t mic_capture_pcm16_16k(
    int16_t *out_samples,
    size_t max_out_samples,
    size_t raw_capture_count,
    size_t *out_count
);

#ifdef __cplusplus
}
#endif
