#include "slot_store.h"
#include "calendar_sync.h"
#include "hal_epd.h"

#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"
#include "nvs.h"

static const char *TAG = "SLOT";
static const char *NVS_NS = "eink_cfg";

#define SLOT_MAGIC        0x534C5431UL /* 'SLT1' */
#define ERASE_CHUNK       16384U       /* 4 flash sectors per chunk so BLE/Wi-Fi never stall */
#define PHOTO_SLOT_STRIDE 0x58000U     /* 352 KB per photo slot (5 x 352 KB = 0x1B8000) */

typedef struct {
    uint32_t magic;
    uint32_t len;
    uint32_t crc32;
    char     mode[16];
    char     name[32];
    uint8_t  reserved[4];
} slot_hdr_t;

_Static_assert(sizeof(slot_hdr_t) == 64, "slot_hdr_t must be 64 bytes");

static const char *k_slot_names[SLOT_COUNT] = { "photo", "badge", "calendar" };

static RTC_DATA_ATTR bool    s_showing_status = false;
static RTC_DATA_ATTR bool    s_active_loaded  = false;
static RTC_DATA_ATTR uint8_t s_active_slot    = SLOT_PHOTO;
static RTC_DATA_ATTR uint8_t s_active_photo   = 0;

static const esp_partition_t *resolve_region(display_slot_t slot, int photo_idx,
                                             size_t *base_out, size_t *cap_out)
{
    const esp_partition_t *part = NULL;
    size_t base = 0, cap = 0;

    if (slot == SLOT_PHOTO) {
        if (photo_idx < 0 || photo_idx >= PHOTO_MAX_SLOTS) return NULL;
        part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x41, "photos");
        if (!part) return NULL;
        base = (size_t)photo_idx * PHOTO_SLOT_STRIDE;
        cap  = PHOTO_SLOT_STRIDE;
        if (base + cap > part->size) return NULL;
    } else if (slot == SLOT_BADGE) {
        part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x42, "badge");
        if (!part) return NULL;
        cap = part->size;
    } else if (slot == SLOT_CALENDAR) {
        part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x43, "calendar");
        if (!part) return NULL;
        cap = part->size;
    } else {
        return NULL;
    }

    if (base_out) *base_out = base;
    if (cap_out)  *cap_out  = cap;
    return part;
}

static bool read_region_hdr(const esp_partition_t *part, size_t base, size_t cap, slot_hdr_t *hdr)
{
    if (!part || !hdr) return false;
    memset(hdr, 0, sizeof(*hdr));
    if (esp_partition_read(part, base, hdr, sizeof(*hdr)) != ESP_OK) return false;
    if (hdr->magic != SLOT_MAGIC || hdr->len == 0) return false;
    if (sizeof(slot_hdr_t) + hdr->len > cap) return false;
    hdr->mode[sizeof(hdr->mode) - 1] = '\0';
    hdr->name[sizeof(hdr->name) - 1] = '\0';
    return true;
}

static bool write_region(const esp_partition_t *part, size_t base, size_t cap,
                         const char *label, const char *mode, const char *name,
                         const uint8_t *data, size_t len)
{
    if (!part || !mode || !data || len == 0) return false;
    if (sizeof(slot_hdr_t) + len > cap) {
        ESP_LOGW(TAG, "Frame too large for '%s' (%u > %u)",
                 label, (unsigned)(sizeof(slot_hdr_t) + len), (unsigned)cap);
        return false;
    }

    uint32_t crc = esp_rom_crc32_le(0, data, len);
    const char *safe_name = name ? name : "";

    /* Skip flash erase/write if identical frame + name is already cached */
    slot_hdr_t cur;
    if (read_region_hdr(part, base, cap, &cur) &&
        cur.len == len && cur.crc32 == crc &&
        strncmp(cur.mode, mode, sizeof(cur.mode)) == 0 &&
        strncmp(cur.name, safe_name, sizeof(cur.name)) == 0) {
        ESP_LOGI(TAG, "Region '%s' unchanged (%s, %u B)", label, mode, (unsigned)len);
        return true;
    }

    size_t erase_total = (sizeof(slot_hdr_t) + len + 4095U) & ~4095U;
    if (erase_total > cap) erase_total = cap;

    for (size_t off = 0; off < erase_total; off += ERASE_CHUNK) {
        size_t chunk = erase_total - off;
        if (chunk > ERASE_CHUNK) chunk = ERASE_CHUNK;
        esp_err_t err = esp_partition_erase_range(part, base + off, chunk);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Erase '%s' failed at %u: %s",
                     label, (unsigned)off, esp_err_to_name(err));
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }

    for (size_t off = 0; off < len; off += ERASE_CHUNK) {
        size_t chunk = len - off;
        if (chunk > ERASE_CHUNK) chunk = ERASE_CHUNK;
        esp_err_t err = esp_partition_write(part, base + sizeof(slot_hdr_t) + off,
                                            data + off, chunk);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Write '%s' failed at %u: %s",
                     label, (unsigned)off, esp_err_to_name(err));
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }

    slot_hdr_t hdr = {0};
    hdr.magic = SLOT_MAGIC;
    hdr.len   = (uint32_t)len;
    hdr.crc32 = crc;
    strlcpy(hdr.mode, mode, sizeof(hdr.mode));
    strlcpy(hdr.name, safe_name, sizeof(hdr.name));

    esp_err_t err = esp_partition_write(part, base, &hdr, sizeof(hdr));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Header write '%s' failed: %s", label, esp_err_to_name(err));
        return false;
    }

    ESP_LOGI(TAG, "Saved '%s' (%s, %u B, crc=0x%08lx, name='%s')",
             label, mode, (unsigned)len, (unsigned long)crc, hdr.name);
    return true;
}

static bool display_region(const esp_partition_t *part, size_t base, size_t cap, const char *label)
{
    slot_hdr_t hdr;
    if (!read_region_hdr(part, base, cap, &hdr)) return false;

    uint8_t *buf = (uint8_t *)heap_caps_malloc(hdr.len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        ESP_LOGE(TAG, "PSRAM alloc failed (%lu B)", (unsigned long)hdr.len);
        return false;
    }

    if (esp_partition_read(part, base + sizeof(slot_hdr_t), buf, hdr.len) != ESP_OK) {
        heap_caps_free(buf);
        return false;
    }

    uint32_t crc = esp_rom_crc32_le(0, buf, hdr.len);
    if (crc != hdr.crc32) {
        ESP_LOGW(TAG, "Region '%s' CRC mismatch", label);
        heap_caps_free(buf);
        return false;
    }

    ESP_LOGI(TAG, "Displaying '%s' (%s, %lu B)", label, hdr.mode, (unsigned long)hdr.len);
    bool ok = true;
    if (strcmp(hdr.mode, "qual") == 0) {
        hal_epd_display_pic48_mode(buf, 1);
    } else if (strcmp(hdr.mode, "fast") == 0) {
        hal_epd_display_pic48_mode(buf, 0);
    } else if (strcmp(hdr.mode, "6color") == 0) {
        hal_epd_display_init();
        hal_epd_display_raw4bpp(buf);
    } else if (strcmp(hdr.mode, "mono") == 0) {
        hal_epd_display_mono(buf);
    } else {
        ok = false;
    }

    heap_caps_free(buf);
    return ok;
}

static void ensure_loaded(void)
{
    if (s_active_loaded) return;
    nvs_handle_t nvs;
    if (nvs_open(NVS_NS, NVS_READONLY, &nvs) == ESP_OK) {
        uint8_t val = 0;
        if (nvs_get_u8(nvs, "active_slot", &val) == ESP_OK && val < SLOT_COUNT) {
            s_active_slot = val;
        }
        if (nvs_get_u8(nvs, "active_photo", &val) == ESP_OK && val < PHOTO_MAX_SLOTS) {
            s_active_photo = val;
        }
        nvs_close(nvs);
    }
    s_active_loaded = true;
}

const char *slot_name(display_slot_t slot)
{
    return (unsigned)slot < SLOT_COUNT ? k_slot_names[slot] : "photo";
}

display_slot_t slot_from_name(const char *name)
{
    if (!name) return SLOT_PHOTO;
    if (strcmp(name, "badge") == 0) return SLOT_BADGE;
    if (strcmp(name, "calendar") == 0) return SLOT_CALENDAR;
    return SLOT_PHOTO;
}

display_slot_t slot_get_active(void)
{
    ensure_loaded();
    return (display_slot_t)s_active_slot;
}

void slot_set_active(display_slot_t slot)
{
    if ((unsigned)slot >= SLOT_COUNT) return;
    ensure_loaded();
    if (s_active_slot == (uint8_t)slot) return;
    s_active_slot = (uint8_t)slot;
    nvs_handle_t nvs;
    if (nvs_open(NVS_NS, NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_u8(nvs, "active_slot", s_active_slot);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
}

void slot_set_status_shown(bool shown) { s_showing_status = shown; }
bool slot_is_status_shown(void)        { return s_showing_status; }

/* ---------------- Multi-photo album ---------------- */

int photo_get_active(void)
{
    ensure_loaded();
    return (int)s_active_photo;
}

void photo_set_active(int idx)
{
    if (idx < 0 || idx >= PHOTO_MAX_SLOTS) return;
    ensure_loaded();
    if (s_active_photo == (uint8_t)idx) return;
    s_active_photo = (uint8_t)idx;
    nvs_handle_t nvs;
    if (nvs_open(NVS_NS, NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_u8(nvs, "active_photo", s_active_photo);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
}

bool photo_has(int idx)
{
    size_t base = 0, cap = 0;
    const esp_partition_t *part = resolve_region(SLOT_PHOTO, idx, &base, &cap);
    slot_hdr_t hdr;
    return read_region_hdr(part, base, cap, &hdr);
}

int photo_count(void)
{
    int count = 0;
    for (int i = 0; i < PHOTO_MAX_SLOTS; i++) {
        if (photo_has(i)) count++;
    }
    return count;
}

int photo_find_target(int requested_idx)
{
    if (requested_idx >= 0 && requested_idx < PHOTO_MAX_SLOTS) return requested_idx;
    for (int i = 0; i < PHOTO_MAX_SLOTS; i++) {
        if (!photo_has(i)) return i;
    }
    return photo_get_active();
}

int photo_next(int current)
{
    for (int step = 1; step <= PHOTO_MAX_SLOTS; step++) {
        int cand = (current + step) % PHOTO_MAX_SLOTS;
        if (photo_has(cand)) return cand;
    }
    return current;
}

void photo_save(int idx, const char *mode, const char *name, const uint8_t *data, size_t len)
{
    int target = photo_find_target(idx);
    size_t base = 0, cap = 0;
    const esp_partition_t *part = resolve_region(SLOT_PHOTO, target, &base, &cap);
    char label[24];
    snprintf(label, sizeof(label), "photo[%d]", target);
    if (write_region(part, base, cap, label, mode, name, data, len)) {
        s_showing_status = false;
        slot_set_active(SLOT_PHOTO);
        photo_set_active(target);
    }
}

bool photo_delete(int idx)
{
    size_t base = 0, cap = 0;
    const esp_partition_t *part = resolve_region(SLOT_PHOTO, idx, &base, &cap);
    if (!part) return false;
    if (esp_partition_erase_range(part, base, 4096) != ESP_OK) return false;

    if (photo_get_active() == idx) {
        int nxt = photo_next(idx);
        if (nxt != idx && photo_has(nxt)) {
            photo_set_active(nxt);
        }
    }
    ESP_LOGI(TAG, "Deleted photo[%d]", idx);
    return true;
}

bool photo_display(int idx)
{
    if (idx < 0 || idx >= PHOTO_MAX_SLOTS || !photo_has(idx)) {
        idx = photo_next(photo_get_active());
    }
    size_t base = 0, cap = 0;
    const esp_partition_t *part = resolve_region(SLOT_PHOTO, idx, &base, &cap);
    char label[24];
    snprintf(label, sizeof(label), "photo[%d]", idx);
    if (!display_region(part, base, cap, label)) return false;
    slot_set_active(SLOT_PHOTO);
    photo_set_active(idx);
    s_showing_status = false;
    return true;
}

static size_t append_json_escaped(char *out, size_t out_len, size_t pos, const char *s)
{
    for (; s && *s && pos + 2 < out_len; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            if (pos + 2 >= out_len) break;
            out[pos++] = '\\';
            out[pos++] = (char)c;
        } else if (c >= 0x20) {
            out[pos++] = (char)c;
        }
    }
    if (pos < out_len) out[pos] = '\0';
    return pos;
}

size_t photo_list_json(char *out, size_t out_len)
{
    if (!out || out_len < 32) return 0;
    int active = photo_get_active();
    int n = snprintf(out, out_len, "{\"a\":%d,\"n\":%d,\"p\":[", active, PHOTO_MAX_SLOTS);
    if (n < 0 || (size_t)n >= out_len) return 0;
    size_t pos = (size_t)n;
    bool first = true;

    for (int i = 0; i < PHOTO_MAX_SLOTS; i++) {
        size_t base = 0, cap = 0;
        const esp_partition_t *part = resolve_region(SLOT_PHOTO, i, &base, &cap);
        slot_hdr_t hdr;
        if (!read_region_hdr(part, base, cap, &hdr)) continue;

        int w = snprintf(out + pos, out_len - pos,
                         "%s{\"i\":%d,\"m\":\"%s\",\"c\":\"%08lx\",\"t\":\"",
                         first ? "" : ",", i, hdr.mode, (unsigned long)hdr.crc32);
        if (w < 0 || pos + (size_t)w + 4 >= out_len) break;
        pos += (size_t)w;
        pos = append_json_escaped(out, out_len - 4, pos, hdr.name);
        if (pos + 3 < out_len) {
            out[pos++] = '"';
            out[pos++] = '}';
            out[pos]   = '\0';
        }
        first = false;
    }

    if (pos + 2 < out_len) {
        out[pos++] = ']';
        out[pos++] = '}';
        out[pos]   = '\0';
    }
    return pos;
}

bool photo_read_raw(int idx, char *mode_out, size_t mode_len, uint8_t **buf_out, size_t *len_out)
{
    size_t base = 0, cap = 0;
    const esp_partition_t *part = resolve_region(SLOT_PHOTO, idx, &base, &cap);
    slot_hdr_t hdr;
    if (!read_region_hdr(part, base, cap, &hdr)) return false;

    uint8_t *buf = (uint8_t *)heap_caps_malloc(hdr.len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) return false;
    if (esp_partition_read(part, base + sizeof(slot_hdr_t), buf, hdr.len) != ESP_OK ||
        esp_rom_crc32_le(0, buf, hdr.len) != hdr.crc32) {
        heap_caps_free(buf);
        return false;
    }
    if (mode_out && mode_len > 0) strlcpy(mode_out, hdr.mode, mode_len);
    *buf_out = buf;
    *len_out = hdr.len;
    return true;
}

/* ---------------- 3-Mode Slot API ---------------- */

bool slot_has(display_slot_t slot)
{
    if (slot == SLOT_PHOTO) return photo_count() > 0;
    if (slot == SLOT_CALENDAR && calendar_active()) return true;
    size_t base = 0, cap = 0;
    const esp_partition_t *part = resolve_region(slot, 0, &base, &cap);
    slot_hdr_t hdr;
    return read_region_hdr(part, base, cap, &hdr);
}

display_slot_t slot_next(display_slot_t current)
{
    for (int step = 1; step <= SLOT_COUNT; step++) {
        display_slot_t cand = (display_slot_t)(((int)current + step) % SLOT_COUNT);
        if (slot_has(cand)) return cand;
    }
    return current;
}

void slot_save(display_slot_t slot, const char *mode, const uint8_t *data, size_t len)
{
    if (slot == SLOT_PHOTO) {
        photo_save(photo_get_active(), mode, "", data, len);
        return;
    }
    size_t base = 0, cap = 0;
    const esp_partition_t *part = resolve_region(slot, 0, &base, &cap);
    if (write_region(part, base, cap, slot_name(slot), mode, "", data, len)) {
        s_showing_status = false;
        slot_set_active(slot);
    }
}

void slot_clear(display_slot_t slot)
{
    s_showing_status = false;
    if (slot == SLOT_PHOTO) {
        photo_delete(photo_get_active());
        return;
    }
    size_t base = 0, cap = 0;
    const esp_partition_t *part = resolve_region(slot, 0, &base, &cap);
    if (part) esp_partition_erase_range(part, base, 4096);
}

bool slot_display(display_slot_t slot, bool wifi_connected)
{
    if (slot == SLOT_PHOTO) {
        return photo_display(photo_get_active());
    }
    bool ok = false;
    if (slot == SLOT_CALENDAR && calendar_active()) {
        calendar_invalidate();
        ok = calendar_offline(wifi_connected);
    }
    if (!ok) {
        size_t base = 0, cap = 0;
        const esp_partition_t *part = resolve_region(slot, 0, &base, &cap);
        ok = display_region(part, base, cap, slot_name(slot));
    }
    if (ok) {
        slot_set_active(slot);
        s_showing_status = false;
    }
    return ok;
}
