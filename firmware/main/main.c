#include <stdio.h>
#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#include "hal_epd.h"
#include "battery.h"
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

static bool check_setup_hold_button(void)
{
    if (gpio_get_level(PIN_WAKE_BUTTON) != 0) {
        return false;
    }
    /* If GPIO0 is held down for >= 2 seconds at boot, enter Setup/Push HTTP mode */
    for (int i = 0; i < 20; i++) {
        vTaskDelay(pdMS_TO_TICKS(100));
        if (gpio_get_level(PIN_WAKE_BUTTON) != 0) {
            return false;
        }
    }
    return true;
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
    bool setup_hold = check_setup_hold_button();

    battery_init();
    hal_epd_init();

    int bat_mv = battery_read_mv();
    ESP_LOGI(TAG, "Boot (wake=%d, setup_hold=%d) | Battery: %d mV (%d%%)",
             (int)wake_cause, setup_hold ? 1 : 0, bat_mv, battery_mv_to_pct(bat_mv));

    ESP_ERROR_CHECK(wifi_manager_start());

    char pull_url[192] = { 0 };
    bool has_pull_url = wifi_pull_get_url(pull_url, sizeof(pull_url));
    uint32_t retry_s = 0;

    /* Wi-Fi Pull mode: fetch latest frame, refresh EPD if changed, then timer deep sleep */
    if (!setup_hold && has_pull_url && wifi_manager_is_connected()) {
        uint32_t next_sleep_s = wifi_pull_get_interval();
        bool force = (wake_cause == ESP_SLEEP_WAKEUP_EXT0);
        esp_err_t err = wifi_pull_run_once(force, &next_sleep_s);
        if (err == ESP_OK) {
            enter_deep_sleep(next_sleep_s);
        }

        /* Keep timer retries low-power. Allow URL repair on reset or button wake. */
        retry_s = next_sleep_s < 300 ? next_sleep_s : 300;
        if (wake_cause == ESP_SLEEP_WAKEUP_TIMER) {
            ESP_LOGW(TAG, "Pull failed (%s); retry in %lu s",
                     esp_err_to_name(err), (unsigned long)retry_s);
            enter_deep_sleep(retry_s);
        }
        ESP_LOGW(TAG, "Pull failed (%s); enabling HTTP and BLE setup", esp_err_to_name(err));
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

    while (true) {
        if (s_sleep_requested) {
            vTaskDelay(pdMS_TO_TICKS(300));
            enter_deep_sleep(has_pull_url ? wifi_pull_get_interval() : 0);
        }

        if (gpio_get_level(PIN_WAKE_BUTTON) == 0 || eink_ble_is_connected()) {
            on_activity();
        }

        if (s_sleep_timeout_s > 0 && !wifi_manager_is_ap_mode()) {
            int64_t idle_s = (esp_timer_get_time() - s_last_activity_us) / 1000000;
            if (idle_s >= (int64_t)s_sleep_timeout_s) {
                enter_deep_sleep(retry_s ? retry_s : (has_pull_url ? wifi_pull_get_interval() : 0));
            }
        }

        vTaskDelay(pdMS_TO_TICKS(500));
    }
}
