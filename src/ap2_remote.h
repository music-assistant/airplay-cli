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
    AP2_REMOTE_COMMAND_SHUFFLE,
    AP2_REMOTE_COMMAND_REPEAT,
    AP2_REMOTE_COMMAND_COUNT,
} ap2_remote_command_t;

/* The repeat modes a caller sets and a receiver asks for. */
typedef enum {
    AP2_REMOTE_REPEAT_OFF = 0,
    AP2_REMOTE_REPEAT_ONE,
    AP2_REMOTE_REPEAT_ALL,
} ap2_remote_repeat_t;

/* value carries the target position of a SEEK or the interval of a SKIP in ms
 * (negative skips back), 1 or 0 for a SHUFFLE on or off, the
 * ap2_remote_repeat_t of a REPEAT, and is -1 for every other command. */
typedef void (*ap2_remote_command_cb_t)(ap2_remote_command_t command,
                                        int64_t value,
                                        void *userdata);

/* The controls a receiver offers: one bit per command the caller acts on. */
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
     AP2_REMOTE_CONTROL(AP2_REMOTE_COMMAND_SEEK) |      \
     AP2_REMOTE_CONTROL(AP2_REMOTE_COMMAND_SHUFFLE) |   \
     AP2_REMOTE_CONTROL(AP2_REMOTE_COMMAND_REPEAT))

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
    case AP2_REMOTE_COMMAND_SHUFFLE: return "shuffle";
    case AP2_REMOTE_COMMAND_REPEAT: return "repeat";
    default: return NULL;
    }
}

static inline const char *ap2_remote_repeat_name(ap2_remote_repeat_t mode)
{
    switch (mode) {
    case AP2_REMOTE_REPEAT_OFF: return "off";
    case AP2_REMOTE_REPEAT_ONE: return "one";
    case AP2_REMOTE_REPEAT_ALL: return "all";
    }
    return NULL;
}

/* Parse a repeat mode by its name. Returns false when it names none. */
static inline bool ap2_remote_repeat_parse(const char *name,
                                           ap2_remote_repeat_t *mode)
{
    for (int r = AP2_REMOTE_REPEAT_OFF; r <= AP2_REMOTE_REPEAT_ALL; r++) {
        const char *known = ap2_remote_repeat_name((ap2_remote_repeat_t)r);
        if (name && strcmp(name, known) == 0) {
            *mode = (ap2_remote_repeat_t)r;
            return true;
        }
    }
    return false;
}

/* Parse a shuffle state: "1" is on, "0" off. Returns false for any other
 * value. */
static inline bool ap2_remote_shuffle_parse(const char *value, bool *enabled)
{
    if (!value || (strcmp(value, "0") != 0 && strcmp(value, "1") != 0))
        return false;
    *enabled = value[0] == '1';
    return true;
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
