#include "pipit.h"
#include <glib/gstdio.h>
#include <gtk/gtk.h>
#include "blur.h"
#include <malloc.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <turbojpeg.h>
#include <unistd.h>

#define THUMB 40
#define ART 52
#define RECENT_MAX 100
#define PAGE 100   /* list rows built at a time; the rest follow on scroll */

/* ================= state ================= */
typedef enum { V_SEARCH, V_LIKED, V_RECENT, V_QUEUE, V_PLAYLIST, V_MAKER } View;
typedef enum { R_OFF, R_ALL, R_ONE } Repeat;

static GtkApplication *app;
static GtkWidget *win, *frame, *nav, *entry, *title, *count, *kind_box, *list, *scroller, *empty, *notice, *notice_lbl;
static GtkWidget *art, *now_title, *now_artist, *b_play, *b_like, *b_shuffle, *b_repeat, *b_mute, *seek, *vol, *t_pos, *t_dur;
static GtkWidget *pages, *cover, *b_edit;
static GPtrArray *results, *liked, *recent, *queue, *open_pl;   /* of Track */
static char *open_name, *data_dir;
static View view;
static int cur = -1, fails, query_gen;
static guint limit = PAGE;
static gboolean videos, shuffle, loading_more, seeking, resumed;
static Repeat repeat;
static double volume = 0.8, unmuted = 0.8;
static char *query, *more;
static guint seek_timer, notice_timer, tick_timer;
static GThreadPool *api_pool, *thumb_pool;

static void refresh(void);
static void update_player(void);
static void play_at(int i);

Track *app_current(void) { return cur >= 0 && cur < (int)queue->len ? queue->pdata[cur] : NULL; }

/* ================= storage: one tab-separated line per track ================= */
static char *pl_path(const char *name) {
    char *f = g_strconcat(name, ".tsv", NULL), *p = g_build_filename(data_dir, "playlists", f, NULL);
    g_free(f);
    return p;
}
static char *file(const char *name) { return g_build_filename(data_dir, name, NULL); }
static GPtrArray *load(char *path) {
    GPtrArray *a = tracks_new();
    char *s = NULL;
    if (g_file_get_contents(path, &s, NULL, NULL)) {
        char **l = g_strsplit(s, "\n", -1);
        for (int i = 0; l[i]; i++) {
            char **f = g_strsplit(l[i], "\t", -1);
            if (g_strv_length(f) == 6) g_ptr_array_add(a, track_new(f[0], f[2], f[3], f[4], f[5], atoi(f[1])));
            g_strfreev(f);
        }
        g_strfreev(l);
    }
    g_free(s); g_free(path);
    return a;
}
static void save_with(GPtrArray *a, char *path, const char *header) {
    GString *s = g_string_new(header);
    for (guint i = 0; i < a->len; i++) {
        Track *t = a->pdata[i];
        char *f[] = { g_strdup(t->title), g_strdup(t->artist), g_strdup(t->album) };
        for (int k = 0; k < 3; k++) g_strdelimit(f[k], "\t\r\n", ' ');
        g_string_append_printf(s, "%s\t%d\t%s\t%s\t%s\t%s\n", t->id, t->dur, f[0], f[1], f[2], t->thumb);
        for (int k = 0; k < 3; k++) g_free(f[k]);
    }
    GError *e = NULL;
    if (!g_file_set_contents(path, s->str, s->len, &e)) { g_warning("save: %s", e->message); g_error_free(e); }
    g_string_free(s, TRUE); g_free(path);
}
static void save(GPtrArray *a, char *path) { save_with(a, path, NULL); }
/* A playlist file starts with "#<tab>icon<tab>colour"; load() skips that line. */
static void pl_look(const char *name, int *icon, int *tint) {
    char *p = pl_path(name), *s = NULL;
    *icon = *tint = 0;
    if (g_file_get_contents(p, &s, NULL, NULL)) sscanf(s, "#\t%d\t%d", icon, tint);
    g_free(s); g_free(p);
}
static void pl_save(const char *name, GPtrArray *a, int icon, int tint) {
    if (icon < 0) pl_look(name, &icon, &tint);
    char *h = g_strdup_printf("#\t%d\t%d\n", icon, tint);
    save_with(a, pl_path(name), h);
    g_free(h);
}
static void settings_load(void) {
    GKeyFile *k = g_key_file_new();
    char *p = file("settings.ini");
    if (g_key_file_load_from_file(k, p, 0, NULL)) {
        volume = CLAMP(g_key_file_get_double(k, "player", "volume", NULL), 0, 1);
        shuffle = g_key_file_get_boolean(k, "player", "shuffle", NULL);
        repeat = CLAMP(g_key_file_get_integer(k, "player", "repeat", NULL), 0, 2);
        cur = g_key_file_get_integer(k, "player", "current", NULL);
        if (volume > 0) unmuted = volume;
    }
    g_free(p); g_key_file_free(k);
}
static void settings_save(void) {
    GKeyFile *k = g_key_file_new();
    char *p = file("settings.ini");
    g_key_file_set_double(k, "player", "volume", volume);
    g_key_file_set_boolean(k, "player", "shuffle", shuffle);
    g_key_file_set_integer(k, "player", "repeat", repeat);
    g_key_file_set_integer(k, "player", "current", cur);
    g_key_file_save_to_file(k, p, NULL);
    g_free(p); g_key_file_free(k);
}
static int index_of(GPtrArray *a, const char *id) {
    for (guint i = 0; i < a->len; i++) if (!strcmp(((Track *)a->pdata[i])->id, id)) return i;
    return -1;
}

/* ================= icons, drawn directly so no SVG loader is needed ================= */
typedef enum { I_SEARCH, I_HEART, I_HEARTED, I_CLOCK, I_QUEUE, I_LIST, I_PLUS, I_PREV, I_NEXT, I_PLAY, I_PAUSE,
               I_WAIT, I_SHUFFLE, I_REPEAT, I_REPEAT1, I_VOLUME, I_MUTE, I_MORE, I_CLOSE, I_MIN, I_MAX,
               I_BIRD, I_EDIT, I_CHECK, I_UP, I_DOWN, I_NOTE, I_MOON, I_BOLT, I_LEAF, I_CUP, I_PHONES, I_STAR } Icon;
/* What a playlist can look like. Files store indexes, so only ever append. */
static const Icon LOOK[] = { I_LIST, I_NOTE, I_PHONES, I_STAR, I_MOON, I_BOLT, I_LEAF, I_CUP };
static const char *LOOK_NAME[] = { "List", "Note", "Headphones", "Star", "Moon", "Lightning", "Leaf", "Cup" };
static const double TINT[][3] = { { .93, .68, .22 }, { .91, .42, .36 }, { .85, .42, .68 }, { .58, .47, .90 }, { .28, .58, .92 }, { .16, .68, .62 } };
static const char *TINT_NAME[] = { "Amber", "Coral", "Pink", "Violet", "Blue", "Teal" };
#define LOOKS ((int)G_N_ELEMENTS(LOOK))
#define TINTS ((int)G_N_ELEMENTS(TINT))
static void tri(cairo_t *c, double x1, double y1, double x2, double y2, double x3, double y3) {
    cairo_move_to(c, x1, y1); cairo_line_to(c, x2, y2); cairo_line_to(c, x3, y3); cairo_close_path(c);
}
static void line(cairo_t *c, double x1, double y1, double x2, double y2) { cairo_move_to(c, x1, y1); cairo_line_to(c, x2, y2); }
static void glyph(cairo_t *c, Icon k);
static gboolean icon_draw(GtkWidget *w, cairo_t *c, gpointer u) {
    Icon k = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(w), "icon")); (void)u;
    int tint = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(w), "tint")); /* index + 1 */
    GdkRGBA col;
    GtkStyleContext *sc = gtk_widget_get_style_context(w);
    gtk_style_context_get_color(sc, gtk_style_context_get_state(sc), &col);
    if (tint) cairo_set_source_rgb(c, TINT[tint - 1][0], TINT[tint - 1][1], TINT[tint - 1][2]);
    else gdk_cairo_set_source_rgba(c, &col);
    double s = MIN(gtk_widget_get_allocated_width(w), gtk_widget_get_allocated_height(w)) / 24.0;
    cairo_translate(c, (gtk_widget_get_allocated_width(w) - 24 * s) / 2, (gtk_widget_get_allocated_height(w) - 24 * s) / 2);
    cairo_scale(c, s, s);
    glyph(c, k);
    return FALSE;
}
static void glyph(cairo_t *c, Icon k) { /* in a 24 x 24 box, in the current colour */
    cairo_set_line_width(c, 1.9);
    cairo_set_line_cap(c, CAIRO_LINE_CAP_ROUND); cairo_set_line_join(c, CAIRO_LINE_JOIN_ROUND);
    switch (k) {
    case I_SEARCH: cairo_arc(c, 10.5, 10.5, 6, 0, 2 * G_PI); line(c, 15, 15, 20, 20); break;
    case I_HEART: case I_HEARTED:
        cairo_move_to(c, 12, 20);
        cairo_curve_to(c, 1, 12.5, 4, 4.5, 8.2, 4.5); cairo_curve_to(c, 10.3, 4.5, 11.5, 6, 12, 7.2);
        cairo_curve_to(c, 12.5, 6, 13.7, 4.5, 15.8, 4.5); cairo_curve_to(c, 20, 4.5, 23, 12.5, 12, 20);
        cairo_close_path(c);
        if (k == I_HEARTED) cairo_fill_preserve(c);
        break;
    case I_CLOCK: cairo_arc(c, 12, 12, 8, 0, 2 * G_PI); cairo_new_sub_path(c); cairo_move_to(c, 12, 7.5); cairo_line_to(c, 12, 12); cairo_line_to(c, 15, 14); break;
    case I_QUEUE: line(c, 4, 6, 20, 6); line(c, 4, 12, 12, 12); line(c, 4, 18, 12, 18); cairo_stroke(c); tri(c, 16, 11, 21, 15, 16, 19); cairo_fill(c); break;
    case I_LIST: for (int i = 6; i <= 18; i += 6) { line(c, 4, i, 4.1, i); line(c, 9, i, 20, i); } break;
    case I_PLUS: line(c, 12, 5, 12, 19); line(c, 5, 12, 19, 12); break;
    case I_PREV: tri(c, 19, 5.5, 9, 12, 19, 18.5); cairo_fill_preserve(c); cairo_stroke(c); line(c, 5.5, 5.5, 5.5, 18.5); break;
    case I_NEXT: tri(c, 5, 5.5, 15, 12, 5, 18.5); cairo_fill_preserve(c); cairo_stroke(c); line(c, 18.5, 5.5, 18.5, 18.5); break;
    case I_PLAY: tri(c, 8, 5, 19, 12, 8, 19); cairo_fill_preserve(c); break;
    case I_PAUSE: cairo_set_line_width(c, 4); line(c, 8, 6.5, 8, 17.5); line(c, 16, 6.5, 16, 17.5); break;
    case I_WAIT: for (int i = 6; i <= 18; i += 6) { cairo_new_sub_path(c); cairo_arc(c, i, 12, 1.7, 0, 2 * G_PI); } cairo_fill(c); break;
    case I_SHUFFLE:
        cairo_move_to(c, 3, 7); cairo_curve_to(c, 11, 7, 12, 17, 20, 17); line(c, 17, 14, 20, 17); cairo_line_to(c, 17, 20);
        cairo_move_to(c, 3, 17); cairo_curve_to(c, 11, 17, 12, 7, 20, 7); line(c, 17, 4, 20, 7); cairo_line_to(c, 17, 10); break;
    case I_REPEAT: case I_REPEAT1:
        cairo_move_to(c, 4, 11); cairo_curve_to(c, 4, 7.5, 5.5, 7, 8, 7); cairo_line_to(c, 19, 7); line(c, 16.5, 4, 19.5, 7); cairo_line_to(c, 16.5, 10);
        cairo_move_to(c, 20, 13); cairo_curve_to(c, 20, 16.5, 18.5, 17, 16, 17); cairo_line_to(c, 5, 17); line(c, 7.5, 14, 4.5, 17); cairo_line_to(c, 7.5, 20);
        if (k == I_REPEAT1) { cairo_stroke(c); cairo_arc(c, 12, 12, 2, 0, 2 * G_PI); cairo_fill(c); }
        break;
    case I_VOLUME: case I_MUTE:
        cairo_move_to(c, 4, 10); cairo_line_to(c, 7, 10); cairo_line_to(c, 11, 6); cairo_line_to(c, 11, 18); cairo_line_to(c, 7, 14); cairo_line_to(c, 4, 14); cairo_close_path(c);
        cairo_fill_preserve(c); cairo_stroke(c);
        if (k == I_MUTE) { line(c, 15, 9.5, 20, 14.5); line(c, 20, 9.5, 15, 14.5); }
        else { cairo_arc(c, 11, 12, 4.5, -0.8, 0.8); cairo_new_sub_path(c); cairo_arc(c, 11, 12, 8.5, -0.8, 0.8); }
        break;
    case I_BIRD:
        cairo_scale(c, 24 / 46.0, 24 / 46.0); cairo_translate(c, -10.5, -9);
        cairo_move_to(c, 12, 45); cairo_line_to(c, 25, 33); cairo_curve_to(c, 25, 21, 33, 15, 41, 17); cairo_curve_to(c, 46, 18, 48, 21, 49, 24);
        cairo_line_to(c, 55, 27); cairo_line_to(c, 48, 30); cairo_curve_to(c, 47, 43, 37, 49, 26, 46); cairo_close_path(c);
        cairo_new_sub_path(c); cairo_arc_negative(c, 42, 23.5, 2.2, 2 * G_PI, 0); /* the eye is a hole */
        cairo_set_fill_rule(c, CAIRO_FILL_RULE_EVEN_ODD); cairo_fill(c);
        cairo_set_operator(c, CAIRO_OPERATOR_DEST_OUT); cairo_set_line_width(c, 3);
        cairo_move_to(c, 27, 37); cairo_curve_to(c, 33, 38, 38, 35, 40, 29); break;
    case I_EDIT: cairo_move_to(c, 5, 19); cairo_line_to(c, 6, 15); cairo_line_to(c, 16, 5); cairo_line_to(c, 19, 8); cairo_line_to(c, 9, 18); cairo_close_path(c); break;
    case I_CHECK: cairo_set_line_width(c, 2.4); cairo_move_to(c, 5, 12.5); cairo_line_to(c, 10, 17.5); cairo_line_to(c, 19, 7); break;
    case I_UP: cairo_move_to(c, 6, 15); cairo_line_to(c, 12, 9); cairo_line_to(c, 18, 15); break;
    case I_DOWN: cairo_move_to(c, 6, 9); cairo_line_to(c, 12, 15); cairo_line_to(c, 18, 9); break;
    case I_NOTE: line(c, 10, 17, 10, 5); cairo_line_to(c, 18, 4); cairo_line_to(c, 18, 15); cairo_stroke(c);
        cairo_arc(c, 7.5, 17.5, 2.7, 0, 2 * G_PI); cairo_new_sub_path(c); cairo_arc(c, 15.5, 15.5, 2.7, 0, 2 * G_PI); cairo_fill(c); break;
    case I_MOON: cairo_arc(c, 12, 12, 8, 0.1, 4.4); cairo_curve_to(c, 8, 10, 13, 16, 19.96, 12.8); cairo_close_path(c); cairo_fill_preserve(c); break;
    case I_BOLT: cairo_move_to(c, 13.5, 3.5); cairo_line_to(c, 6, 13.5); cairo_line_to(c, 11.5, 13.5); cairo_line_to(c, 10.5, 20.5); cairo_line_to(c, 18, 10.5); cairo_line_to(c, 12.5, 10.5); cairo_close_path(c); cairo_fill_preserve(c); break;
    case I_LEAF: cairo_move_to(c, 19, 5); cairo_curve_to(c, 6, 4, 3, 12, 8, 17); cairo_curve_to(c, 14, 20, 20, 16, 19, 5); cairo_close_path(c); line(c, 4.5, 20, 14, 10); break;
    case I_CUP: cairo_move_to(c, 5, 9); cairo_line_to(c, 16, 9); cairo_line_to(c, 16, 14); cairo_curve_to(c, 16, 21, 5, 21, 5, 14); cairo_close_path(c);
        cairo_move_to(c, 16, 10.5); cairo_curve_to(c, 21, 10, 21, 15.5, 16, 15); line(c, 8.5, 3.5, 8.5, 6); line(c, 12.5, 3.5, 12.5, 6); break;
    case I_PHONES: cairo_arc(c, 12, 12.5, 7.5, G_PI, 2 * G_PI); cairo_stroke(c); cairo_set_line_width(c, 4); line(c, 5.6, 14.5, 5.6, 17.5); line(c, 18.4, 14.5, 18.4, 17.5); break;
    case I_STAR: for (int i = 0; i < 10; i++) { double a = -G_PI / 2 + i * G_PI / 5, q = i % 2 ? 3.7 : 8.5; cairo_line_to(c, 12 + q * cos(a), 12.6 + q * sin(a)); }
        cairo_close_path(c); cairo_fill_preserve(c); break;
    case I_CLOSE: cairo_set_line_width(c, 3.4); line(c, 5, 5, 19, 19); line(c, 19, 5, 5, 19); break;
    case I_MIN: cairo_set_line_width(c, 3.4); line(c, 4, 12, 20, 12); break;
    case I_MAX: cairo_set_line_width(c, 3.4); cairo_rectangle(c, 5, 5, 14, 14); break;
    case I_MORE: for (int i = 6; i <= 18; i += 6) { cairo_new_sub_path(c); cairo_arc(c, 12, i, 1.5, 0, 2 * G_PI); } cairo_fill(c); break;
    }
    cairo_stroke(c);
}
/* Playlist cover: a glossy coloured tile with its icon. */
static gboolean cover_draw(GtkWidget *w, cairo_t *c, gpointer u) {
    double px = GPOINTER_TO_INT(u), r = px * 0.26;
    int look = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(w), "look")), tint = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(w), "tint"));
    const double *t = TINT[CLAMP(tint, 0, TINTS - 1)];
    cairo_arc(c, px - r, r, r, -G_PI / 2, 0); cairo_arc(c, px - r, px - r, r, 0, G_PI / 2);
    cairo_arc(c, r, px - r, r, G_PI / 2, G_PI); cairo_arc(c, r, r, r, G_PI, 1.5 * G_PI);
    cairo_close_path(c);
    cairo_pattern_t *g = cairo_pattern_create_linear(0, 0, px * 0.4, px);
    cairo_pattern_add_color_stop_rgb(g, 0, t[0] + (1 - t[0]) * .3, t[1] + (1 - t[1]) * .3, t[2] + (1 - t[2]) * .3);
    cairo_pattern_add_color_stop_rgb(g, 1, t[0] * .72, t[1] * .72, t[2] * .72);
    cairo_set_source(c, g); cairo_fill(c); cairo_pattern_destroy(g);
    cairo_translate(c, px * .22, px * .22); cairo_scale(c, px * .56 / 24, px * .56 / 24);
    cairo_set_source_rgb(c, 1, 1, 1);
    glyph(c, LOOK[CLAMP(look, 0, LOOKS - 1)]);
    return FALSE;
}
static GtkWidget *cover_new(int px) {
    GtkWidget *w = gtk_drawing_area_new();
    gtk_widget_set_size_request(w, px, px);
    gtk_widget_set_valign(w, GTK_ALIGN_CENTER);
    g_signal_connect(w, "draw", G_CALLBACK(cover_draw), GINT_TO_POINTER(px));
    return w;
}
static void cover_set(GtkWidget *w, int look, int tint) {
    g_object_set_data(G_OBJECT(w), "look", GINT_TO_POINTER(look));
    g_object_set_data(G_OBJECT(w), "tint", GINT_TO_POINTER(tint));
    gtk_widget_queue_draw(w);
}
static GtkWidget *icon_new(Icon k, int size) {
    GtkWidget *w = gtk_drawing_area_new();
    gtk_widget_set_size_request(w, size, size);
    gtk_widget_set_halign(w, GTK_ALIGN_CENTER); gtk_widget_set_valign(w, GTK_ALIGN_CENTER);
    g_object_set_data(G_OBJECT(w), "icon", GINT_TO_POINTER(k));
    g_signal_connect(w, "draw", G_CALLBACK(icon_draw), NULL);
    return w;
}
static void css(GtkWidget *w, const char *cls, gboolean on) {
    GtkStyleContext *c = gtk_widget_get_style_context(w);
    if (on) gtk_style_context_add_class(c, cls); else gtk_style_context_remove_class(c, cls);
}
static void set_tip(GtkWidget *w, const char *tip) {
    gtk_widget_set_tooltip_text(w, tip);
    atk_object_set_name(gtk_widget_get_accessible(w), tip);
}
static GtkWidget *button(Icon k, int size, const char *tip, GCallback cb, gpointer u) {
    GtkWidget *b = gtk_button_new();
    gtk_container_add(GTK_CONTAINER(b), icon_new(k, size));
    gtk_button_set_relief(GTK_BUTTON(b), GTK_RELIEF_NONE);
    gtk_widget_set_valign(b, GTK_ALIGN_CENTER);
    set_tip(b, tip);
    css(b, "icon", TRUE);
    g_signal_connect(b, "clicked", cb, u);
    return b;
}
static void set_icon(GtkWidget *b, Icon k, const char *tip) {
    GtkWidget *i = gtk_bin_get_child(GTK_BIN(b));
    if (GPOINTER_TO_INT(g_object_get_data(G_OBJECT(i), "icon")) == (int)k) return;
    g_object_set_data(G_OBJECT(i), "icon", GINT_TO_POINTER(k));
    set_tip(b, tip);
    gtk_widget_queue_draw(i);
}
static GtkWidget *label(const char *text, const char *cls) {
    GtkWidget *l = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(l), 0);
    gtk_label_set_ellipsize(GTK_LABEL(l), PANGO_ELLIPSIZE_END);
    if (cls) css(l, cls, TRUE);
    return l;
}
static char *mmss(int s) {
    return s >= 3600 ? g_strdup_printf("%d:%02d:%02d", s / 3600, s / 60 % 60, s % 60) : g_strdup_printf("%d:%02d", s / 60, s % 60);
}

/* ================= notices ================= */
static gboolean notice_hide(gpointer u) { (void)u; notice_timer = 0; gtk_revealer_set_reveal_child(GTK_REVEALER(notice), FALSE); return FALSE; }
static void say(const char *msg) {
    gtk_label_set_text(GTK_LABEL(notice_lbl), msg);
    gtk_revealer_set_reveal_child(GTK_REVEALER(notice), TRUE);
    if (notice_timer) g_source_remove(notice_timer);
    notice_timer = g_timeout_add_seconds(5, notice_hide, NULL);
}

/* ================= cover art ================= */
typedef struct { GWeakRef w; char *url; int px, scale; GdkPixbuf *pb; } Thumb;
static void thumb_free(Thumb *t) { g_weak_ref_clear(&t->w); g_clear_object(&t->pb); g_free(t->url); g_free(t); }
static gboolean thumb_done(gpointer p) {
    Thumb *t = p;
    GtkWidget *w = g_weak_ref_get(&t->w);
    if (w) {
        if (t->pb && !g_strcmp0(g_object_get_data(G_OBJECT(w), "url"), t->url)) {
            cairo_surface_t *s = gdk_cairo_surface_create_from_pixbuf(t->pb, t->scale, NULL);
            g_object_set_data_full(G_OBJECT(w), "art", s, (GDestroyNotify)cairo_surface_destroy);
            gtk_widget_queue_draw(w);
        }
        g_object_unref(w);
    }
    thumb_free(t);
    return FALSE;
}
static void thumb_work(gpointer p, gpointer u) {
    Thumb *t = p; (void)u;
    GtkWidget *w = g_weak_ref_get(&t->w); /* skip rows that are already gone */
    if (!w) { g_idle_add(thumb_done, t); return; }
    GByteArray *b = g_byte_array_new();
    /* Google image links carry their size: ask for exactly the pixels needed. */
    const char *eq = strstr(t->url, "=w");
    char *url = eq ? g_strdup_printf("%.*s=w%d-h%d-l85-rj", (int)(eq - t->url), t->url, t->px, t->px) : g_strdup(t->url);
    if (http_get(url, NULL, FALSE, NULL, 0, b) == 200) {
        tjhandle h = tjInitDecompress();
        int W, H, sub, cs;
        if (h && !tjDecompressHeader3(h, b->data, b->len, &W, &H, &sub, &cs) && W > 0 && H > 0 && W <= 2048 && H <= 2048) {
            GdkPixbuf *full = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, W, H);
            if (full && !tjDecompress2(h, b->data, b->len, gdk_pixbuf_get_pixels(full), W, gdk_pixbuf_get_rowstride(full), H, TJPF_RGB, 0)) {
                double k = (double)t->px / MIN(W, H); /* centre-crop to a square */
                t->pb = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, t->px, t->px);
                gdk_pixbuf_scale(full, t->pb, 0, 0, t->px, t->px, (t->px - W * k) / 2, (t->px - H * k) / 2, k, k, GDK_INTERP_BILINEAR);
            }
            g_clear_object(&full);
        }
        if (h) tjDestroy(h);
    }
    g_free(url); g_byte_array_unref(b);
    /* The last reference must drop on the main thread. */
    g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, G_SOURCE_FUNC(gtk_false), w, g_object_unref);
    g_idle_add(thumb_done, t);
}
static gboolean thumb_draw(GtkWidget *w, cairo_t *c, gpointer u) {
    int px = GPOINTER_TO_INT(u);
    const char *url = g_object_get_data(G_OBJECT(w), "url");
    if (url && *url && !g_object_get_data(G_OBJECT(w), "asked")) { /* loads only once visible */
        g_object_set_data(G_OBJECT(w), "asked", GINT_TO_POINTER(1));
        Thumb *t = g_new0(Thumb, 1);
        g_weak_ref_init(&t->w, w);
        t->url = g_strdup(url); t->scale = gtk_widget_get_scale_factor(w); t->px = px * t->scale;
        g_thread_pool_push(thumb_pool, t, NULL);
    }
    double r = 5;
    cairo_new_sub_path(c);
    cairo_arc(c, px - r, r, r, -G_PI / 2, 0); cairo_arc(c, px - r, px - r, r, 0, G_PI / 2);
    cairo_arc(c, r, px - r, r, G_PI / 2, G_PI); cairo_arc(c, r, r, r, G_PI, 1.5 * G_PI);
    cairo_close_path(c);
    cairo_surface_t *s = g_object_get_data(G_OBJECT(w), "art");
    if (s) cairo_set_source_surface(c, s, 0, 0);
    else cairo_set_source_rgba(c, 0.5, 0.5, 0.5, 0.18);
    cairo_fill(c);
    return FALSE;
}
static void thumb_set(GtkWidget *w, const char *url) {
    if (!g_strcmp0(g_object_get_data(G_OBJECT(w), "url"), url)) return;
    g_object_set_data_full(G_OBJECT(w), "url", g_strdup(url), g_free);
    g_object_set_data(G_OBJECT(w), "asked", NULL);
    g_object_set_data(G_OBJECT(w), "art", NULL);
    gtk_widget_queue_draw(w);
}
static GtkWidget *thumb_new(int px) {
    GtkWidget *w = gtk_drawing_area_new();
    gtk_widget_set_size_request(w, px, px);
    gtk_widget_set_valign(w, GTK_ALIGN_CENTER);
    g_signal_connect(w, "draw", G_CALLBACK(thumb_draw), GINT_TO_POINTER(px));
    return w;
}

/* ================= background API calls ================= */
typedef struct { char *q, *id, *more; gboolean videos, append, maker; int gen; GPtrArray *res; } Job;
static void queue_save(void) { save(queue, file("queue.tsv")); }
static void prefetch_next(void) {
    int n = cur + 1;
    if (repeat == R_ONE || !queue->len) return;
    if (n >= (int)queue->len) { if (repeat != R_ALL) return; n = 0; }
    if (n != cur) player_prefetch(((Track *)queue->pdata[n])->id);
}
static void maker_results(GPtrArray *res, int gen);
static gboolean job_done(gpointer p) {
    Job *j = p;
    if (j->maker) maker_results(j->res, j->gen);
    else if (j->id) { /* radio: only if that song is still the end of the queue */
        Track *t = app_current();
        if (j->res && t && !strcmp(t->id, j->id) && cur == (int)queue->len - 1) {
            for (guint i = 0; i < j->res->len; i++) {
                Track *n = j->res->pdata[i];
                if (index_of(queue, n->id) < 0) g_ptr_array_add(queue, track_ref(n));
            }
            queue_save(); prefetch_next();
            if (view == V_QUEUE) refresh();
            if (player_state() == P_STOPPED && resumed && cur + 1 < (int)queue->len) play_at(cur + 1);
        }
    } else if (j->gen == query_gen) {
        loading_more = FALSE;
        if (j->res) {
            if (!j->append) g_ptr_array_set_size(results, 0);
            for (guint i = 0; i < j->res->len; i++) g_ptr_array_add(results, track_ref(j->res->pdata[i]));
            g_free(more); more = g_steal_pointer(&j->more);
        } else say("Search failed. Check your connection.");
        if (view == V_SEARCH) refresh();
    }
    if (j->res) g_ptr_array_unref(j->res);
    g_free(j->q); g_free(j->id); g_free(j->more); g_free(j);
    malloc_trim(0);
    return FALSE;
}
static void job_work(gpointer p, gpointer u) {
    Job *j = p; (void)u;
    j->res = j->id ? yt_radio(j->id) : yt_search(j->q, j->videos, &j->more);
    g_idle_add(job_done, j);
}
static void radio(void) {
    Track *t = app_current();
    if (!t) return;
    Job *j = g_new0(Job, 1);
    j->id = g_strdup(t->id);
    g_thread_pool_push(api_pool, j, NULL);
}
static void search(gboolean append) {
    if (!query || !*query || (append && (!more || loading_more))) return;
    Job *j = g_new0(Job, 1);
    j->q = g_strdup(query); j->videos = videos; j->append = append;
    j->gen = append ? query_gen : ++query_gen;
    loading_more = TRUE;
    if (append) j->more = g_strdup(more);
    else { g_ptr_array_set_size(results, 0); g_clear_pointer(&more, g_free); if (view == V_SEARCH) refresh(); }
    g_thread_pool_push(api_pool, j, NULL);
}

/* ================= playback ================= */
static void play_at(int i) {
    if (i < 0 || i >= (int)queue->len) return;
    cur = i; resumed = TRUE;
    Track *t = queue->pdata[i];
    player_load(t->id, FALSE);
    int old = index_of(recent, t->id);
    track_ref(t);
    if (old >= 0) g_ptr_array_remove_index(recent, old);
    g_ptr_array_insert(recent, 0, t);
    if (recent->len > RECENT_MAX) g_ptr_array_set_size(recent, RECENT_MAX);
    save(recent, file("recent.tsv"));
    if (cur == (int)queue->len - 1 && repeat == R_OFF) radio();
}
/* Library lists play in order; a search result plays alone and radio carries on from it. */
static void shuffle_rest(void) {
    for (int i = (int)queue->len - 1; i > cur + 1; i--) {
        int k = g_random_int_range(cur + 1, i + 1);
        gpointer t = queue->pdata[i]; queue->pdata[i] = queue->pdata[k]; queue->pdata[k] = t;
    }
}
static void play_from(GPtrArray *src, int i) {
    if (src == queue) { play_at(i); return; }
    GPtrArray *q = tracks_new();
    if (src == results) { g_ptr_array_add(q, track_ref(src->pdata[i])); i = 0; }
    else for (guint k = 0; k < src->len; k++) g_ptr_array_add(q, track_ref(src->pdata[k]));
    g_ptr_array_unref(queue); queue = q;
    cur = i;
    if (shuffle && queue->len > 1) {
        gpointer t = queue->pdata[0]; queue->pdata[0] = queue->pdata[cur]; queue->pdata[cur] = t;
        cur = 0;
        shuffle_rest();
    }
    queue_save();
    play_at(cur);
}
void app_next(void) {
    if (cur + 1 < (int)queue->len) play_at(cur + 1);
    else if (repeat == R_ALL && queue->len) play_at(0);
    else if (queue->len) { player_stop(); radio(); } /* job_done starts the next song */
}
void app_prev(void) {
    if (player_pos() > 3 || cur <= 0) { player_seek(0); mpris_seeked(); } else play_at(cur - 1);
}
void app_toggle(void) {
    PState s = player_state();
    if (s == P_PLAYING) player_pause(TRUE);
    else if (s == P_PAUSED || s == P_LOADING) player_pause(FALSE);
    else if (queue->len) play_at(MAX(cur, 0));
}
void app_raise(void) { gtk_window_present(GTK_WINDOW(win)); }
void app_quit(void) { gtk_widget_destroy(win); }
double app_get_volume(void) { return volume; }
void app_set_volume(double v) {
    volume = v;
    if (v > 0) unmuted = v;
    player_volume(v);
    if (fabs(gtk_range_get_value(GTK_RANGE(vol)) - v) > 0.001) gtk_range_set_value(GTK_RANGE(vol), v);
    set_icon(b_mute, v > 0 ? I_VOLUME : I_MUTE, v > 0 ? "Mute (M)" : "Unmute (M)");
    mpris_update();
}
static void on_changed(void) {
    static int last = -1;
    PState s = player_state();
    if (s == P_PLAYING && last != P_PLAYING && last != P_PAUSED) { fails = 0; prefetch_next(); }
    last = s;
    update_player();
}
static void on_ended(void) { if (repeat == R_ONE) play_at(cur); else app_next(); }
static void on_failed(const char *msg) {
    Track *t = app_current();
    char *s = g_strdup_printf("Skipped \xe2\x80\x9c%s\xe2\x80\x9d: %s", t ? t->title : "track", msg);
    say(s); g_free(s);
    if (++fails < 3 && cur + 1 < (int)queue->len) play_at(cur + 1);
}

/* ================= player bar ================= */
static void set_text(GtkWidget *l, const char *s) { if (strcmp(gtk_label_get_text(GTK_LABEL(l)), s)) gtk_label_set_text(GTK_LABEL(l), s); }
static gboolean tick(gpointer u) {
    (void)u;
    Track *t = app_current();
    double p = player_pos();
    if (!seeking) {
        gtk_range_set_value(GTK_RANGE(seek), p);
        char *a = mmss(t ? (int)MIN(p, t->dur > 0 ? t->dur : p) : 0); set_text(t_pos, a); g_free(a);
    }
    if (player_state() == P_PLAYING) return TRUE;
    tick_timer = 0;
    return FALSE;
}
static void mark_rows(void) {
    Track *t = app_current();
    GList *rows = gtk_container_get_children(GTK_CONTAINER(list));
    for (GList *l = rows; l; l = l->next) {
        Track *r = g_object_get_data(l->data, "track");
        gboolean on = t && r && (view == V_QUEUE ? gtk_list_box_row_get_index(l->data) == cur : !strcmp(r->id, t->id));
        css(l->data, "playing", on);
    }
    g_list_free(rows);
}
static void update_player(void) {
    Track *t = app_current();
    PState s = player_state();
    gboolean like = t && index_of(liked, t->id) >= 0;
    set_text(now_title, t ? t->title : "Nothing playing");
    set_text(now_artist, t ? t->artist : "Pick a song to begin");
    gtk_window_set_title(GTK_WINDOW(win), t && s != P_STOPPED ? t->title : "Pipit");
    thumb_set(art, t ? t->thumb : "");
    set_icon(b_play, s == P_LOADING ? I_WAIT : s == P_PLAYING ? I_PAUSE : I_PLAY, s == P_LOADING ? "Loading" : s == P_PLAYING ? "Pause (Space)" : "Play (Space)");
    set_icon(b_like, like ? I_HEARTED : I_HEART, like ? "Remove from Liked" : "Add to Liked");
    css(b_like, "on", like); css(b_shuffle, "on", shuffle); css(b_repeat, "on", repeat != R_OFF);
    set_icon(b_repeat, repeat == R_ONE ? I_REPEAT1 : I_REPEAT, repeat == R_ONE ? "Repeating one" : "Repeat");
    gtk_widget_set_sensitive(b_like, t != NULL);
    gtk_widget_set_sensitive(seek, t && s != P_STOPPED);
    gtk_range_set_range(GTK_RANGE(seek), 0, t && t->dur > 0 ? t->dur : 1);
    char *d = mmss(t ? t->dur : 0); set_text(t_dur, d); g_free(d);
    tick(NULL);
    if (s == P_PLAYING && !tick_timer) tick_timer = g_timeout_add(500, tick, NULL);
    mark_rows();
    mpris_update();
}
static gboolean seek_commit(gpointer u) {
    (void)u; seek_timer = 0; seeking = FALSE;
    player_seek(gtk_range_get_value(GTK_RANGE(seek)));
    mpris_seeked();
    return FALSE;
}
static gboolean on_seek(GtkRange *r, GtkScrollType st, double v, gpointer u) { /* waits for the drag to settle */
    (void)st; (void)u;
    seeking = TRUE;
    v = CLAMP(v, 0, gtk_adjustment_get_upper(gtk_range_get_adjustment(r)));
    gtk_range_set_value(r, v);
    char *a = mmss(v); set_text(t_pos, a); g_free(a);
    if (seek_timer) g_source_remove(seek_timer);
    seek_timer = g_timeout_add(180, seek_commit, NULL);
    return TRUE;
}
static void on_vol(GtkRange *r, gpointer u) { (void)u; if (fabs(gtk_range_get_value(r) - volume) > 0.001) app_set_volume(gtk_range_get_value(r)); }
static void on_mute(void) { app_set_volume(volume > 0 ? 0 : unmuted); }
static void on_shuffle(void) {
    shuffle = !shuffle;
    if (shuffle) { shuffle_rest(); queue_save(); prefetch_next(); if (view == V_QUEUE) refresh(); }
    update_player();
}
static void on_repeat(void) { repeat = (repeat + 1) % 3; update_player(); }

/* ================= library ================= */
static void toggle_like(Track *t) {
    int i = index_of(liked, t->id);
    if (i >= 0) g_ptr_array_remove_index(liked, i); else g_ptr_array_insert(liked, 0, track_ref(t));
    save(liked, file("liked.tsv"));
}
static void on_like_now(void) {
    Track *t = app_current();
    if (!t) return;
    toggle_like(t); update_player(); refresh();
}
static GPtrArray *shown(void) {
    return view == V_LIKED ? liked : view == V_RECENT ? recent : view == V_QUEUE ? queue : view == V_PLAYLIST ? open_pl : results;
}
static GPtrArray *playlist_names(void) {
    GPtrArray *a = g_ptr_array_new_with_free_func(g_free);
    char *d = file("playlists");
    GDir *dir = g_dir_open(d, 0, NULL);
    const char *n;
    while (dir && (n = g_dir_read_name(dir))) if (g_str_has_suffix(n, ".tsv")) g_ptr_array_add(a, g_strndup(n, strlen(n) - 4));
    if (dir) g_dir_close(dir);
    g_free(d);
    g_ptr_array_sort_values(a, (GCompareFunc)g_utf8_collate);
    return a;
}

/* ---------------- row menu ---------------- */
static struct { Track *t; int i; } menu;
static void m_next(void) {
    g_ptr_array_insert(queue, cur + 1, track_ref(menu.t));
    queue_save(); prefetch_next(); if (view == V_QUEUE) refresh();
}
static void m_queue(void) { g_ptr_array_add(queue, track_ref(menu.t)); queue_save(); if (view == V_QUEUE) refresh(); }
static void m_like(void) { toggle_like(menu.t); update_player(); refresh(); }
static void m_add(GtkMenuItem *it, gpointer u) {
    const char *n = g_object_get_data(G_OBJECT(it), "name"); (void)u;
    GPtrArray *a = load(pl_path(n));
    char *s;
    if (index_of(a, menu.t->id) >= 0) s = g_strdup_printf("Already in %s", n);
    else { g_ptr_array_add(a, track_ref(menu.t)); pl_save(n, a, -1, 0); s = g_strdup_printf("Added to %s", n); }
    say(s); g_free(s);
    if (view == V_PLAYLIST && !g_strcmp0(open_name, n)) { g_ptr_array_unref(open_pl); open_pl = a; refresh(); }
    else g_ptr_array_unref(a);
}
static void m_remove(void) {
    GPtrArray *a = shown();
    if (a == results || menu.i < 0 || menu.i >= (int)a->len || a->pdata[menu.i] != menu.t) return;
    if (a == queue && menu.i == cur) { say("That song is playing now"); return; }
    g_ptr_array_remove_index(a, menu.i);
    if (a == queue && menu.i < cur) cur--;
    if (a == open_pl) pl_save(open_name, a, -1, 0);
    else save(a, a == liked ? file("liked.tsv") : a == recent ? file("recent.tsv") : file("queue.tsv"));
    update_player(); refresh();
}
static void maker_open(const char *name, Track *first);
static void m_new(void) { maker_open(NULL, menu.t); }
static GtkWidget *item(GtkWidget *mn, const char *text, GCallback cb) {
    GtkWidget *i = gtk_menu_item_new_with_label(text);
    if (cb) g_signal_connect(i, "activate", cb, NULL);
    gtk_menu_shell_append(GTK_MENU_SHELL(mn), i);
    return i;
}
static void menu_gone(GtkWidget *mn, gpointer u) { (void)u; g_object_ref_sink(mn); g_idle_add_once((GSourceOnceFunc)gtk_widget_destroy, mn); g_object_unref(mn); }
static void menu_select(GtkWidget *row) {
    Track *t = track_ref(g_object_get_data(G_OBJECT(row), "track"));
    track_unref(menu.t);
    menu.t = t; menu.i = gtk_list_box_row_get_index(GTK_LIST_BOX_ROW(row));
}
static void row_menu(GtkWidget *row, const GdkEvent *ev, GtkWidget *anchor) {
    menu_select(row);
    GtkWidget *mn = gtk_menu_new();
    gtk_menu_attach_to_widget(GTK_MENU(mn), win, NULL);
    item(mn, "Play next", G_CALLBACK(m_next));
    item(mn, "Add to queue", G_CALLBACK(m_queue));
    item(mn, index_of(liked, menu.t->id) >= 0 ? "Remove from Liked" : "Add to Liked", G_CALLBACK(m_like));
    GPtrArray *names = playlist_names();
    GtkWidget *sub = gtk_menu_new();
    item(sub, "New playlist\xe2\x80\xa6", G_CALLBACK(m_new));
    for (guint i = 0; i < names->len; i++) {
        GtkWidget *it = item(sub, names->pdata[i], G_CALLBACK(m_add));
        g_object_set_data_full(G_OBJECT(it), "name", g_strdup(names->pdata[i]), g_free);
    }
    gtk_menu_item_set_submenu(GTK_MENU_ITEM(item(mn, "Add to playlist", NULL)), sub);
    g_ptr_array_unref(names);
    if (view != V_SEARCH && view != V_LIKED) item(mn, "Remove from this list", G_CALLBACK(m_remove));
    gtk_widget_show_all(mn);
    g_signal_connect(mn, "selection-done", G_CALLBACK(menu_gone), NULL);
    if (anchor) gtk_menu_popup_at_widget(GTK_MENU(mn), anchor, GDK_GRAVITY_SOUTH_EAST, GDK_GRAVITY_NORTH_EAST, ev);
    else gtk_menu_popup_at_pointer(GTK_MENU(mn), ev);
}

/* ================= list ================= */
static GtkWidget *row_of(GtkWidget *w) { return gtk_widget_get_ancestor(w, GTK_TYPE_LIST_BOX_ROW); }
static void row_like(GtkWidget *b, gpointer u) {
    (void)u;
    Track *t = track_ref(g_object_get_data(G_OBJECT(row_of(b)), "track"));
    toggle_like(t);
    gboolean on = index_of(liked, t->id) >= 0;
    set_icon(b, on ? I_HEARTED : I_HEART, on ? "Remove from Liked" : "Add to Liked");
    css(b, "on", on);
    track_unref(t);
    update_player();
    if (view == V_LIKED) refresh();
}
static void row_more(GtkWidget *b, gpointer u) { (void)u; row_menu(row_of(b), gtk_get_current_event(), b); }
static GtkWidget *row_new(Track *t) {
    GtkWidget *row = gtk_list_box_row_new(), *h = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12), *v = gtk_box_new(GTK_ORIENTATION_VERTICAL, 1);
    GtkWidget *th = thumb_new(THUMB);
    thumb_set(th, t->thumb);
    gtk_container_add(GTK_CONTAINER(row), h);
    gtk_box_pack_start(GTK_BOX(h), th, FALSE, FALSE, 0);
    char *sub = *t->album ? g_strdup_printf("%s  \xc2\xb7  %s", t->artist, t->album) : g_strdup(t->artist);
    gtk_box_pack_start(GTK_BOX(v), label(t->title, "song"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(v), label(sub, "dim"), FALSE, FALSE, 0);
    gtk_widget_set_valign(v, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(h), v, TRUE, TRUE, 0);
    gboolean on = index_of(liked, t->id) >= 0;
    GtkWidget *lk = button(on ? I_HEARTED : I_HEART, 17, on ? "Remove from Liked" : "Add to Liked", G_CALLBACK(row_like), NULL);
    css(lk, "on", on); css(lk, "quiet", TRUE);
    gtk_box_pack_start(GTK_BOX(h), lk, FALSE, FALSE, 0);
    char *d = t->dur ? mmss(t->dur) : g_strdup("");
    GtkWidget *dl = label(d, "time");
    gtk_label_set_xalign(GTK_LABEL(dl), 1); gtk_label_set_width_chars(GTK_LABEL(dl), 6);
    gtk_box_pack_start(GTK_BOX(h), dl, FALSE, FALSE, 0);
    GtkWidget *mb = button(I_MORE, 17, "More", G_CALLBACK(row_more), NULL);
    css(mb, "quiet", TRUE);
    gtk_box_pack_start(GTK_BOX(h), mb, FALSE, FALSE, 0);
    g_object_set_data_full(G_OBJECT(row), "track", track_ref(t), track_unref);
    char *a11y = g_strdup_printf("%s, %s, %s", t->title, t->artist, d);
    atk_object_set_name(gtk_widget_get_accessible(row), a11y);
    g_free(a11y); g_free(d); g_free(sub);
    return row;
}
static void refresh(void) {
    static View last = -1; static char *last_name; static GPtrArray *last_a;
    if (view == V_MAKER) return;
    GPtrArray *a = shown();
    gboolean same = last == view && !g_strcmp0(last_name, open_name) && last_a == a;
    if (!same) limit = PAGE;
    guint n_rows = MIN(a->len, limit);
    GList *rows = gtk_container_get_children(GTK_CONTAINER(list));
    guint have = g_list_length(rows), keep = 0;
    /* Keep the unchanged leading rows, so appending does not rebuild or lose the scroll position. */
    if (same) for (GList *l = rows; l && keep < n_rows && g_object_get_data(l->data, "track") == a->pdata[keep]; l = l->next) keep++;
    GList *l = g_list_nth(rows, keep);
    for (; l; l = l->next) gtk_widget_destroy(l->data);
    g_list_free(rows);
    for (guint i = keep; i < n_rows; i++) {
        GtkWidget *r = row_new(a->pdata[i]);
        gtk_widget_show_all(r);
        gtk_list_box_insert(GTK_LIST_BOX(list), r, -1);
    }
    if (!same) gtk_adjustment_set_value(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroller)), 0);
    last = view; last_a = a; g_free(last_name); last_name = g_strdup(open_name);

    const char *names[] = { "Search", "Liked", "Recent", "Queue", open_name };
    const char *hints[] = { "Search for a song or artist above.", "Tap the heart on any song to keep it here.",
        "Songs you play will show up here.", "The queue is empty.", "Nothing here yet. Use the menu on a song to add it." };
    set_text(title, view == V_SEARCH && query && *query ? query : names[view]);
    char *n = a->len && view != V_SEARCH ? g_strdup_printf(a->len == 1 ? "%u song" : "%u songs", a->len) : g_strdup("");
    set_text(count, n); g_free(n);
    set_text(empty, view == V_SEARCH && loading_more ? "Searching\xe2\x80\xa6" : view == V_SEARCH && query && *query ? "No results." : hints[view]);
    gtk_widget_set_visible(kind_box, view == V_SEARCH);
    gtk_widget_set_visible(cover, view == V_PLAYLIST); gtk_widget_set_visible(b_edit, view == V_PLAYLIST);
    if (view == V_PLAYLIST) { int lk, tn; pl_look(open_name, &lk, &tn); cover_set(cover, lk, tn); }
    mark_rows();
    if (have > keep + 50) malloc_trim(0);
}
static void on_row(GtkListBox *b, GtkListBoxRow *r, gpointer u) { (void)b; (void)u; fails = 0; play_from(shown(), gtk_list_box_row_get_index(r)); if (view == V_QUEUE) refresh(); }
static gboolean on_list_click(GtkWidget *w, GdkEventButton *e, gpointer u) {
    (void)w; (void)u;
    if (e->type != GDK_BUTTON_PRESS || e->button != 3) return FALSE;
    GtkListBoxRow *r = gtk_list_box_get_row_at_y(GTK_LIST_BOX(list), e->y);
    if (r) row_menu(GTK_WIDGET(r), (GdkEvent *)e, NULL);
    return TRUE;
}
static void on_edge(GtkScrolledWindow *s, GtkPositionType p, gpointer u) { 
    (void)s; (void)u;
    if (p != GTK_POS_BOTTOM) return;
    gboolean hidden = shown()->len > limit;
    if (hidden || view == V_SEARCH) limit += PAGE;
    if (hidden) refresh(); else if (view == V_SEARCH) search(TRUE);
}

/* ================= sidebar ================= */
static void nav_fill(void);
static void go(View v, const char *name) {
    view = v;
    if (name != open_name) { g_free(open_name); open_name = g_strdup(name); }
    if (v == V_PLAYLIST) { if (open_pl) g_ptr_array_unref(open_pl); open_pl = load(pl_path(open_name)); }
    GList *rows = gtk_container_get_children(GTK_CONTAINER(nav));
    for (GList *l = rows; l; l = l->next)
        if (GPOINTER_TO_INT(g_object_get_data(l->data, "view")) == (int)v && !g_strcmp0(g_object_get_data(l->data, "name"), open_name))
            gtk_list_box_select_row(GTK_LIST_BOX(nav), l->data);
    g_list_free(rows);
    if (v == V_MAKER) gtk_list_box_unselect_all(GTK_LIST_BOX(nav));
    gtk_stack_set_visible_child_name(GTK_STACK(pages), v == V_MAKER ? "maker" : "list");
    refresh();
}
static void on_nav(GtkListBox *b, GtkListBoxRow *r, gpointer u) {
    (void)b; (void)u;
    char *n = g_strdup(g_object_get_data(G_OBJECT(r), "name"));
    go(GPOINTER_TO_INT(g_object_get_data(G_OBJECT(r), "view")), n);
    g_free(n);
    if (view == V_SEARCH) gtk_widget_grab_focus(entry);
}
static void on_nav_select(GtkListBox *b, GtkListBoxRow *r, gpointer u) { /* arrow keys */
    (void)b; (void)u;
    if (!r) return;
    View v = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(r), "view"));
    char *n = g_strdup(g_object_get_data(G_OBJECT(r), "name"));
    if (v != view || g_strcmp0(n, open_name)) go(v, n);
    g_free(n);
}
static void nav_add(Icon k, const char *text, View v, const char *name, int tint) {
    GtkWidget *r = gtk_list_box_row_new(), *ic = icon_new(k, 17), *h = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 11);
    g_object_set_data(G_OBJECT(ic), "tint", GINT_TO_POINTER(tint));
    gtk_box_pack_start(GTK_BOX(h), ic, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(h), label(text, NULL), TRUE, TRUE, 0);
    gtk_container_add(GTK_CONTAINER(r), h);
    g_object_set_data(G_OBJECT(r), "view", GINT_TO_POINTER(v));
    g_object_set_data_full(G_OBJECT(r), "name", g_strdup(name), g_free);
    gtk_widget_show_all(r);
    gtk_list_box_insert(GTK_LIST_BOX(nav), r, -1);
}
static void nav_fill(void) {
    gtk_container_foreach(GTK_CONTAINER(nav), (GtkCallback)(void (*)(void))gtk_widget_destroy, NULL);
    nav_add(I_SEARCH, "Search", V_SEARCH, NULL, 0);
    nav_add(I_HEART, "Liked", V_LIKED, NULL, 0);
    nav_add(I_CLOCK, "Recent", V_RECENT, NULL, 0);
    nav_add(I_QUEUE, "Queue", V_QUEUE, NULL, 0);
    GPtrArray *a = playlist_names();
    for (guint i = 0; i < a->len; i++) {
        int lk, tn;
        pl_look(a->pdata[i], &lk, &tn);
        nav_add(LOOK[CLAMP(lk, 0, LOOKS - 1)], a->pdata[i], V_PLAYLIST, a->pdata[i], CLAMP(tn, 0, TINTS - 1) + 1);
    }
    g_ptr_array_unref(a);
}
/* ================= playlist maker ================= */
static struct {
    GtkWidget *title, *cover, *name, *save, *find, *from, *found, *songs, *count, *none, *looks[8], *tints[6];
    GPtrArray *a;           /* the draft */
    char *editing;          /* NULL for a new playlist */
    int look, tint, gen;
    guint limit;
    gboolean active;
} mk;
static GtkWidget *mk_row(Track *t, GtkWidget **box) {
    GtkWidget *row = gtk_list_box_row_new(), *h = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10), *v = gtk_box_new(GTK_ORIENTATION_VERTICAL, 1), *th = thumb_new(34);
    thumb_set(th, t->thumb);
    gtk_box_pack_start(GTK_BOX(v), label(t->title, "song"), FALSE, FALSE, 0); gtk_box_pack_start(GTK_BOX(v), label(t->artist, "dim"), FALSE, FALSE, 0);
    gtk_widget_set_valign(v, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(h), th, FALSE, FALSE, 0); gtk_box_pack_start(GTK_BOX(h), v, TRUE, TRUE, 0);
    gtk_container_add(GTK_CONTAINER(row), h);
    g_object_set_data_full(G_OBJECT(row), "track", track_ref(t), track_unref);
    *box = h;
    return row;
}
static void mk_update(void) { /* counts, ticks and the save button */
    GList *rows = gtk_container_get_children(GTK_CONTAINER(mk.found));
    for (GList *l = rows; l; l = l->next) {
        GtkWidget *b = g_object_get_data(l->data, "add");
        gboolean in = index_of(mk.a, ((Track *)g_object_get_data(l->data, "track"))->id) >= 0;
        set_icon(b, in ? I_CHECK : I_PLUS, in ? "Added. Click to remove" : "Add to this playlist");
        css(b, "on", in);
    }
    g_list_free(rows);
    int secs = 0;
    for (guint i = 0; i < mk.a->len; i++) secs += ((Track *)mk.a->pdata[i])->dur;
    char *n = mk.a->len ? g_strdup_printf("%u %s, %d min", mk.a->len, mk.a->len == 1 ? "song" : "songs", (secs + 30) / 60) : g_strdup("");
    set_text(mk.count, n); g_free(n);
    char *t = g_strstrip(g_strdup(gtk_entry_get_text(GTK_ENTRY(mk.name))));
    gtk_widget_set_sensitive(mk.save, *t != 0);
    g_free(t);
    cover_set(mk.cover, mk.look, mk.tint);
}
static void mk_remove_at(int i) {
    g_ptr_array_remove_index(mk.a, i);
    GtkListBoxRow *r = gtk_list_box_get_row_at_index(GTK_LIST_BOX(mk.songs), i);
    if (r) gtk_widget_destroy(GTK_WIDGET(r));
}
static void mk_sync(void);
static int mk_index(GtkWidget *b) { return gtk_list_box_row_get_index(GTK_LIST_BOX_ROW(row_of(b))); }
static void mk_drop(GtkWidget *b, gpointer u) { (void)u; mk_remove_at(mk_index(b)); mk_sync(); }
static void mk_move(GtkWidget *b, gpointer by) {
    int i = mk_index(b), to = i + GPOINTER_TO_INT(by);
    if (to < 0 || !gtk_list_box_get_row_at_index(GTK_LIST_BOX(mk.songs), to)) return;
    gpointer t = mk.a->pdata[i]; mk.a->pdata[i] = mk.a->pdata[to]; mk.a->pdata[to] = t;
    GtkWidget *r = g_object_ref(row_of(b));
    gtk_container_remove(GTK_CONTAINER(mk.songs), r);
    gtk_list_box_insert(GTK_LIST_BOX(mk.songs), r, to);
    g_object_unref(r);
    gtk_widget_grab_focus(b);
}
static void mk_sync(void) { /* rows mirror the first songs of the draft; build any that are missing */
    GList *rows = gtk_container_get_children(GTK_CONTAINER(mk.songs));
    for (guint i = g_list_length(rows); i < MIN(mk.a->len, mk.limit); i++) {
        GtkWidget *h, *r = mk_row(mk.a->pdata[i], &h);
        gtk_box_pack_start(GTK_BOX(h), button(I_UP, 14, "Move up", G_CALLBACK(mk_move), GINT_TO_POINTER(-1)), FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(h), button(I_DOWN, 14, "Move down", G_CALLBACK(mk_move), GINT_TO_POINTER(1)), FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(h), button(I_CLOSE, 11, "Remove", G_CALLBACK(mk_drop), NULL), FALSE, FALSE, 0);
        gtk_box_set_spacing(GTK_BOX(h), 4);
        gtk_widget_show_all(r);
        gtk_list_box_insert(GTK_LIST_BOX(mk.songs), r, -1);
    }
    g_list_free(rows);
    mk_update();
}
static void mk_edge(GtkScrolledWindow *s, GtkPositionType p, gpointer u) { (void)s; (void)u; if (p == GTK_POS_BOTTOM && mk.a->len > mk.limit) { mk.limit += PAGE; mk_sync(); } }
static void mk_toggle(GtkListBoxRow *r) {
    Track *t = g_object_get_data(G_OBJECT(r), "track");
    int i = index_of(mk.a, t->id);
    if (i >= 0) mk_remove_at(i); else g_ptr_array_add(mk.a, track_ref(t));
    mk_sync();
}
static void mk_add(GtkWidget *b, gpointer u) { (void)u; mk_toggle(GTK_LIST_BOX_ROW(row_of(b))); }
static void mk_row_add(GtkListBox *b, GtkListBoxRow *r, gpointer u) { (void)b; (void)u; mk_toggle(r); }
static void mk_show(GPtrArray *a, const char *from) {
    gtk_container_foreach(GTK_CONTAINER(mk.found), (GtkCallback)(void (*)(void))gtk_widget_destroy, NULL);
    for (guint i = 0; i < MIN(a->len, 30); i++) {
        GtkWidget *h, *r = mk_row(a->pdata[i], &h), *b = button(I_PLUS, 17, "Add to this playlist", G_CALLBACK(mk_add), NULL);
        gtk_box_pack_start(GTK_BOX(h), b, FALSE, FALSE, 0);
        g_object_set_data(G_OBJECT(r), "add", b);
        gtk_widget_show_all(r);
        gtk_list_box_insert(GTK_LIST_BOX(mk.found), r, -1);
    }
    set_text(mk.from, from);
    mk_update();
}
static void mk_suggest(void) {
    mk.gen++;
    set_text(mk.none, "Search above to find songs.");
    if (liked->len) mk_show(liked, "From Liked"); else mk_show(recent, recent->len ? "From Recent" : "Add songs");
}
static void maker_results(GPtrArray *res, int gen) {
    if (gen != mk.gen) return;
    set_text(mk.none, res ? "No results." : "Search failed. Check your connection.");
    GPtrArray *none = tracks_new();
    mk_show(res ? res : none, "Results");
    g_ptr_array_unref(none);
}
static void mk_find(GtkEntry *e, gpointer u) {
    (void)u;
    char *q = g_strstrip(g_strdup(gtk_entry_get_text(e)));
    if (!*q) { g_free(q); mk_suggest(); return; }
    Job *j = g_new0(Job, 1);
    j->q = q; j->maker = TRUE; j->gen = ++mk.gen;
    set_text(mk.none, "Searching\xe2\x80\xa6");
    gtk_container_foreach(GTK_CONTAINER(mk.found), (GtkCallback)(void (*)(void))gtk_widget_destroy, NULL);
    g_thread_pool_push(api_pool, j, NULL);
}
static void mk_pick(GtkToggleButton *b, gpointer u) {
    int i = GPOINTER_TO_INT(u);
    if (!gtk_toggle_button_get_active(b)) return;
    if (i >= 100) mk.tint = i - 100; else mk.look = i;
    mk_update();
}
static void mk_close(void) { /* forget the draft */
    mk.active = FALSE;
    g_clear_pointer(&mk.editing, g_free);
    g_ptr_array_set_size(mk.a, 0);
    gtk_container_foreach(GTK_CONTAINER(mk.songs), (GtkCallback)(void (*)(void))gtk_widget_destroy, NULL);
    gtk_container_foreach(GTK_CONTAINER(mk.found), (GtkCallback)(void (*)(void))gtk_widget_destroy, NULL);
    gtk_entry_set_text(GTK_ENTRY(mk.name), ""); gtk_entry_set_text(GTK_ENTRY(mk.find), "");
    mk.gen++;
    malloc_trim(0);
}
/* name = playlist to edit, or NULL for a new one. An unfinished draft is kept and reopened. */
static void maker_open(const char *name, Track *first) {
    if (mk.active && name && g_strcmp0(name, mk.editing)) say("Save or cancel this playlist first");
    else if (!mk.active) {
        int lk = 0, tn = 0;
        mk.active = TRUE; mk.limit = PAGE;
        mk.editing = g_strdup(name);
        if (name) {
            g_ptr_array_unref(mk.a); mk.a = load(pl_path(name));
            pl_look(name, &lk, &tn);
        } else tn = g_random_int_range(0, TINTS);
        mk.look = CLAMP(lk, 0, LOOKS - 1); mk.tint = CLAMP(tn, 0, TINTS - 1);
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(mk.looks[mk.look]), TRUE);
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(mk.tints[mk.tint]), TRUE);
        gtk_entry_set_text(GTK_ENTRY(mk.name), name ? name : "");
        mk_suggest();
    }
    if (first && index_of(mk.a, first->id) < 0) g_ptr_array_add(mk.a, track_ref(first));
    mk_sync();
    set_text(mk.title, mk.editing ? "Edit playlist" : "New playlist");
    gtk_button_set_label(GTK_BUTTON(mk.save), mk.editing ? "Save" : "Create");
    go(V_MAKER, NULL);
    gtk_widget_grab_focus(mk.name);
}
static void mk_new(void) { maker_open(NULL, NULL); }
static void mk_edit(void) { char *n = g_strdup(open_name); maker_open(n, NULL); g_free(n); }
static void mk_cancel(void) {
    char *n = g_strdup(mk.editing);
    mk_close();
    go(n ? V_PLAYLIST : V_LIKED, n);
    g_free(n);
}
static void mk_save(void) {
    char *n = g_strstrip(g_strdup(gtk_entry_get_text(GTK_ENTRY(mk.name))));
    g_strdelimit(n, "/\\\t\r\n", '-');
    if (*n == '.') *n = '-';
    char *p = pl_path(n);
    if (!*n) say("Give the playlist a name");
    else if (strlen(n) > 200) say("That name is too long");
    else if (g_strcmp0(n, mk.editing) && g_file_test(p, G_FILE_TEST_EXISTS)) say("A playlist with that name already exists");
    else {
        pl_save(n, mk.a, mk.look, mk.tint);
        if (mk.editing && strcmp(n, mk.editing) && g_file_test(p, G_FILE_TEST_EXISTS)) { /* renamed */
            char *old = pl_path(mk.editing); g_unlink(old); g_free(old);
        }
        mk_close();
        nav_fill(); go(V_PLAYLIST, n);
    }
    g_free(p); g_free(n);
}
static GtkWidget *mk_list(GtkWidget **lb, GtkWidget **head, GtkWidget **extra, const char *none) {
    GtkWidget *v = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0), *h = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8), *s = gtk_scrolled_window_new(NULL, NULL);
    css(v, "sheet", TRUE); css(h, "sheet-head", TRUE);
    *head = label("", "song"); *extra = label("", "dim");
    gtk_box_pack_start(GTK_BOX(h), *head, FALSE, FALSE, 0); gtk_box_pack_end(GTK_BOX(h), *extra, FALSE, FALSE, 0);
    *lb = gtk_list_box_new(); css(*lb, "songs", TRUE); css(*lb, "small", TRUE);
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(*lb), GTK_SELECTION_NONE);
    GtkWidget *e = label(none, "dim");
    gtk_label_set_xalign(GTK_LABEL(e), 0.5); gtk_widget_set_margin_top(e, 40); gtk_widget_show(e);
    gtk_list_box_set_placeholder(GTK_LIST_BOX(*lb), e);
    g_object_set_data(G_OBJECT(*lb), "none", e);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(s), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_container_add(GTK_CONTAINER(s), *lb);
    g_object_set_data(G_OBJECT(v), "scroll", s);
    gtk_box_pack_start(GTK_BOX(v), h, FALSE, FALSE, 0); gtk_box_pack_start(GTK_BOX(v), s, TRUE, TRUE, 0);
    return v;
}
static GtkWidget *mk_choice(GtkWidget *group, GtkWidget *child, const char *tip, int id) {
    GtkWidget *b = gtk_radio_button_new_from_widget(group ? GTK_RADIO_BUTTON(group) : NULL);
    gtk_toggle_button_set_mode(GTK_TOGGLE_BUTTON(b), FALSE);
    gtk_container_add(GTK_CONTAINER(b), child);
    set_tip(b, tip); css(b, "pick", TRUE);
    g_signal_connect(b, "toggled", G_CALLBACK(mk_pick), GINT_TO_POINTER(id));
    return b;
}
static gboolean dot_draw(GtkWidget *w, cairo_t *c, gpointer u) {
    const double *t = TINT[GPOINTER_TO_INT(u)]; (void)w;
    cairo_set_source_rgb(c, t[0], t[1], t[2]); cairo_arc(c, 8, 8, 7.5, 0, 2 * G_PI); cairo_fill(c);
    return FALSE;
}
static GtkWidget *build_maker(void) {
    GtkWidget *v = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14), *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10), *who = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 16);
    GtkWidget *form = gtk_box_new(GTK_ORIENTATION_VERTICAL, 9), *looks = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 3), *cols = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12), *extra, *head;
    g_object_set(v, "margin", 20, "margin-start", 24, "margin-end", 20, "margin-bottom", 4, NULL);
    mk.a = tracks_new();
    mk.title = label("New playlist", "heading");
    GtkWidget *cancel = gtk_button_new_with_label("Cancel");
    mk.save = gtk_button_new_with_label("Create"); css(mk.save, "primary", TRUE);
    g_signal_connect(cancel, "clicked", G_CALLBACK(mk_cancel), NULL); g_signal_connect(mk.save, "clicked", G_CALLBACK(mk_save), NULL);
    gtk_box_pack_start(GTK_BOX(top), mk.title, TRUE, TRUE, 0); gtk_box_pack_start(GTK_BOX(top), cancel, FALSE, FALSE, 0); gtk_box_pack_start(GTK_BOX(top), mk.save, FALSE, FALSE, 0);

    mk.cover = cover_new(84);
    mk.name = gtk_entry_new(); gtk_entry_set_placeholder_text(GTK_ENTRY(mk.name), "Playlist name"); gtk_entry_set_max_length(GTK_ENTRY(mk.name), 60);
    g_signal_connect(mk.name, "changed", G_CALLBACK(mk_update), NULL); g_signal_connect(mk.name, "activate", G_CALLBACK(mk_save), NULL);
    for (int i = 0; i < LOOKS; i++) gtk_box_pack_start(GTK_BOX(looks), mk.looks[i] = mk_choice(i ? mk.looks[0] : NULL, icon_new(LOOK[i], 18), LOOK_NAME[i], i), FALSE, FALSE, 0);
    for (int i = TINTS - 1; i >= 0; i--) {
        GtkWidget *d = gtk_drawing_area_new();
        gtk_widget_set_size_request(d, 16, 16);
        g_signal_connect(d, "draw", G_CALLBACK(dot_draw), GINT_TO_POINTER(i));
        gtk_box_pack_end(GTK_BOX(looks), mk.tints[i] = mk_choice(i < TINTS - 1 ? mk.tints[TINTS - 1] : NULL, d, TINT_NAME[i], 100 + i), FALSE, FALSE, 0);
    }
    gtk_box_pack_start(GTK_BOX(form), mk.name, FALSE, FALSE, 0); gtk_box_pack_start(GTK_BOX(form), looks, FALSE, FALSE, 0);
    gtk_widget_set_valign(form, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(who), mk.cover, FALSE, FALSE, 0); gtk_box_pack_start(GTK_BOX(who), form, TRUE, TRUE, 0);

    GtkWidget *l = mk_list(&mk.found, &mk.from, &extra, ""), *rt = mk_list(&mk.songs, &head, &mk.count, "Songs you add appear here.");
    mk.none = g_object_get_data(G_OBJECT(mk.found), "none");
    gtk_label_set_text(GTK_LABEL(head), "In this playlist");
    mk.find = gtk_entry_new(); gtk_entry_set_placeholder_text(GTK_ENTRY(mk.find), "Find songs to add, then Enter");
    g_object_set(mk.find, "margin", 10, "margin-bottom", 0, NULL);
    gtk_box_pack_start(GTK_BOX(l), mk.find, FALSE, FALSE, 0); gtk_box_reorder_child(GTK_BOX(l), mk.find, 0);
    g_signal_connect(mk.find, "activate", G_CALLBACK(mk_find), NULL);
    g_signal_connect(mk.found, "row-activated", G_CALLBACK(mk_row_add), NULL);
    g_signal_connect(g_object_get_data(G_OBJECT(rt), "scroll"), "edge-reached", G_CALLBACK(mk_edge), NULL);
    gtk_box_set_homogeneous(GTK_BOX(cols), TRUE);
    gtk_box_pack_start(GTK_BOX(cols), l, TRUE, TRUE, 0); gtk_box_pack_start(GTK_BOX(cols), rt, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(v), top, FALSE, FALSE, 0); gtk_box_pack_start(GTK_BOX(v), who, FALSE, FALSE, 0); gtk_box_pack_start(GTK_BOX(v), cols, TRUE, TRUE, 0);
    return v;
}
static void pl_edit(GtkMenuItem *it) { maker_open(g_object_get_data(G_OBJECT(it), "name"), NULL); }
static void pl_delete(GtkMenuItem *it, gpointer u) {
    const char *n = g_object_get_data(G_OBJECT(it), "name"); (void)u;
    GtkWidget *d = gtk_message_dialog_new(GTK_WINDOW(win), GTK_DIALOG_MODAL, GTK_MESSAGE_OTHER, GTK_BUTTONS_NONE, "Delete the playlist \xe2\x80\x9c%s\xe2\x80\x9d?", n);
    gtk_dialog_add_buttons(GTK_DIALOG(d), "Cancel", GTK_RESPONSE_CANCEL, "Delete", GTK_RESPONSE_OK, NULL);
    if (gtk_dialog_run(GTK_DIALOG(d)) == GTK_RESPONSE_OK) {
        char *p = pl_path(n); g_unlink(p); g_free(p);
        if (mk.active && !g_strcmp0(n, mk.editing)) g_clear_pointer(&mk.editing, g_free); /* its draft becomes a new playlist */
        gboolean open = view == V_PLAYLIST && !g_strcmp0(n, open_name);
        nav_fill();
        go(open ? V_LIKED : view, open ? NULL : open_name);
    }
    gtk_widget_destroy(d);
}
static gboolean on_nav_click(GtkWidget *w, GdkEventButton *e, gpointer u) {
    (void)w; (void)u;
    if (e->type != GDK_BUTTON_PRESS || e->button != 3) return FALSE;
    GtkListBoxRow *r = gtk_list_box_get_row_at_y(GTK_LIST_BOX(nav), e->y);
    const char *n = r ? g_object_get_data(G_OBJECT(r), "name") : NULL;
    if (!n) return TRUE;
    GtkWidget *mn = gtk_menu_new(), *it;
    gtk_menu_attach_to_widget(GTK_MENU(mn), win, NULL);
    it = item(mn, "Edit playlist\xe2\x80\xa6", G_CALLBACK(pl_edit));
    g_object_set_data_full(G_OBJECT(it), "name", g_strdup(n), g_free);
    it = item(mn, "Delete playlist\xe2\x80\xa6", G_CALLBACK(pl_delete));
    g_object_set_data_full(G_OBJECT(it), "name", g_strdup(n), g_free);
    gtk_widget_show_all(mn);
    g_signal_connect(mn, "selection-done", G_CALLBACK(menu_gone), NULL);
    gtk_menu_popup_at_pointer(GTK_MENU(mn), (GdkEvent *)e);
    return TRUE;
}

/* ================= window ================= */
static void do_search(const char *q) {
    g_free(query); query = g_strstrip(g_strdup(q));
    view = V_SEARCH;
    search(FALSE);
    go(V_SEARCH, NULL);
}
static void on_entry(GtkEntry *e, gpointer u) { (void)u; do_search(gtk_entry_get_text(e)); if (*query) gtk_widget_grab_focus(list); }
static void on_kind(GtkToggleButton *b, gpointer u) { (void)u; videos = gtk_toggle_button_get_active(b); search(FALSE); }
static gboolean on_key(GtkWidget *w, GdkEventKey *e, gpointer u) {
    (void)w; (void)u;
    GtkWidget *f = gtk_window_get_focus(GTK_WINDOW(win));
    guint mod = e->state & (GDK_CONTROL_MASK | GDK_MOD1_MASK | GDK_SUPER_MASK);
    if (mod == GDK_CONTROL_MASK) switch (e->keyval) {
        case GDK_KEY_f: case GDK_KEY_l: gtk_widget_grab_focus(view == V_MAKER ? mk.find : entry); return TRUE;
        case GDK_KEY_q: app_quit(); return TRUE;
        case GDK_KEY_Right: if (GTK_IS_ENTRY(f)) return FALSE; app_next(); return TRUE;
        case GDK_KEY_Left: if (GTK_IS_ENTRY(f)) return FALSE; app_prev(); return TRUE;
    }
    if (mod || GTK_IS_ENTRY(f)) return FALSE;
    switch (e->keyval) {
        case GDK_KEY_space: app_toggle(); return TRUE;
        case GDK_KEY_slash: gtk_widget_grab_focus(view == V_MAKER ? mk.find : entry); return TRUE;
        case GDK_KEY_m: on_mute(); return TRUE;
        case GDK_KEY_Right: case GDK_KEY_Left:
            if (GTK_IS_RANGE(f)) return FALSE;
            player_seek(player_pos() + (e->keyval == GDK_KEY_Right ? 5 : -5)); tick(NULL); mpris_seeked(); return TRUE;
        case GDK_KEY_Delete:
            if (GTK_IS_LIST_BOX_ROW(f) && g_object_get_data(G_OBJECT(f), "track") && view != V_SEARCH) { menu_select(f); m_remove(); return TRUE; }
    }
    return FALSE;
}
static const char STYLE[] =
"* { outline-style: none; }"
"window, window.background, .titlebar { background: none; border: none; box-shadow: none; min-height: 0; padding: 0; color: @fg; }"
"decoration { border-radius: 18px; box-shadow: 0 10px 28px 2px alpha(black, 0.38); margin: 22px; border: none; }"
"decoration:backdrop { box-shadow: 0 6px 20px 1px alpha(black, 0.26); }"
".pane-root { background-color: @glass; background-image: linear-gradient(160deg, @sheen, transparent 42%); border-radius: 18px; box-shadow: inset 0 0 0 1px @rim, inset 0 1px 0 0 @shine; }"
".pane-root.solid { background-color: @solid; }"
".pane-root.square { border-radius: 0; box-shadow: none; }"
/* Floating panes: a lighter sheet with a bright top edge */
".side, .bar { background-color: @pane; background-image: linear-gradient(to bottom, @sheen, transparent 55%); box-shadow: inset 0 0 0 1px @rim, inset 0 1px 0 0 @shine; }"
".side { border-radius: 13px; margin: 9px 0 0 9px; }"
".bar { border-radius: 20px; margin: 9px; padding: 10px 20px 10px 14px; }"
".brand { font-size: 19px; font-weight: 800; letter-spacing: -0.5px; color: @accent; padding: 10px 18px 12px 18px; }"
".controls { padding: 13px 14px 4px 14px; }"
"button.win { padding: 3px; border-radius: 99px; background: @field; color: @dim; box-shadow: inset 0 0 0 1px @rim; }"
"button.win:hover { background: @accent; color: @on; } button.win.close:hover { background: #d9566b; color: white; }"
"list { background: transparent; }"
".nav row { padding: 8px 11px; margin: 1px 8px; border-radius: 9px; color: @dim; }"
".nav row:hover { background: @hover; color: @fg; }"
".nav row:selected { background: @field; color: @fg; font-weight: 600; box-shadow: inset 0 1px 0 0 @rim; }"
".songs row { padding: 7px 10px; margin: 0 14px; border-radius: 11px; color: @fg; }"
".songs row:hover { background: @hover; } .songs row:focus { box-shadow: inset 0 0 0 1px @accent; }"
".songs row.playing { background: @field; }"
".song { font-weight: 500; } .playing .song { color: @accent; }"
".dim, .time, .empty, .count { color: @dim; font-size: 12px; } .empty { font-size: 14px; }"
".heading { font-size: 25px; font-weight: 700; letter-spacing: -0.4px; }"
"entry { background: @field; color: @fg; caret-color: @accent; border: none; border-radius: 99px; padding: 8px 18px; min-height: 22px; box-shadow: inset 0 0 0 1px @rim, inset 0 1px 0 0 @shine; }"
"entry:focus { box-shadow: inset 0 0 0 1px @accent; } entry selection { background: @accent; color: @on; }"
"button { background: none; border: none; box-shadow: none; text-shadow: none; color: @fg; padding: 6px 12px; border-radius: 9px; min-height: 0; min-width: 0; }"
"button:hover { background: @hover; } button:focus { box-shadow: inset 0 0 0 1px @accent; }"
"button.icon { padding: 7px; border-radius: 99px; color: @dim; } button.icon:hover { color: @fg; } button.icon:disabled { opacity: 0.4; }"
"button.icon.on, button.icon.on:hover { color: @accent; }"
"button.play, button.play:hover { background-color: @accent; background-image: linear-gradient(to bottom, alpha(white, 0.32), transparent 60%); color: @on; padding: 9px; box-shadow: inset 0 1px 0 0 alpha(white, 0.45); }"
"button.play:hover { background-color: shade(@accent, 1.08); }"
".kinds { background: @hover; border-radius: 99px; padding: 3px; }"
"button.kind { color: @dim; font-size: 13px; padding: 4px 13px; border-radius: 99px; } button.kind:checked { background: @field; color: @fg; box-shadow: inset 0 0 0 1px @rim; }"
"button.primary, button.primary:hover { background-color: @accent; color: @on; font-weight: 600; padding: 6px 18px; } button.primary:disabled { opacity: 0.45; }"
"button.pick { padding: 6px; color: @dim; border-radius: 99px; } button.pick:checked { background: @field; color: @fg; box-shadow: inset 0 0 0 1px @dim; }"
".sheet { background: @pane; border-radius: 13px; box-shadow: inset 0 0 0 1px @rim, inset 0 1px 0 0 @shine; } .sheet-head { padding: 12px 14px 6px 14px; }"
".small row { margin: 0 6px; padding: 5px 7px; }"
"button.new { color: @dim; margin: 6px 8px 10px 8px; padding: 8px 11px; } button.new:hover { color: @fg; }"
"scale { padding: 6px 0; } scale trough { background: @track; border: none; min-height: 4px; border-radius: 9px; }"
"scale highlight { background: @accent; border: none; border-radius: 9px; }"
"scale slider { background: white; border: none; box-shadow: 0 1px 3px alpha(black, 0.4); min-width: 13px; min-height: 13px; margin: -5px; border-radius: 99px; }"
"scale:disabled slider, .vol slider { background: transparent; box-shadow: none; } .vol:hover slider { background: white; box-shadow: 0 1px 3px alpha(black, 0.4); }"
"scale:disabled highlight { background: @track; }"
".notice { background: @field; color: @fg; padding: 9px 18px; margin: 4px 24px 0 24px; border-radius: 99px; font-size: 13px; }"
"menu, popover { background: @solid; color: @fg; border: 1px solid @rim; border-radius: 11px; padding: 5px; }"
"menuitem { padding: 7px 12px; border-radius: 7px; color: @fg; } menuitem:hover { background: @accent; color: @on; }"
"dialog, messagedialog, dialog.background { background: @solid; color: @fg; border-radius: 14px; }"
"scrollbar, scrollbar trough { background: transparent; border: none; } scrollbar slider { background: @track; min-width: 5px; border-radius: 9px; }"
"undershoot, overshoot { background: none; }"
"tooltip { background: @solid; color: @fg; border-radius: 7px; } tooltip * { color: @fg; }";

static void theme(void) {
    GtkSettings *s = gtk_settings_get_default();
    gboolean dark; char *name;
    g_object_get(s, "gtk-application-prefer-dark-theme", &dark, "gtk-theme-name", &name, NULL);
    char *low = g_ascii_strdown(name ? name : "", -1);
    dark = dark || strstr(low, "dark");
    g_free(low); g_free(name);
    /* The built-in base theme keeps the look and the memory use the same on every desktop. */
    g_object_set(s, "gtk-theme-name", "Adwaita", "gtk-application-prefer-dark-theme", dark, "gtk-enable-animations", FALSE, NULL);
    char *all = g_strconcat(dark
        ? "@define-color glass rgba(17,21,28,0.66); @define-color solid #1a1f26; @define-color pane rgba(255,255,255,0.055);"
          "@define-color sheen rgba(255,255,255,0.07); @define-color rim rgba(255,255,255,0.10); @define-color shine rgba(255,255,255,0.22);"
          "@define-color fg #f4f6f8; @define-color dim #b4bec7; @define-color hover rgba(255,255,255,0.07);"
          "@define-color field rgba(255,255,255,0.12); @define-color track rgba(255,255,255,0.20); @define-color accent #f5c35a; @define-color on #1b1608;"
        : "@define-color glass rgba(244,247,250,0.70); @define-color solid #f4f6f8; @define-color pane rgba(255,255,255,0.42);"
          "@define-color sheen rgba(255,255,255,0.45); @define-color rim rgba(20,30,40,0.10); @define-color shine rgba(255,255,255,0.95);"
          "@define-color fg #12181d; @define-color dim #46525b; @define-color hover rgba(20,30,40,0.06);"
          "@define-color field rgba(255,255,255,0.65); @define-color track rgba(20,30,40,0.18); @define-color accent #875500; @define-color on #ffffff;", STYLE, NULL);
    GtkCssProvider *p = gtk_css_provider_new();
    GError *e = NULL;
    if (!gtk_css_provider_load_from_data(p, all, -1, &e)) { g_warning("css: %s", e->message); g_error_free(e); }
    gtk_style_context_add_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(p), GTK_STYLE_PROVIDER_PRIORITY_USER);
    g_object_unref(p); g_free(all);
}
static GtkWidget *scale(double max, double step, const char *name) {
    GtkWidget *s = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, max, step);
    gtk_scale_set_draw_value(GTK_SCALE(s), FALSE);
    gtk_widget_set_valign(s, GTK_ALIGN_CENTER);
    atk_object_set_name(gtk_widget_get_accessible(s), name);
    return s;
}
static GtkWidget *build_bar(void) {
    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 14), *who = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    GtkWidget *left = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12), *mid = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2), *right = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    GtkWidget *btns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6), *time = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    css(bar, "bar", TRUE);
    art = thumb_new(ART);
    now_title = label("", "song"); now_artist = label("", "dim");
    gtk_box_pack_start(GTK_BOX(who), now_title, FALSE, FALSE, 0); gtk_box_pack_start(GTK_BOX(who), now_artist, FALSE, FALSE, 0);
    gtk_widget_set_valign(who, GTK_ALIGN_CENTER);
    b_like = button(I_HEART, 18, "Add to Liked", G_CALLBACK(on_like_now), NULL);
    gtk_box_pack_start(GTK_BOX(left), art, FALSE, FALSE, 0); gtk_box_pack_start(GTK_BOX(left), who, FALSE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(left), b_like, FALSE, FALSE, 0);

    b_shuffle = button(I_SHUFFLE, 17, "Shuffle", G_CALLBACK(on_shuffle), NULL);
    b_play = button(I_PLAY, 20, "Play (Space)", G_CALLBACK(app_toggle), NULL); css(b_play, "play", TRUE);
    b_repeat = button(I_REPEAT, 17, "Repeat", G_CALLBACK(on_repeat), NULL);
    GtkWidget *b[] = { b_shuffle, button(I_PREV, 18, "Previous (Ctrl+Left)", G_CALLBACK(app_prev), NULL), b_play,
                       button(I_NEXT, 18, "Next (Ctrl+Right)", G_CALLBACK(app_next), NULL), b_repeat };
    for (int i = 0; i < 5; i++) gtk_box_pack_start(GTK_BOX(btns), b[i], FALSE, FALSE, 0);
    gtk_widget_set_halign(btns, GTK_ALIGN_CENTER);
    seek = scale(1, 5, "Position"); t_pos = label("0:00", "time"); t_dur = label("0:00", "time");
    gtk_label_set_width_chars(GTK_LABEL(t_pos), 5); gtk_label_set_width_chars(GTK_LABEL(t_dur), 5); gtk_label_set_xalign(GTK_LABEL(t_pos), 1);
    g_signal_connect(seek, "change-value", G_CALLBACK(on_seek), NULL);
    gtk_box_pack_start(GTK_BOX(time), t_pos, FALSE, FALSE, 0); gtk_box_pack_start(GTK_BOX(time), seek, TRUE, TRUE, 0); gtk_box_pack_start(GTK_BOX(time), t_dur, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(mid), btns, FALSE, FALSE, 0); gtk_box_pack_start(GTK_BOX(mid), time, FALSE, FALSE, 0);
    gtk_widget_set_size_request(mid, 380, -1);

    b_mute = button(I_VOLUME, 18, "Mute (M)", G_CALLBACK(on_mute), NULL);
    vol = scale(1, 0.05, "Volume"); css(vol, "vol", TRUE);
    gtk_widget_set_size_request(vol, 96, -1);
    g_signal_connect(vol, "value-changed", G_CALLBACK(on_vol), NULL);
    gtk_box_pack_end(GTK_BOX(right), vol, FALSE, FALSE, 0); gtk_box_pack_end(GTK_BOX(right), b_mute, FALSE, FALSE, 0);

    /* Equal-width sides keep the controls centred. */
    GtkSizeGroup *g = gtk_size_group_new(GTK_SIZE_GROUP_HORIZONTAL);
    gtk_size_group_add_widget(g, left); gtk_size_group_add_widget(g, right); g_object_unref(g);
    gtk_box_pack_start(GTK_BOX(bar), left, TRUE, TRUE, 0); gtk_box_pack_start(GTK_BOX(bar), mid, TRUE, TRUE, 0); gtk_box_pack_start(GTK_BOX(bar), right, TRUE, TRUE, 0);
    return bar;
}
static void on_destroy(void) { /* everything but settings is saved as it changes; workers need no cleanup */
    settings_save();
    GDBusConnection *b = g_application_get_dbus_connection(G_APPLICATION(app));
    if (b) g_dbus_connection_flush_sync(b, NULL, NULL);
    _exit(0);
}
/* ---------------- glass window ---------------- */
static gboolean square;
static void glass_region(void) {
    int x, y;
    if (!gtk_widget_get_realized(win) || !gtk_widget_translate_coordinates(frame, win, 0, 0, &x, &y)) return;
    blur_set(gtk_widget_get_window(win), x, y, gtk_widget_get_allocated_width(frame), gtk_widget_get_allocated_height(frame), square ? 0 : 18);
}
static gboolean on_state(GtkWidget *w, GdkEventWindowState *e, gpointer u) {
    (void)w; (void)u;
    square = e->new_window_state & (GDK_WINDOW_STATE_MAXIMIZED | GDK_WINDOW_STATE_FULLSCREEN | GDK_WINDOW_STATE_TILED);
    css(frame, "square", square);
    glass_region(); gtk_widget_queue_draw(win);
    return FALSE;
}
static void toggle_max(void) {
    if (gtk_window_is_maximized(GTK_WINDOW(win))) gtk_window_unmaximize(GTK_WINDOW(win)); else gtk_window_maximize(GTK_WINDOW(win));
}
static void minimize(void) { gtk_window_iconify(GTK_WINDOW(win)); }
/* Any empty area moves the window; double-click maximizes. */
static gboolean on_drag(GtkWidget *w, GdkEventButton *e, gpointer u) {
    (void)u;
    if (e->button != 1) return FALSE;
    for (GtkWidget *t = gtk_get_event_widget((GdkEvent *)e); t && t != w; t = gtk_widget_get_parent(t))
        if (GTK_IS_LIST_BOX(t) || GTK_IS_BUTTON(t) || GTK_IS_ENTRY(t) || GTK_IS_RANGE(t)) return FALSE;
    if (e->type == GDK_2BUTTON_PRESS) toggle_max();
    else if (e->type == GDK_BUTTON_PRESS) gtk_window_begin_move_drag(GTK_WINDOW(win), 1, e->x_root, e->y_root, e->time);
    return TRUE;
}
static GtkWidget *controls(void) {
    GtkWidget *h = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *b[] = { button(I_CLOSE, 8, "Close", G_CALLBACK(app_quit), NULL), button(I_MIN, 8, "Minimize", G_CALLBACK(minimize), NULL),
                       button(I_MAX, 8, "Maximize", G_CALLBACK(toggle_max), NULL) };
    for (int i = 0; i < 3; i++) {
        css(b[i], "icon", FALSE); css(b[i], "win", TRUE);
        gtk_widget_set_can_focus(b[i], FALSE);
        gtk_box_pack_start(GTK_BOX(h), b[i], FALSE, FALSE, 0);
    }
    css(b[0], "close", TRUE); css(h, "controls", TRUE);
    return h;
}
static void build(void) {
    theme();
    win = gtk_application_window_new(app);
    gtk_window_set_default_size(GTK_WINDOW(win), 1020, 680);
    gtk_window_set_icon_name(GTK_WINDOW(win), "org.pipit.Player");
    g_signal_connect(win, "key-press-event", G_CALLBACK(on_key), NULL);
    g_signal_connect(win, "destroy", G_CALLBACK(on_destroy), NULL);
    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0), *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    /* An empty title bar makes GTK draw the shadow and resize edges, and leaves the rest to us. */
    GtkWidget *tb = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_window_set_titlebar(GTK_WINDOW(win), tb); gtk_widget_show(tb);
    frame = root;
    css(frame, "pane-root", TRUE); css(frame, "solid", !blur_init());
    g_signal_connect_after(frame, "size-allocate", G_CALLBACK(glass_region), NULL);
    g_signal_connect(win, "window-state-event", G_CALLBACK(on_state), NULL);
    g_signal_connect_after(win, "map", G_CALLBACK(glass_region), NULL);
    GtkWidget *side = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0), *mainb = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);

    css(side, "side", TRUE); gtk_widget_set_size_request(side, 200, -1);
    gtk_box_pack_start(GTK_BOX(side), controls(), FALSE, FALSE, 0);
    GtkWidget *brand = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    css(brand, "brand", TRUE);
    gtk_box_pack_start(GTK_BOX(brand), icon_new(I_BIRD, 25), FALSE, FALSE, 0); gtk_box_pack_start(GTK_BOX(brand), label("pipit", NULL), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(side), brand, FALSE, FALSE, 0);
    nav = gtk_list_box_new(); css(nav, "nav", TRUE);
    g_signal_connect(nav, "row-activated", G_CALLBACK(on_nav), NULL);
    g_signal_connect(nav, "row-selected", G_CALLBACK(on_nav_select), NULL);
    g_signal_connect(nav, "button-press-event", G_CALLBACK(on_nav_click), NULL);
    GtkWidget *ns = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(ns), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_container_add(GTK_CONTAINER(ns), nav);
    gtk_box_pack_start(GTK_BOX(side), ns, TRUE, TRUE, 0);
    GtkWidget *nb = gtk_button_new(), *nh = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 11);
    gtk_container_add(GTK_CONTAINER(nb), nh); css(nb, "new", TRUE);
    gtk_box_pack_start(GTK_BOX(nh), icon_new(I_PLUS, 17), FALSE, FALSE, 0); gtk_box_pack_start(GTK_BOX(nh), label("New playlist", NULL), FALSE, FALSE, 0);
    g_signal_connect(nb, "clicked", G_CALLBACK(mk_new), NULL);
    gtk_box_pack_end(GTK_BOX(side), nb, FALSE, FALSE, 0);

    entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(entry), "Search songs and artists");
    g_object_set(entry, "margin", 20, "margin-start", 28, "margin-end", 28, "margin-bottom", 12, NULL);
    g_signal_connect(entry, "activate", G_CALLBACK(on_entry), NULL);
    gtk_box_pack_start(GTK_BOX(mainb), entry, FALSE, FALSE, 0);
    GtkWidget *head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    g_object_set(head, "margin-start", 28, "margin-end", 28, "margin-bottom", 10, NULL);
    title = label("", "heading"); count = label("", "count");
    gtk_widget_set_valign(count, GTK_ALIGN_END); gtk_widget_set_margin_bottom(count, 5);
    cover = cover_new(44); b_edit = button(I_EDIT, 17, "Edit playlist", G_CALLBACK(mk_edit), NULL);
    gtk_widget_show_all(b_edit); gtk_widget_set_no_show_all(cover, TRUE); gtk_widget_set_no_show_all(b_edit, TRUE);
    gtk_box_pack_start(GTK_BOX(head), cover, FALSE, FALSE, 0); gtk_box_pack_end(GTK_BOX(head), b_edit, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(head), title, FALSE, TRUE, 0); gtk_box_pack_start(GTK_BOX(head), count, FALSE, FALSE, 0);
    kind_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2); css(kind_box, "kinds", TRUE); gtk_widget_set_valign(kind_box, GTK_ALIGN_CENTER);
    GtkWidget *k1 = gtk_radio_button_new_with_label(NULL, "Songs"), *k2 = gtk_radio_button_new_with_label_from_widget(GTK_RADIO_BUTTON(k1), "Videos");
    GtkWidget *ks[] = { k1, k2 };
    for (int i = 0; i < 2; i++) {
        gtk_toggle_button_set_mode(GTK_TOGGLE_BUTTON(ks[i]), FALSE); css(ks[i], "kind", TRUE);
        gtk_box_pack_start(GTK_BOX(kind_box), ks[i], FALSE, FALSE, 0); gtk_widget_show(ks[i]);
    }
    g_signal_connect(k2, "toggled", G_CALLBACK(on_kind), NULL);
    gtk_widget_set_no_show_all(kind_box, TRUE);
    gtk_box_pack_end(GTK_BOX(head), kind_box, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(mainb), head, FALSE, FALSE, 0);
    list = gtk_list_box_new(); css(list, "songs", TRUE);
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_NONE);
    empty = label("", "empty"); gtk_widget_set_margin_top(empty, 90); gtk_label_set_xalign(GTK_LABEL(empty), 0.5); gtk_widget_show(empty);
    gtk_list_box_set_placeholder(GTK_LIST_BOX(list), empty);
    g_signal_connect(list, "row-activated", G_CALLBACK(on_row), NULL);
    g_signal_connect(list, "button-press-event", G_CALLBACK(on_list_click), NULL);
    scroller = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    g_signal_connect(scroller, "edge-reached", G_CALLBACK(on_edge), NULL);
    gtk_container_add(GTK_CONTAINER(scroller), list);
    gtk_box_pack_start(GTK_BOX(mainb), scroller, TRUE, TRUE, 0);
    notice = gtk_revealer_new(); notice_lbl = label("", "notice");
    gtk_container_add(GTK_CONTAINER(notice), notice_lbl);
    /* The song list and the playlist maker share the main area; notices sit below both. */
    GtkWidget *right = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    pages = gtk_stack_new();
    gtk_stack_set_hhomogeneous(GTK_STACK(pages), FALSE);
    gtk_stack_add_named(GTK_STACK(pages), mainb, "list"); gtk_stack_add_named(GTK_STACK(pages), build_maker(), "maker");
    gtk_box_pack_start(GTK_BOX(right), pages, TRUE, TRUE, 0); gtk_box_pack_end(GTK_BOX(right), notice, FALSE, FALSE, 0);

    gtk_box_pack_start(GTK_BOX(top), side, FALSE, FALSE, 0); gtk_box_pack_start(GTK_BOX(top), right, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(root), top, TRUE, TRUE, 0); gtk_box_pack_end(GTK_BOX(root), build_bar(), FALSE, FALSE, 0);
    GtkWidget *drag = gtk_event_box_new();
    gtk_event_box_set_visible_window(GTK_EVENT_BOX(drag), FALSE);
    g_signal_connect(drag, "button-press-event", G_CALLBACK(on_drag), NULL);
    gtk_container_add(GTK_CONTAINER(drag), root);
    gtk_container_add(GTK_CONTAINER(win), drag);
    nav_fill();
    gtk_widget_show_all(drag);
}
static void on_startup(GApplication *a, gpointer u) {
    (void)a; (void)u;
    data_dir = g_build_filename(g_get_user_data_dir(), "pipit", NULL);
    char *p = file("playlists"); g_mkdir_with_parents(p, 0700); g_free(p);
    results = tracks_new(); liked = load(file("liked.tsv")); recent = load(file("recent.tsv")); queue = load(file("queue.tsv"));
    settings_load();
    if (cur >= (int)queue->len || cur < -1) cur = -1;
    api_pool = g_thread_pool_new(job_work, NULL, 1, FALSE, NULL);
    thumb_pool = g_thread_pool_new(thumb_work, NULL, 2, FALSE, NULL);
    build();
    gboolean ok = player_init(on_changed, on_ended, on_failed);
    app_set_volume(volume);
    mpris_init(g_application_get_dbus_connection(a));
    go(V_SEARCH, NULL);
    update_player();
    if (!ok) say("No audio output was found. Restart Pipit once a device is connected.");
}
static int on_cmdline(GApplication *a, GApplicationCommandLine *c, gpointer u) {
    int n; (void)a; (void)u;
    char **v = g_application_command_line_get_arguments(c, &n);
    gtk_window_present(GTK_WINDOW(win));
    if (n > 1) { char *q = g_strjoinv(" ", v + 1); gtk_entry_set_text(GTK_ENTRY(entry), q); do_search(q); g_free(q); }
    else gtk_widget_grab_focus(entry);
    g_strfreev(v);
    return 0;
}
int main(int argc, char **argv) {
    mallopt(M_ARENA_MAX, 2);                 /* fewer heaps, less memory */
    mallopt(M_MMAP_THRESHOLD, 128 << 10);    /* hand big buffers back to the system at once */
    g_unsetenv("GTK_MODULES");
    net_init();
    g_set_prgname("org.pipit.Player"); g_set_application_name("Pipit");
    app = gtk_application_new("org.pipit.Player", G_APPLICATION_HANDLES_COMMAND_LINE);
    g_signal_connect(app, "startup", G_CALLBACK(on_startup), NULL);
    g_signal_connect(app, "command-line", G_CALLBACK(on_cmdline), NULL);
    return g_application_run(G_APPLICATION(app), argc, argv);
}
