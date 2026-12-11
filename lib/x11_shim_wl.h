// SPDX-FileCopyrightText: 2026 Smech <andreiionutstefan.smech@gmail.com>, <smech@smech.xyz>
// SPDX-License-Identifier: GPL-3.0-or-later
// Only used when WINBAR_WAYLAND is defined (the Wayland build).  Winbar's headers mention a few X11, xcb and GLX type
// names; this file defines them as opaque or plain types, so the headers compile without any X11 development
// headers.  It declares NO X11 functions: any code that still calls xcb_*, XOpenDisplay or glX* fails to compile in the
// Wayland build, and that failure is the list of what is left to port.
#ifndef X11_SHIM_WL_HEADER
#define X11_SHIM_WL_HEADER

#include <stdint.h>
#include <stddef.h>

typedef uint32_t xcb_window_t;
typedef uint32_t xcb_atom_t;
typedef uint32_t xcb_colormap_t;
typedef uint32_t xcb_cursor_t;
typedef uint32_t xcb_timestamp_t;
typedef uint32_t xcb_drawable_t;
typedef uint32_t xcb_keycode_t;
typedef uint32_t xcb_visualid_t;

struct xcb_connection_t;
struct xcb_screen_t;
struct xcb_visualtype_t;
struct xcb_key_symbols_t;
struct xcb_cursor_context_t;
struct xcb_generic_event_t;
struct xcb_ewmh_connection_t { char opaque_unused; };

// X protocol constants that Winbar's keyboard code compares against (plain numbers, no X11 header needed)
#ifndef XCB_MOD_MASK_SHIFT
#define XCB_MOD_MASK_SHIFT 1
#endif
#ifndef XCB_MOD_MASK_CONTROL
#define XCB_MOD_MASK_CONTROL 4
#endif

#ifndef XCB_BUTTON_INDEX_1
#define XCB_BUTTON_INDEX_1 1
#define XCB_BUTTON_INDEX_2 2
#define XCB_BUTTON_INDEX_3 3
#define XCB_BUTTON_INDEX_4 4
#define XCB_BUTTON_INDEX_5 5
#endif

// Cursor-font numbers Winbar stores in AppClient::cursor_type (the Wayland engine maps them to cursor names)
#ifndef XC_left_ptr
#define XC_left_ptr 68
#define XC_sb_h_double_arrow 108
#define XC_sb_v_double_arrow 116
#endif

struct _XDisplay;
typedef struct _XDisplay Display;
struct XVisualInfo;
struct XRenderPictFormat;

typedef void *GLXFBConfig;
typedef void *GLXContext;
typedef unsigned long GLXWindow;
typedef unsigned long GLXDrawable;

// GL's declarations (GLEW) need no X server; Winbar's headers contain inline GL code.  The Wayland engine never creates
// a GL context (every client has should_use_gl == false), so this code compiles but never runs.
#include <GL/glew.h>

#endif
