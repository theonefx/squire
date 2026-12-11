#include "threads_app.h"
#include "ui.h"

lv_obj_t *squire_home_build(lv_obj_t *page, lv_event_cb_t back_handler, lv_event_cb_t sessions_handler,
                               lv_event_cb_t bluetooth_handler, void *context, lv_obj_t **sessions_status)
{
    lv_display_t *display = lv_obj_get_display(page);
    const int width = lv_display_get_horizontal_resolution(display);
    const int inset = DOCK_CONTENT_INSET;
    const int card_width = width - 2 * inset;
    lv_obj_t *back = dock_ui_block(page, inset, inset, 44, 44, 10, 0x192635);
    lv_obj_add_flag(back, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(back, back_handler, LV_EVENT_CLICKED, context);
    lv_obj_center(dock_ui_label(back, 0, 0, LV_SYMBOL_LEFT, &lv_font_montserrat_18, DOCK_TEXT));
    dock_ui_label(page, inset + 58, inset + 6, SQUIRE_DOCK_NAME, &lv_font_montserrat_28, DOCK_TEXT);

    lv_obj_t *bluetooth = dock_ui_block(page, inset, 91, card_width, 84, 12, 0x161e2b);
    lv_obj_add_flag(bluetooth, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(bluetooth, bluetooth_handler, LV_EVENT_CLICKED, context);
    lv_obj_t *bluetooth_icon = dock_ui_block(bluetooth, 16, 20, 44, 44, 10, 0x233955);
    lv_obj_center(dock_ui_label(bluetooth_icon, 0, 0, LV_SYMBOL_BLUETOOTH,
                               &lv_font_montserrat_18, 0x9ccaff));
    dock_ui_label(bluetooth, 75, 19, "Bluetooth connection", &lv_font_montserrat_18, DOCK_TEXT);
    lv_obj_t *status = dock_ui_label(bluetooth, 75, 47, "", &lv_font_montserrat_14, DOCK_MUTED);
    lv_obj_align(dock_ui_label(bluetooth, 0, 0, LV_SYMBOL_RIGHT, &lv_font_montserrat_18, 0x9ccaff),
                 LV_ALIGN_RIGHT_MID, -24, 0);

    lv_obj_t *sessions = dock_ui_block(page, inset, 189, card_width, 84, 12, 0x161e2b);
    lv_obj_add_flag(sessions, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(sessions, sessions_handler, LV_EVENT_CLICKED, context);
    lv_obj_t *sessions_icon = dock_ui_block(sessions, 16, 20, 44, 44, 10, 0x264b47);
    for (int y = 13; y <= 29; y += 8) {
        dock_ui_block(sessions_icon, 11, y, 4, 3, 1, DOCK_ACCENT);
        dock_ui_block(sessions_icon, 19, y, 15, 3, 1, DOCK_ACCENT);
    }
    dock_ui_label(sessions, 75, 19, "Session status", &lv_font_montserrat_18, DOCK_TEXT);
    *sessions_status = dock_ui_label(sessions, 75, 47, "", &lv_font_montserrat_14, DOCK_MUTED);
    lv_obj_align(dock_ui_label(sessions, 0, 0, LV_SYMBOL_RIGHT, &lv_font_montserrat_18, DOCK_ACCENT),
                 LV_ALIGN_RIGHT_MID, -24, 0);
    return status;
}
