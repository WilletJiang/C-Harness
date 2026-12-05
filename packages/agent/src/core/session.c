#include "content_internal.h"
#include "prompt.h"
#include "work.h"

ah_code ah_session_state(ah_engine *e, const char *sid, ah_state *state, ah_error *error) {
    ah_code code = core_guard(e, error);
    if (code != AH_OK)
        return code;
    if (!sid || !state)
        return ah_fail(error, AH_INVALID, "session ID and state output required");
    sqlite3_stmt *row = NULL;
    code = core_prepare(e, "SELECT state FROM sessions WHERE id=?", &row, error);
    if (code == AH_OK) {
        sqlite3_bind_text(row, 1, sid, -1, SQLITE_TRANSIENT);
        int step = sqlite3_step(row);
        if (step == SQLITE_ROW) {
            *state = (ah_state)sqlite3_column_int(row, 0);
            ah_error_clear(error);
        } else
            code = ah_fail(error, step == SQLITE_DONE ? AH_NOT_FOUND : AH_IO,
                           "cannot read session state");
    }
    sqlite3_finalize(row);
    return code;
}

static bool valid_effort(const char *effort) {
    static const char *const levels[] = {
        "", "none", "minimal", "low", "medium", "high", "xhigh", "max", "ultra"
    };
    if (!effort)
        return false;
    for (size_t i = 0; i < sizeof(levels) / sizeof(*levels); i++)
        if (!strcmp(effort, levels[i]))
            return true;
    return false;
}

static ah_code save_effort(ah_engine *e, const char *sid, const char *effort, ah_error *err) {
    sqlite3_stmt *s = NULL;
    ah_code rc = core_prepare(e, "INSERT INTO session_reasoning(session_id,effort) VALUES(?,?) "
                         "ON CONFLICT(session_id) DO UPDATE SET effort=excluded.effort", &s, err);
    if (rc != AH_OK)
        return rc;
    sqlite3_bind_text(s, 1, sid, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(s, 2, effort, -1, SQLITE_TRANSIENT);
    return core_done(e, s, err);
}

static ah_code prepare_session(ah_engine *e, const char *model, const char *instructions,
                               const char *effort, char id[AH_ID_CAP], ah_error *err) {
    ah_code rc = core_guard(e, err);
    if (rc != AH_OK)
        return rc;
    if (!model || !*model || !instructions || !id || strlen(model) > 256)
        return ah_fail(err, AH_INVALID, "bounded model and instructions required");
    if (!valid_effort(effort))
        return ah_fail(err, AH_INVALID, "invalid reasoning effort");
    size_t extra_bytes = strlen(instructions);
    if (extra_bytes > e->config.max_context_bytes)
        return ah_fail(err, AH_INVALID, "bounded model and instructions required");
    size_t prefix_bytes = sizeof(session_prompt) - 1 + (*instructions ? 2 : 0);
    if (prefix_bytes > e->config.max_context_bytes ||
        extra_bytes > e->config.max_context_bytes - prefix_bytes)
        return ah_fail(err, AH_LIMIT, "session instructions exceed context byte budget");
    return core_id(id, err);
}

static ah_code insert_session(ah_engine *e, const char *id, const char *model,
                              const char *instructions, const char *effort, ah_error *err) {
    sqlite3_stmt *s = NULL;
    ah_code rc = core_prepare(
            e,
            "INSERT INTO sessions(id,model,instructions,state) "
            "VALUES(?1,?2,?3 || CASE WHEN ?4='' THEN '' ELSE char(10,10) || ?4 END,?5)",
            &s, err);
    if (rc == AH_OK) {
        sqlite3_bind_text(s, 1, id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(s, 2, model, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(s, 3, session_prompt, -1, SQLITE_STATIC);
        sqlite3_bind_text(s, 4, instructions, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(s, 5, AH_IDLE);
        rc = core_done(e, s, err);
    }
    if (rc == AH_OK && *effort)
        rc = save_effort(e, id, effort, err);
    if (rc == AH_OK)
        rc = core_event(e, id, NULL, "session.created", "{}", err);
    return rc;
}

ah_code ah_session_create_with_reasoning(ah_engine *e, const char *model, const char *instructions,
                                         const char *effort, char id[AH_ID_CAP], ah_error *err) {
    ah_code rc = prepare_session(e, model, instructions, effort, id, err);
    if (rc != AH_OK)
        return rc;
    uint64_t after;
    rc = core_begin(e, &after, err);
    if (rc == AH_OK)
        rc = insert_session(e, id, model, instructions, effort, err);
    if (rc == AH_OK)
        rc = core_commit(e, after, err);
    else
        core_rollback(e);
    return rc;
}

ah_code ah_session_create(ah_engine *e, const char *model, const char *instructions,
                          char id[AH_ID_CAP], ah_error *err) {
    return ah_session_create_with_reasoning(e, model, instructions, "", id, err);
}

ah_code ah_session_set_reasoning(ah_engine *e, const char *sid, const char *effort, ah_error *err) {
    ah_code rc = core_guard(e, err);
    if (rc != AH_OK)
        return rc;
    if (!sid || !*sid || !valid_effort(effort))
        return ah_fail(err, AH_INVALID, "invalid session or reasoning effort");
    ah_state state;
    rc = ah_session_state(e, sid, &state, err);
    if (rc != AH_OK)
        return rc;
    if (state != AH_IDLE && state != AH_COMPLETED)
        return ah_fail(err, AH_BUSY, "reasoning effort can change between turns");
    return save_effort(e, sid, effort, err);
}

ah_code ah_session_reasoning(ah_engine *e, const char *sid, char **effort, ah_error *err) {
    if (!effort)
        return ah_fail(err, AH_INVALID, "reasoning effort output required");
    *effort = NULL;
    if (!e || !sid || !*sid)
        return ah_fail(err, AH_INVALID, "engine and session required");
    sqlite3_stmt *s = NULL;
    ah_code rc = core_prepare(e, "SELECT COALESCE(r.effort,'') FROM sessions s "
                                 "LEFT JOIN session_reasoning r ON r.session_id=s.id WHERE s.id=?", &s, err);
    if (rc != AH_OK)
        return rc;
    sqlite3_bind_text(s, 1, sid, -1, SQLITE_TRANSIENT);
    int step = sqlite3_step(s);
    if (step == SQLITE_ROW)
        *effort = ah_strdup((const char *)sqlite3_column_text(s, 0));
    sqlite3_finalize(s);
    if (!*effort)
        return ah_fail(err, step == SQLITE_DONE ? AH_NOT_FOUND : AH_IO, "reasoning effort unavailable");
    ah_error_clear(err);
    return AH_OK;
}
static ah_code save_input(ah_engine *e, const char *sid, const char *command, const char *identity,
                          int kind, unsigned turn, const core_content *content, ah_error *err) {
    sqlite3_stmt *s = NULL;
    ah_code rc = core_prepare(e, "INSERT INTO commands(session_id,id,text,kind) VALUES(?,?,?,?)", &s,
                              err);
    if (rc == AH_OK) {
        sqlite3_bind_text(s, 1, sid, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(s, 2, command, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(s, 3, identity, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(s, 4, kind);
        rc = core_done(e, s, err);
    }
    if (rc == AH_OK)
        rc = core_content_save(e, sid, content, err);
    if (rc == AH_OK)
        rc = core_add_item(e, sid, turn, content->json, err);
    if (rc == AH_OK)
        rc = core_prepare(e, "UPDATE sessions SET turn=?,model_calls=0,tool_calls=0 WHERE id=?", &s,
                          err);
    if (rc == AH_OK) {
        sqlite3_bind_int64(s, 1, turn);
        sqlite3_bind_text(s, 2, sid, -1, SQLITE_TRANSIENT);
        rc = core_done(e, s, err);
    }
    if (rc == AH_OK)
        rc = core_event(e, sid, NULL, "input.submitted", content->json, err);
    if (rc == AH_OK)
        rc = core_state(e, sid, AH_READY, err);
    return rc;
}

ah_code core_submit_item(ah_engine *e, const char *sid, const char *command, const char *identity,
                         int kind, bool allow_interruption, const core_content *content,
                         ah_error *err) {
    ah_code rc = core_guard(e, err);
    if (rc != AH_OK)
        return rc;
    if (!sid || !command || !*command || strlen(command) > 256 || !identity || !content ||
        !content->json)
        return ah_fail(err, AH_INVALID, "bounded command and input required");
    bool host = false;
    rc = core_work_host_session(e, sid, &host, err);
    if (rc != AH_OK || host)
        return rc != AH_OK ? rc : ah_fail(err, AH_INVALID, "host work cannot accept model input");
    sqlite3_stmt *s = NULL;
    rc = core_prepare(e, "SELECT text,kind FROM commands WHERE session_id=? AND id=?", &s, err);
    if (rc != AH_OK)
        return rc;
    sqlite3_bind_text(s, 1, sid, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(s, 2, command, -1, SQLITE_TRANSIENT);
    int step = sqlite3_step(s);
    if (step == SQLITE_ROW) {
        bool same = sqlite3_column_int(s, 1) == kind &&
                    !strcmp((const char *)sqlite3_column_text(s, 0), identity);
        sqlite3_finalize(s);
        return same ? AH_OK : ah_fail(err, AH_INVALID, "command id reused with different input");
    }
    sqlite3_finalize(s);
    if (step != SQLITE_DONE)
        return ah_fail(err, AH_IO, "command lookup failed");
    core_session session;
    rc = core_load(e, sid, &session, err);
    if (rc != AH_OK)
        return rc;
    bool close_previous = allow_interruption && session.state == AH_OUTCOME_UNKNOWN;
    if (!close_previous) {
        core_operation op;
        ah_code pending = core_next_operation(e, sid, &op, err);
        if (pending == AH_OK) {
            core_operation_free(&op);
            pending = ah_fail(err, AH_BUSY, "finish pending tool exchange before submitting");
        }
        if (pending != AH_NOT_FOUND) {
            core_session_free(&session);
            return pending;
        }
    }
    if (session.state == AH_RUNNING || session.state == AH_WAITING_INPUT ||
        (!close_previous && session.state == AH_OUTCOME_UNKNOWN)) {
        core_session_free(&session);
        return ah_fail(err, AH_BUSY, "session cannot accept input in current state");
    }
    atomic_store_explicit(&e->cancelled, false, memory_order_relaxed);
    uint64_t after = 0;
    rc = core_begin(e, &after, err);
    if (rc == AH_OK && close_previous)
        rc = core_close_interrupted_tools(e, sid, err);
    unsigned turn = session.turn + (session.state == AH_READY ? 0 : 1);
    if (rc == AH_OK)
        rc = save_input(e, sid, command, identity, kind, turn, content, err);
    if (rc == AH_OK)
        rc = core_commit(e, after, err);
    else
        core_rollback(e);
    core_session_free(&session);
    return rc;
}
static ah_code prepare_text(ah_engine *e, const char *text, core_content *content, ah_error *err) {
    size_t complete = 0;
    if (!text || !*text || strlen(text) > e->config.max_context_bytes ||
        !ah_utf8_prefix(text, strlen(text), &complete) || complete != strlen(text))
        return ah_fail(err, AH_INVALID, "bounded nonempty UTF-8 text required");
    yyjson_mut_doc *d = ah_mut_doc_new();
    if (!d)
        return ah_fail(err, AH_IO, "out of memory");
    yyjson_mut_val *item = yyjson_mut_obj(d);
    yyjson_mut_doc_set_root(d, item);
    yyjson_mut_obj_add_str(d, item, "role", "user");
    yyjson_mut_obj_add_strcpy(d, item, "content", text);
    content->json = ah_mut_write(d);
    ah_mut_doc_free(d);
    return content->json ? AH_OK : ah_fail(err, AH_IO, "out of memory");
}

static ah_code submit_text(ah_engine *e, const char *sid, const char *command, const char *text,
                           bool allow_interruption, ah_error *err) {
    ah_code rc = core_guard(e, err);
    if (rc != AH_OK)
        return rc;
    core_content content = {0};
    rc = prepare_text(e, text, &content, err);
    if (rc == AH_OK)
        rc = core_submit_item(e, sid, command, text, 0, allow_interruption, &content, err);
    core_content_free(&content);
    return rc;
}

ah_code core_submit_first(ah_engine *e, const char *model, const char *instructions,
                          const char *effort, const char *command, const char *input,
                          const content_blob *image, char id[AH_ID_CAP], uint64_t *cursor,
                          ah_error *err) {
    char sid[AH_ID_CAP];
    ah_code rc = prepare_session(e, model, instructions, effort, sid, err);
    if (rc != AH_OK)
        return rc;
    if (!command || !*command || strlen(command) > 256)
        return ah_fail(err, AH_INVALID, "bounded command required");
    core_content content = {0};
    if (!image)
        rc = prepare_text(e, input, &content, err);
    uint64_t after;
    if (rc == AH_OK)
        rc = core_begin(e, &after, err);
    if (rc == AH_OK) {
        rc = insert_session(e, sid, model, instructions, effort, err);
        if (rc == AH_OK && image)
            rc = content_artifact_save(e, sid, image, err);
        if (rc == AH_OK && image)
            rc = core_content_prepare(e, sid, input, &content, err);
        if (rc == AH_OK)
            rc = save_input(e, sid, command, image ? content.json : input, image != NULL, 1,
                            &content, err);
        if (rc == AH_OK)
            rc = core_commit(e, after, err);
        else
            core_rollback(e);
        if (rc == AH_OK) {
            atomic_store_explicit(&e->cancelled, false, memory_order_relaxed);
            memcpy(id, sid, AH_ID_CAP);
            *cursor = after;
        }
    }
    core_content_free(&content);
    return rc;
}

ah_code ah_submit(ah_engine *e, const char *sid, const char *command, const char *text,
                  ah_error *err) {
    return submit_text(e, sid, command, text, false, err);
}

ah_code ah_submit_after_interruption(ah_engine *e, const char *sid, const char *command,
                                     const char *text, ah_error *err) {
    return submit_text(e, sid, command, text, true, err);
}
ah_code ah_resume(ah_engine *e, const char *sid, ah_error *err) {
    ah_code rc = core_guard(e, err);
    if (rc != AH_OK)
        return rc;
    core_session session;
    rc = core_load(e, sid, &session, err);
    if (rc != AH_OK)
        return rc;
    ah_state state = session.state;
    core_session_free(&session);
    if (state == AH_READY) {
        atomic_store_explicit(&e->cancelled, false, memory_order_relaxed);
        return AH_OK;
    }
    if (state != AH_STOPPED && state != AH_FAILED)
        return ah_fail(err, state == AH_OUTCOME_UNKNOWN ? AH_UNCERTAIN : AH_INVALID,
                       "session cannot resume in current state");
    atomic_store_explicit(&e->cancelled, false, memory_order_relaxed);
    uint64_t after = 0;
    rc = core_begin(e, &after, err);
    if (rc == AH_OK)
        rc = core_state(e, sid, AH_READY, err);
    if (rc == AH_OK)
        rc = core_event(e, sid, NULL, "session.resumed", "{}", err);
    if (rc == AH_OK)
        rc = core_commit(e, after, err);
    else
        core_rollback(e);
    return rc;
}
static yyjson_mut_val *session_value(yyjson_mut_doc *d, sqlite3_stmt *s) {
    yyjson_mut_val *o = yyjson_mut_obj(d);
    yyjson_mut_obj_add_strcpy(d, o, "id", (const char *)sqlite3_column_text(s, 0));
    yyjson_mut_obj_add_strcpy(d, o, "model", (const char *)sqlite3_column_text(s, 1));
    yyjson_mut_obj_add_str(d, o, "state", ah_state_name((ah_state)sqlite3_column_int(s, 2)));
    yyjson_mut_obj_add_uint(d, o, "turn", (uint64_t)sqlite3_column_int64(s, 3));
    yyjson_mut_obj_add_uint(d, o, "model_calls", (uint64_t)sqlite3_column_int64(s, 4));
    yyjson_mut_obj_add_uint(d, o, "tool_calls", (uint64_t)sqlite3_column_int64(s, 5));
    return o;
}
ah_code ah_sessions_json(ah_engine *e, char **json, ah_error *err) {
    if (json)
        *json = NULL;
    if (!e || !json)
        return ah_fail(err, AH_INVALID, "engine and output required");
    sqlite3_stmt *s = NULL;
    ah_code rc = core_prepare(
        e, "SELECT s.id,s.model,s.state,s.turn,s.model_calls,s.tool_calls FROM sessions s "
           "WHERE NOT EXISTS(SELECT 1 FROM agent_nodes n WHERE n.session_id=s.id "
           "AND n.root_id<>s.id) ORDER BY s.rowid",
        &s, err);
    if (rc != AH_OK)
        return rc;
    yyjson_mut_doc *d = ah_mut_doc_new();
    if (!d) {
        sqlite3_finalize(s);
        return ah_fail(err, AH_IO, "out of memory");
    }
    yyjson_mut_val *arr = yyjson_mut_arr(d);
    yyjson_mut_doc_set_root(d, arr);
    int step;
    while ((step = sqlite3_step(s)) == SQLITE_ROW)
        yyjson_mut_arr_append(arr, session_value(d, s));
    sqlite3_finalize(s);
    if (step != SQLITE_DONE)
        rc = ah_fail(err, AH_IO, "session list failed");
    if (rc == AH_OK) {
        *json = ah_mut_write(d);
        if (!*json)
            rc = ah_fail(err, AH_IO, "out of memory");
    }
    ah_mut_doc_free(d);
    return rc;
}
ah_code core_pending_operation(ah_engine *e, const char *sid, ah_state state, core_operation *op,
                               ah_error *err) {
    const char *status = state == AH_WAITING_APPROVAL  ? "approval"
                         : state == AH_WAITING_INPUT   ? "input"
                         : state == AH_OUTCOME_UNKNOWN ? "unknown"
                                                       : NULL;
    if (!status)
        return core_next_operation(e, sid, op, err);
    sqlite3_stmt *s = NULL;
    ah_code rc = core_prepare(e,
                              "SELECT id FROM operations WHERE session_id=? AND status=? "
                              "ORDER BY seq LIMIT 1",
                              &s, err);
    if (rc == AH_OK) {
        sqlite3_bind_text(s, 1, sid, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(s, 2, status, -1, SQLITE_STATIC);
        int step = sqlite3_step(s);
        if (step == SQLITE_ROW)
            rc = core_get_operation(e, sid, (const char *)sqlite3_column_text(s, 0), op, err);
        else
            rc = step == SQLITE_DONE ? AH_NOT_FOUND : ah_fail(err, AH_IO, "pending lookup failed");
    }
    sqlite3_finalize(s);
    if (rc == AH_NOT_FOUND && state == AH_WAITING_INPUT)
        rc = core_pending_question(e, sid, op, err);
    return rc;
}

static void add_pending_value(yyjson_mut_doc *d, yyjson_mut_val *root, const char *key,
                              core_operation *op) {
    yyjson_mut_val *p = yyjson_mut_obj(d);
    bool question = !strcmp(op->status, "done");
    yyjson_mut_obj_add_val(d, root, key, p);
    yyjson_mut_obj_add_strcpy(d, p, "operation_id", op->id);
    yyjson_mut_obj_add_strcpy(d, p, "call_id", op->call_id);
    yyjson_mut_obj_add_strcpy(d, p, "name", op->name);
    yyjson_mut_obj_add_strcpy(d, p, "status", question ? "input" : op->status);
    if (question)
        yyjson_mut_obj_add_bool(d, p, "background", true);
    yyjson_doc *args = yyjson_read(op->arguments, strlen(op->arguments), 0);
    if (args)
        yyjson_mut_obj_add_val(d, p, "arguments", yyjson_val_mut_copy(d, yyjson_doc_get_root(args)));
    else
        yyjson_mut_obj_add_strcpy(d, p, "arguments", op->arguments);
    yyjson_doc_free(args);
    core_operation_free(op);
}

ah_code ah_session_json(ah_engine *e, const char *sid, char **json, ah_error *err) {
    if (json)
        *json = NULL;
    if (!e || !sid || !json)
        return ah_fail(err, AH_INVALID, "engine, session and output required");
    sqlite3_stmt *s = NULL;
    ah_code rc = core_prepare(
        e,
        "SELECT s.id,s.model,s.state,s.turn,s.model_calls,s.tool_calls,n.root_id,n.name "
        "FROM sessions s LEFT JOIN agent_nodes n ON n.session_id=s.id WHERE s.id=?",
        &s, err);
    if (rc != AH_OK)
        return rc;
    sqlite3_bind_text(s, 1, sid, -1, SQLITE_TRANSIENT);
    int step = sqlite3_step(s);
    if (step != SQLITE_ROW) {
        sqlite3_finalize(s);
        return ah_fail(err, step == SQLITE_DONE ? AH_NOT_FOUND : AH_IO, "session unavailable");
    }
    yyjson_mut_doc *d = ah_mut_doc_new();
    if (!d) {
        sqlite3_finalize(s);
        return ah_fail(err, AH_IO, "out of memory");
    }
    ah_state state = (ah_state)sqlite3_column_int(s, 2);
    yyjson_mut_val *o = session_value(d, s);
    yyjson_mut_doc_set_root(d, o);
    if (sqlite3_column_type(s, 6) != SQLITE_NULL) {
        yyjson_mut_obj_add_strcpy(d, o, "agent_root", (const char *)sqlite3_column_text(s, 6));
        yyjson_mut_obj_add_strcpy(d, o, "agent_name", (const char *)sqlite3_column_text(s, 7));
    }
    sqlite3_finalize(s);
    core_operation op;
    rc = core_pending_operation(e, sid, state, &op, err);
    if (rc == AH_OK)
        add_pending_value(d, o, "pending", &op);
    else if (rc == AH_NOT_FOUND) {
        yyjson_mut_obj_add_null(d, o, "pending");
        rc = AH_OK;
    }
    if (rc == AH_OK && (state == AH_RUNNING || state == AH_WAITING_AGENTS ||
                        state == AH_WAITING_WORK)) {
        rc = core_pending_question(e, sid, &op, err);
        if (rc == AH_OK)
            add_pending_value(d, o, "question", &op);
        else if (rc == AH_NOT_FOUND)
            rc = AH_OK;
    }
    if (rc == AH_OK) {
        *json = ah_mut_write(d);
        if (!*json)
            rc = ah_fail(err, AH_IO, "out of memory");
    }
    ah_mut_doc_free(d);
    return rc;
}
