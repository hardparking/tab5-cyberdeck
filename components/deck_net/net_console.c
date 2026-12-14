/*
 * A line-based command console over the deck's own USB serial (the same
 * port the boot log already prints to): configure Wi-Fi from a host
 * computer without touching the screen or keyboard.
 *
 *   wifi <ssid> <password>   join, and add to the saved networks; password
 *                            is the rest of the line (may itself contain
 *                            spaces), empty for an open network
 *   forget                   stop joining the current network at boot (it
 *                            stays in SETTINGS > NETWORKS)
 *   status                   the current state, network and address
 *
 * One line, Enter-terminated. Nothing here is a security boundary: anyone
 * with the USB cable already has the deck.
 */
#include "deck_net.h"
#include "deck_hal.h"

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static void trim(char *s)
{
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ')) s[--n] = 0;
}

static void console_task(void *arg)
{
    (void)arg;
    char line[256];
    for (;;) {
        if (!fgets(line, sizeof(line), stdin)) {
            vTaskDelay(pdMS_TO_TICKS(100)); /* no console attached (or not yet): don't spin */
            continue;
        }
        trim(line);
        char *p = line;
        while (*p == ' ') p++;
        if (!strncmp(p, "wifi ", 5)) {
            p += 5;
            while (*p == ' ') p++;
            char       *ssid = p;
            char       *sp   = strchr(p, ' ');
            const char *pass = "";
            if (sp) {
                *sp  = 0;
                pass = sp + 1;
                while (*pass == ' ') pass++;
            }
            if (*ssid) {
                /* net_connect edits the saved list, which SETTINGS also edits
                 * on the LVGL task: hold the LVGL lock so the two never race. */
                hal_lvgl_lock(0);
                net_connect(ssid, pass);
                hal_lvgl_unlock();
                printf("console: joining %s\n", ssid);
            }
        } else if (!strcmp(p, "forget")) {
            hal_lvgl_lock(0);
            net_forget();
            hal_lvgl_unlock();
            printf("console: forgot the current network (still in SETTINGS > NETWORKS)\n");
        } else if (!strcmp(p, "status")) {
            printf("console: %s  %s  %s\n", net_state_name(net_state()), net_ssid(), net_ip());
        } else if (*p) {
            printf("console: unknown command. wifi <ssid> <password> | forget | status\n");
        }
    }
}

void net_console_init(void) { xTaskCreate(console_task, "net_console", 4096, NULL, 2, NULL); }
