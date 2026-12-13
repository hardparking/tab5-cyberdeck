/*
 * lora_power: the Module13.2 LoRa-1262's own power and reset, which hang off
 * its M5IOE1 I/O expander (I2C 0x74 with SW2 A/B = 0/0) on the Tab5's system
 * I2C bus -- not off any Tab5 GPIO. Always driven through M5Stack's M5IOE1
 * library: days of hand-written register code made a healthy module look dead
 * (see the "M5Stack Fire + LoRa-1262 setup guide" doc).
 *
 * Kept in its own translation unit because M5IOE1.h defines Arduino-style
 * HIGH/LOW/INPUT/OUTPUT macros that must not leak into RadioLib code.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LORA_IOE_ADDR 0x74

/* Attach to the expander and run M5Stack's power-up: IO2 (SX1262 reset) low,
 * IO3 (RF switch bypass) high, IO5 (3.3 V LDO enable) low -> 25 ms -> IO5 high
 * -> 120 ms -> reset high -> 120 ms. All three push-pull (the open-drain
 * default never drives them high). Returns false if the expander is absent or
 * refuses; *detail gets a short reason. Blocks ~270 ms. */
bool lora_power_up(char *detail, int detail_cap);

/* Pulse the SX1262 reset line (IO2) low for 2 ms, then wait 20 ms. */
bool lora_power_reset(void);

/* Hold the radio in reset and switch its LDO off. Safe if never powered. */
void lora_power_down(void);

#ifdef __cplusplus
}
#endif
