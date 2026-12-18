#include "phone_files.h"

#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


const struct sc_phone_place SC_PHONE_PLACES[] = {
    {"Stockage interne", "/sdcard"},
    {"Téléchargements", "/sdcard/Download"},
    {"Photos (Appareil photo)", "/sdcard/DCIM/Camera"},
    {"Captures d'écran", "/sdcard/Pictures/Screenshots"},
    {"Images", "/sdcard/Pictures"},
    {"Vidéos", "/sdcard/Movies"},
    {"Musique", "/sdcard/Music"},
    {"Documents", "/sdcard/Documents"},
    {"WhatsApp (médias)", "/sdcard/Android/media/com.whatsapp/WhatsApp/Media"},
};

const size_t SC_PHONE_PLACES_COUNT =
    sizeof(SC_PHONE_PLACES) / sizeof(SC_PHONE_PLACES[0]);

char *
sc_phone_sh_quote(const char *s) {
    // worst case: every char is a quote, replaced by 4 chars, plus the
    // surrounding quotes and the terminating '\0'
    char *out = malloc(strlen(s) * 4 + 3);
    if (!out) {
        return NULL;
    }

    char *p = out;
    *p++ = '\'';
    for (; *s; ++s) {
        if (*s == '\'') {
            memcpy(p, "'\\''", 4);
            p += 4;
        } else {
            *p++ = *s;
        }
    }
    *p++ = '\'';
    *p = '\0';
    return out;
}

char *
sc_phone_list_command(const char *dir) {
    char *quoted = sc_phone_sh_quote(dir);
    if (!quoted) {
        return NULL;
    }

    static const char FORMAT_BEFORE[] = "cd ";
    static const char FORMAT_AFTER[] =
        " 2>/dev/null || { echo __NODIR__; exit 0; }; "
        "stat -L -c '%F/%s/%Y/%n' -- * .[!.]* ..?* 2>/dev/null; true";

    size_t len = sizeof(FORMAT_BEFORE) + strlen(quoted) + sizeof(FORMAT_AFTER);
    char *cmd = malloc(len);
    if (cmd) {
        snprintf(cmd, len, "%s%s%s", FORMAT_BEFORE, quoted, FORMAT_AFTER);
    }
    free(quoted);
    return cmd;
}

bool
sc_phone_parse_listing(const char *text, struct sc_phone_listing *listing) {
    listing->entries = NULL;
    listing->count = 0;

    if (strstr(text, "__NODIR__")) {
        return false;
    }

    size_t cap = 0;
    const char *line = text;
    while (*line) {
        const char *eol = strchr(line, '\n');
        size_t len = eol ? (size_t) (eol - line) : strlen(line);
        const char *next = eol ? eol + 1 : line + len;

        if (len && line[len - 1] == '\r') {
            --len;
        }

        // <type>/<size>/<mtime>/<name>, the name being the rest of the line
        const char *s1 = memchr(line, '/', len);
        const char *s2 = s1 ? memchr(s1 + 1, '/', len - (s1 + 1 - line)) : NULL;
        const char *s3 = s2 ? memchr(s2 + 1, '/', len - (s2 + 1 - line)) : NULL;
        if (s3) {
            const char *name = s3 + 1;
            size_t name_len = len - (name - line);
            char *end;
            long long size = strtoll(s1 + 1, &end, 10);
            bool ok = end == s2;
            long long mtime = strtoll(s2 + 1, &end, 10);
            ok = ok && end == s3;
            bool dot = (name_len == 1 && name[0] == '.')
                    || (name_len == 2 && name[0] == '.' && name[1] == '.');
            if (ok && name_len && !dot) {
                if (listing->count == cap) {
                    size_t new_cap = cap ? cap * 2 : 64;
                    struct sc_phone_entry *p =
                        realloc(listing->entries, new_cap * sizeof(*p));
                    if (!p) {
                        sc_phone_listing_destroy(listing);
                        return false;
                    }
                    listing->entries = p;
                    cap = new_cap;
                }
                struct sc_phone_entry *e = &listing->entries[listing->count];
                e->name = malloc(name_len + 1);
                if (!e->name) {
                    sc_phone_listing_destroy(listing);
                    return false;
                }
                memcpy(e->name, name, name_len);
                e->name[name_len] = '\0';
                e->is_dir = !strncmp(line, "directory", s1 - line);
                e->size = size;
                e->mtime = mtime;
                ++listing->count;
            }
        }

        line = next;
    }

    return true;
}

void
sc_phone_listing_destroy(struct sc_phone_listing *listing) {
    for (size_t i = 0; i < listing->count; ++i) {
        free(listing->entries[i].name);
    }
    free(listing->entries);
    listing->entries = NULL;
    listing->count = 0;
}

static int
strcasecmp_ascii(const char *a, const char *b) {
    for (;; ++a, ++b) {
        unsigned char ca = (unsigned char) *a;
        unsigned char cb = (unsigned char) *b;
        if (ca >= 'A' && ca <= 'Z') {
            ca += 'a' - 'A';
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb += 'a' - 'A';
        }
        if (ca != cb) {
            return ca < cb ? -1 : 1;
        }
        if (!ca) {
            return 0;
        }
    }
}

static enum sc_phone_sort current_sort; // only used by qsort callback

static int
compare(const void *va, const void *vb) {
    const struct sc_phone_entry *a = va;
    const struct sc_phone_entry *b = vb;

    if (current_sort == SC_PHONE_SORT_RECENT) {
        if (a->mtime != b->mtime) {
            return a->mtime > b->mtime ? -1 : 1;
        }
    } else {
        // directories first
        if (a->is_dir != b->is_dir) {
            return a->is_dir ? -1 : 1;
        }
        if (current_sort == SC_PHONE_SORT_SIZE && a->size != b->size) {
            return a->size > b->size ? -1 : 1;
        }
    }

    int r = strcasecmp_ascii(a->name, b->name);
    return r ? r : strcmp(a->name, b->name);
}

void
sc_phone_listing_sort(struct sc_phone_listing *listing,
                      enum sc_phone_sort sort) {
    if (listing->count < 2) {
        return;
    }
    current_sort = sort;
    qsort(listing->entries, listing->count, sizeof(*listing->entries), compare);
}

char *
sc_phone_normalize(const char *path) {
    size_t len = strlen(path);
    char *out = malloc(len + 2);
    if (!out) {
        return NULL;
    }
    char *p = out;
    if (path[0] != '/') {
        *p++ = '/';
    }
    memcpy(p, path, len + 1);
    // remove trailing slashes (but keep the root)
    size_t n = strlen(out);
    while (n > 1 && out[n - 1] == '/') {
        out[--n] = '\0';
    }
    return out;
}

char *
sc_phone_join(const char *dir, const char *name) {
    size_t dir_len = strlen(dir);
    size_t name_len = strlen(name);
    char *out = malloc(dir_len + name_len + 2);
    if (!out) {
        return NULL;
    }
    while (dir_len > 1 && dir[dir_len - 1] == '/') {
        --dir_len;
    }
    if (dir_len == 1 && dir[0] == '/') {
        dir_len = 0; // the root
    }
    memcpy(out, dir, dir_len);
    out[dir_len] = '/';
    memcpy(out + dir_len + 1, name, name_len + 1);
    return out;
}

char *
sc_phone_parent(const char *path) {
    char *norm = sc_phone_normalize(path);
    if (!norm) {
        return NULL;
    }
    char *slash = strrchr(norm, '/');
    if (slash == norm) {
        norm[1] = '\0'; // the root
    } else {
        *slash = '\0';
    }
    return norm;
}

char *
sc_phone_basename(const char *path) {
    char *norm = sc_phone_normalize(path);
    if (!norm) {
        return NULL;
    }
    const char *slash = strrchr(norm, '/');
    char *name = strdup(slash[1] ? slash + 1 : "racine");
    free(norm);
    return name;
}

void
sc_phone_human_size(int64_t size, char *buf, size_t len) {
    static const char *const units[] = {"o", "Ko", "Mo", "Go"};
    double n = (double) size;
    unsigned unit = 0;
    while (n >= 1024 && unit < 3) {
        n /= 1024;
        ++unit;
    }
    if (unit == 0) {
        snprintf(buf, len, "%" PRId64 " o", size);
    } else {
        snprintf(buf, len, "%.1f %s", n, units[unit]);
    }
}

char *
sc_phone_local_name(const char *name) {
    char *out = strdup(name);
    if (!out) {
        return NULL;
    }
    for (char *p = out; *p; ++p) {
        if ((unsigned char) *p < 32 || strchr("<>:\"/\\|?*", *p)) {
            *p = '_';
        }
    }
    // Windows silently drops trailing dots and spaces
    size_t n = strlen(out);
    while (n && (out[n - 1] == '.' || out[n - 1] == ' ')) {
        out[--n] = '_';
    }
    if (!n) {
        free(out);
        return strdup("_");
    }
    return out;
}

void
sc_phone_cache_key(const char *serial, const char *remote, int64_t size,
                   int64_t mtime, char out[17]) {
    // FNV-1a 64 bits
    uint64_t h = 1469598103934665603ULL;
    char tail[64];
    snprintf(tail, sizeof(tail), "|%" PRId64 "|%" PRId64, size, mtime);
    const char *parts[] = {serial, "|", remote, tail};
    for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); ++i) {
        for (const unsigned char *p = (const unsigned char *) parts[i]; *p;
                ++p) {
            h ^= *p;
            h *= 1099511628211ULL;
        }
    }
    snprintf(out, 17, "%016" PRIx64, h);
}
