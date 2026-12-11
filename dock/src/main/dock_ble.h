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
    DOCK_BLE_NAME_LENGTH = 24,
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

esp_err_t dock_ble_start(void);
void dock_ble_set_reconnect_enabled(bool enabled);
void dock_ble_open_pairing(void);
bool dock_ble_forget_peer(const dock_ble_peer_id_t *id);
void dock_ble_get_state(dock_ble_state_t *out);
void dock_ble_locate_thread(const uint8_t id[DOCK_THREAD_ID_BYTES], uint32_t source_id);
dock_locate_status_t dock_ble_get_locate_status(void);

#ifdef __cplusplus
}
#endif
