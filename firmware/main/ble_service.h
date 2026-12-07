#ifndef __BLE_SERVICE_H__
#define __BLE_SERVICE_H__

#include <stdbool.h>
#include "esp_err.h"

typedef void (*ble_activity_cb_t)(void);
typedef void (*ble_sleep_cb_t)(void);

typedef struct {
    ble_activity_cb_t on_activity;
    ble_sleep_cb_t    on_sleep_request;
} eink_ble_callbacks_t;

esp_err_t eink_ble_start(const eink_ble_callbacks_t *cbs);
void      eink_ble_stop(void);
bool      eink_ble_is_connected(void);

#endif /* __BLE_SERVICE_H__ */
