#include "epaper_ui.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265f
#endif

// ---------- Общие вспомогательные функции ----------

static void format_temp_str(float val, char *out, size_t out_size)
{
    if (fabsf(val - roundf(val)) < 0.05f) {
        snprintf(out, out_size, "%d", (int)lroundf(val));
    } else {
        snprintf(out, out_size, "%.1f", val);
    }
}

static void draw_wind_arrow(
    int cx,
    int cy,
    int radius,
    int dir_deg,
    epaper_color_t color)
{
    const float deg2rad = 3.14159265f / 180.0f;
    float rad = (float)dir_deg * deg2rad;

    // 0° = вверх, по часовой стрелке: 90° = вправо, 180° = вниз, 270° = влево
    float ux = sinf(rad);
    float uy = -cosf(rad);

    int tip_x  = cx + (int)lroundf(ux * (float)radius);
    int tip_y  = cy + (int)lroundf(uy * (float)radius);
    int tail_x = cx - (int)lroundf(ux * (float)radius);
    int tail_y = cy - (int)lroundf(uy * (float)radius);

    epaper_draw_line(tail_x, tail_y, tip_x, tip_y, 3, color);

    const float cos35 = 0.81915f;
    const float sin35 = 0.57358f;
    const float head_len = 10.0f;

    float bx = -ux;
    float by = -uy;

    float wx1 = bx * cos35 - by * sin35;
    float wy1 = bx * sin35 + by * cos35;

    float wx2 = bx * cos35 + by * sin35;
    float wy2 = -bx * sin35 + by * cos35;

    epaper_draw_line(
        tip_x, tip_y,
        tip_x + (int)lroundf(wx1 * head_len),
        tip_y + (int)lroundf(wy1 * head_len),
        3, color
    );
    epaper_draw_line(
        tip_x, tip_y,
        tip_x + (int)lroundf(wx2 * head_len),
        tip_y + (int)lroundf(wy2 * head_len),
        3, color
    );
}

static void draw_weather_icon(int x, int y, weather_condition_t cond)
{
    switch (cond) {
        case WEATHER_COND_SUNNY: {
            epaper_fill_rect(x + 16, y + 14, 20, 24, EPAPER_COLOR_YELLOW);
            epaper_fill_rect(x + 14, y + 16, 24, 20, EPAPER_COLOR_YELLOW);
            epaper_draw_rect(x + 15, y + 15, 22, 22, 1, EPAPER_COLOR_BLACK);

            epaper_draw_line(x + 26, y + 2,  x + 26, y + 9,  3, EPAPER_COLOR_YELLOW);
            epaper_draw_line(x + 26, y + 43, x + 26, y + 50, 3, EPAPER_COLOR_YELLOW);
            epaper_draw_line(x + 2,  y + 26, x + 9,  y + 26, 3, EPAPER_COLOR_YELLOW);
            epaper_draw_line(x + 43, y + 26, x + 50, y + 26, 3, EPAPER_COLOR_YELLOW);

            epaper_draw_line(x + 9,  y + 9,  x + 14, y + 14, 3, EPAPER_COLOR_YELLOW);
            epaper_draw_line(x + 43, y + 9,  x + 38, y + 14, 3, EPAPER_COLOR_YELLOW);
            epaper_draw_line(x + 9,  y + 43, x + 14, y + 38, 3, EPAPER_COLOR_YELLOW);
            epaper_draw_line(x + 43, y + 43, x + 38, y + 38, 3, EPAPER_COLOR_YELLOW);
            break;
        }

        case WEATHER_COND_CLOUDY: {
            epaper_fill_rect(x + 4,  y + 26, 48, 16, EPAPER_COLOR_BLACK);
            epaper_fill_rect(x + 8,  y + 16, 20, 14, EPAPER_COLOR_BLACK);
            epaper_fill_rect(x + 16, y + 8,  22, 20, EPAPER_COLOR_BLACK);
            epaper_fill_rect(x + 32, y + 18, 16, 12, EPAPER_COLOR_BLACK);
            break;
        }

        case WEATHER_COND_RAINY: {
            epaper_fill_rect(x + 4,  y + 18, 48, 14, EPAPER_COLOR_BLACK);
            epaper_fill_rect(x + 8,  y + 9,  20, 12, EPAPER_COLOR_BLACK);
            epaper_fill_rect(x + 16, y + 2,  22, 18, EPAPER_COLOR_BLACK);
            epaper_fill_rect(x + 32, y + 11, 16, 10, EPAPER_COLOR_BLACK);

            epaper_draw_line(x + 12, y + 37, x + 7,  y + 49, 3, EPAPER_COLOR_BLACK);
            epaper_draw_line(x + 26, y + 37, x + 21, y + 49, 3, EPAPER_COLOR_BLACK);
            epaper_draw_line(x + 40, y + 37, x + 35, y + 49, 3, EPAPER_COLOR_BLACK);
            break;
        }

        default: {
            epaper_draw_text_5x7(x + 14, y + 14, "?", 4, EPAPER_COLOR_BLACK);
            break;
        }
    }
}

static void draw_wind_icon(int x, int y)
{
    epaper_draw_line(x + 4, y + 12, x + 34, y + 12, 3, EPAPER_COLOR_RED);
    epaper_draw_rect(x + 30, y + 4, 10, 10, 2, EPAPER_COLOR_RED);

    epaper_draw_line(x, y + 24, x + 44, y + 24, 3, EPAPER_COLOR_RED);
    epaper_draw_rect(x + 38, y + 24, 10, 10, 2, EPAPER_COLOR_RED);

    epaper_draw_line(x + 6, y + 36, x + 30, y + 36, 3, EPAPER_COLOR_RED);
    epaper_draw_rect(x + 26, y + 36, 9, 9, 2, EPAPER_COLOR_RED);
}

static void draw_sparkline_float(
    int x, int y, int w, int h,
    const float *vals, size_t count)
{
    epaper_draw_line(x, y + h, x + w, y + h, 1, EPAPER_COLOR_BLACK);

    if (count < 2) {
        return;
    }

    float min_v = vals[0];
    float max_v = vals[0];
    for (size_t i = 1; i < count; ++i) {
        if (vals[i] < min_v) min_v = vals[i];
        if (vals[i] > max_v) max_v = vals[i];
    }

    float span = max_v - min_v;
    int prev_px = x;
    int prev_py = y + h / 2;

    for (size_t i = 0; i < count; ++i) {
        int px = x + (int)((i * (size_t)w) / (count - 1));
        int py;
        if (span < 0.001f) {
            py = y + h / 2;
        } else {
            float norm = (vals[i] - min_v) / span;
            py = y + h - 4 - (int)(norm * (float)(h - 8));
        }

        if (i > 0) {
            epaper_draw_line(prev_px, prev_py, px, py, 3, EPAPER_COLOR_BLACK);
        }
        prev_px = px;
        prev_py = py;
    }
}

static void draw_sparkline_int(
    int x, int y, int w, int h,
    const int *vals, size_t count)
{
    epaper_draw_line(x, y + h, x + w, y + h, 1, EPAPER_COLOR_BLACK);

    if (count < 2) {
        return;
    }

    int min_v = vals[0];
    int max_v = vals[0];
    for (size_t i = 1; i < count; ++i) {
        if (vals[i] < min_v) min_v = vals[i];
        if (vals[i] > max_v) max_v = vals[i];
    }

    int span = max_v - min_v;
    int prev_px = x;
    int prev_py = y + h / 2;

    for (size_t i = 0; i < count; ++i) {
        int px = x + (int)((i * (size_t)w) / (count - 1));
        int py;
        if (span <= 0) {
            py = y + h / 2;
        } else {
            float norm = (float)(vals[i] - min_v) / (float)span;
            py = y + h - 4 - (int)(norm * (float)(h - 8));
        }

        if (i > 0) {
            epaper_draw_line(prev_px, prev_py, px, py, 3, EPAPER_COLOR_BLACK);
        }
        prev_px = px;
        prev_py = py;
    }
}

// ---------- Основной экран (Дашборд) ----------

weather_condition_t epaper_ui_parse_condition(const char *s)
{
    if (s == NULL) {
        return WEATHER_COND_UNKNOWN;
    }
    if (strcmp(s, "sunny") == 0) {
        return WEATHER_COND_SUNNY;
    }
    if (strcmp(s, "cloudy") == 0) {
        return WEATHER_COND_CLOUDY;
    }
    if (strcmp(s, "rainy") == 0) {
        return WEATHER_COND_RAINY;
    }
    return WEATHER_COND_UNKNOWN;
}

void epaper_ui_draw_dashboard(const dashboard_state_t *st, const char *time_str)
{
    if (st == NULL) {
        return;
    }

    char buf[64];

    epaper_clear(EPAPER_COLOR_WHITE);

    // 1. Верхняя шапка
    epaper_fill_rect(0, 0, EPAPER_WIDTH, 56, EPAPER_COLOR_BLACK);
    epaper_draw_text_5x7(24, 17, "HOME HAB", 3, EPAPER_COLOR_WHITE);
    if (time_str != NULL && time_str[0] != '\0') {
        epaper_draw_text_5x7(684, 17, time_str, 3, EPAPER_COLOR_WHITE);
    }

    // 2. Левая карточка: TEMPERATURE
    epaper_draw_rect(20, 74, 370, 266, 2, EPAPER_COLOR_BLACK);
    epaper_draw_text_5x7(40, 92, "TEMPERATURE", 2, EPAPER_COLOR_BLACK);

    if (st->has_temp) {
        format_temp_str(st->temp_now, buf, sizeof(buf));
        int scale = (strlen(buf) <= 4) ? 8 : 6;
        epaper_draw_text_5x7(40, 128, buf, scale, EPAPER_COLOR_BLACK);

        int deg_x = 40 + (int)strlen(buf) * 6 * scale + 2;
        epaper_draw_rect(deg_x, 128, 16, 16, 4, EPAPER_COLOR_BLACK);
    } else {
        epaper_draw_text_5x7(40, 136, "--", 8, EPAPER_COLOR_BLACK);
    }

    draw_sparkline_float(40, 224, 330, 82, st->temp_hist, st->temp_count);
    epaper_draw_text_5x7(40, 316, "HISTORY", 1, EPAPER_COLOR_BLACK);
    epaper_draw_text_5x7(352, 316, "NOW", 1, EPAPER_COLOR_BLACK);

    // 3. Правая карточка: LUX
    epaper_draw_rect(410, 74, 370, 266, 2, EPAPER_COLOR_BLACK);
    epaper_draw_text_5x7(430, 92, "LUX", 2, EPAPER_COLOR_BLACK);

    if (st->has_lux) {
        snprintf(buf, sizeof(buf), "%d", st->lux_now);
        int scale = (strlen(buf) <= 4) ? 8 : 6;
        epaper_draw_text_5x7(430, 128, buf, scale, EPAPER_COLOR_BLACK);

        int unit_x = 430 + (int)strlen(buf) * 6 * scale + 8;
        int unit_y = 128 + 7 * scale - 21;
        epaper_draw_text_5x7(unit_x, unit_y, "LX", 3, EPAPER_COLOR_BLACK);
    } else {
        epaper_draw_text_5x7(430, 136, "---", 8, EPAPER_COLOR_BLACK);
    }

    draw_sparkline_int(430, 224, 330, 82, st->lux_hist, st->lux_count);
    epaper_draw_text_5x7(430, 316, "HISTORY", 1, EPAPER_COLOR_BLACK);
    epaper_draw_text_5x7(742, 316, "NOW", 1, EPAPER_COLOR_BLACK);

    // 4. Нижняя рамка: WEATHER (рисунок слева | давление посередине | ветер справа)
    epaper_draw_rect(20, 356, 760, 104, 2, EPAPER_COLOR_BLACK);
    epaper_draw_text_5x7(40, 368, "WEATHER", 2, EPAPER_COLOR_BLACK);

    if (st->has_weather) {
        const int row_y = 406;
        const int scale = 4;
        bool high_wind = st->has_wind_speed && (st->wind_speed > WIND_HIGH_THRESHOLD_MS);

        draw_weather_icon(40, 392, st->condition);
        if (high_wind) {
            draw_wind_icon(104, 394);
        }

        if (st->has_pressure) {
            snprintf(buf, sizeof(buf), "%d HPA", st->pressure_hpa);
        } else {
            snprintf(buf, sizeof(buf), "--- HPA");
        }
        int press_w = (int)strlen(buf) * 6 * scale - scale;
        int press_x = 350 - press_w / 2;
        epaper_draw_text_5x7(press_x, row_y, buf, scale, EPAPER_COLOR_BLACK);

        if (st->has_wind_speed) {
            snprintf(buf, sizeof(buf), "%.1f M/S", st->wind_speed);
        } else {
            snprintf(buf, sizeof(buf), "-- M/S");
        }
        int wind_w = (int)strlen(buf) * 6 * scale - scale;
        int wind_x = 702 - wind_w;
        epaper_draw_text_5x7(wind_x, row_y, buf, scale, EPAPER_COLOR_BLACK);

        if (st->has_wind_dir) {
            draw_wind_arrow(
                736, 420, 16,
                st->wind_direction,
                high_wind ? EPAPER_COLOR_RED : EPAPER_COLOR_BLACK
            );
        }
    } else {
        epaper_draw_text_5x7(40, 406, "WAITING DATA", 3, EPAPER_COLOR_BLACK);
    }
}

// ---------- Полноэкранный режим погоды (800x480) ----------

static void wfull_fill_circle(int cx, int cy, int r, epaper_color_t color)
{
    for (int dy = -r; dy <= r; dy++) {
        int span = (int)sqrtf((float)(r * r - dy * dy));
        epaper_fill_rect(cx - span, cy + dy, span * 2 + 1, 1, color);
    }
}

static void wfull_draw_circle(int cx, int cy, int r, int t, epaper_color_t color)
{
    int r_in = (r > t) ? (r - t) : 0;
    int r2 = r * r;
    int ri2 = r_in * r_in;
    for (int dy = -r; dy <= r; dy++) {
        for (int dx = -r; dx <= r; dx++) {
            int d2 = dx * dx + dy * dy;
            if (d2 <= r2 && d2 >= ri2) {
                epaper_fill_rect(cx + dx, cy + dy, 1, 1, color);
            }
        }
    }
}

static void wfull_draw_cloud(int cx, int cy, int scale_pct, epaper_color_t color)
{
    int r1 = (20 * scale_pct) / 100;
    int r2 = (26 * scale_pct) / 100;
    int r3 = (18 * scale_pct) / 100;

    wfull_fill_circle(cx - (20 * scale_pct) / 100, cy + (4 * scale_pct) / 100, r1, color);
    wfull_fill_circle(cx + (2 * scale_pct) / 100,  cy - (8 * scale_pct) / 100, r2, color);
    wfull_fill_circle(cx + (24 * scale_pct) / 100, cy + (6 * scale_pct) / 100, r3, color);

    int bx = cx - (20 * scale_pct) / 100;
    int bw = (44 * scale_pct) / 100;
    int by = cy + (2 * scale_pct) / 100;
    int bh = (22 * scale_pct) / 100;
    epaper_fill_rect(bx, by, bw, bh, color);
}

static void wfull_draw_sun(int cx, int cy, int r, epaper_color_t color)
{
    wfull_fill_circle(cx, cy, r, color);
    wfull_draw_circle(cx, cy, r, 1, EPAPER_COLOR_BLACK);

    for (int i = 0; i < 8; i++) {
        float ang = (float)i * (M_PI / 4.0f);
        int x0 = cx + (int)roundf(cosf(ang) * (float)(r + 6));
        int y0 = cy + (int)roundf(sinf(ang) * (float)(r + 6));
        int x1 = cx + (int)roundf(cosf(ang) * (float)(r + 16));
        int y1 = cy + (int)roundf(sinf(ang) * (float)(r + 16));
        epaper_draw_line(x0, y0, x1, y1, 3, color);
    }
}

static bool wfull_contains_ci(const char *hay, const char *needle)
{
    if (!hay || !needle) return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return true;
    }
    return false;
}

static void wfull_draw_big_weather_icon(int cx, int cy, const char *cond)
{
    if (wfull_contains_ci(cond, "storm") || wfull_contains_ci(cond, "thunder")) {
        wfull_draw_cloud(cx, cy - 12, 115, EPAPER_COLOR_BLACK);
        epaper_draw_line(cx + 4, cy + 16, cx - 10, cy + 34, 4, EPAPER_COLOR_YELLOW);
        epaper_draw_line(cx - 10, cy + 34, cx + 6, cy + 34, 4, EPAPER_COLOR_YELLOW);
        epaper_draw_line(cx + 6, cy + 34, cx - 8, cy + 54, 4, EPAPER_COLOR_RED);
    } else if (wfull_contains_ci(cond, "rain") || wfull_contains_ci(cond, "drizzle")) {
        wfull_draw_cloud(cx, cy - 14, 115, EPAPER_COLOR_BLACK);
        for (int i = -1; i <= 2; i++) {
            int rx = cx + i * 18 - 6;
            epaper_draw_line(rx, cy + 20, rx - 8, cy + 44, 3, EPAPER_COLOR_BLACK);
        }
    } else if (wfull_contains_ci(cond, "snow")) {
        wfull_draw_cloud(cx, cy - 14, 115, EPAPER_COLOR_BLACK);
        for (int i = -1; i <= 1; i++) {
            int sx = cx + i * 24;
            int sy = cy + 32;
            epaper_draw_line(sx - 6, sy, sx + 6, sy, 2, EPAPER_COLOR_BLACK);
            epaper_draw_line(sx, sy - 6, sx, sy + 6, 2, EPAPER_COLOR_BLACK);
            epaper_draw_line(sx - 4, sy - 4, sx + 4, sy + 4, 1, EPAPER_COLOR_BLACK);
            epaper_draw_line(sx - 4, sy + 4, sx + 4, sy - 4, 1, EPAPER_COLOR_BLACK);
        }
    } else if (wfull_contains_ci(cond, "partly")) {
        wfull_draw_sun(cx - 20, cy - 16, 20, EPAPER_COLOR_YELLOW);
        wfull_draw_cloud(cx + 10, cy + 10, 100, EPAPER_COLOR_BLACK);
    } else if (wfull_contains_ci(cond, "cloud") || wfull_contains_ci(cond, "overcast")) {
        wfull_draw_cloud(cx, cy + 2, 125, EPAPER_COLOR_BLACK);
    } else if (wfull_contains_ci(cond, "fog") || wfull_contains_ci(cond, "mist")) {
        for (int i = 0; i < 4; i++) {
            int fy = cy - 22 + i * 15;
            int fx = (i % 2 == 0) ? (cx - 42) : (cx - 32);
            epaper_fill_rect(fx, fy, 76, 6, EPAPER_COLOR_BLACK);
        }
    } else {
        wfull_draw_sun(cx, cy, 28, EPAPER_COLOR_YELLOW);
    }
}

static void wfull_draw_droplet_icon(int cx, int cy, epaper_color_t color)
{
    wfull_fill_circle(cx, cy + 6, 11, color);
    for (int dy = 0; dy <= 14; dy++) {
        int half_w = (dy * 10) / 14;
        epaper_fill_rect(cx - half_w, cy - 12 + dy, half_w * 2 + 1, 1, color);
    }
    epaper_fill_rect(cx - 5, cy + 4, 2, 5, EPAPER_COLOR_WHITE);
}

static void wfull_draw_barometer_icon(int cx, int cy)
{
    wfull_draw_circle(cx, cy, 15, 2, EPAPER_COLOR_BLACK);
    epaper_fill_rect(cx - 1, cy - 12, 2, 4, EPAPER_COLOR_BLACK);
    epaper_fill_rect(cx - 12, cy - 1, 4, 2, EPAPER_COLOR_BLACK);
    epaper_fill_rect(cx + 8, cy - 1, 4, 2, EPAPER_COLOR_BLACK);
    epaper_draw_line(cx, cy, cx + 8, cy - 8, 2, EPAPER_COLOR_RED);
    wfull_fill_circle(cx, cy, 3, EPAPER_COLOR_BLACK);
}

static void wfull_draw_wind_lines_icon(int x, int y, epaper_color_t color)
{
    epaper_fill_rect(x, y, 26, 3, color);
    wfull_draw_circle(x + 26, y - 3, 4, 2, color);
    epaper_fill_rect(x + 4, y + 8, 30, 3, color);
    epaper_fill_rect(x, y + 16, 22, 3, color);
    wfull_draw_circle(x + 22, y + 19, 4, 2, color);
}

static void wfull_draw_wind_compass(int cx, int cy, int r, int deg, epaper_color_t arrow_color)
{
    wfull_draw_circle(cx, cy, r, 2, EPAPER_COLOR_BLACK);
    draw_wind_arrow(cx, cy, r - 4, deg, arrow_color);
}

static void wfull_draw_half_sun(
    int cx,
    int hy,
    int r,
    epaper_color_t sun_color,
    epaper_color_t ray_color)
{
    for (int dy = -r; dy <= 0; dy++) {
        int span = (int)sqrtf((float)(r * r - dy * dy));
        epaper_fill_rect(cx - span, hy + dy, span * 2 + 1, 1, sun_color);
    }
    for (int a = 25; a <= 155; a += 32) {
        float rad = (float)a * (M_PI / 180.0f);
        int x0 = cx + (int)roundf(cosf(rad) * (float)(r + 3));
        int y0 = hy - (int)roundf(sinf(rad) * (float)(r + 3));
        int x1 = cx + (int)roundf(cosf(rad) * (float)(r + 9));
        int y1 = hy - (int)roundf(sinf(rad) * (float)(r + 9));
        epaper_draw_line(x0, y0, x1, y1, 2, ray_color);
    }
}

static void wfull_draw_sun_horizon_arc(int cx, int hy, int r)
{
    epaper_fill_rect(cx - r - 38, hy, (r + 38) * 2, 2, EPAPER_COLOR_BLACK);

    for (int deg = 8; deg <= 172; deg++) {
        if ((deg / 6) % 2 == 0) {
            float rad = (float)deg * (M_PI / 180.0f);
            int px = cx + (int)roundf(cosf(rad) * (float)r);
            int py = hy - (int)roundf(sinf(rad) * (float)r);
            epaper_fill_rect(px - 1, py - 1, 2, 2, EPAPER_COLOR_BLACK);
        }
    }

    wfull_draw_half_sun(cx - r, hy, 12, EPAPER_COLOR_YELLOW, EPAPER_COLOR_YELLOW);
    wfull_draw_half_sun(cx + r, hy, 12, EPAPER_COLOR_RED, EPAPER_COLOR_RED);
}

static void wfull_format_condition_title(const char *cond, char *out, size_t out_sz)
{
    const char *label = "WEATHER";
    if (wfull_contains_ci(cond, "storm") || wfull_contains_ci(cond, "thunder")) {
        label = "THUNDERSTORM";
    } else if (wfull_contains_ci(cond, "rain") || wfull_contains_ci(cond, "drizzle")) {
        label = "RAINY";
    } else if (wfull_contains_ci(cond, "snow")) {
        label = "SNOWY";
    } else if (wfull_contains_ci(cond, "partly")) {
        label = "PARTLY CLOUDY";
    } else if (wfull_contains_ci(cond, "cloud") || wfull_contains_ci(cond, "overcast")) {
        label = "CLOUDY";
    } else if (wfull_contains_ci(cond, "fog") || wfull_contains_ci(cond, "mist")) {
        label = "FOGGY";
    } else if (wfull_contains_ci(cond, "sun") || wfull_contains_ci(cond, "clear")) {
        label = "SUNNY";
    } else if (cond && cond[0]) {
        size_t i = 0;
        for (; i + 1 < out_sz && cond[i]; i++) {
            out[i] = (char)toupper((unsigned char)cond[i]);
        }
        out[i] = '\0';
        return;
    }
    snprintf(out, out_sz, "%s", label);
}

void epaper_ui_draw_weather_fullscreen(const weather_full_state_t *w)
{
    if (!w) return;

    epaper_clear(EPAPER_COLOR_WHITE);

    // 1. Верхняя шапка
    epaper_fill_rect(0, 0, EPAPER_WIDTH, 56, EPAPER_COLOR_BLACK);
    epaper_draw_text_5x7(24, 17, "WEATHER", 3, EPAPER_COLOR_WHITE);

    const char *t_str = (w->time_str[0] != '\0') ? w->time_str : "--:--";
    epaper_draw_text_5x7(684, 17, t_str, 3, EPAPER_COLOR_WHITE);

    if (!w->valid) {
        epaper_draw_rect(20, 74, 760, 386, 2, EPAPER_COLOR_BLACK);
        epaper_draw_text_5x7(230, 248, "WAITING WEATHER DATA", 2, EPAPER_COLOR_BLACK);
        return;
    }

    // 2. Верхний крупный блок: иконка + состояние + облачность/видимость
    epaper_draw_rect(20, 72, 760, 142, 2, EPAPER_COLOR_BLACK);
    wfull_draw_big_weather_icon(126, 143, w->condition);

    char cond_title[24];
    wfull_format_condition_title(w->condition, cond_title, sizeof(cond_title));
    int title_scale = (strlen(cond_title) <= 10) ? 5 : 4;
    epaper_draw_text_5x7(230, 98, cond_title, title_scale, EPAPER_COLOR_BLACK);

    char sub_buf[96];
    if (w->visibility_m >= 1000) {
        snprintf(sub_buf, sizeof(sub_buf), "CLOUDINESS: %d%%   VISIBILITY: %.1f KM",
                 w->cloudiness, (double)w->visibility_m / 1000.0);
    } else {
        snprintf(sub_buf, sizeof(sub_buf), "CLOUDINESS: %d%%   VISIBILITY: %d M",
                 w->cloudiness, w->visibility_m);
    }
    epaper_draw_text_5x7(230, 160, sub_buf, 2, EPAPER_COLOR_BLACK);

    if (w->wind_speed > WIND_HIGH_THRESHOLD_MS) {
        epaper_fill_rect(632, 88, 130, 28, EPAPER_COLOR_RED);
        epaper_draw_text_5x7(644, 95, "HIGH WIND", 2, EPAPER_COLOR_WHITE);
    }

    // 3. Средний ряд: Влажность | Давление | Ветер
    epaper_draw_rect(20, 230, 242, 122, 2, EPAPER_COLOR_BLACK);
    wfull_draw_droplet_icon(54, 262, EPAPER_COLOR_BLACK);
    epaper_draw_text_5x7(82, 256, "HUMIDITY", 2, EPAPER_COLOR_BLACK);

    char hum_buf[32];
    snprintf(hum_buf, sizeof(hum_buf), "%d%%", w->humidity);
    epaper_draw_text_5x7(44, 300, hum_buf, 4, EPAPER_COLOR_BLACK);

    epaper_draw_rect(279, 230, 242, 122, 2, EPAPER_COLOR_BLACK);
    wfull_draw_barometer_icon(314, 263);
    epaper_draw_text_5x7(342, 256, "PRESSURE", 2, EPAPER_COLOR_BLACK);

    char pres_buf[32];
    snprintf(pres_buf, sizeof(pres_buf), "%.1f", (double)w->pressure_hpa);
    epaper_draw_text_5x7(296, 304, pres_buf, 3, EPAPER_COLOR_BLACK);
    int pres_unit_x = 296 + (int)strlen(pres_buf) * 18 + 8;
    epaper_draw_text_5x7(pres_unit_x, 311, "HPA", 2, EPAPER_COLOR_BLACK);

    epaper_color_t wind_color = (w->wind_speed > WIND_HIGH_THRESHOLD_MS)
                                ? EPAPER_COLOR_RED
                                : EPAPER_COLOR_BLACK;
    epaper_draw_rect(538, 230, 242, 122, 2, EPAPER_COLOR_BLACK);
    wfull_draw_wind_lines_icon(556, 254, wind_color);
    epaper_draw_text_5x7(602, 256, "WIND", 2, EPAPER_COLOR_BLACK);
    wfull_draw_wind_compass(742, 268, 17, w->wind_direction, wind_color);

    char wind_buf[32];
    snprintf(wind_buf, sizeof(wind_buf), "%.1f", (double)w->wind_speed);
    epaper_draw_text_5x7(556, 292, wind_buf, 3, wind_color);
    int wind_unit_x = 556 + (int)strlen(wind_buf) * 18 + 8;
    epaper_draw_text_5x7(wind_unit_x, 299, "M/S", 2, wind_color);

    char gust_buf[48];
    snprintf(gust_buf, sizeof(gust_buf), "GUST %.1f  %d", (double)w->wind_gust, w->wind_direction);
    epaper_draw_text_5x7(556, 328, gust_buf, 2, EPAPER_COLOR_BLACK);
    epaper_draw_rect(556 + (int)strlen(gust_buf) * 12 + 2, 326, 6, 6, 2, EPAPER_COLOR_BLACK);

    // 4. Нижний блок: рассвет и закат с полукругом
    epaper_draw_rect(20, 368, 760, 96, 2, EPAPER_COLOR_BLACK);

    epaper_draw_text_5x7(68, 386, "SUNRISE", 2, EPAPER_COLOR_BLACK);
    epaper_draw_text_5x7(
        68, 414,
        (w->sunrise[0] != '\0') ? w->sunrise : "--:--",
        3, EPAPER_COLOR_BLACK
    );

    wfull_draw_sun_horizon_arc(400, 440, 56);

    epaper_draw_text_5x7(622, 386, "SUNSET", 2, EPAPER_COLOR_BLACK);
    epaper_draw_text_5x7(
        612, 414,
        (w->sunset[0] != '\0') ? w->sunset : "--:--",
        3, EPAPER_COLOR_BLACK
    );
}

void epaper_ui_draw_offline(const char *time_str)
{
    epaper_clear(EPAPER_COLOR_WHITE);

    epaper_fill_rect(0, 0, EPAPER_WIDTH, 56, EPAPER_COLOR_BLACK);
    epaper_draw_text_5x7(24, 17, "HOME HAB", 3, EPAPER_COLOR_WHITE);
    if (time_str != NULL && time_str[0] != '\0') {
        epaper_draw_text_5x7(684, 17, time_str, 3, EPAPER_COLOR_WHITE);
    }

    epaper_draw_rect(60, 118, 680, 270, 3, EPAPER_COLOR_BLACK);
    epaper_draw_text_5x7(154, 188, "OFFLINE", 12, EPAPER_COLOR_RED);
    epaper_draw_text_5x7(292, 326, "HOLD 3S TO WAKE UP", 2, EPAPER_COLOR_BLACK);
}