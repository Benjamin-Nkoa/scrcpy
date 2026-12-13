#ifndef SC_PULL_FINDER_H
#define SC_PULL_FINDER_H

#include "common.h"

#include <stdbool.h>
#include <stddef.h>

/**
 * Helpers to identify the file under the pointer on the device (used to copy a
 * file to the computer by dragging it out of the window)
 */

enum sc_pull_find_result {
    SC_PULL_FIND_OK,
    SC_PULL_FIND_NOT_FOUND,
    SC_PULL_FIND_AMBIGUOUS,
};

// Find the filename displayed at (x, y) in a "uiautomator dump" XML
enum sc_pull_find_result
sc_pull_find_name(const char *xml, int x, int y, char *name, size_t len);

// Quote a filename to be used as a "find -name" pattern in an Android shell
// (the result is allocated, to be freed by the caller)
char *
sc_pull_quote_pattern(const char *name);

// Replace the characters forbidden in Windows filenames (in place)
void
sc_pull_sanitize_name(char *name);

#endif
