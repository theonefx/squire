#include "dock_ble.h"
#include "dock_sessions.h"

#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "host/ble_hs.h"
#include "host/ble_sm.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "nvs_flash.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#define PAIRING_WINDOW_MS 60000

static const char *TAG = "dock_ble";
static const ble_uuid128_t service_uuid = BLE_UUID128_INIT(
    0xf3, 0x20, 0xa3, 0xf4, 0xcb, 0x83, 0xe5, 0x9c,
    0x2b, 0x4e, 0x06, 0x12, 0x52, 0x04, 0xb3, 0x82);
static const ble_uuid128_t name_uuid = BLE_UUID128_INIT(
    0x1e, 0x45, 0x82, 0xbb, 0xde, 0x51, 0x7f, 0xa8,
    0x19, 0x4c, 0xea, 0x28, 0xdc, 0x39, 0x15, 0xc4);
static const ble_uuid128_t sessions_uuid = BLE_UUID128_INIT(
    0x76, 0xd2, 0x57, 0x9f, 0x03, 0x92, 0x09, 0x82,
    0xc4, 0x42, 0x0a, 0xda, 0x3c, 0x85, 0x6c, 0x4b);
static const ble_uuid128_t dated_sessions_uuid = BLE_UUID128_INIT(
    0x2b, 0x17, 0xff, 0xfc, 0xc4, 0xb7, 0xc2, 0x9b,
    0x6b, 0x4b, 0x84, 0x78, 0xb6, 0x35, 0x9b, 0xa0);
static const ble_uuid128_t locate_uuid = BLE_UUID128_INIT(
    0x62, 0x09, 0xb3, 0xc3, 0x60, 0x43, 0xab, 0x93,
    0x7d, 0x4f, 0x13, 0xfc, 0xdb, 0xec, 0x4e, 0x5d);
static const ble_uuid128_t focus_uuid = BLE_UUID128_INIT(
    0xd6, 0x52, 0xf6, 0x4d, 0xc6, 0xfe, 0xc7, 0x8c,
    0x2d, 0x4d, 0xda, 0xf8, 0xea, 0xa5, 0x3a, 0xed);

// 连接和绑定由 NimBLE 任务管理，界面只读取状态副本。
static uint16_t links[DOCK_BLE_MAX_LINKS];
static uint16_t pairing_handle = BLE_HS_CONN_HANDLE_NONE;
static int passkey = -1;
static bool ready;
static bool pairing_open;
static bool reconnect_enabled;
static bool advertising_for_pairing;
static uint8_t own_addr_type;
static nvs_handle_t names;
static struct ble_npl_event open_event;
static struct ble_npl_event forget_event;
static struct ble_npl_event advertise_event;
static struct ble_npl_event locate_event;
static struct ble_npl_callout pairing_timeout;
static portMUX_TYPE state_lock = portMUX_INITIALIZER_UNLOCKED;
static dock_ble_state_t state = {.passkey = -1};
static dock_ble_peer_id_t forget_target;
static bool forget_pending;
static uint16_t locate_value_handle;
static struct {
    uint8_t id[DOCK_THREAD_ID_BYTES];
    uint32_t source_id;
    uint16_t handle;
    dock_locate_status_t status;
    int64_t updated_at;
} locate;

void ble_store_config_init(void);
static int gap_event(struct ble_gap_event *event, void *arg);

static bool is_bonded(const ble_addr_t *peer)
{
    const struct ble_store_key_sec key = {.peer_addr = *peer};
    struct ble_store_value_sec security;
    return ble_store_read_our_sec(&key, &security) == 0 &&
           security.ltk_present && security.authenticated && security.sc;
}

static bool is_online(const struct ble_gap_conn_desc *conn)
{
    return conn->sec_state.encrypted && conn->sec_state.authenticated && is_bonded(&conn->peer_id_addr);
}

dock_locate_status_t dock_ble_get_locate_status(void)
{
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&state_lock);
    const int64_t elapsed = now - locate.updated_at;
    if (locate.status == DOCK_LOCATE_PENDING && elapsed >= 12000000) {
        locate.status = DOCK_LOCATE_FAILED;
        locate.updated_at = now;
    } else if (locate.status != DOCK_LOCATE_PENDING && elapsed >= 4000000) {
        locate.status = DOCK_LOCATE_IDLE;
    }
    dock_locate_status_t status = locate.status;
    portEXIT_CRITICAL(&state_lock);
    return status;
}

void dock_ble_locate_thread(const uint8_t id[DOCK_THREAD_ID_BYTES], uint32_t source_id)
{
    static const uint8_t empty[DOCK_THREAD_ID_BYTES];
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&state_lock);
    bool can_send = locate.status != DOCK_LOCATE_PENDING && state.ready && source_id &&
                    memcmp(id, empty, sizeof(empty)) != 0;
    if (locate.status != DOCK_LOCATE_PENDING) {
        locate.status = can_send ? DOCK_LOCATE_PENDING : DOCK_LOCATE_UNAVAILABLE;
        locate.updated_at = now;
        locate.handle = BLE_HS_CONN_HANDLE_NONE;
        locate.source_id = source_id;
        memcpy(locate.id, id, sizeof(locate.id));
    }
    portEXIT_CRITICAL(&state_lock);
    if (can_send) ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &locate_event);
}

static void send_locate_request(struct ble_npl_event *event)
{
    uint8_t id[DOCK_THREAD_ID_BYTES];
    portENTER_CRITICAL(&state_lock);
    bool pending = locate.status == DOCK_LOCATE_PENDING;
    uint32_t source_id = locate.source_id;
    memcpy(id, locate.id, sizeof(id));
    portEXIT_CRITICAL(&state_lock);
    if (!pending) return;

    const uint16_t handle = dock_sessions_publisher(source_id, id);
    struct ble_gap_conn_desc conn;
    if (handle != BLE_HS_CONN_HANDLE_NONE && ble_gap_conn_find(handle, &conn) == 0 && is_online(&conn)) {
        portENTER_CRITICAL(&state_lock);
        locate.handle = handle;
        portEXIT_CRITICAL(&state_lock);
        struct os_mbuf *packet = ble_hs_mbuf_from_flat(id, sizeof(id));
        if (packet && ble_gatts_indicate_custom(handle, locate_value_handle, packet) == 0) return;
    }

    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&state_lock);
    locate.status = DOCK_LOCATE_UNAVAILABLE;
    locate.updated_at = now;
    portEXIT_CRITICAL(&state_lock);
}

static unsigned link_count(void)
{
    unsigned count = 0;
    for (unsigned i = 0; i < DOCK_BLE_MAX_LINKS; ++i) {
        count += links[i] != BLE_HS_CONN_HANDLE_NONE;
    }
    return count;
}

static bool has_link(uint16_t handle)
{
    for (unsigned i = 0; i < DOCK_BLE_MAX_LINKS; ++i) {
        if (links[i] == handle) return true;
    }
    return false;
}

static bool track_link(uint16_t handle)
{
    if (has_link(handle)) return true;
    for (unsigned i = 0; i < DOCK_BLE_MAX_LINKS; ++i) {
        if (links[i] == BLE_HS_CONN_HANDLE_NONE) {
            links[i] = handle;
            return true;
        }
    }
    return false;
}

static void name_key(const ble_addr_t *peer, char key[16])
{
    snprintf(key, 16, "%02x%02x%02x%02x%02x%02x%02x",
             peer->type, peer->val[0], peer->val[1], peer->val[2],
             peer->val[3], peer->val[4], peer->val[5]);
}

static void read_name(const char *key, char name[DOCK_BLE_NAME_LENGTH + 1])
{
    size_t size = DOCK_BLE_NAME_LENGTH + 1;
    if (nvs_get_str(names, key, name, &size) != ESP_OK) {
        name[0] = '\0';
    }
}

static int saved_peers(ble_addr_t peers[DOCK_BLE_MAX_BONDS])
{
    int count = 0;
    return ble_store_util_bonded_peers(peers, &count, DOCK_BLE_MAX_BONDS) == 0 ? count : -1;
}

static void publish_state(void)
{
    dock_ble_state_t next = {
        .ready = ready,
        .pairing = pairing_open,
        .can_pair = ready && !pairing_open && link_count() < DOCK_BLE_MAX_LINKS,
        .passkey = passkey,
    };
    ble_addr_t peers[DOCK_BLE_MAX_BONDS];
    if (ready) {
        int count = saved_peers(peers);
        for (int i = 0; i < count; ++i) {
            if (!is_bonded(&peers[i])) continue;
            dock_ble_peer_t *peer = &next.peers[next.bond_count++];
            peer->id.type = peers[i].type;
            memcpy(peer->id.address, peers[i].val, sizeof(peer->id.address));
            char key[16];
            name_key(&peers[i], key);
            read_name(key, peer->name);
            for (unsigned j = 0; j < DOCK_BLE_MAX_LINKS; ++j) {
                struct ble_gap_conn_desc conn;
                if (links[j] != BLE_HS_CONN_HANDLE_NONE && ble_gap_conn_find(links[j], &conn) == 0 &&
                    ble_addr_cmp(&peers[i], &conn.peer_id_addr) == 0 && is_online(&conn)) {
                    peer->online = true;
                    ++next.online_count;
                    break;
                }
            }
        }
    }
    portENTER_CRITICAL(&state_lock);
    next.forgetting = forget_pending;
    next.forget_failed = state.forget_failed;
    state = next;
    portEXIT_CRITICAL(&state_lock);
}

void dock_ble_get_state(dock_ble_state_t *out)
{
    portENTER_CRITICAL(&state_lock);
    *out = state;
    portEXIT_CRITICAL(&state_lock);
}

static bool reconnect_is_enabled(void)
{
    portENTER_CRITICAL(&state_lock);
    bool enabled = reconnect_enabled;
    portEXIT_CRITICAL(&state_lock);
    return enabled;
}

static unsigned reconnect_peers(ble_addr_t peers[DOCK_BLE_MAX_BONDS])
{
    int count = saved_peers(peers);
    unsigned eligible = 0;
    for (int i = 0; i < count; ++i) {
        if (!is_bonded(&peers[i])) continue;
        struct ble_gap_conn_desc conn;
        if (ble_gap_conn_find_by_addr(&peers[i], &conn) == 0) continue;
        peers[eligible++] = peers[i];
    }
    return eligible;
}

static void advertise(struct ble_npl_event *event)
{
    publish_state();
    if (!ready) return;

    ble_addr_t peers[DOCK_BLE_MAX_BONDS];
    bool has_slot = link_count() < DOCK_BLE_MAX_LINKS;
    unsigned eligible = 0;
    if (has_slot && !pairing_open && reconnect_is_enabled()) {
        eligible = reconnect_peers(peers);
    }
    bool should_advertise = has_slot && (pairing_open || eligible > 0);
    if (ble_gap_adv_active()) {
        if (should_advertise && advertising_for_pairing == pairing_open) return;
        int rc = ble_gap_adv_stop();
        if (rc) {
            ESP_LOGW(TAG, "Cannot stop advertising: %d", rc);
            return;
        }
    }
    if (!should_advertise) return;

    struct ble_hs_adv_fields fields = {
        .flags = BLE_HS_ADV_F_BREDR_UNSUP | (pairing_open ? BLE_HS_ADV_F_DISC_GEN : 0),
        .uuids128 = &service_uuid,
        .num_uuids128 = 1,
        .uuids128_is_complete = 1,
    };
    struct ble_gap_adv_params params = {
        .conn_mode = BLE_GAP_CONN_MODE_UND,
        .disc_mode = pairing_open ? BLE_GAP_DISC_MODE_GEN : BLE_GAP_DISC_MODE_NON,
        .filter_policy = pairing_open ? BLE_HCI_ADV_FILT_NONE : BLE_HCI_ADV_FILT_BOTH,
    };
    int rc = pairing_open ? 0 : ble_gap_wl_set(peers, eligible);
    if (!rc) rc = ble_gap_adv_set_fields(&fields);
    if (!rc) rc = ble_gap_adv_start(own_addr_type, NULL, BLE_HS_FOREVER, &params, gap_event, NULL);
    if (rc) {
        ESP_LOGW(TAG, "Cannot advertise: %d", rc);
        return;
    }
    advertising_for_pairing = pairing_open;
    if (!pairing_open) ESP_LOGI(TAG, "Advertising for %u paired peer(s)", eligible);
}

static void schedule_advertising(void)
{
    ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &advertise_event);
}

void dock_ble_set_reconnect_enabled(bool enabled)
{
    portENTER_CRITICAL(&state_lock);
    reconnect_enabled = enabled;
    bool host_ready = state.ready;
    portEXIT_CRITICAL(&state_lock);
    if (host_ready) schedule_advertising();
}

static bool remove_peer(const ble_addr_t *peer)
{
    // NimBLE 需要先停止广播，才能从控制器移除该设备的地址解析密钥。
    if (ble_gap_adv_active() && ble_gap_adv_stop() != 0) return false;
    struct ble_gap_conn_desc conn;
    if (ble_gap_conn_find_by_addr(peer, &conn) == 0) {
        int rc = ble_gap_terminate(conn.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        if (rc && rc != BLE_HS_EALREADY && rc != BLE_HS_ENOTCONN) return false;
    }
    struct ble_store_key_sec key = {.peer_addr = *peer};
    struct ble_store_value_sec security;
    int local = ble_store_read_our_sec(&key, &security);
    int remote = ble_store_read_peer_sec(&key, &security);
    if ((local != BLE_HS_ENOENT || remote != BLE_HS_ENOENT) &&
        (ble_gap_unpair(peer) != 0 ||
         ble_store_read_our_sec(&key, &security) != BLE_HS_ENOENT ||
         ble_store_read_peer_sec(&key, &security) != BLE_HS_ENOENT)) {
        return false;
    }

    char alias_key[16];
    name_key(peer, alias_key);
    esp_err_t err = nvs_erase_key(names, alias_key);
    return err == ESP_ERR_NVS_NOT_FOUND || (err == ESP_OK && nvs_commit(names) == ESP_OK);
}

static void forget_peer(struct ble_npl_event *event)
{
    portENTER_CRITICAL(&state_lock);
    dock_ble_peer_id_t target = forget_target;
    portEXIT_CRITICAL(&state_lock);

    ble_addr_t peer = {.type = target.type};
    memcpy(peer.val, target.address, sizeof(peer.val));
    bool success = ready && remove_peer(&peer);
    ESP_LOGI(TAG, "%s", success ? "BLE bond forgotten" : "Could not forget BLE bond");

    portENTER_CRITICAL(&state_lock);
    forget_pending = false;
    state.forget_failed = !success;
    portEXIT_CRITICAL(&state_lock);
    publish_state();
    schedule_advertising();
}

bool dock_ble_forget_peer(const dock_ble_peer_id_t *id)
{
    portENTER_CRITICAL(&state_lock);
    bool accepted = state.ready && !forget_pending;
    if (accepted) {
        forget_target = *id;
        forget_pending = true;
        state.forgetting = true;
        state.forget_failed = false;
    }
    portEXIT_CRITICAL(&state_lock);
    if (accepted) ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &forget_event);
    return accepted;
}

static void clear_pairing(void)
{
    passkey = -1;
    pairing_handle = BLE_HS_CONN_HANDLE_NONE;
}

static void close_pairing(void)
{
    pairing_open = false;
    clear_pairing();
    ble_npl_callout_stop(&pairing_timeout);
}

static void expire_pairing(struct ble_npl_event *event)
{
    if (!pairing_open) return;
    if (pairing_handle != BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_terminate(pairing_handle, BLE_ERR_REM_USER_CONN_TERM);
    }
    close_pairing();
    schedule_advertising();
    ESP_LOGI(TAG, "Pairing window expired");
}

static void open_pairing(struct ble_npl_event *event)
{
    if (!ready || pairing_open || link_count() == DOCK_BLE_MAX_LINKS) return;
    if (ble_npl_callout_reset(&pairing_timeout, ble_npl_time_ms_to_ticks32(PAIRING_WINDOW_MS))) {
        ESP_LOGW(TAG, "Cannot start pairing timer");
        return;
    }
    pairing_open = true;
    schedule_advertising();
    ESP_LOGI(TAG, "Pairing window opened");
}

void dock_ble_open_pairing(void)
{
    dock_ble_state_t current;
    dock_ble_get_state(&current);
    if (current.can_pair) ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &open_event);
}

static bool can_accept_new_peer(void)
{
    // 首次认证逐台进行，屏幕同时只显示一个配对码。
    if (pairing_handle != BLE_HS_CONN_HANDLE_NONE) return false;
    ble_addr_t peers[DOCK_BLE_MAX_BONDS];
    int count = saved_peers(peers);
    return count >= 0 && count < DOCK_BLE_MAX_BONDS;
}

static int gap_event(struct ble_gap_event *event, void *arg)
{
    struct ble_gap_conn_desc conn;
    uint16_t handle;
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (!event->connect.status) {
            handle = event->connect.conn_handle;
            if (ble_gap_conn_find(handle, &conn)) {
                ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
                break;
            }
            bool known = is_bonded(&conn.peer_id_addr);
            bool allowed = known ? pairing_open || reconnect_is_enabled()
                                 : pairing_open && advertising_for_pairing && can_accept_new_peer();
            if ((!has_link(handle) && !allowed) || !track_link(handle)) {
                ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
                break;
            }
            if (!known) pairing_handle = handle;
            if (!is_online(&conn)) {
                int rc = ble_gap_security_initiate(handle);
                if (rc && rc != BLE_HS_EALREADY) ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
            }
        }
        break;
    case BLE_GAP_EVENT_PASSKEY_ACTION: {
        handle = event->passkey.conn_handle;
        if (!pairing_open || pairing_handle != handle || event->passkey.params.action != BLE_SM_IOACT_DISP) {
            ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
            break;
        }
        struct ble_sm_io io = {.action = BLE_SM_IOACT_DISP, .passkey = esp_random() % 1000000};
        if (ble_sm_inject_io(handle, &io) == 0) {
            passkey = (int)io.passkey;
        } else {
            ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
        }
        break;
    }
    case BLE_GAP_EVENT_ENC_CHANGE:
        handle = event->enc_change.conn_handle;
        if (event->enc_change.status || ble_gap_conn_find(handle, &conn) || !is_online(&conn)) {
            // 只清除本次新连接产生的未认证绑定，保留已有绑定。
            if (handle == pairing_handle && ble_gap_conn_find(handle, &conn) == 0 &&
                !is_bonded(&conn.peer_id_addr)) {
                ble_store_util_delete_peer(&conn.peer_id_addr);
            }
            ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
        } else if (has_link(handle) || ((pairing_open || reconnect_is_enabled()) && track_link(handle))) {
            // 使用已有密钥重连时，加密完成事件可能先于 CONNECT 到达。
            if (handle == pairing_handle) close_pairing();
            ESP_LOGI(TAG, "Authenticated connection established (%u link(s))", link_count());
        } else {
            ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
        }
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        handle = event->disconnect.conn.conn_handle;
        dock_sessions_disconnect(handle);
        for (unsigned i = 0; i < DOCK_BLE_MAX_LINKS; ++i) {
            if (links[i] == handle) links[i] = BLE_HS_CONN_HANDLE_NONE;
        }
        if (pairing_handle == handle) clear_pairing();
        ESP_LOGI(TAG, "BLE link closed (%u link(s))", link_count());
        break;
    case BLE_GAP_EVENT_REPEAT_PAIRING:
        return BLE_GAP_REPEAT_PAIRING_IGNORE;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        break;
    default:
        return 0;
    }
    schedule_advertising();
    return 0;
}

static int access_name(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    struct ble_gap_conn_desc conn;
    if (ble_gap_conn_find(conn_handle, &conn) || !is_online(&conn)) {
        return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
    }

    char key[16], stored[DOCK_BLE_NAME_LENGTH + 1];
    name_key(&conn.peer_id_addr, key);
    read_name(key, stored);
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        return os_mbuf_append(ctxt->om, stored, strlen(stored)) ? BLE_ATT_ERR_INSUFFICIENT_RES : 0;
    }

    char name[DOCK_BLE_NAME_LENGTH + 1];
    uint16_t length = 0;
    if (ble_hs_mbuf_to_flat(ctxt->om, name, DOCK_BLE_NAME_LENGTH, &length) || length == 0) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    for (unsigned i = 0; i < length; ++i) {
        if (name[i] < ' ' || name[i] > '~') return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    }
    name[length] = '\0';
    if (strcmp(name, stored) != 0) {
        if (nvs_set_str(names, key, name) != ESP_OK || nvs_commit(names) != ESP_OK) {
            return BLE_ATT_ERR_UNLIKELY;
        }
        publish_state();
    }
    return 0;
}

static int access_sessions(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    struct ble_gap_conn_desc conn;
    if (ble_gap_conn_find(conn_handle, &conn) || !is_online(&conn)) {
        return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
    }
    uint8_t packet[244];
    uint16_t length = 0;
    if (ble_hs_mbuf_to_flat(ctxt->om, packet, sizeof(packet), &length)) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    return dock_sessions_write(conn_handle, packet, length);
}

static int access_locate(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    struct ble_gap_conn_desc conn;
    if (ble_gap_conn_find(conn_handle, &conn) || !is_online(&conn)) return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
    uint8_t packet[DOCK_THREAD_ID_BYTES + 1];
    uint16_t length = 0;
    if (ble_hs_mbuf_to_flat(ctxt->om, packet, sizeof(packet), &length) || length != sizeof(packet))
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    if (packet[DOCK_THREAD_ID_BYTES] > 2) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;

    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&state_lock);
    if (locate.status == DOCK_LOCATE_PENDING && locate.handle == conn_handle &&
        memcmp(locate.id, packet, sizeof(locate.id)) == 0) {
        locate.status = DOCK_LOCATE_FOUND + packet[DOCK_THREAD_ID_BYTES];
        locate.updated_at = now;
    }
    portEXIT_CRITICAL(&state_lock);
    return 0;
}

static int access_focus(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    struct ble_gap_conn_desc conn;
    if (ble_gap_conn_find(conn_handle, &conn) || !is_online(&conn)) return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
    uint8_t id[DOCK_THREAD_ID_BYTES];
    uint16_t length = 0;
    if (ble_hs_mbuf_to_flat(ctxt->om, id, sizeof(id), &length) || length != sizeof(id))
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    dock_sessions_set_focus(conn_handle, id);
    return 0;
}

static const struct ble_gatt_svc_def services[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &service_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = &name_uuid.u,
                .access_cb = access_name,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC | BLE_GATT_CHR_F_READ_AUTHEN |
                         BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC | BLE_GATT_CHR_F_WRITE_AUTHEN,
                .min_key_size = 16,
            },
            {
                .uuid = &sessions_uuid.u,
                .access_cb = access_sessions,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC | BLE_GATT_CHR_F_WRITE_AUTHEN,
                .min_key_size = 16,
            },
            {
                .uuid = &locate_uuid.u,
                .access_cb = access_locate,
                .val_handle = &locate_value_handle,
                .flags = BLE_GATT_CHR_F_INDICATE | BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC |
                         BLE_GATT_CHR_F_WRITE_AUTHEN,
                .min_key_size = 16,
            },
            {
                .uuid = &focus_uuid.u,
                .access_cb = access_focus,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC | BLE_GATT_CHR_F_WRITE_AUTHEN,
                .min_key_size = 16,
            },
            {
                .uuid = &dated_sessions_uuid.u,
                .access_cb = access_sessions,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC | BLE_GATT_CHR_F_WRITE_AUTHEN,
                .min_key_size = 16,
            },
            {0},
        },
    },
    {0},
};

static void host_reset(int reason)
{
    ready = false;
    dock_sessions_disconnect(BLE_HS_CONN_HANDLE_NONE);
    for (unsigned i = 0; i < DOCK_BLE_MAX_LINKS; ++i) links[i] = BLE_HS_CONN_HANDLE_NONE;
    close_pairing();
    publish_state();
    ESP_LOGW(TAG, "NimBLE reset: %d", reason);
}

static void host_sync(void)
{
    struct ble_hs_adv_fields response = {
        .name = (const uint8_t *)SQUIRE_DOCK_NAME,
        .name_len = sizeof(SQUIRE_DOCK_NAME) - 1,
        .name_is_complete = 1,
    };
    int rc = ble_hs_util_ensure_addr(0);
    if (!rc) rc = ble_hs_id_infer_auto(0, &own_addr_type);
    if (!rc) rc = ble_gap_adv_rsp_set_fields(&response);
    if (rc) {
        ESP_LOGE(TAG, "Cannot initialize Bluetooth advertising: %d", rc);
        return;
    }
    ready = true;
    ble_svc_gatt_changed(1, UINT16_MAX);
    schedule_advertising();
    ESP_LOGI(TAG, "Bluetooth ready (%d connection slots)", DOCK_BLE_MAX_LINKS);
}

static void host_task(void *arg)
{
    nimble_port_run();
    nimble_port_freertos_deinit();
}

esp_err_t dock_ble_start(void)
{
    for (unsigned i = 0; i < DOCK_BLE_MAX_LINKS; ++i) links[i] = BLE_HS_CONN_HANDLE_NONE;
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) return err;
    err = nvs_open("dock_ble", NVS_READWRITE, &names);
    if (err != ESP_OK) return err;
    err = nimble_port_init();
    if (err != ESP_OK) {
        nvs_close(names);
        return err;
    }

    ble_hs_cfg.reset_cb = host_reset;
    ble_hs_cfg.sync_cb = host_sync;
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_DISPLAY_ONLY;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 1;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_store_config_init();
    ble_svc_gap_init();
    ble_svc_gatt_init();
    int rc = ble_svc_gap_device_name_set(SQUIRE_DOCK_NAME);
    if (!rc) rc = ble_gatts_count_cfg(services);
    if (!rc) rc = ble_gatts_add_svcs(services);
    if (!rc) rc = ble_npl_callout_init(&pairing_timeout, nimble_port_get_dflt_eventq(), expire_pairing, NULL);
    if (rc) {
        ESP_LOGE(TAG, "Cannot initialize Bluetooth services: %d", rc);
        nimble_port_deinit();
        nvs_close(names);
        return ESP_FAIL;
    }
    ble_npl_event_init(&open_event, open_pairing, NULL);
    ble_npl_event_init(&forget_event, forget_peer, NULL);
    ble_npl_event_init(&advertise_event, advertise, NULL);
    ble_npl_event_init(&locate_event, send_locate_request, NULL);
    nimble_port_freertos_init(host_task);
    return ESP_OK;
}
