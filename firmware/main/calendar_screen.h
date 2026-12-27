#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <time.h>

typedef struct {
    uint8_t orientation; // portrait, portrait inverted, landscape, landscape inverted
    uint8_t accent;
    char title[65];
    int32_t target_day;
    uint8_t usage_enabled;
    uint8_t gem_cur;
    uint8_t gem_wk;
    uint8_t agy_5h;
    uint8_t agy_wk;
    char gem_cur_rst[16];
    char gem_wk_rst[16];
    char agy_5h_rst[20];
    char agy_wk_rst[20];
    char usage_url[128];
    int64_t agy_5h_ts;
    int64_t agy_wk_ts;
} calendar_config_t;

uint32_t calendar_until_midnight(time_t now);
bool calendar_render(uint8_t *raw, time_t now, const calendar_config_t *cfg);
