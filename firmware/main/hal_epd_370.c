/*********************************************************************
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Copyright (c) 2026 kiritro
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 *
 *
 * FileName : /film_hal/src/hal_epd_370.c
 * Author: kiritro  Version: v0.1  Date: 2026/8/24
 * Description: Pro 版 3.7寸 720x480 六色 EPD 驱动（JD7601, GDEH037E01），
 *              基于官方参考驱动（MSP430 版 + ESP-IDF 版）移植
 * ChangeLog: Change Notes
 *
 *********************************************************************/

/*********************************************************************
 * INCLUDES
 */
#include "hal_epd.h"
#if EPD_SELECT_E6_3_70_720_480 == 1
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>

#include "sys_log.h"
#include "hal_epd_370_waveform.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"

/*********************************************************************
 * MACROS
 */
// JD7601 命令（参考 GDEH037E01 官方驱动）
#define SOFT_START                    0xE9  // 软启动（初始化）
#define POF                           0x02  // Power off
#define PON                           0x04  // Power on
#define DSLP                          0x07  // Deep sleep
#define DTM1                          0x10  // 数据传输 1（写入帧数据）
#define REF                           0x12  // Display refresh

// ---- 48 色 spectra 波形命令（tickey 固件 2.0.1 恢复） ----
#define JD7601_CMD_WAVE_PRE          0x00  // 波形载入前导（后跟 0x0F 0xA9）
#define JD7601_CMD_WRITE_LUT         0x20  // 写波形表（799 字节）
#define JD7601_CMD_PLL               0x30  // PLL 控制
#define JD7601_CMD_UNK_41            0x41  // tickey 初始化命令（语义待确认）
#define JD7601_CMD_TEMP              0xE0  // 温度控制
#define JD7601_CMD_UNK_E6            0xE6  // tickey 初始化命令（语义待确认）

#define EPD_INPUT_LINE                (EPD_WIDTH / 2)  // 每行字节数（4bpp，720/2=360）
#define EPD_MONO_LINE                 (EPD_WIDTH / 8)  // 每行字节数（1bpp，720/8=90）
#define EPD_MONO_BYTES                (EPD_WIDTH * EPD_HEIGHT / 8)  // 43200

// BUSY 等待超时（ms）
#define BUSY_TIMEOUT_INIT_MS          (5000)
#define BUSY_TIMEOUT_POWER_MS         (15000)
#define BUSY_TIMEOUT_REFRESH_MS       (45000)
#define BUSY_TIMEOUT_POLARITY_MS      (3000)

#define FILM_HEADER_SIZE              (32)
#define FILM_COLOR_TABLE_SIZE         (16)
#define FILM_OFFSET_FILESIZE          (0x00)
#define FILM_OFFSET_SCREENWIDTH       (0x04)
#define FILM_OFFSET_SCREENHEIGHT      (0x06)
#define FILM_OFFSET_COLORCOUNT        (0x08)
#define FILM_OFFSET_RESERVED          (0x09)
#define FILM_OFFSET_COLORTABLE        (0x10)

/*********************************************************************
* TYPEDEFS
*/
typedef struct
{
    uint32_t fileSize;
    uint16_t screenWidth;
    uint16_t screenHeight;
    uint8_t  colorCount;
    uint8_t  reserved[7];
    uint8_t  colorTable[FILM_COLOR_TABLE_SIZE];
} __attribute__((packed)) FilmHeader;

/*********************************************************************
 * CONSTANTS
 */
// film 颜色表实际值 → JD7601 面板字节（DTM1 数据 4bpp 直写）
// 参考驱动颜色编码：黑0x00 白0x11 黄0x22 红0x33 蓝0x55 绿0x66
static const unsigned char color_lut[256] =
{
    [0x00] = 0x00, // Black
    [0xFF] = 0x01, // White
    [0xFC] = 0x02, // Yellow
    [0xE0] = 0x03, // Red
    [0x03] = 0x05, // Blue
    [0x1C] = 0x06, // Green
};

/*********************************************************************
 * LOCAL VARIABLES
 */
#include "freertos/semphr.h"

static spi_device_handle_t m_spi_device;
static SemaphoreHandle_t display_mutex;

bool hal_epd_lock(bool wait)
{
    if (!display_mutex) return false;
    return xSemaphoreTake(display_mutex, wait ? pdMS_TO_TICKS(65000) : 0) == pdTRUE;
}

void hal_epd_unlock(void)
{
    xSemaphoreGive(display_mutex);
}
static bool m_busy_active_low = true;   // JD7601 BUSY 低电平表示忙（极性自适应）
static bool m_ignore_busy = false;      // BUSY 极性检测失败后忽略等待
static uint8_t m_spectra_state = 0;     // 48色状态机：0 native/qual, 1 clear, 2 mono, 3 fast-color
static RTC_DATA_ATTR bool s_epd_sleeping = false; // 跨深睡记录面板是否已进入 DSLP
static bool m_epd_awake = false;        // 本次启动是否通过复位唤醒过 EPD
static bool m_mono_inited = false;      // 黑白快刷会话是否已初始化（跨调用保持上一帧）
static uint8_t m_mono_prev[EPD_MONO_BYTES];  // 黑白快刷上一帧（bit-reversed 存储）

/*********************************************************************
 * LOCAL FUNCTIONS
 */
static void spi_init(void);
static void EPD_W21_WriteCMD(unsigned char command);
static void EPD_W21_WriteDATA(unsigned char datas);
static void EPD_W21_WriteDATA_Bulk(const unsigned char *data, uint32_t len);
static bool epd_wait_busy(uint32_t timeout_ms);
static void epd_try_fix_busy_polarity(void);
static void reset(void);
static esp_err_t film_parse_header(const unsigned char *filmData, FilmHeader *header);
static void epd_display_refresh_seq(void);
static void epd_display_solid(unsigned char color_byte);
static void epd_spectra_wave(const uint8_t *lut);
static void epd_spectra_init(void);
static void epd_spectra_refresh(bool power_on, bool power_off);
static void epd_spectra_wait_cycle(uint32_t assert_timeout_ms, uint32_t release_timeout_ms);
static void epd_spectra_fill(uint8_t fill_byte);
static void epd_spectra_full_clear(void);
static void epd_spectra_encode_row(const uint8_t *row, uint8_t plane, uint8_t *out);
static void epd_spectra_write_plane(const uint8_t *index8, uint8_t plane);
static void epd_spectra_write_plane_solid(uint8_t index, uint8_t plane);
static void epd_spectra_display_color(const uint8_t *index8, uint8_t mode);
static void epd_display_color_blocks_grid(const uint8_t *palette, int color_count, int cols, int rows, uint8_t mode);
static uint8_t epd_spectra_reverse_bits(uint8_t x);
static void epd_spectra_prepare(void);
static void epd_spectra_mono_write(const uint8_t *mono_bitmap);
static void epd_spectra_mono_display(const uint8_t *mono_bitmap, bool is_clear);

/*********************************************************************
 * HARDWARE SPI (half-duplex, 3-wire mode)
 *********************************************************************/

static void spi_init(void)
{
    esp_err_t ret;

    spi_bus_config_t buscfg =
    {
        .miso_io_num = -1,
        .mosi_io_num = EPD_SDIN_PIN,
        .sclk_io_num = EPD_SCK_PIN,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = EPD_INPUT_LINE * 4
    };

    ret = spi_bus_initialize(EPD_SPI_HOST, &buscfg, SPI_DMA_CH_AUTO);
    assert(ret == ESP_OK);

    spi_device_interface_config_t devcfg =
    {
        .clock_speed_hz = 10000000,
        .mode = 0,
        .spics_io_num = -1,
        .queue_size = 1,
        .flags = SPI_DEVICE_HALFDUPLEX | SPI_DEVICE_3WIRE,
    };

    ret = spi_bus_add_device(EPD_SPI_HOST, &devcfg, &m_spi_device);
    assert(ret == ESP_OK);
}

static void EPD_W21_WriteCMD(unsigned char command)
{
    EPD_W21_CS_0;
    EPD_W21_DC_0;
    spi_transaction_t t;
    memset(&t, 0, sizeof(t));
    t.length = 8;
    t.tx_buffer = &command;
    spi_device_transmit(m_spi_device, &t);
    EPD_W21_CS_1;
}

static void EPD_W21_WriteDATA(unsigned char datas)
{
    EPD_W21_CS_0;
    EPD_W21_DC_1;
    spi_transaction_t t;
    memset(&t, 0, sizeof(t));
    t.length = 8;
    t.tx_buffer = &datas;
    spi_device_transmit(m_spi_device, &t);
    EPD_W21_CS_1;
}

static void EPD_W21_WriteDATA_Bulk(const unsigned char *data, uint32_t len)
{
    EPD_W21_CS_0;
    EPD_W21_DC_1;
    spi_transaction_t t;
    memset(&t, 0, sizeof(t));
    t.length = len * 8;
    t.tx_buffer = data;
    spi_device_transmit(m_spi_device, &t);
    EPD_W21_CS_1;
}

/*********************************************************************
 * HELPER FUNCTIONS
 *********************************************************************/

static bool epd_wait_busy(uint32_t timeout_ms)
{
    if (m_ignore_busy)
    {
        return true;
    }

    TickType_t start = xTaskGetTickCount();
    int busy_level = m_busy_active_low ? 0 : 1;

    while (gpio_get_level(EPD_BUSY_PIN) == busy_level)
    {
        vTaskDelay(pdMS_TO_TICKS(1));
        if (((xTaskGetTickCount() - start) * portTICK_PERIOD_MS) > timeout_ms)
        {
            sys_logw(EPD_TAG, "wait busy timeout (active_low=%d)", m_busy_active_low ? 1 : 0);
            return false;
        }
    }
    return true;
}

static void epd_try_fix_busy_polarity(void)
{
    if (epd_wait_busy(BUSY_TIMEOUT_POLARITY_MS))
    {
        sys_logi(EPD_TAG, "BUSY polarity ok (active_low=%d)", m_busy_active_low ? 1 : 0);
        return;
    }

    m_busy_active_low = !m_busy_active_low;
    if (epd_wait_busy(BUSY_TIMEOUT_POLARITY_MS))
    {
        sys_logi(EPD_TAG, "BUSY polarity switched (active_low=%d)", m_busy_active_low ? 1 : 0);
    }
    else
    {
        sys_logw(EPD_TAG, "BUSY polarity detection failed, ignore BUSY and continue");
        m_ignore_busy = true;
    }
}

static void reset(void)
{
    s_epd_sleeping = false;
    m_epd_awake = true;
    EPD_W21_RST_0;
    vTaskDelay(20 / portTICK_PERIOD_MS);
    EPD_W21_RST_1;
    vTaskDelay(20 / portTICK_PERIOD_MS);
    epd_wait_busy(BUSY_TIMEOUT_INIT_MS);
    vTaskDelay(10 / portTICK_PERIOD_MS);
}

static esp_err_t film_parse_header(const unsigned char *filmData, FilmHeader *header)
{
    if (filmData == NULL || header == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }

    memcpy(&header->fileSize, &filmData[FILM_OFFSET_FILESIZE], sizeof(uint32_t));
    memcpy(&header->screenWidth, &filmData[FILM_OFFSET_SCREENWIDTH], sizeof(uint16_t));
    memcpy(&header->screenHeight, &filmData[FILM_OFFSET_SCREENHEIGHT], sizeof(uint16_t));
    memcpy(&header->colorCount, &filmData[FILM_OFFSET_COLORCOUNT], sizeof(uint8_t));
    memcpy(header->reserved, &filmData[FILM_OFFSET_RESERVED], 7);
    memcpy(header->colorTable, &filmData[FILM_OFFSET_COLORTABLE], FILM_COLOR_TABLE_SIZE);

    if (header->colorCount < 2 || header->colorCount > 6)
    {
        sys_loge(EPD_TAG, "Invalid color count: %d (expected 2-6)", header->colorCount);
        return ESP_ERR_INVALID_SIZE;
    }

    uint32_t expectedSize = (EPD_WIDTH * EPD_HEIGHT) / 2;
    if (header->fileSize != expectedSize)
    {
        sys_loge(EPD_TAG, "File size mismatch: %lu (expected %lu)",
                 (unsigned long)header->fileSize, (unsigned long)expectedSize);
        return ESP_ERR_INVALID_SIZE;
    }

    return ESP_OK;
}

// 写完整帧数据（4bpp，DTM1）
static void epd_display_refresh_seq(void)
{
    EPD_W21_WriteCMD(PON);   // 0x04 Power ON
    epd_wait_busy(BUSY_TIMEOUT_POWER_MS);
    vTaskDelay(10 / portTICK_PERIOD_MS);

    EPD_W21_WriteCMD(REF);   // 0x12 Display Refresh
    EPD_W21_WriteDATA(0x00);
    vTaskDelay(10 / portTICK_PERIOD_MS);
    epd_wait_busy(BUSY_TIMEOUT_REFRESH_MS);

    EPD_W21_WriteCMD(POF);   // 0x02 Power OFF
    EPD_W21_WriteDATA(0x00);
    epd_wait_busy(BUSY_TIMEOUT_POWER_MS);
    vTaskDelay(20 / portTICK_PERIOD_MS);
}

static void epd_display_solid(unsigned char color_byte)
{
    unsigned char line[EPD_INPUT_LINE];
    memset(line, color_byte, EPD_INPUT_LINE);

    EPD_W21_WriteCMD(DTM1);
    epd_wait_busy(BUSY_TIMEOUT_INIT_MS);
    for (int row = 0; row < EPD_HEIGHT; row++)
    {
        EPD_W21_WriteDATA_Bulk(line, EPD_INPUT_LINE);
    }

    epd_display_refresh_seq();
}

/*********************************************************************
 * 48 色 SPECTRA 驱动（tickey 固件 2.0.1 恢复，JD7601/GDEH037E01）
 *
 * 原理：每像素为 8bpp 索引（0-63），拆成两个 3bit 平面
 *   high = index >> 3, low = index & 7
 * 每个平面以 4bpp（2 像素/字节）写入控制器，配合不同波形表多次刷新，
 * 用时间抖动在 6 种物理颜色粒子间混出中间色。硬件本身仍是 6 色屏。
 *********************************************************************/

static void epd_spectra_wave(const uint8_t *lut)
{
    // 波形载入前导 + 799 字节波形表（末尾对齐字节不进入 SPI）
    EPD_W21_WriteCMD(JD7601_CMD_WAVE_PRE);
    EPD_W21_WriteDATA(0x0F);
    EPD_W21_WriteDATA(0xA9);
    EPD_W21_WriteCMD(JD7601_CMD_WRITE_LUT);
    EPD_W21_WriteDATA_Bulk(lut, 799);
}

static void epd_spectra_init(void)
{
    s_epd_sleeping = false;
    m_epd_awake = true;
    // tickey 恢复的复位序列（双脉冲），BUSY 极性沿用默认（低电平忙）
    EPD_W21_RST_0; vTaskDelay(20 / portTICK_PERIOD_MS);
    EPD_W21_RST_1; vTaskDelay(10 / portTICK_PERIOD_MS);
    EPD_W21_RST_0; vTaskDelay(20 / portTICK_PERIOD_MS);
    EPD_W21_RST_1; vTaskDelay(10 / portTICK_PERIOD_MS);
    epd_wait_busy(BUSY_TIMEOUT_INIT_MS);
    vTaskDelay(10 / portTICK_PERIOD_MS);

    EPD_W21_WriteCMD(SOFT_START);   // 0xE9
    EPD_W21_WriteDATA(0x01);
    epd_wait_busy(BUSY_TIMEOUT_INIT_MS);

    EPD_W21_WriteCMD(JD7601_CMD_PLL);     // 0x30
    EPD_W21_WriteDATA(0x04);
    EPD_W21_WriteCMD(JD7601_CMD_UNK_41);  // 0x41
    EPD_W21_WriteDATA(0x00);
    EPD_W21_WriteCMD(JD7601_CMD_TEMP);    // 0xE0
    EPD_W21_WriteDATA(0x02);
    EPD_W21_WriteCMD(JD7601_CMD_UNK_E6);  // 0xE6
    EPD_W21_WriteDATA(0x19);

    m_spectra_state = 0;
}

// tickey 恢复的 wait_cycle：先等 BUSY 拉低（进入忙），再等拉高（释放）
static void epd_spectra_wait_cycle(uint32_t assert_timeout_ms, uint32_t release_timeout_ms)
{
    TickType_t start;
    int busy_level = m_busy_active_low ? 0 : 1;

    // 等 BUSY 进入忙
    start = xTaskGetTickCount();
    while (gpio_get_level(EPD_BUSY_PIN) != busy_level)
    {
        vTaskDelay(pdMS_TO_TICKS(1));
        if (((xTaskGetTickCount() - start) * portTICK_PERIOD_MS) > assert_timeout_ms)
        {
            sys_logw(EPD_TAG, "spectra busy assert timeout");
            return;
        }
    }

    // 等 BUSY 释放
    start = xTaskGetTickCount();
    while (gpio_get_level(EPD_BUSY_PIN) == busy_level)
    {
        vTaskDelay(pdMS_TO_TICKS(1));
        if (((xTaskGetTickCount() - start) * portTICK_PERIOD_MS) > release_timeout_ms)
        {
            sys_logw(EPD_TAG, "spectra busy release timeout");
            return;
        }
    }
}

static void epd_spectra_refresh(bool power_on, bool power_off)
{
    if (power_on)
    {
        EPD_W21_WriteCMD(PON);   // 0x04
        epd_spectra_wait_cycle(1000, BUSY_TIMEOUT_POWER_MS);
        vTaskDelay(10 / portTICK_PERIOD_MS);
    }

    EPD_W21_WriteCMD(REF);   // 0x12
    EPD_W21_WriteDATA(0x00);
    epd_spectra_wait_cycle(1000, BUSY_TIMEOUT_REFRESH_MS);
    vTaskDelay(10 / portTICK_PERIOD_MS);

    if (power_off)
    {
        EPD_W21_WriteCMD(POF);   // 0x02
        EPD_W21_WriteDATA(0x00);
        epd_spectra_wait_cycle(1000, BUSY_TIMEOUT_POWER_MS);
        vTaskDelay(20 / portTICK_PERIOD_MS);
    }
}

// 写入一整帧（172800 字节 = 480 行 x 360 字节）的填充值
static void epd_spectra_fill(uint8_t fill_byte)
{
    uint8_t line[EPD_INPUT_LINE];
    memset(line, fill_byte, EPD_INPUT_LINE);

    EPD_W21_WriteCMD(DTM1);   // 0x10
    epd_wait_busy(BUSY_TIMEOUT_INIT_MS);
    for (int row = 0; row < EPD_HEIGHT; row++)
    {
        EPD_W21_WriteDATA_Bulk(line, EPD_INPUT_LINE);
    }

    epd_spectra_refresh(true, true);
}

static void epd_spectra_full_clear(void)
{
    epd_spectra_wave(full_clear);
    epd_spectra_fill(0x00);
    memset(m_mono_prev, 0, EPD_MONO_BYTES);   // 清屏后重置黑白上一帧
    m_spectra_state = 1;
}

// 把一行 8bpp 索引编码为一个 4bpp 平面的 360 字节
static void epd_spectra_encode_row(const uint8_t *row, uint8_t plane, uint8_t *out)
{
    for (int x = 0; x < EPD_WIDTH; x += 2)
    {
        uint8_t a = row[x];
        uint8_t b = row[x + 1];
        if (plane == 0) { a >>= 3; b >>= 3; }
        else            { a &= 7;  b &= 7;  }
        *out++ = (uint8_t)((a << 4) | b);
    }
}

// 写一个平面的整帧数据（输入为 8bpp 索引缓冲）
static void epd_spectra_write_plane(const uint8_t *index8, uint8_t plane)
{
    uint8_t line[EPD_INPUT_LINE];

    EPD_W21_WriteCMD(DTM1);   // 0x10
    epd_wait_busy(BUSY_TIMEOUT_INIT_MS);
    for (int row = 0; row < EPD_HEIGHT; row++)
    {
        epd_spectra_encode_row(index8 + row * EPD_WIDTH, plane, line);
        EPD_W21_WriteDATA_Bulk(line, EPD_INPUT_LINE);
    }
}

// 写一个纯色平面（无需完整 8bpp 缓冲）
static void epd_spectra_write_plane_solid(uint8_t index, uint8_t plane)
{
    uint8_t v = (plane == 0) ? (uint8_t)(index >> 3) : (uint8_t)(index & 7);
    uint8_t byte = (uint8_t)((v << 4) | v);
    uint8_t line[EPD_INPUT_LINE];
    memset(line, byte, EPD_INPUT_LINE);

    EPD_W21_WriteCMD(DTM1);   // 0x10
    epd_wait_busy(BUSY_TIMEOUT_INIT_MS);
    for (int row = 0; row < EPD_HEIGHT; row++)
    {
        EPD_W21_WriteDATA_Bulk(line, EPD_INPUT_LINE);
    }
}

// 彩色多相位刷新：mode 0 = ColorFast(2 相), 1 = ColorQual(3 相)
static void epd_spectra_display_color(const uint8_t *index8, uint8_t mode)
{
    // tickey 清理条件：ColorFast 在 state != 1 时清理；
    // ColorQual 仅在 mono(2)/fast-color(3) 之后（state >= 2）才清理
    bool need_clear = (mode == 0) ? (m_spectra_state != 1)
                                  : (m_spectra_state >= 2);
    if (need_clear)
    {
        epd_spectra_full_clear();
    }

    if (mode == 0)
    {
        // ColorFast：高平面 -> 刷新 -> 低平面 -> 刷新 -> 重写高平面（不刷新）
        epd_spectra_wave(fast_color_phase1);
        epd_spectra_write_plane(index8, 0);
        epd_spectra_refresh(true, false);

        epd_spectra_wave(fast_color_phase2);
        epd_spectra_write_plane(index8, 1);
        epd_spectra_refresh(false, true);

        epd_spectra_write_plane(index8, 0);
        m_spectra_state = 3;
    }
    else
    {
        // ColorQual：高平面 -> 刷新 -> 换波形复用 RAM -> 刷新 -> 低平面 -> 刷新
        epd_spectra_wave(qual_phase1);
        epd_spectra_write_plane(index8, 0);
        epd_spectra_refresh(true, false);

        epd_spectra_wave(qual_phase2);
        epd_spectra_refresh(false, false);   // 复用同一控制器 RAM，不重传图

        epd_spectra_wave(qual_phase3);
        epd_spectra_write_plane(index8, 1);
        epd_spectra_refresh(false, true);
        m_spectra_state = 0;
    }
}

/*********************************************************************
 * GLOBAL FUNCTIONS
 *********************************************************************/

void hal_epd_init(void)
{
    display_mutex = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(display_mutex ? ESP_OK : ESP_ERR_NO_MEM);
    gpio_config_t io_conf;

    // BUSY: input
    io_conf.intr_type = GPIO_INTR_DISABLE;
    io_conf.mode = GPIO_MODE_INPUT;
    io_conf.pin_bit_mask = (1ULL << EPD_BUSY_PIN);
    io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io_conf.pull_up_en = GPIO_PULLUP_DISABLE;
    gpio_config(&io_conf);

    // Pre-set high output levels before enabling outputs so RST never glitches LOW
    // and wakes or holds an already-sleeping JD7601 in reset.
    EPD_W21_RST_1;
    EPD_W21_CS_1;
    EPD_W21_DC_1;

    // RST, DC, CS: output
    io_conf.intr_type = GPIO_INTR_DISABLE;
    io_conf.mode = GPIO_MODE_OUTPUT;
    io_conf.pin_bit_mask = (1ULL << EPD_RST_PIN) | (1ULL << EPD_DC_PIN) |
                           (1ULL << EPD_CS_PIN);
    io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io_conf.pull_up_en = GPIO_PULLUP_DISABLE;
    gpio_config(&io_conf);
    gpio_hold_dis(EPD_RST_PIN);
    gpio_hold_dis(EPD_CS_PIN);

    m_epd_awake = false;
    m_mono_inited = false;

    // Init hardware SPI (half-duplex, SCK + SDIN controlled by peripheral)
    spi_init();

    sys_logi(EPD_TAG, "EPD initialized (JD7601, hardware SPI half-duplex)");
}

void hal_epd_display_init(void)
{
    m_mono_inited = false;
    m_spectra_state = 0;
    m_ignore_busy = false;
    m_busy_active_low = true;
    reset();
    epd_try_fix_busy_polarity();

    // JD7601 初始化序列（参考官方驱动）
    EPD_W21_WriteCMD(SOFT_START);  // 0xE9
    EPD_W21_WriteDATA(0x01);
    epd_wait_busy(BUSY_TIMEOUT_INIT_MS);

    sys_logi(EPD_TAG, "EPD display initialized (JD7601)");
}

void hal_epd_display_white(void)
{
    epd_display_solid(EPD_COLOR_WHITE);
}

void hal_epd_display_black(void)
{
    epd_display_solid(EPD_COLOR_BLACK);
}

void hal_epd_display_yellow(void)
{
    epd_display_solid(EPD_COLOR_YELLOW);
}

void hal_epd_display_red(void)
{
    epd_display_solid(EPD_COLOR_RED);
}

void hal_epd_display_blue(void)
{
    epd_display_solid(EPD_COLOR_BLUE);
}

void hal_epd_display_green(void)
{
    epd_display_solid(EPD_COLOR_GREEN);
}

void hal_epd_display_pic(const unsigned char *picData)
{
    unsigned int i, j;
    unsigned char line[EPD_INPUT_LINE];

    if (picData == NULL)
    {
        sys_loge(EPD_TAG, "picData is NULL");
        return;
    }

    // 输入为每像素 1 字节的颜色表值（0x00/0xFF/0xFC/0xE0/0x03/0x1C），转换为 JD7601 面板字节
    EPD_W21_WriteCMD(DTM1);
    epd_wait_busy(BUSY_TIMEOUT_INIT_MS);
    for (i = 0; i < EPD_HEIGHT; i++)
    {
        for (j = 0; j < EPD_INPUT_LINE; j++)
        {
            line[j] = (color_lut[picData[i * EPD_WIDTH + 2 * j]] << 4)
                      | color_lut[picData[i * EPD_WIDTH + 2 * j + 1]];
        }
        EPD_W21_WriteDATA_Bulk(line, EPD_INPUT_LINE);
    }

    epd_display_refresh_seq();
    sys_logi(EPD_TAG, "Display pic completed");
}

void hal_epd_display_film(const unsigned char *filmData)
{
    FilmHeader header;
    const unsigned char *pixelData;
    unsigned int i, j;
    unsigned char byte;
    unsigned char cc1, cc2;
    unsigned char line[EPD_INPUT_LINE];

    if (filmData == NULL)
    {
        sys_loge(EPD_TAG, "filmData is NULL");
        return;
    }

    if (film_parse_header(filmData, &header) != ESP_OK)
    {
        sys_loge(EPD_TAG, "Failed to parse film header");
        return;
    }

    sys_logi(EPD_TAG, "Film: %ux%u, %d colors, %lu bytes",
             header.screenWidth, header.screenHeight,
             header.colorCount, (unsigned long)header.fileSize);

    pixelData = filmData + FILM_HEADER_SIZE;

    // 颜色转换：colorTable 索引 -> colorTable 实际值 -> JD7601 面板字节（4bpp 直写）
    EPD_W21_WriteCMD(DTM1);
    epd_wait_busy(BUSY_TIMEOUT_INIT_MS);
    for (i = 0; i < EPD_HEIGHT; i++)
    {
        for (j = 0; j < EPD_INPUT_LINE; j++)
        {
            byte = pixelData[i * EPD_INPUT_LINE + j];
            cc1 = (byte >> 4) & 0x0F;
            cc2 = byte & 0x0F;
            line[j] = (color_lut[header.colorTable[cc1]] << 4)
                      | color_lut[header.colorTable[cc2]];
        }
        EPD_W21_WriteDATA_Bulk(line, EPD_INPUT_LINE);
    }

    epd_display_refresh_seq();
    sys_logi(EPD_TAG, "Film display completed");
}

void hal_epd_display_raw4bpp(const unsigned char *raw4bppData)
{
    if (raw4bppData == NULL)
    {
        sys_loge(EPD_TAG, "raw4bppData is NULL");
        return;
    }

    EPD_W21_WriteCMD(DTM1);
    epd_wait_busy(BUSY_TIMEOUT_INIT_MS);
    for (int row = 0; row < EPD_HEIGHT; row++)
    {
        EPD_W21_WriteDATA_Bulk(raw4bppData + row * EPD_INPUT_LINE, EPD_INPUT_LINE);
    }

    epd_display_refresh_seq();
    sys_logi(EPD_TAG, "Raw 4bpp 6-color display completed");
}

int32_t hal_epd_partial_update(uint8_t panel, uint16_t x_start, uint16_t y_start,
                               uint16_t width, uint16_t height,
                               const unsigned char* data, uint8_t display_enable)
{
    // JD7601 官方驱动未提供窗口刷新命令，暂不支持局部刷新
    sys_logw(EPD_TAG, "partial update not supported on JD7601");
    return -1;
}

void hal_epd_sleep(void)
{
    if (s_epd_sleeping)
    {
        m_mono_inited = false;
        sys_logi(EPD_TAG, "EPD already asleep, skipping DSLP");
        return;
    }

    if (!m_epd_awake && gpio_get_level(EPD_BUSY_PIN) == 0)
    {
        /* SW2 resets ESP32 without cutting 3V3 to JD7601, so BUSY stays LOW in DSLP. */
        s_epd_sleeping = true;
        m_mono_inited = false;
        sys_logi(EPD_TAG, "EPD already in DSLP (BUSY=0), skipping wait");
        return;
    }

    epd_wait_busy(BUSY_TIMEOUT_INIT_MS);
    /* Guarantee charge pump / HV booster is OFF before Deep Sleep (important after fast mono). */
    EPD_W21_WriteCMD(POF);   // 0x02 Power OFF
    EPD_W21_WriteDATA(0x00);
    epd_wait_busy(BUSY_TIMEOUT_POWER_MS);
    vTaskDelay(20 / portTICK_PERIOD_MS);

    EPD_W21_WriteCMD(DSLP);  // 0x07
    EPD_W21_WriteDATA(0xA5);
    vTaskDelay(100 / portTICK_PERIOD_MS);

    s_epd_sleeping = true;
    m_epd_awake = false;
    m_mono_inited = false;   // 睡眠后需重新初始化 spectra

    sys_logi(EPD_TAG, "EPD sleep");
}

void hal_epd_pwroff(void)
{
    hal_epd_sleep();
    vTaskDelay(100 / portTICK_PERIOD_MS);

    sys_logi(EPD_TAG, "EPD power off");
}

void hal_epd_deinit(void)
{
    if (m_spi_device != NULL)
    {
        spi_bus_remove_device(m_spi_device);
        m_spi_device = NULL;
    }
    spi_bus_free(EPD_SPI_HOST);

    /* Keep active-low RST and CS held HIGH so JD7601 stays in ~1 uA DSLP on always-on 3V3.
     * Pulling RST LOW wakes JD7601 out of DSLP and holds it in reset (~1 mA continuous draw!). */
    EPD_W21_RST_1;
    EPD_W21_CS_1;
    gpio_config_t hold_conf =
    {
        .pin_bit_mask = (1ULL << EPD_RST_PIN) | (1ULL << EPD_CS_PIN),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&hold_conf);
    gpio_hold_en(EPD_RST_PIN);
    gpio_hold_en(EPD_CS_PIN);

    /* Pull EPD data/clock inputs LOW so nothing floats on always-on 3V3 during deep sleep. */
    gpio_config_t pd_conf =
    {
        .pin_bit_mask = (1ULL << EPD_DC_PIN) | (1ULL << EPD_SCK_PIN) | (1ULL << EPD_SDIN_PIN),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&pd_conf);

    /* Disable BUSY input buffer during deep sleep to eliminate leakage. */
    gpio_config_t busy_conf =
    {
        .pin_bit_mask = (1ULL << EPD_BUSY_PIN),
        .mode = GPIO_MODE_DISABLE,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&busy_conf);

    m_mono_inited = false;   // 释放后需重新初始化 spectra

    sys_logi(EPD_TAG, "EPD deinit, SPI and GPIOs released");
}

/*********************************************************************
 * 48 色 SPECTRA 接口（新增，不影响原 6 色接口）
 *********************************************************************/

void hal_epd_display_pic48(const unsigned char *index8Data)
{
    hal_epd_display_pic48_mode(index8Data, 1);
}

void hal_epd_display_pic48_mode(const unsigned char *index8Data, uint8_t mode)
{
    if (index8Data == NULL)
    {
        sys_loge(EPD_TAG, "index8Data is NULL");
        return;
    }

    epd_spectra_init();
    epd_spectra_display_color(index8Data, mode ? 1 : 0);
    sys_logi(EPD_TAG, "Display pic48 (mode=%u) completed", mode ? 1 : 0);
}

void hal_epd_display_solid48(unsigned char color_index)
{
    if (color_index > 63)
    {
        sys_loge(EPD_TAG, "Invalid color index: %d (expected 0-63)", color_index);
        return;
    }

    epd_spectra_init();

    // ColorQual：仅 state >= 2（mono/fast-color 之后）才清理，与 tickey 一致
    if (m_spectra_state >= 2)
    {
        epd_spectra_full_clear();
    }

    // ColorQual 纯色
    epd_spectra_wave(qual_phase1);
    epd_spectra_write_plane_solid(color_index, 0);
    epd_spectra_refresh(true, false);

    epd_spectra_wave(qual_phase2);
    epd_spectra_refresh(false, false);

    epd_spectra_wave(qual_phase3);
    epd_spectra_write_plane_solid(color_index, 1);
    epd_spectra_refresh(false, true);

    m_spectra_state = 0;
    sys_logi(EPD_TAG, "Solid48 index=%d displayed", color_index);
}

static void epd_display_color_blocks_grid(const uint8_t *palette, int color_count, int cols, int rows, uint8_t mode)
{
    const int block_w = EPD_WIDTH / cols;
    const int block_h = EPD_HEIGHT / rows;
    const int border = 2;                    // 色块边框（索引 0 = 白色）
    const uint32_t buf_size = (uint32_t)EPD_WIDTH * EPD_HEIGHT;

    uint8_t *buf = (uint8_t *)heap_caps_malloc(buf_size, MALLOC_CAP_SPIRAM);
    if (buf == NULL)
    {
        sys_loge(EPD_TAG, "color blocks: PSRAM alloc failed (%lu bytes)", (unsigned long)buf_size);
        return;
    }

    // 背景与边框填索引 0（色板对应白色）
    memset(buf, 0x00, buf_size);

    // 按行优先逐块填充候选色；不足一行的空槽保持白色
    for (int i = 0; i < color_count && i < cols * rows; i++)
    {
        uint8_t index = palette[i];
        int row = i / cols;
        int col = i % cols;
        int x0 = col * block_w + border;
        int y0 = row * block_h + border;
        int w = block_w - 2 * border;
        int h = block_h - 2 * border;
        for (int y = 0; y < h; y++)
        {
            memset(buf + (size_t)(y0 + y) * EPD_WIDTH + x0, index, w);
        }
    }

    // mode 0 = ColorFast, 1 = ColorQual，按候选集对应的波形驱动
    epd_spectra_init();
    epd_spectra_display_color(buf, mode);
    heap_caps_free(buf);

    sys_logi(EPD_TAG, "Color blocks displayed (%d colors, mode %u)", color_count, mode);
}

void hal_epd_display_color_blocks(void)
{
    // ColorQual 有效候选色：46 个，6x8 网格
    epd_display_color_blocks_grid(active_qual, (int)sizeof(active_qual), 8, 6, 1);
}

void hal_epd_display_color_blocks_fast(void)
{
    // ColorFast 有效候选色：55 个，10x6 网格（60 槽，5 空）
    epd_display_color_blocks_grid(active_fast, (int)sizeof(active_fast), 10, 6, 0);
}

/*********************************************************************
 * 黑白快刷（MonoFast/MonoClear，tickey 固件 2.0.1 恢复）
 *
 * 原理：输入 1bpp 位图（720x480/8 = 43200 字节），对每个像素编码
 * (上一帧, 当前帧) 的 2bit 跳变，配合 mono_fast/mono_clear 波形只驱动
 * 发生变化的像素，实现快速、无闪烁的"局刷"效果（JD7601 无窗口命令，
 * 这里仍是全屏写，但差分后仅变化像素被真正驱动）。
 *********************************************************************/

static uint8_t epd_spectra_reverse_bits(uint8_t x)
{
    x = (uint8_t)((x >> 4) | (x << 4));
    x = (uint8_t)(((x >> 2) & 0x33) | ((x << 2) & 0xCC));
    return (uint8_t)(((x >> 1) & 0x55) | ((x << 1) & 0xAA));
}

// 状态转换（tickey prepare，VA 0x420163e4）：跨模式时选择对应过渡波形
static void epd_spectra_prepare(void)
{
    if (m_spectra_state == 0)
    {
        // native/quality → 全清理
        epd_spectra_full_clear();
    }
    else if (m_spectra_state == 2)
    {
        // mono → 黑白清理
        epd_spectra_wave(mono_clear);
        epd_spectra_mono_write(NULL);   // 全填 0（白）
        epd_spectra_refresh(true, false);
    }
    else if (m_spectra_state == 3)
    {
        // fast-color → 恢复
        epd_spectra_wave(restore_after_fast_color);
        epd_spectra_refresh(true, false);
    }
    memset(m_mono_prev, 0, EPD_MONO_BYTES);
    m_spectra_state = 1;
}

// 写一帧黑白差分数据。mono_bitmap 为 NULL 时表示全填 0（清屏）
static void epd_spectra_mono_write(const uint8_t *mono_bitmap)
{
    uint8_t line[EPD_INPUT_LINE];

    EPD_W21_WriteCMD(DTM1);   // 0x10
    epd_wait_busy(BUSY_TIMEOUT_INIT_MS);
    for (int row = 0; row < EPD_HEIGHT; row++)
    {
        const uint8_t *src = mono_bitmap ? (mono_bitmap + row * EPD_MONO_LINE) : NULL;
        uint8_t *prev = m_mono_prev + row * EPD_MONO_LINE;
        for (int x = 0; x < EPD_MONO_LINE; x++)
        {
            uint8_t old = prev[x];
            uint8_t next = src ? epd_spectra_reverse_bits(src[x]) : 0x00;
            prev[x] = next;   // 更新上一帧（bit-reversed 存储）
            for (int j = 0; j < 4; j++)
            {
                line[x * 4 + j] = (uint8_t)(((old << 5) & 0x20) | ((next << 4) & 0x10)
                                            | (old & 2) | ((next >> 1) & 1));
                old >>= 2;
                next >>= 2;
            }
        }
        EPD_W21_WriteDATA_Bulk(line, EPD_INPUT_LINE);
    }
}

static void epd_spectra_mono_display(const uint8_t *mono_bitmap, bool is_clear)
{
    // tickey：mono 路径仅在 state != 1 && state != 2 时做状态转换
    if (m_spectra_state != 1 && m_spectra_state != 2)
    {
        epd_spectra_prepare();
    }

    epd_spectra_wave(is_clear ? mono_clear : mono_fast);
    epd_spectra_mono_write(mono_bitmap);
    epd_spectra_refresh(true, true);

    m_spectra_state = 2;
}

void hal_epd_display_mono(const unsigned char *mono_bitmap)
{
    if (mono_bitmap == NULL)
    {
        sys_loge(EPD_TAG, "mono_bitmap is NULL");
        return;
    }

    // 黑白快刷会话首次调用时初始化一次，之后跨调用保持上一帧实现差分局刷
    if (!m_mono_inited)
    {
        epd_spectra_init();
        m_mono_inited = true;
    }

    epd_spectra_mono_display(mono_bitmap, false);
    sys_logi(EPD_TAG, "Display mono (B/W fast refresh) completed");
}

/*********************************************************************
 * 时钟演示：5x7 点阵数字 + 每分钟黑白局刷一次
 *********************************************************************/

static const uint8_t mono_font_5x7[10][7] =
{
    {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}, // 0
    {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}, // 1
    {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}, // 2
    {0x0E, 0x11, 0x01, 0x06, 0x01, 0x11, 0x0E}, // 3
    {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}, // 4
    {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E}, // 5
    {0x0E, 0x10, 0x1E, 0x11, 0x11, 0x11, 0x0E}, // 6
    {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}, // 7
    {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}, // 8
    {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x11, 0x0E}, // 9
};

static const uint8_t mono_font_colon[7] = {0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00};

static const uint8_t *mono_glyph(char c)
{
    if (c >= '0' && c <= '9') return mono_font_5x7[c - '0'];
    if (c == ':') return mono_font_colon;
    return NULL;
}

static void mono_set_pixel(uint8_t *fb, int x, int y)
{
    if (x < 0 || x >= EPD_WIDTH || y < 0 || y >= EPD_HEIGHT) return;
    fb[y * EPD_MONO_LINE + (x >> 3)] |= (uint8_t)(0x80 >> (x & 7));
}

static void mono_draw_char(uint8_t *fb, int x0, int y0, char c, int scale)
{
    const uint8_t *g = mono_glyph(c);
    if (g == NULL) return;
    for (int row = 0; row < 7; row++)
    {
        for (int col = 0; col < 5; col++)
        {
            if (g[row] & (1 << (4 - col)))
            {
                for (int dy = 0; dy < scale; dy++)
                {
                    for (int dx = 0; dx < scale; dx++)
                    {
                        mono_set_pixel(fb, x0 + col * scale + dx, y0 + row * scale + dy);
                    }
                }
            }
        }
    }
}

static void mono_draw_time(uint8_t *fb, int hour, int minute)
{
    char str[5];
    str[0] = (char)('0' + hour / 10);
    str[1] = (char)('0' + hour % 10);
    str[2] = ':';
    str[3] = (char)('0' + minute / 10);
    str[4] = (char)('0' + minute % 10);

    const int scale = 16;
    const int cw = 5 * scale;   // 80
    const int ch = 7 * scale;   // 112
    const int gap = 12;
    const int total_w = 5 * cw + 4 * gap;
    int x0 = (EPD_WIDTH - total_w) / 2;
    int y0 = (EPD_HEIGHT - ch) / 2;

    for (int i = 0; i < 5; i++)
    {
        mono_draw_char(fb, x0 + i * (cw + gap), y0, str[i], scale);
    }
}

void hal_epd_clock_demo(bool invert)
{
    uint8_t *fb = (uint8_t *)heap_caps_malloc(EPD_MONO_BYTES, MALLOC_CAP_SPIRAM);
    if (fb == NULL)
    {
        sys_loge(EPD_TAG, "clock demo: PSRAM alloc failed (%d bytes)", EPD_MONO_BYTES);
        return;
    }

    // 相对时钟起点（demo 用；接入 SNTP/RTC 后可换成真实时间）
    const int start_hour = 12;
    const int start_min = 0;
    const int64_t start_us = esp_timer_get_time();
    int shown_total_min = -1;

    sys_logi(EPD_TAG, "Clock demo started (12:00)");

    for (;;)
    {
        int64_t elapsed_s = (esp_timer_get_time() - start_us) / 1000000;
        int total_min = start_hour * 60 + start_min + (int)elapsed_s; // demo: 1s 实际时间 = 1min 时钟
        int hour = (total_min / 60) % 24;
        int minute = total_min % 60;

        if (total_min != shown_total_min)
        {
            shown_total_min = total_min;
            memset(fb, 0x00, EPD_MONO_BYTES);
            mono_draw_time(fb, hour, minute);
            if (invert)
            {
                for (int i = 0; i < EPD_MONO_BYTES; i++) fb[i] = (uint8_t)~fb[i];
            }
            hal_epd_display_mono(fb);
            sys_logi(EPD_TAG, "Clock update: %02d:%02d", hour, minute);
        }

        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
#endif /* EPD_SELECT_E6_3_70_720_480 */
