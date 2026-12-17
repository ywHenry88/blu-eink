#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    int mv;
    int percent;
    int rssi;
    char ip[16];
    char studio[22];
    uint32_t interval;
    bool pull;
    bool setup;
    bool calendar;
} status_info_t;

#define STATUS_BYTES (480 * 720 / 2)
void status_render(uint8_t *frame, const status_info_t *info);
