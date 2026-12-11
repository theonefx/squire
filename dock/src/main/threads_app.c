#include "threads_app.h"
#include "dock_voice.h"
#include "esp_log.h"
#include "esp_partition.h"
#include <string.h>
#include "ui.h"

static lv_font_t title_font;
static const uint8_t empty_thread_id[DOCK_THREAD_ID_BYTES];

void threads_app_init_font(void)
{
    title_font = lv_font_montserrat_36;
    const esp_partition_t *partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                                               ESP_PARTITION_SUBTYPE_ANY, "dock_font");
    uint32_t size;
    const void *data;
    esp_partition_mmap_handle_t mapping;
    // 从 Flash 直接读取字库，LVGL 加载字形后释放映射。
    if (partition && esp_partition_read(partition, 0, &size, sizeof(size)) == ESP_OK &&
        size > 0 && size <= partition->size - sizeof(size) &&
        esp_partition_mmap(partition, sizeof(size), size, ESP_PARTITION_MMAP_DATA, &data, &mapping) == ESP_OK) {
        title_font.fallback = lv_binfont_create_from_buffer((void *)data, size);
        esp_partition_munmap(mapping);
    }
    if (title_font.fallback) {
        ESP_LOGI("dock", "Session title font loaded");
    } else {
        ESP_LOGW("dock", "Could not load the session title font");
    }
}

enum {
    SESSION_ROW_HEIGHT = 64,
    SESSION_ROW_GAP = 6,
    SESSION_STATUS_INSET = 14,
    SESSION_STATUS_WIDTH = 24,
    SESSION_TITLE_INSET = 44,
    SESSION_TITLE_RIGHT_INSET = 18,
    SESSION_MARKER_HEIGHT = 28,
};

#define UNREAD_COLOR 0xffcb75
#define UNREAD_BLINK_HALF_PERIOD_MS 700

enum {
    UNREAD_BORDER_PARTS = 8,
};

#define UNREAD_BORDER_COLOR 0xffd542

static void update_unread_border(lv_timer_t *timer)
{
    lv_obj_t **parts = lv_timer_get_user_data(timer);
    static bool had_unread;
    static bool lit;
    static uint32_t changed_at;
    const bool unread = dock_sessions_has_unread();
    const uint32_t now = lv_tick_get();
    if (unread != had_unread) {
        had_unread = unread;
        lit = unread;
        ESP_LOGI("dock", "Unread border %s", unread ? "active" : "inactive");
    } else if (unread && lv_tick_diff(now, changed_at) >= UNREAD_BLINK_HALF_PERIOD_MS) {
        lit = !lit;
    } else {
        return;
    }
    changed_at = now;
    for (unsigned i = 0; i < UNREAD_BORDER_PARTS; ++i) {
        if (lit) lv_obj_remove_flag(parts[i], LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(parts[i], LV_OBJ_FLAG_HIDDEN);
    }
}

static lv_obj_t *unread_border_corner(lv_obj_t *layer, int x, int y, int start_angle)
{
    lv_obj_t *corner = lv_arc_create(layer);
    lv_obj_remove_style_all(corner);
    lv_obj_remove_flag(corner, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(corner, x, y);
    lv_obj_set_size(corner, 2 * DOCK_FRAME_RADIUS, 2 * DOCK_FRAME_RADIUS);
    lv_obj_set_style_arc_color(corner, lv_color_hex(UNREAD_BORDER_COLOR), LV_PART_MAIN);
    lv_obj_set_style_arc_width(corner, DOCK_FRAME_WIDTH, LV_PART_MAIN);
    lv_obj_set_style_arc_opa(corner, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_arc_opa(corner, LV_OPA_TRANSP, LV_PART_INDICATOR);
    lv_arc_set_bg_angles(corner, start_angle, start_angle + 90);
    return corner;
}

static void mask_frame_edges(lv_obj_t *layer, int width, int height)
{
    const int edge = DOCK_FRAME_EDGE;
    enum {
        corner_size = DOCK_FRAME_CORNER,
        stride = (corner_size + 7) / 8,
        palette_bytes = 8,
    };
    static uint8_t masks[4][palette_bytes + stride * corner_size];
    static lv_image_dsc_t images[4];
    const int inner_diameter = DOCK_FRAME_INNER_DIAMETER;

    // 屏幕边缘和圆角始终遮住框线外侧，闪烁时只切换黄线。
    dock_ui_block(layer, corner_size, 0, width - 2 * corner_size, edge, 0, 0);
    dock_ui_block(layer, corner_size, height - edge, width - 2 * corner_size, edge, 0, 0);
    dock_ui_block(layer, 0, corner_size, edge, height - 2 * corner_size, 0, 0);
    dock_ui_block(layer, width - edge, corner_size, edge, height - 2 * corner_size, 0, 0);
    for (int corner = 0; corner < 4; ++corner) {
        const bool right = corner & 1;
        const bool bottom = corner & 2;
        masks[corner][7] = 0xff;  // I1 调色板第 0 项为透明，第 1 项为黑色。
        for (int y = 0; y < corner_size; ++y) {
            const int dy = bottom ? 2 * y + 1 : 2 * (corner_size - y) - 1;
            for (int x = 0; x < corner_size; ++x) {
                const int dx = right ? 2 * x + 1 : 2 * (corner_size - x) - 1;
                if (dx * dx + dy * dy >= inner_diameter * inner_diameter) {
                    masks[corner][palette_bytes + y * stride + x / 8] |= 0x80 >> (x % 8);
                }
            }
        }
        images[corner] = (lv_image_dsc_t){
            .header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_I1,
                       .w = corner_size, .h = corner_size, .stride = stride},
            .data_size = sizeof(masks[corner]),
            .data = masks[corner],
        };
        lv_obj_t *mask = lv_image_create(layer);
        lv_obj_remove_flag(mask, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        lv_image_set_src(mask, &images[corner]);
        lv_obj_set_pos(mask, right ? width - corner_size : 0, bottom ? height - corner_size : 0);
    }
}

void threads_app_start_unread_border(lv_display_t *display)
{
    // 用独立的直边和四分之一圆弧拼接轮廓，避免闪烁时重绘内容区域。
    static lv_obj_t *parts[UNREAD_BORDER_PARTS];
    lv_obj_t *layer = lv_display_get_layer_top(display);
    const int inset = DOCK_FRAME_INSET;
    const int radius = DOCK_FRAME_RADIUS;
    const int line = DOCK_FRAME_WIDTH;
    const int width = lv_display_get_horizontal_resolution(display);
    const int height = lv_display_get_vertical_resolution(display);
    const int right = width - inset;
    const int bottom = height - inset;
    const int horizontal = right - inset - 2 * radius + 1;
    const int vertical = bottom - inset - 2 * radius + 1;
    mask_frame_edges(layer, width, height);
    parts[0] = dock_ui_block(layer, inset + radius, inset, horizontal, line, 0, UNREAD_BORDER_COLOR);
    parts[1] = dock_ui_block(layer, inset + radius, bottom - line, horizontal, line, 0, UNREAD_BORDER_COLOR);
    parts[2] = dock_ui_block(layer, inset, inset + radius, line, vertical, 0, UNREAD_BORDER_COLOR);
    parts[3] = dock_ui_block(layer, right - line, inset + radius, line, vertical, 0, UNREAD_BORDER_COLOR);
    parts[4] = unread_border_corner(layer, inset, inset, 180);
    parts[5] = unread_border_corner(layer, right - 2 * radius, inset, 270);
    parts[6] = unread_border_corner(layer, right - 2 * radius, bottom - 2 * radius, 0);
    parts[7] = unread_border_corner(layer, inset, bottom - 2 * radius, 90);
    for (unsigned i = 0; i < UNREAD_BORDER_PARTS; ++i) lv_obj_add_flag(parts[i], LV_OBJ_FLAG_HIDDEN);
    lv_timer_create(update_unread_border, 100, parts);
}

static void set_unread_marker_opacity(void *marker, int32_t opacity)
{
    lv_obj_set_style_bg_opa(marker, (lv_opa_t)opacity, 0);
}

static void start_unread_blink(lv_obj_t *marker)
{
    // 只切换标记亮度，标题保持可读。
    lv_anim_t blink;
    lv_anim_init(&blink);
    lv_anim_set_var(&blink, marker);
    lv_anim_set_exec_cb(&blink, set_unread_marker_opacity);
    lv_anim_set_values(&blink, LV_OPA_COVER, LV_OPA_20);
    lv_anim_set_duration(&blink, UNREAD_BLINK_HALF_PERIOD_MS);
    lv_anim_set_reverse_duration(&blink, UNREAD_BLINK_HALF_PERIOD_MS);
    lv_anim_set_repeat_count(&blink, LV_ANIM_REPEAT_INFINITE);
    lv_anim_set_path_cb(&blink, lv_anim_path_step);
    lv_anim_start(&blink);
}

static void set_focus_flash_opacity(void *object, int32_t opacity)
{
    lv_obj_set_style_bg_opa(object, opacity, 0);
}

static void animate_focus(threads_view_t *view, lv_obj_t *row)
{
    if (!view->focus_flash) {
        view->focus_flash = dock_ui_block(row, 0, 0, lv_pct(100), lv_pct(100), 10, DOCK_ACCENT);
    } else if (lv_obj_get_parent(view->focus_flash) != row) {
        lv_obj_set_parent(view->focus_flash, row);
    }
    lv_anim_t animation;
    lv_anim_init(&animation);
    lv_anim_set_var(&animation, view->focus_flash);
    lv_anim_set_exec_cb(&animation, set_focus_flash_opacity);
    lv_anim_set_values(&animation, LV_OPA_30, LV_OPA_TRANSP);
    lv_anim_set_duration(&animation, 260);
    lv_anim_set_path_cb(&animation, lv_anim_path_ease_out);
    lv_anim_start(&animation);
}

static const dock_session_focus_t *source_focus(const threads_view_t *view, uint32_t source_id)
{
    for (unsigned i = 0; i < DOCK_SESSIONS_MAX_SOURCES; ++i) {
        if (view->focus[i].source_id == source_id) return &view->focus[i];
    }
    return NULL;
}

const dock_session_row_t *threads_app_selected(const threads_view_t *view)
{
    if (!view->selection.active) return NULL;
    const dock_sessions_state_t *snapshot = &view->snapshot;
    if (memcmp(view->selection.thread_id, empty_thread_id, DOCK_THREAD_ID_BYTES) == 0) {
        const unsigned index = view->selection.row_number;
        if (view->selection.revision == snapshot->revision && index < snapshot->row_count) {
            return &snapshot->rows[index];
        }
        return NULL;
    }
    for (unsigned i = 0; i < snapshot->row_count; ++i) {
        const dock_session_row_t *row = &snapshot->rows[i];
        if (view->selection.source_id == row->source_id &&
            memcmp(view->selection.thread_id, row->thread_id, DOCK_THREAD_ID_BYTES) == 0) return row;
    }
    return NULL;
}

static void update_selection(threads_view_t *view)
{
    const dock_sessions_state_t *snapshot = &view->snapshot;
    if (!snapshot->online) {
        view->reveal_selection = false;
        view->animate_selection = false;
    }
    const dock_session_row_t *selection = threads_app_selected(view);
    lv_obj_t *highlighted = NULL;
    for (unsigned i = 0; i < view->rendered_count; ++i) {
        const dock_session_row_t *row = &snapshot->rows[i];
        const dock_session_focus_t *focus = source_focus(view, row->source_id);
        const bool focused = snapshot->online && focus &&
                             memcmp(focus->thread_id, empty_thread_id, DOCK_THREAD_ID_BYTES) != 0 &&
                             memcmp(focus->thread_id, row->thread_id, DOCK_THREAD_ID_BYTES) == 0;
        const bool selected = row == selection;
        lv_obj_set_state(view->rows[i].row, LV_STATE_USER_1, focused);
        lv_obj_set_state(view->rows[i].row, LV_STATE_USER_2, selected);
        if (focused && row->source_id == view->reveal.source_id &&
            memcmp(row->thread_id, view->reveal.thread_id, DOCK_THREAD_ID_BYTES) == 0) {
            highlighted = view->rows[i].row;
        }
    }
    if (highlighted && view->visible && !view->scrolling) {
        if (view->reveal_selection) {
            view->reveal_selection = false;
            lv_obj_scroll_to_view(highlighted, LV_ANIM_ON);
        }
        if (view->animate_selection && !view->scrolling) {
            view->animate_selection = false;
            animate_focus(view, highlighted);
        }
    }
}

static bool sync_focus(threads_view_t *view)
{
    const uint32_t previous = view->focus_revision;
    if (!dock_sessions_read_focus(view->focus, &view->focus_revision)) return false;

    const dock_session_focus_t *latest = NULL;
    for (unsigned i = 0; i < DOCK_SESSIONS_MAX_SOURCES; ++i) {
        const dock_session_focus_t *focus = &view->focus[i];
        if (focus->source_id && focus->revision > previous &&
            memcmp(focus->thread_id, empty_thread_id, DOCK_THREAD_ID_BYTES) != 0 &&
            (!latest || focus->revision > latest->revision)) latest = focus;
    }
    if (latest) {
        view->reveal = *latest;
        view->reveal_selection = true;
        view->animate_selection = true;
    } else if (view->reveal.source_id) {
        const dock_session_focus_t *current = source_focus(view, view->reveal.source_id);
        if (!current || memcmp(current->thread_id, view->reveal.thread_id, DOCK_THREAD_ID_BYTES) != 0) {
            view->reveal.source_id = 0;
            view->reveal_selection = false;
            view->animate_selection = false;
        }
    }
    return true;
}

static void select_thread(lv_event_t *event)
{
    threads_view_t *view = lv_event_get_user_data(event);
    const int index = lv_obj_get_index(lv_event_get_target_obj(event));
    if (!view->visible || index < 0 || index >= view->rendered_count) return;
    const dock_session_row_t *row = &view->snapshot.rows[index];
    memcpy(view->selection.thread_id, row->thread_id, sizeof(view->selection.thread_id));
    view->selection.source_id = row->source_id;
    view->selection.revision = view->snapshot.revision;
    view->selection.row_number = index;
    view->selection.active = true;
    update_selection(view);
    if (view->snapshot.online) dock_ble_locate_thread(row->thread_id, row->source_id, DOCK_PANE_SELECT);
}

static void create_thread_row(threads_view_t *view, unsigned index)
{
    threads_view_row_t *row = &view->rows[index];
    lv_obj_t *list = view->list;
    const int y = (SESSION_ROW_HEIGHT + SESSION_ROW_GAP) * (int)index;
    const int height = lv_font_get_line_height(&title_font);
    row->row = dock_ui_block(list, 0, y, lv_pct(100), SESSION_ROW_HEIGHT, 10, 0x161e2b);
    lv_obj_set_style_bg_color(row->row, lv_color_hex(0x304d56), LV_STATE_USER_1);
    lv_obj_set_style_outline_color(row->row, lv_color_hex(DOCK_ACCENT), LV_STATE_USER_2);
    lv_obj_set_style_outline_width(row->row, 2, LV_STATE_USER_2);
    lv_obj_set_style_outline_pad(row->row, -2, LV_STATE_USER_2);
    lv_obj_set_style_outline_opa(row->row, LV_OPA_COVER, LV_STATE_USER_2);
    lv_obj_add_flag(row->row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(row->row, select_thread, LV_EVENT_CLICKED, view);
    row->status_icon = dock_ui_label(row->row, 0, 0, "", &lv_font_montserrat_18, DOCK_MUTED);
    lv_obj_set_width(row->status_icon, SESSION_STATUS_WIDTH);
    lv_obj_set_style_text_align(row->status_icon, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(row->status_icon, LV_ALIGN_LEFT_MID, SESSION_STATUS_INSET, 0);
    row->status = UINT8_MAX;
    row->title = dock_ui_label(row->row, SESSION_TITLE_INSET, (SESSION_ROW_HEIGHT - height) / 2,
                               "", &title_font, DOCK_TEXT);
    lv_obj_set_width(row->title, lv_obj_get_style_width(list, LV_PART_MAIN) -
                     SESSION_TITLE_INSET - SESSION_TITLE_RIGHT_INSET);
    lv_obj_set_height(row->title, height);
    lv_label_set_long_mode(row->title, LV_LABEL_LONG_MODE_CLIP);
    row->marker = dock_ui_block(row->row, 7, (SESSION_ROW_HEIGHT - SESSION_MARKER_HEIGHT) / 2,
                                3, SESSION_MARKER_HEIGHT, 2, UNREAD_COLOR);
    lv_obj_add_flag(row->marker, LV_OBJ_FLAG_HIDDEN);
}

static void update_thread_row(threads_view_row_t *row, const dock_session_row_t *thread)
{
    static const struct {
        const char *symbol;
        uint32_t color;
    } indicators[] = {
        [THREAD_IDLE] = {LV_SYMBOL_MINUS, DOCK_MUTED},
        [THREAD_ACTIVE] = {LV_SYMBOL_PLAY, 0x78c5ff},
        [THREAD_ERROR] = {LV_SYMBOL_WARNING, 0xff8181},
    };
    if (row->status != thread->status) {
        row->status = thread->status;
        lv_label_set_text_static(row->status_icon, indicators[row->status].symbol);
        lv_obj_set_style_text_color(row->status_icon, lv_color_hex(indicators[row->status].color), 0);
    }
    if (strcmp(row->text, thread->title) != 0) {
        memcpy(row->text, thread->title, strlen(thread->title) + 1);
        lv_label_set_text(row->title, row->text);
    }
    const bool unread = thread->read_state == THREAD_UNREAD;
    if (unread == row->unread) return;
    row->unread = unread;
    lv_obj_set_style_bg_color(row->row, lv_color_hex(unread ? 0x282330 : 0x161e2b), 0);
    lv_obj_set_style_text_color(row->title, lv_color_hex(unread ? UNREAD_COLOR : DOCK_TEXT), 0);
    if (unread) lv_obj_remove_flag(row->marker, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(row->marker, LV_OBJ_FLAG_HIDDEN);
}

static void update_title_scrolling(threads_view_t *view)
{
    lv_area_t list;
    lv_obj_get_coords(view->list, &list);
    const int title_height = lv_font_get_line_height(&title_font);
    for (unsigned i = 0; i < view->rendered_count; ++i) {
        threads_view_row_t *row = &view->rows[i];
        lv_area_t bounds;
        lv_obj_get_coords(row->row, &bounds);
        const int title_top = bounds.y1 + (SESSION_ROW_HEIGHT - title_height) / 2;
        const bool on_screen = view->visible && title_top <= list.y2 && title_top + title_height > list.y1;
        const lv_label_long_mode_t mode = on_screen && !view->scrolling
                                          ? LV_LABEL_LONG_MODE_SCROLL : LV_LABEL_LONG_MODE_CLIP;
        if (lv_label_get_long_mode(row->title) != mode) lv_label_set_long_mode(row->title, mode);
    }
}

static void on_list_scroll(lv_event_t *event)
{
    threads_view_t *view = lv_event_get_user_data(event);
    view->scrolling = lv_event_get_code(event) == LV_EVENT_SCROLL_BEGIN;
    update_title_scrolling(view);
    if (!view->scrolling && (view->reveal_selection || view->animate_selection)) update_selection(view);
}

void threads_app_build(threads_view_t *view, lv_obj_t *screen)
{
    memset(view, 0, sizeof(*view));
    view->snapshot.revision = UINT32_MAX;
    lv_display_t *display = lv_obj_get_display(screen);
    const int width = lv_display_get_horizontal_resolution(display);
    const int height = lv_display_get_vertical_resolution(display);
    const int inset = DOCK_CONTENT_INSET;
    const int footer_top = height - inset - lv_font_get_line_height(&lv_font_montserrat_14);
    const int content_width = width - 2 * inset;
    view->list = dock_ui_block(screen, inset, inset, content_width, footer_top - 8 - inset, 0, DOCK_BG);
    lv_obj_add_flag(view->list, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(view->list, LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_set_scroll_dir(view->list, LV_DIR_VER);
    lv_obj_add_event_cb(view->list, on_list_scroll, LV_EVENT_SCROLL_BEGIN, view);
    lv_obj_add_event_cb(view->list, on_list_scroll, LV_EVENT_SCROLL_END, view);
    dock_ui_block(screen, inset, footer_top - 5, content_width, 1, 0, 0x273344);
    view->notice = dock_ui_label(screen, inset, footer_top, "",
                                 &lv_font_montserrat_14, DOCK_ACCENT);
    view->summary = dock_ui_label(screen, 0, 0, "", &lv_font_montserrat_14, DOCK_MUTED);
    lv_obj_align(view->summary, LV_ALIGN_TOP_RIGHT, -inset, footer_top);
}

void threads_detail_build(threads_detail_view_t *view, lv_obj_t *page)
{
    const int inset = DOCK_CONTENT_INSET;
    const int width = 480 - 2 * inset;
    lv_obj_t *card = dock_ui_block(page, inset, inset, width, 300, 14, 0x161e2b);
    dock_ui_label(card, 18, 16, "Session details", &lv_font_montserrat_18, DOCK_ACCENT);
    view->server = dock_ui_label(card, 18, 47, "", &lv_font_montserrat_18, DOCK_MUTED);
    lv_obj_set_width(view->server, width - 36);
    lv_label_set_long_mode(view->server, LV_LABEL_LONG_MODE_DOTS);
    view->title = dock_ui_label(card, 18, 81, "", &title_font, DOCK_TEXT);
    lv_obj_set_size(view->title, width - 36, 139);
    lv_label_set_long_mode(view->title, LV_LABEL_LONG_MODE_DOTS);
    view->status = dock_ui_label(card, 18, 228, "", &lv_font_montserrat_18, DOCK_TEXT);
    view->read_state = dock_ui_label(card, 18, 263, "", &lv_font_montserrat_18, DOCK_MUTED);
    view->voice = dock_ui_label(page, inset, 352, "", &lv_font_montserrat_18, DOCK_ACCENT);
    lv_obj_set_width(view->voice, width);

    const int diameter = 104;
    const uint32_t red = 0xff525e;
    view->recording = dock_ui_block(page, inset, 340, diameter, diameter, 0, DOCK_BG);
    lv_obj_add_flag(view->recording, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *ring = lv_arc_create(view->recording);
    view->recording_ring = ring;
    lv_obj_remove_style_all(ring);
    lv_obj_remove_flag(ring, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(ring, diameter, diameter);
    lv_arc_set_rotation(ring, 270);
    lv_arc_set_bg_angles(ring, 0, 360);
    lv_obj_set_style_arc_width(ring, 5, LV_PART_MAIN);
    lv_obj_set_style_arc_color(ring, lv_color_hex(0x542631), LV_PART_MAIN);
    lv_obj_set_style_arc_opa(ring, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_arc_width(ring, 5, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(ring, lv_color_hex(red), LV_PART_INDICATOR);
    lv_obj_set_style_arc_opa(ring, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(ring, true, LV_PART_INDICATOR);

    lv_obj_t *circle = dock_ui_block(view->recording, 11, 11, 82, 82, LV_RADIUS_CIRCLE, 0x27151d);
    lv_obj_set_style_border_width(circle, 2, 0);
    lv_obj_set_style_border_opa(circle, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(circle, lv_color_hex(red), 0);
    dock_ui_block(view->recording, 43, 28, 18, 18, 3, red);
    view->recording_seconds = dock_ui_label(view->recording, 0, 50, "", &lv_font_montserrat_18, 0xffa1a8);
    lv_obj_set_width(view->recording_seconds, diameter);
    lv_obj_set_style_text_align(view->recording_seconds, LV_TEXT_ALIGN_CENTER, 0);
    view->shown_seconds = UINT32_MAX;

    view->review = dock_ui_block(page, inset, inset, width, 480 - 2 * inset, 14, 0x161e2b);
    lv_obj_add_flag(view->review, LV_OBJ_FLAG_HIDDEN);
    dock_ui_label(view->review, 18, 16, "Voice transcription", &lv_font_montserrat_18, DOCK_ACCENT);
    lv_obj_t *scroll = dock_ui_block(view->review, 18, 54, width - 36, 313, 0, 0x161e2b);
    lv_obj_add_flag(scroll, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_scroll_dir(scroll, LV_DIR_VER);
    view->review_text = dock_ui_label(scroll, 0, 0, "", &title_font, DOCK_TEXT);
    lv_obj_set_width(view->review_text, width - 44);
    lv_label_set_long_mode(view->review_text, LV_LABEL_LONG_MODE_WRAP);
    dock_ui_label(view->review, 18, 386, "K3 Send     K2 Cancel", &lv_font_montserrat_18, DOCK_ACCENT);
}

void threads_detail_voice_review(threads_detail_view_t *view, const char *text)
{
    lv_label_set_text(view->review_text, text ? text : "");
    lv_obj_set_flag(view->review, LV_OBJ_FLAG_HIDDEN, !text);
    if (text) lv_obj_scroll_to_y(lv_obj_get_parent(view->review_text), 0, LV_ANIM_OFF);
}

void threads_detail_voice_progress(threads_detail_view_t *view, int32_t remaining_ms)
{
    const bool recording = remaining_ms >= 0;
    if (recording == lv_obj_has_flag(view->recording, LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_set_flag(view->recording, LV_OBJ_FLAG_HIDDEN, !recording);
        lv_obj_set_pos(view->voice, DOCK_CONTENT_INSET + (recording ? 118 : 0), recording ? 381 : 352);
        lv_obj_set_width(view->voice, 480 - 2 * DOCK_CONTENT_INSET - (recording ? 118 : 0));
    }
    if (!recording) return;

    const unsigned total_ms = DOCK_VOICE_MAX_SECONDS * 1000U;
    const unsigned elapsed_angle = (total_ms - (unsigned)remaining_ms) * 360U / total_ms;
    if (lv_arc_get_angle_start(view->recording_ring) != elapsed_angle ||
        lv_arc_get_angle_end(view->recording_ring) != 360) {
        lv_arc_set_angles(view->recording_ring, elapsed_angle, 360);
    }
    const unsigned seconds = ((unsigned)remaining_ms + 999) / 1000;
    if (view->shown_seconds != seconds) {
        lv_label_set_text_fmt(view->recording_seconds, "%us", seconds);
        view->shown_seconds = seconds;
    }
}

void threads_detail_show(threads_detail_view_t *view, const dock_session_row_t *row, const char *server_name)
{
    const char *status = row->status == THREAD_ACTIVE ? "Working" :
                         row->status == THREAD_ERROR ? "Error" : "Idle";
    const char *read_state = row->read_state == THREAD_UNREAD ? "Unread" :
                             row->read_state == THREAD_READ ? "Read" : "Unknown";
    lv_label_set_text(view->title, row->title);
    lv_label_set_text_fmt(view->server, "Server: %s", server_name ? server_name : "Unknown");
    lv_label_set_text_fmt(view->status, "Status: %s", status);
    lv_label_set_text_fmt(view->read_state, "Read state: %s", read_state);
}

static void update_blinking(threads_view_t *view)
{
    for (unsigned i = 0; i < view->rendered_count; ++i) {
        threads_view_row_t *row = &view->rows[i];
        lv_obj_t *marker = row->marker;
        lv_anim_t *animation = lv_anim_get(marker, set_unread_marker_opacity);
        if (row->unread && view->visible && view->snapshot.online) {
            if (!animation) start_unread_blink(marker);
        } else if (animation) {
            lv_anim_delete(marker, set_unread_marker_opacity);
            set_unread_marker_opacity(marker, LV_OPA_COVER);
        }
    }
}

void threads_app_set_visible(threads_view_t *view, bool visible)
{
    if (view->visible == visible) return;
    view->visible = visible;
    if (!visible) view->scrolling = false;
    if (visible && !view->dirty) update_selection(view);
    update_title_scrolling(view);
    update_blinking(view);
}

static void render_list(threads_view_t *view)
{
    dock_sessions_state_t *state = &view->snapshot;
    for (unsigned i = 0; i < state->row_count; ++i) {
        threads_view_row_t *row = &view->rows[i];
        if (!row->row) create_thread_row(view, i);
        lv_obj_remove_flag(row->row, LV_OBJ_FLAG_HIDDEN);
        update_thread_row(row, &state->rows[i]);
    }
    bool shrank = state->row_count < view->rendered_count;
    for (unsigned i = state->row_count; i < view->rendered_count; ++i) {
        threads_view_row_t *row = &view->rows[i];
        lv_label_set_long_mode(row->title, LV_LABEL_LONG_MODE_CLIP);
        lv_anim_delete(row->marker, set_unread_marker_opacity);
        set_unread_marker_opacity(row->marker, LV_OPA_COVER);
        lv_obj_add_flag(row->row, LV_OBJ_FLAG_HIDDEN);
    }
    view->rendered_count = state->row_count;
    lv_obj_update_layout(view->list);
    if (shrank) {
        int32_t scroll = lv_obj_get_scroll_y(view->list);
        int32_t bottom = lv_obj_get_scroll_bottom(view->list);
        if (bottom < 0) lv_obj_scroll_to_y(view->list, LV_MAX(0, scroll + bottom), LV_ANIM_OFF);
    }
    view->dirty = false;
    update_selection(view);
    update_title_scrolling(view);
    update_blinking(view);
}

void threads_app_refresh(threads_view_t *view, lv_obj_t *home_status)
{
    dock_sessions_state_t *state = &view->snapshot;
    bool changed = dock_sessions_read(state, state->revision);
    const bool focus_changed = sync_focus(view);
    view->dirty |= changed;
    if (view->visible && view->dirty) render_list(view);
    else if (view->visible && focus_changed) update_selection(view);
    const dock_locate_status_t location = dock_ble_get_locate_status();
    if (!changed && location == view->locate_status) return;
    view->locate_status = location;
    if (changed && !state->received) {
        lv_label_set_text(view->summary, "Waiting for server");
        lv_label_set_text(home_status, "Waiting for server");
    } else if (changed) {
        lv_label_set_text_fmt(view->summary, "%u sessions  /  %u unread", (unsigned)state->total, (unsigned)state->unread);
        if (state->online) {
            lv_label_set_text_fmt(home_status, "%u sessions  /  %u unread", (unsigned)state->total, (unsigned)state->unread);
        } else {
            lv_label_set_text(home_status, "Offline  /  last snapshot");
        }
    }
    if (location != DOCK_LOCATE_IDLE) {
        const char *notices[] = {
            [DOCK_LOCATE_PENDING] = "Finding tmux pane...",
            [DOCK_LOCATE_FOUND] = "tmux pane selected",
            [DOCK_LOCATE_MISSING] = "No matching tmux pane",
            [DOCK_LOCATE_FAILED] = "Could not select pane",
            [DOCK_LOCATE_UNAVAILABLE] = "Locate unavailable",
        };
        lv_label_set_text(view->notice, notices[location]);
    } else if (!state->received) {
        lv_label_set_text(view->notice, "Connect the server over Bluetooth");
    } else if (!state->online) {
        lv_label_set_text(view->notice, "Offline  /  last snapshot");
    } else if (!state->total) {
        lv_label_set_text(view->notice, "No open sessions");
    } else if (state->total > state->row_count) {
        lv_label_set_text_fmt(view->notice, "Showing %u of %u sessions", (unsigned)state->row_count, (unsigned)state->total);
    } else {
        lv_label_set_text_fmt(view->notice, "%u server(s) online", (unsigned)state->source_count);
    }
}
