/*
 * MESH: Meshtastic radio over Bluetooth LE, ported from the user's own
 * standalone Tab5-Meshtastic project into DECK//OS as an optional app.
 * Hardware-only (needs the real BLE/C6 stack) — see mesh_backend.h for why
 * its bring-up is gated on deck_net's Wi-Fi link.
 */
#include "app_mesh.h"

#include "deck_icons.h"
#include "deck_input.h"

#include "mesh_backend.h"
#include "mesh_ui.h"

static bool start(deck_app_t *self, lv_obj_t *parent)
{
    (void)self;
    mesh_ui_start(parent);
    return true;
}

static void on_exit(deck_app_t *self)
{
    (void)self;
    mesh_ui_exit();
}

static void on_stop(deck_app_t *self)
{
    (void)self;
    mesh_ui_stop();
}

static bool on_key(deck_app_t *self, const deck_key_t *k)
{
    (void)self;
    return mesh_ui_key(k);
}

static bool on_back(deck_app_t *self)
{
    (void)self;
    return mesh_ui_back();
}

static void on_enable(deck_app_t *self)
{
    (void)self;
    mesh_backend_enable();
}

static void on_disable(deck_app_t *self)
{
    (void)self;
    mesh_backend_disable();
}

static deck_app_t s_app = {
    .name       = "MESH",
    .tagline    = "MESHTASTIC LINK",
    .icon       = ICON_ANTENNA,
    .eta        = NULL,
    .hotkey     = HID_LETTER('E'),
    .id         = "mesh",
    .desc       = "Meshtastic radio over Bluetooth: nodes + chat",
    .optional   = true,
    .default_on = false,
    .on_start   = start,
    .on_exit    = on_exit,
    .on_stop    = on_stop,
    .on_key     = on_key,
    .on_back    = on_back,
    .on_enable  = on_enable,
    .on_disable = on_disable,
};

extern "C" deck_app_t *app_mesh(void) { return &s_app; }
