#pragma once

#include "lvgl.h"
#include "dock_ble.h"
#include "dock_sessions.h"

#ifdef __cplusplus
extern "C" {
#endif

lv_obj_t *squire_home_build(lv_obj_t *page, lv_event_cb_t back_handler, lv_event_cb_t sessions_handler,
                               lv_event_cb_t bluetooth_handler, void *context, lv_obj_t **sessions_status);

typedef struct {
    lv_obj_t *row;
    lv_obj_t *title;
    lv_obj_t *marker;
    lv_obj_t *status_icon;
    char text[DOCK_SESSION_TITLE_BYTES + 1];
    uint8_t status;
    bool unread;
} threads_view_row_t;

typedef struct {
    lv_obj_t *list;
    lv_obj_t *summary;
    lv_obj_t *notice;
    lv_obj_t *focus_flash;
    threads_view_row_t rows[DOCK_SESSIONS_MAX_ROWS];
    dock_sessions_state_t snapshot;
    dock_voice_review_t voice_review;
    struct {
        uint8_t thread_id[DOCK_THREAD_ID_BYTES];
        uint32_t revision;
        uint32_t source_id;
        uint16_t row_number;
        bool active;
    } selection;
    dock_session_focus_t focus[DOCK_SESSIONS_MAX_SOURCES];
    dock_session_focus_t reveal;
    uint32_t focus_revision;
    bool reveal_selection;
    bool animate_selection;
    bool visible;
    bool scrolling;
    bool dirty;
    uint16_t rendered_count;
    dock_locate_status_t locate_status;
} threads_view_t;

typedef struct {
    lv_obj_t *title;
    lv_obj_t *server;
    lv_obj_t *status;
    lv_obj_t *read_state;
    lv_obj_t *voice;
    lv_obj_t *recording;
    lv_obj_t *recording_ring;
    lv_obj_t *recording_seconds;
    unsigned shown_seconds;
    lv_obj_t *review;
    lv_obj_t *review_text;
} threads_detail_view_t;

void threads_app_build(threads_view_t *view, lv_obj_t *page);
const dock_session_row_t *threads_app_selected(const threads_view_t *view);
void threads_detail_build(threads_detail_view_t *view, lv_obj_t *page);
void threads_detail_show(threads_detail_view_t *view, const dock_session_row_t *row, const char *server_name);
void threads_detail_voice_progress(threads_detail_view_t *view, int32_t remaining_ms);
void threads_detail_voice_review(threads_detail_view_t *view, const char *text);
void threads_app_init_font(void);
void threads_app_start_unread_border(lv_display_t *display);
void threads_app_refresh(threads_view_t *view, lv_obj_t *home_status);
void threads_app_set_visible(threads_view_t *view, bool visible);

#ifdef __cplusplus
}
#endif
