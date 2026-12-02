/**
 * @file calendar_display.c
 *
 * 月历视图：参考常见电子纸日历（如 InkyDash / Inkycal 类项目）的极简层次 —
 * 高对比标题条、星期行、规整网格、当日高亮与农历/节日辅信息。
 *
 * 布局模型：固定 6×7 可见格，由格索引推导公历日（当月空白格不绘制）。
 */

#include "calendar_display.h"
#include "lunar.h"
#include "fb_render.h"
#include "ui_theme.h"
#include "epd.h"
#include "display_policy.h"
#include "time_sync.h"
#include "weather.h"
#include "sensor_local.h"

#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_err.h"
#include "esp_log.h"
#include "nvs_flash.h"

/* -------------------------------------------------------------------------- */
/* 配置                                                                       */
/* -------------------------------------------------------------------------- */

static const char *TAG = "calendar";
static const char *NVS_NS = "calendar";
static const char *NVS_KEY_STYLE = "style";

typedef enum {
    CAL_STYLE_CLASSIC = 0,
    CAL_STYLE_OVERVIEW = 1,
    CAL_STYLE_COUNT,
} calendar_style_t;

static calendar_style_t s_style = CAL_STYLE_CLASSIC;
static int s_last_year;
static int s_last_month;
static int s_last_day;
static portMUX_TYPE s_state_mux = portMUX_INITIALIZER_UNLOCKED;

enum {
    CAL_GRID_ROWS = 6,
    CAL_GRID_COLS = 7,
    CAL_GRID_CELLS = CAL_GRID_ROWS * CAL_GRID_COLS,
    CAL_YEAR_MIN = 1900,
    CAL_YEAR_MAX = 2100,
};

/* -------------------------------------------------------------------------- */
/* 并发：单月历渲染互斥（HTTP 可早于 init 调 show，故惰性建 mutex）              */
/* -------------------------------------------------------------------------- */

static SemaphoreHandle_t s_mutex;

static void cal_style_load_nvs(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK)
        return;

    uint8_t style = 0;
    if (nvs_get_u8(h, NVS_KEY_STYLE, &style) == ESP_OK && style < CAL_STYLE_COUNT) {
        portENTER_CRITICAL(&s_state_mux);
        s_style = (calendar_style_t)style;
        portEXIT_CRITICAL(&s_state_mux);
        ESP_LOGI(TAG, "NVS style loaded: %u", (unsigned)style);
    }
    nvs_close(h);
}

static void cal_style_save_nvs(calendar_style_t style)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "NVS open failed while saving style: %s", esp_err_to_name(err));
        return;
    }

    err = nvs_set_u8(h, NVS_KEY_STYLE, (uint8_t)style);
    if (err == ESP_OK)
        err = nvs_commit(h);
    nvs_close(h);

    if (err == ESP_OK)
        ESP_LOGI(TAG, "NVS style saved: %d", (int)style);
    else
        ESP_LOGW(TAG, "NVS style save failed: %s", esp_err_to_name(err));
}

esp_err_t calendar_display_init(void)
{
    s_mutex = xSemaphoreCreateBinary();
    if (!s_mutex)
        return ESP_ERR_NO_MEM;
    xSemaphoreGive(s_mutex);
    cal_style_load_nvs();
    return ESP_OK;
}

/** 与 clock/timetable 一致：优先 SNTP 后的本地时区；未同步则退回系统 localtime */
/* 设备从未同步过 SNTP 时（典型情况：没连过 WiFi），系统时间可能是 1970，
 * 万年历会被直接拒绝渲染、点按钮毫无反应。这里用固件编译日期兜底，
 * 保证至少能出画面；连上 WiFi 校时后自动回到真实日期。 */
static bool cal_compile_date(int *out_y, int *out_m, int *out_d)
{
    static const char mons[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    char mon[4] = {0};
    int day = 0, year = 0;
    if (sscanf(__DATE__, "%3s %d %d", mon, &day, &year) != 3)
        return false;
    const char *p = strstr(mons, mon);
    if (!p)
        return false;
    *out_y = year;
    *out_m = (int)((p - mons) / 3) + 1;
    *out_d = day;
    return true;
}

static void cal_today_ymd(int *out_y, int *out_m, int *out_d)
{
    struct tm loc;
    if (time_sync_get_local_relaxed(&loc)) {
        *out_y = loc.tm_year + 1900;
        *out_m = loc.tm_mon + 1;
        *out_d = loc.tm_mday;
        return;
    }
    if (cal_compile_date(out_y, out_m, out_d)) {
        ESP_LOGW(TAG, "calendar: local time invalid, using build date %04d-%02d-%02d",
                 *out_y, *out_m, *out_d);
        return;
    }
    *out_y = 0;
    *out_m = 0;
    *out_d = 0;
}

/* -------------------------------------------------------------------------- */
/* 公历工具                                                                   */
/* -------------------------------------------------------------------------- */

static int cal_days_in_month(int y, int m)
{
    static const int dm[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (m == 2 && (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0)))
        return 29;
    return dm[m - 1];
}

/** 0=周日 … 6=周六；mktime 为主，正午规避时区/DST；失败则 Sakamoto */
static int cal_solar_weekday_sun0(int year, int month, int day)
{
    struct tm t;
    memset(&t, 0, sizeof(t));
    t.tm_year = year - 1900;
    t.tm_mon = month - 1;
    t.tm_mday = day;
    t.tm_hour = 12;
    t.tm_isdst = -1;
    time_t tt = mktime(&t);
    if (tt != (time_t)-1) {
        localtime_r(&tt, &t);
        return t.tm_wday;
    }
    static const int s[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
    int yy = year;
    if (month < 3)
        yy--;
    return (yy + yy / 4 - yy / 100 + yy / 400 + s[month - 1] + day) % 7;
}

static inline int cal_day_for_cell(int cell, int dow1, int dim)
{
    int d = cell - dow1 + 1;
    return (d >= 1 && d <= dim) ? d : 0;
}

/* -------------------------------------------------------------------------- */
/* 布局（由屏宽一次性算出，避免魔法数散落）                                    */
/* -------------------------------------------------------------------------- */

typedef struct {
    int fb_w, fb_h;
    int sc;
    int title_h;
    int wday_h;
    int footer_h;
    int grid_x;
    int grid_w;
    int grid_top;
    int grid_h;
    int row_h;
    int col_w;
} cal_layout_t;

static void cal_layout_build(cal_layout_t *L, int w, int h)
{
    L->fb_w = w;
    L->fb_h = h;
    const bool is_583 = (w >= 600 && w < 760 && h >= 430);
    /* 416x240（UC8253 3.7" 横屏）：高度只有 240，格子上限 ~27px。
     * 这块屏走"大标题 + 表头色带 + 纯数字网格"的排版，不带农历，
     * 所以页眉给足高度，页脚只留一行。 */
    const bool is_37 = (w == 416 && h == 240);
    L->sc = (w >= 600) ? 2 : 1;
    int s = L->sc;
    int mx = is_583 ? 28 : (is_37 ? 8 : 12 * s);

    /* Month view is dense by nature. Keep the title readable, but render the
     * grid text at 1x so the page does not become a wall of heavy pixels. */
    L->title_h = is_583 ? 70 : (is_37 ? 34 : 28 * s);
    L->wday_h  = is_583 ? 32 : (is_37 ? 18 : 16 * s);
    L->footer_h = is_583 ? 40 : (is_37 ? 24 : ((w == 400 && h == 300) ? 34 : 26 * s));
    L->grid_x = mx;
    L->grid_w = w - 2 * mx;
    if (L->grid_w < CAL_GRID_COLS)
        L->grid_w = CAL_GRID_COLS;
    L->grid_top = L->title_h + L->wday_h;
    L->grid_h = h - L->grid_top - L->footer_h;
    if (L->grid_h < 1)
        L->grid_h = 1;
    L->row_h = L->grid_h / CAL_GRID_ROWS;
    L->col_w = L->grid_w / CAL_GRID_COLS;
    if (L->row_h < 1)
        L->row_h = 1;
    if (L->col_w < 1)
        L->col_w = 1;
}

/* -------------------------------------------------------------------------- */
/* 文本 / 图形                                                                */
/* -------------------------------------------------------------------------- */

static int cal_utf8_width_px(const char *str, int ascii_w, int cjk_w)
{
    int w = 0;
    for (const char *p = str; *p;) {
        if ((*p & 0x80) == 0) {
            w += ascii_w;
            p++;
        } else if ((*p & 0xE0) == 0xC0) {
            w += cjk_w;
            p += 2;
        } else if ((*p & 0xF0) == 0xE0) {
            w += cjk_w;
            p += 3;
        } else {
            w += cjk_w;
            p += 4;
        }
    }
    return w;
}

static void cal_utf8_copy_prefix(char *dst, size_t dst_sz,
                                 const char *src, int max_chars)
{
    size_t di = 0;
    int copied = 0;

    if (!dst || dst_sz == 0)
        return;
    dst[0] = '\0';
    if (!src || max_chars <= 0)
        return;

    const unsigned char *p = (const unsigned char *)src;
    while (*p && copied < max_chars) {
        size_t len = 1;
        if ((*p & 0xE0) == 0xC0)
            len = 2;
        else if ((*p & 0xF0) == 0xE0)
            len = 3;
        else if ((*p & 0xF8) == 0xF0)
            len = 4;

        if (di + len >= dst_sz)
            break;
        memcpy(dst + di, p, len);
        di += len;
        p += len;
        copied++;
    }
    dst[di] = '\0';
}

static int cal_day_of_year(int year, int month, int day)
{
    int doy = day;
    for (int m = 1; m < month; m++)
        doy += cal_days_in_month(year, m);
    return doy;
}

static int cal_iso_weeks_in_year(int year)
{
    int jan1 = cal_solar_weekday_sun0(year, 1, 1);
    int jan1_mon0 = (jan1 + 6) % 7;
    bool leap = (year % 4 == 0 && (year % 100 != 0 || year % 400 == 0));
    return (jan1_mon0 == 3 || (jan1_mon0 == 2 && leap)) ? 53 : 52;
}

static int cal_iso_week_number(int year, int month, int day)
{
    int sun0 = cal_solar_weekday_sun0(year, month, day);
    int iso_wday = ((sun0 + 6) % 7) + 1; /* Monday=1 ... Sunday=7 */
    int week = (cal_day_of_year(year, month, day) - iso_wday + 10) / 7;
    if (week < 1)
        return cal_iso_weeks_in_year(year - 1);
    if (week > cal_iso_weeks_in_year(year))
        return 1;
    return week;
}

static int cal_isqrt_u32(uint32_t x)
{
    if (x == 0)
        return 0;
    uint32_t r = x;
    while (r * r > x)
        r = (r + x / r) >> 1;
    return (int)r;
}

static void cal_draw_circle_outline(fb_t *fb, int cx, int cy, int radius, fb_color_t c)
{
    if (radius <= 0)
        return;
    uint32_t r2 = (uint32_t)radius * (uint32_t)radius;
    uint32_t inner_r2 = (uint32_t)(radius - 1) * (uint32_t)(radius - 1);
    for (int dy = -radius; dy <= radius; dy++) {
        uint32_t outer = r2 - (uint32_t)(dy * dy);
        int outer_half = cal_isqrt_u32(outer);
        int inner_half = -1;
        if ((uint32_t)(dy * dy) <= inner_r2)
            inner_half = cal_isqrt_u32(inner_r2 - (uint32_t)(dy * dy));

        if (inner_half < 0) {
            fb_hline(fb, cx - outer_half, cy + dy, 2 * outer_half + 1, c);
        } else {
            int left_w = outer_half - inner_half;
            int right_x = cx + inner_half + 1;
            if (left_w > 0) {
                fb_hline(fb, cx - outer_half, cy + dy, left_w, c);
                fb_hline(fb, right_x, cy + dy, left_w, c);
            }
        }
    }
}

static void cal_draw_light_hline(fb_t *fb, int x, int y, int w, fb_color_t c)
{
    for (int dx = 0; dx < w; dx += 10) {
        int len = 1;
        if (dx + len > w)
            len = w - dx;
        fb_hline(fb, x + dx, y, len, c);
    }
}

static void cal_draw_light_vline(fb_t *fb, int x, int y, int h, fb_color_t c)
{
    for (int dy = 0; dy < h; dy += 10) {
        int len = 1;
        if (dy + len > h)
            len = h - dy;
        fb_vline(fb, x, y + dy, len, c);
    }
}

static void cal_draw_degree_mark(fb_t *fb, int x, int y, fb_color_t c)
{
    fb_pixel(fb, x + 1, y, c);
    fb_hline(fb, x, y + 1, 3, c);
    fb_pixel(fb, x + 1, y + 2, c);
}

static int cal_draw_compact_date(fb_t *fb, int x, int y,
                                 int year, int month, int day)
{
    char date[32];
    snprintf(date, sizeof(date), "%04d年%d月%d日", year, month, day);

    return ui_draw_text_px(fb, x, y + 3, date, COLOR_RED, 24);
}

/* -------------------------------------------------------------------------- */
/* 绘制：标题 / 星期 / 网格线 / 日格                                          */
/* -------------------------------------------------------------------------- */

static void cal_draw_title(fb_t *fb, const cal_layout_t *L, int year, int month)
{
    int W = L->fb_w;
    int s = L->sc;
    bool is_583 = (L->fb_w >= 600 && L->fb_w < 760 && L->fb_h >= 430);
    const bool is_37 = (L->fb_w == 416 && L->fb_h == 240);

    if (is_37) {
        /* 参考月历排版：大标题居中，不画红块、不带干支/生肖 */
        char t[40];
        snprintf(t, sizeof(t), "%d 年 %d 月", year, month);
        const int px = 32;
        int tw = ui_text_width_px(fb, t, px);
        int tx = (W - tw) / 2;
        if (tx < 4)
            tx = 4;
        ui_draw_text_px(fb, tx, 1, t, COLOR_BLACK, px);
        return;
    }

    char title[40];
    snprintf(title, sizeof(title), "%d年%d月", year, month);
    char meta[48] = "";

    lunar_date_t ld;
    int mid = cal_days_in_month(year, month) / 2;
    if (lunar_from_solar(year, month, mid, &ld)) {
        snprintf(meta, sizeof(meta), "%s年[%s]",
                 lunar_year_gz(ld.year), lunar_year_sx(ld.year));
    }
    fb_fill_rect(fb, L->grid_x, is_583 ? 18 : 8 * s,
                 2 * s, is_583 ? 20 : 12 * s, COLOR_RED);
    if (is_583)
        ui_draw_text_px(fb, L->grid_x + 18, 14, title, COLOR_BLACK, 32);
    else
        ui_draw_fixed_text(fb, L->grid_x + 8 * s, 5 * s, title,
                           COLOR_BLACK, s);
    if (meta[0]) {
        int right_max = W - (L->grid_x + 8 * s) - (is_583 ? 210 : 120);
        if (right_max < 40)
            right_max = W / 3;
        int tw = ui_fixed_text_width(fb, meta, 1);
        int rx = W - L->grid_x - tw;
        if (tw > right_max)
            rx = W - L->grid_x - right_max;
        ui_draw_fixed_text_maxw(fb, rx, is_583 ? 24 : 5 * s, meta,
                                COLOR_BLACK, 1, right_max);
    }
    ui_draw_dotted_hline(fb, L->grid_x,
                         is_583 ? L->title_h - 4 * s : L->title_h - 2 * s,
                         L->col_w * CAL_GRID_COLS,
                         COLOR_BLACK, 6);
}

static void cal_draw_weekday_row(fb_t *fb, const cal_layout_t *L)
{
    static const char *WD[] = {"日", "一", "二", "三", "四", "五", "六"};
    static const char *WD37[] = {"周一", "周二", "周三", "周四", "周五", "周六", "周日"};
    bool is_583 = (L->fb_w >= 600 && L->fb_w < 760 && L->fb_h >= 430);
    const bool is_37 = (L->fb_w == 416 && L->fb_h == 240);

    if (is_37) {
        /* 参考月历：一条黑色表头带 + 白字，列之间用 1px 白线分隔 */
        const int gw = L->col_w * CAL_GRID_COLS;
        const int band_y = L->title_h;
        const int band_h = L->wday_h;
        const int px = 16;
        fb_fill_rect(fb, L->grid_x, band_y, gw, band_h, COLOR_BLACK);
        for (int c = 1; c < CAL_GRID_COLS; c++)
            fb_vline(fb, L->grid_x + c * L->col_w, band_y, band_h, COLOR_WHITE);
        for (int c = 0; c < CAL_GRID_COLS; c++) {
            int tw = ui_text_width_px(fb, WD37[c], px);
            int x = L->grid_x + c * L->col_w + (L->col_w - tw) / 2;
            ui_draw_text_px(fb, x, band_y + (band_h - px) / 2, WD37[c],
                            COLOR_WHITE, px);
        }
        return;
    }

    int glyph_px = is_583 ? 24 : 16;
    int y = L->title_h + (L->wday_h - glyph_px) / 2;

    for (int c = 0; c < CAL_GRID_COLS; c++) {
        int x = L->grid_x + c * L->col_w + (L->col_w - glyph_px) / 2;
        fb_color_t col = (c == 0 || c == CAL_GRID_COLS - 1) ? COLOR_RED : COLOR_BLACK;
        ui_draw_text_px(fb, x, y, WD[c], col, glyph_px);
    }
}

/** 先画线再画数字，避免格线与文字争同一像素（常见月历 widget 顺序） */
static void cal_draw_grid_lines(fb_t *fb, const cal_layout_t *L)
{
    int H   = L->fb_h;
    int top = L->grid_top;
    int x0  = L->grid_x;
    int w   = L->col_w * CAL_GRID_COLS;
    int bottom = top + CAL_GRID_ROWS * L->row_h;
    if (bottom > H)
        bottom = H;

    const bool is_42 = ui_layout_is_42(fb);

    if (L->fb_w == 416 && H == 240) {
        /* 参考月历：实线细网格，含外框；行高只有 27px，虚线会糊成一片 */
        const int last = H - L->footer_h;
        if (bottom > last)
            bottom = last;
        for (int r = 0; r <= CAL_GRID_ROWS; r++) {
            int y = top + r * L->row_h;
            if (y <= bottom)
                fb_hline(fb, x0, y, w, COLOR_BLACK);
        }
        for (int c = 0; c <= CAL_GRID_COLS; c++) {
            int x = x0 + c * L->col_w;
            if (x < L->fb_w)
                fb_vline(fb, x, top, bottom - top, COLOR_BLACK);
        }
        return;
    }

    /* 4.2" footer draws its separator at H - 34. Treat that separator as the
     * calendar grid bottom so the last grid line and footer line do not stack. */
    if (is_42) {
        const int footer_line_y = H - 34;
        if (footer_line_y > top && footer_line_y < bottom)
            bottom = footer_line_y;
    }

    /* 横线：每行上边界。1px dotted keeps the page closer to a paper planner. */
    for (int r = 0; r <= CAL_GRID_ROWS; r++) {
        int y = top + r * L->row_h;
        if (is_42 && y < bottom && bottom - y < 8)
            continue;
        if (y <= bottom)
            ui_draw_dotted_hline(fb, x0, y, w, COLOR_BLACK, 6);
    }
    /* 竖线：仅画内部分隔，不再形成厚重外框 */
    int actual_gh = bottom - top;
    if (actual_gh < 1)
        actual_gh = 1;
    for (int c = 1; c < CAL_GRID_COLS; c++) {
        int x = x0 + c * L->col_w;
        if (x < L->fb_w)
            ui_draw_dotted_vline(fb, x, top, actual_gh, COLOR_BLACK, 6);
    }
}

/** 416x240：格子里只放公历数字，今天的日期用圆圈标出，不带农历。 */
static void cal_draw_day_cell_37(fb_t *fb, const cal_layout_t *L,
                                 int day, int col, int cell_x, int cell_y,
                                 bool is_today)
{
    const int px = 24;
    /* 416x240 采用周一为首的排法，周末落在最后两列 */
    const bool weekend = (col >= CAL_GRID_COLS - 2);

    char ds[12];
    snprintf(ds, sizeof(ds), "%d", day);
    int dw = ui_text_width_px(fb, ds, px);
    int x = cell_x + (L->col_w - dw) / 2;
    int y = cell_y + (L->row_h - px) / 2;
    if (y < cell_y + 1)
        y = cell_y + 1;

    if (is_today) {
        /* 今天用圆圈圈住（不反白）；27px 行高留 5px 余量，半径 11 刚好包住数字墨迹 */
        int radius = (L->row_h - 5) / 2;
        if (radius > L->col_w / 2 - 3) radius = L->col_w / 2 - 3;
        if (radius < 8)                radius = 8;
        cal_draw_circle_outline(fb, cell_x + L->col_w / 2,
                                cell_y + L->row_h / 2, radius, COLOR_BLACK);
    }
    ui_draw_text_px(fb, x, y, ds, weekend ? COLOR_RED : COLOR_BLACK, px);
}

static void cal_draw_day_cell(fb_t *fb, const cal_layout_t *L,
                              int year, int month, int day, int col,
                              int cell_x, int cell_y,
                              int today_y, int today_m, int today_d)
{
    int cw = L->col_w;
    bool is_583 = (L->fb_w >= 600 && L->fb_w < 760 && L->fb_h >= 430);
    const bool is_37 = (L->fb_w == 416 && L->fb_h == 240);
    int text_sc = 1;

    bool is_today = (year == today_y && month == today_m && day == today_d);
    bool weekend  = (col == 0 || col == CAL_GRID_COLS - 1);

    if (is_37) {
        /* 参考月历排版：不带农历，格子只放数字，省掉两行压字问题 */
        cal_draw_day_cell_37(fb, L, day, col, cell_x, cell_y, is_today);
        return;
    }

    char ds[12];
    snprintf(ds, sizeof(ds), "%d", day);

    lunar_date_t ld;
    const char *label  = NULL;
    bool        special = false;

    if (lunar_from_solar(year, month, day, &ld)) {
        const char *fest = lunar_festival(year, month, day, &ld);
        const char *term = lunar_solar_term(year, month, day);
        if (fest) {
            label   = fest;
            special = true;
        } else if (term) {
            label   = term;
            special = true;
        } else if (ld.day == 1) {
            label   = lunar_month_str(ld.month);
            special = true;
        } else {
            label = lunar_day_str(ld.day);
        }
    }

    int day_px = is_583 ? 24 : 16 * text_sc;
    int lunar_px = is_583 ? 16 : 16 * text_sc;
    int sub_gap = is_583 ? 5 : 3;
    int total_h = day_px + sub_gap + lunar_px;
    int top_pad = (L->row_h - total_h) / 2;
    if (top_pad < 3)
        top_pad = 3;

    if (is_today) {
        int ccx    = cell_x + cw / 2;
        int ccy    = cell_y + top_pad + day_px / 2;
        int radius = is_583 ? 16 : 10;
        if (radius > cw / 2 - 1)      radius = cw / 2 - 1;
        if (radius > ccy - cell_y)     radius = ccy - cell_y;  /* 不超出格顶 */
        if (radius < 4)                radius = 4;
        cal_draw_circle_outline(fb, ccx, ccy, radius, COLOR_RED);
    }

    int dw = ui_text_width_px(fb, ds, day_px);
    int dx = cell_x + (cw - dw) / 2;
    int dy = cell_y + top_pad;
    fb_color_t num_c = weekend ? COLOR_RED : COLOR_BLACK;
    ui_draw_text_px(fb, dx, dy, ds, num_c, day_px);

    if (!label)
        return;

    int ly = cell_y + top_pad + day_px + sub_gap;
    fb_color_t sub_c = (special || weekend) ? COLOR_RED : COLOR_BLACK;

    int max_w = cw - 2;
    if (max_w < 8) max_w = 8;
    int lw;
    lw = ui_text_width_px(fb, label, lunar_px);
    int lx = (lw <= max_w) ? cell_x + (cw - lw) / 2 : cell_x + (cw - max_w) / 2;
    if (lx < cell_x + 1)
        lx = cell_x + 1;
    ui_draw_text_px_maxw(fb, lx, ly, label, sub_c, lunar_px, max_w);
}

/* -------------------------------------------------------------------------- */
/* 合成一帧                                                                   */
/* -------------------------------------------------------------------------- */

static bool cal_local_sensor_line(char *out, size_t out_sz)
{
    if (!out || out_sz == 0)
        return false;

    sensor_local_config_t cfg = {0};
    if (sensor_local_get_config(&cfg) != ESP_OK ||
        !cfg.enabled || !cfg.show_on_calendar) {
        return false;
    }

    (void)sensor_local_ensure_fresh(SENSOR_LOCAL_DISPLAY_MAX_AGE_MS);

    sensor_local_data_t data = {0};
    if (sensor_local_get_data(&data) != ESP_OK || !data.valid)
        return false;

    snprintf(out, out_sz,
             "\xe5\xae\xa4\xe5\x86\x85 %.1f\xc2\xb0""C / %.0f%%",
             data.temperature_c, data.humidity_percent);
    return true;
}

static bool cal_make_footer_left(char *out, size_t out_sz)
{
    if (!out || out_sz == 0)
        return false;

    char sensor_line[48];
    if (cal_local_sensor_line(sensor_line, sizeof(sensor_line))) {
        snprintf(out, out_sz, "%s  %s",
                 "\xe6\x97\xa5\xe5\x8e\x86", sensor_line);
        return true;
    }

    snprintf(out, out_sz, "%s", "\xe6\x97\xa5\xe5\x8e\x86");
    return false;
}

static void cal_draw_overview_weather(fb_t *fb, int x, int y, int max_w,
                                      bool big, bool crisp)
{
    weather_summary_t wd;
    memset(&wd, 0, sizeof(wd));
    weather_get_summary_copy(&wd);

    const int box_h = big ? 42 : 48;
    if (max_w < WEATHER_ICON_W + 36)
        return;

    if (big)
        fb_rect(fb, x, y, max_w, box_h, COLOR_BLACK);

    if (wd.valid) {
        int icon_x = x + (big ? 5 : 4);
        int icon_y = y + (box_h - WEATHER_ICON_H) / 2;
        fb_bitmap(fb, icon_x, icon_y, WEATHER_ICON_W, WEATHER_ICON_H,
                  weather_icon_bitmap(wd.now.icon), COLOR_BLACK);

        char l1[48];
        char temp_num[8];
        char hum_part[16];
        char l2[48];
        char l3[48];
        snprintf(l1, sizeof(l1), "%s", wd.now.text);
        if (big) {
            snprintf(l2, sizeof(l2), "%d\xc2\xb0""C %d%%",
                     wd.now.temp, wd.now.humidity);
        } else {
            snprintf(temp_num, sizeof(temp_num), "%d", wd.now.temp);
            snprintf(hum_part, sizeof(hum_part), "%d%%", wd.now.humidity);
            snprintf(l2, sizeof(l2), "%dC | %d%%",
                     wd.now.temp, wd.now.humidity);
        }
        snprintf(l3, sizeof(l3), "%s %d级",
                 wd.now.wind_dir[0] ? wd.now.wind_dir : "风",
                 wd.now.wind_scale);

        int tx = icon_x + WEATHER_ICON_W + (big ? 5 : 3);
        int tw = max_w - (tx - x) - (big ? 4 : 3);
        if (tw < 32)
            tw = max_w;
        if (!big && cal_utf8_width_px(l2, 8, 16) > tw)
            snprintf(l2, sizeof(l2), "%dC", wd.now.temp);
        if (!big && cal_utf8_width_px(l3, 8, 16) > tw) {
            char wind_short[16];
            cal_utf8_copy_prefix(wind_short, sizeof(wind_short),
                                 wd.now.wind_dir, 2);
            snprintf(l3, sizeof(l3), "%s %d级",
                     wind_short[0] ? wind_short : "风",
                     wd.now.wind_scale);
            if (cal_utf8_width_px(l3, 8, 16) > tw)
                snprintf(l3, sizeof(l3), "%d级", wd.now.wind_scale);
        }
        if (big) {
            ui_draw_fixed_text_maxw(fb, tx, y + 4, l1, COLOR_BLACK, 1, tw);
            ui_draw_fixed_text_maxw(fb, tx, y + 22, l2,
                                    COLOR_BLACK, 1, tw);
        } else if (crisp) {
            ui_draw_fixed_text_maxw(fb, tx, y, l1, COLOR_BLACK, 1, tw);
            int temp_w = ui_draw_fixed_text_maxw(fb, tx, y + 16, temp_num,
                                                 COLOR_BLACK, 1, 24);
            cal_draw_degree_mark(fb, tx + temp_w + 1, y + 18, COLOR_BLACK);
            ui_draw_fixed_text(fb, tx + temp_w + 6, y + 16, "C",
                               COLOR_BLACK, 1);
            ui_draw_fixed_text(fb, tx + 40, y + 16, "|", COLOR_BLACK, 1);
            ui_draw_fixed_text_maxw(fb, tx + 50, y + 16, hum_part,
                                    COLOR_BLACK, 1, tw - 50);
            ui_draw_fixed_text_maxw(fb, tx, y + 32, l3, COLOR_BLACK, 1, tw);
        } else {
            ui_draw_fixed_text_maxw(fb, tx, y, l1, COLOR_BLACK, 1, tw);
            int temp_w = ui_draw_fixed_text_maxw(fb, tx, y + 16, temp_num,
                                                 COLOR_BLACK, 1, 24);
            cal_draw_degree_mark(fb, tx + temp_w + 1, y + 18, COLOR_BLACK);
            ui_draw_fixed_text(fb, tx + temp_w + 6, y + 16, "C",
                               COLOR_BLACK, 1);
            ui_draw_fixed_text(fb, tx + 40, y + 16, "|", COLOR_BLACK, 1);
            ui_draw_fixed_text_maxw(fb, tx + 50, y + 16, hum_part,
                                    COLOR_BLACK, 1, tw - 50);
            ui_draw_fixed_text_maxw(fb, tx, y + 32, l3, COLOR_BLACK, 1, tw);
        }
    } else {
        if (!big && crisp) {
            ui_draw_fixed_text_maxw(fb, x + 8, y + 9, "无天气",
                               COLOR_BLACK, 1, max_w - 16);
        } else {
            ui_draw_fixed_text_maxw(fb, x + 8, y + (big ? 13 : 9),
                                    "\xe6\x97\xa0\xe5\xa4\xa9\xe6\xb0\x94",
                                    COLOR_BLACK, 1, max_w - 16);
        }
    }
}

static void cal_draw_overview_cell(fb_t *fb, int x, int y, int w, int h,
                                   int year, int month, int day, int col,
                                   int today_y, int today_m, int today_d)
{
    bool is_today = (year == today_y && month == today_m && day == today_d);
    bool weekend = (col == 0 || col == CAL_GRID_COLS - 1);
    ui_layout_class_t layout = ui_layout_for(fb);
    bool is_583 = (layout == UI_LAYOUT_583);
    bool big = (layout == UI_LAYOUT_LARGE);
    bool roomy = is_583 || big;
    int day_px = is_583 ? 24 : 16;
    int lunar_px = 16;
    int num_y = roomy ? y + 5 : y + 2;
    int lunar_y = roomy ? y + h - 19 : y + 18;
    int max_w = roomy ? w - 6 : w - 2;

    if (is_today) {
        if (roomy) {
            fb_rect(fb, x + 4, y + 4, w - 8, h - 7, COLOR_RED);
        } else {
            const int today_w = 38;
            fb_rect(fb, x + (w - today_w) / 2, y + 0, today_w, 35, COLOR_RED);
        }
    }

    char ds[12];
    snprintf(ds, sizeof(ds), "%d", day);
    int day_w = ui_text_width_px(fb, ds, day_px);
    int num_x = x + (w - day_w) / 2;
    if (num_x < x + 1)
        num_x = x + 1;
    ui_draw_text_px(fb, num_x, num_y, ds,
                    weekend ? COLOR_RED : COLOR_BLACK, day_px);

    lunar_date_t ld;
    const char *label = NULL;
    bool special = false;
    if (lunar_from_solar(year, month, day, &ld)) {
        const char *fest = lunar_festival(year, month, day, &ld);
        const char *term = lunar_solar_term(year, month, day);
        if (fest) {
            label = fest;
            special = true;
        } else if (term) {
            label = term;
            special = true;
        } else if (ld.day == 1) {
            label = lunar_month_str(ld.month);
            special = true;
        } else {
            label = lunar_day_str(ld.day);
        }
    }

    if (!label)
        return;

    if (max_w < 8)
        max_w = 8;
    int lw = ui_text_width_px(fb, label, lunar_px);
    int lx = (lw <= max_w) ? x + (w - lw) / 2 : x + (w - max_w) / 2;
    if (lx < x + 1)
        lx = x + 1;
    ui_draw_text_px_maxw(fb, lx, lunar_y, label,
                         (special || weekend) ? COLOR_RED : COLOR_BLACK,
                         lunar_px, max_w);
}

/** 416x240 的"概览"版式：顶部一行大日期 + 天气，网格与经典版保持一致。
 *  原版概览按 400x300 的几何算（header 56 + week 18 + footer 42），在 240 高
 *  的屏上网格只剩 19px 行高，公历与农历必然压成一团 —— 这块屏单独走这里。 */
static void cal_render_overview_37(fb_t *fb, int year, int month,
                                   int today_y, int today_m, int today_d)
{
    cal_layout_t L;
    cal_layout_build(&L, fb->width, fb->height);

    fb_clear(fb);
    ui_draw_page_frame(fb, UI_FRAME_RED_ACCENT | UI_FRAME_THIN);

    char ds[24];
    snprintf(ds, sizeof(ds), "%04d.%02d.%02d", today_y, today_m, today_d);
    ui_draw_text_px(fb, L.grid_x, 2, ds, COLOR_BLACK, 24);

    weather_summary_t wd;
    memset(&wd, 0, sizeof(wd));
    weather_get_summary_copy(&wd);
    if (wd.valid) {
        char wt[48];
        snprintf(wt, sizeof(wt), "%s %d\xc2\xb0""C %d%%",
                 wd.now.text, wd.now.temp, wd.now.humidity);
        const int right = fb->width - L.grid_x;
        const int tw = ui_text_width_px(fb, wt, 16);
        int wx = right - tw;
        int icon_x = wx - WEATHER_ICON_W - 4;
        if (icon_x < L.grid_x + 150) {          /* 别压到左边的大日期 */
            icon_x = L.grid_x + 150;
            wx = icon_x + WEATHER_ICON_W + 4;
        }
        if (icon_x > L.grid_x + 140)
            fb_bitmap(fb, icon_x, (L.title_h - WEATHER_ICON_H) / 2,
                      WEATHER_ICON_W, WEATHER_ICON_H,
                      weather_icon_bitmap(wd.now.icon), COLOR_BLACK);
        if (wx < right)
            ui_draw_text_px_maxw(fb, wx, (L.title_h - 16) / 2, wt,
                                 COLOR_BLACK, 16, right - wx);
    }

    cal_draw_weekday_row(fb, &L);
    cal_draw_grid_lines(fb, &L);

    int dim = cal_days_in_month(year, month);
    int dow1 = cal_solar_weekday_sun0(year, month, 1);
    dow1 = (dow1 + 6) % 7;                      /* 与经典版一致：周一在前 */

    for (int cell = 0; cell < CAL_GRID_CELLS; cell++) {
        int d = cal_day_for_cell(cell, dow1, dim);
        if (d == 0)
            continue;
        int col = cell % CAL_GRID_COLS;
        int row = cell / CAL_GRID_COLS;
        cal_draw_day_cell_37(fb, &L, d, col,
                             L.grid_x + col * L.col_w,
                             L.grid_top + row * L.row_h,
                             (year == today_y && month == today_m && d == today_d));
    }

    char today[40];
    snprintf(today, sizeof(today), "%04d-%02d-%02d", today_y, today_m, today_d);
    char footer_left[80];
    (void)cal_make_footer_left(footer_left, sizeof(footer_left));
    ui_draw_footer(fb, footer_left, today);
}

static void cal_render_overview(fb_t *fb, int year, int month,
                                int today_y, int today_m, int today_d)
{
    if (fb->width == 416 && fb->height == 240) {
        cal_render_overview_37(fb, year, month, today_y, today_m, today_d);
        return;
    }

    const int W = fb->width;
    const int H = fb->height;
    const ui_layout_class_t layout = ui_layout_for(fb);
    const bool is_583 = (layout == UI_LAYOUT_583);
    const bool big = (layout == UI_LAYOUT_LARGE);
    const bool crisp = (!is_583 && !big && W == 400 && H == 300);
    const int mx = big ? 24 : (is_583 ? 28 : 14);
    const int top = big ? 16 : (is_583 ? 18 : 10);
    const int header_h = big ? 84 : (is_583 ? 96 : 56);
    const int week_h = big ? 28 : (is_583 ? 34 : 18);
    const int footer_gap = (big || is_583) ? 58 : 42;
    const int grid_x = mx;
    const int grid_w = W - 2 * mx;
    const int col_w = grid_w / CAL_GRID_COLS;
    const int week_y = top + header_h;
    const int grid_top = week_y + week_h;
    const int grid_h = H - grid_top - footer_gap;
    const int row_h = grid_h / CAL_GRID_ROWS;
    const int grid_actual_w = col_w * CAL_GRID_COLS;
    const int grid_actual_h = row_h * CAL_GRID_ROWS;

    fb_clear(fb);
    ui_draw_page_frame(fb, UI_FRAME_RED_ACCENT | UI_FRAME_THIN);
    if (!big && !is_583)
        fb_rect(fb, 9, 9, W - 18, H - 18, COLOR_BLACK);

    const int date_x = big ? mx + 8 : (is_583 ? mx + 4 : mx + 1);
    int date_w = 0;
    if (big || is_583) {
        char date_big[32];
        snprintf(date_big, sizeof(date_big), "%04d.%02d.%02d",
                 today_y, today_m, today_d);
        if (is_583)
            date_w = ui_draw_text_px(fb, date_x, top + 4, date_big,
                                     COLOR_RED, 40);
        else
            date_w = ui_draw_fixed_text(fb, date_x, top + 4, date_big,
                                        COLOR_RED, 3);
    } else {
        date_w = cal_draw_compact_date(fb, date_x, top + 3,
                                       today_y, today_m, today_d);
        char week_line[16];
        snprintf(week_line, sizeof(week_line), "第%d周",
                 cal_iso_week_number(today_y, today_m, today_d));
        ui_draw_fixed_text_maxw(fb, date_x, top + 35, week_line,
                                COLOR_RED, 1, 80);
    }

    char lunar_line[80] = "";
    lunar_date_t today_ld;
    if (lunar_from_solar(today_y, today_m, today_d, &today_ld)) {
        snprintf(lunar_line, sizeof(lunar_line), "%s\xe5\xb9\xb4  %s%s",
                 lunar_year_gz(today_ld.year),
                 lunar_month_str(today_ld.month),
                 lunar_day_str(today_ld.day));
    }

    static const char *WD_LONG[] = {
        "\xe6\x98\x9f\xe6\x9c\x9f\xe6\x97\xa5",
        "\xe6\x98\x9f\xe6\x9c\x9f\xe4\xb8\x80",
        "\xe6\x98\x9f\xe6\x9c\x9f\xe4\xba\x8c",
        "\xe6\x98\x9f\xe6\x9c\x9f\xe4\xb8\x89",
        "\xe6\x98\x9f\xe6\x9c\x9f\xe5\x9b\x9b",
        "\xe6\x98\x9f\xe6\x9c\x9f\xe4\xba\x94",
        "\xe6\x98\x9f\xe6\x9c\x9f\xe5\x85\xad",
    };
    int wday = cal_solar_weekday_sun0(today_y, today_m, today_d);
    if (wday < 0 || wday > 6)
        wday = 0;

    const int weather_w = big ? 190 : (is_583 ? 176 : 116);
    const int weather_x = big ? W - mx - weather_w :
                          (is_583 ? W - mx - weather_w : W - mx - weather_w - 2);
    const int weather_y = top + (big ? 9 : (is_583 ? 12 : 6));
    cal_draw_overview_weather(fb, weather_x, weather_y, weather_w,
                              big || is_583, crisp);

    if (big || is_583) {
        const int sub_y = top + (big ? 58 : (is_583 ? 66 : 50));
        int sub_max = weather_x - date_x - 10;
        if (sub_max < 80)
            sub_max = W / 2;
        if (is_583) {
            const int meta_px = 18;
            int lunar_w = ui_text_width_px(fb, lunar_line, meta_px);
            int gap_w = 12;
            int week_x = date_x + lunar_w + gap_w;
            int week_max = sub_max - lunar_w - gap_w;
            if (week_max < 32)
                week_max = 32;
            ui_draw_text_px_maxw(fb, date_x, sub_y - 1, lunar_line,
                                 COLOR_BLACK, meta_px, sub_max);
            ui_draw_text_px_maxw(fb, week_x, sub_y - 1, WD_LONG[wday],
                                 COLOR_RED, meta_px, week_max);
        } else {
            int lunar_w = ui_fixed_text_width(fb, lunar_line, 1);
            int gap_w = 8;
            int week_x = date_x + lunar_w + gap_w;
            int week_max = sub_max - lunar_w - gap_w;
            if (week_max < 32)
                week_max = 32;
            ui_draw_fixed_text_maxw(fb, date_x, sub_y, lunar_line,
                                    COLOR_BLACK, 1, sub_max);
            ui_draw_fixed_text_maxw(fb, week_x, sub_y, WD_LONG[wday],
                                    COLOR_RED, 1, week_max);
        }
    } else {
        char meta_top[48] = "";
        char meta_bot[48] = "";
        if (today_ld.year) {
            snprintf(meta_top, sizeof(meta_top), "%s年 %s",
                     lunar_year_gz(today_ld.year), lunar_year_sx(today_ld.year));
            snprintf(meta_bot, sizeof(meta_bot), "%s%s",
                     lunar_month_str(today_ld.month), lunar_day_str(today_ld.day));
        }
        int meta_x = date_x + date_w + 8;
        int meta_w = weather_x - meta_x - 4;
        if (meta_w > 24) {
            ui_draw_fixed_text_maxw(fb, meta_x, top + 6, meta_top,
                                    COLOR_BLACK, 1, meta_w);
            ui_draw_fixed_text_maxw(fb, meta_x, top + 24, meta_bot,
                                    COLOR_BLACK, 1, meta_w);
        }
    }
    if (big || is_583) {
        cal_draw_light_hline(fb, grid_x, week_y - 7,
                             grid_actual_w, COLOR_BLACK);
    }

    fb_fill_rect(fb, grid_x, week_y, grid_actual_w, week_h, COLOR_BLACK);
    static const char *WD_SHORT[] = {
        "\xe6\x97\xa5", "\xe4\xb8\x80", "\xe4\xba\x8c", "\xe4\xb8\x89",
        "\xe5\x9b\x9b", "\xe4\xba\x94", "\xe5\x85\xad",
    };
    for (int c = 0; c < CAL_GRID_COLS; c++) {
        int x = grid_x + c * col_w;
        if (c == 0)
            fb_fill_rect(fb, x, week_y, col_w, week_h, COLOR_RED);
        ui_draw_fixed_text(fb, x + (col_w - 16) / 2,
                           week_y + (week_h - 16) / 2,
                           WD_SHORT[c], COLOR_WHITE, 1);
    }

    fb_rect(fb, grid_x, grid_top, grid_actual_w, grid_actual_h, COLOR_BLACK);
    if (big || is_583) {
        for (int r = 1; r < CAL_GRID_ROWS; r++)
            cal_draw_light_hline(fb, grid_x, grid_top + r * row_h,
                                 grid_actual_w, COLOR_BLACK);
        for (int c = 1; c < CAL_GRID_COLS; c++)
            cal_draw_light_vline(fb, grid_x + c * col_w, grid_top,
                                 grid_actual_h, COLOR_BLACK);
    }

    int dim = cal_days_in_month(year, month);
    int dow1 = cal_solar_weekday_sun0(year, month, 1);
    for (int cell = 0; cell < CAL_GRID_CELLS; cell++) {
        int d = cal_day_for_cell(cell, dow1, dim);
        if (d == 0)
            continue;

        int col = cell % CAL_GRID_COLS;
        int row = cell / CAL_GRID_COLS;
        cal_draw_overview_cell(fb, grid_x + col * col_w,
                               grid_top + row * row_h,
                               col_w, row_h, year, month, d, col,
                               today_y, today_m, today_d);
    }

    char today[40];
    snprintf(today, sizeof(today), "%04d-%02d-%02d", today_y, today_m, today_d);
    char footer_left[80];
    (void)cal_make_footer_left(footer_left, sizeof(footer_left));
    ui_draw_footer(fb, footer_left, today);
}

static void cal_render_month(fb_t *fb, int year, int month,
                             int today_y, int today_m, int today_d)
{
    cal_layout_t L;
    cal_layout_build(&L, fb->width, fb->height);

    fb_clear(fb);
    ui_draw_page_frame(fb, UI_FRAME_RED_ACCENT | UI_FRAME_THIN);

    cal_draw_title(fb, &L, year, month);
    cal_draw_weekday_row(fb, &L);
    cal_draw_grid_lines(fb, &L);

    int dim = cal_days_in_month(year, month);
    int dow1 = cal_solar_weekday_sun0(year, month, 1);
    /* 416x240 用参考月历的"周一在前"排列，其它面板仍以周日为首列 */
    if (L.fb_w == 416 && L.fb_h == 240)
        dow1 = (dow1 + 6) % 7;

    for (int cell = 0; cell < CAL_GRID_CELLS; cell++) {
        int d = cal_day_for_cell(cell, dow1, dim);
        if (d == 0)
            continue;

        int col = cell % CAL_GRID_COLS;
        int row = cell / CAL_GRID_COLS;
        int cx = L.grid_x + col * L.col_w;
        int cy = L.grid_top + row * L.row_h;

        cal_draw_day_cell(fb, &L, year, month, d, col, cx, cy,
                          today_y, today_m, today_d);
    }

    char today[40];
    snprintf(today, sizeof(today), "%04d-%02d-%02d", today_y, today_m, today_d);
    char footer_left[80];
    (void)cal_make_footer_left(footer_left, sizeof(footer_left));
    ui_draw_footer(fb, footer_left, today);
}

static void cal_state_note_shown(int year, int month, int day)
{
    portENTER_CRITICAL(&s_state_mux);
    s_last_year = year;
    s_last_month = month;
    s_last_day = day;
    portEXIT_CRITICAL(&s_state_mux);
}

static calendar_style_t cal_style_snapshot(void)
{
    calendar_style_t style;
    portENTER_CRITICAL(&s_state_mux);
    style = s_style;
    portEXIT_CRITICAL(&s_state_mux);
    return style;
}

static void cal_run_render(int year, int month, calendar_style_t style,
                           unsigned epoch)
{
    fb_t *fb = fb_create();
    if (!fb) {
        ESP_LOGE(TAG, "framebuffer alloc failed");
        return;
    }

    int ty, tm, td;
    cal_today_ymd(&ty, &tm, &td);
    if (ty == 0 || tm == 0 || td == 0) {
        ESP_LOGW(TAG, "calendar render aborted: local time is not valid");
        fb_destroy(fb);
        return;
    }

    if (style == CAL_STYLE_OVERVIEW)
        cal_render_overview(fb, year, month, ty, tm, td);
    else
        cal_render_month(fb, year, month, ty, tm, td);

    if (!display_policy_epoch_is_current(epoch)) {
        fb_destroy(fb);
        ESP_LOGI(TAG, "skip stale calendar render %d-%02d", year, month);
        return;
    }

    esp_err_t err = epd_display_fb_free(fb);

    if (err == ESP_OK) {
        display_policy_set_manual_screen_active(true);
        ESP_LOGI(TAG, "shown %d-%02d style=%d", year, month, (int)style);
    } else {
        ESP_LOGE(TAG, "epd_display_from_buffer: %s", esp_err_to_name(err));
    }
}

/* -------------------------------------------------------------------------- */
/* 任务入口（避免在 HTTP 栈上大块分配 / 长时间刷屏）                           */
/* -------------------------------------------------------------------------- */

typedef struct {
    int year;
    int month;
    calendar_style_t style;
    unsigned epoch;
} cal_task_arg_t;

static void calendar_task(void *arg)
{
    cal_task_arg_t *a = (cal_task_arg_t *)arg;
    cal_run_render(a->year, a->month, a->style, a->epoch);
    free(a);
    xSemaphoreGive(s_mutex);
    vTaskDelete(NULL);
}

/* -------------------------------------------------------------------------- */
/* 公开 API                                                                   */
/* -------------------------------------------------------------------------- */

esp_err_t calendar_display_show(int year, int month)
{
    if (!s_mutex)
        return ESP_ERR_INVALID_STATE;

    if (year == 0 || month == 0) {
        int ty, tm, td;
        cal_today_ymd(&ty, &tm, &td);
        if (ty == 0 || tm == 0) {
            ESP_LOGW(TAG, "calendar show rejected: no usable date");
            return ESP_ERR_INVALID_STATE;
        }
        if (year == 0)
            year = ty;
        if (month == 0)
            month = tm;
    }

    if (month < 1 || month > 12 || year < CAL_YEAR_MIN || year > CAL_YEAR_MAX)
        return ESP_ERR_INVALID_ARG;

    if (!epd_is_ready()) {
        ESP_LOGW(TAG, "EPD not ready");
        return ESP_ERR_INVALID_STATE;
    }

    unsigned epoch = display_policy_display_epoch();

    if (xSemaphoreTake(s_mutex, 0) != pdTRUE) {
        ESP_LOGW(TAG, "render already in progress");
        return ESP_ERR_INVALID_STATE;
    }

    cal_task_arg_t *a = malloc(sizeof(*a));
    if (!a) {
        xSemaphoreGive(s_mutex);
        return ESP_ERR_NO_MEM;
    }
    a->year = year;
    a->month = month;
    a->style = cal_style_snapshot();
    a->epoch = epoch;

    if (xTaskCreate(calendar_task, "cal_render", 8192, a, 5, NULL) != pdPASS) {
        free(a);
        xSemaphoreGive(s_mutex);
        return ESP_FAIL;
    }
    {
        int ty, tm, td;
        cal_today_ymd(&ty, &tm, &td);
        cal_state_note_shown(year, month, (ty == year && tm == month) ? td : 0);
    }
    return ESP_OK;
}

esp_err_t calendar_display_show_current(void)
{
    /* 统一走 calendar_display_show 的日期兜底逻辑（含无 SNTP 时用编译日期），
     * 这里不再单独校验时间，否则没连 WiFi 时永远显示不出来。 */
    return calendar_display_show(0, 0);
}

bool calendar_display_style_uses_weather(void)
{
    return cal_style_snapshot() == CAL_STYLE_OVERVIEW;
}

bool calendar_display_needs_midnight_refresh(void)
{
    struct tm tm;
    if (!time_sync_get_local_relaxed(&tm))
        return false;

    portENTER_CRITICAL(&s_state_mux);
    int ly = s_last_year;
    int lm = s_last_month;
    int ld = s_last_day;
    portEXIT_CRITICAL(&s_state_mux);

    int y = tm.tm_year + 1900;
    int m = tm.tm_mon + 1;
    int d = tm.tm_mday;
    return ly != y || lm != m || ld != d;
}

esp_err_t calendar_display_toggle_style(void)
{
    int year;
    int month;
    calendar_style_t style;

    portENTER_CRITICAL(&s_state_mux);
    s_style = (calendar_style_t)(((int)s_style + 1) % CAL_STYLE_COUNT);
    style = s_style;
    year = s_last_year;
    month = s_last_month;
    portEXIT_CRITICAL(&s_state_mux);

    cal_style_save_nvs(style);

    if (year == 0 || month == 0) {
        int day;
        cal_today_ymd(&year, &month, &day);
        if (year == 0 || month == 0)
            return ESP_ERR_INVALID_STATE;
    }

    ESP_LOGI(TAG, "toggle style -> %d", (int)style);
    return calendar_display_show(year, month);
}

void calendar_display_wait_render_idle(void)
{
    if (!s_mutex)
        return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    xSemaphoreGive(s_mutex);
}
