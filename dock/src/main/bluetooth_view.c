#include "bluetooth_view.h"

#include <stdio.h>
#include <string.h>
#include "ui.h"

static void pair_clicked(lv_event_t *event)
{
    dock_ble_open_pairing();
}

static void show_forget(lv_event_t *event)
{
    bluetooth_view_t *view = lv_event_get_user_data(event);
    lv_obj_t *row = lv_obj_get_parent(lv_event_get_target_obj(event));
    unsigned index = lv_obj_get_index(row);
    view->forget_target = view->snapshot.peers[index].id;
    lv_label_set_text(view->forget_name, lv_label_get_text(view->names[index]));
    lv_obj_remove_flag(view->forget_overlay, LV_OBJ_FLAG_HIDDEN);
}

static void cancel_forget(lv_event_t *event)
{
    bluetooth_view_t *view = lv_event_get_user_data(event);
    bluetooth_view_dismiss_forget(view);
}

bool bluetooth_view_dismiss_forget(bluetooth_view_t *view)
{
    if (lv_obj_has_flag(view->forget_overlay, LV_OBJ_FLAG_HIDDEN)) return false;
    lv_obj_add_flag(view->forget_overlay, LV_OBJ_FLAG_HIDDEN);
    return true;
}

static void confirm_forget(lv_event_t *event)
{
    bluetooth_view_t *view = lv_event_get_user_data(event);
    dock_ble_forget_peer(&view->forget_target);
    cancel_forget(event);
}

static lv_obj_t *forget_button(lv_obj_t *parent, int x, int y, int width, int height,
                               const char *label, uint32_t color, lv_event_cb_t handler, bluetooth_view_t *view)
{
    lv_obj_t *button = dock_ui_block(parent, x, y, width, height, 8, color);
    lv_obj_add_flag(button, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(button, handler, LV_EVENT_CLICKED, view);
    lv_obj_center(dock_ui_label(button, 0, 0, label, &lv_font_montserrat_14, DOCK_TEXT));
    return button;
}

void bluetooth_view_build(bluetooth_view_t *view, lv_obj_t *page)
{
    lv_display_t *display = lv_obj_get_display(page);
    const int width = lv_display_get_horizontal_resolution(display);
    const int height = lv_display_get_vertical_resolution(display);
    const int inset = DOCK_CONTENT_INSET;
    const int list_width = width - 2 * inset;
    const int list_top = 180;
    const int list_bottom = height - inset;
    const int controls_inset = 12;
    const int button_x = list_width - controls_inset - 85;
    const int status_x = button_x - 74;
    view->pair_button = dock_ui_block(page, inset, inset, list_width, 48, 10, 0x233955);
    lv_obj_add_event_cb(view->pair_button, pair_clicked, LV_EVENT_CLICKED, NULL);
    view->pair_label = dock_ui_label(view->pair_button, 0, 0, "Pair a device", &lv_font_montserrat_18, 0x9ccaff);
    lv_obj_center(view->pair_label);

    view->status = dock_ui_label(page, inset, 87, "", &lv_font_montserrat_18, DOCK_MUTED);
    view->hint = dock_ui_label(page, inset, 114, "", &lv_font_montserrat_18, 0xffcb75);
    lv_obj_set_width(view->hint, list_width);
    dock_ui_label(page, inset, 149, "Paired devices", &lv_font_montserrat_18, DOCK_TEXT);

    lv_obj_t *list = dock_ui_block(page, inset, list_top, list_width,
                                  list_bottom - list_top, 0, DOCK_BG);
    lv_obj_add_flag(list, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(list, LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);

    for (unsigned i = 0; i < DOCK_BLE_MAX_BONDS; ++i) {
        view->rows[i] = dock_ui_block(list, 0, 54 * i, list_width, 46, 8, 0x161e2b);
        view->names[i] = dock_ui_label(view->rows[i], controls_inset, 12, "", &lv_font_montserrat_18, DOCK_TEXT);
        lv_obj_set_width(view->names[i], status_x - controls_inset - 12);
        lv_label_set_long_mode(view->names[i], LV_LABEL_LONG_DOT);
        view->connections[i] = dock_ui_label(view->rows[i], status_x, 14, "", &lv_font_montserrat_14, DOCK_MUTED);
        view->forget_buttons[i] = forget_button(view->rows[i], button_x, 2, 85, 42, "Forget", 0x643539, show_forget, view);
    }

    view->forget_overlay = dock_ui_block(page, 0, 0, 480, 480, 0, 0x000000);
    lv_obj_set_style_bg_opa(view->forget_overlay, LV_OPA_70, 0);
    lv_obj_add_flag(view->forget_overlay, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *dialog = dock_ui_block(view->forget_overlay, 54, 157, 372, 166, 12, 0x192635);
    dock_ui_label(dialog, 18, 17, "Forget this device?", &lv_font_montserrat_18, DOCK_TEXT);
    view->forget_name = dock_ui_label(dialog, 18, 49, "", &lv_font_montserrat_18, DOCK_MUTED);
    lv_obj_set_width(view->forget_name, 336);
    lv_label_set_long_mode(view->forget_name, LV_LABEL_LONG_DOT);
    forget_button(dialog, 18, 100, 158, 46, "Cancel", 0x233955, cancel_forget, view);
    forget_button(dialog, 196, 100, 158, 46, "Forget", 0x643539, confirm_forget, view);
}

static void set_text(lv_obj_t *label, const char *text)
{
    if (strcmp(lv_label_get_text(label), text) != 0) lv_label_set_text(label, text);
}

void bluetooth_view_update(bluetooth_view_t *view, lv_obj_t *home_status)
{
    dock_ble_get_state(&view->snapshot);
    const dock_ble_state_t *state = &view->snapshot;

    char status[32];
    snprintf(status, sizeof(status), "%u / %u connected", state->online_count, DOCK_BLE_MAX_LINKS);
    set_text(home_status, state->ready ? status : "Bluetooth unavailable");
    set_text(view->status, state->ready ? status : "Bluetooth unavailable");
    if (state->can_pair) {
        lv_obj_add_flag(view->pair_button, LV_OBJ_FLAG_CLICKABLE);
    } else {
        lv_obj_remove_flag(view->pair_button, LV_OBJ_FLAG_CLICKABLE);
    }
    set_text(view->pair_label, state->pairing ? "Pairing..." : "Pair a device");

    if (state->passkey >= 0) {
        char code[40];
        snprintf(code, sizeof(code), "Enter on your computer: %06d", state->passkey);
        set_text(view->hint, code);
    } else if (state->bond_count == DOCK_BLE_MAX_BONDS) {
        set_text(view->hint, "Paired device list is full");
    } else if (state->pairing) {
        set_text(view->hint, "Find " SQUIRE_DOCK_NAME " on your computer");
    } else if (state->forget_failed) {
        set_text(view->hint, "Could not forget device");
    } else {
        set_text(view->hint, "");
    }

    for (unsigned i = 0; i < DOCK_BLE_MAX_BONDS; ++i) {
        if (i >= state->bond_count) {
            lv_obj_add_flag(view->rows[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        if (state->forgetting) {
            lv_obj_remove_flag(view->forget_buttons[i], LV_OBJ_FLAG_CLICKABLE);
        } else {
            lv_obj_add_flag(view->forget_buttons[i], LV_OBJ_FLAG_CLICKABLE);
        }
        lv_obj_remove_flag(view->rows[i], LV_OBJ_FLAG_HIDDEN);
        char fallback[20];
        snprintf(fallback, sizeof(fallback), "Device %u", i + 1);
        set_text(view->names[i], state->peers[i].name[0] ? state->peers[i].name : fallback);
        const char *connection = state->peers[i].online ? "Online" : "Offline";
        if (strcmp(lv_label_get_text(view->connections[i]), connection) != 0) {
            lv_label_set_text(view->connections[i], connection);
            lv_obj_set_style_text_color(view->connections[i],
                                        lv_color_hex(state->peers[i].online ? DOCK_ACCENT : DOCK_MUTED), 0);
        }
    }
}
