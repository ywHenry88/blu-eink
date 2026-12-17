#include "battery.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_log.h"
#include "sdkconfig.h"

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
