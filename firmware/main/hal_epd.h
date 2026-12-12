#ifndef __HAL_EPD_H__
#define __HAL_EPD_H__

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"

#define EPD_SELECT_E6_3_70_720_480  1

#define EPD_TAG                     "HAL_EPD"

/* Display geometry: GDEH037E01 / HINK-T037A02-A0 (JD7601) */
#define EPD_WIDTH                   720
#define EPD_HEIGHT                  480

/* Hardware pinout (3.7Blu-Eink, ESP32-S3FH4R2) */
#define EPD_SPI_HOST                SPI2_HOST
#define EPD_SDIN_PIN                GPIO_NUM_13
#define EPD_SCK_PIN                 GPIO_NUM_12
#define EPD_CS_PIN                  GPIO_NUM_11
#define EPD_DC_PIN                  GPIO_NUM_10
#define EPD_RST_PIN                 GPIO_NUM_9
#define EPD_BUSY_PIN                GPIO_NUM_8

#define PIN_WAKE_BUTTON             GPIO_NUM_0
#define PIN_BATTERY_ADC             GPIO_NUM_4

/* External W25Q64 8 MB SPI Flash (always on 3V3 rail — put to 0xB9 deep power-down before sleep) */
#define PIN_FLASH_SCLK              GPIO_NUM_14
#define PIN_FLASH_MOSI              GPIO_NUM_15
#define PIN_FLASH_MISO              GPIO_NUM_16
#define PIN_FLASH_CS                GPIO_NUM_17

/* GPIO control macros expected by hal_epd_370.c */
#define EPD_W21_CS_0                gpio_set_level(EPD_CS_PIN, 0)
#define EPD_W21_CS_1                gpio_set_level(EPD_CS_PIN, 1)
#define EPD_W21_DC_0                gpio_set_level(EPD_DC_PIN, 0)
#define EPD_W21_DC_1                gpio_set_level(EPD_DC_PIN, 1)
#define EPD_W21_RST_0               gpio_set_level(EPD_RST_PIN, 0)
#define EPD_W21_RST_1               gpio_set_level(EPD_RST_PIN, 1)

/* Native 6-color packed 4bpp bytes (2 pixels per byte) */
#define EPD_COLOR_BLACK             0x00
#define EPD_COLOR_WHITE             0x11
#define EPD_COLOR_YELLOW            0x22
#define EPD_COLOR_RED               0x33
#define EPD_COLOR_BLUE              0x55
#define EPD_COLOR_GREEN             0x66

/* Core EPD API */
void hal_epd_init(void);
bool hal_epd_lock(bool wait);
void hal_epd_unlock(void);
void hal_epd_display_init(void);
void hal_epd_display_white(void);
void hal_epd_display_black(void);
void hal_epd_display_yellow(void);
void hal_epd_display_red(void);
void hal_epd_display_blue(void);
void hal_epd_display_green(void);
void hal_epd_display_pic(const unsigned char *picData);
void hal_epd_display_film(const unsigned char *filmData);
void hal_epd_display_raw4bpp(const unsigned char *raw4bppData);
void hal_epd_sleep(void);
void hal_epd_pwroff(void);
void hal_epd_deinit(void);

/* 48-color Spectra & B/W fast refresh API */
void hal_epd_display_pic48(const unsigned char *index8Data);
void hal_epd_display_pic48_mode(const unsigned char *index8Data, uint8_t mode);
void hal_epd_display_solid48(unsigned char color_index);
void hal_epd_display_color_blocks(void);
void hal_epd_display_color_blocks_fast(void);
void hal_epd_display_mono(const unsigned char *mono_bitmap);

#endif /* __HAL_EPD_H__ */
