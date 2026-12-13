/*
 * lora_radio — see lora_radio.h.
 *
 * Bring-up follows what worked on the M5Stack Fire (2026-12-12): expander
 * power-up first, then find NSS by reading the SX126x version string on each
 * candidate pin, then find BUSY by watching which candidate pulses during a
 * calibration, then RadioLib with TCXO 3.0 V on DIO3, the LDO regulator, DIO2
 * as the RF switch and a 140 mA current limit (M5Stack's driver settings).
 * The Fire showed the switch-to-pin order does not follow M5Stack's tables,
 * so the pins are probed rather than assumed; the last good pair is tried
 * first (lora_cfg_t hints) and kept by the caller.
 */
#include "lora_radio.h"

#include <math.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_random.h"
#include "esp_timer.h"

#include <RadioLib.h>
#include "hal/ESP-IDF/EspHal.h"

#include "lora_ota.h"
#include "lora_power.h"

namespace {

const char *TAG = "lora_radio";

constexpr int PIN_SCK  = 5;   /* M-Bus 11 */
constexpr int PIN_MOSI = 18;  /* M-Bus 7  */
constexpr int PIN_MISO = 19;  /* M-Bus 9  */
constexpr int NSS_CAND[]  = {4, 2, 47, 35};  /* M-Bus 20, 21, 23, 24 (SW1 1-4) */
constexpr int BUSY_CAND[] = {17, 45, 3, 48}; /* M-Bus 4, 8, 19, 22   (SW1 5-8) */
constexpr int N_NSS  = sizeof(NSS_CAND) / sizeof(NSS_CAND[0]);
constexpr int N_BUSY = sizeof(BUSY_CAND) / sizeof(BUSY_CAND[0]);

constexpr uint32_t SPI_HZ         = 2000000;
constexpr float    CURRENT_LIMIT  = 140.0f;
constexpr uint32_t RX_FLAGS       = RADIOLIB_IRQ_RX_DEFAULT_FLAGS | (1UL << RADIOLIB_IRQ_PREAMBLE_DETECTED);
constexpr uint32_t BUSY_RX_BITS   = RADIOLIB_SX126X_IRQ_PREAMBLE_DETECTED | RADIOLIB_SX126X_IRQ_HEADER_VALID;
constexpr int      POLL_MS        = 15;
constexpr int64_t  NOISE_EVERY_US = 2000000;

enum CmdKind : uint8_t { CMD_CONFIG, CMD_SEND, CMD_STOP };
struct Cmd {
    CmdKind    kind;
    uint8_t    len;
    lora_cfg_t cfg;
    uint8_t    frame[LORA_MAX_FRAME];
};

/* Command queue + status: created once, live for the firmware's lifetime. */
QueueHandle_t     s_q      = nullptr;
SemaphoreHandle_t s_mtx    = nullptr;
TaskHandle_t volatile s_task = nullptr;
lora_status_t     s_status = {};
lora_rx_cb_t      s_cb     = nullptr;

/* Radio-task-only state. */
EspHal *s_hal   = nullptr;
Module *s_mod   = nullptr;
SX1262 *s_radio = nullptr;
lora_cfg_t s_cfg = {};

void set_state(lora_state_t st, const char *detail)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_status.state = st;
    if (detail) {
        strncpy(s_status.detail, detail, sizeof(s_status.detail) - 1);
        s_status.detail[sizeof(s_status.detail) - 1] = 0;
    }
    xSemaphoreGive(s_mtx);
}

/* ---- raw SPI, before RadioLib knows the pins ---- */

void raw_xfer(int nss, uint8_t *out, uint8_t *in, size_t n)
{
    s_hal->spiBeginTransaction();
    gpio_set_level((gpio_num_t)nss, 0);
    s_hal->spiTransfer(out, n, in);
    gpio_set_level((gpio_num_t)nss, 1);
    s_hal->spiEndTransaction();
}

/* ReadRegister(0x0320): "SX1261 V2D 2D02" on a healthy SX1262 too. */
bool read_version(int nss, char out[17])
{
    uint8_t tx[4 + 16] = {0x1D, 0x03, 0x20, 0x00};
    uint8_t rx[sizeof(tx)] = {0};
    raw_xfer(nss, tx, rx, sizeof(tx));
    memcpy(out, rx + 4, 16);
    out[16] = 0;
    for (int i = 0; i < 16; i++)
        if (out[i] && (out[i] < 0x20 || out[i] > 0x7e)) out[i] = '?';
    return strncmp(out, "SX126", 5) == 0;
}

void output_high(int pin)
{
    gpio_config_t c = {};
    c.pin_bit_mask  = 1ULL << pin;
    c.mode          = GPIO_MODE_OUTPUT;
    gpio_config(&c);
    gpio_set_level((gpio_num_t)pin, 1);
}

void input_pulldown(int pin)
{
    gpio_config_t c = {};
    c.pin_bit_mask  = 1ULL << pin;
    c.mode          = GPIO_MODE_INPUT;
    c.pull_down_en  = GPIO_PULLDOWN_ENABLE;
    gpio_config(&c);
}

int find_nss(int hint, char version[17])
{
    for (int p : NSS_CAND) output_high(p);
    vTaskDelay(pdMS_TO_TICKS(5));
    if (hint >= 0 && read_version(hint, version)) return hint;
    for (int p : NSS_CAND) {
        if (p == hint) continue;
        if (read_version(p, version)) return p;
        ESP_LOGI(TAG, "NSS G%d: no SX126x (\"%s\")", p, version);
    }
    return -1;
}

/* BUSY rises for the few ms a full calibration takes (after a 5 ms TCXO
 * start-up), then falls; the unselected candidates float, held low here. */
int find_busy(int nss)
{
    for (int p : BUSY_CAND)
        if (p != nss) input_pulldown(p);
    esp_rom_delay_us(200);

    uint8_t tcxo[] = {0x97, 0x06, 0x00, 0x01, 0x40}; /* SetDIO3AsTcxoCtrl 3.0 V, 5 ms */
    uint8_t calib[] = {0x89, 0x7F};                  /* Calibrate all blocks       */
    uint8_t rx[8];
    raw_xfer(nss, tcxo, rx, sizeof(tcxo));
    vTaskDelay(pdMS_TO_TICKS(10));

    bool was_low[N_BUSY], saw_high[N_BUSY] = {};
    for (int i = 0; i < N_BUSY; i++) was_low[i] = gpio_get_level((gpio_num_t)BUSY_CAND[i]) == 0;
    raw_xfer(nss, calib, rx, sizeof(calib));
    int64_t t0 = esp_timer_get_time();
    while (esp_timer_get_time() - t0 < 30000) {
        for (int i = 0; i < N_BUSY; i++)
            if (gpio_get_level((gpio_num_t)BUSY_CAND[i])) saw_high[i] = true;
        esp_rom_delay_us(20);
    }
    int found = -1;
    for (int i = 0; i < N_BUSY; i++) {
        bool low_after = gpio_get_level((gpio_num_t)BUSY_CAND[i]) == 0;
        ESP_LOGI(TAG, "BUSY G%d: before %d, pulsed %d, after %d", BUSY_CAND[i], was_low[i] ? 0 : 1, saw_high[i] ? 1 : 0,
                 low_after ? 0 : 1);
        if (was_low[i] && saw_high[i] && low_after && found < 0) found = BUSY_CAND[i];
    }
    return found;
}

/* ---- RadioLib ---- */

int16_t radio_begin(void)
{
    ConfigLoRa_t c;
    c.frequency       = (uint32_t)llround(s_cfg.freq_mhz * 1e6);
    c.bandwidth       = (uint32_t)lroundf(s_cfg.bw_khz * 1000.0f);
    c.spreadingFactor = s_cfg.sf;
    c.codingRate      = s_cfg.cr;
    c.syncWord        = LORA_SYNC_WORD;
    c.power           = s_cfg.power_dbm;
    c.preambleLength  = LORA_PREAMBLE_LEN;
    int16_t st = s_radio->begin(c);
    if (st == RADIOLIB_ERR_NONE) st = s_radio->setDio2AsRfSwitch(true);
    if (st == RADIOLIB_ERR_NONE) st = s_radio->setCurrentLimit(CURRENT_LIMIT);
    if (st == RADIOLIB_ERR_NONE) st = s_radio->startReceive(RADIOLIB_SX126X_RX_TIMEOUT_INF, RX_FLAGS, RADIOLIB_IRQ_RX_DEFAULT_MASK, 0);
    return st;
}

void teardown(void)
{
    if (s_radio) s_radio->sleep();
    delete s_radio;
    delete s_mod;
    s_radio = nullptr;
    s_mod   = nullptr;
    if (s_hal) s_hal->term();
    delete s_hal;
    s_hal = nullptr;
    lora_power_down();
}

bool bring_up(void)
{
    char detail[48];
    set_state(LORA_ST_POWERING, "POWERING MODULE");
    if (!lora_power_up(detail, sizeof(detail))) {
        set_state(LORA_ST_NO_MODULE, detail);
        return false;
    }

    set_state(LORA_ST_PROBING, "FINDING PINS");
    s_hal = new EspHal(PIN_SCK, PIN_MISO, PIN_MOSI, SPI2_HOST, SPI_HZ);
    if (s_hal->init() != RADIOLIB_ERR_NONE) {
        set_state(LORA_ST_FAULT, "SPI2 INIT FAILED");
        return false;
    }

    char version[17] = {};
    int  nss = find_nss(s_cfg.hint_nss, version);
    if (nss < 0) {
        ESP_LOGW(TAG, "no SX126x answered on any NSS candidate");
        set_state(LORA_ST_NO_MODULE, "NO RADIO ON SPI (CHECK SW1)");
        return false;
    }
    ESP_LOGI(TAG, "NSS = G%d, chip \"%s\"", nss, version);
    int busy = find_busy(nss);
    if (busy < 0) ESP_LOGW(TAG, "no BUSY line found (SW1 5-8?); RadioLib will use fixed delays");
    else ESP_LOGI(TAG, "BUSY = G%d", busy);

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_status.pin_nss  = (int8_t)nss;
    s_status.pin_busy = (int8_t)busy;
    xSemaphoreGive(s_mtx);

    lora_power_reset(); /* drop the probe's TCXO/calibration state */

    s_mod   = new Module(s_hal, nss, RADIOLIB_NC, RADIOLIB_NC, busy >= 0 ? busy : RADIOLIB_NC);
    s_radio = new SX1262(s_mod);
    s_radio->tcxoVoltage     = Voltage3V0;
    s_radio->useRegulatorLDO = true;
    int16_t st = radio_begin();
    if (st != RADIOLIB_ERR_NONE) {
        ESP_LOGE(TAG, "RadioLib begin failed: %d", st);
        char d[48];
        snprintf(d, sizeof(d), "RADIO INIT ERROR %d", st);
        set_state(LORA_ST_FAULT, d);
        return false;
    }

    char d[48];
    snprintf(d, sizeof(d), "%s", version);
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_status.freq_mhz = s_cfg.freq_mhz;
    xSemaphoreGive(s_mtx);
    set_state(LORA_ST_READY, d);
    ESP_LOGI(TAG, "listening %.3f MHz BW%.1f SF%u CR4/%u %d dBm", s_cfg.freq_mhz, s_cfg.bw_khz, s_cfg.sf, s_cfg.cr,
             s_cfg.power_dbm);
    return true;
}

void restart_rx(void)
{
    s_radio->startReceive(RADIOLIB_SX126X_RX_TIMEOUT_INF, RX_FLAGS, RADIOLIB_IRQ_RX_DEFAULT_MASK, 0);
}

void handle_rx(uint32_t irq)
{
    uint8_t buf[LORA_MAX_FRAME];
    size_t  len = s_radio->getPacketLength();
    if (len > sizeof(buf)) len = sizeof(buf);
    int16_t st   = s_radio->readData(buf, len);
    float   rssi = s_radio->getRSSI();
    float   snr  = s_radio->getSNR();
    restart_rx();

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (st == RADIOLIB_ERR_NONE && len > 0) {
        s_status.rx_frames++;
        s_status.last_rssi  = rssi;
        s_status.last_snr   = snr;
        s_status.last_rx_us = esp_timer_get_time();
    } else {
        s_status.rx_errors++;
    }
    xSemaphoreGive(s_mtx);

    if (st == RADIOLIB_ERR_NONE && len > 0) {
        ESP_LOGD(TAG, "rx %u bytes rssi %.1f snr %.1f", (unsigned)len, rssi, snr);
        if (s_cb) s_cb(buf, len, rssi, snr);
    } else {
        ESP_LOGD(TAG, "rx error %d (irq 0x%04lx)", st, (unsigned long)irq);
    }
}

/* Hold a send while a frame is arriving (preamble or header seen, no RX_DONE
 * yet), up to 2 s; then transmit and poll TX_DONE. */
void do_send(const Cmd &c)
{
    int64_t t0 = esp_timer_get_time();
    for (;;) {
        uint32_t irq = s_radio->getIrqFlags();
        if (irq & (RADIOLIB_SX126X_IRQ_RX_DONE | RADIOLIB_SX126X_IRQ_CRC_ERR | RADIOLIB_SX126X_IRQ_HEADER_ERR)) {
            handle_rx(irq);
            continue;
        }
        if (!(irq & BUSY_RX_BITS) || esp_timer_get_time() - t0 > 2000000) break;
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
    /* small random backoff so two decks keyed together don't collide */
    vTaskDelay(pdMS_TO_TICKS(esp_random() % 120));

    s_radio->standby();
    int16_t st = s_radio->startTransmit(c.frame, c.len);
    bool    ok = false;
    if (st == RADIOLIB_ERR_NONE) {
        int64_t toa_us   = (int64_t)s_radio->getTimeOnAir(c.len);
        int64_t deadline = esp_timer_get_time() + toa_us * 2 + 1000000;
        while (esp_timer_get_time() < deadline) {
            uint32_t irq = s_radio->getIrqFlags();
            if (irq & RADIOLIB_SX126X_IRQ_TX_DONE) { ok = true; break; }
            if (irq & RADIOLIB_SX126X_IRQ_TIMEOUT) break;
            vTaskDelay(pdMS_TO_TICKS(5));
        }
        s_radio->finishTransmit();
        ESP_LOGI(TAG, "tx %u bytes %s (airtime %lld ms)", c.len, ok ? "ok" : "FAILED", toa_us / 1000);
    } else {
        ESP_LOGW(TAG, "startTransmit failed: %d", st);
    }
    restart_rx();

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (ok) s_status.tx_frames++;
    else s_status.tx_errors++;
    xSemaphoreGive(s_mtx);
}

void sample_noise(void)
{
    uint32_t irq = s_radio->getIrqFlags();
    if (irq & BUSY_RX_BITS) return; /* a frame is arriving: not noise */
    float r = s_radio->getRSSI(false);
    if (!(r < 0 && r > -160)) return;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_status.noise_dbm = s_status.noise_dbm == 0 ? r : s_status.noise_dbm * 0.8f + r * 0.2f;
    xSemaphoreGive(s_mtx);
}

void radio_task(void *)
{
    bool    up         = bring_up();
    int64_t last_noise = 0;
    Cmd    *c          = new Cmd;

    for (;;) {
        if (xQueueReceive(s_q, c, pdMS_TO_TICKS(POLL_MS)) == pdTRUE) {
            if (c->kind == CMD_STOP) break;
            if (c->kind == CMD_CONFIG) {
                s_cfg = c->cfg;
                if (up) {
                    int16_t st = radio_begin();
                    if (st != RADIOLIB_ERR_NONE) {
                        char d[48];
                        snprintf(d, sizeof(d), "RADIO CONFIG ERROR %d", st);
                        set_state(LORA_ST_FAULT, d);
                        up = false;
                    } else {
                        xSemaphoreTake(s_mtx, portMAX_DELAY);
                        s_status.freq_mhz  = s_cfg.freq_mhz;
                        s_status.noise_dbm = 0;
                        xSemaphoreGive(s_mtx);
                        ESP_LOGI(TAG, "retuned %.3f MHz BW%.1f SF%u CR4/%u", s_cfg.freq_mhz, s_cfg.bw_khz, s_cfg.sf,
                                 s_cfg.cr);
                    }
                }
            } else if (c->kind == CMD_SEND && up) {
                do_send(*c);
            }
            continue;
        }
        if (!up) continue;

        uint32_t irq = s_radio->getIrqFlags();
        if (irq & (RADIOLIB_SX126X_IRQ_RX_DONE | RADIOLIB_SX126X_IRQ_CRC_ERR | RADIOLIB_SX126X_IRQ_HEADER_ERR)) {
            handle_rx(irq);
            continue;
        }
        int64_t now = esp_timer_get_time();
        if (now - last_noise > NOISE_EVERY_US) {
            last_noise = now;
            sample_noise();
        }
    }

    delete c;
    teardown();
    set_state(LORA_ST_OFF, "OFF");
    s_task = nullptr;
    vTaskDelete(nullptr);
}

void ensure_init(void)
{
    if (s_mtx) return;
    s_mtx = xSemaphoreCreateMutex();
    s_q   = xQueueCreate(4, sizeof(Cmd));
    s_status.pin_nss  = -1;
    s_status.pin_busy = -1;
    strcpy(s_status.detail, "OFF");
}

}  // namespace

void lora_radio_start(const lora_cfg_t *cfg, lora_rx_cb_t cb)
{
    ensure_init();
    if (s_task) return;
    s_cfg = *cfg;
    s_cb  = cb;
    xQueueReset(s_q);
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    lora_status_t fresh = {};
    fresh.pin_nss  = -1;
    fresh.pin_busy = -1;
    s_status       = fresh;
    xSemaphoreGive(s_mtx);
    /* RadioLib frames and the Cmd copy live on the heap/stack here; 6 KB is
     * comfortable for RadioLib's SPI paths plus one 255-byte frame. */
    TaskHandle_t t = nullptr;
    xTaskCreate(radio_task, "lora_radio", 6144, nullptr, 5, &t);
    s_task = t;
}

void lora_radio_configure(const lora_cfg_t *cfg)
{
    ensure_init();
    if (!s_task) return;
    Cmd *c  = new Cmd;
    c->kind = CMD_CONFIG;
    c->len  = 0;
    c->cfg  = *cfg;
    xQueueSend(s_q, c, pdMS_TO_TICKS(100));
    delete c;
}

bool lora_radio_send(const uint8_t *frame, size_t len)
{
    ensure_init();
    if (!s_task || len == 0 || len > LORA_MAX_FRAME) return false;
    lora_status_t st;
    lora_radio_status(&st);
    if (st.state != LORA_ST_READY) return false;
    Cmd *c  = new Cmd;
    c->kind = CMD_SEND;
    c->len  = (uint8_t)len;
    memcpy(c->frame, frame, len);
    bool ok = xQueueSend(s_q, c, 0) == pdTRUE;
    delete c;
    return ok;
}

void lora_radio_stop(void)
{
    ensure_init();
    if (!s_task) return;
    Cmd *c  = new Cmd;
    c->kind = CMD_STOP;
    c->len  = 0;
    xQueueSendToFront(s_q, c, portMAX_DELAY);
    delete c;
    /* Wait for the task to power the module down and exit, so a start right
     * after this one is not swallowed by the still-running task. A transmit
     * in flight can take a few seconds at the slow presets. */
    for (int i = 0; i < 400 && s_task; i++) vTaskDelay(pdMS_TO_TICKS(20));
    if (s_task) ESP_LOGW(TAG, "radio task still stopping");
}

void lora_radio_status(lora_status_t *out)
{
    ensure_init();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    *out = s_status;
    xSemaphoreGive(s_mtx);
}
