#include "xpt2046.h"
#include "esp_log.h"
#include <string.h>

static const char *TAG = "XPT2046";

// XPT2046 control bytes (12-bit differential mode)
// PD1:PD0 = 01 -> ADC on, PENIRQ disabled (for back-to-back reads)
// PD1:PD0 = 00 -> power-down between conversions, PENIRQ enabled
#define CMD_READ_Z1_KEEP_ON   0xB1
#define CMD_READ_Z2_KEEP_ON   0xC1
#define CMD_READ_X_KEEP_ON    0xD1
#define CMD_READ_Y_KEEP_ON    0x91
#define CMD_READ_Y_POWER_DOWN 0x90

static uint16_t xpt2046_xfer12(spi_device_handle_t spi, uint8_t cmd)
{
    uint8_t tx[3] = { cmd, 0x00, 0x00 };
    uint8_t rx[3] = { 0, 0, 0 };
    spi_transaction_t t;
    memset(&t, 0, sizeof(t));
    t.length = 24;
    t.tx_buffer = tx;
    t.rx_buffer = rx;
    if (spi_device_polling_transmit(spi, &t) != ESP_OK) {
        return 0;
    }
    return (uint16_t)(((rx[1] << 8) | rx[2]) >> 3) & 0x0FFF;
}

static uint16_t median5(uint16_t v[5])
{
    for (int i = 1; i < 5; i++) {
        uint16_t key = v[i];
        int j = i - 1;
        while (j >= 0 && v[j] > key) {
            v[j + 1] = v[j];
            j--;
        }
        v[j + 1] = key;
    }
    return v[2];
}

esp_err_t xpt2046_init(xpt2046_handle_t *handle, spi_host_device_t host,
                       int cs_gpio, int irq_gpio, uint16_t width, uint16_t height)
{
    if (!handle) return ESP_ERR_INVALID_ARG;

    memset(handle, 0, sizeof(*handle));
    handle->cs_gpio = cs_gpio;
    handle->irq_gpio = irq_gpio;
    handle->width = width;
    handle->height = height;

    // Default calibration for NM-CYD-C5 2.8" landscape (320x240)
    // Can be refined once live raw coordinates are verified on hardware
    handle->raw_x_min = 250;
    handle->raw_x_max = 3850;
    handle->raw_y_min = 250;
    handle->raw_y_max = 3850;
    handle->swap_xy = true;
    handle->invert_x = false;
    handle->invert_y = false;
    handle->z_threshold = 200;

    if (irq_gpio >= 0) {
        gpio_config_t io_conf = {
            .pin_bit_mask = 1ULL << irq_gpio,
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        ESP_ERROR_CHECK(gpio_config(&io_conf));
    }

    spi_device_interface_config_t devcfg = {
        .clock_speed_hz = 2 * 1000 * 1000, // 2 MHz max for XPT2046
        .mode = 0,
        .spics_io_num = cs_gpio,
        .queue_size = 1,
    };

    esp_err_t ret = spi_bus_add_device(host, &devcfg, &handle->spi);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to add XPT2046 SPI device on CS=%d: %s", cs_gpio, esp_err_to_name(ret));
        return ret;
    }

    // Issue one power-down read so PENIRQ# is guaranteed enabled
    (void)xpt2046_xfer12(handle->spi, CMD_READ_Y_POWER_DOWN);

    ESP_LOGI(TAG, "XPT2046 initialized (CS=%d, IRQ=%d, %ux%u)", cs_gpio, irq_gpio, width, height);
    return ESP_OK;
}

bool xpt2046_irq_active(const xpt2046_handle_t *handle)
{
    if (!handle || !handle->spi) return false;
    if (handle->irq_gpio < 0) return true;
    return gpio_get_level(handle->irq_gpio) == 0;
}

bool xpt2046_read_touch(xpt2046_handle_t *handle, xpt2046_touch_point_t *point)
{
    if (!handle || !handle->spi || !point) return false;
    memset(point, 0, sizeof(*point));

    // Fast path: PENIRQ# is high when panel is not touched
    if (handle->irq_gpio >= 0 && gpio_get_level(handle->irq_gpio) != 0) {
        return false;
    }

    // Check touch pressure
    uint16_t z1 = xpt2046_xfer12(handle->spi, CMD_READ_Z1_KEEP_ON);
    uint16_t z2 = xpt2046_xfer12(handle->spi, CMD_READ_Z2_KEEP_ON);
    int32_t z = (int32_t)z1 + 4095 - (int32_t)z2;
    if (z < (int32_t)handle->z_threshold) {
        // Re-enable PENIRQ before leaving
        (void)xpt2046_xfer12(handle->spi, CMD_READ_Y_POWER_DOWN);
        return false;
    }

    // Discard first dummy sample for settling, then take 5 samples each
    (void)xpt2046_xfer12(handle->spi, CMD_READ_X_KEEP_ON);
    uint16_t xs[5], ys[5];
    for (int i = 0; i < 5; i++) {
        xs[i] = xpt2046_xfer12(handle->spi, CMD_READ_X_KEEP_ON);
        ys[i] = xpt2046_xfer12(handle->spi, (i == 4) ? CMD_READ_Y_POWER_DOWN : CMD_READ_Y_KEEP_ON);
    }

    uint16_t rx = median5(xs);
    uint16_t ry = median5(ys);

    // Reject rail readings (released mid-read)
    if (rx == 0 || rx >= 4095 || ry == 0 || ry >= 4095) {
        return false;
    }

    point->raw_x = rx;
    point->raw_y = ry;
    point->z = (uint16_t)z;

    uint16_t ax = handle->swap_xy ? ry : rx;
    uint16_t ay = handle->swap_xy ? rx : ry;

    int32_t x = ((int32_t)ax - handle->raw_x_min) * (handle->width - 1) /
                (int32_t)(handle->raw_x_max - handle->raw_x_min);
    int32_t y = ((int32_t)ay - handle->raw_y_min) * (handle->height - 1) /
                (int32_t)(handle->raw_y_max - handle->raw_y_min);

    if (x < 0) x = 0;
    if (x >= handle->width) x = handle->width - 1;
    if (y < 0) y = 0;
    if (y >= handle->height) y = handle->height - 1;

    if (handle->invert_x) x = (handle->width - 1) - x;
    if (handle->invert_y) y = (handle->height - 1) - y;

    point->x = (uint16_t)x;
    point->y = (uint16_t)y;
    point->touched = true;
    return true;
}
