#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <time.h>

typedef struct {
    uint8_t orientation; // portrait, portrait inverted, landscape, landscape inverted
    uint8_t accent;
    char title[65];
    int32_t target_day;
} calendar_config_t;

uint32_t calendar_until_midnight(time_t now);
bool calendar_render(uint8_t *raw, time_t now, const calendar_config_t *cfg);
