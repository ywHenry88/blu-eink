#include "slot_store.h"
#include "calendar_sync.h"
#include "hal_epd.h"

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

#define SLOT_MAGIC 0x534C5431UL /* 'SLT1' */
#define ERASE_CHUNK 16384U      /* 4 flash sectors per chunk so BLE/Wi-Fi never stall */

typedef struct {
    uint32_t magic;
    uint32_t len;
    uint32_t crc32;
    char     mode[16];
    uint8_t  reserved[36];
} slot_hdr_t;

_Static_assert(sizeof(slot_hdr_t) == 64, "slot_hdr_t must be 64 bytes");

static const char *k_part_names[SLOT_COUNT] = { "photo", "badge", "calendar" };
static const uint8_t k_part_subtypes[SLOT_COUNT] = { 0x41, 0x42, 0x43 };

static RTC_DATA_ATTR bool s_showing_status = false;
static RTC_DATA_ATTR bool s_active_loaded = false;
static RTC_DATA_ATTR uint8_t s_active_slot = SLOT_PHOTO;

static const esp_partition_t *find_slot_part(display_slot_t slot)
{
    if ((unsigned)slot >= SLOT_COUNT) return NULL;
    return esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                    k_part_subtypes[slot],
                                    k_part_names[slot]);
}

const char *slot_name(display_slot_t slot)
{
    return (unsigned)slot < SLOT_COUNT ? k_part_names[slot] : "photo";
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
    if (!s_active_loaded) {
        nvs_handle_t nvs;
        if (nvs_open(NVS_NS, NVS_READONLY, &nvs) == ESP_OK) {
            uint8_t val = 0;
            if (nvs_get_u8(nvs, "active_slot", &val) == ESP_OK && val < SLOT_COUNT) {
                s_active_slot = val;
            }
            nvs_close(nvs);
        }
        s_active_loaded = true;
    }
    return (display_slot_t)s_active_slot;
}

void slot_set_active(display_slot_t slot)
{
    if ((unsigned)slot >= SLOT_COUNT) return;
    if (slot_get_active() == slot) return;
    s_active_slot = (uint8_t)slot;
    nvs_handle_t nvs;
    if (nvs_open(NVS_NS, NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_u8(nvs, "active_slot", s_active_slot);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
}

void slot_set_status_shown(bool shown)
{
    s_showing_status = shown;
}

bool slot_is_status_shown(void)
{
    return s_showing_status;
}

static bool slot_has_flash_frame(display_slot_t slot)
{
    const esp_partition_t *part = find_slot_part(slot);
    if (!part) return false;

    slot_hdr_t hdr = {0};
    if (esp_partition_read(part, 0, &hdr, sizeof(hdr)) != ESP_OK) return false;
    if (hdr.magic != SLOT_MAGIC || hdr.len == 0) return false;
    return sizeof(slot_hdr_t) + hdr.len <= part->size;
}

bool slot_has(display_slot_t slot)
{
    if (slot == SLOT_CALENDAR && calendar_active()) return true;
    return slot_has_flash_frame(slot);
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
    s_showing_status = false;
    slot_set_active(slot);
    if (!mode || !data || len == 0) return;

    const esp_partition_t *part = find_slot_part(slot);
    if (!part) {
        ESP_LOGW(TAG, "Partition '%s' not found", slot_name(slot));
        return;
    }
    if (sizeof(slot_hdr_t) + len > part->size) {
        ESP_LOGW(TAG, "Frame too large for '%s' (%u > %u)",
                 slot_name(slot), (unsigned)(sizeof(slot_hdr_t) + len), (unsigned)part->size);
        return;
    }

    uint32_t crc = esp_rom_crc32_le(0, data, len);

    /* Skip flash erase/write if identical frame is already cached in this slot */
    slot_hdr_t cur = {0};
    if (esp_partition_read(part, 0, &cur, sizeof(cur)) == ESP_OK &&
        cur.magic == SLOT_MAGIC && cur.len == len && cur.crc32 == crc &&
        strncmp(cur.mode, mode, sizeof(cur.mode)) == 0) {
        ESP_LOGI(TAG, "Slot '%s' unchanged (%s, %u B)", slot_name(slot), mode, (unsigned)len);
        return;
    }

    size_t erase_total = (sizeof(slot_hdr_t) + len + 4095U) & ~4095U;
    if (erase_total > part->size) erase_total = part->size;

    /* Erase in 16 KB chunks with brief yields so BLE/Wi-Fi never hit supervision timeout */
    for (size_t off = 0; off < erase_total; off += ERASE_CHUNK) {
        size_t chunk = erase_total - off;
        if (chunk > ERASE_CHUNK) chunk = ERASE_CHUNK;
        esp_err_t err = esp_partition_erase_range(part, off, chunk);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Erase '%s' failed at %u: %s",
                     slot_name(slot), (unsigned)off, esp_err_to_name(err));
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }

    /* Write payload in 16 KB chunks, then write header last for power-loss safety */
    for (size_t off = 0; off < len; off += ERASE_CHUNK) {
        size_t chunk = len - off;
        if (chunk > ERASE_CHUNK) chunk = ERASE_CHUNK;
        esp_err_t err = esp_partition_write(part, sizeof(slot_hdr_t) + off, data + off, chunk);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Write '%s' failed at %u: %s",
                     slot_name(slot), (unsigned)off, esp_err_to_name(err));
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }

    slot_hdr_t hdr = {0};
    hdr.magic = SLOT_MAGIC;
    hdr.len = (uint32_t)len;
    hdr.crc32 = crc;
    strlcpy(hdr.mode, mode, sizeof(hdr.mode));

    esp_err_t err = esp_partition_write(part, 0, &hdr, sizeof(hdr));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Header write '%s' failed: %s", slot_name(slot), esp_err_to_name(err));
        return;
    }

    ESP_LOGI(TAG, "Saved slot '%s' (%s, %u B, crc=0x%08lx)",
             slot_name(slot), mode, (unsigned)len, (unsigned long)crc);
}

void slot_clear(display_slot_t slot)
{
    s_showing_status = false;
    const esp_partition_t *part = find_slot_part(slot);
    if (!part) return;
    esp_partition_erase_range(part, 0, 4096);
}

static bool slot_display_flash(display_slot_t slot)
{
    const esp_partition_t *part = find_slot_part(slot);
    if (!part) return false;

    slot_hdr_t hdr = {0};
    if (esp_partition_read(part, 0, &hdr, sizeof(hdr)) != ESP_OK) return false;
    if (hdr.magic != SLOT_MAGIC || hdr.len == 0 ||
        sizeof(slot_hdr_t) + hdr.len > part->size) {
        return false;
    }

    uint8_t *buf = (uint8_t *)heap_caps_malloc(hdr.len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        ESP_LOGE(TAG, "PSRAM alloc failed (%lu B)", (unsigned long)hdr.len);
        return false;
    }

    if (esp_partition_read(part, sizeof(slot_hdr_t), buf, hdr.len) != ESP_OK) {
        heap_caps_free(buf);
        return false;
    }

    uint32_t crc = esp_rom_crc32_le(0, buf, hdr.len);
    if (crc != hdr.crc32) {
        ESP_LOGW(TAG, "Slot '%s' CRC mismatch", slot_name(slot));
        heap_caps_free(buf);
        return false;
    }

    ESP_LOGI(TAG, "Displaying slot '%s' (%s, %lu B)",
             slot_name(slot), hdr.mode, (unsigned long)hdr.len);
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
        heap_caps_free(buf);
        return false;
    }

    heap_caps_free(buf);
    return true;
}

bool slot_display(display_slot_t slot, bool wifi_connected)
{
    bool ok = false;
    if (slot == SLOT_CALENDAR && calendar_active()) {
        calendar_invalidate();
        ok = calendar_offline(wifi_connected);
    }
    if (!ok) {
        ok = slot_display_flash(slot);
    }
    if (ok) {
        slot_set_active(slot);
        s_showing_status = false;
    }
    return ok;
}
