#pragma once
#include <gdk/gdk.h>
gboolean blur_init(void); /* TRUE when the compositor can blur behind us */
void blur_set(GdkWindow *win, int x, int y, int w, int h, int radius);
