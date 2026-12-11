#pragma once

#include "dock_ble.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    lv_obj_t *status;
    lv_obj_t *pair_button;
    lv_obj_t *pair_label;
    lv_obj_t *hint;
    lv_obj_t *rows[DOCK_BLE_MAX_BONDS];
    lv_obj_t *names[DOCK_BLE_MAX_BONDS];
    lv_obj_t *connections[DOCK_BLE_MAX_BONDS];
    lv_obj_t *forget_buttons[DOCK_BLE_MAX_BONDS];
    dock_ble_state_t snapshot;
    lv_obj_t *forget_overlay;
    lv_obj_t *forget_name;
    dock_ble_peer_id_t forget_target;
} bluetooth_view_t;

void bluetooth_view_build(bluetooth_view_t *view, lv_obj_t *page);
void bluetooth_view_update(bluetooth_view_t *view, lv_obj_t *home_status);
bool bluetooth_view_dismiss_forget(bluetooth_view_t *view);

#ifdef __cplusplus
}
#endif
