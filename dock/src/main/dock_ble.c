#include "dock_ble.h"
#include "dock_sessions.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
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
static const ble_uuid128_t voice_uuid = BLE_UUID128_INIT(
    0xd8, 0x11, 0x8a, 0xcf, 0x17, 0x54, 0x97, 0xaa,
    0x80, 0x4b, 0xd1, 0x7c, 0x9a, 0x3d, 0xdd, 0xaa);
static const ble_uuid128_t voice_data_uuid = BLE_UUID128_INIT(
    0x53, 0xef, 0x2d, 0x2a, 0xa8, 0x9a, 0x38, 0x80,
    0xde, 0x47, 0x84, 0x5f, 0x06, 0x4b, 0xa8, 0xc3);
static const ble_uuid128_t voice_review_uuid = BLE_UUID128_INIT(
    0x27, 0x7a, 0x47, 0x82, 0x86, 0xf9, 0x45, 0xaf,
    0xed, 0x40, 0x24, 0x60, 0x18, 0xf0, 0x97, 0xde);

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
static struct ble_npl_event voice_event;
static struct ble_npl_event review_event;
static struct ble_npl_callout pairing_timeout;
static struct ble_npl_callout locate_timeout;
static struct ble_npl_callout voice_timeout;
static struct ble_npl_callout voice_retry;
static portMUX_TYPE state_lock = portMUX_INITIALIZER_UNLOCKED;
static dock_ble_state_t state = {.passkey = -1};
static dock_ble_peer_id_t forget_target;
static bool forget_pending;
static uint16_t locate_value_handle;
static uint16_t voice_value_handle;
static uint16_t voice_data_handle;
static uint16_t voice_review_handle;
static uint16_t locate_indicating = BLE_HS_CONN_HANDLE_NONE;
static uint16_t voice_indicating = BLE_HS_CONN_HANDLE_NONE;
static uint16_t review_indicating = BLE_HS_CONN_HANDLE_NONE;
static bool voice_event_scheduled;
static bool review_event_scheduled;
static bool voice_subscribed[DOCK_BLE_MAX_LINKS];
static bool voice_data_subscribed[DOCK_BLE_MAX_LINKS];
static struct {
    const uint8_t *adpcm;
    size_t size;
    size_t offset;
    size_t confirmed;
    size_t confirmed_at_release;
    int64_t released_at;
    int64_t audio_confirmed_at;
    int64_t end_sent_at;
    uint8_t id[DOCK_THREAD_ID_BYTES];
    uint8_t token[4];
    uint32_t source_id;
    uint16_t handle;
    unsigned header_parts;
    dock_voice_action_t action;
    bool terminal_sent;
    bool timing_sent;
    bool fast;
    bool awaiting_batch;
    unsigned stalled_batches;
    bool review_allowed;
    dock_voice_delivery_t status;
} voice;
static struct {
    char *text;
    uint32_t revision;
    dock_voice_review_status_t status;
    uint8_t token[4];
    uint16_t handle;
    uint16_t expected;
    uint16_t written;
    bool decision_pending;
    bool decision_send;
    int64_t decision_at;
} review;
typedef struct {
    uint8_t id[DOCK_THREAD_ID_BYTES];
    uint32_t source_id;
    dock_pane_action_t action;
} locate_request_t;
static locate_request_t locate_queue[8];
static unsigned locate_count;
static struct {
    locate_request_t request;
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

// 调用方持有 state_lock。
static void set_review_status(dock_voice_review_status_t status)
{
    review.status = status;
    ++review.revision;
}

static void schedule_review_decision(void)
{
    portENTER_CRITICAL(&state_lock);
    const bool enqueue = review.decision_pending && !review_event_scheduled;
    if (enqueue) review_event_scheduled = true;
    portEXIT_CRITICAL(&state_lock);
    if (enqueue) ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &review_event);
}

dock_voice_review_status_t dock_ble_voice_review_status(void)
{
    const int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&state_lock);
    if (review.status == DOCK_REVIEW_SUBMITTING && now - review.decision_at >= 15000000) {
        review.decision_pending = false;
        set_review_status(DOCK_REVIEW_QUEUE_FAILED);
    }
    const dock_voice_review_status_t status = review.status;
    portEXIT_CRITICAL(&state_lock);
    return status;
}

bool dock_ble_read_voice_review(dock_voice_review_t *out, uint32_t revision)
{
    portENTER_CRITICAL(&state_lock);
    const bool changed = review.revision != revision;
    if (changed) {
        out->status = review.status;
        out->revision = review.revision;
        if (out->status == DOCK_REVIEW_READY) memcpy(out->text, review.text, review.written + 1);
        else out->text[0] = '\0';
    }
    portEXIT_CRITICAL(&state_lock);
    return changed;
}

bool dock_ble_voice_decide(bool send)
{
    const int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&state_lock);
    const bool allowed = review.status == DOCK_REVIEW_READY || (!send && review.status == DOCK_REVIEW_WAITING);
    if (allowed) {
        review.decision_pending = true;
        review.decision_send = send;
        review.decision_at = now;
        set_review_status(send ? DOCK_REVIEW_SUBMITTING : DOCK_REVIEW_CANCELLED);
    }
    portEXIT_CRITICAL(&state_lock);
    if (allowed) schedule_review_decision();
    return allowed;
}

void dock_ble_voice_leave_review(void)
{
    portENTER_CRITICAL(&state_lock);
    voice.review_allowed = false;
    portEXIT_CRITICAL(&state_lock);
    dock_ble_voice_decide(false);
}

static void send_review_decision(struct ble_npl_event *event)
{
    uint8_t packet[5];
    portENTER_CRITICAL(&state_lock);
    review_event_scheduled = false;
    const uint16_t handle = review.handle;
    const bool send = review.decision_send;
    const bool ready_to_send = review.decision_pending && locate_indicating != handle &&
                               voice_indicating != handle && review_indicating == BLE_HS_CONN_HANDLE_NONE;
    if (ready_to_send) {
        memcpy(packet, review.token, sizeof(review.token));
        packet[4] = send;
        review.decision_pending = false;
    }
    portEXIT_CRITICAL(&state_lock);
    if (!ready_to_send) return;

    struct ble_gap_conn_desc conn;
    if (!ble_gap_conn_find(handle, &conn) && is_online(&conn)) {
        struct os_mbuf *value = ble_hs_mbuf_from_flat(packet, sizeof(packet));
        if (value) {
            review_indicating = handle;
            if (!ble_gatts_indicate_custom(handle, voice_review_handle, value)) return;
        }
    }
    if (send) {
        portENTER_CRITICAL(&state_lock);
        if (review.status == DOCK_REVIEW_SUBMITTING) set_review_status(DOCK_REVIEW_QUEUE_FAILED);
        portEXIT_CRITICAL(&state_lock);
    }
}

static void disconnect_review(uint16_t handle)
{
    portENTER_CRITICAL(&state_lock);
    if (review.handle == handle || handle == BLE_HS_CONN_HANDLE_NONE) {
        review.decision_pending = false;
        if (review.status == DOCK_REVIEW_WAITING || review.status == DOCK_REVIEW_READY)
            set_review_status(DOCK_REVIEW_FAILED);
        else if (review.status == DOCK_REVIEW_SUBMITTING)
            set_review_status(DOCK_REVIEW_QUEUE_FAILED);
    }
    portEXIT_CRITICAL(&state_lock);
}

dock_voice_delivery_t dock_ble_voice_status(void)
{
    portENTER_CRITICAL(&state_lock);
    dock_voice_delivery_t status = voice.status;
    portEXIT_CRITICAL(&state_lock);
    return status;
}

static void schedule_voice_chunk(void)
{
    portENTER_CRITICAL(&state_lock);
    const bool enqueue = !voice_event_scheduled;
    voice_event_scheduled = true;
    portEXIT_CRITICAL(&state_lock);
    if (enqueue) ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &voice_event);
}

bool dock_ble_begin_voice(const dock_session_row_t *thread, const uint8_t *adpcm)
{
    portENTER_CRITICAL(&state_lock);
    bool accepted = state.ready && voice.status != DOCK_VOICE_SENDING && !review.decision_pending;
    if (accepted) {
        voice.status = DOCK_VOICE_SENDING;
        voice.handle = BLE_HS_CONN_HANDLE_NONE;
        voice.source_id = thread->source_id;
        memcpy(voice.id, thread->thread_id, sizeof(voice.id));
        voice.adpcm = adpcm;
        voice.size = 0;
        voice.offset = 0;
        voice.confirmed = 0;
        voice.confirmed_at_release = 0;
        voice.released_at = 0;
        voice.audio_confirmed_at = 0;
        voice.end_sent_at = 0;
        voice.header_parts = 0;
        voice.action = DOCK_VOICE_MORE;
        voice.terminal_sent = false;
        voice.timing_sent = false;
        voice.fast = false;
        voice.awaiting_batch = false;
        voice.stalled_batches = 0;
        voice.review_allowed = true;
        set_review_status(DOCK_REVIEW_IDLE);
    }
    portEXIT_CRITICAL(&state_lock);
    if (accepted) schedule_voice_chunk();
    return accepted;
}

void dock_ble_mark_voice_released(void)
{
    const int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&state_lock);
    if (voice.status == DOCK_VOICE_SENDING && !voice.released_at) {
        voice.released_at = now;
        voice.confirmed_at_release = voice.confirmed;
    }
    portEXIT_CRITICAL(&state_lock);
}

void dock_ble_update_voice(size_t size, dock_voice_action_t action)
{
    portENTER_CRITICAL(&state_lock);
    const bool active = voice.status == DOCK_VOICE_SENDING;
    if (active) {
        voice.size = size;
        voice.action = action;
    }
    portEXIT_CRITICAL(&state_lock);
    if (active) schedule_voice_chunk();
}

static void finish_voice(dock_voice_delivery_t status)
{
    ble_npl_callout_stop(&voice_timeout);
    ble_npl_callout_stop(&voice_retry);
    portENTER_CRITICAL(&state_lock);
    if (voice.status == DOCK_VOICE_SENDING) {
        voice.adpcm = NULL;
        voice.status = status;
    }
    portEXIT_CRITICAL(&state_lock);
}

static void expire_voice(struct ble_npl_event *event)
{
    finish_voice(DOCK_VOICE_FAILED);
}

static void retry_voice(struct ble_npl_event *event)
{
    schedule_voice_chunk();
}

static void write_voice_u24(uint8_t *out, size_t value)
{
    for (unsigned i = 0; i < 3; ++i) out[i] = value >> (8 * i);
}

// 音频每批最多六个通知，保留发送缓存直到 Server 确认连续偏移。
static bool send_voice_batch(size_t size, dock_voice_action_t action)
{
    if (voice.awaiting_batch) return false;
    if (voice.offset > voice.confirmed) return true;
    enum { MAX_CHUNKS = 6, HEADER = 7 };
    uint8_t packet[241];
    const uint16_t mtu = ble_att_mtu(voice.handle);
    if (mtu < 23) {
        finish_voice(DOCK_VOICE_FAILED);
        return false;
    }
    size_t capacity = mtu - 3U - HEADER;
    if (capacity > sizeof(packet) - HEADER) capacity = sizeof(packet) - HEADER;
    const size_t ready_bytes = size - voice.offset;
    if (action == DOCK_VOICE_MORE && ready_bytes < capacity * MAX_CHUNKS) {
        ble_npl_callout_stop(&voice_timeout);
        return false;
    }

    memcpy(packet, voice.token, sizeof(voice.token));
    for (unsigned i = 0; i < MAX_CHUNKS && voice.offset < size; ++i) {
        size_t chunk = size - voice.offset;
        if (chunk > capacity) chunk = capacity;
        write_voice_u24(packet + sizeof(voice.token), voice.offset);
        memcpy(packet + HEADER, voice.adpcm + voice.offset, chunk);
        struct os_mbuf *value = ble_hs_mbuf_from_flat(packet, HEADER + chunk);
        const int rc = value ? ble_gatts_notify_custom(voice.handle, voice_data_handle, value) : BLE_HS_ENOMEM;
        if (rc == BLE_HS_ENOMEM || rc == BLE_HS_EBUSY || rc == BLE_HS_EAGAIN) {
            if (voice.offset > voice.confirmed) break;
            if (!ble_npl_callout_is_active(&voice_timeout))
                ble_npl_callout_reset(&voice_timeout, ble_npl_time_ms_to_ticks32(10000));
            ble_npl_callout_reset(&voice_retry, ble_npl_time_ms_to_ticks32(20));
            return false;
        }
        if (rc) {
            finish_voice(DOCK_VOICE_FAILED);
            return false;
        }
        if (voice.offset == voice.confirmed)
            ble_npl_callout_reset(&voice_timeout, ble_npl_time_ms_to_ticks32(10000));
        voice.offset += chunk;
    }
    return voice.offset > voice.confirmed;
}

static void send_voice_chunk(struct ble_npl_event *event)
{
    portENTER_CRITICAL(&state_lock);
    voice_event_scheduled = false;
    const bool active = voice.status == DOCK_VOICE_SENDING;
    const size_t size = voice.size;
    const dock_voice_action_t action = voice.action;
    const int64_t released_at = voice.released_at;
    const size_t confirmed_at_release = voice.confirmed_at_release;
    portEXIT_CRITICAL(&state_lock);
    if (!active) return;
    if (action == DOCK_VOICE_CANCEL && !voice.header_parts) {
        finish_voice(DOCK_VOICE_IDLE);
        return;
    }
    if (voice.handle == BLE_HS_CONN_HANDLE_NONE) {
        voice.handle = dock_sessions_publisher(voice.source_id, voice.id);
        struct ble_gap_conn_desc conn;
        bool subscribed = false;
        for (unsigned i = 0; i < DOCK_BLE_MAX_LINKS; ++i) {
            if (links[i] == voice.handle && voice_subscribed[i]) {
                subscribed = true;
                voice.fast = voice_data_subscribed[i];
            }
        }
        if (!subscribed || ble_gap_conn_find(voice.handle, &conn) || !is_online(&conn)) {
            finish_voice(DOCK_VOICE_FAILED);
            return;
        }
        esp_fill_random(voice.token, sizeof(voice.token));
        ble_npl_callout_reset(&voice_timeout, ble_npl_time_ms_to_ticks32(10000));
    }
    if (locate_indicating == voice.handle || voice_indicating != BLE_HS_CONN_HANDLE_NONE ||
        review_indicating == voice.handle) return;
    if (voice.terminal_sent) {
        if (action == DOCK_VOICE_CANCEL) finish_voice(DOCK_VOICE_IDLE);
        return;
    }

    uint8_t packet[241];
    size_t length;
    if (action == DOCK_VOICE_CANCEL) {
        packet[0] = 7;
        length = 1;
        voice.terminal_sent = true;
    } else if (voice.header_parts == 0) {
        packet[0] = 1;
        memcpy(packet + 1, voice.id, sizeof(voice.id));
        length = 1 + sizeof(voice.id);
        ++voice.header_parts;
    } else if (voice.header_parts == 1) {
        packet[0] = voice.fast ? 9 : 5;
        memcpy(packet + 1, voice.token, sizeof(voice.token));
        length = 1 + sizeof(voice.token);
        ++voice.header_parts;
    } else if (size == voice.confirmed && action == DOCK_VOICE_COMPLETE) {
        if (released_at && !voice.timing_sent) {
            const size_t backlog = size - confirmed_at_release;
            const uint32_t drain_ms = voice.audio_confirmed_at > released_at
                ? (voice.audio_confirmed_at - released_at) / 1000 : 0;
            const uint16_t mtu = ble_att_mtu(voice.handle);
            packet[0] = 8;
            for (unsigned i = 0; i < 3; ++i) packet[1 + i] = backlog >> (8 * i);
            for (unsigned i = 0; i < 4; ++i) packet[4 + i] = drain_ms >> (8 * i);
            packet[8] = mtu;
            packet[9] = mtu >> 8;
            length = 10;
            voice.timing_sent = true;
        } else {
            packet[0] = 6;
            for (unsigned i = 0; i < 3; ++i) packet[1 + i] = size >> (8 * i);
            length = 4;
            voice.end_sent_at = esp_timer_get_time();
            voice.terminal_sent = true;
        }
    } else if (voice.fast) {
        if (!send_voice_batch(size, action)) return;
        packet[0] = 10;
        write_voice_u24(packet + 1, voice.offset);
        length = 4;
    } else {
        const uint16_t mtu = ble_att_mtu(voice.handle);
        if (mtu < 23) {
            finish_voice(DOCK_VOICE_FAILED);
            return;
        }
        size_t capacity = mtu - 4U;
        if (capacity > sizeof(packet) - 1) capacity = sizeof(packet) - 1;
        size_t chunk = size - voice.offset;
        if (!chunk || (chunk < capacity && action == DOCK_VOICE_MORE)) {
            ble_npl_callout_stop(&voice_timeout);
            return;
        }
        if (chunk > capacity) chunk = capacity;
        packet[0] = 3;
        memcpy(packet + 1, voice.adpcm + voice.offset, chunk);
        voice.offset += chunk;
        length = 1 + chunk;
    }
    if (packet[0] != 10) ble_npl_callout_reset(&voice_timeout, ble_npl_time_ms_to_ticks32(10000));
    struct os_mbuf *value = ble_hs_mbuf_from_flat(packet, length);
    if (!value) {
        if (packet[0] == 10) {
            ble_npl_callout_reset(&voice_retry, ble_npl_time_ms_to_ticks32(20));
            return;
        }
        finish_voice(DOCK_VOICE_FAILED);
        return;
    }
    if (packet[0] == 10) voice.awaiting_batch = true;
    voice_indicating = voice.handle;
    // 发送失败和对端确认都由 BLE_GAP_EVENT_NOTIFY_TX 处理。
    ble_gatts_indicate_custom(voice.handle, voice_value_handle, value);
}

dock_locate_status_t dock_ble_get_locate_status(void)
{
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&state_lock);
    if (locate.status != DOCK_LOCATE_PENDING && now - locate.updated_at >= 4000000) {
        locate.status = DOCK_LOCATE_IDLE;
    }
    dock_locate_status_t status = locate.status;
    portEXIT_CRITICAL(&state_lock);
    return status;
}

static void schedule_locate(void)
{
    ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &locate_event);
}

void dock_ble_locate_thread(const uint8_t id[DOCK_THREAD_ID_BYTES], uint32_t source_id, dock_pane_action_t action)
{
    static const uint8_t empty[DOCK_THREAD_ID_BYTES];
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&state_lock);
    bool busy = locate.status == DOCK_LOCATE_PENDING || locate_count != 0;
    bool valid = state.ready && source_id && memcmp(id, empty, sizeof(empty)) != 0;
    bool enqueue = valid && locate_count < sizeof(locate_queue) / sizeof(locate_queue[0]) &&
                   (!busy || action != DOCK_PANE_SELECT);
    if (enqueue) {
        locate_request_t *request = &locate_queue[locate_count++];
        request->source_id = source_id;
        request->action = action;
        memcpy(request->id, id, sizeof(request->id));
    } else if (!busy) {
        locate.status = DOCK_LOCATE_UNAVAILABLE;
        locate.updated_at = now;
    }
    portEXIT_CRITICAL(&state_lock);
    if (enqueue) schedule_locate();
}

static void send_locate_request(struct ble_npl_event *event)
{
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&state_lock);
    if (locate.status == DOCK_LOCATE_PENDING && now - locate.updated_at >= 12000000) {
        locate.status = DOCK_LOCATE_FAILED;
        locate.updated_at = now;
    }
    bool starting = locate.status != DOCK_LOCATE_PENDING && locate_count != 0;
    if (starting) {
        locate.request = locate_queue[0];
        --locate_count;
        memmove(locate_queue, locate_queue + 1, locate_count * sizeof(locate_queue[0]));
        locate.handle = BLE_HS_CONN_HANDLE_NONE;
        locate.status = DOCK_LOCATE_PENDING;
        locate.updated_at = now;
    }
    bool unsent = locate.status == DOCK_LOCATE_PENDING && locate.handle == BLE_HS_CONN_HANDLE_NONE;
    locate_request_t request = locate.request;
    portEXIT_CRITICAL(&state_lock);
    if (!unsent) return;
    if (starting) ble_npl_callout_reset(&locate_timeout, ble_npl_time_ms_to_ticks32(12000));

    const uint16_t handle = dock_sessions_publisher(request.source_id,
        request.action == DOCK_PANE_UNZOOM ? NULL : request.id);
    if (handle != BLE_HS_CONN_HANDLE_NONE &&
        (locate_indicating != BLE_HS_CONN_HANDLE_NONE || voice_indicating == handle || review_indicating == handle)) return;
    struct ble_gap_conn_desc conn;
    if (handle != BLE_HS_CONN_HANDLE_NONE && ble_gap_conn_find(handle, &conn) == 0 && is_online(&conn)) {
        uint8_t frame[DOCK_THREAD_ID_BYTES + 1];
        memcpy(frame, request.id, sizeof(request.id));
        frame[DOCK_THREAD_ID_BYTES] = request.action;
        const size_t length = request.action == DOCK_PANE_SELECT ? DOCK_THREAD_ID_BYTES : sizeof(frame);
        struct os_mbuf *packet = ble_hs_mbuf_from_flat(frame, length);
        if (packet) {
            portENTER_CRITICAL(&state_lock);
            locate.handle = handle;
            portEXIT_CRITICAL(&state_lock);
            locate_indicating = handle;
            if (ble_gatts_indicate_custom(handle, locate_value_handle, packet) == 0) return;
            locate_indicating = BLE_HS_CONN_HANDLE_NONE;
        }
    }

    portENTER_CRITICAL(&state_lock);
    locate.status = DOCK_LOCATE_UNAVAILABLE;
    locate.updated_at = esp_timer_get_time();
    bool queued = locate_count != 0;
    portEXIT_CRITICAL(&state_lock);
    if (queued) schedule_locate();
}

static void expire_locate(struct ble_npl_event *event)
{
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&state_lock);
    int64_t remaining_ms = locate.status == DOCK_LOCATE_PENDING
        ? (12000000 - (now - locate.updated_at) + 999) / 1000 : 0;
    portEXIT_CRITICAL(&state_lock);
    if (remaining_ms > 0) {
        ble_npl_callout_reset(&locate_timeout, ble_npl_time_ms_to_ticks32(remaining_ms + 1));
    } else {
        schedule_locate();
    }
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
        disconnect_review(handle);
        if (review_indicating == handle) {
            review_indicating = BLE_HS_CONN_HANDLE_NONE;
            schedule_review_decision();
        }
        if (locate_indicating == handle) locate_indicating = BLE_HS_CONN_HANDLE_NONE;
        if (voice_indicating == handle) {
            voice_indicating = BLE_HS_CONN_HANDLE_NONE;
            if (dock_ble_voice_status() == DOCK_VOICE_SENDING && voice.handle != handle)
                schedule_voice_chunk();
        }
        if (dock_ble_voice_status() == DOCK_VOICE_SENDING && voice.handle == handle)
            finish_voice(DOCK_VOICE_FAILED);
        dock_sessions_disconnect(handle);
        portENTER_CRITICAL(&state_lock);
        if (locate.status == DOCK_LOCATE_PENDING && locate.handle == handle) {
            locate.status = DOCK_LOCATE_UNAVAILABLE;
            locate.updated_at = esp_timer_get_time();
        }
        portEXIT_CRITICAL(&state_lock);
        schedule_locate();
        for (unsigned i = 0; i < DOCK_BLE_MAX_LINKS; ++i) {
            if (links[i] == handle) {
                links[i] = BLE_HS_CONN_HANDLE_NONE;
                voice_subscribed[i] = false;
                voice_data_subscribed[i] = false;
            }
        }
        if (pairing_handle == handle) clear_pairing();
        ESP_LOGI(TAG, "BLE link closed (%u link(s))", link_count());
        break;
    case BLE_GAP_EVENT_SUBSCRIBE:
        if (event->subscribe.attr_handle == voice_value_handle || event->subscribe.attr_handle == voice_data_handle) {
            for (unsigned i = 0; i < DOCK_BLE_MAX_LINKS; ++i) {
                if (links[i] != event->subscribe.conn_handle) continue;
                if (event->subscribe.attr_handle == voice_value_handle)
                    voice_subscribed[i] = event->subscribe.cur_indicate;
                else
                    voice_data_subscribed[i] = event->subscribe.cur_notify;
            }
        }
        return 0;
    case BLE_GAP_EVENT_NOTIFY_TX:
        if (!event->notify_tx.indication || !event->notify_tx.status) return 0;
        handle = event->notify_tx.conn_handle;
        if (event->notify_tx.attr_handle == locate_value_handle && locate_indicating == handle) {
            locate_indicating = BLE_HS_CONN_HANDLE_NONE;
            schedule_review_decision();
            if (dock_ble_voice_status() == DOCK_VOICE_SENDING && voice.handle == handle)
                schedule_voice_chunk();
        } else if (event->notify_tx.attr_handle == voice_value_handle && voice_indicating == handle) {
            voice_indicating = BLE_HS_CONN_HANDLE_NONE;
            schedule_review_decision();
            if (dock_ble_voice_status() == DOCK_VOICE_SENDING) {
                const int status = event->notify_tx.status;
                if (status != BLE_HS_EDONE && voice.handle == handle) {
                    if (voice.awaiting_batch && !voice.terminal_sent &&
                        (status == BLE_HS_ENOMEM || status == BLE_HS_EBUSY || status == BLE_HS_EAGAIN)) {
                        voice.awaiting_batch = false;
                        ble_npl_callout_reset(&voice_retry, ble_npl_time_ms_to_ticks32(20));
                    } else {
                        finish_voice(DOCK_VOICE_FAILED);
                    }
                } else {
                    if (voice.handle == handle && !voice.fast) {
                        portENTER_CRITICAL(&state_lock);
                        if (voice.confirmed < voice.offset) {
                            voice.confirmed = voice.offset;
                            voice.audio_confirmed_at = esp_timer_get_time();
                        }
                        portEXIT_CRITICAL(&state_lock);
                    }
                    schedule_voice_chunk();
                }
            }
        } else if (event->notify_tx.attr_handle == voice_review_handle && review_indicating == handle) {
            review_indicating = BLE_HS_CONN_HANDLE_NONE;
            if (event->notify_tx.status != BLE_HS_EDONE) disconnect_review(handle);
            schedule_review_decision();
            if (dock_ble_voice_status() == DOCK_VOICE_SENDING && voice.handle == handle)
                schedule_voice_chunk();
        }
        schedule_locate();
        return 0;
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
    dock_sessions_set_source_name(conn_handle, name);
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
    uint8_t packet[DOCK_THREAD_ID_BYTES + 2];
    uint16_t length = 0;
    if (ble_hs_mbuf_to_flat(ctxt->om, packet, sizeof(packet), &length) ||
        (length != sizeof(packet) - 1 && length != sizeof(packet)))
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    const uint8_t action = length == sizeof(packet) ? packet[DOCK_THREAD_ID_BYTES] : DOCK_PANE_SELECT;
    const uint8_t result = packet[length - 1];
    if (action > DOCK_PANE_UNZOOM || result > 2) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;

    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&state_lock);
    if (locate.status == DOCK_LOCATE_PENDING && locate.handle == conn_handle &&
        locate.request.action == action && memcmp(locate.request.id, packet, DOCK_THREAD_ID_BYTES) == 0) {
        locate.status = DOCK_LOCATE_FOUND + result;
        locate.updated_at = now;
    }
    portEXIT_CRITICAL(&state_lock);
    schedule_locate();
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

static int access_voice(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    struct ble_gap_conn_desc conn;
    if (ble_gap_conn_find(conn_handle, &conn) || !is_online(&conn)) return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
    uint8_t token[sizeof(voice.token) + 1];
    uint16_t length = 0;
    if (ble_hs_mbuf_to_flat(ctxt->om, token, sizeof(token), &length) ||
        (length != sizeof(voice.token) && (length != sizeof(token) || token[4] != 1)))
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    portENTER_CRITICAL(&state_lock);
    const bool committing = voice.status == DOCK_VOICE_SENDING && voice.action == DOCK_VOICE_COMPLETE;
    const int64_t released_at = voice.released_at;
    portEXIT_CRITICAL(&state_lock);
    if (!committing || voice.handle != conn_handle ||
        !voice.terminal_sent || memcmp(voice.token, token, sizeof(voice.token)))
        return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    if (length == sizeof(token)) {
        portENTER_CRITICAL(&state_lock);
        if (voice.review_allowed) {
            review.handle = conn_handle;
            memcpy(review.token, token, sizeof(review.token));
            review.expected = review.written = 0;
            set_review_status(review.text ? DOCK_REVIEW_WAITING : DOCK_REVIEW_FAILED);
        }
        portEXIT_CRITICAL(&state_lock);
    }
    const int64_t now = esp_timer_get_time();
    ESP_LOGI(TAG, "Voice %02x%02x%02x%02x: end-to-ack=%lld ms, release-to-ack=%lld ms",
             token[0], token[1], token[2], token[3], (long long)((now - voice.end_sent_at) / 1000),
             released_at ? (long long)((now - released_at) / 1000) : -1LL);
    finish_voice(DOCK_VOICE_RECEIVED);
    return 0;
}

static int access_voice_data(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    struct ble_gap_conn_desc conn;
    if (ble_gap_conn_find(conn_handle, &conn) || !is_online(&conn)) return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
    uint8_t packet[7];
    uint16_t length = 0;
    if (ble_hs_mbuf_to_flat(ctxt->om, packet, sizeof(packet), &length) || length != sizeof(packet))
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    if (dock_ble_voice_status() != DOCK_VOICE_SENDING || voice.handle != conn_handle ||
        !voice.awaiting_batch || voice.terminal_sent || memcmp(voice.token, packet, sizeof(voice.token)))
        return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    const size_t confirmed = packet[4] | (size_t)packet[5] << 8 | (size_t)packet[6] << 16;
    if (confirmed < voice.confirmed || confirmed > voice.offset) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    if (confirmed > voice.confirmed) {
        portENTER_CRITICAL(&state_lock);
        voice.confirmed = confirmed;
        voice.audio_confirmed_at = esp_timer_get_time();
        portEXIT_CRITICAL(&state_lock);
        voice.stalled_batches = 0;
    } else if (++voice.stalled_batches >= 5) {
        finish_voice(DOCK_VOICE_FAILED);
        return 0;
    }
    voice.offset = confirmed;
    voice.awaiting_batch = false;
    schedule_voice_chunk();
    return 0;
}

static int access_voice_review(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    struct ble_gap_conn_desc conn;
    if (ble_gap_conn_find(conn_handle, &conn) || !is_online(&conn)) return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
    uint8_t packet[245];
    uint16_t length = 0;
    if (ble_hs_mbuf_to_flat(ctxt->om, packet, sizeof(packet), &length) || length < 6)
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;

    int rc = BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    portENTER_CRITICAL(&state_lock);
    if (review.handle != conn_handle || memcmp(review.token, packet + 1, sizeof(review.token))) goto done;
    if (review.status == DOCK_REVIEW_WAITING && packet[0] == 1 && length == 7) {
        const uint16_t expected = packet[5] | (uint16_t)packet[6] << 8;
        if (expected > 0 && expected <= DOCK_VOICE_REVIEW_BYTES) {
            review.expected = expected;
            review.written = 0;
            rc = 0;
        }
    } else if (review.status == DOCK_REVIEW_WAITING && packet[0] == 2 && review.expected &&
               length - 5 <= review.expected - review.written && !memchr(packet + 5, 0, length - 5)) {
        memcpy(review.text + review.written, packet + 5, length - 5);
        review.written += length - 5;
        if (review.written == review.expected) {
            review.text[review.written] = '\0';
            set_review_status(DOCK_REVIEW_READY);
        }
        rc = 0;
    } else if (packet[0] == 3 && length == 6) {
        if (review.status == DOCK_REVIEW_WAITING && (packet[5] == 1 || packet[5] == 2)) {
            set_review_status(packet[5] == 1 ? DOCK_REVIEW_FAILED : DOCK_REVIEW_NO_SPEECH);
            rc = 0;
        } else if (review.status == DOCK_REVIEW_SUBMITTING && (packet[5] == 3 || packet[5] == 4)) {
            set_review_status(packet[5] == 3 ? DOCK_REVIEW_QUEUED : DOCK_REVIEW_QUEUE_FAILED);
            rc = 0;
        }
    }
done:
    portEXIT_CRITICAL(&state_lock);
    return rc;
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
            {
                .uuid = &voice_uuid.u,
                .access_cb = access_voice,
                .val_handle = &voice_value_handle,
                .flags = BLE_GATT_CHR_F_INDICATE | BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC |
                         BLE_GATT_CHR_F_WRITE_AUTHEN,
                .min_key_size = 16,
            },
            {
                .uuid = &voice_data_uuid.u,
                .access_cb = access_voice_data,
                .val_handle = &voice_data_handle,
                .flags = BLE_GATT_CHR_F_NOTIFY | BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC |
                         BLE_GATT_CHR_F_WRITE_AUTHEN,
                .min_key_size = 16,
            },
            {
                .uuid = &voice_review_uuid.u,
                .access_cb = access_voice_review,
                .val_handle = &voice_review_handle,
                .flags = BLE_GATT_CHR_F_INDICATE | BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC |
                         BLE_GATT_CHR_F_WRITE_AUTHEN,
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
    finish_voice(DOCK_VOICE_FAILED);
    disconnect_review(BLE_HS_CONN_HANDLE_NONE);
    locate_indicating = voice_indicating = review_indicating = BLE_HS_CONN_HANDLE_NONE;
    memset(voice_subscribed, 0, sizeof(voice_subscribed));
    memset(voice_data_subscribed, 0, sizeof(voice_data_subscribed));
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
    if (!rc) rc = ble_npl_callout_init(&locate_timeout, nimble_port_get_dflt_eventq(), expire_locate, NULL);
    if (!rc) rc = ble_npl_callout_init(&voice_timeout, nimble_port_get_dflt_eventq(), expire_voice, NULL);
    if (!rc) rc = ble_npl_callout_init(&voice_retry, nimble_port_get_dflt_eventq(), retry_voice, NULL);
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
    ble_npl_event_init(&voice_event, send_voice_chunk, NULL);
    ble_npl_event_init(&review_event, send_review_decision, NULL);
    if (!review.text) review.text = heap_caps_malloc(DOCK_VOICE_REVIEW_BYTES + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!review.text) ESP_LOGW(TAG, "Could not allocate voice preview storage");
    nimble_port_freertos_init(host_task);
    return ESP_OK;
}
