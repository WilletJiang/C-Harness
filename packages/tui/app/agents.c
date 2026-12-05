#include "app.h"
#include "internal.h"
#include <string.h>

static const char *field(yyjson_val *object, const char *key) {
    const char *value = yyjson_get_str(yyjson_obj_get(object, key));
    return value ? value : "";
}

bool tui_viewing_child(const tui_app *app) {
    return app->root_session[0] && strcmp(app->session, app->root_session);
}

static bool needs_attention(const char *state) {
    return !strcmp(state, "waiting_approval") || !strcmp(state, "waiting_input") ||
           !strcmp(state, "outcome_unknown");
}

ah_code tui_open_agents_picker(tui_app *app, ah_error *error) {
    if (!app->session[0])
        return ah_fail(error, AH_NOT_FOUND, "Send a message to start a conversation");
    bool refreshing = app->pick_kind == TUI_PICK_AGENTS;
    char *json = NULL;
    ah_code code = ah_reader_agents_json(app->reader, app->session, &json, error);
    if (code != AH_OK)
        return code == AH_NOT_FOUND ? ah_fail(error, code, "No agent tree in this conversation")
                                    : code;
    yyjson_doc *doc = yyjson_read(json, strlen(json), 0);
    ah_free(json);
    yyjson_val *agents = yyjson_obj_get(yyjson_doc_get_root(doc), "agents");
    if (!yyjson_is_arr(agents) || !tui_picker_alloc(app, yyjson_arr_size(agents))) {
        yyjson_doc_free(doc);
        return ah_fail(error, AH_IO, "Cannot load the agent tree");
    }
    size_t i, count, selected = 0;
    yyjson_val *agent;
    yyjson_arr_foreach(agents, i, count, agent) {
        const char *id = field(agent, "id");
        unsigned depth = (unsigned)yyjson_get_uint(yyjson_obj_get(agent, "depth"));
        const char *name = depth ? field(agent, "name") : "Main session";
        const char *state = field(agent, "state");
        uint64_t turn = yyjson_get_uint(yyjson_obj_get(agent, "turn"));
        yyjson_val *usage = yyjson_obj_get(agent, "usage");
        bool current = !strcmp(id, app->session);
        if (current)
            selected = i;
        char meta[40], detail[512];
        snprintf(meta, sizeof(meta), current ? "current" : "turn %llu", (unsigned long long)turn);
        snprintf(detail, sizeof(detail),
                 "Status: %s\nTurn: %llu\nTokens: %llu in / %llu out\nID: %s", state,
                 (unsigned long long)turn,
                 (unsigned long long)yyjson_get_uint(yyjson_obj_get(usage, "input_tokens")),
                 (unsigned long long)yyjson_get_uint(yyjson_obj_get(usage, "output_tokens")), id);
        tui_picker_set(app, i, id, name, state, meta, detail, depth, current,
                       needs_attention(state),
                       !strcmp(state, "running") || !strcmp(state, "ready"));
    }
    yyjson_doc_free(doc);
    app->pick_kind = TUI_PICK_AGENTS;
    app->picker = (tui_picker){.open = true,
                               .title = "Agents",
                               .subtitle = "Choose an agent to view its conversation",
                               .can_open = true,
                               .items = app->pick_items,
                               .count = app->pick_count};
    if (!refreshing)
        tui_view_select_picker(app->view, selected);
    return AH_OK;
}

void tui_refresh_agents_picker(tui_app *app) {
    if (!app->refresh_agents)
        return;
    app->refresh_agents = false;
    if (app->pick_kind != TUI_PICK_AGENTS)
        return;
    ah_error error = {0};
    ah_code code = tui_open_agents_picker(app, &error);
    if (code == AH_BUSY)
        app->refresh_agents = true;
    else if (code != AH_OK)
        tui_show_error(app, code, &error);
}
