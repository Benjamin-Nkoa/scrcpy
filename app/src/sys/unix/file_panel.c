#include "file_panel.h"

#include "util/log.h"

struct sc_file_panel *
sc_file_panel_start(const char *serial, struct sc_controller *controller,
                    SDL_Window *window) {
    (void) serial;
    (void) controller;
    (void) window;
    LOGD("The phone files panel is only available on Windows");
    return NULL;
}

void
sc_file_panel_toggle(struct sc_file_panel *fp) {
    (void) fp;
}

void
sc_file_panel_stop(struct sc_file_panel *fp) {
    (void) fp;
}
