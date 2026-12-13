#include "file_pusher.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <SDL3/SDL_filesystem.h>

#include "adb/adb.h"
#include "control_msg.h"
#include "controller.h"
#include "pull_finder.h"
#include "util/log.h"
#include "util/process.h"
#include "util/process_intr.h"

#define DEFAULT_PUSH_TARGET "/sdcard/Download/"

static void
sc_file_pusher_request_destroy(struct sc_file_pusher_request *req) {
    free(req->file);
}

bool
sc_file_pusher_init(struct sc_file_pusher *fp, struct sc_controller *controller,
                    const char *serial, const char *push_target,
                    const char *pull_target) {
    assert(controller);
    assert(serial);

    sc_vecdeque_init(&fp->queue);

    bool ok = sc_mutex_init(&fp->mutex);
    if (!ok) {
        return false;
    }

    ok = sc_cond_init(&fp->event_cond);
    if (!ok) {
        sc_mutex_destroy(&fp->mutex);
        return false;
    }

    ok = sc_intr_init(&fp->intr);
    if (!ok) {
        sc_cond_destroy(&fp->event_cond);
        sc_mutex_destroy(&fp->mutex);
        return false;
    }

    fp->serial = strdup(serial);
    if (!fp->serial) {
        LOG_OOM();
        sc_intr_destroy(&fp->intr);
        sc_cond_destroy(&fp->event_cond);
        sc_mutex_destroy(&fp->mutex);
        return false;
    }

    // lazy initialization
    fp->initialized = false;

    fp->stopped = false;

    fp->push_target = push_target ? push_target : DEFAULT_PUSH_TARGET;
    fp->pull_target = pull_target;
    fp->controller = controller;

    return true;
}

void
sc_file_pusher_destroy(struct sc_file_pusher *fp) {
    sc_cond_destroy(&fp->event_cond);
    sc_mutex_destroy(&fp->mutex);
    sc_intr_destroy(&fp->intr);
    free(fp->serial);

    while (!sc_vecdeque_is_empty(&fp->queue)) {
        struct sc_file_pusher_request *req = sc_vecdeque_popref(&fp->queue);
        assert(req);
        sc_file_pusher_request_destroy(req);
    }
    sc_vecdeque_destroy(&fp->queue);
}

static bool
enqueue(struct sc_file_pusher *fp, struct sc_file_pusher_request req) {
    // start file_pusher if it's used for the first time
    if (!fp->initialized) {
        if (!sc_file_pusher_start(fp)) {
            return false;
        }
        fp->initialized = true;
    }

    sc_mutex_lock(&fp->mutex);
    bool was_empty = sc_vecdeque_is_empty(&fp->queue);
    bool res = sc_vecdeque_push(&fp->queue, req);
    if (!res) {
        LOG_OOM();
        sc_mutex_unlock(&fp->mutex);
        return false;
    }

    if (was_empty) {
        sc_cond_signal(&fp->event_cond);
    }
    sc_mutex_unlock(&fp->mutex);

    return true;
}

bool
sc_file_pusher_request(struct sc_file_pusher *fp,
                       enum sc_file_pusher_action action, char *file) {
    LOGI("Request to %s %s", action == SC_FILE_PUSHER_ACTION_INSTALL_APK
                                 ? "install" : "push",
                             file);
    struct sc_file_pusher_request req = {
        .action = action,
        .file = file,
    };
    return enqueue(fp, req);
}

bool
sc_file_pusher_request_pull(struct sc_file_pusher *fp,
                            struct sc_position position) {
    struct sc_file_pusher_request req = {
        .action = SC_FILE_PUSHER_ACTION_PULL_FILE,
        .file = NULL,
        .position = position,
    };
    return enqueue(fp, req);
}

#define SHELL_OUTPUT_MAX (4 * 1024 * 1024)

// Run a command in the device shell, return its output (to be freed)
static char *
shell_output(struct sc_intr *intr, const char *serial, const char *command) {
    char *buf = malloc(SHELL_OUTPUT_MAX);
    if (!buf) {
        LOG_OOM();
        return NULL;
    }

    const char *const argv[] = {
        sc_adb_get_executable(), "-s", serial, "shell", command, NULL,
    };

    sc_pipe pout;
    sc_pid pid;
    enum sc_process_result r =
        sc_process_execute_p(argv, &pid, 0, NULL, &pout, NULL);
    if (r != SC_PROCESS_SUCCESS) {
        LOGE("Could not execute \"adb shell\"");
        free(buf);
        return NULL;
    }

    if (!sc_intr_set_process(intr, pid)) {
        // already interrupted
        sc_process_terminate(pid);
    }

    ssize_t len =
        sc_pipe_read_all_intr(intr, pid, pout, buf, SHELL_OUTPUT_MAX - 1);
    sc_pipe_close(pout);
    // The exit code is ignored on purpose: "find" fails on unreadable folders
    sc_process_wait(pid, false);
    sc_intr_set_process(intr, SC_PROCESS_NONE);
    sc_process_close(pid);

    if (len == -1) {
        free(buf);
        return NULL;
    }

    buf[len] = '\0';
    return buf;
}

// Convert a position in the video frame to device screen coordinates, which
// are the ones used by uiautomator
static bool
to_device_point(struct sc_file_pusher *fp, const struct sc_position *position,
                int *x, int *y) {
    char *out = shell_output(&fp->intr, fp->serial, "wm size");
    if (!out) {
        return false;
    }

    // "Override size" (if any) is printed after "Physical size"
    const char *line = strstr(out, "Override size:");
    if (!line) {
        line = strstr(out, "Physical size:");
    }

    int w, h;
    bool ok = line && sscanf(strchr(line, ':') + 1, "%d x %d", &w, &h) == 2;
    free(out);
    if (!ok || !position->screen_size.width || !position->screen_size.height) {
        return false;
    }

    bool landscape = position->screen_size.width > position->screen_size.height;
    if (landscape != (w > h)) {
        int tmp = w;
        w = h;
        h = tmp;
    }

    *x = (int64_t) position->point.x * w / position->screen_size.width;
    *y = (int64_t) position->point.y * h / position->screen_size.height;
    return true;
}

// Return the device path of the most recent file having this name (to be freed)
static char *
find_on_device(struct sc_file_pusher *fp, const char *name) {
    char *pattern = sc_pull_quote_pattern(name);
    if (!pattern) {
        LOG_OOM();
        return NULL;
    }

    char *command;
    int r = asprintf(&command, "find /sdcard/ /storage/*-*/ -type f "
                               "-name %s -exec stat -c '%%Y %%n' {} + "
                               "2>/dev/null", pattern);
    free(pattern);
    if (r == -1) {
        LOG_OOM();
        return NULL;
    }

    char *out = shell_output(&fp->intr, fp->serial, command);
    free(command);
    if (!out) {
        return NULL;
    }

    const char *best = NULL;
    long long best_time = -1;
    unsigned count = 0;
    char *saveptr;
    for (char *line = strtok_r(out, "\r\n", &saveptr); line;
            line = strtok_r(NULL, "\r\n", &saveptr)) {
        char *path;
        long long mtime = strtoll(line, &path, 10);
        if (path == line || path[0] != ' ' || path[1] != '/') {
            continue;
        }
        ++count;
        LOGD("Candidate: %s", path + 1);
        if (mtime > best_time) {
            best_time = mtime;
            best = path + 1;
        }
    }

    char *result = best ? strdup(best) : NULL;
    if (count > 1 && result) {
        LOGW("%u files are named \"%s\", copying the most recent one: %s",
             count, name, result);
    }
    free(out);
    return result;
}

// Build a local path which does not overwrite an existing file
static char *
get_local_path(const char *dir, const char *name) {
    size_t dir_len = strlen(dir);
    bool has_sep = dir_len
                && (dir[dir_len - 1] == '/' || dir[dir_len - 1] == '\\');
    const char *sep = has_sep ? "" : "/";

    const char *dot = strrchr(name, '.');
    int stem_len = dot ? (int) (dot - name) : (int) strlen(name);
    const char *ext = dot ? dot : "";

    for (unsigned i = 1; i < 1000; ++i) {
        char *path;
        int r = i == 1
              ? asprintf(&path, "%s%s%s", dir, sep, name)
              : asprintf(&path, "%s%s%.*s (%u)%s", dir, sep, stem_len, name, i,
                         ext);
        if (r == -1) {
            LOG_OOM();
            return NULL;
        }
        if (!SDL_GetPathInfo(path, NULL)) {
            return path; // does not exist
        }
        free(path);
    }
    return NULL;
}

static void
pull_file(struct sc_file_pusher *fp, const struct sc_position *position) {
    const char *dir = fp->pull_target;
    if (!dir) {
        dir = SDL_GetUserFolder(SDL_FOLDER_DOWNLOADS);
        if (!dir) {
            LOGE("Downloads folder not found, use --pull-target");
            return;
        }
    }

    LOGI("Identifying the dragged file...");

    int x, y;
    if (!to_device_point(fp, position, &x, &y)) {
        LOGE("Could not get the device screen size");
        return;
    }

    char *xml = shell_output(&fp->intr, fp->serial,
        "f=/data/local/tmp/scrcpy-ui.xml; rm -f $f; "
        "uiautomator dump $f >/dev/null 2>&1; cat $f; rm -f $f");
    if (!xml) {
        return;
    }

    if (!strstr(xml, "<hierarchy")) {
        LOGE("Could not read the device screen content (retry once the screen "
             "is still)");
        free(xml);
        return;
    }

    char name[256];
    enum sc_pull_find_result result =
        sc_pull_find_name(xml, x, y, name, sizeof(name));
    free(xml);
    if (result != SC_PULL_FIND_OK) {
        LOGE(result == SC_PULL_FIND_AMBIGUOUS
                 ? "Several filenames under the pointer, drag from one file"
                 : "No filename (with its extension) found under the pointer");
        return;
    }

    char *remote = find_on_device(fp, name);
    if (!remote) {
        LOGE("\"%s\" not found in the device storage", name);
        return;
    }

    sc_pull_sanitize_name(name);
    char *local = get_local_path(dir, name);
    if (!local) {
        free(remote);
        return;
    }

    LOGI("Copying %s...", remote);
    if (sc_adb_pull(&fp->intr, fp->serial, remote, local, 0)) {
        LOGI("%s successfully copied to %s", remote, local);
    } else {
        LOGE("Failed to copy %s to %s", remote, local);
    }

    free(local);
    free(remote);
}

static bool
request_scan_file(struct sc_file_pusher *fp) {
    struct sc_control_msg msg;
    msg.type = SC_CONTROL_MSG_TYPE_SCAN_FILE;
    msg.scan_file.path = strdup(fp->push_target);
    if (!msg.scan_file.path) {
        LOG_OOM();
        return false;
    }

    if (!sc_controller_push_msg(fp->controller, &msg)) {
        LOGW("Could not request 'scan file'");
        free(msg.scan_file.path);
        return false;
    }

    return true;
}

static int
run_file_pusher(void *data) {
    struct sc_file_pusher *fp = data;
    struct sc_intr *intr = &fp->intr;

    const char *serial = fp->serial;
    assert(serial);

    const char *push_target = fp->push_target;
    assert(push_target);

    for (;;) {
        sc_mutex_lock(&fp->mutex);
        while (!fp->stopped && sc_vecdeque_is_empty(&fp->queue)) {
            sc_cond_wait(&fp->event_cond, &fp->mutex);
        }
        if (fp->stopped) {
            // stop immediately, do not process further events
            sc_mutex_unlock(&fp->mutex);
            break;
        }

        assert(!sc_vecdeque_is_empty(&fp->queue));
        struct sc_file_pusher_request req = sc_vecdeque_pop(&fp->queue);
        sc_mutex_unlock(&fp->mutex);

        if (req.action == SC_FILE_PUSHER_ACTION_PULL_FILE) {
            pull_file(fp, &req.position);
        } else if (req.action == SC_FILE_PUSHER_ACTION_INSTALL_APK) {
            LOGI("Installing %s...", req.file);
            bool ok = sc_adb_install(intr, serial, req.file, 0);
            if (ok) {
                LOGI("%s successfully installed", req.file);
            } else {
                LOGE("Failed to install %s", req.file);
            }
        } else {
            LOGI("Pushing %s...", req.file);
            bool ok = sc_adb_push(intr, serial, req.file, push_target, 0);
            if (ok) {
                LOGI("%s successfully pushed to %s", req.file, push_target);
                request_scan_file(fp); // any error already logged
            } else {
                LOGE("Failed to push %s to %s", req.file, push_target);
            }
        }

        sc_file_pusher_request_destroy(&req);
    }
    return 0;
}

bool
sc_file_pusher_start(struct sc_file_pusher *fp) {
    LOGD("Starting file_pusher thread");

    bool ok = sc_thread_create(&fp->thread, run_file_pusher, "scrcpy-file", fp);
    if (!ok) {
        LOGE("Could not start file_pusher thread");
        return false;
    }

    return true;
}

void
sc_file_pusher_stop(struct sc_file_pusher *fp) {
    if (fp->initialized) {
        sc_mutex_lock(&fp->mutex);
        fp->stopped = true;
        sc_cond_signal(&fp->event_cond);
        sc_intr_interrupt(&fp->intr);
        sc_mutex_unlock(&fp->mutex);
    }
}

void
sc_file_pusher_join(struct sc_file_pusher *fp) {
    if (fp->initialized) {
        sc_thread_join(&fp->thread, NULL);
    }
}
