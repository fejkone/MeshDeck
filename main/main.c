#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_panel_ops.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "lvgl.h"

#include "app_config.h"
#include "xpt2046.h"
#include "notify.h"
#include "mc_proto.h"
#include "mc_ble.h"
#include "mc_wifi.h"
#include "ui_desk.h"

static const char *TAG = "MAIN";

app_config_t g_cfg;
SemaphoreHandle_t g_spi_mutex = NULL;
bool g_sd_mounted = false;
uint16_t g_scr_w = LCD_H_RES;
uint16_t g_scr_h = LCD_V_RES;

static esp_lcd_panel_handle_t s_panel = NULL;
static esp_lcd_panel_io_handle_t s_lcd_io = NULL;
static SemaphoreHandle_t s_lcd_dma_done = NULL;
static xpt2046_handle_t s_touch;
static lv_disp_draw_buf_t s_draw_buf;

#define PIN_BOOT_BTN 28

// ============================================================================
// NVS Persistent Configuration
// ============================================================================

void app_config_load(void)
{
    memset(&g_cfg, 0, sizeof(g_cfg));
    g_cfg.mode = MC_TRANSPORT_BLE;
    g_cfg.led_enabled = true;
    g_cfg.sound_enabled = true;
    g_cfg.ble_pin = 123456;
    g_cfg.tcp_port = 5000;
    g_cfg.rotation = 0;
    g_cfg.tz_offset_h = 1;      // CET (UTC+1)
    g_cfg.brightness = 100;     // 100%
    g_cfg.screensaver_s = 0;    // Off by default
    g_cfg.lang = 0;             // 0=EN, 1=PL
    g_cfg.sound_vol = 2;        // 0=OFF, 1=LOW, 2=MED, 3=HIGH
    g_cfg.clock_style = 0;      // 0=Big Digital, 1=Digital+Sec, 2=Analog
    strncpy(g_cfg.regions_csv, "europe,pl,pl-ds,wro,zachod", sizeof(g_cfg.regions_csv) - 1);

    nvs_handle_t h;
    if (nvs_open("mcdesk", NVS_READONLY, &h) == ESP_OK) {
        size_t sz = sizeof(g_cfg);
        if (nvs_get_blob(h, "cfg", &g_cfg, &sz) == ESP_OK && sz > 0 && sz <= sizeof(g_cfg)) {
            if (g_cfg.rotation > 3) g_cfg.rotation = 0;
            if (g_cfg.brightness < 15 || g_cfg.brightness > 100) g_cfg.brightness = 100;
            if (g_cfg.tz_offset_h < -12 || g_cfg.tz_offset_h > 14) g_cfg.tz_offset_h = 1;
            if (g_cfg.lang > 1) g_cfg.lang = 0;
            if (sz < offsetof(app_config_t, sound_vol) + sizeof(g_cfg.sound_vol)) {
                g_cfg.sound_vol = g_cfg.sound_enabled ? 2 : 0;
            } else if (g_cfg.sound_vol > 3) {
                g_cfg.sound_vol = g_cfg.sound_enabled ? 2 : 0;
            }
            if (g_cfg.clock_style > 2) g_cfg.clock_style = 0;
            for (int qi = 0; qi < 4; qi++) g_cfg.quick_replies[qi][23] = '\0';
            if (sz < offsetof(app_config_t, regions_csv) + 1) {
                strncpy(g_cfg.regions_csv, "europe,pl,pl-ds,wro,zachod", sizeof(g_cfg.regions_csv) - 1);
            }
            g_cfg.regions_csv[sizeof(g_cfg.regions_csv) - 1] = '\0';
            g_cfg.sound_enabled = (g_cfg.sound_vol > 0);
            ESP_LOGI(TAG, "Config loaded: mode=%u rot=%u lang=%s br=%u%% vol=%u clk=%u tz=%+d ss=%u host=%s:%u",
                     g_cfg.mode, g_cfg.rotation, g_cfg.lang ? "PL" : "EN", g_cfg.brightness,
                     (unsigned)g_cfg.sound_vol, (unsigned)g_cfg.clock_style,
                     (int)g_cfg.tz_offset_h, (unsigned)g_cfg.screensaver_s,
                     g_cfg.tcp_host, g_cfg.tcp_port);
        }
        nvs_close(h);
    }
}

void app_config_save(void)
{
    nvs_handle_t h;
    if (nvs_open("mcdesk", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, "cfg", &g_cfg, sizeof(g_cfg));
        nvs_commit(h);
        nvs_close(h);
        ESP_LOGI(TAG, "Config saved to NVS");
    }
}

// ============================================================================
// Display + Touch + Optional microSD (NM-CYD-C5 shared SPI2_HOST)
// ============================================================================

static bool IRAM_ATTR on_color_trans_done(esp_lcd_panel_io_handle_t io, esp_lcd_panel_io_event_data_t *edata, void *user_ctx)
{
    (void)io; (void)edata;
    BaseType_t hp = pdFALSE;
    if (s_lcd_dma_done) {
        xSemaphoreGiveFromISR(s_lcd_dma_done, &hp);
    }
    lv_disp_drv_t *drv = (lv_disp_drv_t *)user_ctx;
    lv_disp_flush_ready(drv);
    return hp == pdTRUE;
}

static void lvgl_flush_cb(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *color_p)
{
    esp_lcd_panel_handle_t panel = (esp_lcd_panel_handle_t)drv->user_data;
    if (xSemaphoreTake(g_spi_mutex, pdMS_TO_TICKS(500)) == pdTRUE) {
        if (s_lcd_dma_done) xSemaphoreTake(s_lcd_dma_done, 0);
        esp_err_t err = esp_lcd_panel_draw_bitmap(panel, area->x1, area->y1, area->x2 + 1, area->y2 + 1, color_p);
        if (err == ESP_OK && s_lcd_dma_done) {
            xSemaphoreTake(s_lcd_dma_done, pdMS_TO_TICKS(100));
        } else if (err != ESP_OK) {
            lv_disp_flush_ready(drv);
        }
        xSemaphoreGive(g_spi_mutex);
    } else {
        lv_disp_flush_ready(drv);
    }
}

static void lvgl_touch_read_cb(lv_indev_drv_t *drv, lv_indev_data_t *data)
{
    xpt2046_handle_t *tp = (xpt2046_handle_t *)drv->user_data;
    xpt2046_touch_point_t pt;
    bool pressed = false;
    if (xpt2046_irq_active(tp) && xSemaphoreTake(g_spi_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
        if (xpt2046_read_touch(tp, &pt) && pt.touched) {
            pressed = true;
        }
        xSemaphoreGive(g_spi_mutex);
    }
    if (pressed) {
        if (ui_desk_on_touch_activity()) {
            // First tap wakes Desk Clock screensaver without clicking underlying buttons
            data->state = LV_INDEV_STATE_RELEASED;
            return;
        }
        data->point.x = pt.x;
        data->point.y = pt.y;
        data->state = LV_INDEV_STATE_PRESSED;
    } else {
        data->state = LV_INDEV_STATE_RELEASED;
    }
}

static void lvgl_tick_cb(void *arg)
{
    (void)arg;
    lv_tick_inc(5);
}

void app_set_backlight(uint8_t percent)
{
    if (percent > 100) percent = 100;
    uint32_t duty = (uint32_t)percent * 255U / 100U;
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_1, duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_1);
}

static void init_hardware(void)
{
    g_spi_mutex = xSemaphoreCreateMutex();
    s_lcd_dma_done = xSemaphoreCreateBinary();

    // Physical BOOT button on IO28 (short press -> Setup, long press -> BLE/Wi-Fi toggle)
    gpio_config_t btn_cfg = {
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pin_bit_mask = (1ULL << PIN_BOOT_BTN),
    };
    gpio_config(&btn_cfg);

    // Deselect SD and Touch CS before SPI bus init; configure PWM backlight on IO25 (LEDC Timer 1 / Ch 1)
    gpio_config_t cs_cfg = {
        .mode = GPIO_MODE_OUTPUT,
        .pin_bit_mask = (1ULL << PIN_SD_CS) | (1ULL << PIN_TOUCH_CS),
    };
    gpio_config(&cs_cfg);
    gpio_set_level(PIN_SD_CS, 1);
    gpio_set_level(PIN_TOUCH_CS, 1);

    ledc_timer_config_t bl_timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_8_BIT,
        .timer_num = LEDC_TIMER_1,
        .freq_hz = 5000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ledc_timer_config(&bl_timer);
    ledc_channel_config_t bl_ch = {
        .gpio_num = PIN_LCD_BL,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_1,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = LEDC_TIMER_1,
        .duty = 0,
        .hpoint = 0,
    };
    ledc_channel_config(&bl_ch);

    spi_bus_config_t buscfg = {
        .mosi_io_num = PIN_SPI_MOSI,
        .miso_io_num = PIN_SPI_MISO,
        .sclk_io_num = PIN_SPI_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = LCD_H_RES * 30 * sizeof(uint16_t),
    };
    ESP_ERROR_CHECK(spi_bus_initialize(LCD_SPI_HOST, &buscfg, SPI_DMA_CH_AUTO));

    esp_lcd_panel_io_spi_config_t io_cfg = {
        .dc_gpio_num = PIN_LCD_DC,
        .cs_gpio_num = PIN_LCD_CS,
        .pclk_hz = 20 * 1000 * 1000,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .spi_mode = 0,
        .trans_queue_depth = 10,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(LCD_SPI_HOST, &io_cfg, &s_lcd_io));

    const esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = PIN_LCD_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(s_lcd_io, &panel_cfg, &s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(s_panel, false));

    // Apply selected screen orientation (0=Land-R, 1=Port-D/USB-Bottom, 2=Land-L, 3=Port-U/USB-Top)
    bool lcd_mx = true, lcd_my = false, lcd_swap = true;
    bool tp_swap = true, tp_inv_x = false, tp_inv_y = false;
    switch (g_cfg.rotation & 3) {
        case 1: // Portrait, USB on Bottom (240x320)
            g_scr_w = 240; g_scr_h = 320;
            lcd_mx = false; lcd_my = false; lcd_swap = false;
            tp_swap = false; tp_inv_x = true; tp_inv_y = false;
            break;
        case 2: // Landscape 180, USB on Left (320x240)
            g_scr_w = 320; g_scr_h = 240;
            lcd_mx = false; lcd_my = true; lcd_swap = true;
            tp_swap = true; tp_inv_x = true; tp_inv_y = true;
            break;
        case 3: // Portrait 180, USB on Top (240x320)
            g_scr_w = 240; g_scr_h = 320;
            lcd_mx = true; lcd_my = true; lcd_swap = false;
            tp_swap = false; tp_inv_x = false; tp_inv_y = true;
            break;
        case 0: // Landscape 0, USB on Right (320x240)
        default:
            g_scr_w = 320; g_scr_h = 240;
            lcd_mx = true; lcd_my = false; lcd_swap = true;
            tp_swap = true; tp_inv_x = false; tp_inv_y = false;
            break;
    }
    ESP_ERROR_CHECK(esp_lcd_panel_mirror(s_panel, lcd_mx, lcd_my));
    ESP_ERROR_CHECK(esp_lcd_panel_swap_xy(s_panel, lcd_swap));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(s_panel, true));

    // Touch (XPT2046 on shared SPI2, synced with selected orientation)
    ESP_ERROR_CHECK(xpt2046_init(&s_touch, LCD_SPI_HOST, PIN_TOUCH_CS, PIN_TOUCH_IRQ, g_scr_w, g_scr_h));
    s_touch.swap_xy  = tp_swap;
    s_touch.invert_x = tp_inv_x;
    s_touch.invert_y = tp_inv_y;

    // Optional non-blocking SD card mount for chat history logging
    esp_vfs_fat_sdmmc_mount_config_t mcfg = {
        .format_if_mount_failed = false,
        .max_files = 3,
        .allocation_unit_size = 0,
    };
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = LCD_SPI_HOST;
    host.max_freq_khz = 16000;
    sdspi_device_config_t slot_cfg = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot_cfg.gpio_cs = PIN_SD_CS;
    slot_cfg.host_id = LCD_SPI_HOST;
    sdmmc_card_t *card = NULL;
    if (esp_vfs_fat_sdspi_mount("/sdcard", &host, &slot_cfg, &mcfg, &card) == ESP_OK) {
        g_sd_mounted = true;
        ESP_LOGI(TAG, "microSD mounted OK (data -> /sdcard/meshdeck/)");
    } else {
        g_sd_mounted = false;
        ESP_LOGW(TAG, "microSD not present — running without SD log");
    }

    // Turn on PWM backlight at configured brightness
    app_set_backlight(g_cfg.brightness);
}

static void proto_tick_task(void *arg)
{
    (void)arg;
    while (1) {
        mc_proto_tick();
        vTaskDelay(pdMS_TO_TICKS(250));
    }
}

static void ui_loop_task(void *arg)
{
    (void)arg;
    bool boot_prev = false;
    bool boot_long_fired = false;
    int64_t boot_down_ms = 0;

    while (1) {
        // Poll physical BOOT button (IO28, active LOW)
        bool boot_now = (gpio_get_level(PIN_BOOT_BTN) == 0);
        int64_t now_ms = esp_timer_get_time() / 1000;
        if (boot_now && !boot_prev) {
            boot_down_ms = now_ms;
            boot_long_fired = false;
        } else if (boot_now && boot_prev && !boot_long_fired) {
            if (now_ms - boot_down_ms >= 1500) {
                boot_long_fired = true;
                ui_desk_on_boot_long();
            }
        } else if (!boot_now && boot_prev && !boot_long_fired) {
            if (now_ms - boot_down_ms >= 40) {
                ui_desk_on_boot_short();
            }
        }
        boot_prev = boot_now;

        ui_desk_process_pending();
        lv_timer_handler();
        vTaskDelay(pdMS_TO_TICKS(15));
    }
}

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }

    app_config_load();
    notify_init();
    init_hardware();

    // Initialize LVGL (allocates widgets in 8MB PSRAM via CONFIG_LV_MEM_CUSTOM=y)
    lv_init();
    const size_t buf_pixels = LCD_H_RES * 15;
    lv_color_t *buf1 = spi_bus_dma_memory_alloc(LCD_SPI_HOST, buf_pixels * sizeof(lv_color_t), 0);
    lv_color_t *buf2 = spi_bus_dma_memory_alloc(LCD_SPI_HOST, buf_pixels * sizeof(lv_color_t), 0);
    assert(buf1 && buf2);
    lv_disp_draw_buf_init(&s_draw_buf, buf1, buf2, buf_pixels);

    static lv_disp_drv_t disp_drv;
    lv_disp_drv_init(&disp_drv);
    disp_drv.hor_res = g_scr_w;
    disp_drv.ver_res = g_scr_h;
    disp_drv.flush_cb = lvgl_flush_cb;
    disp_drv.draw_buf = &s_draw_buf;
    disp_drv.user_data = s_panel;
    lv_disp_drv_register(&disp_drv);

    const esp_lcd_panel_io_callbacks_t cbs = { .on_color_trans_done = on_color_trans_done };
    ESP_ERROR_CHECK(esp_lcd_panel_io_register_event_callbacks(s_lcd_io, &cbs, &disp_drv));

    static lv_indev_drv_t indev_drv;
    lv_indev_drv_init(&indev_drv);
    indev_drv.type = LV_INDEV_TYPE_POINTER;
    indev_drv.read_cb = lvgl_touch_read_cb;
    indev_drv.user_data = &s_touch;
    lv_indev_drv_register(&indev_drv);

    const esp_timer_create_args_t tick_args = { .callback = &lvgl_tick_cb, .name = "lvgl_tick" };
    esp_timer_handle_t tick_timer;
    ESP_ERROR_CHECK(esp_timer_create(&tick_args, &tick_timer));
    ESP_ERROR_CHECK(esp_timer_start_periodic(tick_timer, 5000));

    // Init MeshCore protocol, reload SD history & Desk UI
    mc_proto_init(ui_desk_request_refresh);
    mc_proto_load_history();
    ui_desk_init();

    // Start selected transport
    if (g_cfg.mode == MC_TRANSPORT_WIFI_TCP) {
        mc_wifi_start_sta_tcp();
    } else {
        mc_ble_start(ui_desk_request_scan_refresh, ui_desk_request_passkey);
    }

    xTaskCreate(proto_tick_task, "mc_tick", 4096, NULL, 3, NULL);
    // Dedicated 8KB-stack task for LVGL UI (avoids 3.5KB main_task stack overflow!)
    xTaskCreate(ui_loop_task, "ui_task", 8192, NULL, 4, NULL);

    ESP_LOGI(TAG, "MeshDeck v1.1 ready!");
}
