#pragma once

#include <stdint.h>
#include "esp_err.h"
#include "driver/gpio.h"

#define EPAPER_WIDTH  800
#define EPAPER_HEIGHT 480
// 4 цвета = 2 бита на пиксель -> 4 пикселя на 1 байт
#define EPAPER_BUF_BYTES ((EPAPER_WIDTH * EPAPER_HEIGHT) / 4)

typedef enum {
    EPAPER_COLOR_BLACK  = 0x00,
    EPAPER_COLOR_WHITE  = 0x01,
    EPAPER_COLOR_YELLOW = 0x02,
    EPAPER_COLOR_RED    = 0x03,
} epaper_color_t;

typedef struct {
    gpio_num_t mosi_io_num;
    gpio_num_t sclk_io_num;
    gpio_num_t cs_io_num;
    gpio_num_t dc_io_num;
    gpio_num_t rst_io_num;
    gpio_num_t busy_io_num;
    gpio_num_t pwr_io_num; // GPIO_NUM_NC если PWR подключён напрямую к 3V3
} epaper_config_t;

esp_err_t epaper_init(const epaper_config_t *cfg);
void epaper_deinit(void);
esp_err_t epaper_begin_frame(void);
void epaper_end_frame(void);

void epaper_clear(epaper_color_t color);
void epaper_set_pixel(int x, int y, epaper_color_t color);
void epaper_fill_rect(int x, int y, int w, int h, epaper_color_t color);
void epaper_draw_rect(int x, int y, int w, int h, int thickness, epaper_color_t color);
void epaper_draw_line(int x0, int y0, int x1, int y1, int thickness, epaper_color_t color);
void epaper_draw_char_5x7(int x, int y, char c, int scale, epaper_color_t color);
void epaper_draw_text_5x7(int x, int y, const char *text, int scale, epaper_color_t color);

esp_err_t epaper_flush_and_sleep(void);
