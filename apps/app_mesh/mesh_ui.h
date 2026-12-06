#pragma once
#include "lvgl.h"
#include "deck_input.h"
#ifdef __cplusplus
extern "C" {
#endif
void mesh_ui_start(lv_obj_t *parent);
void mesh_ui_exit(void);
void mesh_ui_stop(void);
bool mesh_ui_key(const deck_key_t *k);
bool mesh_ui_back(void);
#ifdef __cplusplus
}
#endif
