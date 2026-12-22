#ifndef APP_CONFIG_H
#define APP_CONFIG_H

#include <stdbool.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

// RockBase NM-CYD-C5 v1.0 verified pinout
#define PIN_SPI_SCK   6
#define PIN_SPI_MOSI  7
#define PIN_SPI_MISO  2
#define PIN_LCD_CS    23
#define PIN_LCD_DC    24
#define PIN_LCD_RST   -1
#define PIN_LCD_BL    25
#define PIN_TOUCH_CS  1
#define PIN_TOUCH_IRQ 3
#define PIN_SD_CS     10
#define PIN_SPEAKER   26
#define PIN_RGB_LED   27

#define LCD_H_RES     320
#define LCD_V_RES     240
#define LCD_SPI_HOST  SPI2_HOST

typedef enum {
    MC_TRANSPORT_BLE = 0,
    MC_TRANSPORT_WIFI_TCP = 1,
} mc_transport_mode_t;

typedef struct {
    uint8_t  mode;               // mc_transport_mode_t
    bool     led_enabled;
    bool     sound_enabled;
    uint32_t ble_pin;            // Default 123456
    uint8_t  ble_addr[6];        // Saved target BLE MAC (little-endian NimBLE order)
    uint8_t  ble_addr_type;
    bool     ble_has_target;
    char     ble_target_name[32];
    char     wifi_ssid[33];
    char     wifi_pass[65];
    char     tcp_host[64];       // e.g. "192.168.1.50"
    uint16_t tcp_port;           // Default 5000
    uint8_t  rotation;           // 0=Poz P, 1=Pion D, 2=Poz L, 3=Pion G
    // v1.1 fields (appended for backward-compatible NVS load!)
    int8_t   tz_offset_h;        // Hours from UTC (default +1 for Poland CET)
    uint8_t  brightness;         // Backlight % (25, 60, 100; default 100)
    uint16_t screensaver_s;      // 0=Off, 60/180=Clock, 1060/1180=Screen Off
    uint8_t  lang;               // 0=EN (GitHub default), 1=PL
    // v1.2 fields (appended for backward-compatible NVS load!)
    uint8_t  sound_vol;          // 0=OFF, 1=LOW, 2=MED, 3=HIGH
    uint8_t  clock_style;        // 0=Big Digital (72px), 1=Digital+Sec, 2=Analog
    char     quick_replies[4][24]; // Custom quick-reply buttons (Web Setup / NVS)
    // v1.3 fields (appended for backward-compatible NVS load!)
    char     regions_csv[128];   // Comma-separated region list (e.g. "europe,pl,pl-ds,wro,zachod")
} app_config_t;

extern app_config_t g_cfg;
extern SemaphoreHandle_t g_spi_mutex;
extern bool g_sd_mounted;
extern uint16_t g_scr_w;
extern uint16_t g_scr_h;

void app_config_load(void);
void app_config_save(void);
void app_set_backlight(uint8_t percent);

#endif // APP_CONFIG_H
