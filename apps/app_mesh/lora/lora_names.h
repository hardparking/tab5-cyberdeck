/*
 * lora_names: how the built-in LoRa node gets, and keeps, other nodes' names.
 *
 * A Meshtastic node broadcasts its name (NodeInfo) every 3 hours by default, and
 * large meshes ask for far less (nyme.sh: every 19 to 47 hours), so a
 * deck that just started hears many nodes it cannot name. Two remedies:
 *   - a table of names heard before, saved to a file across restarts;
 *   - a schedule for asking unnamed nodes, slow on purpose: the channel is
 *     shared, and every ask and reply is relayed.
 *
 * Pure C, no FreeRTOS/ESP-IDF/LVGL and no locking (the caller has a mutex).
 * Compiled into the simulator's lora_names_test too.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- names ---- */

#define LORA_NAMES_MAX 256

typedef struct {
    uint32_t num;
    uint32_t order;          /* higher = announced more recently */
    char     long_name[40];
    char     short_name[8];
} lora_name_t;

typedef struct {
    uint32_t    n;
    uint32_t    order;       /* last order handed out */
    lora_name_t e[LORA_NAMES_MAX];
} lora_names_t;

const lora_name_t *lora_names_get(const lora_names_t *t, uint32_t num); /* NULL = not known */
/* Remember a name. A full table drops the name announced longest ago. Returns
 * true if the table now says something new (worth saving). */
bool lora_names_put(lora_names_t *t, uint32_t num, const char *long_name, const char *short_name);
/* A missing, foreign or damaged file leaves t empty and returns false. */
bool lora_names_load(lora_names_t *t, const char *path);
bool lora_names_save(const lora_names_t *t, const char *path);

/* ---- asking ---- */

#define LORA_ASK_MAX      256
#define LORA_ASK_GAP_US   (10LL * 60 * 1000000)     /* between any two asks                */
#define LORA_ASK_RETRY_US (3LL * 3600 * 1000000)    /* before asking the same node again   */
#define LORA_ASK_FRESH_US (15LL * 60 * 1000000)     /* only nodes heard this recently      */
#define LORA_ASK_TRIES    3                         /* then wait for it to announce itself */

typedef struct {
    uint32_t num;
    uint8_t  hops;           /* hops away when last heard */
    uint8_t  tries;
    int64_t  heard_us;
    int64_t  asked_us;
} lora_ask_node_t;

typedef struct {
    uint32_t        n;
    bool            asked;   /* last_us is valid */
    int64_t         last_us;
    lora_ask_node_t e[LORA_ASK_MAX];
} lora_ask_t;

/* An unnamed node was heard. */
void lora_ask_heard(lora_ask_t *a, uint32_t num, int hops, int64_t now_us);
/* Its name arrived: stop asking. */
void lora_ask_named(lora_ask_t *a, uint32_t num);
/* The node to ask now (least asked first, then nearest, then latest heard), 0 = nobody. */
uint32_t lora_ask_next(const lora_ask_t *a, int64_t now_us, int *hops);
/* It was asked. */
void lora_ask_sent(lora_ask_t *a, uint32_t num, int64_t now_us);

#ifdef __cplusplus
}
#endif
