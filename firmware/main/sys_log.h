#ifndef __SYS_LOG_H__
#define __SYS_LOG_H__

#include "esp_log.h"

#define sys_logi(tag, fmt, ...) ESP_LOGI(tag, fmt, ##__VA_ARGS__)
#define sys_logw(tag, fmt, ...) ESP_LOGW(tag, fmt, ##__VA_ARGS__)
#define sys_loge(tag, fmt, ...) ESP_LOGE(tag, fmt, ##__VA_ARGS__)

#endif /* __SYS_LOG_H__ */
