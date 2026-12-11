//
// Created by jmanc3 on 3/31/20.
//

#ifndef APP_SYSTRAY_H
#define APP_SYSTRAY_H

#include <vector>
#ifdef WINBAR_WAYLAND
#include "x11_shim_wl.h"
#else
#include <xcb/xproto.h>
#endif

void register_as_systray();

void open_systray();

void systray_dbus_start();

void systray_dbus_stop();

#endif// APP_SYSTRAY_H
