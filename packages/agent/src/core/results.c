#include "core.h"
#include "../tools/local_internal.h"

static ah_code snapshot_revision(ah_engine *e, const char *sid, const char *operation,
                                 uint64_t seq, yyjson_val *path, char revision[65],
                                 ah_error *error) {
    sqlite3_stmt *s = NULL;
    ah_code code = core_prepare(e,
        "SELECT o.result,o.name FROM operations o WHERE o.seq=?2 AND o.status='done' "
        "AND o.result_format=0 AND o.is_error=0 AND ("
        "EXISTS(SELECT 1 FROM result_refs r WHERE r.operation_id=o.id AND r.session_id=?1) OR "
        "EXISTS(SELECT 1 FROM work_calls a JOIN work_calls b ON b.parent_id=a.parent_id "
        "WHERE a.operation_id=o.id AND a.session_id=?1 AND b.session_id=?1 AND b.operation_id=?3))",
        &s, error);
    if (code != AH_OK)
        return code;
    sqlite3_bind_text(s, 1, sid, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(s, 2, (sqlite3_int64)seq);
    sqlite3_bind_text(s, 3, operation, -1, SQLITE_TRANSIENT);
    int step = sqlite3_step(s);
    revision[0] = 0;
    if (step == SQLITE_ROW) {
        const char *name = (const char *)sqlite3_column_text(s, 1);
        const char *json = (const char *)sqlite3_column_text(s, 0);
        core_tool *tool = core_find_tool(e, name);
        bool search = tool && tool->tool.execute == ah_local_find;
        bool file = tool && tool->tool.execute == ah_local_read_file;
        yyjson_doc *doc = json && (file || search)
                              ? yyjson_read(json, (size_t)sqlite3_column_bytes(s, 0), 0) : NULL;
        yyjson_val *root = yyjson_doc_get_root(doc);
        if (yyjson_is_true(yyjson_obj_get(root, "ok"))) {
            yyjson_val *rows = yyjson_obj_get(root, "results");
            size_t count = search ? yyjson_arr_size(rows) : 1;
            for (size_t i = 0; i < count; i++) {
                yyjson_val *row = search ? yyjson_arr_get(rows, i) : root;
                if (!yyjson_equals(path, yyjson_obj_get(row, "path")))
                    continue;
                const char *hash = yyjson_get_str(yyjson_obj_get(row, "revision"));
                if (!hash || strspn(hash, "0123456789abcdef") != 64 || hash[64] ||
                    (revision[0] && strcmp(revision, hash))) {
                    revision[0] = 0;
                    break;
                }
                memcpy(revision, hash, 65);
            }
        }
        yyjson_doc_free(doc);
    }
    sqlite3_finalize(s);
    if (step != SQLITE_ROW && step != SQLITE_DONE)
        return ah_fail(error, AH_IO, "Cannot look up edit snapshot");
    return revision[0] ? AH_OK : ah_fail(error, AH_INVALID,
        "No file version for %.160s in base_snapshot; read that path before editing",
        yyjson_get_str(path));
}

ah_code core_snapshot_arguments(ah_engine *e, const char *sid, core_operation *op,
                                core_tool *tool, ah_error *error) {
    bool apply = tool && tool->tool.execute == ah_local_apply;
    if (!apply && (!tool || tool->tool.execute != ah_local_write_file))
        return AH_OK;
    yyjson_doc *doc = yyjson_read(op->arguments, strlen(op->arguments), 0);
    if (!doc)
        return ah_fail(error, AH_IO, "Cannot read validated edit arguments");
    yyjson_val *root = yyjson_doc_get_root(doc), *files = yyjson_obj_get(root, "files");
    size_t count = apply ? yyjson_arr_size(files) : 1;
    yyjson_mut_doc *resolved = NULL;
    ah_code code = AH_OK;
    for (size_t i = 0; i < count && code == AH_OK; i++) {
        yyjson_val *file = apply ? yyjson_arr_get(files, i) : root;
        yyjson_val *snapshot = yyjson_obj_get(file, "base_snapshot");
        if (!snapshot)
            continue;
        if (yyjson_obj_get(file, "base_revision") ||
            yyjson_is_true(yyjson_obj_get(file, "expect_absent"))) {
            code = ah_fail(error, AH_INVALID, "Use base_snapshot without base_revision or expect_absent");
            break;
        }
        char revision[65];
        code = snapshot_revision(e, sid, op->id, (uint64_t)yyjson_get_num(snapshot),
                                 yyjson_obj_get(file, "path"), revision, error);
        if (code != AH_OK)
            break;
        if (!resolved)
            resolved = yyjson_doc_mut_copy(doc, NULL);
        yyjson_mut_val *out = yyjson_mut_doc_get_root(resolved);
        yyjson_mut_val *entry = apply ? yyjson_mut_arr_get(yyjson_mut_obj_get(out, "files"), i) : out;
        if (!entry || !yyjson_mut_obj_remove_str(entry, "base_snapshot") ||
            !yyjson_mut_obj_add_strcpy(resolved, entry, "base_revision", revision))
            code = ah_fail(error, AH_IO, "Cannot prepare edit snapshot");
    }
    if (code == AH_OK && resolved) {
        op->resolved_arguments = yyjson_mut_write(resolved, 0, NULL);
        if (!op->resolved_arguments)
            code = ah_fail(error, AH_IO, "Cannot encode edit snapshot");
    }
    yyjson_mut_doc_free(resolved);
    yyjson_doc_free(doc);
    return code;
}

static size_t utf8_prefix(const char *text, size_t length) {
    while (length && ((unsigned char)text[length] & 0xc0) == 0x80)
        length--;
    return length;
}

/* Stored once with the receipt. Later budget changes must not rewrite history. */
char *core_result_view(ah_engine *e, const char *id, const char *json, bool is_error,
                       uint64_t snapshot) {
    size_t length = strlen(json), budget = e->config.max_model_tool_bytes;
    yyjson_doc *parsed = yyjson_read(json, length, 0);
    if (!parsed)
        return NULL;
    yyjson_val *receipt = yyjson_doc_get_root(parsed);
    if (is_error || (!yyjson_is_str(yyjson_obj_get(receipt, "revision")) &&
                     !yyjson_is_uint(yyjson_obj_get(receipt, "total_excerpts"))))
        snapshot = 0;
    size_t preview = budget && length > budget ? utf8_prefix(json, budget / 2) : length;
    bool truncated = preview < length;
    for (;;) {
        yyjson_mut_doc *d = ah_mut_doc_new();
        if (!d) {
            yyjson_doc_free(parsed);
            return NULL;
        }
        yyjson_mut_val *root = yyjson_mut_obj(d);
        yyjson_mut_doc_set_root(d, root);
        yyjson_mut_obj_add_bool(d, root, "is_error", is_error);
        yyjson_mut_val *value =
            truncated ? yyjson_mut_obj(d) : yyjson_val_mut_copy(d, yyjson_doc_get_root(parsed));
        if (truncated) {
            yyjson_mut_obj_add_bool(d, value, "truncated", true);
            /* Keep the actionable part of a long conflict visible on small previews. */
            yyjson_val *note = yyjson_obj_get(yyjson_doc_get_root(parsed), "retry_feedback");
            if (is_error &&
                yyjson_equals_str(yyjson_obj_get(note, "reason"), "same_observed_failure") &&
                yyjson_is_uint(yyjson_obj_get(note, "attempts")) &&
                yyjson_is_str(yyjson_obj_get(note, "next_action")) &&
                yyjson_get_len(yyjson_obj_get(note, "next_action")) <= 192 &&
                yyjson_obj_size(note) == 3)
                yyjson_mut_obj_add_val(d, value, "retry_feedback", yyjson_val_mut_copy(d, note));
            if (is_error && budget >= 4096) {
                yyjson_val *payload = yyjson_doc_get_root(parsed);
                const char *fields[] = {"kind", "message", "diagnostic", "exit_code", "outcome_unknown"};
                for (size_t i = 0; i < sizeof(fields) / sizeof(*fields); i++) {
                    yyjson_val *item = yyjson_obj_get(payload, fields[i]);
                    if (item && (yyjson_is_int(item) || yyjson_is_bool(item) ||
                                 (yyjson_is_str(item) && yyjson_get_len(item) <= 256)))
                        yyjson_mut_obj_add_val(d, value, fields[i], yyjson_val_mut_copy(d, item));
                }
            }
            yyjson_mut_obj_add_strcpy(d, value, "operation_id", id);
            yyjson_mut_obj_add_uint(d, value, "total_bytes", length);
            yyjson_mut_obj_add_str(d, value, "retrieval_tool", "read_result");
            yyjson_mut_obj_add_strncpy(d, value, "preview", json, preview);
        }
        if (snapshot && yyjson_mut_is_obj(value))
            yyjson_mut_obj_add_uint(d, value, "snapshot_ref", snapshot);
        yyjson_mut_obj_add_val(d, root, "result", value);
        char *out = ah_mut_write(d);
        ah_mut_doc_free(d);
        if (!out || !budget || strlen(out) <= budget) {
            yyjson_doc_free(parsed);
            return out;
        }
        free(out);
        if (truncated && !preview) {
            yyjson_doc_free(parsed);
            return NULL;
        }
        truncated = true;
        preview = utf8_prefix(json, preview / 2);
    }
}

static ah_code encode_page(const char *id, const char *page, size_t total, size_t offset,
                           size_t length, size_t budget, ah_tool_result *result, ah_error *error) {
    if (offset < total && ((unsigned char)page[0] & 0xc0) == 0x80)
        return ah_fail(error, AH_INVALID, "result offset must be a UTF-8 boundary");
    if (budget <= 32)
        return ah_fail(error, AH_LIMIT, "result page budget too small");
    length = utf8_prefix(page, length);
    if (!length && offset < total)
        return ah_fail(error, AH_INVALID, "limit cannot fit next UTF-8 character");
    for (;;) {
        yyjson_mut_doc *d = ah_mut_doc_new();
        if (!d)
            break;
        yyjson_mut_val *root = yyjson_mut_obj(d);
        yyjson_mut_doc_set_root(d, root);
        yyjson_mut_obj_add_strcpy(d, root, "operation_id", id);
        yyjson_mut_obj_add_uint(d, root, "total_bytes", total);
        yyjson_mut_obj_add_uint(d, root, "offset", offset);
        yyjson_mut_obj_add_uint(d, root, "next_offset", offset + length);
        yyjson_mut_obj_add_bool(d, root, "truncated", offset + length < total);
        yyjson_mut_obj_add_strncpy(d, root, "content", page, length);
        char *out = ah_mut_write(d);
        ah_mut_doc_free(d);
        if (!out)
            break;
        if (strlen(out) <= budget - 32) {
            result->json = out;
            return AH_OK;
        }
        free(out);
        if (!length)
            break;
        length = utf8_prefix(page, length / 2);
        if (!length && offset < total)
            break;
    }
    return ah_fail(error, AH_LIMIT, "cannot encode bounded result page");
}

static ah_code read_page(ah_engine *e, const ah_tool_call *call, const char *id, sqlite3_stmt *row,
                         double offset_number, size_t limit, ah_tool_result *result,
                         ah_error *error) {
    sqlite3_blob *blob = NULL;
    const char *converted = NULL;
    size_t total;
    if (e->utf8_store) {
        if (sqlite3_blob_open(e->db, "main", "operations", "result", sqlite3_column_int64(row, 0),
                              0, &blob) != SQLITE_OK)
            return ah_fail(error, AH_IO, "cannot open saved result");
        total = (size_t)sqlite3_blob_bytes(blob);
    } else {
        /* Public offsets are UTF-8 bytes, including for existing UTF-16 stores. */
        converted = (const char *)sqlite3_column_text(row, 0);
        if (!converted)
            return ah_fail(error, AH_IO, "cannot convert saved result to UTF-8");
        total = (size_t)sqlite3_column_bytes(row, 0);
    }
    if (offset_number > (double)total) {
        sqlite3_blob_close(blob);
        return ah_fail(error, AH_INVALID, "result offset exceeds length");
    }
    size_t offset = (size_t)offset_number;
    size_t budget = e->config.max_model_tool_bytes;
    /* Leave room for the is_error/result envelope so pages never turn into
     * another reference to a truncated result. */
    if (!budget || budget > call->output_limit)
        budget = call->output_limit;
    if (limit > total - offset)
        limit = total - offset;
    if (converted)
        return encode_page(id, converted + offset, total, offset, limit, budget, result, error);
    /* One lookahead byte distinguishes an exact boundary from a split character. */
    char *page = malloc(limit + 1);
    if (!page) {
        sqlite3_blob_close(blob);
        return ah_fail(error, AH_IO, "cannot allocate result page");
    }
    page[limit] = 0;
    size_t count = limit + (limit < total - offset);
    ah_code rc = AH_OK;
    if (count && sqlite3_blob_read(blob, page, (int)count, (int)offset) != SQLITE_OK)
        rc = ah_fail(error, AH_IO, "cannot read saved result page");
    else
        rc = encode_page(id, page, total, offset, limit, budget, result, error);
    sqlite3_blob_close(blob);
    free(page);
    return rc;
}

ah_code core_read_result(void *context, const ah_tool_call *call, ah_tool_result *result,
                         ah_error *error) {
    ah_engine *e = context;
    /* The owner validates the builtin schema before dispatching this callback. */
    yyjson_doc *args = yyjson_read(call->arguments_json, strlen(call->arguments_json), 0);
    if (!args)
        return ah_fail(error, AH_INVALID, "invalid read_result arguments");
    yyjson_val *root = yyjson_doc_get_root(args);
    const char *id = yyjson_get_str(yyjson_obj_get(root, "operation_id"));
    yyjson_val *offset_arg = yyjson_obj_get(root, "offset"),
               *limit_arg = yyjson_obj_get(root, "limit");
    double offset = offset_arg ? yyjson_get_num(offset_arg) : 0;
    size_t limit = limit_arg ? (size_t)yyjson_get_num(limit_arg) : 4096;
    sqlite3_stmt *s = NULL;
    ah_code rc = core_prepare(e,
                              "SELECT CASE WHEN ?3 THEN o.seq ELSE o.result END,o.result_format,"
                              "CASE WHEN o.result_format=1 THEN o.result END,o.is_error "
                              "FROM result_refs r JOIN operations o "
                              "ON o.id=r.operation_id WHERE r.session_id=?1 AND r.operation_id=?2 "
                              "AND o.result IS NOT NULL",
                              &s, error);
    if (rc == AH_OK) {
        sqlite3_bind_text(s, 1, call->session_id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(s, 2, id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(s, 3, e->utf8_store);
        int step = sqlite3_step(s);
        if (step == SQLITE_ROW && sqlite3_column_int(s, 1) == AH_TOOL_RESULT_CONTENT &&
            !offset_arg && !limit_arg) {
            const char *content = (const char *)sqlite3_column_text(s, 2);
            if (!content || strlen(content) > call->output_limit)
                rc = ah_fail(error, AH_LIMIT,
                             "native result exceeds output budget; request a text page");
            else if (!(result->json = ah_strdup(content)))
                rc = ah_fail(error, AH_IO, "cannot copy native saved result");
            else {
                result->format = AH_TOOL_RESULT_CONTENT;
                result->is_error = sqlite3_column_int(s, 3) != 0;
            }
        } else if (step == SQLITE_ROW)
            rc = read_page(e, call, id, s, offset, limit, result, error);
        else
            rc = ah_fail(error, step == SQLITE_DONE ? AH_NOT_FOUND : AH_IO,
                         "saved result unavailable to this session");
    }
    sqlite3_finalize(s);
    yyjson_doc_free(args);
    return rc;
}
