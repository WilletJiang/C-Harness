#include "app.h"
#include "tui/render/markup.h"
#include <string.h>

#define T_RST "\033[0m"
#define T_DIM "\033[2m"
#define T_BOLD "\033[1m"
#define T_AMBER "\033[38;5;179m"
#define T_RED "\033[38;5;167m"
#define T_RAIL "\033[38;5;244m"

static const struct {
    const char *one, *many, *verb;
} activity_names[TUI_ACTIVITY_KINDS] = {
    [TUI_READS] = {"read", "reads", "Read"},
    [TUI_SEARCHES] = {"search", "searches", "Find"},
    [TUI_WEB_SEARCHES] = {NULL, NULL, "Web"},
    [TUI_LOOKUPS] = {"lookup", "lookups", "Lookup"},
};

const char *tui_tool_verb(const char *name) {
    if (!name || !*name)
        return "call";
    if (!strcmp(name, "read_file"))
        return "read";
    if (!strcmp(name, "write_file"))
        return "write";
    if (!strcmp(name, "apply_changes"))
        return "edit";
    if (!strcmp(name, "exec"))
        return "run";
    if (!strcmp(name, "web_run"))
        return "search";
    if (!strcmp(name, "run_checks"))
        return "check";
    if (!strcmp(name, "view_image"))
        return "view";
    return name;
}

static size_t print_clipped(const char *s, size_t max_columns) {
    if (!s || !*s || !max_columns)
        return 0;
    size_t len = strlen(s);
    size_t columns = tui_markup_width(s, len);
    if (columns <= max_columns) {
        tui_safe_text(stdout, s, len);
        return columns;
    }
    size_t cut = 0, shown = 0, room = max_columns - 1;
    while (cut < len) {
        unsigned width;
        size_t bytes = tui_markup_glyph(s + cut, len - cut, &width);
        if (width > room - shown)
            break;
        cut += bytes;
        shown += width;
    }
    tui_safe_text(stdout, s, cut);
    fputs("\xe2\x80\xa6", stdout);
    return shown + 1;
}

static void print_tool_detail(const char *text, size_t budget, bool is_error) {
    fputs("    " T_DIM "\xe2\x94\x82 " T_RST, stdout);
    fputs(is_error ? T_RED : T_DIM, stdout);
    print_clipped(text, budget);
    fputs(T_RST "\n", stdout);
}

static void print_tool_receipt(tui_app *app, const char *name, const char *summary,
                               const tui_tool_receipt *info, const char *badge, bool is_muted,
                               bool compact) {
    tui_block_begin(app, TUI_BLOCK_TOOL);
    unsigned cols = app->cols ? app->cols : 80;
    if (compact && cols > 96)
        cols = 96;
    const char *verb = tui_tool_verb(name);
    size_t vlen = strlen(verb);
    size_t blen = badge ? strlen(badge) : 0;
    size_t mlen = info->metric[0] ? strlen(info->metric) : 0;
    size_t verb_width = tui_markup_width(verb, vlen);
    size_t verb_col = verb_width > 6 ? verb_width : 6;
    size_t metric_width = tui_markup_width(info->metric, mlen);
    size_t badge_width = blen ? 3 + tui_markup_width(badge, blen) : 0;
    size_t label_width = summary && *summary ? tui_markup_width(summary, strlen(summary)) : 0;
    size_t header_width = verb_col + label_width + metric_width + badge_width + 14;
    bool diagnostic = info->is_error && !info->command && mlen &&
                      (metric_width > cols / 3 || header_width > cols);
    size_t right = (diagnostic ? 0 : metric_width) + badge_width;
    size_t reserved = verb_col + right + 8;
    size_t room = cols > reserved ? cols - reserved : 0;
    size_t budget = room > 6 ? room - 6 : room;
    size_t shown = 0;

    if (info->is_error)
        fputs(T_RED "! " T_RST, stdout);
    else if (is_muted)
        fputs(T_AMBER "- " T_RST, stdout);
    else
        fputs("  ", stdout);

    fputs(info->is_error ? T_RED : T_DIM, stdout);
    tui_safe_text(stdout, verb, vlen);
    for (size_t pad = verb_width; pad < verb_col; ++pad)
        fputc(' ', stdout);

    if (summary && *summary && budget) {
        fputs(T_RST "  ", stdout);
        shown = print_clipped(summary, budget);
    }
    if (mlen && !diagnostic) {
        fputs(T_RST "   ", stdout);
        size_t alignment = info->is_error && budget > 64 ? 64 : budget;
        for (size_t pad = shown; pad < alignment && room > 6; ++pad)
            fputc(' ', stdout);
        fputs(info->is_error ? T_RED : T_DIM, stdout);
        tui_safe_text(stdout, info->metric, mlen);
    }
    if (blen) {
        fputs(T_RST "   " T_AMBER, stdout);
        tui_safe_text(stdout, badge, blen);
    }
    fputs(T_RST "\n", stdout);

    size_t line_budget = cols > 12 ? cols - 12 : 1;
    if (diagnostic)
        print_tool_detail(info->metric, line_budget, true);
    if (info->tail_count && info->total_lines > info->tail_count)
        fprintf(stdout, "    " T_DIM "\xe2\x94\x82 \xe2\x80\xa6 +%zu lines" T_RST "\n",
                info->total_lines - info->tail_count);
    for (unsigned i = 0; i < info->tail_count; ++i)
        print_tool_detail(info->tail[i], line_budget, info->is_error);
    fflush(stdout);
}

static bool activity_kind(const char *name, tui_activity_kind *kind) {
    if (!strcmp(name, "read_file")) {
        *kind = TUI_READS;
    } else if (!strcmp(name, "find")) {
        *kind = TUI_SEARCHES;
    } else if (!strcmp(name, "web_run")) {
        *kind = TUI_WEB_SEARCHES;
    } else if (!strcmp(name, "discover") || !strcmp(name, "recall") ||
               !strcmp(name, "read_result")) {
        *kind = TUI_LOOKUPS;
    } else {
        return false;
    }
    return true;
}

static const char *activity_sample(tui_activity_kind kind, const char *name, const char *text) {
    if (kind == TUI_READS) {
        const char *leaf = strrchr(text, '/');
        return leaf && leaf[1] ? leaf + 1 : text;
    }
    if (!strcmp(name, "read_result"))
        return "tool result";
    if (!strcmp(name, "find") && !strcmp(text, "mode=files"))
        return "file list";
    return text;
}

static void collect(tui_activity *activity, const char *text) {
    ++activity->count;
    if (!*text || activity->examples == sizeof(activity->sample) / sizeof(*activity->sample))
        return;
    char preview[sizeof(*activity->sample)];
    size_t size = strlen(text), cut = size;
    if (cut >= sizeof(preview)) {
        cut = sizeof(preview) - sizeof("…");
        while ((unsigned char)text[cut] >= 0x80 && (unsigned char)text[cut] < 0xc0)
            --cut;
    }
    snprintf(preview, sizeof(preview), "%.*s%s", (int)cut, text, cut < size ? "…" : "");
    for (size_t i = 0; i < activity->examples; ++i)
        if (!strcmp(activity->sample[i], preview))
            return;
    strcpy(activity->sample[activity->examples++], preview);
}

void tui_activity_heading(const tui_app *app, char *text, size_t size) {
    if (!size)
        return;
    text[0] = 0;
    size_t used = 0;
    for (size_t i = 0; i < TUI_ACTIVITY_KINDS; ++i) {
        if (i == TUI_WEB_SEARCHES)
            continue;
        size_t count = app->activity[i].count;
        if (i == TUI_SEARCHES)
            count += app->activity[TUI_WEB_SEARCHES].count;
        if (!count)
            continue;
        int n = snprintf(text + used, size - used, "%s%zu %s", used ? " · " : "", count,
                         count == 1 ? activity_names[i].one : activity_names[i].many);
        if (n < 0 || (size_t)n >= size - used)
            return;
        used += (size_t)n;
    }
}

static void print_samples(const tui_activity *activity, size_t columns) {
    size_t widths[sizeof(activity->sample) / sizeof(*activity->sample) + 1] = {0};
    for (size_t i = 0; i < activity->examples; ++i) {
        const char *sample = activity->sample[i];
        widths[i + 1] = widths[i] + (i ? 2 : 0) + tui_markup_width(sample, strlen(sample));
    }
    size_t shown = activity->examples, suffix_width = 0;
    char suffix[32] = "";
    for (;;) {
        size_t hidden = activity->count - shown;
        if (hidden)
            suffix_width = (size_t)snprintf(suffix, sizeof(suffix), "%s+%zu", shown ? "  " : "", hidden);
        if (shown <= 1 || widths[shown] + suffix_width <= columns)
            break;
        --shown;
    }
    if (shown && suffix_width >= columns) {
        print_clipped(activity->sample[0], columns);
        return;
    }
    for (size_t i = 0; i < shown; ++i) {
        if (i)
            fputs(", ", stdout);
        print_clipped(activity->sample[i], columns - suffix_width);
    }
    print_clipped(suffix, columns);
}

void tui_activity_flush(tui_app *app) {
    char heading[96];
    tui_activity_heading(app, heading, sizeof(heading));
    if (!heading[0])
        return;
    size_t cols = app->cols > 1 ? app->cols - 1 : 1;
    if (cols > 112)
        cols = 112;
    size_t last = 0;
    for (size_t i = 0; i < TUI_ACTIVITY_KINDS; ++i)
        if (app->activity[i].count)
            last = i;
    tui_block_begin(app, TUI_BLOCK_ACTIVITY);
    if (cols > 4) {
        fputs("  " T_AMBER "● " T_RST T_BOLD, stdout);
        print_clipped(heading, cols - 4);
        fputs(T_RST "\n", stdout);
        for (size_t i = 0; cols > 5 && i <= last; ++i) {
            if (!app->activity[i].count)
                continue;
            fputs(i == last ? "  " T_RAIL "└─ " T_RST : "  " T_RAIL "├─ " T_RST, stdout);
            size_t shown = print_clipped(activity_names[i].verb, cols - 5);
            if (cols > 13 && (app->activity[i].examples || app->activity[i].count > 1)) {
                fprintf(stdout, "%*s" T_DIM, (int)(8 - shown), "");
                print_samples(&app->activity[i], cols - 13);
            }
            fputs(T_RST "\n", stdout);
        }
    } else {
        print_clipped(heading, cols);
        fputc('\n', stdout);
    }
    memset(app->activity, 0, sizeof(app->activity));
    fflush(stdout);
}

static const char *command_summary(const char *summary, char text[64]) {
    const char *args = strchr(summary, ' ');
    if (!args || (size_t)(args - summary) > 48)
        return summary;
    const char *exe = summary;
    for (const char *p = summary; p < args; ++p)
        if (*p == '/')
            exe = p + 1;
    size_t n = (size_t)(args - exe);
    bool shell = (n == 2 && !memcmp(exe, "sh", n)) ||
                 (n == 3 && (!memcmp(exe, "zsh", n) || !memcmp(exe, "ksh", n))) ||
                 (n == 4 && (!memcmp(exe, "bash", n) || !memcmp(exe, "dash", n)));
    if (!shell || (strncmp(args, " -c ", 4) && strncmp(args, " -lc ", 5)))
        return summary;
    snprintf(text, 64, "%.*s%s …", (int)n, exe, args[2] == 'l' ? " -lc" : " -c");
    return text;
}

void tui_present_tool(tui_app *app, const char *name, const char *summary,
                      const tui_tool_receipt *info, const char *badge, bool detailed, bool settled) {
    bool compact = settled && !detailed && !info->is_error;
    tui_activity_kind kind;
    if (compact && activity_kind(name, &kind)) {
        collect(&app->activity[kind], activity_sample(kind, name, summary));
        return;
    }
    if (compact && info->command) {
        tui_tool_receipt line = *info;
        line.tail_count = 0;
        line.metric[0] = 0;
        if (info->total_lines)
            snprintf(line.metric, sizeof(line.metric), "%zu %s", info->total_lines,
                     info->total_lines == 1 ? "line of output" : "lines of output");
        char title[64];
        print_tool_receipt(app, name, command_summary(summary, title), &line, badge, false, true);
    } else {
        print_tool_receipt(app, name, summary, info, badge, *badge != 0, false);
    }
}
