#ifndef SC_PHONE_FILES_H
#define SC_PHONE_FILES_H

#include "common.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/**
 * Platform-independent logic of the "phone files" panel: parsing of the
 * directory listings returned by the device, sorting, path helpers…
 */

struct sc_phone_entry {
    char *name; // UTF-8
    bool is_dir;
    int64_t size;
    int64_t mtime; // seconds since the Unix epoch
};

struct sc_phone_listing {
    struct sc_phone_entry *entries;
    size_t count;
};

enum sc_phone_sort {
    SC_PHONE_SORT_NAME,
    SC_PHONE_SORT_RECENT,
    SC_PHONE_SORT_SIZE,
};

struct sc_phone_place {
    const char *label;
    const char *path;
};

extern const struct sc_phone_place SC_PHONE_PLACES[];
extern const size_t SC_PHONE_PLACES_COUNT;

// Shell command (for the device) listing a directory, as lines
// "<type>/<size>/<mtime>/<name>" (a "__NODIR__" line if inaccessible)
// The result must be freed.
char *
sc_phone_list_command(const char *dir);

// Parse the output of the command above. Return false if the directory was
// not accessible.
bool
sc_phone_parse_listing(const char *text, struct sc_phone_listing *listing);

void
sc_phone_listing_destroy(struct sc_phone_listing *listing);

void
sc_phone_listing_sort(struct sc_phone_listing *listing,
                      enum sc_phone_sort sort);

// Path helpers (the results must be freed)
char *
sc_phone_join(const char *dir, const char *name);

char *
sc_phone_parent(const char *path);

// Last component of a path (the result must be freed)
char *
sc_phone_basename(const char *path);

// Make sure the path is absolute and has no trailing slash (the result must
// be freed)
char *
sc_phone_normalize(const char *path);

// "12,3 Mo"
void
sc_phone_human_size(int64_t size, char *buf, size_t len);

// Quote for the shell of the device (the result must be freed)
char *
sc_phone_sh_quote(const char *s);

// Make a device filename usable as a Windows filename (the result must be
// freed)
char *
sc_phone_local_name(const char *name);

// Stable directory name (16 hex digits) identifying a version of a remote
// file, to cache it locally
void
sc_phone_cache_key(const char *serial, const char *remote, int64_t size,
                   int64_t mtime, char out[17]);

#endif
