
#include "epaper_display.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#include "driver/spi_master.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define EPD_SPI_HOST            SPI3_HOST
#define EPD_SPI_CLOCK_HZ        (4 * 1000 * 1000)
#define EPD_BUSY_TIMEOUT_MS     30000
#define EPD_SPI_MAX_TRANSFER    EPAPER_BUF_BYTES

static const char *TAG = "epaper";

static epaper_config_t s_cfg;
static spi_device_handle_t s_spi = NULL;
#define FB_CHUNK_SIZE 4000
#define FB_CHUNKS ((EPAPER_BUF_BYTES + FB_CHUNK_SIZE - 1) / FB_CHUNK_SIZE)
static uint8_t *s_fb[FB_CHUNKS];
static SemaphoreHandle_t s_mutex = NULL;

static bool s_initialized = false;
static bool s_bus_owned = false;
static bool s_asleep = false;

/* -------------------------------------------------------------------------- */
/* Synchronization                                                            */
/* -------------------------------------------------------------------------- */

static void lock_display(void)
{
    if (s_mutex != NULL) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
    }
}

static void unlock_display(void)
{
    if (s_mutex != NULL) {
        xSemaphoreGive(s_mutex);
    }
}

/* -------------------------------------------------------------------------- */
/* GPIO                                                                        */
/* -------------------------------------------------------------------------- */

static esp_err_t configure_gpio(const epaper_config_t *cfg)
{
    gpio_config_t output_cfg = {
        .pin_bit_mask =
            (1ULL << cfg->dc_io_num) |
            (1ULL << cfg->rst_io_num) |
            (1ULL << cfg->pwr_io_num),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };

    esp_err_t err = gpio_config(&output_cfg);
    if (err != ESP_OK) {
        return err;
    }

    gpio_config_t input_cfg = {
        .pin_bit_mask = 1ULL << cfg->busy_io_num,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };

    err = gpio_config(&input_cfg);
    if (err != ESP_OK) {
        return err;
    }

    gpio_set_level(cfg->pwr_io_num, 1);
    gpio_set_level(cfg->dc_io_num, 1);
    gpio_set_level(cfg->rst_io_num, 1);

    return ESP_OK;
}

/* -------------------------------------------------------------------------- */
/* SPI                                                                         */
/* -------------------------------------------------------------------------- */

static esp_err_t spi_write(const uint8_t *data, size_t len)
{
    if (s_spi == NULL || data == NULL || len == 0) {
        return ESP_ERR_INVALID_STATE;
    }

    spi_transaction_t trans = {
        .length = len * 8,
        .tx_buffer = data,
    };

    return spi_device_polling_transmit(s_spi, &trans);
}

static esp_err_t send_command(uint8_t command)
{
    gpio_set_level(s_cfg.dc_io_num, 0);
    return spi_write(&command, 1);
}

static esp_err_t send_data(uint8_t data)
{
    gpio_set_level(s_cfg.dc_io_num, 1);
    return spi_write(&data, 1);
}

static esp_err_t send_data_buffer(const uint8_t *data, size_t len)
{
    if (data == NULL || len == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    const size_t chunk_max = 4092;
    size_t offset = 0;

    gpio_set_level(s_cfg.dc_io_num, 1);

    while (offset < len) {
        size_t chunk = len - offset;
        if (chunk > chunk_max) {
            chunk = chunk_max;
        }

        esp_err_t err = spi_write(data + offset, chunk);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "SPI chunk write failed at offset %u: %s",
                     (unsigned)offset, esp_err_to_name(err));
            return err;
        }

        offset += chunk;
    }

    return ESP_OK;
}

/* -------------------------------------------------------------------------- */
/* Timing and BUSY                                                             */
/* -------------------------------------------------------------------------- */

static void epaper_reset(void)
{
    gpio_set_level(s_cfg.rst_io_num, 1);
    vTaskDelay(pdMS_TO_TICKS(200));

    gpio_set_level(s_cfg.rst_io_num, 0);
    vTaskDelay(pdMS_TO_TICKS(20));

    gpio_set_level(s_cfg.rst_io_num, 1);
    vTaskDelay(pdMS_TO_TICKS(200));
}

/*
 * Поведение соответствует EPD_3IN97G_ReadBusyH() из Waveshare:
 * сначала ждём HIGH на BUSY.
 *
 * В исходном драйвере комментарий указывает:
 * LOW  = idle
 * HIGH = busy
 *
 * Поэтому здесь сохранена именно оригинальная последовательность,
 * а не заменена на предположительную.
 */
static esp_err_t wait_busy_high(uint32_t timeout_ms)
{
    vTaskDelay(pdMS_TO_TICKS(10));

    ESP_LOGI(TAG, "BUSY initial level: %d",
             gpio_get_level(s_cfg.busy_io_num));

    TickType_t start = xTaskGetTickCount();
    TickType_t timeout = pdMS_TO_TICKS(timeout_ms);

    TickType_t last_log = start;

    while (gpio_get_level(s_cfg.busy_io_num) == 0) {
        TickType_t now = xTaskGetTickCount();

        if ((now - start) >= timeout) {
            ESP_LOGE(TAG, "BUSY timeout, final level: %d",
                     gpio_get_level(s_cfg.busy_io_num));
            return ESP_ERR_TIMEOUT;
        }

        if ((now - last_log) >= pdMS_TO_TICKS(5000)) {
            ESP_LOGI(TAG, "Waiting for display refresh...");
            last_log = now;
        }

        vTaskDelay(pdMS_TO_TICKS(50));
    }

    ESP_LOGI(TAG, "BUSY became HIGH");

    return ESP_OK;
}

/*
 * Ожидание LOW — соответствует EPD_3IN97G_ReadBusy().
 * Оставлено отдельно, чтобы при необходимости можно было использовать
 * его после проверки поведения BUSY на конкретной плате.
 */
static esp_err_t wait_busy_low(uint32_t timeout_ms)
{
    vTaskDelay(pdMS_TO_TICKS(100));

    TickType_t start = xTaskGetTickCount();
    TickType_t timeout = pdMS_TO_TICKS(timeout_ms);

    while (gpio_get_level(s_cfg.busy_io_num) != 0) {
        if ((xTaskGetTickCount() - start) >= timeout) {
            ESP_LOGE(TAG, "Timeout waiting for BUSY LOW");
            return ESP_ERR_TIMEOUT;
        }

        vTaskDelay(pdMS_TO_TICKS(100));
    }

    return ESP_OK;
}

/* -------------------------------------------------------------------------- */
/* Controller commands                                                        */
/* -------------------------------------------------------------------------- */

static esp_err_t controller_refresh(void)
{
    esp_err_t err;

    err = send_command(0x12);  // DISPLAY_REFRESH
    if (err != ESP_OK) {
        return err;
    }

    err = send_data(0x00);
    if (err != ESP_OK) {
        return err;
    }

    return wait_busy_high(EPD_BUSY_TIMEOUT_MS);
}

static esp_err_t controller_init(void)
{
    esp_err_t err;

#define CMD(c) do {                         \
        err = send_command(c);              \
        if (err != ESP_OK) return err;      \
    } while (0)

#define DATA(d) do {                        \
        err = send_data(d);                 \
        if (err != ESP_OK) return err;      \
    } while (0)

    epaper_reset();

    CMD(0x00);
    DATA(0x2B);
    DATA(0x29);

    CMD(0x06);
    DATA(0x0F);
    DATA(0x8B);
    DATA(0x93);
    DATA(0xC1);

    CMD(0x50);
    DATA(0x37);

    CMD(0x30);
    DATA(0x08);

    /*
     * ВАЖНО:
     * Контроллер инициализируется с высотой 680,
     * хотя фактическая область изображения имеет высоту 480.
     */
    CMD(0x61);
    DATA(EPAPER_WIDTH >> 8);
    DATA(EPAPER_WIDTH & 0xFF);
    DATA(680 >> 8);
    DATA(680 & 0xFF);

    CMD(0x62);
    DATA(0x76);
    DATA(0x76);
    DATA(0x76);
    DATA(0x5A);
    DATA(0x9D);
    DATA(0x8A);
    DATA(0x76);
    DATA(0x62);

    CMD(0x65);
    DATA(0x00);
    DATA(0x00);
    DATA(0x00);
    DATA(0x00);

    CMD(0xE0);
    DATA(0x10);

    CMD(0xE7);
    DATA(0xA4);

    CMD(0xE9);
    DATA(0x01);

    CMD(0x04);  // POWER_ON

    ESP_LOGI(TAG, "Waiting BUSY after POWER_ON");

    err = wait_busy_high(EPD_BUSY_TIMEOUT_MS);
    if (err != ESP_OK) {
        return err;
    }

#undef CMD
#undef DATA

    ESP_LOGI(TAG, "Controller initialized");

    return ESP_OK;
}

/* -------------------------------------------------------------------------- */
/* Framebuffer                                                                */
/* -------------------------------------------------------------------------- */

/*
 * Один байт хранит четыре пикселя:
 *
 * bits 7..6 — pixel 0
 * bits 5..4 — pixel 1
 * bits 3..2 — pixel 2
 * bits 1..0 — pixel 3
 */

static inline void framebuffer_set_pixel(
    int x,
    int y,
    epaper_color_t color)
{
    if (x < 0 || x >= EPAPER_WIDTH ||
        y < 0 || y >= EPAPER_HEIGHT) {
        return;
    }

    size_t index = (size_t)y * (EPAPER_WIDTH / 4) + (x / 4);
    unsigned shift = 6U - ((unsigned)(x % 4) * 2U);
    uint8_t mask = (uint8_t)(0x03U << shift);

    uint8_t *pixel = &s_fb[index / FB_CHUNK_SIZE][index % FB_CHUNK_SIZE];
    *pixel &= (uint8_t)~mask;
    *pixel |= (uint8_t)(((uint8_t)color & 0x03U) << shift);
}

/* -------------------------------------------------------------------------- */
/* 5x7 font                                                                    */
/* -------------------------------------------------------------------------- */

/*
 * Шрифт хранится по столбцам.
 * В каждом байте используются младшие 7 бит.
 *
 * Бит 0 — верхний пиксель столбца.
 */

static void get_glyph(char c, uint8_t glyph[5])
{
    memset(glyph, 0, 5);

    if (c >= 'a' && c <= 'z') {
        c = (char)toupper((unsigned char)c);
    }

    switch (c) {
        case 'A': { const uint8_t g[] = {0x7E,0x11,0x11,0x11,0x7E}; memcpy(glyph,g,5); break; }
        case 'B': { const uint8_t g[] = {0x7F,0x49,0x49,0x49,0x36}; memcpy(glyph,g,5); break; }
        case 'C': { const uint8_t g[] = {0x3E,0x41,0x41,0x41,0x22}; memcpy(glyph,g,5); break; }
        case 'D': { const uint8_t g[] = {0x7F,0x41,0x41,0x22,0x1C}; memcpy(glyph,g,5); break; }
        case 'E': { const uint8_t g[] = {0x7F,0x49,0x49,0x49,0x41}; memcpy(glyph,g,5); break; }
        case 'F': { const uint8_t g[] = {0x7F,0x09,0x09,0x09,0x01}; memcpy(glyph,g,5); break; }
        case 'G': { const uint8_t g[] = {0x3E,0x41,0x49,0x49,0x7A}; memcpy(glyph,g,5); break; }
        case 'H': { const uint8_t g[] = {0x7F,0x08,0x08,0x08,0x7F}; memcpy(glyph,g,5); break; }
        case 'I': { const uint8_t g[] = {0x00,0x41,0x7F,0x41,0x00}; memcpy(glyph,g,5); break; }
        case 'J': { const uint8_t g[] = {0x20,0x40,0x41,0x3F,0x01}; memcpy(glyph,g,5); break; }
        case 'K': { const uint8_t g[] = {0x7F,0x08,0x14,0x22,0x41}; memcpy(glyph,g,5); break; }
        case 'L': { const uint8_t g[] = {0x7F,0x40,0x40,0x40,0x40}; memcpy(glyph,g,5); break; }
        case 'M': { const uint8_t g[] = {0x7F,0x02,0x0C,0x02,0x7F}; memcpy(glyph,g,5); break; }
        case 'N': { const uint8_t g[] = {0x7F,0x04,0x08,0x10,0x7F}; memcpy(glyph,g,5); break; }
        case 'O': { const uint8_t g[] = {0x3E,0x41,0x41,0x41,0x3E}; memcpy(glyph,g,5); break; }
        case 'P': { const uint8_t g[] = {0x7F,0x09,0x09,0x09,0x06}; memcpy(glyph,g,5); break; }
        case 'Q': { const uint8_t g[] = {0x3E,0x41,0x51,0x21,0x5E}; memcpy(glyph,g,5); break; }
        case 'R': { const uint8_t g[] = {0x7F,0x09,0x19,0x29,0x46}; memcpy(glyph,g,5); break; }
        case 'S': { const uint8_t g[] = {0x46,0x49,0x49,0x49,0x31}; memcpy(glyph,g,5); break; }
        case 'T': { const uint8_t g[] = {0x01,0x01,0x7F,0x01,0x01}; memcpy(glyph,g,5); break; }
        case 'U': { const uint8_t g[] = {0x3F,0x40,0x40,0x40,0x3F}; memcpy(glyph,g,5); break; }
        case 'V': { const uint8_t g[] = {0x1F,0x20,0x40,0x20,0x1F}; memcpy(glyph,g,5); break; }
        case 'W': { const uint8_t g[] = {0x3F,0x40,0x38,0x40,0x3F}; memcpy(glyph,g,5); break; }
        case 'X': { const uint8_t g[] = {0x63,0x14,0x08,0x14,0x63}; memcpy(glyph,g,5); break; }
        case 'Y': { const uint8_t g[] = {0x07,0x08,0x70,0x08,0x07}; memcpy(glyph,g,5); break; }
        case 'Z': { const uint8_t g[] = {0x61,0x51,0x49,0x45,0x43}; memcpy(glyph,g,5); break; }

        case '0': { const uint8_t g[] = {0x3E,0x51,0x49,0x45,0x3E}; memcpy(glyph,g,5); break; }
        case '1': { const uint8_t g[] = {0x00,0x42,0x7F,0x40,0x00}; memcpy(glyph,g,5); break; }
        case '2': { const uint8_t g[] = {0x42,0x61,0x51,0x49,0x46}; memcpy(glyph,g,5); break; }
        case '3': { const uint8_t g[] = {0x21,0x41,0x45,0x4B,0x31}; memcpy(glyph,g,5); break; }
        case '4': { const uint8_t g[] = {0x18,0x14,0x12,0x7F,0x10}; memcpy(glyph,g,5); break; }
        case '5': { const uint8_t g[] = {0x27,0x45,0x45,0x45,0x39}; memcpy(glyph,g,5); break; }
        case '6': { const uint8_t g[] = {0x3C,0x4A,0x49,0x49,0x30}; memcpy(glyph,g,5); break; }
        case '7': { const uint8_t g[] = {0x01,0x71,0x09,0x05,0x03}; memcpy(glyph,g,5); break; }
        case '8': { const uint8_t g[] = {0x36,0x49,0x49,0x49,0x36}; memcpy(glyph,g,5); break; }
        case '9': { const uint8_t g[] = {0x06,0x49,0x49,0x29,0x1E}; memcpy(glyph,g,5); break; }

        case ':': { const uint8_t g[] = {0x00,0x36,0x36,0x00,0x00}; memcpy(glyph,g,5); break; }
        case '.': { const uint8_t g[] = {0x00,0x60,0x60,0x00,0x00}; memcpy(glyph,g,5); break; }
        case ',': { const uint8_t g[] = {0x00,0x40,0x20,0x00,0x00}; memcpy(glyph,g,5); break; }
        case '-': { const uint8_t g[] = {0x08,0x08,0x08,0x08,0x08}; memcpy(glyph,g,5); break; }
        case '_': { const uint8_t g[] = {0x40,0x40,0x40,0x40,0x40}; memcpy(glyph,g,5); break; }
        case '/': { const uint8_t g[] = {0x20,0x10,0x08,0x04,0x02}; memcpy(glyph,g,5); break; }
        case '!': { const uint8_t g[] = {0x00,0x00,0x5F,0x00,0x00}; memcpy(glyph,g,5); break; }
        case '?': { const uint8_t g[] = {0x02,0x01,0x51,0x09,0x06}; memcpy(glyph,g,5); break; }
        case '(': { const uint8_t g[] = {0x00,0x1C,0x22,0x41,0x00}; memcpy(glyph,g,5); break; }
        case ')': { const uint8_t g[] = {0x00,0x41,0x22,0x1C,0x00}; memcpy(glyph,g,5); break; }
        case '+': { const uint8_t g[] = {0x08,0x08,0x3E,0x08,0x08}; memcpy(glyph,g,5); break; }
        case '%': { const uint8_t g[] = {0x23,0x13,0x08,0x64,0x62}; memcpy(glyph,g,5); break; }
        case ' ': break;

        default: {
            const uint8_t g[] = {0x02,0x01,0x51,0x09,0x06};
            memcpy(glyph, g, 5);
            break;
        }
    }
}

/* -------------------------------------------------------------------------- */
/* Public drawing API                                                          */
/* -------------------------------------------------------------------------- */

esp_err_t epaper_begin_frame(void)
{
    if (!s_initialized) return ESP_ERR_INVALID_STATE;
    lock_display();
    for (size_t i = 0; i < FB_CHUNKS; i++) {
        s_fb[i] = heap_caps_malloc(FB_CHUNK_SIZE, MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
        if (s_fb[i] == NULL) {
            for (size_t j = 0; j < i; j++) {
                heap_caps_free(s_fb[j]);
                s_fb[j] = NULL;
            }
            unlock_display();
            ESP_LOGE(TAG, "Cannot allocate framebuffer");
            return ESP_ERR_NO_MEM;
        }
        memset(s_fb[i], 0x55, FB_CHUNK_SIZE);
    }
    unlock_display();
    return ESP_OK;
}

void epaper_end_frame(void)
{
    lock_display();
    for (size_t i = 0; i < FB_CHUNKS; i++) {
        heap_caps_free(s_fb[i]);
        s_fb[i] = NULL;
    }
    unlock_display();
}

void epaper_clear(epaper_color_t color)
{
    if (s_fb[0] == NULL) {
        return;
    }

    uint8_t packed = (uint8_t)(
        ((color & 0x03) << 6) |
        ((color & 0x03) << 4) |
        ((color & 0x03) << 2) |
        (color & 0x03)
    );

    lock_display();
    for (size_t i = 0; i < FB_CHUNKS; i++) memset(s_fb[i], packed, FB_CHUNK_SIZE);
    unlock_display();
}

void epaper_set_pixel(int x, int y, epaper_color_t color)
{
    if (s_fb[0] == NULL) {
        return;
    }

    lock_display();
    framebuffer_set_pixel(x, y, color);
    unlock_display();
}

void epaper_fill_rect(
    int x,
    int y,
    int w,
    int h,
    epaper_color_t color)
{
    if (s_fb[0] == NULL || w <= 0 || h <= 0) {
        return;
    }

    int x0 = x;
    int y0 = y;
    int x1 = x + w;
    int y1 = y + h;

    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > EPAPER_WIDTH) x1 = EPAPER_WIDTH;
    if (y1 > EPAPER_HEIGHT) y1 = EPAPER_HEIGHT;

    if (x0 >= x1 || y0 >= y1) {
        return;
    }

    lock_display();

    for (int py = y0; py < y1; ++py) {
        for (int px = x0; px < x1; ++px) {
            framebuffer_set_pixel(px, py, color);
        }
    }

    unlock_display();
}

void epaper_draw_rect(
    int x,
    int y,
    int w,
    int h,
    int thickness,
    epaper_color_t color)
{
    if (s_fb[0] == NULL || w <= 0 || h <= 0 || thickness <= 0) {
        return;
    }

    if (thickness * 2 >= w || thickness * 2 >= h) {
        epaper_fill_rect(x, y, w, h, color);
        return;
    }

    epaper_fill_rect(x, y, w, thickness, color);
    epaper_fill_rect(x, y + h - thickness, w, thickness, color);
    epaper_fill_rect(x, y + thickness, thickness, h - 2 * thickness, color);
    epaper_fill_rect(x + w - thickness, y + thickness, thickness, h - 2 * thickness, color);
}

void epaper_draw_line(
    int x0,
    int y0,
    int x1,
    int y1,
    int thickness,
    epaper_color_t color)
{
    if (s_fb[0] == NULL || thickness <= 0) {
        return;
    }

    int dx = abs(x1 - x0);
    int sx = (x0 < x1) ? 1 : -1;
    int dy = -abs(y1 - y0);
    int sy = (y0 < y1) ? 1 : -1;
    int err = dx + dy;
    int half = thickness / 2;

    lock_display();

    while (1) {
        for (int ox = -half; ox < thickness - half; ++ox) {
            for (int oy = -half; oy < thickness - half; ++oy) {
                framebuffer_set_pixel(x0 + ox, y0 + oy, color);
            }
        }

        if (x0 == x1 && y0 == y1) {
            break;
        }

        int e2 = 2 * err;
        if (e2 >= dy) {
            err += dy;
            x0 += sx;
        }
        if (e2 <= dx) {
            err += dx;
            y0 += sy;
        }
    }

    unlock_display();
}

void epaper_draw_char_5x7(
    int x,
    int y,
    char c,
    int scale,
    epaper_color_t color)
{
    if (s_fb[0] == NULL || scale <= 0) {
        return;
    }

    uint8_t glyph[5];
    get_glyph(c, glyph);

    lock_display();

    for (int col = 0; col < 5; ++col) {
        for (int row = 0; row < 7; ++row) {
            if (glyph[col] & (1U << row)) {
                for (int dx = 0; dx < scale; ++dx) {
                    for (int dy = 0; dy < scale; ++dy) {
                        framebuffer_set_pixel(
                            x + col * scale + dx,
                            y + row * scale + dy,
                            color
                        );
                    }
                }
            }
        }
    }

    unlock_display();
}

void epaper_draw_text_5x7(
    int x,
    int y,
    const char *text,
    int scale,
    epaper_color_t color)
{
    if (s_fb[0] == NULL || text == NULL || scale <= 0) {
        return;
    }

    int cursor_x = x;
    int cursor_y = y;

    const int char_width = 6 * scale;
    const int char_height = 8 * scale;

    while (*text != '\0') {
        if (*text == '\n') {
            cursor_x = x;
            cursor_y += char_height;
            ++text;
            continue;
        }

        epaper_draw_char_5x7(
            cursor_x,
            cursor_y,
            *text,
            scale,
            color
        );

        cursor_x += char_width;

        if (cursor_x + 5 * scale > EPAPER_WIDTH) {
            cursor_x = x;
            cursor_y += char_height;
        }

        if (cursor_y + 7 * scale > EPAPER_HEIGHT) {
            break;
        }

        ++text;
    }
}

/* -------------------------------------------------------------------------- */
/* Display update                                                              */
/* -------------------------------------------------------------------------- */

esp_err_t epaper_flush_and_sleep(void)
{
    if (!s_initialized || s_fb[0] == NULL || s_spi == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    lock_display();

    esp_err_t err = ESP_OK;

    /*
     * После Deep Sleep контроллер необходимо инициализировать заново.
     */
    if (s_asleep) {
        err = controller_init();
        if (err != ESP_OK) {
            goto cleanup;
        }

        s_asleep = false;
    }

    ESP_LOGI(TAG, "Before 0x10: BUSY=%d", gpio_get_level(s_cfg.busy_io_num));

    // Запись изображения
    err = send_command(0x10);
    if (err != ESP_OK) {
        goto cleanup;
    }

    uint32_t t_start = esp_log_timestamp();
    for (size_t i = 0; i < FB_CHUNKS && err == ESP_OK; i++) {
        size_t remaining = EPAPER_BUF_BYTES - i * FB_CHUNK_SIZE;
        err = send_data_buffer(s_fb[i], remaining < FB_CHUNK_SIZE ? remaining : FB_CHUNK_SIZE);
    }
    uint32_t t_end = esp_log_timestamp();
    if (err != ESP_OK) {
        goto cleanup;
    }

    ESP_LOGI(TAG, "After 0x10 data (%d bytes in %lu ms): BUSY=%d",
             EPAPER_BUF_BYTES,
             (unsigned long)(t_end - t_start),
             gpio_get_level(s_cfg.busy_io_num));

    // Запуск обновления дисплея
    err = send_command(0x12);
    if (err != ESP_OK) {
        goto cleanup;
    }

    err = send_data(0x00);
    if (err != ESP_OK) {
        goto cleanup;
    }

    ESP_LOGI(TAG, "Immediately after 0x12 0x00: BUSY=%d",
             gpio_get_level(s_cfg.busy_io_num));

    // Ожидание завершения обновления
    err = wait_busy_high(EPD_BUSY_TIMEOUT_MS);
    if (err != ESP_OK) {
        goto cleanup;
    }
    ESP_LOGI(TAG, "0");

    // Перевод контроллера в Deep Sleep
    err = send_command(0x02);
    if (err != ESP_OK) {
        goto cleanup;
    }
    ESP_LOGI(TAG, "1");

    err = send_data(0x00);
    if (err != ESP_OK) {
        goto cleanup;
    }
    ESP_LOGI(TAG, "2");

    err = send_command(0x07);
    if (err != ESP_OK) {
        goto cleanup;
    }
    ESP_LOGI(TAG, "3");

    err = send_data(0xA5);
    if (err != ESP_OK) {
        goto cleanup;
    }
    ESP_LOGI(TAG, "4");

    s_asleep = true;
    ESP_LOGI(TAG, "Display updated and entered deep sleep");

cleanup:
    unlock_display();
    return err;
}

/* -------------------------------------------------------------------------- */
/* Initialization                                                              */
/* -------------------------------------------------------------------------- */

esp_err_t epaper_init(const epaper_config_t *cfg)
{
    if (cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (s_initialized) {
        ESP_LOGW(TAG, "Already initialized");
        return ESP_OK;
    }

    if (cfg->mosi_io_num < 0 ||
        cfg->sclk_io_num < 0 ||
        cfg->cs_io_num < 0 ||
        cfg->dc_io_num < 0 ||
        cfg->rst_io_num < 0 ||
        cfg->busy_io_num < 0 ||
        cfg->pwr_io_num < 0) {
        return ESP_ERR_INVALID_ARG;
    }

    s_cfg = *cfg;

    if (s_mutex == NULL) {
        s_mutex = xSemaphoreCreateMutex();
        if (s_mutex == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    esp_err_t err = configure_gpio(cfg);
    if (err != ESP_OK) {
        goto fail;
    }

    spi_bus_config_t bus_cfg = {
        .mosi_io_num = cfg->mosi_io_num,
        .miso_io_num = -1,
        .sclk_io_num = cfg->sclk_io_num,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .data4_io_num = -1,
        .data5_io_num = -1,
        .data6_io_num = -1,
        .data7_io_num = -1,
        .max_transfer_sz = EPD_SPI_MAX_TRANSFER,
        .flags = SPICOMMON_BUSFLAG_MASTER,
        .intr_flags = 0,
    };

    err = spi_bus_initialize(
        EPD_SPI_HOST,
        &bus_cfg,
        SPI_DMA_CH_AUTO
    );

    if (err != ESP_OK) {
        ESP_LOGE(
            TAG,
            "spi_bus_initialize failed: %s. "
            "SPI3_HOST may already be initialized.",
            esp_err_to_name(err)
        );
        goto fail;
    }

    s_bus_owned = true;

    spi_device_interface_config_t dev_cfg = {
        .clock_speed_hz = EPD_SPI_CLOCK_HZ,
        .mode = 0,
        .spics_io_num = cfg->cs_io_num,
        .queue_size = 1,
        .cs_ena_pretrans = 0,
        .cs_ena_posttrans = 0,
    };

    err = spi_bus_add_device(
        EPD_SPI_HOST,
        &dev_cfg,
        &s_spi
    );

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_add_device failed: %s",
                 esp_err_to_name(err));
        goto fail;
    }

    ESP_LOGI(TAG, "SPI initialized");

    err = controller_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Controller initialization failed: %s",
                 esp_err_to_name(err));
        goto fail;
    }

    s_initialized = true;
    s_asleep = false;

    /*
     * Initial framebuffer: white.
     */

    ESP_LOGI(
        TAG,
        "Initialized: %dx%d, framebuffer=%d bytes",
        EPAPER_WIDTH,
        EPAPER_HEIGHT,
        EPAPER_BUF_BYTES
    );

    return ESP_OK;

fail:
    if (s_spi != NULL) {
        spi_bus_remove_device(s_spi);
        s_spi = NULL;
    }

    if (s_bus_owned) {
        spi_bus_free(EPD_SPI_HOST);
        s_bus_owned = false;
    }

    if (s_fb[0] != NULL) {
        for (size_t i = 0; i < FB_CHUNKS; i++) {
            heap_caps_free(s_fb[i]);
            s_fb[i] = NULL;
        }
    }

    gpio_set_level(cfg->pwr_io_num, 0);

    return err;
}

/* -------------------------------------------------------------------------- */
/* Deinitialization                                                            */
/* -------------------------------------------------------------------------- */

void epaper_deinit(void)
{
    if (s_mutex != NULL) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
    }

    if (s_initialized && s_spi != NULL) {
        /*
         * Try to put the controller into sleep before releasing SPI.
         */
        send_command(0x02);
        send_data(0x00);
        send_command(0x07);
        send_data(0xA5);
    }

    s_initialized = false;

    if (s_spi != NULL) {
        spi_bus_remove_device(s_spi);
        s_spi = NULL;
    }

    if (s_bus_owned) {
        spi_bus_free(EPD_SPI_HOST);
        s_bus_owned = false;
    }

    if (s_fb[0] != NULL) {
        for (size_t i = 0; i < FB_CHUNKS; i++) {
            heap_caps_free(s_fb[i]);
            s_fb[i] = NULL;
        }
    }

    gpio_set_level(s_cfg.pwr_io_num, 0);
    gpio_set_level(s_cfg.rst_io_num, 0);

    if (s_mutex != NULL) {
        xSemaphoreGive(s_mutex);
        vSemaphoreDelete(s_mutex);
        s_mutex = NULL;
    }

    ESP_LOGI(TAG, "Deinitialized");
}
