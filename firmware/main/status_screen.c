#include "version.h"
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

/* QR code for Blu-Eink Web Studio (29x29 modules, ECC-M, MSB-first per row). */
#define QR_SIZE 29
static const uint8_t k_qr_bits[QR_SIZE][4] = {
    { 0xFE, 0x07, 0x93, 0xF8 }, { 0x82, 0x0F, 0x62, 0x08 }, { 0xBA, 0x13, 0xC2, 0xE8 },
    { 0xBA, 0x5C, 0x22, 0xE8 }, { 0xBA, 0x43, 0xA2, 0xE8 }, { 0x82, 0xB1, 0x5A, 0x08 },
    { 0xFE, 0xAA, 0xAB, 0xF8 }, { 0x00, 0x6C, 0x48, 0x00 }, { 0x96, 0xFB, 0xAD, 0x00 },
    { 0x09, 0x94, 0x8E, 0x48 }, { 0xEF, 0x1E, 0xD7, 0xF0 }, { 0x65, 0x65, 0x1F, 0x30 },
    { 0x12, 0x83, 0xDE, 0x58 }, { 0x9D, 0x66, 0x18, 0x00 }, { 0xE6, 0xB6, 0x6B, 0xF8 },
    { 0x51, 0x09, 0xEF, 0xD0 }, { 0x73, 0xF4, 0x5C, 0x10 }, { 0x78, 0x5E, 0xC3, 0x48 },
    { 0xB6, 0xFA, 0x49, 0x18 }, { 0x08, 0xE3, 0x7A, 0x18 }, { 0xB6, 0x71, 0xBF, 0xA0 },
    { 0x00, 0x92, 0x18, 0xB8 }, { 0xFE, 0x50, 0xCA, 0x90 }, { 0x82, 0xA3, 0xB8, 0xE0 },
    { 0xBA, 0x50, 0x4F, 0x98 }, { 0xBA, 0xB8, 0x46, 0xF0 }, { 0xBA, 0x44, 0xAC, 0xE8 },
    { 0x82, 0x13, 0xCE, 0x10 }, { 0xFE, 0x97, 0x58, 0x10 },
};

static inline bool qr_bit(int row, int col)
{
    return (k_qr_bits[row][col >> 3] & (0x80 >> (col & 7))) != 0;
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

/* --- 4bpp 6-color framebuffer helpers (portrait 480x720) --- */

static void dot(uint8_t *frame, int x, int y, int ink)
{
    if ((unsigned)x >= 480 || (unsigned)y >= 720) return;
    uint8_t *p = frame + 360 * x + (719 - y) / 2;
    *p = y & 1 ? (*p & 15) | (ink << 4) : (*p & 240) | ink;
}

static void rect(uint8_t *f, int x, int y, int w, int h, int ink)
{
    for (int j = 0; j < h; ++j)
        for (int i = 0; i < w; ++i) dot(f, x + i, y + j, ink);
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
                if (glyph[bit / 8] & (128 >> (bit % 8))) dot(f, x + col, y + row, ink);
            }
        }
        x += font->widths[idx];
    }
}

static void right(uint8_t *f, const font_t *font, int edge, int y, const char *s, int ink)
{
    draw(f, font, edge - width(font, s), y, s, ink);
}

static void draw_qr(uint8_t *f, int x0, int y0, int scale, int ink)
{
    for (int r = 0; r < QR_SIZE; ++r) {
        for (int c = 0; c < QR_SIZE; ++c) {
            if (qr_bit(r, c)) {
                rect(f, x0 + c * scale, y0 + r * scale, scale, scale, ink);
            }
        }
    }
}

/* --- 1bpp fast B&W framebuffer helpers (portrait 480x720 -> 480 rows x 90 B) --- */

static void mdot(uint8_t *mono, int x, int y, bool black)
{
    if ((unsigned)x >= 480 || (unsigned)y >= 720) return;
    int hx = 719 - y;
    int hy = x;
    uint8_t *p = mono + hy * 90 + (hx >> 3);
    uint8_t mask = (uint8_t)(0x80 >> (hx & 7));
    if (black) *p |= mask;
    else       *p &= (uint8_t)~mask;
}

static void mrect(uint8_t *m, int x, int y, int w, int h, bool black)
{
    for (int j = 0; j < h; ++j)
        for (int i = 0; i < w; ++i) mdot(m, x + i, y + j, black);
}

static void mdraw(uint8_t *m, const font_t *font, int x, int y, const char *s, bool black)
{
    for (; *s; ++s) {
        const char *p = strchr(font->chars, *s);
        if (!p) continue;
        int idx = p - font->chars;
        const uint8_t *glyph = font->bits + idx * font->h * font->w / 8;
        for (int row = 0; row < font->h; ++row) {
            for (int col = 0; col < font->w; ++col) {
                int bit = row * font->w + col;
                if (glyph[bit / 8] & (128 >> (bit % 8))) mdot(m, x + col, y + row, black);
            }
        }
        x += font->widths[idx];
    }
}

static void mright(uint8_t *m, const font_t *font, int edge, int y, const char *s, bool black)
{
    mdraw(m, font, edge - width(font, s), y, s, black);
}

static void mcenter(uint8_t *m, const font_t *font, int y, const char *s, bool black)
{
    mdraw(m, font, (480 - width(font, s)) / 2, y, s, black);
}

static void mdraw_qr(uint8_t *m, int x0, int y0, int scale)
{
    for (int r = 0; r < QR_SIZE; ++r) {
        for (int c = 0; c < QR_SIZE; ++c) {
            if (qr_bit(r, c)) {
                mrect(m, x0 + c * scale, y0 + r * scale, scale, scale, true);
            }
        }
    }
}

/* --- Device Status screen (6-color) --- */

void status_render(uint8_t *f, const status_info_t *s)
{
    char buf[40];
    memset(f, 0x11, STATUS_BYTES);

    /* Header */
    rect(f, 0, 0, 480, 44, BLUE);
    draw(f, &value, 24, 8, "Device status", WHITE);
    right(f, &label, 456, 11, PRODUCT_NAME_UPPER " V" FW_VERSION, WHITE);

    /* Battery percentage + compact bar */
    bool valid = s->percent >= 0 && s->percent <= 100 && s->mv > 0;
    bool low = valid && s->percent <= 20;
    int ink = low ? RED : BLACK;
    draw(f, &label, 24, 50, low ? "LOW BATTERY" : "BATTERY", ink);
    if (valid) snprintf(buf, sizeof(buf), "%d%%", s->percent);
    else strcpy(buf, "--");
    draw(f, &large, 18, 62, buf, ink);

    if (valid) {
        int cv = (s->mv + 5) / 10;
        snprintf(buf, sizeof(buf), "%d.%02d V", cv / 100, cv % 100);
    } else strcpy(buf, "No reading");
    right(f, &value, 456, 64, buf, BLACK);

    rect(f, 260, 104, 186, 36, ink);
    rect(f, 264, 108, 178, 28, WHITE);
    rect(f, 446, 114, 10, 16, ink);
    if (valid) {
        for (int i = 0; i < 10; ++i) {
            int fill = s->percent - i * 10;
            if (fill <= 0) break;
            rect(f, 268 + 17 * i, 112, fill >= 10 ? 14 : (14 * fill + 5) / 10, 20, low ? RED : GREEN);
        }
    }

    /* Wi-Fi & IP */
    rect(f, 24, 166, 432, 2, BLUE);
    draw(f, &value, 24, 172, "Wi-Fi", BLACK);
    if (s->rssi < 0) {
        snprintf(buf, sizeof(buf), "%d dBm", s->rssi);
        right(f, &value, 394, 172, buf, BLACK);
        int bars = 1 + (s->rssi >= -80) + (s->rssi >= -70) + (s->rssi >= -60);
        for (int i = 0; i < 4; ++i) {
            rect(f, 410 + 12 * i, 195 - 6 * i, 9, 6 + 6 * i, i < bars ? BLUE : BLACK);
            if (i >= bars) rect(f, 412 + 12 * i, 197 - 6 * i, 5, 2 + 6 * i, WHITE);
        }
    } else {
        right(f, &value, 456, 172, "Unknown", BLACK);
    }

    draw(f, &value, 24, 202, "IP", BLACK);
    right(f, &value, 456, 202, s->ip[0] ? s->ip : "Unknown", BLACK);

    /* 3-Mode Update Strategy */
    rect(f, 24, 236, 432, 2, BLUE);
    draw(f, &label, 24, 242, "UPDATE STRATEGY", BLUE);

    draw(f, &value, 24, 268, "1. Photo", BLUE);
    if (!s->photo_sec) strcpy(buf, "Manual SW1");
    else if (s->photo_sec % 3600 == 0)
        snprintf(buf, sizeof(buf), "Every %lu h", (unsigned long)(s->photo_sec / 3600));
    else if (s->photo_sec % 60 == 0)
        snprintf(buf, sizeof(buf), "Every %lu min", (unsigned long)(s->photo_sec / 60));
    else snprintf(buf, sizeof(buf), "Every %lu s", (unsigned long)s->photo_sec);
    right(f, &value, 456, 268, buf, BLACK);

    draw(f, &value, 24, 298, "2. Badge", BLUE);
    right(f, &value, 456, 298, "Manual SW1", BLACK);

    draw(f, &value, 24, 328, "3. Calendar", BLUE);
    right(f, &value, 456, 328, s->cal_auto ? "Midnight HKT" : "Manual SW1", BLACK);

    /* SW1 & SW2 Button Cheat Sheet */
    rect(f, 24, 362, 432, 2, BLUE);
    draw(f, &label, 24, 368, "BUTTON GUIDE", BLUE);

    draw(f, &value, 24, 394, "SW1 Tap", BLUE);
    right(f, &value, 456, 394, "Switch mode", BLACK);

    draw(f, &value, 24, 424, "SW1 2x Tap", BLUE);
    right(f, &value, 456, 424, "Next photo", BLACK);

    draw(f, &value, 24, 454, "SW1 Hold 2s", BLUE);
    right(f, &value, 456, 454, "Connect - Update", BLACK);

    draw(f, &value, 24, 484, "SW1 Hold 5s", BLUE);
    right(f, &value, 456, 484, "Device status", BLACK);

    draw(f, &value, 24, 514, "SW2 Press", RED);
    right(f, &value, 456, 514, "Reset - Connect", BLACK);

    /* GitHub Pages Web Studio QR Code (116x116 px) */
    rect(f, 24, 548, 432, 2, BLACK);
    draw(f, &label, 24, 562, "WEB STUDIO", BLUE);
    draw(f, &value, 24, 596, "Scan QR to open", BLACK);
    draw(f, &value, 24, 630, PRODUCT_NAME " Studio", BLACK);
    draw_qr(f, 340, 556, 4, BLACK);

    /* Footer */
    rect(f, 0, 678, 480, 42, BLACK);
    bool has_any = slot_has(SLOT_PHOTO) || slot_has(SLOT_BADGE) || slot_has(SLOT_CALENDAR);
    const char *hint = has_any ? "Tap SW1 to return" :
                       s->pull ? "Tap SW1 for latest" :
                       s->setup ? "Connect mode active" : "Hold SW1 2s to connect";
    draw(f, &value, (480 - width(&value, hint)) / 2, 685, hint, WHITE);
}

/* --- Fast B&W Connect / Update Overlay (~1.5 s mono refresh) --- */

void status_render_connect_mono(uint8_t *m, const status_info_t *s)
{
    memset(m, 0x00, CONNECT_MONO_BYTES);

    /* Header */
    mrect(m, 0, 0, 480, 76, true);
    mcenter(m, &label, 26, "CONNECT - UPDATE", false);

    /* Immediate release callout */
    mrect(m, 24, 96, 432, 74, true);
    mrect(m, 29, 101, 422, 64, false);
    mcenter(m, &value, 118, "RELEASE SW1 NOW", true);
    mcenter(m, &value, 182, "Hold 5s for Device status", true);

    /* Large centered QR code (174x174 px) */
    mdraw_qr(m, (480 - QR_SIZE * 6) / 2, 232, 6);
    mcenter(m, &value, 420, "Scan for " PRODUCT_NAME " Studio", true);

    /* BLE & Wi-Fi details */
    mrect(m, 24, 466, 432, 3, true);
    mdraw(m, &value, 24, 482, "BLE", true);
    mright(m, &value, 456, 482, PRODUCT_NAME "-3.7", true);

    mdraw(m, &value, 24, 522, "Wi-Fi IP", true);
    mright(m, &value, 456, 522, (s && s->ip[0]) ? s->ip : "Connecting...", true);

    /* Quick controls while awake */
    mrect(m, 24, 570, 432, 2, true);
    mdraw(m, &value, 24, 584, "SW1 Tap", true);
    mright(m, &value, 456, 584, "Switch mode", true);
    mdraw(m, &value, 24, 618, "SW1 Hold 2s", true);
    mright(m, &value, 456, 618, "Sleep now", true);

    /* Footer */
    mrect(m, 0, 668, 480, 52, true);
    mcenter(m, &value, 680, "Ready - FW v" FW_VERSION, false);
}
