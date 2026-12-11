#include "dock_sessions.h"

#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "host/ble_hs.h"

enum {
    SNAPSHOT_HEADER_BYTES = 5,
    LEGACY_ROW_HEADER_BYTES = 8,
    LOCATE_ROW_HEADER_BYTES = 3 + DOCK_THREAD_ID_BYTES,
    DATED_ROW_HEADER_BYTES = LOCATE_ROW_HEADER_BYTES + 8,
    LEGACY_MAX_ROWS = 32,
    DATED_MAX_ROWS = UINT8_MAX,
    SNAPSHOT_MAX_BYTES = SNAPSHOT_HEADER_BYTES +
                         DATED_MAX_ROWS * (DATED_ROW_HEADER_BYTES + DOCK_SESSION_TITLE_BYTES),
    SNAPSHOT_TIMEOUT_US = 10000000,
};

typedef struct {
    uint16_t total;
    uint16_t unread;
    uint8_t row_count;
    dock_session_row_t rows[DATED_MAX_ROWS];
} server_snapshot_t;

typedef struct {
    uint32_t id;
    uint16_t handle;
    bool has_snapshot;
    char name[DOCK_SERVER_NAME_BYTES + 1];
    server_snapshot_t snapshot;
    uint8_t pending[SNAPSHOT_MAX_BYTES];
    uint8_t pending_version;
    uint16_t expected_length;
    uint16_t pending_length;
    int64_t last_write;
} session_source_t;

static struct {
    session_source_t sources[DOCK_SESSIONS_MAX_SOURCES];
    server_snapshot_t parsed;
    const dock_session_row_t *candidates[DOCK_SESSIONS_MAX_SOURCES * DATED_MAX_ROWS];
    dock_sessions_state_t views[2];
    dock_session_focus_t focus[DOCK_SESSIONS_MAX_SOURCES];
} *storage;
static dock_sessions_state_t *published;
static dock_sessions_state_t *scratch;
static uint32_t next_source_id;
static uint32_t focus_revision;
static StaticSemaphore_t lock_buffer;
static SemaphoreHandle_t lock;

void dock_sessions_init(void)
{
    storage = heap_caps_calloc(1, sizeof(*storage), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!storage) {
        ESP_LOGE("dock_sessions", "Could not allocate session storage");
        return;
    }
    lock = xSemaphoreCreateMutexStatic(&lock_buffer);
    published = &storage->views[0];
    scratch = &storage->views[1];
}

static session_source_t *find_source(uint16_t handle, bool create)
{
    session_source_t *unused = NULL;
    for (unsigned i = 0; i < DOCK_SESSIONS_MAX_SOURCES; ++i) {
        session_source_t *source = &storage->sources[i];
        if (source->id && source->handle == handle) return source;
        if (!source->id && !unused) unused = source;
    }
    if (!create || !unused) return NULL;
    if (++next_source_id == 0) ++next_source_id;
    unused->id = next_source_id;
    unused->handle = handle;
    unused->name[0] = '\0';
    return unused;
}

static uint16_t read_u16(const uint8_t *bytes)
{
    return bytes[0] | (uint16_t)bytes[1] << 8;
}

static uint64_t read_u64(const uint8_t *bytes)
{
    uint64_t value = 0;
    for (unsigned i = 0; i < 8; ++i) value |= (uint64_t)bytes[i] << (8 * i);
    return value;
}

static bool parse_snapshot(const session_source_t *source, size_t length)
{
    const uint8_t *bytes = source->pending;
    server_snapshot_t *parsed = &storage->parsed;
    parsed->total = read_u16(bytes);
    parsed->unread = read_u16(bytes + 2);
    parsed->row_count = bytes[4];
    if (parsed->unread > parsed->total || parsed->row_count > parsed->total ||
        (source->pending_version < 3 && parsed->row_count > LEGACY_MAX_ROWS)) return false;

    size_t offset = SNAPSHOT_HEADER_BYTES;
    const size_t header_sizes[] = {LEGACY_ROW_HEADER_BYTES, LOCATE_ROW_HEADER_BYTES, DATED_ROW_HEADER_BYTES};
    size_t header = header_sizes[source->pending_version - 1];
    for (unsigned i = 0; i < parsed->row_count; ++i) {
        if (length - offset < header) return false;
        const uint8_t *row = bytes + offset;
        size_t title_length = row[2];
        if (row[0] > THREAD_ERROR || row[1] > THREAD_UNREAD || title_length == 0 ||
            title_length > DOCK_SESSION_TITLE_BYTES ||
            length - offset - header < title_length ||
            memchr(row + header, '\0', title_length)) return false;

        dock_session_row_t *out = &parsed->rows[i];
        out->source_id = source->id;
        out->source_order = i;
        out->updated_at = source->pending_version == 3 ? read_u64(row + LOCATE_ROW_HEADER_BYTES) : 0;
        out->status = row[0];
        out->read_state = row[1];
        if (source->pending_version >= 2) memcpy(out->thread_id, row + 3, sizeof(out->thread_id));
        else memset(out->thread_id, 0, sizeof(out->thread_id));
        memcpy(out->title, row + header, title_length);
        out->title[title_length] = '\0';
        offset += header + title_length;
    }
    return offset == length;
}

static uint16_t add_count(uint16_t previous, uint16_t next)
{
    uint32_t total = (uint32_t)previous + next;
    return total > UINT16_MAX ? UINT16_MAX : total;
}

static int compare_sessions(const void *left, const void *right)
{
    const dock_session_row_t *a = *(const dock_session_row_t *const *)left;
    const dock_session_row_t *b = *(const dock_session_row_t *const *)right;
    int unread_order = (b->read_state == THREAD_UNREAD) - (a->read_state == THREAD_UNREAD);
    if (unread_order) return unread_order;
    if (a->updated_at != b->updated_at) return a->updated_at > b->updated_at ? -1 : 1;
    if (a->source_id != b->source_id) return a->source_id < b->source_id ? -1 : 1;
    return (int)a->source_order - b->source_order;
}

static void publish_sessions(void)
{
    scratch->total = 0;
    scratch->unread = 0;
    scratch->source_count = 0;
    memset(scratch->sources, 0, sizeof(scratch->sources));
    size_t candidate_count = 0;
    for (unsigned i = 0; i < DOCK_SESSIONS_MAX_SOURCES; ++i) {
        const session_source_t *source = &storage->sources[i];
        if (!source->has_snapshot) continue;
        dock_session_source_t *entry = &scratch->sources[scratch->source_count++];
        entry->id = source->id;
        memcpy(entry->name, source->name, sizeof(entry->name));
        scratch->total = add_count(scratch->total, source->snapshot.total);
        scratch->unread = add_count(scratch->unread, source->snapshot.unread);
        for (unsigned row = 0; row < source->snapshot.row_count; ++row) {
            storage->candidates[candidate_count++] = &source->snapshot.rows[row];
        }
    }

    if (!scratch->source_count) {
        xSemaphoreTake(lock, portMAX_DELAY);
        if (published->online) {
            published->online = false;
            published->source_count = 0;
            ++published->revision;
        }
        xSemaphoreGive(lock);
        return;
    }

    qsort(storage->candidates, candidate_count, sizeof(storage->candidates[0]), compare_sessions);
    scratch->row_count = candidate_count > DOCK_SESSIONS_MAX_ROWS ? DOCK_SESSIONS_MAX_ROWS : candidate_count;
    for (unsigned row = 0; row < scratch->row_count; ++row) {
        scratch->rows[row] = *storage->candidates[row];
    }

    scratch->received = true;
    scratch->online = true;
    xSemaphoreTake(lock, portMAX_DELAY);
    scratch->revision = published->revision + 1;
    dock_sessions_state_t *previous = published;
    published = scratch;
    scratch = previous;
    xSemaphoreGive(lock);
}

void dock_sessions_set_source_name(uint16_t handle, const char *name)
{
    if (!storage) return;
    session_source_t *source = find_source(handle, true);
    if (!source || strcmp(source->name, name) == 0) return;
    strlcpy(source->name, name, sizeof(source->name));
    if (source->has_snapshot) publish_sessions();
}

const char *dock_sessions_source_name(const dock_sessions_state_t *state, uint32_t source_id)
{
    if (!source_id) return NULL;
    for (unsigned i = 0; i < DOCK_SESSIONS_MAX_SOURCES; ++i) {
        const dock_session_source_t *source = &state->sources[i];
        if (source->id == source_id && source->name[0]) return source->name;
    }
    return NULL;
}

int dock_sessions_write(uint16_t handle, const uint8_t *packet, size_t length)
{
    if (!storage) return BLE_ATT_ERR_INSUFFICIENT_RES;
    if (length < 2) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    int64_t now = esp_timer_get_time();

    if (packet[0] == 1) {
        if (length != 4 || packet[1] < 1 || packet[1] > 3) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
        uint16_t size = read_u16(packet + 2);
        if (size < SNAPSHOT_HEADER_BYTES || size > SNAPSHOT_MAX_BYTES) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        session_source_t *source = find_source(handle, true);
        if (!source) return BLE_ATT_ERR_INSUFFICIENT_RES;
        source->expected_length = size;
        source->pending_length = 0;
        source->pending_version = packet[1];
        source->last_write = now;
        return 0;
    }

    session_source_t *source = find_source(handle, false);
    if (packet[0] != 2 || !source || !source->expected_length) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    if (now - source->last_write > SNAPSHOT_TIMEOUT_US) {
        source->expected_length = 0;
        return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    }
    size_t chunk_length = length - 1;
    if (chunk_length > (size_t)(source->expected_length - source->pending_length)) {
        source->expected_length = 0;
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    memcpy(source->pending + source->pending_length, packet + 1, chunk_length);
    source->pending_length += chunk_length;
    source->last_write = now;
    if (source->pending_length < source->expected_length) return 0;

    source->expected_length = 0;
    if (!parse_snapshot(source, source->pending_length)) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    source->snapshot = storage->parsed;
    source->has_snapshot = true;
    publish_sessions();
    ESP_LOGI("dock_sessions", "Snapshot v%u applied: %u server(s), %u sessions, %u unread",
             (unsigned)source->pending_version, (unsigned)published->source_count,
             (unsigned)published->total, (unsigned)published->unread);
    return 0;
}

void dock_sessions_disconnect(uint16_t handle)
{
    if (!storage) return;
    bool had_snapshot = false;
    xSemaphoreTake(lock, portMAX_DELAY);
    for (unsigned i = 0; i < DOCK_SESSIONS_MAX_SOURCES; ++i) {
        session_source_t *source = &storage->sources[i];
        if (!source->id || (source->handle != handle && handle != BLE_HS_CONN_HANDLE_NONE)) continue;
        had_snapshot |= source->has_snapshot;
        source->has_snapshot = false;
        source->expected_length = 0;
        source->id = 0;
        if (storage->focus[i].source_id) {
            storage->focus[i].source_id = 0;
            ++focus_revision;
        }
    }
    xSemaphoreGive(lock);
    if (had_snapshot) publish_sessions();
}

void dock_sessions_set_focus(uint16_t handle, const uint8_t id[DOCK_THREAD_ID_BYTES])
{
    if (!storage) return;
    session_source_t *source = find_source(handle, true);
    if (!source) return;
    dock_session_focus_t *focus = &storage->focus[source - storage->sources];
    xSemaphoreTake(lock, portMAX_DELAY);
    if (focus->source_id != source->id || memcmp(focus->thread_id, id, sizeof(focus->thread_id))) {
        focus->source_id = source->id;
        focus->revision = ++focus_revision;
        memcpy(focus->thread_id, id, sizeof(focus->thread_id));
    }
    xSemaphoreGive(lock);
}

bool dock_sessions_read_focus(dock_session_focus_t out[DOCK_SESSIONS_MAX_SOURCES], uint32_t *revision)
{
    if (!storage) return false;
    xSemaphoreTake(lock, portMAX_DELAY);
    bool changed = *revision != focus_revision;
    if (changed) {
        memcpy(out, storage->focus, sizeof(storage->focus));
        *revision = focus_revision;
    }
    xSemaphoreGive(lock);
    return changed;
}

bool dock_sessions_read(dock_sessions_state_t *out, uint32_t revision)
{
    if (!storage) {
        if (revision == 0) return false;
        memset(out, 0, sizeof(*out));
        return true;
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    bool changed = published->revision != revision;
    if (changed) *out = *published;
    xSemaphoreGive(lock);
    return changed;
}

bool dock_sessions_has_unread(void)
{
    if (!storage) return false;
    xSemaphoreTake(lock, portMAX_DELAY);
    bool unread = published->unread > 0;
    xSemaphoreGive(lock);
    return unread;
}

// 连接句柄可能重用。只将点击发给原连接实例，且该会话仍在该服务器的快照中。
uint16_t dock_sessions_publisher(uint32_t source_id, const uint8_t id[DOCK_THREAD_ID_BYTES])
{
    if (!storage || !source_id) return BLE_HS_CONN_HANDLE_NONE;
    for (unsigned i = 0; i < DOCK_SESSIONS_MAX_SOURCES; ++i) {
        const session_source_t *source = &storage->sources[i];
        if (source->id != source_id || !source->has_snapshot) continue;
        if (!id) return source->handle;
        for (unsigned row = 0; row < source->snapshot.row_count; ++row) {
            if (memcmp(source->snapshot.rows[row].thread_id, id, DOCK_THREAD_ID_BYTES) == 0) return source->handle;
        }
        break;
    }
    return BLE_HS_CONN_HANDLE_NONE;
}
