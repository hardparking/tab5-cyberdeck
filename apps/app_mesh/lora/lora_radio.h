/*
 * lora_radio: the SX1262 on the M-Bus LoRa-1262 module, as raw LoRa frames.
 *
 * One FreeRTOS task owns the module end to end: power-up through its I/O
 * expander (lora_power), finding which M-Bus pins the module's DIP switches
 * routed NSS and BUSY to, RadioLib bring-up, then a loop that polls the
 * radio's IRQ flags over SPI (DIO1 is not needed) for received frames, sends
 * queued frames, and samples the noise floor. Nothing else touches RadioLib;
 * every call below is a message to that task or a copy of its status, so
 * they are safe from any task (the LVGL one included).
 *
 * Tab5 pins: SPI2 with SCK G5, MOSI G18, MISO G19 (M-Bus 11/7/9). NSS is one
 * of M-Bus 20/21/23/24 (G4/G2/G47/G35) and BUSY one of 4/8/19/22
 * (G17/G45/G3/G48), set by SW1; both are found by probing at start.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    LORA_ST_OFF = 0,
    LORA_ST_POWERING,   /* expander + LDO + reset                    */
    LORA_ST_PROBING,    /* looking for NSS / BUSY                    */
    LORA_ST_READY,      /* configured and listening                  */
    LORA_ST_NO_MODULE,  /* no expander, or no SX126x on any NSS pin  */
    LORA_ST_FAULT,      /* RadioLib refused (detail has the code)    */
} lora_state_t;

typedef struct {
    double  freq_mhz;
    float   bw_khz;
    uint8_t sf;
    uint8_t cr;          /* 5..8 */
    int8_t  power_dbm;   /* SX1262: -9..22 */
    int8_t  hint_nss;    /* GPIO found last time, -1 = probe all */
    int8_t  hint_busy;
} lora_cfg_t;

typedef struct {
    lora_state_t state;
    char     detail[48];    /* one line for the UI: chip id, or why not */
    int8_t   pin_nss;       /* -1 until found */
    int8_t   pin_busy;      /* -1 = not found (fixed delays instead) */
    double   freq_mhz;
    uint32_t rx_frames;     /* CRC-good frames handed to the callback */
    uint32_t rx_errors;     /* CRC / header errors */
    uint32_t tx_frames;
    uint32_t tx_errors;
    float    noise_dbm;     /* smoothed RSSI while idle (0 = not yet) */
    float    last_rssi;
    float    last_snr;
    int64_t  last_rx_us;    /* esp_timer time of the last good frame, 0 = none */
} lora_status_t;

/* Called on the radio task for every CRC-good frame. Keep it short. */
typedef void (*lora_rx_cb_t)(const uint8_t *frame, size_t len, float rssi, float snr);

/* Power up and start listening with cfg. Idempotent while running (use
 * lora_radio_configure to change settings). */
void lora_radio_start(const lora_cfg_t *cfg, lora_rx_cb_t cb);

/* Retune / change modulation without powering down. */
void lora_radio_configure(const lora_cfg_t *cfg);

/* Queue one frame for transmit (after any frame being received finishes).
 * False if the radio is not READY or the queue is full. */
bool lora_radio_send(const uint8_t *frame, size_t len);

/* Stop listening, power the module down, end the task. */
void lora_radio_stop(void);

void lora_radio_status(lora_status_t *out);

#ifdef __cplusplus
}
#endif
