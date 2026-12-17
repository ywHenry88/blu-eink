#ifndef __WIFI_PULL_H__
#define __WIFI_PULL_H__

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

/**
 * Load pull server URL from NVS (or Kconfig default).
 * Returns true if a non-empty URL is configured.
 */
bool wifi_pull_get_url(char *buf, size_t len);

/**
 * Save pull server URL and optional interval (seconds; 0 = manual) to NVS.
 */
esp_err_t wifi_pull_save_config(const char *url, uint32_t interval_sec);

/**
 * Save Photo auto-update / slideshow interval (seconds; 0 = manual) to NVS.
 */
esp_err_t wifi_pull_set_interval(uint32_t interval_sec);

/**
 * Get configured Photo interval in seconds (0 = manual, from NVS or Kconfig default).
 */
uint32_t wifi_pull_get_interval(void);

/**
 * Execute one Wi-Fi Pull cycle:
 *   1. GET <base_url>/frame/meta?bat_mv=...&bat_pct=...&rssi=...
 *   2. Compare version with RTC-retained last version (skip EPD refresh if unchanged unless force=true)
 *   3. GET <base_url>/frame/latest into PSRAM and refresh EPD
 *   4. Return the next sleep duration in *out_sleep_sec
 */
esp_err_t wifi_pull_run_once(bool force_refresh, uint32_t *out_sleep_sec);

void wifi_pull_invalidate_frame(void);
const char *wifi_pull_last_studio(void);

#endif /* __WIFI_PULL_H__ */
