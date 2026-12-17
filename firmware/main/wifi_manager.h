#ifndef __WIFI_MANAGER_H__
#define __WIFI_MANAGER_H__

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

esp_err_t wifi_manager_start(void);
esp_err_t wifi_manager_start_sta_only(uint32_t timeout_ms);
void      wifi_manager_stop(void);
bool      wifi_manager_is_connected(void);
bool      wifi_manager_is_ap_mode(void);
int       wifi_manager_get_rssi(void);
void      wifi_manager_get_ip(char *buf, size_t len);
esp_err_t wifi_manager_save_credentials(const char *ssid, const char *password);

#endif /* __WIFI_MANAGER_H__ */
