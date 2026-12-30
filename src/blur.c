/* Asks the compositor to blur what is behind the window (ext-background-effect-v1). */
#include "blur.h"
#include "background-effect.h"
#include <gdk/gdkwayland.h>
#include <math.h>
#include <string.h>

static struct wl_compositor *comp;
static struct ext_background_effect_manager_v1 *mgr;
static struct ext_background_effect_surface_v1 *fx;
static struct wl_surface *on;
static gboolean can_blur;

static void caps(void *d, struct ext_background_effect_manager_v1 *m, uint32_t flags) {
    (void)d; (void)m;
    can_blur = flags & EXT_BACKGROUND_EFFECT_MANAGER_V1_CAPABILITY_BLUR;
}
static const struct ext_background_effect_manager_v1_listener mgr_l = { .capabilities = caps };
static void global(void *d, struct wl_registry *r, uint32_t name, const char *i, uint32_t v) {
    (void)d; (void)v;
    if (!strcmp(i, ext_background_effect_manager_v1_interface.name)) {
        mgr = wl_registry_bind(r, name, &ext_background_effect_manager_v1_interface, 1);
        ext_background_effect_manager_v1_add_listener(mgr, &mgr_l, NULL);
    } else if (!strcmp(i, "wl_compositor")) comp = wl_registry_bind(r, name, &wl_compositor_interface, 1);
}
static void gone(void *d, struct wl_registry *r, uint32_t n) { (void)d; (void)r; (void)n; }
static const struct wl_registry_listener reg_l = { global, gone };

gboolean blur_init(void) {
    GdkDisplay *gd = gdk_display_get_default();
    if (!GDK_IS_WAYLAND_DISPLAY(gd)) return FALSE;
    struct wl_display *d = gdk_wayland_display_get_wl_display(gd);
    struct wl_event_queue *q = wl_display_create_queue(d);
    struct wl_display *w = wl_proxy_create_wrapper(d);
    wl_proxy_set_queue((struct wl_proxy *)w, q);
    struct wl_registry *r = wl_display_get_registry(w);
    wl_proxy_wrapper_destroy(w);
    wl_registry_add_listener(r, &reg_l, NULL);
    wl_display_roundtrip_queue(d, q); /* globals */
    wl_display_roundtrip_queue(d, q); /* capabilities */
    return mgr && comp && can_blur;
}
/* Takes effect with the window's next frame. */
void blur_set(GdkWindow *win, int x, int y, int w, int h, int radius) {
    struct wl_surface *s = mgr && comp && can_blur && win ? gdk_wayland_window_get_wl_surface(win) : NULL;
    if (!s) return;
    if (s != on) {
        if (fx) ext_background_effect_surface_v1_destroy(fx);
        fx = ext_background_effect_manager_v1_get_background_effect(mgr, s);
        on = s;
    }
    struct wl_region *r = wl_compositor_create_region(comp);
    wl_region_add(r, x, y + radius, w, h - 2 * radius);
    for (int i = 0; i < radius; i++) { /* rounded corners, one line at a time */
        double k = radius - i - 0.5;
        int in = (int)ceil(radius - sqrt(radius * radius - k * k));
        wl_region_add(r, x + in, y + i, w - 2 * in, 1);
        wl_region_add(r, x + in, y + h - 1 - i, w - 2 * in, 1);
    }
    ext_background_effect_surface_v1_set_blur_region(fx, r);
    wl_region_destroy(r);
}
