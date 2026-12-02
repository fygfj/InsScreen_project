/**
 * @file button.c
 *
 * Polling-based encoder driver with debounce.
 * Rotary encoder keeps the old actions: turn left/right = prev/next,
 * press = refresh.
 *
 * Architecture: lightweight button_task (2.5KB) polls GPIOs and posts
 * commands to display_worker_task (10KB).
 *
 * Display modes come from the display_mode registry (display_mode.h).
 */

#include "button.h"

#include <stdbool.h>
#include <stdatomic.h>

#include "buzzer.h"
#include "calendar_display.h"
#include "display_mode.h"
#include "display_policy.h"
#include "driver/gpio.h"
#include "epd.h"
#include "esp_log.h"
#include "fb_render.h"
#include "ui_theme.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "power_mgr.h"

static const char *TAG = "button";

/* Schematic 2026-08-05: encoder A=GPIO4, B=GPIO18, switch=GPIO0, active-low. */
#define ENC_A       GPIO_NUM_4
#define ENC_B       GPIO_NUM_18
#define ENC_SW      GPIO_NUM_0

#define INPUT_COUNT     3
#define POLL_MS         5
#define DEBOUNCE_MS     10
#define DEBOUNCE_TICKS  (DEBOUNCE_MS / POLL_MS)
/* 编码器两相要快采：实际轮询是 1 tick=10ms，再要求连续两拍稳定(20ms)会把
 * 正常转动的边沿直接漏掉 —— 4 个边沿凑不满一格，表现就是"偶发没反应"。
 * 机械抖动通常 <5ms，10ms 采样已经够；按键仍然用 20ms 去抖。 */
#define DEBOUNCE_TICKS_ENC 1
/* 停下超过这个时间就把没走完的半格清零，避免残留计数在下次轻碰时"蹦"一格 */
#define ENC_IDLE_RESET_MS  250
#define WORKER_STACK    10240

typedef enum {
    CMD_NEXT = 0,
    CMD_PREV,
    CMD_REFRESH,
} btn_cmd_t;

static int            s_mode_idx;
static TickType_t     s_enc_last_tick;
static atomic_bool    s_busy;
static QueueHandle_t  s_cmd_queue;

int  button_get_current_mode(void) { return s_mode_idx; }
void button_set_current_mode(int mode)
{
    /* Clamp external callers so the button loop never lands on an invalid entry. */
    int n = display_mode_count();
    if (n <= 0) return;
    if (mode < 0) mode = 0;
    if (mode >= n) mode = n - 1;
    if (s_mode_idx != mode)
        epd_request_refresh_for_new_screen();
    s_mode_idx = mode;
    display_mode_set_active(mode);
}

static const gpio_num_t input_pins[INPUT_COUNT] = {
    ENC_A, ENC_B, ENC_SW,
};

typedef struct {
    uint8_t stable;
    uint8_t count;
} debounce_t;

static debounce_t s_db[INPUT_COUNT];
static uint8_t s_enc_state;
static int8_t s_enc_accum;

/* display worker (runs on 10KB stack) */

static void show_unconfigured_hint(int idx, unsigned epoch)
{
    fb_t *fb = fb_create();
    if (!fb) return;

    const char *label = display_mode_label(idx);

    ui_draw_page_frame(fb, UI_FRAME_RED_ACCENT | UI_FRAME_THIN);
    ui_draw_header(fb, label, "\xe6\x9c\xaa\xe9\x85\x8d\xe7\xbd\xae", true);
    ui_draw_empty_state(fb, "\xe6\x9c\xaa\xe9\x85\x8d\xe7\xbd\xae",
                        "\xe8\xaf\xb7\xe9\x80\x9a\xe8\xbf\x87\xe7\xbd\x91\xe9\xa1\xb5\xe8\xae\xbe\xe7\xbd\xae");
    ui_draw_footer(fb, "SETUP", "192.168.4.1");

    if (!display_policy_epoch_is_current(epoch)) {
        fb_destroy(fb);
        return;
    }

    epd_display_fb_free(fb);
}

static void switch_mode(int dir)
{
    int n = display_mode_count();
    if (n == 0) return;

    s_mode_idx = (s_mode_idx + dir + n) % n;

    unsigned epoch = 0;
    esp_err_t err = display_mode_show_request(s_mode_idx, &epoch);
    if (err == ESP_OK && s_mode_idx == DISPLAY_MODE_CALENDAR)
        calendar_display_wait_render_idle();

    if (!display_policy_epoch_is_current(epoch))
        return;

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "switched to %s", display_mode_name(s_mode_idx));
        power_mgr_save_mode(s_mode_idx);
        return;
    }

    ESP_LOGW(TAG, "%s unavailable, showing hint", display_mode_name(s_mode_idx));
    show_unconfigured_hint(s_mode_idx, epoch);
}

static void display_worker_task(void *arg)
{
    (void)arg;
    btn_cmd_t cmd;
    for (;;) {
        if (xQueueReceive(s_cmd_queue, &cmd, portMAX_DELAY) != pdTRUE)
            continue;

        s_busy = true;

        switch (cmd) {
        case CMD_PREV:
            switch_mode(-1);
            break;
        case CMD_NEXT:
            switch_mode(+1);
            break;
        case CMD_REFRESH:
            {
                unsigned epoch = 0;
                esp_err_t err;
                if (s_mode_idx == DISPLAY_MODE_CALENDAR) {
                    epoch = display_policy_begin_manual_display();
                    err = calendar_display_toggle_style();
                    calendar_display_wait_render_idle();
                } else {
                    err = display_mode_show_request(s_mode_idx, &epoch);
                }
                if (err == ESP_OK && display_policy_epoch_is_current(epoch))
                    ESP_LOGI(TAG, "refreshed %s", display_mode_name(s_mode_idx));
            }
            break;
        }

        s_busy = false;
    }
}

/* encoder polling */

static void post_cmd(btn_cmd_t cmd, const char *label, uint32_t tone_hz)
{
    power_mgr_reset_activity();

    if (s_busy) {
        /* 刷屏约 1.3s，这段时间的输入以前直接丢掉，用户会觉得"转不动"。
         * 队列深度是 1，用 overwrite 相当于只保留最后一次操作，刷完立刻执行。 */
        ESP_LOGI(TAG, "display busy, queued");
    }

    if (buzzer_is_initialized()) {
        (void)tone_hz;
        (void)buzzer_beep_event(BUZZER_EVENT_KEY, BUZZER_DEFAULT_FREQUENCY_HZ,
                                1, 30, 0);
    }

    ESP_LOGI(TAG, "%s", label);
    xQueueOverwrite(s_cmd_queue, &cmd);
}

static uint8_t encoder_state_from_db(void)
{
    return (uint8_t)((s_db[0].stable ? 2U : 0U) |
                     (s_db[1].stable ? 1U : 0U));
}

static void encoder_handle_transition(void)
{
    static const int8_t transition[16] = {
         0, -1,  1,  0,
         1,  0,  0, -1,
        -1,  0,  0,  1,
         0,  1, -1,  0,
    };

    uint8_t next = encoder_state_from_db();
    if (next == s_enc_state)
        return;

    int8_t delta = transition[(s_enc_state << 2) | next];
    s_enc_state = next;

    if (delta == 0) {
        /* 抖动造成的非法跳变：不能清累计量。以前这里清零，一次毛刺就把
         * 已经走了 3 个边沿的半格吞掉，于是偶尔漏一格。直接忽略即可。 */
        return;
    }

    TickType_t now = xTaskGetTickCount();
    if (s_enc_last_tick != 0 &&
        (now - s_enc_last_tick) > pdMS_TO_TICKS(ENC_IDLE_RESET_MS))
        s_enc_accum = 0;               /* 手停了，半格作废 */
    s_enc_last_tick = now;

    s_enc_accum += delta;
    if (s_enc_accum > 8)  s_enc_accum = 8;    /* 防止单方向毛刺堆积 */
    if (s_enc_accum < -8) s_enc_accum = -8;

    if (s_enc_accum >= 4) {
        s_enc_accum = 0;
        post_cmd(CMD_NEXT, "encoder next", 4600);
    } else if (s_enc_accum <= -4) {
        s_enc_accum = 0;
        post_cmd(CMD_PREV, "encoder prev", 3400);
    }
}

static void input_task(void *arg)
{
    (void)arg;
    for (;;) {
        for (int i = 0; i < INPUT_COUNT; i++) {
            int raw = gpio_get_level(input_pins[i]);
            const int need = (i < 2) ? DEBOUNCE_TICKS_ENC : DEBOUNCE_TICKS;
            if (raw != s_db[i].stable) {
                s_db[i].count++;
                if (s_db[i].count >= need) {
                    s_db[i].stable = raw;
                    s_db[i].count = 0;
                    if (i < 2) {
                        encoder_handle_transition();
                    } else if (raw == 0) {
                        post_cmd(CMD_REFRESH, "encoder press refresh", 4000);
                    }
                }
            } else {
                s_db[i].count = 0;
            }
        }
        /* CONFIG_FREERTOS_HZ=100 时 1 tick=10ms，pdMS_TO_TICKS(5) 会被整数
         * 取整成 0。vTaskDelay(0) 不产生任何阻塞，而本任务优先级(5)高于
         * IDLE(0)，会立刻重新抢占 CPU，导致 IDLE1 永远得不到调度、
         * 任务看门狗每 5s 报一次。这里强制至少睡 1 个 tick。 */
        TickType_t ticks = pdMS_TO_TICKS(POLL_MS);
        if (ticks == 0)
            ticks = 1;
        vTaskDelay(ticks);
    }
}

/* init */

esp_err_t button_init(void)
{
    uint64_t mask = 0;
    for (int i = 0; i < INPUT_COUNT; i++)
        mask |= (1ULL << input_pins[i]);

    gpio_config_t cfg = {
        .pin_bit_mask = mask,
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "gpio_config: %s", esp_err_to_name(err));
        return err;
    }

    for (int i = 0; i < INPUT_COUNT; i++) {
        s_db[i].stable = gpio_get_level(input_pins[i]);
        s_db[i].count = 0;
    }
    s_enc_state = encoder_state_from_db();
    s_enc_accum = 0;

    s_cmd_queue = xQueueCreate(1, sizeof(btn_cmd_t));
    if (!s_cmd_queue) {
        ESP_LOGE(TAG, "queue create failed");
        return ESP_ERR_NO_MEM;
    }

    BaseType_t ok;
    TaskHandle_t worker_h = NULL;
    ok = xTaskCreate(display_worker_task, "btn_disp", WORKER_STACK, NULL, 4, &worker_h);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "worker task create failed");
        vQueueDelete(s_cmd_queue);
        s_cmd_queue = NULL;
        return ESP_ERR_NO_MEM;
    }

    ok = xTaskCreate(input_task, "enc_poll", 2560, NULL, 5, NULL);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "poll task create failed");
        if (worker_h) vTaskDelete(worker_h);
        vQueueDelete(s_cmd_queue);
        s_cmd_queue = NULL;
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "encoder on A GPIO%d/B GPIO%d/S GPIO%d (active-low), %d modes registered",
             ENC_A, ENC_B, ENC_SW, display_mode_count());
    return ESP_OK;
}
