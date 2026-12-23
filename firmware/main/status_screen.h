#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    int mv;
    int percent;
    int rssi;
    char ip[16];
    char studio[22];
    uint32_t interval;
    uint32_t photo_sec;
    bool pull;
    bool setup;
    bool calendar;
    bool cal_auto;
    char last_update[24];
} status_info_t;

#define STATUS_BYTES       (480 * 720 / 2)
#define CONNECT_MONO_BYTES (480 * 720 / 8)
void status_record_update(void);
void status_format_last_update(char *buf, size_t len);
void status_render(uint8_t *frame, const status_info_t *info);
void status_render_connect_mono(uint8_t *mono, const status_info_t *info);
