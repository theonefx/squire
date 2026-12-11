#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "sdkconfig.h"
#include "dock_sessions.h"

#define SQUIRE_DOCK_NAME "Squire Dock"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    DOCK_BLE_MAX_LINKS = CONFIG_BT_NIMBLE_MAX_CONNECTIONS,
    DOCK_BLE_MAX_BONDS = CONFIG_BT_NIMBLE_MAX_BONDS,
    DOCK_BLE_NAME_LENGTH = DOCK_SERVER_NAME_BYTES,
};

typedef struct {
    uint8_t type;
    uint8_t address[6];
} dock_ble_peer_id_t;

typedef struct {
    dock_ble_peer_id_t id;
    char name[DOCK_BLE_NAME_LENGTH + 1];
    bool online;
} dock_ble_peer_t;

typedef struct {
    bool ready;
    bool pairing;
    bool can_pair;
    bool forgetting;
    bool forget_failed;
    int passkey;
    unsigned online_count;
    unsigned bond_count;
    dock_ble_peer_t peers[DOCK_BLE_MAX_BONDS];
} dock_ble_state_t;

typedef enum {
    DOCK_LOCATE_IDLE,
    DOCK_LOCATE_PENDING,
    DOCK_LOCATE_FOUND,
    DOCK_LOCATE_MISSING,
    DOCK_LOCATE_FAILED,
    DOCK_LOCATE_UNAVAILABLE,
} dock_locate_status_t;

typedef enum {
    DOCK_PANE_SELECT = 0,
    DOCK_PANE_ZOOM = 1,
    DOCK_PANE_UNZOOM = 2,
} dock_pane_action_t;

typedef enum {
    DOCK_VOICE_IDLE, DOCK_VOICE_SENDING, DOCK_VOICE_RECEIVED, DOCK_VOICE_FAILED,
} dock_voice_delivery_t;

typedef enum {
    DOCK_VOICE_MORE, DOCK_VOICE_COMPLETE, DOCK_VOICE_CANCEL,
} dock_voice_action_t;

enum { DOCK_VOICE_REVIEW_BYTES = 4096 };
typedef enum {
    DOCK_REVIEW_IDLE, DOCK_REVIEW_WAITING, DOCK_REVIEW_READY, DOCK_REVIEW_SUBMITTING,
    DOCK_REVIEW_CANCELLED, DOCK_REVIEW_NO_SPEECH, DOCK_REVIEW_FAILED, DOCK_REVIEW_QUEUED,
    DOCK_REVIEW_QUEUE_FAILED,
} dock_voice_review_status_t;

typedef struct {
    uint32_t revision;
    dock_voice_review_status_t status;
    char text[DOCK_VOICE_REVIEW_BYTES + 1];
} dock_voice_review_t;

esp_err_t dock_ble_start(void);
void dock_ble_set_reconnect_enabled(bool enabled);
void dock_ble_open_pairing(void);
bool dock_ble_forget_peer(const dock_ble_peer_id_t *id);
void dock_ble_get_state(dock_ble_state_t *out);
void dock_ble_locate_thread(const uint8_t id[DOCK_THREAD_ID_BYTES], uint32_t source_id, dock_pane_action_t action);
dock_locate_status_t dock_ble_get_locate_status(void);
// 录音任务保留缓冲区，直到蓝牙状态不再是 DOCK_VOICE_SENDING。
bool dock_ble_begin_voice(const dock_session_row_t *thread, const uint8_t *adpcm);
void dock_ble_mark_voice_released(void);
void dock_ble_update_voice(size_t size, dock_voice_action_t action);
dock_voice_delivery_t dock_ble_voice_status(void);
dock_voice_review_status_t dock_ble_voice_review_status(void);
bool dock_ble_read_voice_review(dock_voice_review_t *out, uint32_t revision);
bool dock_ble_voice_decide(bool send);
void dock_ble_voice_leave_review(void);

#ifdef __cplusplus
}
#endif
