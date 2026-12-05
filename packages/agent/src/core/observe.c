#include "core.h"
#include "../agents/agents_internal.h"
#include "ah/observe.h"
#include <limits.h>
#include <sys/stat.h>

#define READER_BYTES (4 * 1024 * 1024)
#define READER_EVENTS 256

struct ah_reader {
    ah_engine view;
    bool active;
};

typedef struct {
    ah_event event;
    char *storage;
} reader_event;

static ah_code reader_error(ah_reader *reader, ah_error *error, const char *message) {
    int code = sqlite3_errcode(reader->view.db);
    return ah_fail(error, code == SQLITE_BUSY || code == SQLITE_LOCKED ? AH_BUSY : AH_IO, "%s: %s",
                   message, sqlite3_errmsg(reader->view.db));
}

static ah_code reader_guard(ah_reader *reader, ah_error *error) {
    if (!reader)
        return ah_fail(error, AH_INVALID, "reader required");
    if (reader->active)
        return ah_fail(error, AH_BUSY, "reader callback is active");
    ah_error_clear(error);
    return AH_OK;
}

void ah_reader_close(ah_reader *reader) {
    if (!reader || reader->active)
        return;
    sqlite3_close(reader->view.db);
    free(reader);
}

ah_code ah_reader_set_busy_timeout(ah_reader *reader, unsigned milliseconds, ah_error *error) {
    ah_code code = reader_guard(reader, error);
    if (code != AH_OK)
        return code;
    if (milliseconds > INT_MAX)
        return ah_fail(error, AH_INVALID, "reader timeout exceeds INT_MAX");
    if (sqlite3_busy_timeout(reader->view.db, (int)milliseconds) != SQLITE_OK)
        return reader_error(reader, error, "cannot set reader timeout");
    return AH_OK;
}

static ah_code reader_open(const char *path, int flags, ah_reader **out, ah_error *error) {
    if (out)
        *out = NULL;
    if (!path || !*path || !strcmp(path, ":memory:") || !out)
        return ah_fail(error, AH_INVALID, "existing database file and reader output required");
    struct stat info;
    if (lstat(path, &info) != 0 || !S_ISREG(info.st_mode))
        return ah_fail(error, AH_IO, "reader requires an existing regular database file");
    ah_reader *reader = calloc(1, sizeof(*reader));
    if (!reader)
        return ah_fail(error, AH_IO, "out of memory");
    int opened = sqlite3_open_v2(path, &reader->view.db, flags | SQLITE_OPEN_NOMUTEX, NULL);
    ah_code code = opened == SQLITE_OK ? AH_OK : reader_error(reader, error, "cannot open reader");
    if (reader->view.db)
        sqlite3_busy_timeout(reader->view.db, 1000);
    reader->view.has_work = true;
    sqlite3_stmt *row = NULL;
    if (code == AH_OK && flags == SQLITE_OPEN_READWRITE)
        code = core_sql(&reader->view, "PRAGMA query_only=ON", error);
    if (code == AH_OK)
        code = core_prepare(&reader->view, "PRAGMA user_version", &row, error);
    if (code == AH_OK) {
        if (sqlite3_step(row) != SQLITE_ROW)
            code = reader_error(reader, error, "cannot read schema version");
        else if (sqlite3_column_int(row, 0) != 8)
            code = ah_fail(error, AH_PROTOCOL, "reader requires schema version 8");
    }
    sqlite3_finalize(row);
    if (code != AH_OK) {
        ah_reader_close(reader);
        return code;
    }
    *out = reader;
    ah_error_clear(error);
    return AH_OK;
}

ah_code ah_reader_open(const char *path, ah_reader **out, ah_error *error) {
    return reader_open(path, SQLITE_OPEN_READONLY, out, error);
}

ah_code ah_reader_open_with_writer(const char *path, ah_reader **out, ah_error *error) {
#ifdef __APPLE__
    /* Apple's SQLite can report SQLITE_IOERR_LOCK for concurrent DELETE-mode
     * connections when their file access modes differ. Keep SQL writes disabled. */
    return reader_open(path, SQLITE_OPEN_READWRITE, out, error);
#else
    return ah_reader_open(path, out, error);
#endif
}

ah_code ah_reader_sessions_json(ah_reader *reader, char **json, ah_error *error) {
    if (json)
        *json = NULL;
    ah_code code = reader_guard(reader, error);
    if (code == AH_OK)
        code = ah_sessions_json(&reader->view, json, error);
    if (code == AH_IO) {
        int sqlite_code = sqlite3_errcode(reader->view.db);
        if (sqlite_code == SQLITE_BUSY || sqlite_code == SQLITE_LOCKED)
            return reader_error(reader, error, "cannot list sessions");
    }
    return code;
}

static ah_code snapshot_metadata(ah_reader *reader, const char *sid, char **json, ah_error *error) {
    sqlite3_stmt *row = NULL;
    ah_code code = core_prepare(
        &reader->view,
        "WITH active AS (SELECT json FROM items WHERE session_id=?1 AND active=1), "
        "latest AS (SELECT type,json FROM events WHERE session_id=?1 AND type IN "
        "('model.started','model.completed','context.archived','context.compacted',"
        "'context.native_compacted','input.submitted','input.steered','input.received',"
        "'input.question_answered','tool.completed','tool.resolved','tool.late_result') "
        "ORDER BY seq DESC LIMIT 1) "
        "SELECT (SELECT COALESCE(MAX(seq),0) FROM events), "
        "length(CAST(s.instructions AS BLOB))+length(CAST(s.summary AS BLOB)) "
        "+(SELECT COALESCE(SUM(length(CAST(json AS BLOB))+1),0) FROM active) "
        "+COALESCE((SELECT length(CAST(c.summary AS BLOB)) FROM context_checkpoint_refs r "
        "JOIN context_checkpoints c ON c.id=r.checkpoint_id WHERE r.session_id=?1 "
        "ORDER BY c.rowid DESC LIMIT 1),0) "
        "+(SELECT COALESCE(SUM(((length(a.data)+2)/3)*4+length(a.mime)+13),0) "
        "FROM artifact_refs r JOIN artifacts a ON a.id=r.artifact_id "
        "JOIN active i JOIN json_each(i.json,CASE WHEN json_extract(i.json,'$.type')="
        "'function_call_output' THEN '$.output' ELSE '$.content' END) p "
        "ON a.id=CASE WHEN p.type='object' THEN json_extract(p.value,'$.artifact_id') END "
        "WHERE r.session_id=?1), "
        "(SELECT json_extract(json,'$.usage.input_tokens')+json_extract(json,'$.usage.output_tokens') "
        "FROM latest WHERE type='model.completed' "
        "AND json_type(json,'$.usage.input_tokens')='integer' "
        "AND json_type(json,'$.usage.output_tokens')='integer' "
        "AND json_extract(json,'$.usage.input_tokens') BETWEEN 0 AND 4294967295 "
        "AND json_extract(json,'$.usage.output_tokens') BETWEEN 0 AND 4294967295) "
        "FROM sessions s WHERE s.id=?1",
        &row, error);
    uint64_t cursor = 0, context_bytes = 0, context_tokens = 0;
    bool reported = false;
    if (code == AH_OK) {
        sqlite3_bind_text(row, 1, sid, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(row) == SQLITE_ROW) {
            cursor = (uint64_t)sqlite3_column_int64(row, 0);
            context_bytes = (uint64_t)sqlite3_column_int64(row, 1);
            reported = sqlite3_column_type(row, 2) != SQLITE_NULL;
            context_tokens = (uint64_t)sqlite3_column_int64(row, 2);
        } else {
            code = reader_error(reader, error, "cannot read session snapshot metadata");
        }
    }
    sqlite3_finalize(row);
    if (code != AH_OK)
        return code;
    yyjson_doc *source = yyjson_read(*json, strlen(*json), 0);
    yyjson_mut_doc *out = source ? yyjson_doc_mut_copy(source, NULL) : NULL;
    yyjson_doc_free(source);
    if (!out)
        return ah_fail(error, AH_IO, "cannot copy session snapshot");
    yyjson_mut_val *root = yyjson_mut_doc_get_root(out);
    bool added = yyjson_mut_obj_add_uint(out, root, "cursor", cursor) &&
                 yyjson_mut_obj_add_uint(out, root, "context_bytes", context_bytes) &&
                 (!reported || yyjson_mut_obj_add_uint(out, root, "context_tokens", context_tokens));
    char *encoded = added ? yyjson_mut_write(out, 0, NULL) : NULL;
    yyjson_mut_doc_free(out);
    if (!encoded)
        return ah_fail(error, AH_IO, "cannot encode session snapshot metadata");
    free(*json);
    *json = encoded;
    return AH_OK;
}

static ah_code read_snapshot(ah_reader *reader, const char *sid, char **json, bool agents,
                             ah_error *error) {
    if (json)
        *json = NULL;
    ah_code code = reader_guard(reader, error);
    if (code != AH_OK)
        return code;
    if (!sid || !*sid || !json)
        return ah_fail(error, AH_INVALID, "session and JSON output required");
    code = core_sql(&reader->view, "BEGIN", error);
    if (code == AH_OK)
        code = agents ? agents_list(&reader->view, sid, json, error)
                      : ah_session_json(&reader->view, sid, json, error);
    if (code == AH_OK && !agents)
        code = snapshot_metadata(reader, sid, json, error);
    if (code == AH_OK)
        code = core_sql(&reader->view, "COMMIT", error);
    if (code != AH_OK) {
        int sqlite_code = sqlite3_errcode(reader->view.db);
        if (code == AH_IO && (sqlite_code == SQLITE_BUSY || sqlite_code == SQLITE_LOCKED))
            code = reader_error(reader, error, "cannot read session snapshot");
        core_rollback(&reader->view);
        free(*json);
        *json = NULL;
    }
    return code;
}

ah_code ah_reader_session_json(ah_reader *reader, const char *sid, char **json, ah_error *error) {
    return read_snapshot(reader, sid, json, false, error);
}

ah_code ah_reader_agents_json(ah_reader *reader, const char *sid, char **json, ah_error *error) {
    return read_snapshot(reader, sid, json, true, error);
}

static ah_code copy_event(sqlite3_stmt *row, reader_event *out, size_t *remaining,
                          ah_error *error) {
    size_t bytes = 0;
    size_t lengths[4];
    for (int i = 0; i < 4; i++) {
        lengths[i] = sqlite3_column_type(row, i + 1) == SQLITE_NULL
                         ? 0
                         : (size_t)sqlite3_column_bytes(row, i + 1) + 1;
        if (lengths[i] > *remaining - bytes)
            return AH_LIMIT;
        bytes += lengths[i];
    }
    out->storage = malloc(bytes);
    if (!out->storage)
        return ah_fail(error, AH_IO, "out of memory copying events");
    char *next = out->storage;
    const char **fields[] = {&out->event.session_id, &out->event.operation_id, &out->event.type,
                             &out->event.json};
    for (int i = 0; i < 4; i++) {
        if (!lengths[i])
            continue;
        const char *text = (const char *)sqlite3_column_text(row, i + 1);
        if (!text)
            return ah_fail(error, AH_IO, "cannot copy stored event");
        memcpy(next, text, lengths[i]);
        *fields[i] = next;
        next += lengths[i];
    }
    out->event.seq = (uint64_t)sqlite3_column_int64(row, 0);
    *remaining -= bytes;
    return AH_OK;
}

static ah_code read_events(ah_reader *reader, const char *sid, uint64_t cursor, unsigned limit,
                           ah_observer observer, void *context, uint64_t *last, bool recent,
                           ah_error *error) {
    if (last)
        *last = recent ? 0 : cursor;
    ah_code code = reader_guard(reader, error);
    if (code != AH_OK)
        return code;
    if (!observer || !last || !limit || limit > READER_EVENTS || (sid && !*sid))
        return ah_fail(error, AH_INVALID, "observer, cursor and event limit 1..256 required");
    if (!recent && cursor >= INT64_MAX)
        return AH_OK;
    reader_event *events = calloc(limit, sizeof(*events));
    if (!events)
        return ah_fail(error, AH_IO, "out of memory copying events");
    sqlite3_stmt *row = NULL;
    const char *sql;
    if (recent)
        sql = sid ? "SELECT seq,session_id,operation_id,type,json FROM events "
                    "WHERE session_id=?2 AND seq<=?1 ORDER BY seq DESC LIMIT ?3"
                  : "SELECT seq,session_id,operation_id,type,json FROM events "
                    "WHERE seq<=?1 ORDER BY seq DESC LIMIT ?3";
    else
        sql = sid ? "SELECT seq,session_id,operation_id,type,json FROM events "
                    "WHERE session_id=?2 AND seq>?1 ORDER BY seq LIMIT ?3"
                  : "SELECT seq,session_id,operation_id,type,json FROM events "
                    "WHERE seq>?1 ORDER BY seq LIMIT ?3";
    code = core_prepare(&reader->view, sql, &row, error);
    if (code != AH_OK)
        code = reader_error(reader, error, "cannot prepare event page");
    unsigned count = 0;
    size_t remaining = READER_BYTES;
    if (code == AH_OK) {
        uint64_t bound = cursor;
        if (recent)
            bound = !cursor || cursor > INT64_MAX ? INT64_MAX : cursor - 1;
        sqlite3_bind_int64(row, 1, (sqlite3_int64)bound);
        if (sid)
            sqlite3_bind_text(row, 2, sid, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(row, 3, (int)limit);
        int step = SQLITE_DONE;
        while (count < limit && (step = sqlite3_step(row)) == SQLITE_ROW) {
            code = copy_event(row, &events[count], &remaining, error);
            if (code == AH_LIMIT) {
                code = count ? AH_OK : ah_fail(error, AH_LIMIT, "first event exceeds 4 MiB batch");
                break;
            }
            if (code != AH_OK)
                break;
            count++;
        }
        if (code == AH_OK && step != SQLITE_DONE && step != SQLITE_ROW)
            code = reader_error(reader, error, "cannot read events");
    }
    sqlite3_finalize(row);
    if (code == AH_OK) {
        reader->active = true;
        for (unsigned i = 0; i < count; i++) {
            unsigned at = recent ? count - i - 1 : i;
            observer(context, &events[at].event);
            if (!recent || i == 0)
                *last = events[at].event.seq;
        }
        reader->active = false;
    }
    for (unsigned i = 0; i < limit; i++)
        free(events[i].storage);
    free(events);
    return code;
}

ah_code ah_reader_events(ah_reader *reader, const char *sid, uint64_t after, unsigned limit,
                         ah_observer observer, void *context, uint64_t *last, ah_error *error) {
    return read_events(reader, sid, after, limit, observer, context, last, false, error);
}

ah_code ah_reader_recent_events(ah_reader *reader, const char *sid, uint64_t before, unsigned limit,
                                ah_observer observer, void *context, uint64_t *first,
                                ah_error *error) {
    return read_events(reader, sid, before, limit, observer, context, first, true, error);
}
