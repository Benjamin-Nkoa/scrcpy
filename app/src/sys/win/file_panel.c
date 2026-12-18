#define COBJMACROS

#include "file_panel.h"

// util/process.h must come first: winsock2.h must never be included AFTER
// windows.h
#include "util/process.h"

#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include <windowsx.h>
#include <commctrl.h>
#include <objidl.h>
#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>

#include <SDL3/SDL.h>

#include "adb/adb.h"
#include "control_msg.h"
#include "controller.h"
#include "phone_files.h"
#include "util/log.h"
#include "util/str.h"
#include "util/thread.h"

#define PANEL_CLASS L"ScrcpyPhoneFilesPanel"

#define WM_APP_STOP      (WM_APP + 1)
#define WM_APP_TOGGLE    (WM_APP + 2)
#define WM_APP_FIRSTLOAD (WM_APP + 3)
#define WM_APP_GOTO      (WM_APP + 4)
#define WM_APP_KEY       (WM_APP + 5)

#define TIMER_DOCK 1

enum {
    IDC_UP = 101,
    IDC_REFRESH,
    IDC_PATH,
    IDC_PLACES,
    IDC_SORT,
    IDC_LIST,
    IDC_STATUS,
    IDC_PROGRESS,
    IDC_CANCEL,
};

#define CAPTURE_MAX (16 * 1024 * 1024)

struct sc_file_panel {
    sc_thread thread;
    char *serial;
    struct sc_controller *controller;
    HWND owner; // the scrcpy (SDL) window

    HANDLE ready; // signaled once the window is created (or has failed)
    bool ok;

    // Everything below is only accessed from the panel thread
    HWND hwnd;
    HWND up_btn, refresh_btn, path_edit, places, sort, list, status;
    HWND progress, cancel_btn;
    HFONT font;
    int dpi;
    int width;
    wchar_t *cache_root;

    char *dir; // current directory on the device
    struct sc_phone_listing listing;
    enum sc_phone_sort sort_mode;

    bool wanted;  // the user wants the panel visible
    bool docked;  // follows the scrcpy window
    bool loaded;  // initial listing requested
    bool busy;    // an operation is running (nested message loop)
    bool show_progress;
    bool cancelled;
    bool quit;
    RECT last_owner;
};

// A selected item (copied from the listing)
struct sel {
    char *remote;
    bool is_dir;
    int64_t size;
    int64_t mtime;
};

struct capture {
    char *data;
    size_t len;
    size_t cap;
};

static int
scale(const struct sc_file_panel *p, int px) {
    return MulDiv(px, p->dpi, 96);
}

static wchar_t *
u8w(const char *s) {
    return sc_str_to_wchars(s);
}

static char *
w8(const wchar_t *s) {
    return sc_str_from_wchars(s);
}

static void
set_status(struct sc_file_panel *p, const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    wchar_t *w = u8w(buf);
    if (w) {
        SetWindowTextW(p->status, w);
        free(w);
    }
}

// ---------------------------------------------------------------- layout

static void
layout(struct sc_file_panel *p) {
    RECT rc;
    GetClientRect(p->hwnd, &rc);
    int w = rc.right;
    int h = rc.bottom;

    int m = scale(p, 6);
    int gap = scale(p, 4);
    int row = scale(p, 24);
    int up_w = scale(p, 28);
    int refresh_w = scale(p, 78);
    int sort_w = scale(p, 140);
    int status_h = scale(p, 34);
    int bar_h = scale(p, 22);
    int cancel_w = scale(p, 80);

    int y = m;
    SetWindowPos(p->up_btn, NULL, m, y, up_w, row, SWP_NOZORDER);
    SetWindowPos(p->refresh_btn, NULL, w - m - refresh_w, y, refresh_w, row,
                 SWP_NOZORDER);
    SetWindowPos(p->path_edit, NULL, m + up_w + gap, y,
                 w - 2 * m - up_w - refresh_w - 2 * gap, row, SWP_NOZORDER);
    y += row + gap;

    // The height of a combo box includes its drop-down list
    SetWindowPos(p->places, NULL, m, y, w - 2 * m - sort_w - gap,
                 scale(p, 300), SWP_NOZORDER);
    SetWindowPos(p->sort, NULL, w - m - sort_w, y, sort_w, scale(p, 200),
                 SWP_NOZORDER);
    y += row + gap;

    int bottom = h - m - status_h;
    SetWindowPos(p->status, NULL, m, bottom, w - 2 * m, status_h, SWP_NOZORDER);
    bottom -= gap;

    if (p->show_progress) {
        bottom -= bar_h;
        SetWindowPos(p->progress, NULL, m, bottom, w - 2 * m - cancel_w - gap,
                     bar_h, SWP_NOZORDER);
        SetWindowPos(p->cancel_btn, NULL, w - m - cancel_w, bottom, cancel_w,
                     bar_h, SWP_NOZORDER);
        bottom -= gap;
    }

    int list_h = bottom - y;
    if (list_h < scale(p, 40)) {
        list_h = scale(p, 40);
    }
    SetWindowPos(p->list, NULL, m, y, w - 2 * m, list_h, SWP_NOZORDER);

    // columns
    RECT lrc;
    GetClientRect(p->list, &lrc);
    int size_col = scale(p, 78);
    int date_col = scale(p, 118);
    int name_col = lrc.right - size_col - date_col;
    if (name_col < scale(p, 80)) {
        name_col = scale(p, 80);
    }
    SendMessageW(p->list, LVM_SETCOLUMNWIDTH, 0, name_col);
    SendMessageW(p->list, LVM_SETCOLUMNWIDTH, 1, size_col);
    SendMessageW(p->list, LVM_SETCOLUMNWIDTH, 2, date_col);
}

// ---------------------------------------------------------- busy handling

static void
pump(struct sc_file_panel *p) {
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
            p->quit = true;
            PostQuitMessage((int) msg.wParam);
            return;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

static void
set_marquee(struct sc_file_panel *p, bool marquee) {
    LONG_PTR style = GetWindowLongPtrW(p->progress, GWL_STYLE);
    if (marquee) {
        SetWindowLongPtrW(p->progress, GWL_STYLE, style | PBS_MARQUEE);
        SendMessageW(p->progress, PBM_SETMARQUEE, TRUE, 30);
    } else {
        SendMessageW(p->progress, PBM_SETMARQUEE, FALSE, 0);
        SetWindowLongPtrW(p->progress, GWL_STYLE, style & ~PBS_MARQUEE);
        SendMessageW(p->progress, PBM_SETRANGE32, 0, 1000);
        SendMessageW(p->progress, PBM_SETPOS, 0, 0);
    }
}

static void
begin_busy(struct sc_file_panel *p, bool cancellable, const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    p->busy = true;
    p->cancelled = false;
    p->show_progress = cancellable;
    ShowWindow(p->progress, cancellable ? SW_SHOW : SW_HIDE);
    ShowWindow(p->cancel_btn, cancellable ? SW_SHOW : SW_HIDE);
    if (cancellable) {
        set_marquee(p, false);
    }
    layout(p);
    set_status(p, "%s", buf);
}

static void
end_busy(struct sc_file_panel *p) {
    p->busy = false;
    p->show_progress = false;
    ShowWindow(p->progress, SW_HIDE);
    ShowWindow(p->cancel_btn, SW_HIDE);
    layout(p);
    if (p->quit) {
        DestroyWindow(p->hwnd);
    }
}

// ----------------------------------------------------------- running adb

static void
capture_append(struct capture *c, const char *data, size_t len) {
    if (c->len + len > CAPTURE_MAX) {
        return; // drop the excess
    }
    if (c->len + len + 1 > c->cap) {
        size_t cap = c->cap ? c->cap : 4096;
        while (cap < c->len + len + 1) {
            cap *= 2;
        }
        char *d = realloc(c->data, cap);
        if (!d) {
            return;
        }
        c->data = d;
        c->cap = cap;
    }
    memcpy(c->data + c->len, data, len);
    c->len += len;
    c->data[c->len] = '\0';
}

static void
drain(HANDLE pipe, struct capture *c) {
    char buf[4096];
    for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(pipe, NULL, 0, NULL, &avail, NULL) || !avail) {
            return;
        }
        DWORD n = avail < sizeof(buf) ? avail : (DWORD) sizeof(buf);
        DWORD read;
        if (!ReadFile(pipe, buf, n, &read, NULL) || !read) {
            return;
        }
        if (c) {
            capture_append(c, buf, read);
        }
    }
}

typedef void (*tick_fn)(struct sc_file_panel *p, void *userdata);

// Run "adb -s <serial> <args>" while keeping the window alive.
// Return the exit code, or -1 if it could not run or was cancelled.
static int
run_adb(struct sc_file_panel *p, const char *const args[], struct capture *out,
        struct capture *err, tick_fn tick, void *userdata) {
    const char *argv[16];
    int n = 0;
    argv[n++] = sc_adb_get_executable();
    argv[n++] = "-s";
    argv[n++] = p->serial;
    for (const char *const *a = args; *a; ++a) {
        if (n >= 15) {
            return -1;
        }
        argv[n++] = *a;
    }
    argv[n] = NULL;

    sc_pid pid;
    sc_pipe pout;
    sc_pipe perr;
    if (sc_process_execute_p(argv, &pid, 0, NULL, &pout, &perr)
            != SC_PROCESS_SUCCESS) {
        return -1;
    }

    bool killed = false;
    for (;;) {
        drain(pout, out);
        drain(perr, err);

        DWORD w = MsgWaitForMultipleObjects(1, &pid, FALSE, 40, QS_ALLINPUT);
        if (w == WAIT_OBJECT_0) {
            break; // the process terminated
        }
        pump(p);
        if (p->cancelled || p->quit) {
            sc_process_terminate(pid);
            killed = true;
            break;
        }
        if (tick) {
            tick(p, userdata);
        }
    }

    sc_exit_code code = sc_process_wait(pid, true);
    drain(pout, out);
    drain(perr, err);
    sc_pipe_close(pout);
    sc_pipe_close(perr);
    return killed ? -1 : (int) code;
}

// First line of an error message (trimmed), for the status bar
static void
first_line(const struct capture *c, char *buf, size_t len) {
    buf[0] = '\0';
    if (!c || !c->data) {
        return;
    }
    const char *s = c->data;
    while (*s == ' ' || *s == '\r' || *s == '\n') {
        ++s;
    }
    size_t i = 0;
    while (s[i] && s[i] != '\r' && s[i] != '\n' && i + 1 < len) {
        buf[i] = s[i];
        ++i;
    }
    buf[i] = '\0';
}

// ------------------------------------------------------------- selection

static void
sel_free(struct sel *sels, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        free(sels[i].remote);
    }
    free(sels);
}

static size_t
get_selection(struct sc_file_panel *p, struct sel **out) {
    *out = NULL;
    int count = ListView_GetSelectedCount(p->list);
    if (count <= 0) {
        return 0;
    }
    struct sel *sels = calloc(count, sizeof(*sels));
    if (!sels) {
        return 0;
    }

    size_t n = 0;
    int i = -1;
    while (n < (size_t) count
            && (i = ListView_GetNextItem(p->list, i, LVNI_SELECTED)) != -1) {
        LVITEMW item = {.mask = LVIF_PARAM, .iItem = i};
        if (!SendMessageW(p->list, LVM_GETITEMW, 0, (LPARAM) &item)) {
            continue;
        }
        size_t idx = (size_t) item.lParam;
        if (idx >= p->listing.count) {
            continue;
        }
        const struct sc_phone_entry *e = &p->listing.entries[idx];
        sels[n].remote = sc_phone_join(p->dir, e->name);
        if (!sels[n].remote) {
            continue;
        }
        sels[n].is_dir = e->is_dir;
        sels[n].size = e->size;
        sels[n].mtime = e->mtime;
        ++n;
    }
    *out = sels;
    return n;
}

// ------------------------------------------------------------- file list

static void
format_time(int64_t t, wchar_t *buf, size_t len) {
    buf[0] = L'\0';
    if (t < 0) {
        return;
    }
    ULARGE_INTEGER u;
    u.QuadPart = (ULONGLONG) t * 10000000ULL + 116444736000000000ULL;
    FILETIME ft = {u.LowPart, u.HighPart};
    FILETIME local;
    SYSTEMTIME st;
    if (FileTimeToLocalFileTime(&ft, &local)
            && FileTimeToSystemTime(&local, &st)) {
        _snwprintf(buf, len, L"%02u/%02u/%04u %02u:%02u", st.wDay, st.wMonth,
                   st.wYear, st.wHour, st.wMinute);
        buf[len - 1] = L'\0';
    }
}

static void
populate(struct sc_file_panel *p) {
    SendMessageW(p->list, WM_SETREDRAW, FALSE, 0);
    ListView_DeleteAllItems(p->list);

    sc_phone_listing_sort(&p->listing, p->sort_mode);

    for (size_t i = 0; i < p->listing.count; ++i) {
        const struct sc_phone_entry *e = &p->listing.entries[i];
        wchar_t *name = u8w(e->name);
        if (!name) {
            continue;
        }

        SHFILEINFOW sfi;
        memset(&sfi, 0, sizeof(sfi));
        SHGetFileInfoW(name, e->is_dir ? FILE_ATTRIBUTE_DIRECTORY
                                       : FILE_ATTRIBUTE_NORMAL,
                       &sfi, sizeof(sfi),
                       SHGFI_SYSICONINDEX | SHGFI_SMALLICON
                           | SHGFI_USEFILEATTRIBUTES);

        LVITEMW item;
        memset(&item, 0, sizeof(item));
        item.mask = LVIF_TEXT | LVIF_IMAGE | LVIF_PARAM;
        item.iItem = (int) i;
        item.pszText = name;
        item.iImage = sfi.iIcon;
        item.lParam = (LPARAM) i;
        int idx = (int) SendMessageW(p->list, LVM_INSERTITEMW, 0,
                                     (LPARAM) &item);
        free(name);
        if (idx < 0) {
            continue;
        }

        if (!e->is_dir) {
            char size[32];
            sc_phone_human_size(e->size, size, sizeof(size));
            wchar_t *wsize = u8w(size);
            if (wsize) {
                LVITEMW sub = {.iSubItem = 1, .pszText = wsize};
                SendMessageW(p->list, LVM_SETITEMTEXTW, idx, (LPARAM) &sub);
                free(wsize);
            }
        }

        wchar_t date[32];
        format_time(e->mtime, date, 32);
        LVITEMW sub = {.iSubItem = 2, .pszText = date};
        SendMessageW(p->list, LVM_SETITEMTEXTW, idx, (LPARAM) &sub);
    }

    SendMessageW(p->list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(p->list, NULL, TRUE);
}

static void
set_path_text(struct sc_file_panel *p, const char *path) {
    wchar_t *w = u8w(path);
    if (w) {
        SetWindowTextW(p->path_edit, w);
        free(w);
    }
}

static void
navigate(struct sc_file_panel *p, const char *path_in) {
    if (p->busy) {
        return;
    }
    char *path = sc_phone_normalize(path_in);
    char *cmd = path ? sc_phone_list_command(path) : NULL;
    if (!cmd) {
        free(path);
        return;
    }

    begin_busy(p, false, "Chargement de %s…", path);

    struct capture out = {0};
    struct capture err = {0};
    const char *const args[] = {"shell", cmd, NULL};
    int r = run_adb(p, args, &out, &err, NULL, NULL);
    free(cmd);

    struct sc_phone_listing listing;
    if (p->quit) {
        // closing
    } else if (r == -1) {
        set_status(p, "Chargement annulé.");
        set_path_text(p, p->dir);
    } else if (r != 0) {
        char msg[256];
        first_line(&err, msg, sizeof(msg));
        set_status(p, "Erreur : %s", *msg ? msg : "adb a échoué");
        set_path_text(p, p->dir);
    } else if (!sc_phone_parse_listing(out.data ? out.data : "", &listing)) {
        set_status(p, "Dossier inaccessible : %s", path);
        set_path_text(p, p->dir);
    } else {
        sc_phone_listing_destroy(&p->listing);
        p->listing = listing;
        free(p->dir);
        p->dir = path;
        path = NULL;
        set_path_text(p, p->dir);
        populate(p);
        set_status(p, "%u élément(s)", (unsigned) p->listing.count);
    }

    free(out.data);
    free(err.data);
    free(path);
    end_busy(p);
}

// ----------------------------------------------------------------- cache

static void
delete_tree(const wchar_t *path) {
    size_t len = wcslen(path);
    wchar_t *from = calloc(len + 2, sizeof(wchar_t));
    if (!from) {
        return;
    }
    memcpy(from, path, len * sizeof(wchar_t));
    SHFILEOPSTRUCTW op;
    memset(&op, 0, sizeof(op));
    op.wFunc = FO_DELETE;
    op.pFrom = from;
    op.fFlags = FOF_NO_UI;
    SHFileOperationW(&op);
    free(from);
}

static wchar_t *
local_path(struct sc_file_panel *p, const struct sel *e) {
    char key[17];
    sc_phone_cache_key(p->serial, e->remote, e->size, e->mtime, key);
    char *base = sc_phone_basename(e->remote);
    char *lname = base ? sc_phone_local_name(base) : NULL;
    free(base);
    wchar_t *wkey = u8w(key);
    wchar_t *wname = lname ? u8w(lname) : NULL;
    free(lname);

    wchar_t *out = NULL;
    if (wkey && wname) {
        size_t len = wcslen(p->cache_root) + wcslen(wkey) + wcslen(wname) + 3;
        out = malloc(len * sizeof(wchar_t));
        if (out) {
            _snwprintf(out, len, L"%ls\\%ls\\%ls", p->cache_root, wkey, wname);
            out[len - 1] = L'\0';
        }
    }
    free(wkey);
    free(wname);
    return out;
}

static wchar_t *
marker_path(const wchar_t *local) {
    size_t len = wcslen(local) + 10;
    wchar_t *m = malloc(len * sizeof(wchar_t));
    if (m) {
        _snwprintf(m, len, L"%ls.complet", local);
        m[len - 1] = L'\0';
    }
    return m;
}

static bool
is_ready(const struct sel *e, const wchar_t *local) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(local, GetFileExInfoStandard, &d)) {
        return false;
    }
    bool is_dir = d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
    if (e->is_dir) {
        if (!is_dir) {
            return false;
        }
        wchar_t *marker = marker_path(local);
        bool ok = marker && GetFileAttributesW(marker) != INVALID_FILE_ATTRIBUTES;
        free(marker);
        return ok;
    }
    ULARGE_INTEGER size = {.LowPart = d.nFileSizeLow,
                           .HighPart = d.nFileSizeHigh};
    return !is_dir && (int64_t) size.QuadPart == e->size;
}

static int64_t
local_size(const wchar_t *path) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &d)) {
        return 0;
    }
    ULARGE_INTEGER size = {.LowPart = d.nFileSizeLow,
                           .HighPart = d.nFileSizeHigh};
    return (int64_t) size.QuadPart;
}

struct pull_progress {
    const wchar_t *local;
    int64_t base;
    int64_t total;
};

static void
pull_tick(struct sc_file_panel *p, void *userdata) {
    struct pull_progress *pp = userdata;
    if (pp->total <= 0) {
        return;
    }
    int64_t cur = pp->base + local_size(pp->local);
    int pos = (int) (1000 * cur / pp->total);
    if (pos > 999) {
        pos = 999;
    }
    SendMessageW(p->progress, PBM_SETPOS, pos, 0);
}

// Make sure all the items are in the local cache. On success, locals[i]
// contains the local path of sels[i] (to be freed).
static bool
fetch(struct sc_file_panel *p, const struct sel *sels, size_t count,
      wchar_t **locals) {
    memset(locals, 0, count * sizeof(*locals));
    bool all_ready = true;
    bool has_dir = false;
    int64_t total = 0;

    for (size_t i = 0; i < count; ++i) {
        locals[i] = local_path(p, &sels[i]);
        if (!locals[i]) {
            return false;
        }
        if (!is_ready(&sels[i], locals[i])) {
            all_ready = false;
            has_dir |= sels[i].is_dir;
            total += sels[i].size;
        }
    }
    if (all_ready) {
        return true;
    }

    begin_busy(p, true, "Récupération depuis le téléphone…");
    if (has_dir) {
        total = 0;
        set_marquee(p, true);
    }

    bool ok = true;
    char error[512] = "";
    int64_t base = 0;
    unsigned todo = 0;
    unsigned done = 0;
    for (size_t i = 0; i < count; ++i) {
        todo += !is_ready(&sels[i], locals[i]);
    }

    for (size_t i = 0; i < count && ok; ++i) {
        const struct sel *e = &sels[i];
        const wchar_t *local = locals[i];
        if (is_ready(e, local)) {
            continue;
        }
        ++done;

        char *base_name = sc_phone_basename(e->remote);
        char size[32] = "";
        if (!e->is_dir) {
            sc_phone_human_size(e->size, size, sizeof(size));
        }
        set_status(p, "Récupération de « %s »%s%s%s… (%u/%u)",
                   base_name ? base_name : "?", e->is_dir ? "" : " (", size,
                   e->is_dir ? "" : ")", done, todo);
        free(base_name);

        // clean up a previous partial attempt, then create the directory
        delete_tree(local);
        wchar_t *marker = marker_path(local);
        if (marker) {
            DeleteFileW(marker);
        }
        wchar_t *dest_dir = _wcsdup(local);
        wchar_t *slash = dest_dir ? wcsrchr(dest_dir, L'\\') : NULL;
        if (!slash) {
            free(dest_dir);
            free(marker);
            ok = false;
            snprintf(error, sizeof(error), "chemin local invalide");
            break;
        }
        *slash = L'\0';
        SHCreateDirectoryExW(NULL, dest_dir, NULL);

        char *remote_arg = e->remote;
        char *local_arg = w8(e->is_dir ? dest_dir : local);
        free(dest_dir);
        if (!local_arg) {
            free(marker);
            ok = false;
            break;
        }

        struct capture err = {0};
        const char *const args[] = {"pull", "-a", remote_arg, local_arg, NULL};
        struct pull_progress pp = {local, base, total};
        int r = run_adb(p, args, NULL, &err, pull_tick, &pp);
        free(local_arg);

        if (r != 0) {
            ok = false;
            if (r != -1) {
                first_line(&err, error, sizeof(error));
                if (!*error) {
                    snprintf(error, sizeof(error), "échec de adb pull");
                }
            }
        } else if (e->is_dir) {
            if (GetFileAttributesW(local) == INVALID_FILE_ATTRIBUTES) {
                ok = false;
                snprintf(error, sizeof(error),
                         "le dossier n'a pas pu être créé (nom invalide ?)");
            } else if (marker) {
                HANDLE h = CreateFileW(marker, GENERIC_WRITE, 0, NULL,
                                       CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                                       NULL);
                if (h != INVALID_HANDLE_VALUE) {
                    CloseHandle(h);
                }
            }
        } else if (!is_ready(e, local)) {
            ok = false;
            snprintf(error, sizeof(error), "fichier incomplet");
        }
        free(marker);
        free(err.data);

        if (!e->is_dir) {
            base += e->size;
        }
    }

    bool quit = p->quit;
    bool cancelled = p->cancelled;
    end_busy(p);

    if (!ok && !quit) {
        if (cancelled || !*error) {
            set_status(p, "Récupération annulée.");
        } else {
            set_status(p, "Erreur : %s", error);
            wchar_t *msg = u8w(error);
            if (msg) {
                MessageBoxW(p->hwnd, msg, L"Téléphone → PC",
                            MB_OK | MB_ICONWARNING);
                free(msg);
            }
        }
    }
    return ok;
}

static void
free_locals(wchar_t **locals, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        free(locals[i]);
    }
    free(locals);
}

// ------------------------------------------------ drag & drop: phone → PC

struct data_object {
    IDataObject iface;
    LONG refs;
    HGLOBAL hdrop;
};

static HRESULT STDMETHODCALLTYPE
do_query_interface(IDataObject *This, REFIID riid, void **ppv) {
    if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_IDataObject)) {
        *ppv = This;
        IDataObject_AddRef(This);
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE
do_add_ref(IDataObject *This) {
    struct data_object *d = (struct data_object *) This;
    return InterlockedIncrement(&d->refs);
}

static ULONG STDMETHODCALLTYPE
do_release(IDataObject *This) {
    struct data_object *d = (struct data_object *) This;
    LONG refs = InterlockedDecrement(&d->refs);
    if (!refs) {
        GlobalFree(d->hdrop);
        free(d);
    }
    return refs;
}

static bool
is_hdrop_format(const FORMATETC *f) {
    return f->cfFormat == CF_HDROP && (f->tymed & TYMED_HGLOBAL)
        && f->dwAspect == DVASPECT_CONTENT;
}

static HRESULT STDMETHODCALLTYPE
do_get_data(IDataObject *This, FORMATETC *fmt, STGMEDIUM *medium) {
    struct data_object *d = (struct data_object *) This;
    if (!is_hdrop_format(fmt)) {
        return DV_E_FORMATETC;
    }
    SIZE_T size = GlobalSize(d->hdrop);
    HGLOBAL copy = GlobalAlloc(GMEM_MOVEABLE, size);
    if (!copy) {
        return E_OUTOFMEMORY;
    }
    void *src = GlobalLock(d->hdrop);
    void *dst = GlobalLock(copy);
    if (!src || !dst) {
        if (src) {
            GlobalUnlock(d->hdrop);
        }
        if (dst) {
            GlobalUnlock(copy);
        }
        GlobalFree(copy);
        return E_OUTOFMEMORY;
    }
    memcpy(dst, src, size);
    GlobalUnlock(copy);
    GlobalUnlock(d->hdrop);

    medium->tymed = TYMED_HGLOBAL;
    medium->hGlobal = copy;
    medium->pUnkForRelease = NULL;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE
do_get_data_here(IDataObject *This, FORMATETC *fmt, STGMEDIUM *medium) {
    (void) This;
    (void) fmt;
    (void) medium;
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE
do_query_get_data(IDataObject *This, FORMATETC *fmt) {
    (void) This;
    return is_hdrop_format(fmt) ? S_OK : DV_E_FORMATETC;
}

static HRESULT STDMETHODCALLTYPE
do_get_canonical(IDataObject *This, FORMATETC *in, FORMATETC *out) {
    (void) This;
    (void) in;
    out->ptd = NULL;
    return DATA_S_SAMEFORMATETC;
}

static HRESULT STDMETHODCALLTYPE
do_set_data(IDataObject *This, FORMATETC *fmt, STGMEDIUM *medium,
            WINBOOL release) {
    (void) This;
    (void) fmt;
    (void) medium;
    (void) release;
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE
do_enum_format(IDataObject *This, DWORD direction, IEnumFORMATETC **out) {
    (void) This;
    if (direction != DATADIR_GET) {
        return E_NOTIMPL;
    }
    FORMATETC fmt = {CF_HDROP, NULL, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    return SHCreateStdEnumFmtEtc(1, &fmt, out);
}

static HRESULT STDMETHODCALLTYPE
do_advise(IDataObject *This, FORMATETC *fmt, DWORD flags, IAdviseSink *sink,
          DWORD *connection) {
    (void) This;
    (void) fmt;
    (void) flags;
    (void) sink;
    (void) connection;
    return OLE_E_ADVISENOTSUPPORTED;
}

static HRESULT STDMETHODCALLTYPE
do_unadvise(IDataObject *This, DWORD connection) {
    (void) This;
    (void) connection;
    return OLE_E_ADVISENOTSUPPORTED;
}

static HRESULT STDMETHODCALLTYPE
do_enum_advise(IDataObject *This, IEnumSTATDATA **out) {
    (void) This;
    (void) out;
    return OLE_E_ADVISENOTSUPPORTED;
}

static IDataObjectVtbl DATA_OBJECT_VTBL = {
    .QueryInterface = do_query_interface,
    .AddRef = do_add_ref,
    .Release = do_release,
    .GetData = do_get_data,
    .GetDataHere = do_get_data_here,
    .QueryGetData = do_query_get_data,
    .GetCanonicalFormatEtc = do_get_canonical,
    .SetData = do_set_data,
    .EnumFormatEtc = do_enum_format,
    .DAdvise = do_advise,
    .DUnadvise = do_unadvise,
    .EnumDAdvise = do_enum_advise,
};

// Create a data object providing a list of local files as CF_HDROP
static IDataObject *
data_object_create(wchar_t *const *paths, size_t count) {
    size_t chars = 1; // final double '\0'
    for (size_t i = 0; i < count; ++i) {
        chars += wcslen(paths[i]) + 1;
    }
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT,
                            sizeof(DROPFILES) + chars * sizeof(wchar_t));
    if (!h) {
        return NULL;
    }
    DROPFILES *df = GlobalLock(h);
    if (!df) {
        GlobalFree(h);
        return NULL;
    }
    df->pFiles = sizeof(DROPFILES);
    df->fWide = TRUE;
    wchar_t *dst = (wchar_t *) ((char *) df + sizeof(DROPFILES));
    for (size_t i = 0; i < count; ++i) {
        size_t len = wcslen(paths[i]) + 1;
        memcpy(dst, paths[i], len * sizeof(wchar_t));
        dst += len;
    }
    *dst = L'\0';
    GlobalUnlock(h);

    struct data_object *d = calloc(1, sizeof(*d));
    if (!d) {
        GlobalFree(h);
        return NULL;
    }
    d->iface.lpVtbl = &DATA_OBJECT_VTBL;
    d->refs = 1;
    d->hdrop = h;
    return &d->iface;
}

static HRESULT STDMETHODCALLTYPE
ds_query_interface(IDropSource *This, REFIID riid, void **ppv) {
    if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_IDropSource)) {
        *ppv = This;
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE
ds_add_ref(IDropSource *This) {
    (void) This;
    return 1; // static object
}

static ULONG STDMETHODCALLTYPE
ds_release(IDropSource *This) {
    (void) This;
    return 1;
}

// The scrcpy window itself pushes dropped files to the device: cancel the drag
// instead of sending the files back where they come from
static HWND drag_forbidden_window;

static HRESULT STDMETHODCALLTYPE
ds_query_continue(IDropSource *This, WINBOOL escape, DWORD key_state) {
    (void) This;
    if (escape) {
        return DRAGDROP_S_CANCEL;
    }
    if (!(key_state & MK_LBUTTON)) {
        POINT pt;
        if (GetCursorPos(&pt)) {
            HWND w = WindowFromPoint(pt);
            if (w && drag_forbidden_window
                    && GetAncestor(w, GA_ROOT) == drag_forbidden_window) {
                return DRAGDROP_S_CANCEL;
            }
        }
        return DRAGDROP_S_DROP;
    }
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE
ds_give_feedback(IDropSource *This, DWORD effect) {
    (void) This;
    (void) effect;
    return DRAGDROP_S_USEDEFAULTCURSORS;
}

static IDropSourceVtbl DROP_SOURCE_VTBL = {
    .QueryInterface = ds_query_interface,
    .AddRef = ds_add_ref,
    .Release = ds_release,
    .QueryContinueDrag = ds_query_continue,
    .GiveFeedback = ds_give_feedback,
};

static IDropSource DROP_SOURCE = {.lpVtbl = &DROP_SOURCE_VTBL};

static void
start_drag(struct sc_file_panel *p) {
    if (p->busy) {
        return;
    }

    struct sel *sels;
    size_t count = get_selection(p, &sels);
    if (!count) {
        sel_free(sels, count);
        return;
    }

    wchar_t **locals = calloc(count, sizeof(*locals));
    bool ok = locals && fetch(p, sels, count, locals);
    sel_free(sels, count);
    if (!ok || p->quit) {
        free_locals(locals, count);
        return;
    }

    // If the button was released while the files were being copied, the user
    // just has to retry the gesture (the files are now cached)
    int vk = GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON;
    if (!(GetAsyncKeyState(vk) & 0x8000)) {
        set_status(p, "Prêt : faites de nouveau glisser vers le PC "
                      "(c'est instantané maintenant).");
        free_locals(locals, count);
        return;
    }

    IDataObject *data = data_object_create(locals, count);
    free_locals(locals, count);
    if (!data) {
        set_status(p, "Erreur : mémoire insuffisante");
        return;
    }

    drag_forbidden_window = p->owner;
    DWORD effect = DROPEFFECT_NONE;
    HRESULT hr = DoDragDrop(data, &DROP_SOURCE, DROPEFFECT_COPY, &effect);
    IDataObject_Release(data);

    if (hr == DRAGDROP_S_DROP && effect != DROPEFFECT_NONE) {
        set_status(p, "%u élément(s) copié(s) vers le PC.", (unsigned) count);
    } else if (FAILED(hr)) {
        LOGW("DoDragDrop() failed: 0x%08lx", (unsigned long) hr);
    }
}

// --------------------------------------------- double-click, context menu

static void
open_on_pc(struct sc_file_panel *p, const struct sel *e) {
    wchar_t *local;
    if (fetch(p, e, 1, &local) && !p->quit) {
        ShellExecuteW(p->hwnd, L"open", local, NULL, NULL, SW_SHOWNORMAL);
    }
    free(local);
}

static void
copy_text_to_clipboard(HWND hwnd, const char *utf8) {
    wchar_t *w = u8w(utf8);
    if (!w) {
        return;
    }
    size_t size = (wcslen(w) + 1) * sizeof(wchar_t);
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, size);
    void *dst = g ? GlobalLock(g) : NULL;
    if (dst) {
        memcpy(dst, w, size);
        GlobalUnlock(g);
        if (OpenClipboard(hwnd)) {
            EmptyClipboard();
            if (!SetClipboardData(CF_UNICODETEXT, g)) {
                GlobalFree(g);
            }
            CloseClipboard();
        } else {
            GlobalFree(g);
        }
    } else if (g) {
        GlobalFree(g);
    }
    free(w);
}

static void
save_to(struct sc_file_panel *p, const struct sel *sels, size_t count) {
    wchar_t folder[MAX_PATH] = L"";
    BROWSEINFOW bi;
    memset(&bi, 0, sizeof(bi));
    bi.hwndOwner = p->hwnd;
    bi.pszDisplayName = folder;
    bi.lpszTitle = L"Enregistrer dans…";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (!pidl) {
        return;
    }
    BOOL got = SHGetPathFromIDListW(pidl, folder);
    CoTaskMemFree(pidl);
    if (!got) {
        return;
    }

    wchar_t **locals = calloc(count, sizeof(*locals));
    if (!locals) {
        return;
    }
    if (fetch(p, sels, count, locals) && !p->quit) {
        size_t chars = 1;
        for (size_t i = 0; i < count; ++i) {
            chars += wcslen(locals[i]) + 1;
        }
        wchar_t *from = calloc(chars, sizeof(wchar_t));
        wchar_t *to = calloc(wcslen(folder) + 2, sizeof(wchar_t));
        if (from && to) {
            wchar_t *w = from;
            for (size_t i = 0; i < count; ++i) {
                size_t len = wcslen(locals[i]) + 1;
                memcpy(w, locals[i], len * sizeof(wchar_t));
                w += len;
            }
            wcscpy(to, folder);

            SHFILEOPSTRUCTW op;
            memset(&op, 0, sizeof(op));
            op.hwnd = p->hwnd;
            op.wFunc = FO_COPY;
            op.pFrom = from;
            op.pTo = to;
            op.fFlags = FOF_NOCONFIRMMKDIR | FOF_RENAMEONCOLLISION;
            if (!SHFileOperationW(&op) && !op.fAnyOperationsAborted) {
                char *dest = w8(folder);
                set_status(p, "%u élément(s) enregistré(s) dans %s",
                           (unsigned) count, dest ? dest : "");
                free(dest);
            }
        }
        free(from);
        free(to);
    }
    free_locals(locals, count);
}

enum {
    CMD_SAVE = 1,
    CMD_OPEN,
    CMD_COPY_PATH,
};

static void
context_menu(struct sc_file_panel *p) {
    if (p->busy) {
        return;
    }
    struct sel *sels;
    size_t count = get_selection(p, &sels);
    if (!count) {
        sel_free(sels, count);
        return;
    }

    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, CMD_SAVE, L"Enregistrer sur le PC…");
    if (count == 1 && !sels[0].is_dir) {
        AppendMenuW(menu, MF_STRING, CMD_OPEN, L"Ouvrir sur le PC");
    }
    AppendMenuW(menu, MF_STRING, CMD_COPY_PATH, L"Copier le chemin");

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(p->hwnd);
    int cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x,
                               pt.y, p->hwnd, NULL);
    DestroyMenu(menu);

    switch (cmd) {
        case CMD_SAVE:
            save_to(p, sels, count);
            break;
        case CMD_OPEN:
            open_on_pc(p, &sels[0]);
            break;
        case CMD_COPY_PATH: {
            size_t len = 1;
            for (size_t i = 0; i < count; ++i) {
                len += strlen(sels[i].remote) + 2;
            }
            char *text = calloc(len, 1);
            if (text) {
                for (size_t i = 0; i < count; ++i) {
                    if (i) {
                        strcat(text, "\r\n");
                    }
                    strcat(text, sels[i].remote);
                }
                copy_text_to_clipboard(p->hwnd, text);
                free(text);
            }
            break;
        }
    }
    sel_free(sels, count);
}

static void
open_item(struct sc_file_panel *p, int index) {
    if (p->busy || index < 0) {
        return;
    }
    LVITEMW item = {.mask = LVIF_PARAM, .iItem = index};
    if (!SendMessageW(p->list, LVM_GETITEMW, 0, (LPARAM) &item)
            || (size_t) item.lParam >= p->listing.count) {
        return;
    }
    const struct sc_phone_entry *e = &p->listing.entries[item.lParam];
    char *remote = sc_phone_join(p->dir, e->name);
    if (!remote) {
        return;
    }
    if (e->is_dir) {
        navigate(p, remote);
    } else {
        struct sel sel = {
            .remote = remote,
            .is_dir = false,
            .size = e->size,
            .mtime = e->mtime,
        };
        open_on_pc(p, &sel);
    }
    free(remote);
}

// ------------------------------------------------ drag & drop: PC → phone

static void
request_scan_file(struct sc_file_panel *p, const char *path) {
    struct sc_control_msg msg;
    msg.type = SC_CONTROL_MSG_TYPE_SCAN_FILE;
    msg.scan_file.path = strdup(path);
    if (!msg.scan_file.path) {
        LOG_OOM();
        return;
    }
    if (!sc_controller_push_msg(p->controller, &msg)) {
        LOGW("Could not request 'scan file'");
        free(msg.scan_file.path);
    }
}

static bool
is_in_cache(const struct sc_file_panel *p, const wchar_t *path) {
    size_t len = wcslen(p->cache_root);
    return !_wcsnicmp(path, p->cache_root, len);
}

static void
handle_drop(struct sc_file_panel *p, HDROP drop) {
    UINT total = DragQueryFileW(drop, 0xFFFFFFFF, NULL, 0);
    char **paths = calloc(total ? total : 1, sizeof(*paths));
    size_t count = 0;
    for (UINT i = 0; paths && i < total; ++i) {
        wchar_t w[MAX_PATH * 4];
        if (!DragQueryFileW(drop, i, w, ARRAYSIZE(w))) {
            continue;
        }
        // never send back to the phone the files we got from it
        if (is_in_cache(p, w)) {
            continue;
        }
        char *u = w8(w);
        if (u) {
            paths[count++] = u;
        }
    }
    DragFinish(drop);

    if (count && !p->busy) {
        // With a trailing '/', "adb push" copies *into* the directory
        char *target = sc_phone_join(p->dir, "");
        begin_busy(p, true, "Envoi de %u élément(s) vers %s…", (unsigned) count,
                   target ? target : "?");

        bool ok = target != NULL;
        char error[512] = "";
        for (size_t i = 0; i < count && ok; ++i) {
            struct capture err = {0};
            const char *const args[] = {"push", paths[i], target, NULL};
            int r = run_adb(p, args, NULL, &err, NULL, NULL);
            if (r != 0) {
                ok = false;
                if (r != -1) {
                    first_line(&err, error, sizeof(error));
                    if (!*error) {
                        snprintf(error, sizeof(error), "échec de adb push");
                    }
                }
            }
            free(err.data);
        }

        bool quit = p->quit;
        end_busy(p);
        if (!quit) {
            if (ok) {
                request_scan_file(p, target);
                set_status(p, "%u élément(s) envoyé(s) vers %s",
                           (unsigned) count, target);
                char *dir = strdup(p->dir);
                if (dir) {
                    navigate(p, dir);
                    free(dir);
                }
            } else if (*error) {
                set_status(p, "Erreur : %s", error);
            } else {
                set_status(p, "Envoi annulé.");
            }
        }
        free(target);
    }

    for (size_t i = 0; i < count; ++i) {
        free(paths[i]);
    }
    free(paths);
}

// ------------------------------------------------------------ subclassing

static LRESULT CALLBACK
edit_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id,
          DWORD_PTR ref) {
    struct sc_file_panel *p = (struct sc_file_panel *) ref;
    switch (msg) {
        case WM_KEYDOWN:
            if (wp == VK_RETURN) {
                PostMessageW(p->hwnd, WM_APP_GOTO, 0, 0);
                return 0;
            }
            break;
        case WM_CHAR:
            if (wp == VK_RETURN) {
                return 0; // no beep
            }
            break;
        case WM_NCDESTROY:
            RemoveWindowSubclass(hwnd, edit_proc, id);
            break;
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

static LRESULT CALLBACK
list_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id,
          DWORD_PTR ref) {
    struct sc_file_panel *p = (struct sc_file_panel *) ref;
    switch (msg) {
        case WM_KEYDOWN:
            if (wp == VK_RETURN || wp == VK_BACK || wp == VK_F5) {
                PostMessageW(p->hwnd, WM_APP_KEY, wp, 0);
                return 0;
            }
            break;
        case WM_DROPFILES:
            handle_drop(p, (HDROP) wp);
            return 0;
        case WM_NCDESTROY:
            RemoveWindowSubclass(hwnd, list_proc, id);
            break;
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

// ------------------------------------------------------ docking & visibility

static void
dock(struct sc_file_panel *p, const RECT *owner) {
    HMONITOR mon = MonitorFromWindow(p->owner, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = {.cbSize = sizeof(mi)};
    GetMonitorInfoW(mon, &mi);

    int w = p->width;
    int x = owner->right;
    if (x + w > mi.rcWork.right) {
        x = mi.rcWork.right - w; // no room on the right: overlap the window
    }
    int y = owner->top;
    int h = owner->bottom - owner->top;
    SetWindowPos(p->hwnd, NULL, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
}

static void
sync_visibility(struct sc_file_panel *p) {
    if (!IsWindow(p->owner)) {
        return;
    }
    RECT r;
    GetWindowRect(p->owner, &r);

    bool owner_visible = IsWindowVisible(p->owner) && !IsIconic(p->owner);

    // fullscreen: the panel would hide the video
    HMONITOR mon = MonitorFromWindow(p->owner, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = {.cbSize = sizeof(mi)};
    bool fullscreen = GetMonitorInfoW(mon, &mi)
                   && r.left <= mi.rcMonitor.left && r.top <= mi.rcMonitor.top
                   && r.right >= mi.rcMonitor.right
                   && r.bottom >= mi.rcMonitor.bottom;

    bool should_show = p->wanted && owner_visible && !fullscreen;
    bool shown = IsWindowVisible(p->hwnd);

    if (should_show && !shown) {
        if (p->docked) {
            dock(p, &r);
        }
        ShowWindow(p->hwnd, SW_SHOWNOACTIVATE);
        if (!p->loaded) {
            p->loaded = true;
            PostMessageW(p->hwnd, WM_APP_FIRSTLOAD, 0, 0);
        }
    } else if (!should_show && shown) {
        ShowWindow(p->hwnd, SW_HIDE);
    } else if (should_show && p->docked && !EqualRect(&r, &p->last_owner)) {
        dock(p, &r);
    }
    p->last_owner = r;
}

// ---------------------------------------------------------- window creation

static HWND
create_child(struct sc_file_panel *p, const wchar_t *cls, const wchar_t *text,
             DWORD style, DWORD ex_style, int id) {
    HWND h = CreateWindowExW(ex_style, cls, text, WS_CHILD | WS_VISIBLE | style,
                             0, 0, 10, 10, p->hwnd, (HMENU) (INT_PTR) id,
                             GetModuleHandleW(NULL), NULL);
    if (h && p->font) {
        SendMessageW(h, WM_SETFONT, (WPARAM) p->font, TRUE);
    }
    return h;
}

static bool
create_controls(struct sc_file_panel *p) {
    NONCLIENTMETRICSW ncm;
    memset(&ncm, 0, sizeof(ncm));
    ncm.cbSize = sizeof(ncm);
    if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0)) {
        p->font = CreateFontIndirectW(&ncm.lfMessageFont);
    }

    p->up_btn = create_child(p, L"BUTTON", L"\u2191",
                             BS_PUSHBUTTON | WS_TABSTOP, 0, IDC_UP);
    p->path_edit = create_child(p, L"EDIT", L"/sdcard",
                                ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE,
                                IDC_PATH);
    p->refresh_btn = create_child(p, L"BUTTON", L"Actualiser",
                                  BS_PUSHBUTTON | WS_TABSTOP, 0, IDC_REFRESH);
    p->places = create_child(p, L"COMBOBOX", L"",
                             CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 0,
                             IDC_PLACES);
    p->sort = create_child(p, L"COMBOBOX", L"",
                           CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 0,
                           IDC_SORT);
    p->list = create_child(p, WC_LISTVIEWW, L"",
                           LVS_REPORT | LVS_SHOWSELALWAYS | LVS_SHAREIMAGELISTS
                               | WS_TABSTOP,
                           WS_EX_CLIENTEDGE, IDC_LIST);
    p->status = create_child(p, L"STATIC", L"", SS_LEFT | SS_NOPREFIX, 0,
                             IDC_STATUS);
    p->progress = create_child(p, PROGRESS_CLASSW, L"", PBS_SMOOTH, 0,
                               IDC_PROGRESS);
    p->cancel_btn = create_child(p, L"BUTTON", L"Annuler",
                                 BS_PUSHBUTTON | WS_TABSTOP, 0, IDC_CANCEL);

    if (!p->up_btn || !p->path_edit || !p->refresh_btn || !p->places
            || !p->sort || !p->list || !p->status || !p->progress
            || !p->cancel_btn) {
        return false;
    }
    ShowWindow(p->progress, SW_HIDE);
    ShowWindow(p->cancel_btn, SW_HIDE);

    SendMessageW(p->places, CB_ADDSTRING, 0, (LPARAM) L"Accès rapide…");
    for (size_t i = 0; i < SC_PHONE_PLACES_COUNT; ++i) {
        wchar_t *label = u8w(SC_PHONE_PLACES[i].label);
        if (label) {
            SendMessageW(p->places, CB_ADDSTRING, 0, (LPARAM) label);
            free(label);
        }
    }
    SendMessageW(p->places, CB_SETCURSEL, 0, 0);

    SendMessageW(p->sort, CB_ADDSTRING, 0, (LPARAM) L"Tri : nom");
    SendMessageW(p->sort, CB_ADDSTRING, 0, (LPARAM) L"Tri : plus récents");
    SendMessageW(p->sort, CB_ADDSTRING, 0, (LPARAM) L"Tri : taille");
    SendMessageW(p->sort, CB_SETCURSEL, 0, 0);

    // list view
    SendMessageW(p->list, LVM_SETEXTENDEDLISTVIEWSTYLE, 0,
                 LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
    SHFILEINFOW sfi;
    memset(&sfi, 0, sizeof(sfi));
    HIMAGELIST images = (HIMAGELIST) SHGetFileInfoW(
        L"folder", FILE_ATTRIBUTE_DIRECTORY, &sfi, sizeof(sfi),
        SHGFI_SYSICONINDEX | SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES);
    if (images) {
        SendMessageW(p->list, LVM_SETIMAGELIST, LVSIL_SMALL, (LPARAM) images);
    }

    static const wchar_t *const titles[] = {L"Nom", L"Taille", L"Modifié"};
    for (int i = 0; i < 3; ++i) {
        LVCOLUMNW col;
        memset(&col, 0, sizeof(col));
        col.mask = LVCF_TEXT | LVCF_FMT | LVCF_WIDTH;
        col.fmt = i == 1 ? LVCFMT_RIGHT : LVCFMT_LEFT;
        col.cx = 100;
        col.pszText = (wchar_t *) titles[i];
        SendMessageW(p->list, LVM_INSERTCOLUMNW, i, (LPARAM) &col);
    }

    SetWindowSubclass(p->path_edit, edit_proc, 1, (DWORD_PTR) p);
    SetWindowSubclass(p->list, list_proc, 1, (DWORD_PTR) p);
    DragAcceptFiles(p->list, TRUE);
    DragAcceptFiles(p->hwnd, TRUE);
    return true;
}

static LRESULT
on_notify(struct sc_file_panel *p, NMHDR *nm) {
    if (nm->idFrom != IDC_LIST) {
        return 0;
    }
    switch (nm->code) {
        case NM_DBLCLK:
            open_item(p, ((NMITEMACTIVATE *) nm)->iItem);
            break;
        case NM_RCLICK:
            context_menu(p);
            break;
        case LVN_BEGINDRAG:
            start_drag(p);
            break;
    }
    return 0;
}

static void
go_to_parent(struct sc_file_panel *p) {
    char *parent = sc_phone_parent(p->dir);
    if (parent) {
        navigate(p, parent);
        free(parent);
    }
}

static LRESULT CALLBACK
panel_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    struct sc_file_panel *p;
    if (msg == WM_NCCREATE) {
        p = ((CREATESTRUCTW *) lp)->lpCreateParams;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR) p);
        p->hwnd = hwnd;
    } else {
        p = (struct sc_file_panel *) GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    }
    if (!p) {
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    switch (msg) {
        case WM_CREATE:
            return create_controls(p) ? 0 : -1;
        case WM_SIZE:
            if (wp != SIZE_MINIMIZED && p->list) {
                layout(p);
            }
            return 0;
        case WM_GETMINMAXINFO: {
            MINMAXINFO *mmi = (MINMAXINFO *) lp;
            mmi->ptMinTrackSize.x = scale(p, 260);
            mmi->ptMinTrackSize.y = scale(p, 300);
            return 0;
        }
        case WM_EXITSIZEMOVE: {
            // the user moved or resized the panel: stop following scrcpy
            RECT r;
            GetWindowRect(hwnd, &r);
            p->width = r.right - r.left;
            p->docked = false;
            return 0;
        }
        case WM_COMMAND: {
            int id = LOWORD(wp);
            int code = HIWORD(wp);
            if (id == IDC_CANCEL) {
                p->cancelled = true;
            } else if (id == IDC_UP && !p->busy) {
                go_to_parent(p);
            } else if (id == IDC_REFRESH && !p->busy) {
                char *dir = strdup(p->dir);
                if (dir) {
                    navigate(p, dir);
                    free(dir);
                }
            } else if (id == IDC_PLACES && code == CBN_SELCHANGE) {
                int i = (int) SendMessageW(p->places, CB_GETCURSEL, 0, 0);
                SendMessageW(p->places, CB_SETCURSEL, 0, 0);
                if (i >= 1 && (size_t) i <= SC_PHONE_PLACES_COUNT) {
                    navigate(p, SC_PHONE_PLACES[i - 1].path);
                }
            } else if (id == IDC_SORT && code == CBN_SELCHANGE && !p->busy) {
                p->sort_mode = (enum sc_phone_sort)
                    SendMessageW(p->sort, CB_GETCURSEL, 0, 0);
                populate(p);
            }
            return 0;
        }
        case WM_NOTIFY:
            return on_notify(p, (NMHDR *) lp);
        case WM_APP_GOTO:
            if (!p->busy) {
                wchar_t text[2048];
                GetWindowTextW(p->path_edit, text, ARRAYSIZE(text));
                char *path = w8(text);
                if (path) {
                    navigate(p, *path ? path : "/");
                    free(path);
                }
            }
            return 0;
        case WM_APP_KEY:
            if (p->busy) {
                return 0;
            }
            if (wp == VK_BACK) {
                go_to_parent(p);
            } else if (wp == VK_F5) {
                char *dir = strdup(p->dir);
                if (dir) {
                    navigate(p, dir);
                    free(dir);
                }
            } else if (wp == VK_RETURN) {
                open_item(p, ListView_GetNextItem(p->list, -1, LVNI_SELECTED));
            }
            return 0;
        case WM_DROPFILES:
            handle_drop(p, (HDROP) wp);
            return 0;
        case WM_APP_FIRSTLOAD:
            navigate(p, p->dir);
            return 0;
        case WM_APP_TOGGLE:
            p->wanted = !p->wanted;
            if (p->wanted) {
                p->docked = true; // dock again when shown
            }
            sync_visibility(p);
            return 0;
        case WM_TIMER:
            if (wp == TIMER_DOCK) {
                sync_visibility(p);
            }
            return 0;
        case WM_CLOSE:
            // the close button hides the panel (MOD+E shows it again)
            p->wanted = false;
            sync_visibility(p);
            return 0;
        case WM_APP_STOP:
            p->quit = true;
            if (!p->busy) {
                DestroyWindow(hwnd);
            }
            return 0;
        case WM_DESTROY:
            KillTimer(hwnd, TIMER_DOCK);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static int
run_panel(void *data) {
    struct sc_file_panel *p = data;

    HRESULT hr = OleInitialize(NULL);
    bool ole = SUCCEEDED(hr);
    if (!ole) {
        LOGW("OleInitialize() failed: 0x%08lx", (unsigned long) hr);
    }

    INITCOMMONCONTROLSEX icc = {
        .dwSize = sizeof(icc),
        .dwICC = ICC_LISTVIEW_CLASSES | ICC_PROGRESS_CLASS
               | ICC_STANDARD_CLASSES,
    };
    InitCommonControlsEx(&icc);

    HDC dc = GetDC(NULL);
    p->dpi = dc ? GetDeviceCaps(dc, LOGPIXELSX) : 96;
    if (dc) {
        ReleaseDC(NULL, dc);
    }
    p->width = scale(p, 340);

    wchar_t tmp[MAX_PATH + 1];
    DWORD n = GetTempPathW(MAX_PATH, tmp);
    if (n && n < MAX_PATH) {
        size_t len = wcslen(tmp) + 32;
        p->cache_root = malloc(len * sizeof(wchar_t));
        if (p->cache_root) {
            _snwprintf(p->cache_root, len, L"%lsscrcpy-drag-%lu", tmp,
                       (unsigned long) GetCurrentProcessId());
            p->cache_root[len - 1] = L'\0';
        }
    }
    if (!p->cache_root) {
        goto end;
    }
    // leftovers of a previous run that did not terminate properly
    delete_tree(p->cache_root);

    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = panel_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursorW(NULL, MAKEINTRESOURCEW(32512));
    wc.hbrBackground = (HBRUSH) (COLOR_BTNFACE + 1);
    wc.lpszClassName = PANEL_CLASS;
    RegisterClassExW(&wc);

    p->dir = strdup("/sdcard");
    p->wanted = true;
    p->docked = true;

    HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, PANEL_CLASS,
                                L"Fichiers du téléphone",
                                WS_POPUP | WS_CAPTION | WS_SYSMENU
                                    | WS_THICKFRAME | WS_CLIPCHILDREN,
                                CW_USEDEFAULT, CW_USEDEFAULT, p->width,
                                scale(p, 600), NULL, NULL, wc.hInstance, p);
    if (!hwnd || !p->dir) {
        LOGE("Could not create the phone files panel");
        goto end;
    }

    p->ok = true;
    SetTimer(hwnd, TIMER_DOCK, 250, NULL);
    SetEvent(p->ready);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

end:
    if (!p->ok) {
        SetEvent(p->ready); // unblock the creator
    }
    if (p->cache_root) {
        delete_tree(p->cache_root);
    }
    UnregisterClassW(PANEL_CLASS, GetModuleHandleW(NULL));
    if (p->font) {
        DeleteObject(p->font);
    }
    if (ole) {
        OleUninitialize();
    }
    return 0;
}

// ------------------------------------------------------------ public API

struct sc_file_panel *
sc_file_panel_start(const char *serial, struct sc_controller *controller,
                    SDL_Window *window) {
    HWND owner = SDL_GetPointerProperty(SDL_GetWindowProperties(window),
                                        SDL_PROP_WINDOW_WIN32_HWND_POINTER,
                                        NULL);
    if (!owner) {
        LOGW("Could not get the window handle, file panel disabled");
        return NULL;
    }

    struct sc_file_panel *p = calloc(1, sizeof(*p));
    if (!p) {
        LOG_OOM();
        return NULL;
    }
    p->serial = strdup(serial);
    p->controller = controller;
    p->owner = owner;
    p->ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!p->serial || !p->ready) {
        LOG_OOM();
        goto error;
    }

    if (!sc_thread_create(&p->thread, run_panel, "scrcpy-files", p)) {
        LOGE("Could not start the phone files panel thread");
        goto error;
    }
    WaitForSingleObject(p->ready, INFINITE);
    if (!p->ok) {
        sc_thread_join(&p->thread, NULL);
        goto error;
    }
    return p;

error:
    if (p->ready) {
        CloseHandle(p->ready);
    }
    free(p->serial);
    free(p);
    return NULL;
}

void
sc_file_panel_toggle(struct sc_file_panel *p) {
    PostMessageW(p->hwnd, WM_APP_TOGGLE, 0, 0);
}

void
sc_file_panel_stop(struct sc_file_panel *p) {
    PostMessageW(p->hwnd, WM_APP_STOP, 0, 0);
    sc_thread_join(&p->thread, NULL);

    sc_phone_listing_destroy(&p->listing);
    free(p->dir);
    free(p->cache_root);
    free(p->serial);
    CloseHandle(p->ready);
    free(p);
}
