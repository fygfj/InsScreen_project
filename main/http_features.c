#include "http_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_http_server.h"
#include "esp_log.h"

#include "cJSON.h"
#include "calendar_display.h"
#include "buzzer.h"
#include "button.h"
#include "display_mode.h"
#include "display_policy.h"
#include "power_mgr.h"

__attribute__((unused)) static const char *TAG = "http_feat";

/* ── POST /calendar_show ──────────────────────────────────────────── */

esp_err_t feat_calendar_show_post(httpd_req_t *req)
{
    if (!http_check_basic_auth(req)) return ESP_OK;
    if (!http_require_epd_ready(req))
        return ESP_OK;

    int year = 0, month = 0;
    if (req->content_len > 0) {
        char buf[128];
        if (http_read_request_body(req, buf, sizeof(buf), "请求体错误")) {
            cJSON *root = cJSON_Parse(buf);
            if (root) {
                cJSON *jy = cJSON_GetObjectItem(root, "year");
                cJSON *jm = cJSON_GetObjectItem(root, "month");
                if (jy && cJSON_IsNumber(jy)) year  = jy->valueint;
                if (jm && cJSON_IsNumber(jm)) month = jm->valueint;
                cJSON_Delete(root);
            }
        } else {
            return ESP_OK;
        }
    }

    unsigned epoch = display_policy_begin_manual_display();
    esp_err_t err = calendar_display_show(year, month);
    if (err == ESP_OK)
        calendar_display_wait_render_idle();
    if (err == ESP_OK) {
        if (display_policy_epoch_is_current(epoch)) {
            button_set_current_mode(DISPLAY_MODE_CALENDAR);
            power_mgr_save_mode(DISPLAY_MODE_CALENDAR);
            (void)buzzer_beep_event(BUZZER_EVENT_CONTENT, 4200, 2, 45, 60);
        } else {
            err = ESP_ERR_INVALID_STATE;
        }
    }
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE)
        (void)buzzer_beep_event(BUZZER_EVENT_DISPLAY_ERROR, 1800, 3, 70, 90);
    char json[96];
    snprintf(json, sizeof(json), "{\"ok\":%s,\"canceled\":%s}",
             err == ESP_OK ? "true" : "false",
             err == ESP_ERR_INVALID_STATE ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}
