#pragma once
#include <glib.h>
#include <gio/gio.h>

/* ---- tracks (ref-counted, immutable) ---- */
typedef struct { char *id, *title, *artist, *album, *thumb; int dur; } Track;
Track *track_new(const char *id, const char *title, const char *artist,
                 const char *album, const char *thumb, int dur);
Track *track_ref(Track *t);
void   track_unref(gpointer t);
GPtrArray *tracks_new(void);

/* ---- net.c: HTTP and YouTube ---- */
void    net_init(void);
/* range NULL = whole body. Returns the HTTP status, 0 on network failure. */
long    http_get(const char *url, const char *range, gboolean v4, const int *gen, int want,
                 GByteArray *out);
/* Blocking; call from a worker thread. NULL on failure. more = continuation token (in/out). */
GPtrArray *yt_search(const char *query, gboolean videos, char **more);
GPtrArray *yt_radio(const char *video_id);
/* Blocking. Direct audio URL through yt-dlp; stops early once *gen != want. */
char   *yt_resolve(const char *video_id, gboolean v4, const int *gen, int want, char **err);
void    yt_forget(const char *video_id);

/* ---- player.c: streaming WebM/Opus player. Callbacks run on the main thread. ---- */
typedef enum { P_STOPPED, P_LOADING, P_PLAYING, P_PAUSED } PState;
gboolean player_init(void (*changed)(void), void (*ended)(void), void (*failed)(const char *));
void   player_load(const char *video_id, gboolean paused);
void   player_prefetch(const char *video_id);
void   player_pause(gboolean paused);
void   player_seek(double seconds);
void   player_volume(double v);           /* 0..1 */
void   player_stop(void);
double player_pos(void);
PState player_state(void);

/* ---- mpris.c: media keys and desktop media controls ---- */
void mpris_init(GDBusConnection *bus);
void mpris_update(void);
void mpris_seeked(void);

/* ---- implemented by main.c for mpris.c ---- */
Track *app_current(void);
void app_toggle(void);
void app_next(void);
void app_prev(void);
void app_raise(void);
void app_quit(void);
double app_get_volume(void);
void app_set_volume(double v);
