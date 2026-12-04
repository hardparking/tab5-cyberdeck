/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 *
 * BMI270 6-axis IMU driver for m5_tab5_component, accelerometer only -- no
 * gyro, FIFO or interrupts. Enough to tell which way the deck is tilted for
 * screen auto-rotation, nothing more.
 *
 * Uses espressif/i2c_bus (the same SYS I2C bus as other built-in
 * peripherals).
 *
 * Tab5 hardware:
 *   I2C address : 0x68
 *
 * The BMI270 reports no valid accelerometer data until an 8192-byte
 * feature-engine configuration is uploaded into its internal RAM at init
 * (see m5tab5_bmi270_config.inl) -- a quirk this chip has that simpler
 * accelerometers don't.
 *
 * Reference: Bosch Sensortec BMI270 datasheet and BMI270 Sensor API.
 */
#pragma once

#include <cstdint>
#include "esp_err.h"
#include "i2c_bus.h"

namespace m5::tab5 {

constexpr uint8_t BMI270_I2C_ADDR_TAB5 = 0x68;
constexpr uint8_t BMI270_CHIP_ID       = 0x24;
constexpr int32_t BMI270_ACC_LSB_PER_G = 16384;  ///< +-2 g range, set by init

constexpr uint8_t BMI270_REG_CHIP_ID         = 0x00;
constexpr uint8_t BMI270_REG_ERR_REG         = 0x02;
constexpr uint8_t BMI270_REG_ACC_X_LSB       = 0x0C;  ///< 6 bytes X,Y,Z little-endian int16
constexpr uint8_t BMI270_REG_INTERNAL_STATUS = 0x21;  ///< bits[3:0] == 0x01 -> init OK
constexpr uint8_t BMI270_REG_ACC_CONF        = 0x40;
constexpr uint8_t BMI270_REG_ACC_RANGE       = 0x41;
constexpr uint8_t BMI270_REG_INIT_CTRL       = 0x59;
constexpr uint8_t BMI270_REG_INIT_ADDR_0     = 0x5B;  ///< word address bits [3:0] (low nibble only)
constexpr uint8_t BMI270_REG_INIT_ADDR_1     = 0x5C;  ///< word address bits [11:4]
constexpr uint8_t BMI270_REG_INIT_DATA       = 0x5E;
constexpr uint8_t BMI270_REG_PWR_CONF        = 0x7C;
constexpr uint8_t BMI270_REG_PWR_CTRL        = 0x7D;
constexpr uint8_t BMI270_REG_CMD             = 0x7E;
constexpr uint8_t BMI270_CMD_SOFT_RESET      = 0xB6;

struct m5tab5_bmi270_config_t {
    i2c_bus_handle_t bus = nullptr;
    uint8_t i2c_addr     = BMI270_I2C_ADDR_TAB5;
    uint32_t freq_hz     = 400000;
};

struct m5tab5_bmi270_t {
    i2c_bus_device_handle_t dev = nullptr;
};

/**
 * @brief  Initialize the BMI270 on the given I2C bus: checks the chip ID,
 *         soft-resets, uploads the 8 KB feature-engine config, waits for
 *         INTERNAL_STATUS to report OK, then enables the accelerometer only
 *         (100 Hz, +-2 g). Gyro, FIFO, interrupts and aux stay off.
 *
 * @param  cfg  Configuration (bus handle, address).
 * @param  out  Caller-allocated handle; filled on success.
 * @return ESP_OK on success, ESP_ERR_NOT_FOUND if the chip ID doesn't match,
 *         ESP_ERR_TIMEOUT if the config never reports ready, or an I2C
 *         error. The device handle is released on any failure.
 */
esp_err_t m5tab5_bmi270_init(const m5tab5_bmi270_config_t* cfg, m5tab5_bmi270_t* out);

/**
 * @brief  Release the I2C device resources acquired by m5tab5_bmi270_init().
 */
void m5tab5_bmi270_deinit(m5tab5_bmi270_t* dev);

/**
 * @brief  Read the raw chip-frame accelerometer counts (BMI270_ACC_LSB_PER_G
 *         counts per g on each axis).
 */
esp_err_t m5tab5_bmi270_read_accel_raw(const m5tab5_bmi270_t* dev, int16_t* x, int16_t* y, int16_t* z);

}  // namespace m5::tab5
