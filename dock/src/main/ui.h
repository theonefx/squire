#pragma once

#include "lvgl.h"

#define DOCK_BG 0x0c1018
#define DOCK_TEXT 0xf1f5fa
#define DOCK_MUTED 0x91a1b5
#define DOCK_ACCENT 0x83dfc5

enum {
    DOCK_FRAME_INSET = 3,
    DOCK_FRAME_RADIUS = 64,
    DOCK_FRAME_WIDTH = 5,
    DOCK_FRAME_EDGE = DOCK_FRAME_INSET + DOCK_FRAME_WIDTH,
    DOCK_FRAME_CORNER = DOCK_FRAME_INSET + DOCK_FRAME_RADIUS,
    DOCK_FRAME_INNER_DIAMETER = 2 * (DOCK_FRAME_RADIUS - DOCK_FRAME_WIDTH),
    DOCK_CONTENT_INSET = 28,
    DOCK_FRAME_STATUS_SIDE = 54,
};

static inline void dock_ui_background(lv_obj_t *screen)
{
    lv_obj_remove_style_all(screen);
    lv_obj_set_style_bg_color(screen, lv_color_hex(DOCK_BG), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
}

static inline lv_obj_t *dock_ui_block(lv_obj_t *parent, int x, int y, int width, int height,
                                     int radius, uint32_t color)
{
    lv_obj_t *block = lv_obj_create(parent);
    lv_obj_remove_style_all(block);
    lv_obj_remove_flag(block, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(block, x, y);
    lv_obj_set_size(block, width, height);
    lv_obj_set_style_radius(block, radius, 0);
    lv_obj_set_style_bg_color(block, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(block, LV_OPA_COVER, 0);
    return block;
}

static inline lv_obj_t *dock_ui_label(lv_obj_t *parent, int x, int y, const char *text,
                                     const lv_font_t *font, uint32_t color)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_obj_remove_style_all(label);
    lv_obj_remove_flag(label, LV_OBJ_FLAG_CLICKABLE);
    lv_label_set_text(label, text);
    lv_obj_set_pos(label, x, y);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    return label;
}
