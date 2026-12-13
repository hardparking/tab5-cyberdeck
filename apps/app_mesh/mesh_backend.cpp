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
#include "lora_transport.h"

namespace {

const char* TAG = "mesh_backend";

volatile bool s_wanted  = false;   /* the app wants the link up right now      */
bool          s_inited  = false;   /* app_state + settings loaded               */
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
        if (mesh_backend_source() == MESH_SRC_BLE) app_state_set_conn(CONN_ERROR, "NO RADIO");
        vTaskDelete(NULL);
        return;
    }

    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_init failed: %d", (int)err);
        if (mesh_backend_source() == MESH_SRC_BLE) app_state_set_conn(CONN_ERROR, "BT INIT FAIL");
        vTaskDelete(NULL);
        return;
    }

    ble_transport_start();
    s_up = true;

    /* Disabled again (or switched to the built-in LoRa radio) while we were
     * coming up — drop back down immediately. */
    if (!s_wanted || mesh_backend_source() != MESH_SRC_BLE) ble_transport_suspend();

    vTaskDelete(NULL);
}

}  // namespace

void mesh_backend_enable(void)
{
    s_wanted = true;
    if (!s_inited) {
        s_inited = true;
        app_state_init();
        settings_init();
    }

    if (mesh_backend_source() == MESH_SRC_LORA) {
        /* The built-in radio needs neither the C6 nor NimBLE. */
        if (s_up) ble_transport_suspend();
        lora_transport_start();
        return;
    }

    lora_transport_stop();
    if (!s_started) {
        s_started = true;
        app_state_set_conn(CONN_BOOT, "BOOT");
        xTaskCreatePinnedToCore(backend_task, "mesh_backend", 4096, NULL, 4, NULL, 0);
        return;
    }

    if (s_up) ble_transport_resume();
}

void mesh_backend_disable(void)
{
    s_wanted = false;
    if (s_up) ble_transport_suspend();
    lora_transport_stop();
}

mesh_source_t mesh_backend_source(void)
{
    mesh_lora_cfg_t c;
    settings_get_lora(&c);
    return c.source == MESH_SRC_LORA ? MESH_SRC_LORA : MESH_SRC_BLE;
}

void mesh_backend_set_source(mesh_source_t src)
{
    mesh_lora_cfg_t c;
    settings_get_lora(&c);
    if (c.source == (uint8_t)src) return;
    c.source = (uint8_t)src;
    settings_set_lora(&c);

    app_state_clear_nodes();
    app_state_set_myinfo(0, "", "");
    if (s_wanted) mesh_backend_enable();
}

bool mesh_backend_can_send(void)
{
    if (mesh_backend_source() == MESH_SRC_LORA) return lora_transport_can_send();
    app_snapshot_t snap;
    app_state_snapshot(&snap);
    return snap.state == CONN_READY;
}

void mesh_backend_send_text(const char* text)
{
    if (mesh_backend_source() == MESH_SRC_LORA) lora_transport_send_text(text);
    else ble_transport_send_text(text);
}
