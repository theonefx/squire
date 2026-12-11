#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    DOCK_SESSIONS_MAX_SOURCES = CONFIG_BT_NIMBLE_MAX_CONNECTIONS,
    DOCK_SESSIONS_MAX_ROWS = 32 * DOCK_SESSIONS_MAX_SOURCES,
    DOCK_SESSION_TITLE_BYTES = 96,
    DOCK_THREAD_ID_BYTES = 16,
    DOCK_SERVER_NAME_BYTES = 24,
};

typedef enum { THREAD_IDLE, THREAD_ACTIVE, THREAD_ERROR } dock_thread_status_t;
typedef enum { THREAD_READ_UNKNOWN, THREAD_READ, THREAD_UNREAD } dock_thread_read_t;

typedef struct {
    uint64_t updated_at;
    uint32_t source_id;
    char title[DOCK_SESSION_TITLE_BYTES + 1];
    uint8_t thread_id[DOCK_THREAD_ID_BYTES];
    uint8_t status;
    uint8_t read_state;
    uint8_t source_order;
} dock_session_row_t;

typedef struct {
    uint32_t id;
    char name[DOCK_SERVER_NAME_BYTES + 1];
} dock_session_source_t;

typedef struct {
    uint32_t revision;
    bool received;
    bool online;
    uint16_t total;
    uint16_t unread;
    uint16_t row_count;
    uint8_t source_count;
    dock_session_source_t sources[DOCK_SESSIONS_MAX_SOURCES];
    dock_session_row_t rows[DOCK_SESSIONS_MAX_ROWS];
} dock_sessions_state_t;

typedef struct {
    uint32_t source_id;
    uint32_t revision;
    uint8_t thread_id[DOCK_THREAD_ID_BYTES];
} dock_session_focus_t;

// 仅在 NimBLE 任务中接收分片或处理断开；界面通过 revision 获取完整快照。
void dock_sessions_init(void);
int dock_sessions_write(uint16_t handle, const uint8_t *packet, size_t length);
void dock_sessions_disconnect(uint16_t handle);
void dock_sessions_set_source_name(uint16_t handle, const char *name);
const char *dock_sessions_source_name(const dock_sessions_state_t *state, uint32_t source_id);
bool dock_sessions_read(dock_sessions_state_t *out, uint32_t revision);
bool dock_sessions_has_unread(void);
// id 为 NULL 时，只按来源查找连接。
uint16_t dock_sessions_publisher(uint32_t source_id, const uint8_t id[DOCK_THREAD_ID_BYTES]);
void dock_sessions_set_focus(uint16_t handle, const uint8_t id[DOCK_THREAD_ID_BYTES]);
bool dock_sessions_read_focus(dock_session_focus_t out[DOCK_SESSIONS_MAX_SOURCES], uint32_t *revision);

#ifdef __cplusplus
}
#endif
