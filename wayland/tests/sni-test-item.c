// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Smech <andreiionutstefan.smech@gmail.com>, <smech@smech.xyz>
//
// A fake tray application for testing SmechBar's system tray without a real app.  It registers a StatusNotifierItem
// with a dbusmenu (a flat entry, a separator, a submenu and "Quit") and appends every call it receives to a log file.
//   usage: sni-test-item [icon-name] [log-file]
#include <gio/gio.h>
#include <stdarg.h>
#include <stdio.h>

static GDBusConnection *conn;
static GMainLoop *loop;
static const char *icon_name = "utilities-terminal";
static const char *log_path = "/tmp/sni-test.log";

static void say(const char *fmt, ...) {
    FILE *f = fopen(log_path, "a");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

static const char item_xml[] =
    "<node><interface name='org.kde.StatusNotifierItem'>"
    "<method name='Activate'><arg type='i' direction='in'/><arg type='i' direction='in'/></method>"
    "<method name='SecondaryActivate'><arg type='i' direction='in'/><arg type='i' direction='in'/></method>"
    "<method name='ContextMenu'><arg type='i' direction='in'/><arg type='i' direction='in'/></method>"
    "<property name='Category' type='s' access='read'/><property name='Id' type='s' access='read'/>"
    "<property name='Title' type='s' access='read'/><property name='Status' type='s' access='read'/>"
    "<property name='IconName' type='s' access='read'/><property name='Menu' type='o' access='read'/>"
    "</interface></node>";
static const char menu_xml[] =
    "<node><interface name='com.canonical.dbusmenu'>"
    "<method name='GetLayout'><arg type='i' direction='in'/><arg type='i' direction='in'/><arg type='as' direction='in'/>"
    "<arg type='u' direction='out'/><arg type='(ia{sv}av)' direction='out'/></method>"
    "<method name='Event'><arg type='i' direction='in'/><arg type='s' direction='in'/><arg type='v' direction='in'/><arg type='u' direction='in'/></method>"
    "<method name='AboutToShow'><arg type='i' direction='in'/><arg type='b' direction='out'/></method>"
    "<property name='Version' type='u' access='read'/><property name='Status' type='s' access='read'/>"
    "</interface></node>";

static GVariant *node(int id, const char *label, const char *type, GVariantBuilder *kids) {
    GVariantBuilder props, none;
    g_variant_builder_init(&props, G_VARIANT_TYPE("a{sv}"));
    if (label) g_variant_builder_add(&props, "{sv}", "label", g_variant_new_string(label));
    if (type) g_variant_builder_add(&props, "{sv}", "type", g_variant_new_string(type));
    if (kids) g_variant_builder_add(&props, "{sv}", "children-display", g_variant_new_string("submenu"));
    g_variant_builder_init(&none, G_VARIANT_TYPE("av"));
    return g_variant_new("(ia{sv}av)", id, &props, kids ? kids : &none);
}
static GVariant *layout(void) {
    GVariantBuilder sub, root;
    g_variant_builder_init(&sub, G_VARIANT_TYPE("av"));
    g_variant_builder_add(&sub, "v", node(5, "Child _A", NULL, NULL));
    g_variant_builder_add(&sub, "v", node(6, "Child B", NULL, NULL));
    g_variant_builder_init(&root, G_VARIANT_TYPE("av"));
    g_variant_builder_add(&root, "v", node(1, "Say hello", NULL, NULL));
    g_variant_builder_add(&root, "v", node(2, NULL, "separator", NULL));
    g_variant_builder_add(&root, "v", node(3, "Submenu", NULL, &sub));
    g_variant_builder_add(&root, "v", node(4, "Quit test item", NULL, NULL));
    return node(0, NULL, NULL, &root);
}

static void item_call(GDBusConnection *c, const gchar *s, const gchar *o, const gchar *i, const gchar *method, GVariant *p, GDBusMethodInvocation *inv, gpointer u) {
    (void)c; (void)s; (void)o; (void)i; (void)u;
    gint x = 0, y = 0;
    g_variant_get(p, "(ii)", &x, &y);
    say("%s %d %d", method, x, y);
    g_dbus_method_invocation_return_value(inv, NULL);
}
static GVariant *item_get(GDBusConnection *c, const gchar *s, const gchar *o, const gchar *i, const gchar *prop, GError **e, gpointer u) {
    (void)c; (void)s; (void)o; (void)i; (void)e; (void)u;
    if (!g_strcmp0(prop, "Category")) return g_variant_new_string("ApplicationStatus");
    if (!g_strcmp0(prop, "Id")) return g_variant_new_string("smechbar-test");
    if (!g_strcmp0(prop, "Title")) return g_variant_new_string("Test item");
    if (!g_strcmp0(prop, "Status")) return g_variant_new_string("Active");
    if (!g_strcmp0(prop, "IconName")) return g_variant_new_string(icon_name);
    if (!g_strcmp0(prop, "Menu")) return g_variant_new_object_path("/MenuBar");
    return NULL;
}
static void menu_call(GDBusConnection *c, const gchar *s, const gchar *o, const gchar *i, const gchar *method, GVariant *p, GDBusMethodInvocation *inv, gpointer u) {
    (void)c; (void)s; (void)o; (void)i; (void)u;
    if (!g_strcmp0(method, "GetLayout")) { say("GetLayout"); g_dbus_method_invocation_return_value(inv, g_variant_new("(u@(ia{sv}av))", 1u, layout())); }
    else if (!g_strcmp0(method, "AboutToShow")) { g_dbus_method_invocation_return_value(inv, g_variant_new("(b)", FALSE)); }
    else if (!g_strcmp0(method, "Event")) {
        gint id; const char *type;
        g_variant_get(p, "(i&sv@u)", &id, &type, NULL, NULL);
        say("Event %d %s", id, type);
        g_dbus_method_invocation_return_value(inv, NULL);
        if (id == 4) g_main_loop_quit(loop);
    } else g_dbus_method_invocation_return_value(inv, NULL);
}
static GVariant *menu_get(GDBusConnection *c, const gchar *s, const gchar *o, const gchar *i, const gchar *prop, GError **e, gpointer u) {
    (void)c; (void)s; (void)o; (void)i; (void)e; (void)u;
    if (!g_strcmp0(prop, "Version")) return g_variant_new_uint32(3);
    if (!g_strcmp0(prop, "Status")) return g_variant_new_string("normal");
    return NULL;
}
static const GDBusInterfaceVTable item_vt = {item_call, item_get, NULL, {0}};
static const GDBusInterfaceVTable menu_vt = {menu_call, menu_get, NULL, {0}};

static int tries;
static gboolean register_item(gpointer u);
static void register_done(GObject *src, GAsyncResult *res, gpointer u) {
    (void)u;
    GError *err = NULL;
    GVariant *r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    if (r) { g_variant_unref(r); say("registered"); return; }
    if (err) g_error_free(err);
    if (++tries < 20) g_timeout_add(500, register_item, NULL);
}
static gboolean register_item(gpointer u) {
    (void)u;
    g_dbus_connection_call(conn, "org.kde.StatusNotifierWatcher", "/StatusNotifierWatcher", "org.kde.StatusNotifierWatcher", "RegisterStatusNotifierItem",
                           g_variant_new("(s)", "/StatusNotifierItem"), NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL, register_done, NULL);
    return G_SOURCE_REMOVE;
}

int main(int argc, char **argv) {
    if (argc > 1) icon_name = argv[1];
    if (argc > 2) log_path = argv[2];
    GError *err = NULL;
    conn = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
    if (!conn) { fprintf(stderr, "no session bus\n"); return 1; }
    GDBusNodeInfo *item = g_dbus_node_info_new_for_xml(item_xml, NULL), *menu = g_dbus_node_info_new_for_xml(menu_xml, NULL);
    g_dbus_connection_register_object(conn, "/StatusNotifierItem", item->interfaces[0], &item_vt, NULL, NULL, NULL);
    g_dbus_connection_register_object(conn, "/MenuBar", menu->interfaces[0], &menu_vt, NULL, NULL, NULL);
    say("started");
    register_item(NULL);
    loop = g_main_loop_new(NULL, FALSE);
    g_main_loop_run(loop);
    say("quit");
    return 0;
}
