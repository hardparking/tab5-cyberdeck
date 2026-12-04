/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 *
 * BMI270 accelerometer-only driver implementation.
 * Derived from the Bosch Sensortec BMI270 datasheet and BMI270 Sensor API
 * (BSD-3-Clause), and M5Unified's IMU_BMI270_Class (MIT) for the init
 * sequence shape.
 *
 * Uses espressif/i2c_bus for thread-safe I2C access.
 */

#include "drivers/imu_bmi270/m5tab5_bmi270.h"
#include "drivers/imu_bmi270/m5tab5_bmi270_config.inl"
#include "drivers/m5tab5_driver_common.h"

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <cstring>

static const char* TAG = "m5tab5.bmi270";

namespace m5::tab5 {

static esp_err_t bmi270_read_reg(i2c_bus_device_handle_t dev, uint8_t reg, uint8_t* buf, size_t len)
{
    return i2c_bus_read_bytes(dev, reg, len, buf);
}

static esp_err_t bmi270_write_reg(i2c_bus_device_handle_t dev, uint8_t reg, uint8_t val)
{
    return i2c_bus_write_bytes(dev, reg, 1, &val);
}

esp_err_t m5tab5_bmi270_init(const m5tab5_bmi270_config_t* cfg, m5tab5_bmi270_t* out)
{
    if (!cfg || !out || !cfg->bus) return ESP_ERR_INVALID_ARG;

    out->dev = nullptr;

    i2c_bus_device_handle_t dev = i2c_bus_device_create(cfg->bus, cfg->i2c_addr, cfg->freq_hz);
    if (!dev) {
        ESP_LOGE(TAG, "i2c_bus_device_create failed (addr=0x%02X)", cfg->i2c_addr);
        return ESP_ERR_NO_MEM;
    }

    /* The first read after power-up can be stale; read CHIP_ID twice. */
    uint8_t chip_id = 0;
    esp_err_t err   = bmi270_read_reg(dev, BMI270_REG_CHIP_ID, &chip_id, 1);
    if (err == ESP_OK) err = bmi270_read_reg(dev, BMI270_REG_CHIP_ID, &chip_id, 1);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "no ACK from BMI270 at 0x%02X (%s)", cfg->i2c_addr, esp_err_to_name(err));
        i2c_bus_device_delete(&dev);
        return ESP_ERR_NOT_FOUND;
    }
    if (chip_id != BMI270_CHIP_ID) {
        ESP_LOGE(TAG, "BMI270 chip ID mismatch: 0x%02X (expected 0x%02X)", chip_id, BMI270_CHIP_ID);
        i2c_bus_device_delete(&dev);
        return ESP_ERR_NOT_FOUND;
    }

    /* The reset-through-config-upload sequence has shown occasional
     * marginal timing failures on real hardware (likely from other tasks'
     * traffic on this shared I2C bus landing between steps); retry the
     * whole sequence with a fresh soft reset rather than chase an exact
     * timing margin. */
    bool ready = false;
    for (int attempt = 0; !ready && attempt < 5; attempt++) {
        if (attempt > 0) ESP_LOGW(TAG, "retrying BMI270 init (attempt %d)", attempt + 1);

        err = bmi270_write_reg(dev, BMI270_REG_CMD, BMI270_CMD_SOFT_RESET);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "soft reset failed (%s)", esp_err_to_name(err));
            continue;
        }
        vTaskDelay(pdMS_TO_TICKS(2));

        /* BMI270 quirk: a power-on or soft reset leaves the serial
         * interface in a state where it needs one dummy register read
         * before it will accept further I2C access (documented behavior of
         * this chip family; Bosch's own reference driver does the same
         * dummy read after bmi2_soft_reset). Without this, the very next
         * write fails with ESP_ERR_INVALID_STATE. */
        uint8_t dummy = 0;
        bmi270_read_reg(dev, BMI270_REG_CHIP_ID, &dummy, 1);
        vTaskDelay(pdMS_TO_TICKS(2));

        /* Advanced power save must be off for the config burst upload. */
        err = bmi270_write_reg(dev, BMI270_REG_PWR_CONF, 0x00);
        if (err == ESP_OK) err = bmi270_write_reg(dev, BMI270_REG_INIT_CTRL, 0x00);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "pre-init config failed (%s)", esp_err_to_name(err));
            continue;
        }
        vTaskDelay(pdMS_TO_TICKS(1));

        /* Upload the 8 KB feature-engine config in 256-byte chunks: write
         * the target address (in 16-bit words) to INIT_ADDR_0/1 as two
         * separate single-byte writes (not one 2-byte burst -- matching
         * Bosch's own reference driver exactly, since this chip has proven
         * sensitive to small deviations from it), then the chunk. */
        static_assert(sizeof(bmi270_config_file) == 8192, "BMI270 config blob must be 8192 bytes");
        bool upload_ok = true;
        for (size_t i = 0; i < sizeof(bmi270_config_file); i += 256) {
            uint16_t word_addr = (uint16_t)(i / 2);
            err = bmi270_write_reg(dev, BMI270_REG_INIT_ADDR_0, (uint8_t)(word_addr & 0x0F));
            if (err == ESP_OK) err = bmi270_write_reg(dev, BMI270_REG_INIT_ADDR_1, (uint8_t)(word_addr >> 4));
            if (err == ESP_OK) err = i2c_bus_write_bytes(dev, BMI270_REG_INIT_DATA, 256, &bmi270_config_file[i]);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "config upload failed at offset %u (%s)", (unsigned)i, esp_err_to_name(err));
                upload_ok = false;
                break;
            }
        }
        if (!upload_ok) continue;

        err = bmi270_write_reg(dev, BMI270_REG_INIT_CTRL, 0x01);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "INIT_CTRL=1 failed (%s)", esp_err_to_name(err));
            continue;
        }

        for (int tries = 0; tries < 30; tries++) {
            vTaskDelay(pdMS_TO_TICKS(10));
            uint8_t status = 0;
            err            = bmi270_read_reg(dev, BMI270_REG_INTERNAL_STATUS, &status, 1);
            if (err == ESP_OK && (status & 0x0F) == 0x01) {
                ready = true;
                break;
            }
        }
        if (!ready) ESP_LOGW(TAG, "config never reported ready (INTERNAL_STATUS)");
    }
    if (!ready) {
        ESP_LOGE(TAG, "BMI270 init failed after retries");
        i2c_bus_device_delete(&dev);
        return ESP_ERR_TIMEOUT;
    }

    /* Accelerometer only: 100 Hz, normal filter, performance mode, +-2 g. */
    err = bmi270_write_reg(dev, BMI270_REG_PWR_CTRL, 0x04);
    if (err == ESP_OK) err = bmi270_write_reg(dev, BMI270_REG_ACC_CONF, 0xA8);
    if (err == ESP_OK) err = bmi270_write_reg(dev, BMI270_REG_ACC_RANGE, 0x00);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "accel enable failed (%s)", esp_err_to_name(err));
        i2c_bus_device_delete(&dev);
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(20)); /* first sample */

    ESP_LOGI(TAG, "BMI270 ready (accel 100 Hz, +-2 g)");
    out->dev = dev;
    return ESP_OK;
}

void m5tab5_bmi270_deinit(m5tab5_bmi270_t* dev)
{
    if (!dev) return;
    if (dev->dev) i2c_bus_device_delete(&dev->dev);
}

esp_err_t m5tab5_bmi270_read_accel_raw(const m5tab5_bmi270_t* dev, int16_t* x, int16_t* y, int16_t* z)
{
    if (!dev || !dev->dev || !x || !y || !z) return ESP_ERR_INVALID_ARG;
    uint8_t b[6]  = {};
    esp_err_t err = bmi270_read_reg(dev->dev, BMI270_REG_ACC_X_LSB, b, sizeof(b));
    if (err != ESP_OK) return err;
    *x = (int16_t)((uint16_t)b[0] | ((uint16_t)b[1] << 8));
    *y = (int16_t)((uint16_t)b[2] | ((uint16_t)b[3] << 8));
    *z = (int16_t)((uint16_t)b[4] | ((uint16_t)b[5] << 8));
    return ESP_OK;
}

}  // namespace m5::tab5
