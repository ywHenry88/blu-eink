#include "status_screen.h"
#include "slot_store.h"
#include <stdio.h>
#include <string.h>

typedef struct {
    const char *chars;
    const uint8_t *widths, *bits;
    int w, h;
} font_t;

#include "status_fonts.h"

enum { BLACK = 0, WHITE = 1, RED = 3, BLUE = 5, GREEN = 6 };

// Match Studio's portrait rotation and MSB-first JD7601 nibble packing.
static void dot(uint8_t *frame, int x, int y, int ink)
{
    if ((unsigned)x >= 480 || (unsigned)y >= 720) return;
    uint8_t *p = frame + 360 * x + (719 - y) / 2;
    *p = y & 1 ? (*p & 15) | (ink << 4) : (*p & 240) | ink;
}

static void rect(uint8_t *f, int x, int y, int w, int h, int ink)
{
    for (int j = 0; j < h; ++j)
        for (int i = 0; i < w; ++i) dot(f, x+i, y+j, ink);
}

static int width(const font_t *font, const char *s)
{
    int w = 0;
    for (; *s; ++s) {
        const char *p = strchr(font->chars, *s);
        if (p) w += font->widths[p - font->chars];
    }
    return w;
}

static void draw(uint8_t *f, const font_t *font, int x, int y, const char *s, int ink)
{
    for (; *s; ++s) {
        const char *p = strchr(font->chars, *s);
        if (!p) continue;
        int idx = p - font->chars;
        const uint8_t *glyph = font->bits + idx * font->h * font->w / 8;
        for (int row = 0; row < font->h; ++row) {
            for (int col = 0; col < font->w; ++col) {
                int bit = row * font->w + col;
                if (glyph[bit / 8] & (128 >> (bit % 8))) dot(f, x+col, y+row, ink);
            }
        }
        x += font->widths[idx];
    }
}

static void right(uint8_t *f, const font_t *font, int edge, int y, const char *s, int ink)
{
    draw(f, font, edge - width(font, s), y, s, ink);
}

void status_render(uint8_t *f, const status_info_t *s)
{
    char buf[40];
    memset(f, 0x11, STATUS_BYTES);
    rect(f, 0, 0, 480, 64, BLUE);
    draw(f, &value, 24, 16, "Device status", WHITE);
    right(f, &label, 456, 20, "BLU-EINK", WHITE);

    bool valid = s->percent >= 0 && s->percent <= 100 && s->mv > 0;
    bool low = valid && s->percent <= 20;
    int ink = low ? RED : BLACK;
    draw(f, &label, 24, 90, low ? "LOW BATTERY" : "BATTERY", ink);
    if (valid) snprintf(buf, sizeof(buf), "%d%%", s->percent);
    else strcpy(buf, "--");
    draw(f, &large, 18, 110, buf, ink);
    if (valid) {
        int cv = (s->mv + 5) / 10;
        snprintf(buf, sizeof(buf), "%d.%02d V", cv / 100, cv % 100);
    } else strcpy(buf, "No reading");
    right(f, &value, 456, 164, buf, BLACK);

    rect(f, 24, 231, 420, 62, ink);
    rect(f, 29, 236, 410, 52, WHITE);
    rect(f, 444, 248, 12, 28, ink);
    if (valid) {
        for (int i = 0; i < 10; ++i) {
            int fill = s->percent - i * 10;
            if (fill <= 0) break;
            rect(f, 36 + 40*i, 242, fill >= 10 ? 36 : (36*fill+5)/10, 40, low ? RED : GREEN);
        }
    }

    draw(f, &label, 24, 333, "LAST CONNECTION", BLUE);
    rect(f, 24, 366, 432, 3, BLUE);
    draw(f, &value, 24, 389, "Wi-Fi signal", BLACK);
    if (s->rssi < 0) {
        snprintf(buf, sizeof(buf), "%d dBm", s->rssi);
        right(f, &value, 394, 389, buf, BLACK);
        int bars = 1 + (s->rssi >= -80) + (s->rssi >= -70) + (s->rssi >= -60);
        for (int i = 0; i < 4; ++i) {
            rect(f, 410 + 12*i, 412 - 6*i, 9, 6 + 6*i, i < bars ? BLUE : BLACK);
            if (i >= bars) rect(f, 412 + 12*i, 414 - 6*i, 5, 2 + 6*i, WHITE);
        }
    } else right(f, &value, 456, 389, "Unknown", BLACK);

    draw(f, &value, 24, 449, "Device IP", BLACK);
    right(f, &value, 456, 449, s->ip[0] ? s->ip : "Unknown", BLACK);
    draw(f, &value, 24, 509, "Studio", BLACK);
    right(f, &value, 456, 509, s->studio[0] ? s->studio : "Unknown", BLACK);
    rect(f, 24, 562, 432, 2, BLACK);
    draw(f, &value, 24, 586, "Auto-wake", BLACK);
    if (s->calendar) strcpy(buf, "Midnight HKT");
    else if (!s->pull || !s->interval) strcpy(buf, "Off");
    else if (s->interval % 3600 == 0)
        snprintf(buf, sizeof(buf), "%lu h", (unsigned long)(s->interval / 3600));
    else if (s->interval % 60 == 0)
        snprintf(buf, sizeof(buf), "%lu min", (unsigned long)(s->interval / 60));
    else snprintf(buf, sizeof(buf), "%lu s", (unsigned long)s->interval);
    right(f, &value, 456, 586, buf, BLACK);

    rect(f, 0, 652, 480, 68, BLACK);
    bool has_any = slot_has(SLOT_PHOTO) || slot_has(SLOT_BADGE) || slot_has(SLOT_CALENDAR);
    const char *hint = has_any ? "Tap SW1 to return / switch" :
                       s->pull ? "Tap SW1 for latest image" :
                       s->setup ? "Setup active" : "Hold SW1 2s for setup";
    draw(f, &value, (480-width(&value, hint))/2, 670, hint, WHITE);
}
