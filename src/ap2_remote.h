/*
 * AirPlay remote-command types shared by the protocol layers and CLI.
 *
 * Copyright (C) 2024-2026 Music Assistant Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef __AP2_REMOTE_H_
#define __AP2_REMOTE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef enum {
    AP2_REMOTE_COMMAND_PLAY = 0,
    AP2_REMOTE_COMMAND_PAUSE,
    AP2_REMOTE_COMMAND_PLAY_PAUSE,
    AP2_REMOTE_COMMAND_NEXT,
    AP2_REMOTE_COMMAND_PREVIOUS,
    AP2_REMOTE_COMMAND_SEEK,
    AP2_REMOTE_COMMAND_SKIP,
    AP2_REMOTE_COMMAND_STOP,
    AP2_REMOTE_COMMAND_COUNT,
} ap2_remote_command_t;

/* value_ms carries the target position of a SEEK or the interval of a SKIP
 * (negative skips back), and is -1 for every other command. */
typedef void (*ap2_remote_command_cb_t)(ap2_remote_command_t command,
                                        int64_t value_ms,
                                        void *userdata);

/* The transport controls a receiver offers: one bit per command the caller
 * acts on. */
typedef uint32_t ap2_remote_controls_t;

#define AP2_REMOTE_CONTROL(command) ((ap2_remote_controls_t)1 << (command))

/* The commands a caller can offer. The play/pause toggle comes with pause,
 * and a skip is not a control of its own. */
#define AP2_REMOTE_CONTROLS_ALL                         \
    (AP2_REMOTE_CONTROL(AP2_REMOTE_COMMAND_PLAY) |      \
     AP2_REMOTE_CONTROL(AP2_REMOTE_COMMAND_PAUSE) |     \
     AP2_REMOTE_CONTROL(AP2_REMOTE_COMMAND_STOP) |      \
     AP2_REMOTE_CONTROL(AP2_REMOTE_COMMAND_NEXT) |      \
     AP2_REMOTE_CONTROL(AP2_REMOTE_COMMAND_PREVIOUS) |  \
     AP2_REMOTE_CONTROL(AP2_REMOTE_COMMAND_SEEK))

/* Offered until the caller names its own. */
#define AP2_REMOTE_CONTROLS_DEFAULT                     \
    (AP2_REMOTE_CONTROL(AP2_REMOTE_COMMAND_PLAY) |      \
     AP2_REMOTE_CONTROL(AP2_REMOTE_COMMAND_PAUSE) |     \
     AP2_REMOTE_CONTROL(AP2_REMOTE_COMMAND_NEXT) |      \
     AP2_REMOTE_CONTROL(AP2_REMOTE_COMMAND_PREVIOUS) |  \
     AP2_REMOTE_CONTROL(AP2_REMOTE_COMMAND_SEEK))

static inline const char *ap2_remote_command_name(ap2_remote_command_t command)
{
    switch (command) {
    case AP2_REMOTE_COMMAND_PLAY: return "play";
    case AP2_REMOTE_COMMAND_PAUSE: return "pause";
    case AP2_REMOTE_COMMAND_PLAY_PAUSE: return "play_pause";
    case AP2_REMOTE_COMMAND_NEXT: return "next";
    case AP2_REMOTE_COMMAND_PREVIOUS: return "previous";
    case AP2_REMOTE_COMMAND_SEEK: return "seek";
    case AP2_REMOTE_COMMAND_SKIP: return "skip";
    case AP2_REMOTE_COMMAND_STOP: return "stop";
    default: return NULL;
    }
}

/* Parse a comma-separated list of command names into controls. An empty list
 * offers nothing. Returns false when a name cannot be offered; the other
 * names still count. */
static inline bool ap2_remote_controls_parse(const char *list,
                                             ap2_remote_controls_t *controls)
{
    bool all_known = true;
    *controls = 0;
    while (list && *list) {
        size_t len = strcspn(list, ",");
        bool known = false;
        for (int c = 0; c < AP2_REMOTE_COMMAND_COUNT && !known; c++) {
            const char *name = ap2_remote_command_name((ap2_remote_command_t)c);
            if ((AP2_REMOTE_CONTROLS_ALL & AP2_REMOTE_CONTROL(c)) && name &&
                strlen(name) == len && strncmp(name, list, len) == 0) {
                *controls |= AP2_REMOTE_CONTROL(c);
                known = true;
            }
        }
        if (len > 0 && !known) all_known = false;
        list += len;
        if (*list == ',') list++;
    }
    return all_known;
}

#endif /* __AP2_REMOTE_H_ */
