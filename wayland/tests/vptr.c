// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Smech <andreiionutstefan.smech@gmail.com>, <smech@smech.xyz>
//
// Test helper (not shipped): a persistent wlr virtual pointer driven through a FIFO.
// Commands, one per line:  abs X Y   |   click   |   mclick   |   rclick   |   down   |   up   |   quit
// Absolute positions use the output extent given on the command line (W H).
#define _GNU_SOURCE
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include "wlr-virtual-pointer-unstable-v1-client.h"

static struct wl_seat *seat;
static struct zwlr_virtual_pointer_manager_v1 *mgr;
static void add(void *d, struct wl_registry *r, uint32_t n, const char *i, uint32_t v) {
    (void)d; (void)v;
    if (!strcmp(i, "wl_seat") && !seat) seat = wl_registry_bind(r, n, &wl_seat_interface, 1);
    else if (!strcmp(i, "zwlr_virtual_pointer_manager_v1")) mgr = wl_registry_bind(r, n, &zwlr_virtual_pointer_manager_v1_interface, 1);
}
static void rem(void *d, struct wl_registry *r, uint32_t n) { (void)d; (void)r; (void)n; }
static const struct wl_registry_listener rl = {add, rem};
static uint32_t now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000 + t.tv_nsec / 1000000; }

int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: vptr FIFO W H\n"); return 2; }
    unsigned W = atoi(argv[2]), H = atoi(argv[3]);
    struct wl_display *d = wl_display_connect(NULL);
    if (!d) { fprintf(stderr, "vptr: no display\n"); return 1; }
    struct wl_registry *reg = wl_display_get_registry(d);
    wl_registry_add_listener(reg, &rl, NULL);
    wl_display_roundtrip(d);
    if (!mgr) { fprintf(stderr, "vptr: compositor has no zwlr_virtual_pointer_manager_v1\n"); return 1; }
    struct zwlr_virtual_pointer_v1 *vp = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(mgr, seat);
    wl_display_roundtrip(d);
    fprintf(stderr, "vptr: ready\n");
    FILE *f = fopen(argv[1], "r+");
    char line[128];
    while (fgets(line, sizeof line, f)) {
        unsigned x, y;
        if (sscanf(line, "abs %u %u", &x, &y) == 2) { zwlr_virtual_pointer_v1_motion_absolute(vp, now(), x, y, W, H); zwlr_virtual_pointer_v1_frame(vp); }
        else if (!strncmp(line, "down", 4)) { zwlr_virtual_pointer_v1_button(vp, now(), BTN_LEFT, 1); zwlr_virtual_pointer_v1_frame(vp); wl_display_flush(d); }
        else if (!strncmp(line, "up", 2)) { zwlr_virtual_pointer_v1_button(vp, now(), BTN_LEFT, 0); zwlr_virtual_pointer_v1_frame(vp); wl_display_flush(d); }
        else if (!strncmp(line, "click", 5)) {
            zwlr_virtual_pointer_v1_button(vp, now(), BTN_LEFT, 1); zwlr_virtual_pointer_v1_frame(vp); wl_display_flush(d); usleep(80000);
            zwlr_virtual_pointer_v1_button(vp, now(), BTN_LEFT, 0); zwlr_virtual_pointer_v1_frame(vp);
        } else if (!strncmp(line, "rclick", 6)) {
            zwlr_virtual_pointer_v1_button(vp, now(), BTN_RIGHT, 1); zwlr_virtual_pointer_v1_frame(vp); wl_display_flush(d); usleep(80000);
            zwlr_virtual_pointer_v1_button(vp, now(), BTN_RIGHT, 0); zwlr_virtual_pointer_v1_frame(vp);
        } else if (!strncmp(line, "mclick", 6)) {
            zwlr_virtual_pointer_v1_button(vp, now(), BTN_MIDDLE, 1); zwlr_virtual_pointer_v1_frame(vp); wl_display_flush(d); usleep(80000);
            zwlr_virtual_pointer_v1_button(vp, now(), BTN_MIDDLE, 0); zwlr_virtual_pointer_v1_frame(vp);
        } else if (!strncmp(line, "quit", 4)) break;
        wl_display_flush(d);
        wl_display_roundtrip(d);
    }
    return 0;
}
