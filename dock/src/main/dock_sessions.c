#include "dock_sessions.h"

#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "host/ble_hs.h"
#include "sdkconfig.h"

enum {
    SNAPSHOT_HEADER_BYTES = 5,
    LEGACY_ROW_HEADER_BYTES = 8,
    LOCATE_ROW_HEADER_BYTES = 3 + DOCK_THREAD_ID_BYTES,
    SNAPSHOT_MAX_BYTES = SNAPSHOT_HEADER_BYTES +
                         DOCK_SESSIONS_MAX_ROWS * (LOCATE_ROW_HEADER_BYTES + DOCK_SESSION_TITLE_BYTES),
};

static struct {
    uint8_t pending[SNAPSHOT_MAX_BYTES];
    dock_sessions_state_t parsed;
    dock_sessions_state_t published;
} *storage;
static size_t expected_length;
static size_t pending_length;
static uint8_t pending_version;
static int64_t last_write;
static uint16_t sender = BLE_HS_CONN_HANDLE_NONE;
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static struct {
    bool used;
    uint16_t handle;
    uint8_t id[DOCK_THREAD_ID_BYTES];
} focus_by_link[CONFIG_BT_NIMBLE_MAX_CONNECTIONS];

void dock_sessions_init(void)
{
    storage = heap_caps_calloc(1, sizeof(*storage), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!storage) ESP_LOGE("dock_sessions", "Could not allocate session storage");
}

static uint16_t read_u16(const uint8_t *bytes)
{
    return bytes[0] | (uint16_t)bytes[1] << 8;
}

static bool parse_snapshot(const uint8_t *bytes, size_t length)
{
    dock_sessions_state_t *parsed = &storage->parsed;
    parsed->total = read_u16(bytes);
    parsed->unread = read_u16(bytes + 2);
    parsed->row_count = bytes[4];
    if (parsed->unread > parsed->total || parsed->row_count > parsed->total ||
        parsed->row_count > DOCK_SESSIONS_MAX_ROWS) return false;

    size_t offset = SNAPSHOT_HEADER_BYTES;
    size_t header = pending_version == 2 ? LOCATE_ROW_HEADER_BYTES : LEGACY_ROW_HEADER_BYTES;
    for (unsigned i = 0; i < parsed->row_count; ++i) {
        if (length - offset < header) return false;
        const uint8_t *row = bytes + offset;
        size_t title_length = row[2];
        if (row[0] > THREAD_ERROR || row[1] > THREAD_UNREAD || title_length == 0 ||
            title_length > DOCK_SESSION_TITLE_BYTES ||
            length - offset - header < title_length ||
            memchr(row + header, '\0', title_length)) return false;

        dock_session_row_t *out = &parsed->rows[i];
        out->status = row[0];
        out->read_state = row[1];
        if (pending_version == 2) memcpy(out->thread_id, row + 3, sizeof(out->thread_id));
        else memset(out->thread_id, 0, sizeof(out->thread_id));
        memcpy(out->title, row + header, title_length);
        out->title[title_length] = '\0';
        offset += header + title_length;
    }
    return offset == length;
}

int dock_sessions_write(uint16_t handle, const uint8_t *packet, size_t length)
{
    if (!storage) return BLE_ATT_ERR_INSUFFICIENT_RES;
    if (length < 2) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    int64_t now = esp_timer_get_time();
    if (sender != BLE_HS_CONN_HANDLE_NONE && now - last_write > 10000000) {
        sender = BLE_HS_CONN_HANDLE_NONE;
    }
    if (packet[0] == 1) {
        if (length != 4 || (packet[1] != 1 && packet[1] != 2)) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
        if (sender != BLE_HS_CONN_HANDLE_NONE && sender != handle) return BLE_ATT_ERR_INSUFFICIENT_RES;
        size_t size = read_u16(packet + 2);
        if (size < SNAPSHOT_HEADER_BYTES || size > sizeof(storage->pending)) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        sender = handle;
        pending_version = packet[1];
        expected_length = size;
        pending_length = 0;
        last_write = now;
        return 0;
    }
    if (packet[0] != 2 || sender != handle) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    size_t chunk_length = length - 1;
    if (chunk_length > expected_length - pending_length) {
        sender = BLE_HS_CONN_HANDLE_NONE;
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    memcpy(storage->pending + pending_length, packet + 1, chunk_length);
    pending_length += chunk_length;
    last_write = now;
    if (pending_length < expected_length) return 0;

    sender = BLE_HS_CONN_HANDLE_NONE;
    if (!parse_snapshot(storage->pending, expected_length)) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    storage->parsed.source_handle = handle;
    storage->parsed.received = true;
    storage->parsed.online = true;
    portENTER_CRITICAL(&lock);
    storage->parsed.revision = storage->published.revision + 1;
    storage->published = storage->parsed;
    portEXIT_CRITICAL(&lock);
    ESP_LOGI("dock_sessions", "Session snapshot applied: %u sessions, %u unread",
             (unsigned)storage->parsed.total, (unsigned)storage->parsed.unread);
    return 0;
}

void dock_sessions_disconnect(uint16_t handle)
{
    if (sender == handle || handle == BLE_HS_CONN_HANDLE_NONE) sender = BLE_HS_CONN_HANDLE_NONE;
    portENTER_CRITICAL(&lock);
    for (unsigned i = 0; i < CONFIG_BT_NIMBLE_MAX_CONNECTIONS; ++i) {
        if (focus_by_link[i].handle == handle || handle == BLE_HS_CONN_HANDLE_NONE) focus_by_link[i].used = false;
    }
    if (storage && storage->published.online &&
        (storage->published.source_handle == handle || handle == BLE_HS_CONN_HANDLE_NONE)) {
        storage->published.online = false;
        ++storage->published.revision;
    }
    portEXIT_CRITICAL(&lock);
}

void dock_sessions_set_focus(uint16_t handle, const uint8_t id[DOCK_THREAD_ID_BYTES])
{
    int slot = -1;
    portENTER_CRITICAL(&lock);
    for (int i = 0; i < CONFIG_BT_NIMBLE_MAX_CONNECTIONS; ++i) {
        if (focus_by_link[i].used && focus_by_link[i].handle == handle) {
            slot = i;
            break;
        }
        if (!focus_by_link[i].used && slot < 0) slot = i;
    }
    if (slot >= 0) {
        focus_by_link[slot].used = true;
        focus_by_link[slot].handle = handle;
        memcpy(focus_by_link[slot].id, id, DOCK_THREAD_ID_BYTES);
    }
    portEXIT_CRITICAL(&lock);
}

bool dock_sessions_read_focus(uint16_t source, uint8_t id[DOCK_THREAD_ID_BYTES])
{
    bool found = false;
    portENTER_CRITICAL(&lock);
    for (unsigned i = 0; i < CONFIG_BT_NIMBLE_MAX_CONNECTIONS; ++i) {
        if (focus_by_link[i].used && focus_by_link[i].handle == source) {
            memcpy(id, focus_by_link[i].id, DOCK_THREAD_ID_BYTES);
            found = true;
            break;
        }
    }
    portEXIT_CRITICAL(&lock);
    return found;
}

bool dock_sessions_read(dock_sessions_state_t *out, uint32_t revision)
{
    if (!storage) {
        if (revision == 0) return false;
        memset(out, 0, sizeof(*out));
        return true;
    }
    portENTER_CRITICAL(&lock);
    bool changed = storage->published.revision != revision;
    if (changed) *out = storage->published;
    portEXIT_CRITICAL(&lock);
    return changed;
}

bool dock_sessions_has_unread(void)
{
    if (!storage) return false;
    portENTER_CRITICAL(&lock);
    bool unread = storage->published.unread > 0;
    portEXIT_CRITICAL(&lock);
    return unread;
}

// 只由 NimBLE 任务调用，按快照版本将点击送回发布这份列表的主机。
uint16_t dock_sessions_publisher(uint32_t revision)
{
    return storage && storage->published.online && storage->published.revision == revision
        ? storage->published.source_handle : BLE_HS_CONN_HANDLE_NONE;
}
