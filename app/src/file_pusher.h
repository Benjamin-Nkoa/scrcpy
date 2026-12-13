#ifndef SC_FILE_PUSHER_H
#define SC_FILE_PUSHER_H

#include "common.h"

#include <stdbool.h>

#include "coords.h"
#include "util/intr.h"
#include "util/thread.h"
#include "util/vecdeque.h"

struct sc_controller;

enum sc_file_pusher_action {
    SC_FILE_PUSHER_ACTION_INSTALL_APK,
    SC_FILE_PUSHER_ACTION_PUSH_FILE,
    SC_FILE_PUSHER_ACTION_PULL_FILE,
};

struct sc_file_pusher_request {
    enum sc_file_pusher_action action;
    char *file; // NULL for SC_FILE_PUSHER_ACTION_PULL_FILE
    struct sc_position position; // for SC_FILE_PUSHER_ACTION_PULL_FILE
};

struct sc_file_pusher_request_queue SC_VECDEQUE(struct sc_file_pusher_request);

struct sc_file_pusher {
    struct sc_controller *controller; // used to send SCAN_FILE requests
    char *serial;
    const char *push_target;
    const char *pull_target; // NULL for the Downloads folder
    sc_thread thread;
    sc_mutex mutex;
    sc_cond event_cond;
    bool stopped;
    bool initialized;
    struct sc_file_pusher_request_queue queue;

    struct sc_intr intr;
};

bool
sc_file_pusher_init(struct sc_file_pusher *fp, struct sc_controller *controller,
                    const char *serial, const char *push_target,
                    const char *pull_target);

void
sc_file_pusher_destroy(struct sc_file_pusher *fp);

bool
sc_file_pusher_start(struct sc_file_pusher *fp);

void
sc_file_pusher_stop(struct sc_file_pusher *fp);

void
sc_file_pusher_join(struct sc_file_pusher *fp);

// take ownership of file, and will free() it
bool
sc_file_pusher_request(struct sc_file_pusher *fp,
                       enum sc_file_pusher_action action, char *file);

// copy to the computer the file displayed at the given position on the device
bool
sc_file_pusher_request_pull(struct sc_file_pusher *fp,
                            struct sc_position position);

#endif
