#include "version.h"
#include "status_screen.h"
#include "todo.h"
#include "calendar_sync.h"
#include "http_server.h"
#include "hal_epd.h"
#include "battery.h"
#include "wifi_manager.h"
#include "wifi_pull.h"
#include "slot_store.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"

static const char *TAG = "HTTP_SRV";

#define SIZE_PIC48   (EPD_WIDTH * EPD_HEIGHT)         /* 345,600 bytes */
#define SIZE_6COLOR  ((EPD_WIDTH * EPD_HEIGHT) / 2)   /* 172,800 bytes */
#define SIZE_MONO    ((EPD_WIDTH * EPD_HEIGHT) / 8)   /*  43,200 bytes */

static eink_http_callbacks_t s_cbs = { 0 };
static httpd_handle_t        s_server = NULL;

static void touch_activity(void)
{
    if (s_cbs.on_activity) {
        s_cbs.on_activity();
    }
}

static void url_decode(char *s)
{
    char *dst = s;
    for (char *src = s; *src; src++) {
        if (*src == '+') {
            *dst++ = ' ';
        } else if (*src == '%' && src[1] && src[2]) {
            char hex[3] = { src[1], src[2], '\0' };
            *dst++ = (char)strtol(hex, NULL, 16);
            src += 2;
        } else {
            *dst++ = *src;
        }
    }
    *dst = '\0';
}

static void set_cors_headers(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");
    httpd_resp_set_hdr(req, "Access-Control-Expose-Headers", "X-Eink-Mode");
}

static esp_err_t options_handler(httpd_req_t *req)
{
    set_cors_headers(req);
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t status_get_handler(httpd_req_t *req)
{
    touch_activity();
    set_cors_headers(req);

    int bat_mv  = battery_read_mv();
    int bat_pct = battery_mv_to_pct(bat_mv);
    int rssi    = wifi_manager_get_rssi();
    int64_t up  = esp_timer_get_time() / 1000000;
    uint32_t st = s_cbs.sleep_timeout_sec_ptr ? *s_cbs.sleep_timeout_sec_ptr : 0;

    char ip[20];
    wifi_manager_get_ip(ip, sizeof(ip));

    char json[448];
    snprintf(json, sizeof(json),
             "{\"model\":\"GDEH037E01\",\"fw\":\"" FW_VERSION "\",\"width\":%d,\"height\":%d,"
             "\"battery_mv\":%d,\"battery_pct\":%d,"
             "\"rssi\":%d,\"ip\":\"%s\",\"ap_mode\":%s,"
             "\"uptime_s\":%lld,\"sleep_timeout_s\":%lu,"
             "\"photo_sec\":%lu,\"cal_auto\":%s,"
             "\"modes\":[\"qual\",\"fast\",\"6color\",\"mono\"]}",
             EPD_WIDTH, EPD_HEIGHT,
             bat_mv, bat_pct,
             rssi, ip, wifi_manager_is_ap_mode() ? "true" : "false",
             (long long)up, (unsigned long)st,
             (unsigned long)wifi_pull_get_interval(),
             calendar_active() ? "true" : "false");

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}

static esp_err_t display_post_handler(httpd_req_t *req)
{
    touch_activity();
    set_cors_headers(req);

    char query[192] = { 0 };
    char mode[16]   = "qual";
    char slot_s[16] = "photo";
    char idx_s[16]  = "auto";
    char name_s[32] = { 0 };
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        httpd_query_key_value(query, "mode", mode, sizeof(mode));
        httpd_query_key_value(query, "slot", slot_s, sizeof(slot_s));
        httpd_query_key_value(query, "idx",  idx_s,  sizeof(idx_s));
        if (httpd_query_key_value(query, "name", name_s, sizeof(name_s)) == ESP_OK) {
            url_decode(name_s);
        }
    }
    display_slot_t slot = slot_from_name(slot_s);
    int photo_idx = strcmp(idx_s, "auto") == 0 ? -1 : atoi(idx_s);

    size_t expected_len = 0;
    if (strcmp(mode, "qual") == 0 || strcmp(mode, "fast") == 0) {
        expected_len = SIZE_PIC48;
    } else if (strcmp(mode, "6color") == 0) {
        expected_len = SIZE_6COLOR;
    } else if (strcmp(mode, "mono") == 0) {
        expected_len = SIZE_MONO;
    } else {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Unknown mode (use qual|fast|6color|mono)");
        return ESP_FAIL;
    }

    if (req->content_len != expected_len) {
        char msg[128];
        snprintf(msg, sizeof(msg), "Invalid payload size: got %d, expected %u for mode '%s'",
                 req->content_len, (unsigned)expected_len, mode);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, msg);
        return ESP_FAIL;
    }

    uint8_t *buf = (uint8_t *)heap_caps_malloc(expected_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "PSRAM alloc failed");
        return ESP_FAIL;
    }

    size_t received = 0;
    int timeouts = 0;
    while (received < expected_len) {
        int r = httpd_req_recv(req, (char *)(buf + received), expected_len - received);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts <= 10) {
                continue;
            }
            ESP_LOGE(TAG, "Receive failed at %u/%u bytes", (unsigned)received, (unsigned)expected_len);
            heap_caps_free(buf);
            httpd_resp_send_err(req, HTTPD_408_REQ_TIMEOUT, "Receive interrupted");
            return ESP_FAIL;
        }
        timeouts = 0;
        received += (size_t)r;
    }

    ESP_LOGI(TAG, "Received %u bytes for mode '%s', refreshing EPD...", (unsigned)received, mode);
    int64_t t0 = esp_timer_get_time();

    if (!hal_epd_lock(true)) {
        heap_caps_free(buf);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Display busy");
        return ESP_FAIL;
    }
    todo_stop();
    wifi_pull_invalidate_frame();
    if (strcmp(mode, "qual") == 0) {
        hal_epd_display_pic48_mode(buf, 1);
    } else if (strcmp(mode, "fast") == 0) {
        hal_epd_display_pic48_mode(buf, 0);
    } else if (strcmp(mode, "6color") == 0) {
        hal_epd_display_init();
        hal_epd_display_raw4bpp(buf);
    } else if (strcmp(mode, "mono") == 0) {
        hal_epd_display_mono(buf);
    }
    if (slot == SLOT_PHOTO) {
        photo_save(photo_idx, mode, name_s, buf, expected_len);
    } else {
        if (slot == SLOT_CALENDAR) calendar_invalidate();
        slot_save(slot, mode, buf, expected_len);
    }
    status_record_update();
    hal_epd_unlock();

    heap_caps_free(buf);
    touch_activity();

    int64_t elapsed_ms = (esp_timer_get_time() - t0) / 1000;
    ESP_LOGI(TAG, "EPD refresh done in %lld ms", (long long)elapsed_ms);

    char resp[128];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"mode\":\"%s\",\"refresh_ms\":%lld}",
             mode, (long long)elapsed_ms);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, resp);
}

static esp_err_t clear_post_handler(httpd_req_t *req)
{
    touch_activity();
    set_cors_headers(req);

    int64_t t0 = esp_timer_get_time();
    if (!hal_epd_lock(true)) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Display busy");
        return ESP_FAIL;
    }
    todo_stop();
    wifi_pull_invalidate_frame();
    hal_epd_display_init();
    hal_epd_display_white();
    slot_clear(slot_get_active());
    hal_epd_unlock();
    touch_activity();

    int64_t elapsed_ms = (esp_timer_get_time() - t0) / 1000;
    char resp[96];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"refresh_ms\":%lld}", (long long)elapsed_ms);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, resp);
}

static esp_err_t sleep_post_handler(httpd_req_t *req)
{
    set_cors_headers(req);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true,\"sleeping\":true}");

    if (s_cbs.on_sleep_request) {
        s_cbs.on_sleep_request();
    }
    return ESP_OK;
}

static esp_err_t calendar_post_handler(httpd_req_t *req)
{
    touch_activity();
    set_cors_headers(req);
    if (req->content_len <= 0 || req->content_len >= 320) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid calendar payload");
        return ESP_FAIL;
    }
    char body[320] = { 0 };
    int got = 0, timeouts = 0;
    while (got < req->content_len) {
        int r = httpd_req_recv(req, body + got, req->content_len - got);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts <= 5) continue;
            httpd_resp_send_err(req, HTTPD_408_REQ_TIMEOUT, "Receive interrupted");
            return ESP_FAIL;
        }
        timeouts = 0;
        got += r;
    }
    body[got] = '\0';
    cJSON *opts = cJSON_Parse(body);
    if (!opts) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
        return ESP_FAIL;
    }
    calendar_accept(opts);
    cJSON_Delete(opts);
    if (!calendar_active()) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid calendar options");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}


static esp_err_t config_post_handler(httpd_req_t *req)
{
    touch_activity();
    set_cors_headers(req);

    char query[256] = { 0 };
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Pass ?ssid=...&pass=... and/or &sleep_timeout_s=...");
        return ESP_FAIL;
    }

    char ssid[33] = { 0 };
    char pass[65] = { 0 };
    char pull_url[192] = { 0 };
    char pull_sec_str[16] = { 0 };
    char st_str[16] = { 0 };
    bool reboot_needed = false;

    if (httpd_query_key_value(query, "sleep_timeout_s", st_str, sizeof(st_str)) == ESP_OK) {
        uint32_t val = (uint32_t)strtoul(st_str, NULL, 10);
        if (s_cbs.on_set_sleep_timeout) {
            s_cbs.on_set_sleep_timeout(val);
        }
    }

    if (httpd_query_key_value(query, "pull_url", pull_url, sizeof(pull_url)) == ESP_OK) {
        url_decode(pull_url);
        uint32_t psec = wifi_pull_get_interval();
        if (httpd_query_key_value(query, "pull_sec", pull_sec_str, sizeof(pull_sec_str)) == ESP_OK && pull_sec_str[0] != '\0') {
            psec = (uint32_t)strtoul(pull_sec_str, NULL, 10);
            if (psec > 0 && psec < 60) psec = 60;
        }
        wifi_pull_save_config(pull_url, psec);
        reboot_needed = true;
    } else if (httpd_query_key_value(query, "pull_sec", pull_sec_str, sizeof(pull_sec_str)) == ESP_OK && pull_sec_str[0] != '\0') {
        uint32_t psec = (uint32_t)strtoul(pull_sec_str, NULL, 10);
        if (psec > 0 && psec < 60) psec = 60;
        wifi_pull_set_interval(psec);
    }

    if (httpd_query_key_value(query, "ssid", ssid, sizeof(ssid)) == ESP_OK && ssid[0] != '\0') {
        httpd_query_key_value(query, "pass", pass, sizeof(pass));
        url_decode(ssid);
        url_decode(pass);
        wifi_manager_save_credentials(ssid, pass);
        reboot_needed = true;
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, reboot_needed ? "{\"ok\":true,\"rebooting\":true}" : "{\"ok\":true}");

    if (reboot_needed) {
        vTaskDelay(pdMS_TO_TICKS(500));
        esp_restart();
    }
    return ESP_OK;
}

static esp_err_t photos_get_handler(httpd_req_t *req)
{
    touch_activity();
    set_cors_headers(req);
    char json[512];
    photo_list_json(json, sizeof(json));
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}

static esp_err_t photo_get_handler(httpd_req_t *req)
{
    touch_activity();
    set_cors_headers(req);
    char query[64] = { 0 }, idx_s[16] = "0";
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        httpd_query_key_value(query, "i", idx_s, sizeof(idx_s));
    }
    int idx = atoi(idx_s);
    char mode[16] = { 0 };
    uint8_t *buf = NULL;
    size_t len = 0;
    if (!photo_read_raw(idx, mode, sizeof(mode), &buf, &len)) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Photo slot empty");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "X-Eink-Mode", mode);
    esp_err_t err = httpd_resp_send(req, (const char *)buf, len);
    heap_caps_free(buf);
    return err;
}

static esp_err_t photo_show_post_handler(httpd_req_t *req)
{
    touch_activity();
    set_cors_headers(req);
    char query[64] = { 0 }, idx_s[16] = "0";
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        httpd_query_key_value(query, "i", idx_s, sizeof(idx_s));
    }
    int idx = atoi(idx_s);
    if (!photo_has(idx)) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Photo slot empty");
        return ESP_FAIL;
    }
    if (!hal_epd_lock(true)) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Display busy");
        return ESP_FAIL;
    }
    todo_stop();
    wifi_pull_invalidate_frame();
    bool ok = photo_display(idx);
    hal_epd_unlock();
    touch_activity();
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, ok ? "{\"ok\":true}" : "{\"ok\":false}");
}

static esp_err_t photo_delete_post_handler(httpd_req_t *req)
{
    touch_activity();
    set_cors_headers(req);
    char query[64] = { 0 }, idx_s[16] = "0";
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        httpd_query_key_value(query, "i", idx_s, sizeof(idx_s));
    }
    if (!hal_epd_lock(true)) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Display busy");
        return ESP_FAIL;
    }
    bool ok = photo_delete(atoi(idx_s));
    hal_epd_unlock();
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, ok ? "{\"ok\":true}" : "{\"ok\":false}");
}

static esp_err_t batlog_get_handler(httpd_req_t *req)
{
    touch_activity();
    set_cors_headers(req);
    char *json = heap_caps_malloc(2560, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!json) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
        return ESP_FAIL;
    }
    bat_log_to_json(json, 2560);
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_sendstr(req, json);
    heap_caps_free(json);
    return err;
}

static esp_err_t root_get_handler(httpd_req_t *req)
{
    touch_activity();
    static const char *html =
        "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\"><title>" PRODUCT_NAME " Wi-Fi settings (v" FW_VERSION ")</title>"
        "<style>body{font:16px/1.5 system-ui,sans-serif;max-width:440px;margin:32px auto;padding:0 16px;color:#172338}"
        "input,button,select{width:100%;font:inherit;padding:10px;margin:6px 0;box-sizing:border-box;border:1px solid #9ba8bc;border-radius:8px}"
        "button{margin-top:18px;background:#1849bc;color:white}summary{cursor:pointer;margin:12px 0}h1{font-size:24px}"
        "label{font-weight:600;display:block;margin-top:8px}</style></head><body>"
        "<h1>Connect your display</h1><p>Use the same 2.4 GHz Wi-Fi network as your computer.</p>"
        "<form id=\"setup\"><label for=\"s\">Wi-Fi name</label><input id=\"s\" autocapitalize=\"none\" autocomplete=\"off\" maxlength=\"32\" required>"
        "<label for=\"p\">Wi-Fi password</label><input id=\"p\" type=\"password\" autocomplete=\"new-password\" maxlength=\"63\">"
        "<details><summary>Advanced settings</summary>"
        "<label for=\"u\">Studio address</label><input id=\"u\" placeholder=\"Find automatically\">"
        "<label for=\"iv\">Default update schedule</label><select id=\"iv\"><option value=\"900\">Every 15 minutes</option>"
        "<option value=\"1800\">Every 30 minutes</option><option value=\"3600\" selected>Every hour</option>"
        "<option value=\"7200\">Every 2 hours</option><option value=\"86400\">Every day</option></select>"
        "<label><input type=\"checkbox\" id=\"manual\" style=\"width:auto\"> Only receive images sent directly</label></details>"
        "<button id=\"save\">Save and restart</button></form><p role=\"status\" id=\"result\"></p>"
        "<script>const el=id=>document.getElementById(id);"
        "el('setup').onsubmit=async event=>{"
        "event.preventDefault();"
        "const q=new URLSearchParams({ssid:el('s').value,pass:el('p').value,pull_url:el('manual').checked?'':(el('u').value.trim()||'auto'),pull_sec:el('iv').value});"
        "el('save').disabled=true;"
        "el('result').textContent='Saving settings...';"
        "try{const r=await fetch('/config?'+q,{method:'POST'});"
        "if(!r.ok||!(await r.json()).ok)throw Error();"
        "el('p').value='';el('result').textContent='Saved. The display is restarting. Reconnect your computer or phone to your usual Wi-Fi.'}"
        "catch{el('save').disabled=false;el('result').textContent='Unable to confirm the change. Check the Wi-Fi details and try again.'}"
        "}</script></body></html>";
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_sendstr(req, html);
}

esp_err_t eink_http_server_start(const eink_http_callbacks_t *cbs)
{
    if (cbs) {
        s_cbs = *cbs;
    }
    if (s_server) {
        return ESP_OK;
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 8192;
    config.recv_wait_timeout = 30;
    config.send_wait_timeout = 30;
    config.max_uri_handlers = 16;

    httpd_handle_t server = NULL;
    esp_err_t err = httpd_start(&server, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start HTTP server: %s", esp_err_to_name(err));
        return err;
    }

    const httpd_uri_t uris[] = {
        { .uri = "/",             .method = HTTP_GET,     .handler = root_get_handler },
        { .uri = "/status",       .method = HTTP_GET,     .handler = status_get_handler },
        { .uri = "/api/batlog",   .method = HTTP_GET,     .handler = batlog_get_handler },
        { .uri = "/photos",       .method = HTTP_GET,     .handler = photos_get_handler },
        { .uri = "/photo",        .method = HTTP_GET,     .handler = photo_get_handler },
        { .uri = "/photo/show",   .method = HTTP_POST,    .handler = photo_show_post_handler },
        { .uri = "/photo/delete", .method = HTTP_POST,    .handler = photo_delete_post_handler },
        { .uri = "/display",      .method = HTTP_POST,    .handler = display_post_handler },
        { .uri = "/clear",        .method = HTTP_POST,    .handler = clear_post_handler },
        { .uri = "/sleep",        .method = HTTP_POST,    .handler = sleep_post_handler },
        { .uri = "/calendar",     .method = HTTP_POST,    .handler = calendar_post_handler },
        { .uri = "/config",       .method = HTTP_POST,    .handler = config_post_handler },
        { .uri = "/*",            .method = HTTP_OPTIONS, .handler = options_handler },
    };

    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(server, &uris[i]);
    }

    s_server = server;
    ESP_LOGI(TAG, "HTTP server started on port %d", config.server_port);
    return ESP_OK;
}

void eink_http_server_stop(void)
{
    if (!s_server) return;
    httpd_stop(s_server);
    s_server = NULL;
}
