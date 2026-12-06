#include "local_internal.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>

const char ah_write_schema[] =
    "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\",\"minLength\":1,"
    "\"maxLength\":4096},\"content\":{\"type\":\"string\",\"maxLength\":1048576},"
    "\"base_snapshot\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":9007199254740991},"
    "\"base_revision\":{\"type\":\"string\",\"minLength\":64,\"maxLength\":64},"
    "\"expect_absent\":{\"type\":\"boolean\"}},"
    "\"required\":[\"path\",\"content\"],\"additionalProperties\":false}";
ah_code ah_local_replace(int parent, const char *leaf, const char *content, size_t length,
                         const struct stat *original, bool expect_absent, const ah_tool_call *call,
                         ah_tool_result *result, ah_error *error) {
    struct stat st;
    int exists = fstatat(parent, leaf, &st, AT_SYMLINK_NOFOLLOW);
    if ((!exists && !S_ISREG(st.st_mode)) || (exists && errno != ENOENT) ||
        (original && (exists || !ah_local_same_file(original, &st))) || (expect_absent && !exists))
        return ah_local_error(call, result, error, AH_INVALID,
                              "Write target is not regular or changed during edit");
    if (call->auto_approved && !exists && (!length || !ah_local_auto_approve_target(&st)))
        return ah_local_error(call, result, error, AH_AUTH, "Edit no longer qualifies for automatic approval");
    mode_t mode = exists ? 0600 : st.st_mode & 07777;
    char temporary[96];
    int fd = -1;
    for (unsigned i = 0; i < 100; ++i) {
        snprintf(temporary, sizeof(temporary), ".ah-write-%ld-%llu-%u", (long)getpid(),
                 (unsigned long long)ah_now_ms(), i);
        fd = openat(parent, temporary, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0 || errno != EEXIST)
            break;
    }
    ah_code code = fd < 0 ? AH_IO : AH_OK;
    size_t done = 0;
    while (code == AH_OK && done < length) {
        code = ah_local_stopped(call);
        if (code != AH_OK)
            break;
        ssize_t n = write(fd, content + done, length - done);
        if (n > 0)
            done += (size_t)n;
        else if (n < 0 && errno == EINTR)
            continue;
        else
            code = AH_IO;
    }
    if (code == AH_OK && (fchmod(fd, mode) || fsync(fd)))
        code = AH_IO;
    if (fd >= 0 && close(fd) && code == AH_OK)
        code = AH_IO;
    if (code == AH_OK)
        code = ah_local_stopped(call);
    /* This detects observed changes, not a compare-and-swap against external writers. */
    if (code == AH_OK) {
        exists = fstatat(parent, leaf, &st, AT_SYMLINK_NOFOLLOW);
        if ((!exists && !S_ISREG(st.st_mode)) || (exists && errno != ENOENT) ||
            (original && (exists || !ah_local_same_file(original, &st))) ||
            (expect_absent && !exists))
            code = AH_INVALID;
        else if (call->auto_approved && !exists && (!length || !ah_local_auto_approve_target(&st)))
            code = AH_AUTH;
    }
    bool committed = false;
    if (code == AH_OK) {
        /* linkat supplies atomic create-if-absent on POSIX, unlike renameat. */
        int replaced = expect_absent ? linkat(parent, temporary, parent, leaf, 0)
                                     : renameat(parent, temporary, parent, leaf);
        if (replaced)
            code = AH_IO;
        else {
            committed = true;
            bool cleanup_failed = expect_absent && unlinkat(parent, temporary, 0);
            if (fsync(parent) || cleanup_failed) {
                code = AH_UNCERTAIN;
                result->outcome_unknown = true;
            }
        }
    }
    if (!committed && fd >= 0)
        unlinkat(parent, temporary, 0);
    if (code != AH_OK)
        return ah_local_error(call, result, error, code,
                              committed
                                  ? "File replaced, but directory durability is uncertain"
                                  : "Write failed, target changed, or cancelled before commit");
    return AH_OK;
}

static ah_code write_receipt(const ah_tool_call *call, const char *content, size_t length,
                             ah_tool_result *result, ah_error *error) {
    yyjson_mut_doc *doc = ah_mut_doc_new();
    yyjson_mut_val *output = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, output);
    yyjson_mut_obj_add_bool(doc, output, "ok", true);
    yyjson_mut_obj_add_uint(doc, output, "bytes", length);
    char revision[65];
    ah_hash_bytes(content, length, revision);
    yyjson_mut_obj_add_strcpy(doc, output, "revision", revision);
    yyjson_mut_obj_add_str(doc, output, "status", "applied");
    result->outcome_unknown = true;
    ah_code code = ah_local_finish(call, result, doc, error);
    if (code == AH_OK)
        result->outcome_unknown = false;
    return code;
}

static yyjson_doc *write_arguments(const ah_tool_call *call, const char *schema,
                                   ah_tool_result *result, ah_error *error) {
    yyjson_doc *args = ah_local_arguments(call, schema, result, error);
    if (args && ah_local_limit(call) < 256) {
        yyjson_doc_free(args);
        args = NULL;
        ah_local_error(call, result, error, AH_LIMIT, "Output limit too small for write receipt");
    }
    return args;
}

static ah_code write_expected(int parent, const char *leaf, yyjson_val *root,
                              const ah_tool_call *call, struct stat *original, bool *observed,
                              ah_error *error) {
    if (yyjson_obj_get(root, "base_snapshot"))
        return ah_fail(error, AH_INVALID, "Edit snapshot was not resolved");
    yyjson_val *base = yyjson_obj_get(root, "base_revision");
    bool absent = yyjson_is_true(yyjson_obj_get(root, "expect_absent"));
    if ((base && absent) || (call->require_revision && !base && !absent))
        return ah_fail(error, AH_INVALID,
                       "Supply base_revision or expect_absent=true for a coordinated write");
    if (!base)
        return AH_OK;
    char *source = NULL, revision[65];
    size_t length = 0;
    ah_code code = ah_local_source(parent, leaf, call, original, &source, &length, NULL);
    if (code == AH_OK) {
        ah_hash_bytes(source, length, revision);
        if (!yyjson_equals_str(base, revision))
            code = ah_fail(error, AH_INVALID, "Base revision changed; read the current file first");
        else
            *observed = true;
    } else
        code = ah_fail(error, code, "Cannot read stable write source");
    free(source);
    return code;
}

ah_code ah_local_write_file(void *context, const ah_tool_call *call, ah_tool_result *result,
                            ah_error *error) {
    ah_error local_error;
    if (!error)
        error = &local_error;
    yyjson_doc *args = write_arguments(call, ah_write_schema, result, error);
    if (!args)
        return error->code;
    yyjson_val *root = yyjson_doc_get_root(args), *content = yyjson_obj_get(root, "content");
    size_t length = yyjson_get_len(content);
    if (length > AH_LOCAL_MAX_BYTES) {
        yyjson_doc_free(args);
        return ah_local_error(call, result, error, AH_LIMIT, "File content exceeds byte limit");
    }
    char leaf[4097];
    int parent = ah_local_parent_fd(context, yyjson_obj_get(root, "path"), leaf);
    struct stat original;
    bool observed = false;
    ah_code code =
        parent < 0
            ? ah_fail(error, AH_INVALID, "Path is invalid or cannot be traversed without symlinks")
            : write_expected(parent, leaf, root, call, &original, &observed, error);
    if (code != AH_OK) {
        char message[AH_ERROR_CAP];
        snprintf(message, sizeof(message), "%s", error->message);
        code = ah_local_error(call, result, error, code, message);
    } else
        code = ah_local_replace(
            parent, leaf, yyjson_get_str(content), length, observed ? &original : NULL,
            yyjson_is_true(yyjson_obj_get(root, "expect_absent")), call, result, error);
    if (parent >= 0)
        close(parent);
    if (code == AH_OK && !result->is_error)
        code = write_receipt(call, yyjson_get_str(content), length, result, error);
    yyjson_doc_free(args);
    return code;
}
