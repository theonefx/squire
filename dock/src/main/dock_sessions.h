#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    DOCK_SESSIONS_MAX_ROWS = 32,
    DOCK_SESSION_TITLE_BYTES = 96,
    DOCK_THREAD_ID_BYTES = 16,
};

typedef enum { THREAD_IDLE, THREAD_ACTIVE, THREAD_ERROR } dock_thread_status_t;
typedef enum { THREAD_READ_UNKNOWN, THREAD_READ, THREAD_UNREAD } dock_thread_read_t;

typedef struct {
    char title[DOCK_SESSION_TITLE_BYTES + 1];
    uint8_t thread_id[DOCK_THREAD_ID_BYTES];
    uint8_t status;
    uint8_t read_state;
} dock_session_row_t;

typedef struct {
    uint32_t revision;
    bool received;
    bool online;
    uint16_t source_handle;
    uint16_t total;
    uint16_t unread;
    uint8_t row_count;
    dock_session_row_t rows[DOCK_SESSIONS_MAX_ROWS];
} dock_sessions_state_t;

// 仅在 NimBLE 任务中接收分片或处理断开；界面通过 revision 获取完整快照。
void dock_sessions_init(void);
int dock_sessions_write(uint16_t handle, const uint8_t *packet, size_t length);
void dock_sessions_disconnect(uint16_t handle);
bool dock_sessions_read(dock_sessions_state_t *out, uint32_t revision);
bool dock_sessions_has_unread(void);
uint16_t dock_sessions_publisher(uint32_t revision);
void dock_sessions_set_focus(uint16_t handle, const uint8_t id[DOCK_THREAD_ID_BYTES]);
bool dock_sessions_read_focus(uint16_t source, uint8_t id[DOCK_THREAD_ID_BYTES]);

#ifdef __cplusplus
}
#endif
