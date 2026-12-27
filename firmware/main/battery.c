#include "battery.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_log.h"
#include "driver/gpio.h"
#include "nvs.h"
#include "sdkconfig.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

static const char *TAG = "BATTERY";

/* GPIO4 on ESP32-S3 is ADC1_CHANNEL_3 */
#define BAT_ADC_UNIT    ADC_UNIT_1
#define BAT_ADC_CHANNEL ADC_CHANNEL_3
#define BAT_ADC_ATTEN   ADC_ATTEN_DB_12

static adc_oneshot_unit_handle_t s_adc_handle = NULL;
static adc_cali_handle_t         s_cali_handle = NULL;
static bool                      s_cali_ok = false;

void battery_init(void)
{
    adc_oneshot_unit_init_cfg_t unit_cfg = {
        .unit_id = BAT_ADC_UNIT,
    };
    if (adc_oneshot_new_unit(&unit_cfg, &s_adc_handle) != ESP_OK) {
        ESP_LOGW(TAG, "ADC unit init failed");
        return;
    }

    adc_oneshot_chan_cfg_t chan_cfg = {
        .atten = BAT_ADC_ATTEN,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    adc_oneshot_config_channel(s_adc_handle, BAT_ADC_CHANNEL, &chan_cfg);

#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    adc_cali_curve_fitting_config_t cali_cfg = {
        .unit_id = BAT_ADC_UNIT,
        .chan = BAT_ADC_CHANNEL,
        .atten = BAT_ADC_ATTEN,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    if (adc_cali_create_scheme_curve_fitting(&cali_cfg, &s_cali_handle) == ESP_OK) {
        s_cali_ok = true;
    }
#endif
}

void battery_deinit(void)
{
#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    if (s_cali_handle) {
        adc_cali_delete_scheme_curve_fitting(s_cali_handle);
        s_cali_handle = NULL;
    }
    s_cali_ok = false;
#endif
    if (s_adc_handle) {
        adc_oneshot_del_unit(s_adc_handle);
        s_adc_handle = NULL;
    }
    gpio_config_t adc_off = {
        .pin_bit_mask = (1ULL << GPIO_NUM_4),
        .mode = GPIO_MODE_DISABLE,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&adc_off);
}

/* --- Persistent 32-entry NVS Battery & Wake Ring Log --- */
#define BAT_LOG_MAX 32
typedef struct __attribute__((packed)) {
    uint32_t ts;
    uint16_t mv;
    uint8_t  pct;
    uint8_t  wake_slot; /* low nibble = wake_cause, high nibble = slot */
    uint32_t sleep_sec;
} bat_log_entry_t;

typedef struct __attribute__((packed)) {
    uint16_t count;
    uint16_t head;
    bat_log_entry_t entries[BAT_LOG_MAX];
} bat_log_ring_t;

static bool load_bat_ring(bat_log_ring_t *ring)
{
    memset(ring, 0, sizeof(*ring));
    nvs_handle_t nvs;
    if (nvs_open("eink_cfg", NVS_READONLY, &nvs) != ESP_OK) return false;
    size_t sz = sizeof(*ring);
    bool ok = (nvs_get_blob(nvs, "bat_log_v1", ring, &sz) == ESP_OK && sz == sizeof(*ring));
    nvs_close(nvs);
    if (!ok || ring->count > BAT_LOG_MAX || ring->head >= BAT_LOG_MAX) {
        memset(ring, 0, sizeof(*ring));
        return false;
    }
    return true;
}

void bat_log_record(uint8_t wake_cause, int mv, int pct, uint8_t slot, uint32_t sleep_sec)
{
    bat_log_ring_t ring;
    load_bat_ring(&ring);
    bat_log_entry_t *e = &ring.entries[ring.head];
    time_t now = time(NULL);
    e->ts = (now > 0) ? (uint32_t)now : 0;
    e->mv = (mv > 0 && mv < 65535) ? (uint16_t)mv : 0;
    e->pct = (pct >= 0 && pct <= 100) ? (uint8_t)pct : 0;
    e->wake_slot = (uint8_t)((wake_cause & 0x0F) | ((slot & 0x0F) << 4));
    e->sleep_sec = sleep_sec;
    ring.head = (uint16_t)((ring.head + 1) % BAT_LOG_MAX);
    if (ring.count < BAT_LOG_MAX) ring.count++;

    nvs_handle_t nvs;
    if (nvs_open("eink_cfg", NVS_READWRITE, &nvs) == ESP_OK) {
        if (nvs_set_blob(nvs, "bat_log_v1", &ring, sizeof(ring)) == ESP_OK) {
            nvs_commit(nvs);
        }
        nvs_close(nvs);
    }
}

void bat_log_dump_serial(void)
{
    bat_log_ring_t ring;
    if (!load_bat_ring(&ring) || ring.count == 0) {
        ESP_LOGI(TAG, "Battery log: empty");
        return;
    }
    int show = ring.count < 10 ? ring.count : 10;
    int start = (ring.head - show + BAT_LOG_MAX) % BAT_LOG_MAX;
    ESP_LOGI(TAG, "Battery log (last %d of %u wakes):", show, (unsigned)ring.count);
    for (int i = 0; i < show; i++) {
        const bat_log_entry_t *e = &ring.entries[(start + i) % BAT_LOG_MAX];
        ESP_LOGI(TAG, "  #%d ts=%lu mv=%u (%u%%) wake=%u slot=%u sleep=%lu s",
                 i + 1, (unsigned long)e->ts, (unsigned)e->mv, (unsigned)e->pct,
                 (unsigned)(e->wake_slot & 0x0F), (unsigned)((e->wake_slot >> 4) & 0x0F),
                 (unsigned long)e->sleep_sec);
    }
}

size_t bat_log_to_json(char *out, size_t out_len)
{
    if (!out || out_len < 4) return 0;
    bat_log_ring_t ring;
    load_bat_ring(&ring);
    size_t pos = 0;
    pos += (size_t)snprintf(out + pos, out_len - pos, "[");
    int start = (ring.count < BAT_LOG_MAX) ? 0 : ring.head;
    for (int i = 0; i < ring.count; i++) {
        const bat_log_entry_t *e = &ring.entries[(start + i) % BAT_LOG_MAX];
        int n = snprintf(out + pos, out_len - pos,
                         "%s{\"ts\":%lu,\"mv\":%u,\"pct\":%u,\"wake\":%u,\"slot\":%u,\"sleep_s\":%lu}",
                         i ? "," : "",
                         (unsigned long)e->ts, (unsigned)e->mv, (unsigned)e->pct,
                         (unsigned)(e->wake_slot & 0x0F), (unsigned)((e->wake_slot >> 4) & 0x0F),
                         (unsigned long)e->sleep_sec);
        if (n <= 0 || pos + (size_t)n >= out_len - 2) break;
        pos += (size_t)n;
    }
    pos += (size_t)snprintf(out + pos, out_len - pos, "]");
    return pos;
}

int battery_read_mv(void)
{
    if (!s_adc_handle) {
        return -1;
    }

    int sum = 0;
    int ok_samples = 0;
    const int samples = 8;
    for (int i = 0; i < samples; i++) {
        int raw = 0;
        if (adc_oneshot_read(s_adc_handle, BAT_ADC_CHANNEL, &raw) == ESP_OK) {
            sum += raw;
            ok_samples++;
        }
    }
    if (ok_samples == 0) return -1;
    int avg_raw = sum / ok_samples;

    int pin_mv = 0;
    if (s_cali_ok && adc_cali_raw_to_voltage(s_cali_handle, avg_raw, &pin_mv) == ESP_OK) {
        /* calibrated */
    } else {
        /* fallback rough linear estimate for 12-bit @ 3.3V */
        pin_mv = (avg_raw * 3300) / 4095;
    }

    return (pin_mv * CONFIG_EINK_BAT_DIVIDER_X100) / 100;
}

int battery_mv_to_pct(int mv)
{
    if (mv <= 0) return -1;
    if (mv >= 4200) return 100;
    if (mv <= 3300) return 0;

    /* Piecewise LiPo discharge curve (mV -> %) */
    static const int mv_pts[]  = { 3300, 3500, 3650, 3720, 3780, 3850, 3950, 4080, 4200 };
    static const int pct_pts[] = {    0,    5,   15,   30,   50,   70,   85,   95,  100 };
    const int n = (int)(sizeof(mv_pts) / sizeof(mv_pts[0]));

    for (int i = 0; i < n - 1; i++) {
        if (mv <= mv_pts[i + 1]) {
            int num = (mv - mv_pts[i]) * (pct_pts[i + 1] - pct_pts[i]);
            int den = mv_pts[i + 1] - mv_pts[i];
            return pct_pts[i] + num / den;
        }
    }
    return 100;
}
