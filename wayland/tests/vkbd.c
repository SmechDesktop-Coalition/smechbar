// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Smech <andreiionutstefan.smech@gmail.com>, <smech@smech.xyz>
//
// Test helper (not shipped): a persistent virtual keyboard driven through a FIFO, with a standard US keymap and real Linux
// key codes (so a compositor that reads key codes with its own keymap, like the nested KWin of the UI tests, sees the keys
// it expects).  wtype builds a private keymap with made-up key codes, which such a compositor misreads.
// Commands, one per line:  tap KEY   |   down KEY   |   up KEY   |   combo MOD KEY   |   quit
// KEY and MOD are names: meta, ctrl, alt, shift, esc, enter, space, up, down, left, right, tab, f1..f12, a..z, 0..9.
// It talks the zwp_virtual_keyboard_v1 protocol (wlroots compositors such as sway); vkbd-protocol.xml describes the two
// interfaces it needs.
#define _GNU_SOURCE
#include <ctype.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>
#include "vkbd-protocol-client.h"

static struct wl_seat *seat;
static struct zwp_virtual_keyboard_manager_v1 *mgr;
static void add(void *d, struct wl_registry *r, uint32_t n, const char *i, uint32_t v) {
    (void)d; (void)v;
    if (!strcmp(i, "wl_seat") && !seat) seat = wl_registry_bind(r, n, &wl_seat_interface, 1);
    else if (!strcmp(i, "zwp_virtual_keyboard_manager_v1")) mgr = wl_registry_bind(r, n, &zwp_virtual_keyboard_manager_v1_interface, 1);
}
static void rem(void *d, struct wl_registry *r, uint32_t n) { (void)d; (void)r; (void)n; }
static const struct wl_registry_listener rl = {add, rem};
static uint32_t now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000 + t.tv_nsec / 1000000; }

static int code_of(const char *name) {
    static const struct { const char *n; int c; } t[] = {
        {"meta", KEY_LEFTMETA}, {"ctrl", KEY_LEFTCTRL}, {"alt", KEY_LEFTALT}, {"shift", KEY_LEFTSHIFT}, {"esc", KEY_ESC},
        {"enter", KEY_ENTER}, {"space", KEY_SPACE}, {"up", KEY_UP}, {"down", KEY_DOWN}, {"left", KEY_LEFT}, {"right", KEY_RIGHT},
        {"tab", KEY_TAB}, {"backspace", KEY_BACKSPACE}, {"pgdn", KEY_PAGEDOWN}, {"pgup", KEY_PAGEUP},
    };
    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) if (!strcmp(name, t[i].n)) return t[i].c;
    if (name[0] == 'f' && isdigit((unsigned char)name[1])) { int n = atoi(name + 1); if (n >= 1 && n <= 10) return KEY_F1 + n - 1; if (n == 11) return KEY_F11; if (n == 12) return KEY_F12; }
    static const char *row1 = "qwertyuiop", *row2 = "asdfghjkl", *row3 = "zxcvbnm";
    if (strlen(name) == 1) {
        char c = name[0]; const char *p;
        if ((p = strchr(row1, c))) return KEY_Q + (int)(p - row1);
        if ((p = strchr(row2, c))) return KEY_A + (int)(p - row2);
        if ((p = strchr(row3, c))) return KEY_Z + (int)(p - row3);
        if (c >= '1' && c <= '9') return KEY_1 + (c - '1');
        if (c == '0') return KEY_0;
    }
    return -1;
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: vkbd FIFO\n"); return 2; }
    struct wl_display *d = wl_display_connect(NULL);
    if (!d) { fprintf(stderr, "vkbd: no display\n"); return 1; }
    struct wl_registry *reg = wl_display_get_registry(d);
    wl_registry_add_listener(reg, &rl, NULL);
    wl_display_roundtrip(d);
    if (!mgr) { fprintf(stderr, "vkbd: compositor has no zwp_virtual_keyboard_manager_v1\n"); return 1; }
    struct zwp_virtual_keyboard_v1 *vk = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(mgr, seat);
    // the keymap: plain US, as the compositors in the tests use
    struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    struct xkb_rule_names names = {.rules = "evdev", .model = "pc105", .layout = "us"};
    struct xkb_keymap *km = xkb_keymap_new_from_names(ctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!km) { fprintf(stderr, "vkbd: cannot build the US keymap\n"); return 1; }
    char *str = xkb_keymap_get_as_string(km, XKB_KEYMAP_FORMAT_TEXT_V1);
    size_t size = strlen(str) + 1;
    int fd = memfd_create("vkbd-keymap", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, size) != 0) { perror("vkbd: keymap file"); return 1; }
    void *map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    memcpy(map, str, size);
    zwp_virtual_keyboard_v1_keymap(vk, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, size);
    wl_display_roundtrip(d);
    fprintf(stderr, "vkbd: ready\n");
    FILE *f = fopen(argv[1], "r+");
    char line[128];
    while (fgets(line, sizeof line, f)) {
        char *a = strtok(line, " \n"), *b = strtok(NULL, " \n"), *c = strtok(NULL, " \n");
        if (!a) continue;
        if (!strcmp(a, "quit")) break;
        int k1 = b ? code_of(b) : -1, k2 = c ? code_of(c) : -1;
        if (!strcmp(a, "tap") && k1 >= 0) {
            zwp_virtual_keyboard_v1_key(vk, now(), k1, WL_KEYBOARD_KEY_STATE_PRESSED); wl_display_flush(d); usleep(80000);
            zwp_virtual_keyboard_v1_key(vk, now(), k1, WL_KEYBOARD_KEY_STATE_RELEASED);
        } else if (!strcmp(a, "down") && k1 >= 0) zwp_virtual_keyboard_v1_key(vk, now(), k1, WL_KEYBOARD_KEY_STATE_PRESSED);
        else if (!strcmp(a, "up") && k1 >= 0) zwp_virtual_keyboard_v1_key(vk, now(), k1, WL_KEYBOARD_KEY_STATE_RELEASED);
        else if (!strcmp(a, "combo") && k1 >= 0 && k2 >= 0) {          // hold MOD, tap KEY, release MOD
            zwp_virtual_keyboard_v1_key(vk, now(), k1, WL_KEYBOARD_KEY_STATE_PRESSED); wl_display_flush(d); usleep(80000);
            zwp_virtual_keyboard_v1_key(vk, now(), k2, WL_KEYBOARD_KEY_STATE_PRESSED); wl_display_flush(d); usleep(80000);
            zwp_virtual_keyboard_v1_key(vk, now(), k2, WL_KEYBOARD_KEY_STATE_RELEASED); wl_display_flush(d); usleep(80000);
            zwp_virtual_keyboard_v1_key(vk, now(), k1, WL_KEYBOARD_KEY_STATE_RELEASED);
        } else if (strcmp(a, "quit")) fprintf(stderr, "vkbd: bad command: %s\n", a);
        wl_display_flush(d);
        wl_display_roundtrip(d);
    }
    return 0;
}
