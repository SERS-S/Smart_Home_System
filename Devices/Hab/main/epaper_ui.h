#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "epaper_display.h"

#define DASHBOARD_HISTORY_MAX    32
#define WIND_HIGH_THRESHOLD_MS   10.0f

typedef enum {
    WEATHER_COND_UNKNOWN = 0,
    WEATHER_COND_SUNNY,
    WEATHER_COND_CLOUDY,
    WEATHER_COND_RAINY,
} weather_condition_t;

typedef struct {
    bool has_temp;
    float temp_now;
    float temp_hist[DASHBOARD_HISTORY_MAX];
    size_t temp_count;

    bool has_lux;
    int lux_now;
    int lux_hist[DASHBOARD_HISTORY_MAX];
    size_t lux_count;

    bool has_weather;
    weather_condition_t condition;
    bool has_pressure;
    int pressure_hpa;
    bool has_wind_speed;
    float wind_speed;
    bool has_wind_dir;
    int wind_direction;

    bool dirty;
} dashboard_state_t;

weather_condition_t epaper_ui_parse_condition(const char *s);
void epaper_ui_draw_dashboard(const dashboard_state_t *st, const char *time_str);

typedef struct {
    bool valid;
    char time_str[8];        // "HH:MM"
    char condition[24];      // "sunny", "cloudy", "rainy", ...
    int humidity;            // %
    float pressure_hpa;      // hPa
    int cloudiness;          // %
    int visibility_m;        // м
    float wind_speed;        // м/с
    int wind_direction;      // градусы (0..360)
    float wind_gust;         // м/с
    char sunrise[8];         // "HH:MM"
    char sunset[8];          // "HH:MM"
} weather_full_state_t;

void epaper_ui_draw_weather_fullscreen(const weather_full_state_t *w);
void epaper_ui_draw_offline(const char *time_str);