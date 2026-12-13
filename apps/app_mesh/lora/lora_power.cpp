/*
 * lora_power — see lora_power.h. The sequence matches M5Stack's own drivers
 * (M5PaperMono-UserDemo main/hal/hal_lora.cpp, meshtastic-cores3's variant)
 * and the Fire run that proved the module on 2026-12-12.
 */
#include "lora_power.h"

#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"

#include "M5IOE1.h"

#include "deck_hal.h"

namespace {

const char *TAG = "lora_power";

constexpr uint8_t IOE_RST    = M5IOE1_PIN_2; /* SX1262 NRESET, active low */
constexpr uint8_t IOE_BYPASS = M5IOE1_PIN_3; /* RF switch supply           */
constexpr uint8_t IOE_PWR    = M5IOE1_PIN_5; /* 3.3 V LDO enable           */

M5IOE1 s_ioe;
bool   s_attached = false;

bool out_pushpull(uint8_t pin, uint8_t level)
{
    m5ioe1_err_t err = M5IOE1_OK;
    s_ioe.pinModeWithRes(pin, OUTPUT, &err);
    if (err != M5IOE1_OK) return false;
    if (s_ioe.setDriveMode(pin, M5IOE1_DRIVE_PUSHPULL) != M5IOE1_OK) return false;
    s_ioe.digitalWriteWithRes(pin, level, &err);
    return err == M5IOE1_OK;
}

bool write(uint8_t pin, uint8_t level)
{
    m5ioe1_err_t err = M5IOE1_OK;
    s_ioe.digitalWriteWithRes(pin, level, &err);
    return err == M5IOE1_OK;
}

}  // namespace

bool lora_power_up(char *detail, int detail_cap)
{
    if (!s_attached) {
        auto bus = (i2c_master_bus_handle_t)hal_tab5_sys_i2c();
        if (!bus) {
            snprintf(detail, detail_cap, "NO SYSTEM I2C BUS");
            return false;
        }
        /* The module's 5 V comes over the M-Bus; DECK//OS turns EXT5V on at
         * boot, but nothing guarantees it stayed on. */
        hal_ext5v(true);
        m5ioe1_err_t err = s_ioe.begin(bus, LORA_IOE_ADDR, M5IOE1_I2C_FREQ_100K, M5IOE1_INT_MODE_DISABLED);
        if (err != M5IOE1_OK) {
            ESP_LOGW(TAG, "M5IOE1 begin @0x%02X failed: %d", LORA_IOE_ADDR, (int)err);
            snprintf(detail, detail_cap, "NO MODULE (I2C 0x%02X)", LORA_IOE_ADDR);
            return false;
        }
        s_attached = true;
        ESP_LOGI(TAG, "M5IOE1 attached @0x%02X", LORA_IOE_ADDR);
    }

    bool ok = out_pushpull(IOE_RST, LOW) && out_pushpull(IOE_BYPASS, HIGH) && out_pushpull(IOE_PWR, LOW);
    if (!ok) {
        snprintf(detail, detail_cap, "EXPANDER WRITE FAILED");
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(25));
    ok = write(IOE_PWR, HIGH);
    vTaskDelay(pdMS_TO_TICKS(120));
    ok = ok && write(IOE_RST, HIGH);
    vTaskDelay(pdMS_TO_TICKS(120));
    if (!ok) {
        snprintf(detail, detail_cap, "EXPANDER WRITE FAILED");
        return false;
    }
    ESP_LOGI(TAG, "module powered (LDO on, reset released)");
    return true;
}

bool lora_power_reset(void)
{
    if (!s_attached) return false;
    bool ok = write(IOE_RST, LOW);
    vTaskDelay(pdMS_TO_TICKS(2));
    ok = write(IOE_RST, HIGH) && ok;
    vTaskDelay(pdMS_TO_TICKS(20));
    return ok;
}

void lora_power_down(void)
{
    if (!s_attached) return;
    write(IOE_RST, LOW);
    write(IOE_PWR, LOW);
    ESP_LOGI(TAG, "module powered down");
}
