#ifndef __HTTP_SERVER_H__
#define __HTTP_SERVER_H__

#include <stdint.h>
#include "esp_err.h"

typedef void (*activity_cb_t)(void);
typedef void (*sleep_req_cb_t)(void);
typedef void (*sleep_timeout_cb_t)(uint32_t timeout_sec);

typedef struct {
    activity_cb_t      on_activity;
    sleep_req_cb_t     on_sleep_request;
    sleep_timeout_cb_t on_set_sleep_timeout;
    uint32_t          *sleep_timeout_sec_ptr;
} eink_http_callbacks_t;

esp_err_t eink_http_server_start(const eink_http_callbacks_t *cbs);
void      eink_http_server_stop(void);

#endif /* __HTTP_SERVER_H__ */
