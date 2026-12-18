#ifndef SC_FILE_PANEL_H
#define SC_FILE_PANEL_H

#include "common.h"

#include <stdbool.h>
#include <SDL3/SDL_video.h>

/**
 * "Phone files" panel: browse the storage of the device in a window docked
 * next to the scrcpy window, and drag files (or folders) from it to Windows
 * Explorer, the desktop, a mail…
 *
 * Only implemented on Windows (it is a no-op elsewhere).
 */

struct sc_controller;
struct sc_file_panel;

// Create the panel (initially visible once the scrcpy window is). Return NULL
// if the panel is not available.
struct sc_file_panel *
sc_file_panel_start(const char *serial, struct sc_controller *controller,
                    SDL_Window *window);

// Show or hide the panel (thread-safe)
void
sc_file_panel_toggle(struct sc_file_panel *fp);

// Close the panel and release all its resources
void
sc_file_panel_stop(struct sc_file_panel *fp);

#endif
