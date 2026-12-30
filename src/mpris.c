#include "pipit.h"
#include <string.h>
#define PATH "/org/mpris/MediaPlayer2"
#define PLAYER "org.mpris.MediaPlayer2.Player"
#define P(n, t, a) "<property name='" n "' type='" t "' access='" a "'/>"
#define M(n) "<method name='" n "'/>"
static const char xml[] =
"<node><interface name='org.mpris.MediaPlayer2'>" M("Raise") M("Quit")
P("CanQuit","b","read") P("CanRaise","b","read") P("HasTrackList","b","read") P("Identity","s","read")
P("DesktopEntry","s","read") P("SupportedUriSchemes","as","read") P("SupportedMimeTypes","as","read")
"</interface><interface name='" PLAYER "'>" M("Next") M("Previous") M("Pause") M("PlayPause") M("Stop") M("Play")
"<method name='Seek'><arg type='x' direction='in'/></method>"
"<method name='SetPosition'><arg type='o' direction='in'/><arg type='x' direction='in'/></method>"
"<method name='OpenUri'><arg type='s' direction='in'/></method><signal name='Seeked'><arg type='x'/></signal>"
P("PlaybackStatus","s","read") P("Rate","d","read") P("MinimumRate","d","read") P("MaximumRate","d","read")
P("Metadata","a{sv}","read") P("Volume","d","readwrite") P("Position","x","read") P("CanGoNext","b","read")
P("CanGoPrevious","b","read") P("CanPlay","b","read") P("CanPause","b","read") P("CanSeek","b","read")
P("CanControl","b","read") "</interface></node>";
static GDBusConnection *bus;

static char *track_path(Track *t) { /* object paths only allow [A-Za-z0-9_] */
    GString *s = g_string_new("/org/pipit/track/");
    for (const char *c = t ? t->id : "none"; *c; c++) g_string_append_printf(s, "%02x", (guint8)*c);
    return g_string_free(s, FALSE);
}
static GVariant *metadata(void) {
    GVariantBuilder b;
    Track *t = app_current();
    char *path = track_path(t);
    g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&b, "{sv}", "mpris:trackid", g_variant_new_object_path(path));
    if (t) {
        const char *by[] = { t->artist, NULL };
        g_variant_builder_add(&b, "{sv}", "xesam:title", g_variant_new_string(t->title));
        g_variant_builder_add(&b, "{sv}", "xesam:artist", g_variant_new_strv(by, 1));
        g_variant_builder_add(&b, "{sv}", "xesam:album", g_variant_new_string(t->album));
        g_variant_builder_add(&b, "{sv}", "mpris:artUrl", g_variant_new_string(t->thumb));
        g_variant_builder_add(&b, "{sv}", "mpris:length", g_variant_new_int64((gint64)t->dur * G_USEC_PER_SEC));
    }
    g_free(path);
    return g_variant_builder_end(&b);
}
static const char *status(void) {
    PState s = player_state();
    return s == P_PLAYING || s == P_LOADING ? "Playing" : s == P_PAUSED ? "Paused" : "Stopped";
}
static GVariant *get(GDBusConnection *c, const char *s, const char *o, const char *i, const char *p, GError **e, gpointer u) {
    (void)c; (void)s; (void)o; (void)i; (void)e; (void)u;
    if (!strcmp(p, "Identity")) return g_variant_new_string("Pipit");
    if (!strcmp(p, "DesktopEntry")) return g_variant_new_string("org.pipit.Player");
    if (g_str_has_prefix(p, "Supported")) return g_variant_new_strv(NULL, 0);
    if (!strcmp(p, "HasTrackList")) return g_variant_new_boolean(FALSE);
    if (!strcmp(p, "PlaybackStatus")) return g_variant_new_string(status());
    if (!strcmp(p, "Metadata")) return metadata();
    if (!strcmp(p, "Position")) return g_variant_new_int64(player_pos() * G_USEC_PER_SEC);
    if (!strcmp(p, "Volume")) return g_variant_new_double(app_get_volume());
    if (g_str_has_suffix(p, "Rate")) return g_variant_new_double(1);
    return g_variant_new_boolean(TRUE); /* every remaining property is a Can* flag */
}
static gboolean set(GDBusConnection *c, const char *s, const char *o, const char *i, const char *p, GVariant *v, GError **e, gpointer u) {
    (void)c; (void)s; (void)o; (void)i; (void)p; (void)e; (void)u;
    app_set_volume(CLAMP(g_variant_get_double(v), 0, 1));
    return TRUE;
}
static void method(GDBusConnection *c, const char *s, const char *o, const char *i, const char *n, GVariant *a, GDBusMethodInvocation *inv, gpointer u) {
    (void)c; (void)s; (void)o; (void)i; (void)u;
    gint64 x;
    PState st = player_state();
    g_object_ref(inv);
    g_dbus_method_invocation_return_value(inv, NULL);
    if (!strcmp(n, "Raise")) app_raise();
    else if (!strcmp(n, "Next")) app_next();
    else if (!strcmp(n, "Previous")) app_prev();
    else if (!strcmp(n, "PlayPause")) app_toggle();
    else if (!strcmp(n, "Play")) { if (st == P_PAUSED || st == P_STOPPED) app_toggle(); }
    else if (!strcmp(n, "Pause") || !strcmp(n, "Stop")) player_pause(TRUE);
    else if (!strcmp(n, "Seek")) { g_variant_get(a, "(x)", &x); player_seek(player_pos() + x / 1e6); mpris_seeked(); }
    else if (!strcmp(n, "SetPosition")) {
        const char *path; char *cur = track_path(app_current());
        g_variant_get(a, "(&ox)", &path, &x);
        if (!strcmp(path, cur) && x >= 0) { player_seek(x / 1e6); mpris_seeked(); }
        g_free(cur);
    } else if (!strcmp(n, "Quit")) app_quit();
    g_object_unref(inv);
}
void mpris_init(GDBusConnection *c) {
    static const GDBusInterfaceVTable vt = { method, get, set, { 0 } };
    if (!(bus = c)) return;
    GDBusNodeInfo *n = g_dbus_node_info_new_for_xml(xml, NULL);
    for (int i = 0; n->interfaces[i]; i++) g_dbus_connection_register_object(bus, PATH, n->interfaces[i], &vt, NULL, NULL, NULL);
    g_dbus_node_info_unref(n);
    g_bus_own_name_on_connection(bus, "org.mpris.MediaPlayer2.pipit", 0, NULL, NULL, NULL, NULL);
}
void mpris_update(void) {
    if (!bus) return;
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&b, "{sv}", "PlaybackStatus", g_variant_new_string(status()));
    g_variant_builder_add(&b, "{sv}", "Metadata", metadata());
    g_variant_builder_add(&b, "{sv}", "Volume", g_variant_new_double(app_get_volume()));
    g_dbus_connection_emit_signal(bus, NULL, PATH, "org.freedesktop.DBus.Properties", "PropertiesChanged",
        g_variant_new("(sa{sv}as)", PLAYER, &b, NULL), NULL);
}
void mpris_seeked(void) {
    if (bus) g_dbus_connection_emit_signal(bus, NULL, PATH, PLAYER, "Seeked",
        g_variant_new("(x)", (gint64)(player_pos() * G_USEC_PER_SEC)), NULL);
}
