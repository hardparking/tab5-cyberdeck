/*
 * mesh_backend — see mesh_backend.h.
 *
 * This repo's ESP32-C6 is already brought up over esp-hosted/SDIO for Wi-Fi
 * (components/deck_net/net_tab5.c). NimBLE's bring-up shares that same SDIO
 * transport, and esp-hosted's BT init path ESP_ERROR_CHECKs internally, so
 * starting it while the C6 link is still coming up (or failed) can abort the
 * whole firmware. We wait for deck_net to resolve the link one way or the
 * other before ever touching nimble_port_init().
 */

#include "mesh_backend.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"

#include "nimble/nimble_port.h"

#include "app_state.h"
#include "settings.h"
#include "ble_transport.h"
#include "deck_net.h"

namespace {

const char* TAG = "mesh_backend";

volatile bool s_wanted  = false;   /* the app wants the link up right now      */
volatile bool s_up      = false;   /* NimBLE + ble_transport_start() succeeded  */
bool          s_started = false;   /* the bring-up task has been spawned once  */

void backend_task(void*)
{
    /* Wait for the Wi-Fi link to the C6 to resolve one way or another: up to
     * ~150 * 200ms = 30s. */
    net_state_t st = NET_STARTING;
    for (int i = 0; i < 150; i++) {
        st = net_state();
        if (st != NET_STARTING) break;
        vTaskDelay(pdMS_TO_TICKS(200));
    }

    if (st == NET_STARTING || st == NET_NO_RADIO) {
        ESP_LOGW(TAG, "C6 link not ready (state=%d); MESH needs a working radio", (int)st);
        app_state_set_conn(CONN_ERROR, "NO RADIO");
        vTaskDelete(NULL);
        return;
    }

    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_init failed: %d", (int)err);
        app_state_set_conn(CONN_ERROR, "BT INIT FAIL");
        vTaskDelete(NULL);
        return;
    }

    ble_transport_start();
    s_up = true;

    /* Disabled again while we were coming up — drop back down immediately. */
    if (!s_wanted) ble_transport_suspend();

    vTaskDelete(NULL);
}

}  // namespace

void mesh_backend_enable(void)
{
    s_wanted = true;

    if (!s_started) {
        s_started = true;
        app_state_init();
        settings_init();
        xTaskCreatePinnedToCore(backend_task, "mesh_backend", 4096, NULL, 4, NULL, 0);
        return;
    }

    if (s_up) ble_transport_resume();
}

void mesh_backend_disable(void)
{
    s_wanted = false;
    if (s_up) ble_transport_suspend();
}
