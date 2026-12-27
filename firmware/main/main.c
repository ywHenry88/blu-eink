#include "calendar_sync.h"
#include "todo.h"
#include "slot_store.h"
#include <stdio.h>
#include <time.h>
#include <stdbool.h>
#include <string.h>
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#include "version.h"
#include "hal_epd.h"
#include "battery.h"
#include "status_screen.h"
#include "sw1.h"
#include "wifi_manager.h"
#include "wifi_pull.h"
#include "http_server.h"
#include "ble_service.h"

static const char *TAG = "MAIN";
static const char *NVS_NS = "eink_cfg";

static volatile int64_t  s_last_activity_us = 0;
static volatile bool     s_sleep_requested  = false;
static uint32_t          s_sleep_timeout_s  = CONFIG_EINK_IDLE_SLEEP_SEC;

static RTC_DATA_ATTR status_info_t status;
static RTC_DATA_ATTR uint8_t s_pull_fails;
static RTC_DATA_ATTR uint8_t s_cal_fails;
static RTC_DATA_ATTR int64_t  s_sleep_epoch;
static RTC_DATA_ATTR uint32_t s_sleep_req_s;
static RTC_DATA_ATTR float    s_rc_scale;
static uint8_t s_boot_wake_cause = 0;

static void calibrate_rc_clock(void)
{
    time_t now = time(NULL);
    if (now < 1735689600 || s_sleep_epoch < 1735689600 || s_sleep_req_s < 3600) return;
    int64_t elapsed = (int64_t)now - s_sleep_epoch;
    if (elapsed >= 1800 && elapsed <= (int64_t)s_sleep_req_s * 2) {
        float meas = (float)s_sleep_req_s / (float)elapsed;
        if (meas >= 0.93f && meas <= 1.08f) {
            s_rc_scale = (s_rc_scale < 0.90f || s_rc_scale > 1.10f)
                         ? meas : (0.7f * s_rc_scale + 0.3f * meas);
            ESP_LOGI(TAG, "RC sleep drift calibrated: req=%lu s, actual=%lld s -> scale=%.4f",
                     (unsigned long)s_sleep_req_s, (long long)elapsed, s_rc_scale);
        }
    }
    s_sleep_epoch = 0;
    s_sleep_req_s = 0;
}

static uint32_t scale_rc_sleep(uint32_t real_sec)
{
    float sc = (s_rc_scale >= 0.93f && s_rc_scale <= 1.08f) ? s_rc_scale : 1.0f;
    return (uint32_t)((double)real_sec * (double)sc + 0.5);
}

static void on_activity(void)      { s_last_activity_us = esp_timer_get_time(); }
static void on_sleep_request(void) { s_sleep_requested = true; }

static void on_set_sleep_timeout(uint32_t timeout_sec)
{
    s_sleep_timeout_s = timeout_sec;
    nvs_handle_t nvs;
    if (nvs_open(NVS_NS, NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_u32(nvs, "sleep_sec", timeout_sec);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
    ESP_LOGI(TAG, "Idle sleep timeout updated to %lu s", (unsigned long)timeout_sec);
}

static void load_sleep_timeout(void)
{
    nvs_handle_t nvs;
    if (nvs_open(NVS_NS, NVS_READONLY, &nvs) == ESP_OK) {
        uint32_t val = 0;
        if (nvs_get_u32(nvs, "sleep_sec", &val) == ESP_OK) {
            s_sleep_timeout_s = val;
        }
        nvs_close(nvs);
    }
}

static void ext_flash_deep_power_down(void)
{
    /* W25Q64 (U5) is on always-on 3V3: send 0xB9 Deep Power-Down and hold CS HIGH */
    gpio_hold_dis(PIN_FLASH_CS);

    gpio_config_t out_cfg = {
        .pin_bit_mask = (1ULL << PIN_FLASH_SCLK) | (1ULL << PIN_FLASH_MOSI) | (1ULL << PIN_FLASH_CS),
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&out_cfg);

    gpio_set_level(PIN_FLASH_CS, 1);
    gpio_set_level(PIN_FLASH_SCLK, 0);
    gpio_set_level(PIN_FLASH_MOSI, 0);
    esp_rom_delay_us(5);

    gpio_set_level(PIN_FLASH_CS, 0);
    esp_rom_delay_us(2);
    uint8_t cmd = 0xB9;
    for (int bit = 7; bit >= 0; bit--) {
        gpio_set_level(PIN_FLASH_MOSI, (cmd >> bit) & 1);
        esp_rom_delay_us(1);
        gpio_set_level(PIN_FLASH_SCLK, 1);
        esp_rom_delay_us(1);
        gpio_set_level(PIN_FLASH_SCLK, 0);
    }
    esp_rom_delay_us(2);
    gpio_set_level(PIN_FLASH_CS, 1);
    esp_rom_delay_us(10);

    gpio_config_t in_cfg = {
        .pin_bit_mask = (1ULL << PIN_FLASH_SCLK) | (1ULL << PIN_FLASH_MOSI),
        .mode = GPIO_MODE_INPUT,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .pull_up_en = GPIO_PULLUP_DISABLE,
    };
    gpio_config(&in_cfg);

    gpio_config_t miso_off = {
        .pin_bit_mask = (1ULL << PIN_FLASH_MISO),
        .mode = GPIO_MODE_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .pull_up_en = GPIO_PULLUP_DISABLE,
    };
    gpio_config(&miso_off);

    gpio_hold_en(PIN_FLASH_CS);
    gpio_deep_sleep_hold_en();
}

static void wait_button_release(uint32_t max_ms)
{
    int64_t deadline = esp_timer_get_time() + (int64_t)max_ms * 1000;
    while (!gpio_get_level(PIN_WAKE_BUTTON) && esp_timer_get_time() < deadline) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

static void enter_deep_sleep(uint32_t timer_sec)
{
    if (timer_sec > 0) {
        ESP_LOGI(TAG, "Entering deep sleep for %lu s (or press SW1 to wake)...",
                 (unsigned long)timer_sec);
        esp_sleep_enable_timer_wakeup((uint64_t)timer_sec * 1000000ULL);
    } else {
        ESP_LOGI(TAG, "Entering deep sleep (press SW1 to wake)...");
    }

    /* Record battery & wake history in NVS before tearing down peripherals. */
    int sleep_mv = battery_read_mv();
    bat_log_record(s_boot_wake_cause, sleep_mv, battery_mv_to_pct(sleep_mv),
                   (uint8_t)slot_get_active(), timer_sec);

    time_t sleep_now = time(NULL);
    s_sleep_epoch = (sleep_now >= 1735689600 && timer_sec > 0) ? (int64_t)sleep_now : 0;
    s_sleep_req_s = timer_sec;

    /* Wait for any active EPD refresh to finish before tearing down BLE/HTTP/Wi-Fi/SPI. */
    bool locked = hal_epd_lock(true);
    eink_ble_stop();
    eink_http_server_stop();
    wifi_manager_stop();
    hal_epd_sleep();
    hal_epd_deinit();
    if (locked) hal_epd_unlock();
    battery_deinit();
    ext_flash_deep_power_down();

    /* Ensure SW1 is released before arming active-low EXT0 wakeup.
     * PCB has external 10 kOhm pull-up R13 on GPIO0, so disable internal RTC pulls. */
    wait_button_release(5000);
    if (gpio_get_level(PIN_WAKE_BUTTON)) {
        esp_sleep_enable_ext0_wakeup(PIN_WAKE_BUTTON, 0);
        rtc_gpio_pullup_dis(PIN_WAKE_BUTTON);
        rtc_gpio_pulldown_dis(PIN_WAKE_BUTTON);
    } else {
        ESP_LOGW(TAG, "SW1 stuck LOW after 5 s; skipping EXT0 wakeup");
        if (timer_sec == 0) esp_sleep_enable_timer_wakeup(60ULL * 1000000ULL);
    }
    esp_deep_sleep_start();
}

static uint32_t backoff_retry_sec(uint32_t normal_interval_s)
{
    static const uint32_t steps[] = { 300, 900, 1800, 3600 };
    uint32_t base = steps[s_pull_fails < 4 ? s_pull_fails : 3];
    if (s_pull_fails < 4) s_pull_fails++;
    if (normal_interval_s > 0 && normal_interval_s < base) return normal_interval_s;
    if (s_pull_fails >= 4 && normal_interval_s > base) return normal_interval_s;
    return base;
}

static uint32_t sleep_for_active_slot(uint32_t retry_s)
{
    display_slot_t active = slot_get_active();
    if (active == SLOT_CALENDAR) {
        if (!calendar_active()) return 0;
        time_t now = time(NULL);
        if (now >= 1735689600) {
            s_cal_fails = 0;
            /* Target 00:01:00 HKT (+60 s margin) scaled by learned RC drift so slow RTC never misses midnight. */
            return scale_rc_sleep(calendar_until_midnight(now) + 60);
        }
        /* Clock unavailable: back off 1h -> 3h -> 6h -> 12h so Wi-Fi/SNTP outages don't drain battery. */
        static const uint32_t cal_steps[] = { 3600, 10800, 21600, 43200 };
        uint32_t wait_s = cal_steps[s_cal_fails < 4 ? s_cal_fails : 3];
        if (s_cal_fails < 4) s_cal_fails++;
        return wait_s;
    }
    if (active == SLOT_PHOTO) {
        uint32_t psec = wifi_pull_get_interval();
        if (psec == 0) return 0;
        char tmp[8];
        bool has_pull = wifi_pull_get_url(tmp, sizeof(tmp));
        if (has_pull) {
            return retry_s > 0 ? retry_s : psec;
        }
        /* Standalone multi-photo album: auto-cycle on-device photos offline */
        if (photo_count() > 1) {
            return psec;
        }
        return 0;
    }
    /* Badge mode: always static/manual (SW1 to wake) */
    return 0;
}

static void remember_network(void)
{
    if (wifi_manager_is_connected()) {
        status.rssi = wifi_manager_get_rssi();
        wifi_manager_get_ip(status.ip, sizeof(status.ip));
    }
}

static bool show_status(bool setup)
{
    if (!hal_epd_lock(false)) return false;
    uint8_t *pixels = heap_caps_malloc(STATUS_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!pixels) {
        ESP_LOGE(TAG, "Cannot allocate status buffer");
        hal_epd_unlock();
        return false;
    }
    char pull_tmp[8];
    display_slot_t active = slot_get_active();
    status.setup = setup;
    status.cal_auto = calendar_active();
    status.calendar = (active == SLOT_CALENDAR && status.cal_auto);
    status.photo_sec = wifi_pull_get_interval();
    status.pull = (active == SLOT_PHOTO) && (wifi_pull_get_url(pull_tmp, sizeof(pull_tmp)) || photo_count() > 1);
    status.interval = (active == SLOT_PHOTO) ? status.photo_sec : 0;
    status.mv = battery_read_mv();
    status.percent = battery_mv_to_pct(status.mv);
    strlcpy(status.studio, wifi_pull_last_studio(), sizeof(status.studio));
    status_format_last_update(status.last_update, sizeof(status.last_update));
    todo_hide();
    status_render(pixels, &status);
    hal_epd_display_init();
    hal_epd_display_raw4bpp(pixels);
    slot_set_status_shown(true);
    calendar_invalidate();
    wifi_pull_invalidate_frame();
    heap_caps_free(pixels);
    hal_epd_unlock();
    ESP_LOGI(TAG, "Status displayed (%d mV, %d%%, slot=%s)",
             status.mv, status.percent, slot_name(slot_get_active()));
    return true;
}

static bool show_connect_overlay(void)
{
    if (!hal_epd_lock(false)) return false;
    uint8_t *mono = heap_caps_malloc(CONNECT_MONO_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!mono) {
        ESP_LOGE(TAG, "Cannot allocate connect overlay buffer");
        hal_epd_unlock();
        return false;
    }
    status_format_last_update(status.last_update, sizeof(status.last_update));
    status_render_connect_mono(mono, &status);
    hal_epd_display_mono(mono);
    slot_set_status_shown(true);
    calendar_invalidate();
    wifi_pull_invalidate_frame();
    heap_caps_free(mono);
    hal_epd_unlock();
    ESP_LOGI(TAG, "Connect overlay displayed (fast mono)");
    return true;
}

static int64_t measure_hold(bool button_wake, int64_t limit_us)
{
    if (gpio_get_level(PIN_WAKE_BUTTON)) return 0;
    int64_t start = button_wake ? 0 : esp_timer_get_time();
    int64_t held = 0;
    while (!gpio_get_level(PIN_WAKE_BUTTON) && held < limit_us) {
        vTaskDelay(pdMS_TO_TICKS(20));
        held = esp_timer_get_time() - start;
    }
    return held;
}

static bool wait_second_click(void)
{
    /* First press already released; wait up to SW1_DBLCLICK_US for a second press. */
    int64_t deadline = esp_timer_get_time() + SW1_DBLCLICK_US;
    while (esp_timer_get_time() < deadline) {
        if (!gpio_get_level(PIN_WAKE_BUTTON)) {
            vTaskDelay(pdMS_TO_TICKS(25));
            if (!gpio_get_level(PIN_WAKE_BUTTON)) {
                wait_button_release(1500);
                return true;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return false;
}

static bool has_any_saved_slot(void)
{
    return slot_has(SLOT_PHOTO) || slot_has(SLOT_BADGE) || slot_has(SLOT_CALENDAR);
}

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }

    load_sleep_timeout();

    rtc_gpio_deinit(PIN_WAKE_BUTTON);
    gpio_config_t btn_cfg = {
        .pin_bit_mask = (1ULL << PIN_WAKE_BUTTON),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&btn_cfg);

    esp_sleep_wakeup_cause_t wake_cause = esp_sleep_get_wakeup_cause();
    s_boot_wake_cause = (uint8_t)wake_cause;
    int64_t press_start = (wake_cause == ESP_SLEEP_WAKEUP_EXT0) ? 0 : esp_timer_get_time();
    int64_t held = measure_hold(wake_cause == ESP_SLEEP_WAKEUP_EXT0, SW1_SETUP_US);
    bool setup_hold = false;
    bool status_hold = false;
    bool connect_shown = false;

    battery_init();
    hal_epd_init();

    /* Immediate visual feedback at 2.0 s so the user knows to release SW1. */
    if (held >= SW1_SETUP_US) {
        show_connect_overlay();
        connect_shown = true;
        while (!gpio_get_level(PIN_WAKE_BUTTON) &&
               (esp_timer_get_time() - press_start) < SW1_STATUS_US) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        held = esp_timer_get_time() - press_start;
        if (!gpio_get_level(PIN_WAKE_BUTTON) && held >= SW1_STATUS_US) {
            status_hold = true;
        } else {
            setup_hold = true;
        }
    }

    int bat_mv = battery_read_mv();
    ESP_LOGI(TAG, "%s FW v%s Boot (wake=%d, rst=%d, held=%lld ms, slot=%s) | Battery: %d mV (%d%%)",
             PRODUCT_NAME, FW_VERSION,
             (int)wake_cause, (int)esp_reset_reason(), (long long)(held / 1000), slot_name(slot_get_active()),
             bat_mv, battery_mv_to_pct(bat_mv));
    if (wake_cause == ESP_SLEEP_WAKEUP_UNDEFINED) {
        bat_log_dump_serial();
    }

    char pull_url[192] = { 0 };
    bool has_pull_url = wifi_pull_get_url(pull_url, sizeof(pull_url));
    uint32_t retry_s = 0;
    status.pull = has_pull_url || (photo_count() > 1);
    status.calendar = (slot_get_active() == SLOT_CALENDAR && calendar_active());
    status.interval = wifi_pull_get_interval();

    /* Interactive To-Do wake path */
    if (wake_cause == ESP_SLEEP_WAKEUP_EXT0 && todo_visible() && !setup_hold && !status_hold) {
        task_action_t action = task_wake_action(held);
        if (action == TASK_HOLD) action = todo_edit();
        if (action == TASK_CANCEL) enter_deep_sleep(sleep_for_active_slot(0));
        if (action == TASK_SETUP) setup_hold = true;
        if (action == TASK_STATUS) status_hold = true;
    }

    /* 1. Long hold (>= 5 s): Device Status screen -> deep sleep */
    if (status_hold) {
        show_status(false);
        wait_button_release(5000);
        enter_deep_sleep(sleep_for_active_slot(0));
    }

    /* 2. Short SW1 click from deep sleep:
     *    - Double-click in Photo mode (when >1 photo saved): cycle to next photo
     *    - Single-click: return from Status OR cycle Photo -> Badge -> Calendar */
    if (wake_cause == ESP_SLEEP_WAKEUP_EXT0 && !setup_hold && has_any_saved_slot()) {
        display_slot_t current = slot_get_active();
        bool double_click = false;
        if (!slot_is_status_shown() && current == SLOT_PHOTO && photo_count() > 1) {
            double_click = wait_second_click();
        }

        if (double_click) {
            int cur_p = photo_get_active();
            int nxt_p = photo_next(cur_p);
            ESP_LOGI(TAG, "SW1 double-click in photo: %d -> %d", cur_p, nxt_p);
            if (hal_epd_lock(true)) {
                if (photo_display(nxt_p)) status_record_update();
                hal_epd_unlock();
            }
            enter_deep_sleep(sleep_for_active_slot(0));
        }

        display_slot_t target = slot_is_status_shown() ? current : slot_next(current);
        ESP_LOGI(TAG, "SW1 click: %s -> %s",
                 slot_is_status_shown() ? "status" : slot_name(current),
                 slot_name(target));

        bool wifi_ok = false;
        if (target == SLOT_CALENDAR && calendar_active()) {
            if (wifi_manager_start_sta_only(8000) == ESP_OK) {
                remember_network();
                wifi_ok = wifi_manager_is_connected();
            }
        }
        if (hal_epd_lock(true)) {
            if (slot_display(target, wifi_ok)) status_record_update();
            hal_epd_unlock();
        }
        enter_deep_sleep(sleep_for_active_slot(0));
    }

    /* 3. Timer wakeup: each mode follows its own independent schedule */
    if (wake_cause == ESP_SLEEP_WAKEUP_TIMER) {
        display_slot_t active = slot_get_active();

        if (active == SLOT_CALENDAR && calendar_active()) {
            if (wifi_manager_start_sta_only(8000) == ESP_OK) remember_network();
            if (hal_epd_lock(true)) {
                calendar_offline_timer(wifi_manager_is_connected());
                hal_epd_unlock();
            }
            if (wifi_manager_is_connected()) calibrate_rc_clock();
            enter_deep_sleep(sleep_for_active_slot(0));
        }
        if (active == SLOT_PHOTO) {
            uint32_t psec = wifi_pull_get_interval();
            if (psec == 0) {
                enter_deep_sleep(0);
            }
            bool multi_photo = (photo_count() > 1);
            if (has_pull_url) {
                if (wifi_manager_start_sta_only(8000) == ESP_OK) remember_network();
                if (wifi_manager_is_connected()) {
                    uint32_t next_sleep_s = psec;
                    esp_err_t err = ESP_ERR_TIMEOUT;
                    if (hal_epd_lock(true)) {
                        err = wifi_pull_run_once(false, &next_sleep_s);
                        hal_epd_unlock();
                    }
                    if (err == ESP_OK) {
                        status_record_update();
                        s_pull_fails = 0;
                        enter_deep_sleep(next_sleep_s);
                    }
                    if (!multi_photo) {
                        retry_s = backoff_retry_sec(next_sleep_s);
                        ESP_LOGW(TAG, "Scheduled pull failed (%s); retry in %lu s",
                                 esp_err_to_name(err), (unsigned long)retry_s);
                        enter_deep_sleep(retry_s);
                    }
                    ESP_LOGI(TAG, "Studio unreachable (%s); falling back to on-device photo slideshow",
                             esp_err_to_name(err));
                } else if (!multi_photo) {
                    retry_s = backoff_retry_sec(psec);
                    enter_deep_sleep(retry_s);
                } else {
                    ESP_LOGI(TAG, "Wi-Fi unavailable; falling back to on-device photo slideshow");
                }
            }
            if (multi_photo) {
                s_pull_fails = 0;
                int cur_p = photo_get_active();
                int nxt_p = photo_next(cur_p);
                ESP_LOGI(TAG, "Photo auto-slideshow: %d -> %d (every %lu s)",
                         cur_p, nxt_p, (unsigned long)psec);
                if (hal_epd_lock(true)) {
                    if (photo_display(nxt_p)) status_record_update();
                    hal_epd_unlock();
                }
                enter_deep_sleep(psec);
            }
        }
        enter_deep_sleep(sleep_for_active_slot(0));
    }

    /* 4. Setup / Push mode (2-5 s hold, cold boot/USB reset, or no saved slots yet) */
    if (!connect_shown) {
        show_connect_overlay();
    }
    esp_err_t wifi_err = wifi_manager_start();
    if (wifi_err != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi setup failed (%s); continuing with BLE-only mode", esp_err_to_name(wifi_err));
    } else {
        remember_network();
    }

    ESP_LOGI(TAG, "Entering HTTP + BLE Setup/Push mode (idle sleep=%lu s)",
             (unsigned long)s_sleep_timeout_s);
    s_last_activity_us = esp_timer_get_time();

    if (wifi_err == ESP_OK) {
        eink_http_callbacks_t cbs = {
            .on_activity = on_activity,
            .on_sleep_request = on_sleep_request,
            .on_set_sleep_timeout = on_set_sleep_timeout,
            .sleep_timeout_sec_ptr = &s_sleep_timeout_s,
        };
        esp_err_t http_err = eink_http_server_start(&cbs);
        if (http_err != ESP_OK) {
            ESP_LOGW(TAG, "HTTP server failed (%s); continuing with BLE-only mode", esp_err_to_name(http_err));
        }
    }

    eink_ble_callbacks_t ble_cbs = {
        .on_activity = on_activity,
        .on_sleep_request = on_sleep_request,
    };
    eink_ble_start(&ble_cbs);

    sw1_state_t button = {0};
    while (true) {
        if (s_sleep_requested) {
            vTaskDelay(pdMS_TO_TICKS(300));
            enter_deep_sleep(sleep_for_active_slot(0));
        }

        bool down = !gpio_get_level(PIN_WAKE_BUTTON);
        sw1_action_t action = sw1_poll(&button, down, esp_timer_get_time());
        /* Only button presses or actual BLE/HTTP transfers reset idle sleep; an idle BLE connection must not keep Wi-Fi+BLE awake forever. */
        if (down) on_activity();

        if (action == SW1_STATUS) {
            remember_network();
            show_status(true);
            wait_button_release(5000);
            button = (sw1_state_t){0};
            on_activity();
        } else if (action == SW1_HOLD) {
            ESP_LOGI(TAG, "SW1 hold in setup: entering deep sleep");
            enter_deep_sleep(sleep_for_active_slot(0));
        } else if (action == SW1_DOUBLE_TAP) {
            if (!slot_is_status_shown() && slot_get_active() == SLOT_PHOTO && photo_count() > 1) {
                if (!hal_epd_lock(false)) {
                    ESP_LOGW(TAG, "SW1 double-tap ignored while display refresh is in progress");
                } else {
                    int nxt = photo_next(photo_get_active());
                    ESP_LOGI(TAG, "SW1 double-tap in setup: photo -> %d", nxt);
                    photo_display(nxt);
                    hal_epd_unlock();
                }
            } else if (has_any_saved_slot() && hal_epd_lock(false)) {
                display_slot_t current = slot_get_active();
                display_slot_t target = slot_is_status_shown() ? current : slot_next(current);
                slot_display(target, wifi_manager_is_connected());
                hal_epd_unlock();
            }
            on_activity();
        } else if (action == SW1_TAP) {
            if (todo_visible() && task_action(button.duration) == TASK_HOLD) {
                if (hal_epd_lock(false)) {
                    task_action_t result = todo_edit();
                    hal_epd_unlock();
                    if (result == TASK_STATUS) {
                        remember_network();
                        show_status(true);
                        wait_button_release(5000);
                        button = (sw1_state_t){0};
                    }
                }
            } else if (has_any_saved_slot()) {
                if (!hal_epd_lock(false)) {
                    ESP_LOGW(TAG, "SW1 tap ignored while display refresh is in progress");
                } else {
                    display_slot_t current = slot_get_active();
                    display_slot_t target = slot_is_status_shown() ? current : slot_next(current);
                    ESP_LOGI(TAG, "SW1 tap in setup: -> %s", slot_name(target));
                    slot_display(target, wifi_manager_is_connected());
                    hal_epd_unlock();
                }
            }
            on_activity();
        }

        uint32_t idle_limit_s = wifi_manager_is_ap_mode()
                                    ? (s_sleep_timeout_s > 600 ? s_sleep_timeout_s : 600)
                                    : s_sleep_timeout_s;
        if (idle_limit_s > 0) {
            int64_t idle_s = (esp_timer_get_time() - s_last_activity_us) / 1000000;
            if (idle_s >= (int64_t)idle_limit_s) {
                enter_deep_sleep(sleep_for_active_slot(0));
            }
        }

        vTaskDelay(pdMS_TO_TICKS(10));
    }
}
