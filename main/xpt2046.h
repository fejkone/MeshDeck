#ifndef XPT2046_H
#define XPT2046_H

#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint16_t x;
    uint16_t y;
    uint16_t raw_x;
    uint16_t raw_y;
    uint16_t z;
    bool touched;
} xpt2046_touch_point_t;

typedef struct {
    spi_device_handle_t spi;
    int cs_gpio;
    int irq_gpio;
    uint16_t width;
    uint16_t height;
    // Calibration bounds (12-bit raw ADC values 0..4095)
    uint16_t raw_x_min;
    uint16_t raw_x_max;
    uint16_t raw_y_min;
    uint16_t raw_y_max;
    bool swap_xy;
    bool invert_x;
    bool invert_y;
    uint16_t z_threshold;
} xpt2046_handle_t;

/**
 * @brief Initialize XPT2046 resistive touch controller on an already-initialized SPI bus.
 */
esp_err_t xpt2046_init(xpt2046_handle_t *handle, spi_host_device_t host,
                       int cs_gpio, int irq_gpio, uint16_t width, uint16_t height);

/**
 * @brief Quick check of PENIRQ pin (no SPI traffic). Returns true if touched or IRQ unused.
 */
bool xpt2046_irq_active(const xpt2046_handle_t *handle);

/**
 * @brief Read filtered touch point over SPI. Caller must hold shared SPI mutex if bus is shared.
 */
bool xpt2046_read_touch(xpt2046_handle_t *handle, xpt2046_touch_point_t *point);

#endif // XPT2046_H
