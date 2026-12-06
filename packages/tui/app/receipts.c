#include "app.h"
#include "tui/render/markup.h"
#include <stdlib.h>
#include <string.h>

#define T_RST "\033[0m"
#define T_DIM "\033[2m"
#define T_BOLD "\033[1m"
#define T_AMBER "\033[38;5;179m"
#define T_RED "\033[38;5;167m"
#define T_RAIL "\033[38;5;244m"

enum { RECEIPT_WIDTH = 100, SUBJECT_WIDTH = 48, GUTTER = 7 };

struct tui_receipt_row {
    char verb[96], subject[PREVIEW_BYTES + 1];
    tui_tool_receipt info;
    bool warning, expanded, shown;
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
        return "web";
    if (!strcmp(name, "run_checks"))
        return "check";
    if (!strcmp(name, "view_image"))
        return "view";
    if (!strcmp(name, "discover") || !strcmp(name, "recall") || !strcmp(name, "read_result"))
        return "lookup";
    return name;
}

static size_t print_clipped(const char *s, size_t max_columns) {
    if (!*s || !max_columns)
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
    fputs("…", stdout);
    return shown + 1;
}

static void print_tool_detail(const char *text, size_t room, const char *tone) {
    fputs("       " T_RAIL "│ ", stdout);
    fputs(tone, stdout);
    print_clipped(text, room - 2);
    fputs(T_RST "\n", stdout);
}

static void print_row(const tui_receipt_row *row, size_t cols, bool last) {
    const tui_tool_receipt *info = &row->info;
    const char *tone = info->is_error ? T_RED : row->warning ? T_AMBER : T_DIM;
    size_t room = cols - GUTTER;
    size_t subject = room > 72 ? SUBJECT_WIDTH : room * 2 / 3;
    size_t result = room > subject + 2 ? room - subject - 2 : 0;
    bool diagnostic = info->metric[0] &&
                      (!result || (info->is_error && !info->command &&
                                   tui_markup_width(info->metric, strlen(info->metric)) > result));
    fputs(last ? "  " T_RAIL "└─ " T_RST : "  " T_RAIL "├─ " T_RST, stdout);
    fputs(tone, stdout);
    fputs(info->is_error || row->warning ? "! " : "  ", stdout);
    fputs(T_RST, stdout);
    if (info->metric[0] && !diagnostic) {
        size_t shown = print_clipped(row->subject, subject);
        fprintf(stdout, "%*s", (int)(subject + 2 - shown), "");
        fputs(tone, stdout);
        print_clipped(info->metric, result);
    } else {
        print_clipped(row->subject, room);
    }
    fputs(T_RST "\n", stdout);
    if (room <= 2)
        return;
    if (diagnostic)
        print_tool_detail(info->metric, room, tone);
    if (info->tail_count && info->total_lines > info->tail_count) {
        char text[48];
        snprintf(text, sizeof(text), "… +%zu lines", info->total_lines - info->tail_count);
        print_tool_detail(text, room, T_DIM);
    }
    for (unsigned i = 0; i < info->tail_count; ++i)
        print_tool_detail(info->tail[i], room, tone);
}

static void print_preview(const tui_receipt_row *first, const tui_receipt_row *second,
                          size_t count, size_t room) {
    char suffix[48];
    size_t shown = 1;
    if (second) {
        size_t width = tui_markup_width(first->subject, strlen(first->subject)) +
                       tui_markup_width(second->subject, strlen(second->subject));
        int rest = count > 2 ? snprintf(suffix, sizeof(suffix), " +%zu", count - 2) : 0;
        if (width + (size_t)rest + 4 <= room)
            shown = 2;
    }
    if (count > shown)
        snprintf(suffix, sizeof(suffix), " +%zu", count - shown);
    else if (count == 1)
        snprintf(suffix, sizeof(suffix), "%s%.40s", *first->info.metric ? "  " : "",
                 first->info.metric);
    else
        suffix[0] = 0;
    size_t tail = tui_markup_width(suffix, strlen(suffix));
    if (room <= 2 || (count > 1 && tail + 2 >= room))
        return;
    fputs("  " T_DIM, stdout);
    room -= 2;
    if (tail >= room) {
        tail = 0;
        suffix[0] = 0;
    }
    size_t used = print_clipped(first->subject, room - tail);
    if (shown == 2) {
        fputs(", ", stdout);
        print_clipped(second->subject, room - tail - used - 2);
    }
    tui_safe_text(stdout, suffix, strlen(suffix));
}

static void print_batch(tui_app *app, tui_receipt_row *rows, size_t count) {
    tui_block_begin(app, TUI_BLOCK_TOOL);
    size_t cols = app->cols > 1 ? app->cols - 1 : 1;
    if (cols > RECEIPT_WIDTH)
        cols = RECEIPT_WIDTH;
    for (size_t i = 0; i < count; ++i) {
        if (rows[i].shown)
            continue;
        size_t expanded = 0, compact = 0;
        const tui_receipt_row *first = NULL, *second = NULL;
        for (size_t j = i; j < count; ++j) {
            tui_receipt_row *row = &rows[j];
            if (strcmp(rows[i].verb, row->verb))
                continue;
            row->shown = true;
            if (row->expanded) {
                ++expanded;
                continue;
            }
            ++compact;
            if (!first)
                first = row;
            else if (!second && strcmp(first->subject, row->subject))
                second = row;
        }
        char title[128];
        snprintf(title, sizeof(title), "%s · %zu", rows[i].verb, compact + expanded);
        size_t room = cols > 4 ? cols - 4 : cols;
        if (cols > 4)
            fputs("  " T_AMBER "● " T_RST T_BOLD, stdout);
        size_t used = print_clipped(title, room);
        if (first)
            print_preview(first, second, compact, room - used);
        fputs(T_RST "\n", stdout);
        if (cols <= GUTTER)
            continue;
        for (size_t j = i; expanded && j < count; ++j) {
            if (rows[j].expanded && !strcmp(rows[i].verb, rows[j].verb))
                print_row(&rows[j], cols, --expanded == 0);
        }
    }
    fflush(stdout);
}

void tui_activity_heading(const tui_app *app, char *text, size_t size) {
    size_t count = app->receipts.count;
    if (count)
        snprintf(text, size, "%zu tool %s", count, count == 1 ? "call" : "calls");
    else if (size)
        text[0] = 0;
}

void tui_activity_flush(tui_app *app) {
    tui_receipt_batch *batch = &app->receipts;
    if (batch->count)
        print_batch(app, batch->rows, batch->count);
    batch->count = 0;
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
    tui_receipt_row row = {.info = *info, .warning = *badge != 0,
                           .expanded = detailed || !settled || info->is_error || *badge};
    const char *verb = tui_tool_verb(name);
    char command[64];
    if (*badge)
        snprintf(row.info.metric, sizeof(row.info.metric), "%s", badge);
    if (!row.expanded) {
        if (info->command) {
            row.info.tail_count = 0;
            row.info.metric[0] = 0;
            if (info->total_lines)
                snprintf(row.info.metric, sizeof(row.info.metric), "%zu %s of output",
                         info->total_lines, info->total_lines == 1 ? "line" : "lines");
            summary = command_summary(summary, command);
        } else if (!strcmp(verb, "read")) {
            row.info.metric[0] = 0;
        } else if (!strcmp(verb, "find") && !strcmp(summary, "mode=files")) {
            summary = "file list";
        } else if (!strcmp(name, "read_result")) {
            summary = "tool result";
        }
    }
    snprintf(row.verb, sizeof(row.verb), "%s", verb);
    snprintf(row.subject, sizeof(row.subject), "%s", *summary ? summary : "—");
    tui_receipt_batch *batch = &app->receipts;
    if (batch->count == batch->capacity) {
        size_t capacity = batch->capacity ? batch->capacity * 2 : 8;
        tui_receipt_row *rows = batch->capacity <= SIZE_MAX / 2 / sizeof(row)
                                    ? realloc(batch->rows, capacity * sizeof(row)) : NULL;
        if (!rows) {
            tui_activity_flush(app);
            print_batch(app, &row, 1);
            return;
        }
        batch->rows = rows;
        batch->capacity = capacity;
    }
    batch->rows[batch->count++] = row;
}
