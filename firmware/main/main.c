#include "calendar_sync.h"
#include "todo.h"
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

static void on_activity(void)
{
    s_last_activity_us = esp_timer_get_time();
}

static void on_sleep_request(void)
{
    s_sleep_requested = true;
}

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
    /*
     * W25Q64 (U5) is wired directly to the always-on 3V3 rail (no load switch).
     * Send SPI command 0xB9 (Deep Power-Down) via bit-banged SPI so it drops to ~1 uA,
     * then hold CS (GPIO17) HIGH across ESP32-S3 deep sleep.
     */
    gpio_hold_dis(PIN_FLASH_CS);

    gpio_config_t out_cfg = {
        .pin_bit_mask = (1ULL << PIN_FLASH_SCLK) | (1ULL << PIN_FLASH_MOSI) | (1ULL << PIN_FLASH_CS),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&out_cfg);

    gpio_set_level(PIN_FLASH_CS, 1);
    gpio_set_level(PIN_FLASH_SCLK, 0);
    gpio_set_level(PIN_FLASH_MOSI, 0);
    esp_rom_delay_us(5);

    /* Clock out 0xB9 MSB-first (SPI Mode 0) */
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
    esp_rom_delay_us(10); /* tDP max 3 us */

    /* Release SCLK/MOSI/MISO as Hi-Z inputs; keep CS held HIGH during deep sleep */
    gpio_config_t in_cfg = {
        .pin_bit_mask = (1ULL << PIN_FLASH_SCLK) | (1ULL << PIN_FLASH_MOSI) | (1ULL << PIN_FLASH_MISO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&in_cfg);

    gpio_hold_en(PIN_FLASH_CS);
    gpio_deep_sleep_hold_en();
}

static void enter_deep_sleep(uint32_t timer_sec)
{
    if (timer_sec > 0) {
        ESP_LOGI(TAG, "Entering deep sleep for %lu s (or press GPIO0 to wake now)...",
                 (unsigned long)timer_sec);
        esp_sleep_enable_timer_wakeup((uint64_t)timer_sec * 1000000ULL);
    } else {
        ESP_LOGI(TAG, "Entering deep sleep (press GPIO0 to wake)...");
    }

    hal_epd_sleep();
    vTaskDelay(pdMS_TO_TICKS(100));
    hal_epd_deinit();
    ext_flash_deep_power_down();

    eink_ble_stop();
    esp_wifi_stop();

    /* Wake on GPIO0 low (boot/wake button) */
    esp_sleep_enable_ext0_wakeup(PIN_WAKE_BUTTON, 0);
    esp_deep_sleep_start();
}

static RTC_DATA_ATTR status_info_t status;
static RTC_DATA_ATTR bool schedule_known;
static RTC_DATA_ATTR int64_t wake_at;

static void remember_schedule(uint32_t seconds)
{
    schedule_known = true;
    status.interval = seconds;
    wake_at = seconds ? (int64_t)time(NULL) + seconds : 0;
}

static void schedule_after_pull(uint32_t seconds, int64_t started_us)
{
    if (calendar_active()) {
        uint32_t until = calendar_until_midnight(time(NULL));
        // A frame fetched just before midnight may finish refreshing on the next date.
        remember_schedule(seconds <= 30 && until > 86300 ? 1 : until);
    } else {
        remember_schedule(seconds);
        if (wake_at) wake_at -= (esp_timer_get_time()-started_us)/1000000;
    }
}

static void fallback_calendar(void)
{
    if (calendar_offline(wifi_manager_is_connected())) {
        remember_schedule(calendar_until_midnight(time(NULL)));
    } else {
        remember_schedule(3600);
    }
}

static uint32_t remaining_sleep(void)
{
    if (!status.pull || !status.interval) return 0;
    int64_t remaining = wake_at - (int64_t)time(NULL);
    if (remaining <= 0) return 1;
    return remaining > status.interval ? status.interval : (uint32_t)remaining;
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
    status.setup = setup;
    status.mv = battery_read_mv();
    status.percent = battery_mv_to_pct(status.mv);
    strlcpy(status.studio, wifi_pull_last_studio(), sizeof(status.studio));
    todo_hide();
    status_render(pixels, &status);
    hal_epd_display_init();
    hal_epd_display_raw4bpp(pixels);
    wifi_pull_invalidate_frame();
    heap_caps_free(pixels);
    hal_epd_unlock();
    ESP_LOGI(TAG, "Status displayed (%d mV, %d%%)", status.mv, status.percent);
    return true;
}

static int64_t measure_hold(bool button_wake)
{
    if (gpio_get_level(PIN_WAKE_BUTTON)) return 0;
    // EXT0 starts the clock before app_main runs. Include startup time in the gesture.
    int64_t start = button_wake ? 0 : esp_timer_get_time();
    int64_t held = 0;
    while (!gpio_get_level(PIN_WAKE_BUTTON) && held < SW1_STATUS_US) {
        vTaskDelay(pdMS_TO_TICKS(20));
        held = esp_timer_get_time() - start;
    }
    return held;
}

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }

    load_sleep_timeout();

    /* Configure GPIO0 wake button as input with pull-up */
    gpio_config_t btn_cfg = {
        .pin_bit_mask = (1ULL << PIN_WAKE_BUTTON),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&btn_cfg);

    esp_sleep_wakeup_cause_t wake_cause = esp_sleep_get_wakeup_cause();
    if (wake_cause == ESP_SLEEP_WAKEUP_EXT0) {
        rtc_gpio_deinit(PIN_WAKE_BUTTON);
        gpio_config(&btn_cfg);
    }
    int64_t held = measure_hold(wake_cause == ESP_SLEEP_WAKEUP_EXT0);
    bool setup_hold = held >= SW1_SETUP_US;

    battery_init();
    hal_epd_init();

    int bat_mv = battery_read_mv();
    ESP_LOGI(TAG, "Boot (wake=%d, setup_hold=%d) | Battery: %d mV (%d%%)",
             (int)wake_cause, setup_hold ? 1 : 0, bat_mv, battery_mv_to_pct(bat_mv));

    char pull_url[192] = { 0 };
    bool has_pull_url = wifi_pull_get_url(pull_url, sizeof(pull_url));
    uint32_t retry_s = 0;
    status.pull = has_pull_url;
    if (!schedule_known) remember_schedule(wifi_pull_get_interval());
    if (wake_cause==ESP_SLEEP_WAKEUP_EXT0 && todo_visible() && !setup_hold) {
        task_action_t action=task_action(held);
        if (action==TASK_HOLD) action=todo_edit();
        if (action==TASK_CANCEL) enter_deep_sleep(remaining_sleep());
        if (action==TASK_SETUP) setup_hold=true;
        if (action==TASK_STATUS) held=SW1_STATUS_US;
    }
    if (held >= SW1_STATUS_US) {
        show_status(false);
        while (!gpio_get_level(PIN_WAKE_BUTTON)) vTaskDelay(pdMS_TO_TICKS(50));
        enter_deep_sleep(remaining_sleep());
    }

    ESP_ERROR_CHECK(wifi_manager_start());
    remember_network();

    /* Wi-Fi Pull mode: fetch latest frame, refresh EPD if changed, then timer deep sleep */
    if (!setup_hold && has_pull_url && wifi_manager_is_connected()) {
        uint32_t next_sleep_s = wifi_pull_get_interval();
        bool force = (wake_cause == ESP_SLEEP_WAKEUP_EXT0);
        int64_t started = esp_timer_get_time();
        esp_err_t err = wifi_pull_run_once(force, &next_sleep_s);
        if (err == ESP_OK) {
            schedule_after_pull(next_sleep_s, started);
            enter_deep_sleep(remaining_sleep());
        }

        if (todo_active()) {
            if (!todo_visible()) todo_restore();
            remember_schedule(status.interval);
            enter_deep_sleep(remaining_sleep());
        }
        if (calendar_active()) {
            fallback_calendar();
            enter_deep_sleep(remaining_sleep());
        }

        /* Keep timer retries low-power. Allow URL repair on reset or button wake. */
        retry_s = next_sleep_s && next_sleep_s < 300 ? next_sleep_s : 300;
        if (wake_cause == ESP_SLEEP_WAKEUP_TIMER) {
            ESP_LOGW(TAG, "Pull failed (%s); retry in %lu s",
                     esp_err_to_name(err), (unsigned long)retry_s);
            enter_deep_sleep(retry_s);
        }
        ESP_LOGW(TAG, "Pull failed (%s); enabling HTTP and BLE setup", esp_err_to_name(err));
    }

    if (!setup_hold && todo_active()) {
        if (!todo_visible()) todo_restore();
        remember_schedule(status.interval);
        enter_deep_sleep(remaining_sleep());
    }
    if (!setup_hold && has_pull_url && calendar_active()) {
        fallback_calendar();
        enter_deep_sleep(remaining_sleep());
    }

    /* Setup / Push mode: start both HTTP server and BLE ('Blu-Eink-3.7') */
    ESP_LOGI(TAG, "Entering HTTP + BLE Setup/Push mode (idle sleep=%lu s)", (unsigned long)s_sleep_timeout_s);
    s_last_activity_us = esp_timer_get_time();

    eink_http_callbacks_t cbs = {
        .on_activity = on_activity,
        .on_sleep_request = on_sleep_request,
        .on_set_sleep_timeout = on_set_sleep_timeout,
        .sleep_timeout_sec_ptr = &s_sleep_timeout_s,
    };
    ESP_ERROR_CHECK(eink_http_server_start(&cbs));

    eink_ble_callbacks_t ble_cbs = {
        .on_activity = on_activity,
        .on_sleep_request = on_sleep_request,
    };
    eink_ble_start(&ble_cbs);

    sw1_state_t button = {0};
    while (true) {
        if (s_sleep_requested) {
            vTaskDelay(pdMS_TO_TICKS(300));
            enter_deep_sleep(remaining_sleep());
        }

        bool down = !gpio_get_level(PIN_WAKE_BUTTON);
        sw1_action_t action = sw1_poll(&button, down, esp_timer_get_time());
        if (down || eink_ble_is_connected()) on_activity();
        if (action == SW1_STATUS) {
            remember_network();
            show_status(true);
            on_activity();
        } else if (action == SW1_TAP && has_pull_url) {
            // Setup already has HTTP and BLE writers. Serialize the pull with both.
            hal_epd_lock(true);
            if (!wifi_manager_is_connected()) {
                ESP_LOGI(TAG, "SW1: reconnecting to Wi-Fi for pull");
                esp_restart();
            }
            ESP_LOGI(TAG, "SW1: fetching latest frame from setup");
            uint32_t next_sleep_s = wifi_pull_get_interval();
            int64_t started = esp_timer_get_time();
            esp_err_t err = wifi_pull_run_once(true, &next_sleep_s);
            if (err == ESP_OK) {
                schedule_after_pull(next_sleep_s, started);
                retry_s = 0;
            } else if (calendar_active()) {
                fallback_calendar();
                retry_s = 0;
            } else {
                ESP_LOGW(TAG, "SW1 pull failed (%s); tap to retry", esp_err_to_name(err));
                retry_s = next_sleep_s && next_sleep_s < 300 ? next_sleep_s : 300;
            }
            hal_epd_unlock();
            on_activity();
        }

        if (s_sleep_timeout_s > 0 && !wifi_manager_is_ap_mode()) {
            int64_t idle_s = (esp_timer_get_time() - s_last_activity_us) / 1000000;
            if (idle_s >= (int64_t)s_sleep_timeout_s) {
                enter_deep_sleep(retry_s ? retry_s : remaining_sleep());
            }
        }

        vTaskDelay(pdMS_TO_TICKS(10));
    }
}
