/* Streams WebM/Opus in small ranged requests, decodes with libopus, plays through SDL.
 * One thread does everything; about 8 s of decoded audio is queued ahead. */
#include "pipit.h"
#include <SDL3/SDL.h>
#include <opus.h>
#include <string.h>

#define RATE    48000
#define BPS     (RATE * 4)          /* s16 stereo */
#define AHEAD   (8 * BPS)
#define CHUNK   (256 << 10)
#define MAXBUF  (2 << 20)

static GMutex m;
static GCond wake;
static int gen;                     /* bumped for every load/stop */
static char *want_id;
static double want_seek = -1, fed;  /* fed = track time at the end of the queue */
static gboolean paused;
static PState state;
static SDL_AudioStream *out;
static void (*cb_changed)(void), (*cb_ended)(void), (*cb_failed)(const char *);

typedef struct { int gen; char *msg; } Note;
static gboolean note_changed(gpointer p) { (void)p; cb_changed(); return G_SOURCE_REMOVE; }
static gboolean note_ended(gpointer p) {
    if (GPOINTER_TO_INT(p) == g_atomic_int_get(&gen)) cb_ended();
    return G_SOURCE_REMOVE;
}
static gboolean note_failed(gpointer p) {
    Note *n = p;
    if (n->gen == g_atomic_int_get(&gen)) cb_failed(n->msg);
    g_free(n->msg); g_free(n);
    return G_SOURCE_REMOVE;
}
static void set_state(int g, PState s) {
    g_mutex_lock(&m);
    gboolean same = g == gen;
    if (same) state = s;
    g_mutex_unlock(&m);
    if (same) g_idle_add(note_changed, NULL);
}

/* ---------------- ranged reader ---------------- */
typedef struct { const char *url; int gen; gboolean v4; GByteArray *buf; gint64 base, off; gboolean eof; long code; } Rd;

/* Pointer to n bytes at off, fetching as needed; NULL at the end, on error, or when cancelled. */
static const guint8 *need(Rd *r, gint64 n) {
    if (n > MAXBUF) return NULL;
    if (r->off < r->base || r->off > r->base + r->buf->len) {
        g_byte_array_set_size(r->buf, 0); r->base = r->off; r->eof = FALSE;
    }
    while (r->off + n > r->base + r->buf->len) {
        if (r->eof) return NULL;
        guint used = r->off - r->base;
        if (used) { g_byte_array_remove_range(r->buf, 0, used); r->base = r->off; }
        gint64 from = r->base + r->buf->len;
        guint before = r->buf->len;
        char range[64];
        for (int t = 0;; t++) {
            g_snprintf(range, sizeof range, "%" G_GINT64_FORMAT "-%" G_GINT64_FORMAT, from, from + CHUNK - 1);
            r->code = http_get(r->url, range, r->v4, &gen, r->gen, r->buf);
            if (r->code == 206) break;
            g_byte_array_set_size(r->buf, before);
            if (r->code == 416) { r->eof = TRUE; break; }
            if (t == 3 || r->code == 403 || g_atomic_int_get(&gen) != r->gen) return NULL;
            g_usleep(400000 << t);
        }
        if (r->buf->len - before < CHUNK) r->eof = TRUE;
    }
    return r->buf->data + (r->off - r->base);
}
static gboolean vint(Rd *r, gboolean keep_marker, gint64 *v) {
    const guint8 *p = need(r, 1);
    if (!p || !*p) return FALSE;
    int len = __builtin_clz(*p) - 23;
    if (!(p = need(r, len))) return FALSE;
    guint64 x = keep_marker ? p[0] : p[0] & (0xff >> len);
    gboolean unknown = !keep_marker && x == (guint64)(0xff >> len);
    for (int i = 1; i < len; i++) { x = x << 8 | p[i]; unknown &= p[i] == 0xff; }
    r->off += len;
    *v = unknown ? 0 : (gint64)x; /* unknown-size masters are entered anyway */
    return TRUE;
}

/* ---------------- playback ---------------- */
typedef enum { END, CANCELLED, FAILED } Result;
typedef struct { gint64 ms, pos; } Cue;

/* Blocks while enough is queued. FALSE when a load, stop or seek arrives. */
static gboolean room(int g, int limit) {
    g_mutex_lock(&m);
    while (gen == g && want_seek < 0 && SDL_GetAudioStreamQueued(out) > limit)
        g_cond_wait_until(&wake, &m, g_get_monotonic_time() + 100000);
    gboolean ok = gen == g && want_seek < 0;
    g_mutex_unlock(&m);
    return ok;
}
static Result play(Rd *r, OpusDecoder *dec) {
    GArray *cues = g_array_new(FALSE, FALSE, sizeof(Cue));
    gint64 seg = 0, cluster = 0, id, size;
    double drop = 0; /* discard audio before this time */
    int skip = 312;
    gboolean started = FALSE;
    Result res = FAILED;
    static opus_int16 pcm[5760 * 2];
    for (;;) {
        g_mutex_lock(&m);
        double to = want_seek;
        gboolean dead = gen != r->gen;
        /* Cues precede the audio, so a seek can be served once the first block is reached. */
        if (!dead && to >= 0 && cluster + (gint64)cues->len > 0) {
            want_seek = -1;
            SDL_ClearAudioStream(out);
            fed = drop = to;
        } else to = -1;
        g_mutex_unlock(&m);
        if (dead) { res = CANCELLED; break; }
        if (to >= 0) {
            gint64 pos = -1;
            for (guint i = 0; i < cues->len; i++) {
                Cue *c = &g_array_index(cues, Cue, i);
                if (c->ms <= to * 1000 || pos < 0) pos = c->pos;
            }
            if (pos >= 0) r->off = seg + pos;
            opus_decoder_ctl(dec, OPUS_RESET_STATE);
        }

        if (!vint(r, TRUE, &id) || !vint(r, FALSE, &size)) {
            if (g_atomic_int_get(&gen) != r->gen) res = CANCELLED;
            else if (started && r->eof) {
                SDL_FlushAudioStream(out);
                if (room(r->gen, 0)) res = END;
                else if (g_atomic_int_get(&gen) != r->gen) res = CANCELLED;
                else { cluster = MAX(cluster, 1); continue; } /* seek after the end was buffered */
            }
            break;
        }
        switch (id) {
        case 0x18538067: seg = r->off; continue;                    /* Segment */
        case 0x1654AE6B: case 0xAE:                                 /* Tracks, TrackEntry */
        case 0x1C53BB6B: case 0xBB: case 0xB7:                      /* Cues, CuePoint, positions */
        case 0x1F43B675: case 0xA0: continue;                       /* Cluster, BlockGroup */
        case 0x63A2: case 0xB3: case 0xF1: case 0xE7: case 0xA3: case 0xA1: break;
        default: r->off += size; continue;
        }
        const guint8 *p = need(r, size);
        if (!p) { if (g_atomic_int_get(&gen) != r->gen) res = CANCELLED; break; }
        if (id == 0xA3 || id == 0xA1) {
            if (size > 4 && !(p[3] & 0x06)) {
                gint64 ms = cluster + (gint16)(p[1] << 8 | p[2]);
                int n = opus_decode(dec, p + 4, size - 4, pcm, 5760, 0);
                double t = ms / 1000.0;
                int from = 0;
                if (n > 0) {
                    if (!started && ms == 0) from = MIN(skip, n);
                    if (t < drop) from = MAX(from, MIN(n, (int)((drop - t) * RATE)));
                    if (from < n) {
                        g_mutex_lock(&m);
                        if (gen == r->gen && want_seek < 0) {
                            SDL_PutAudioStreamData(out, pcm + from * 2, (n - from) * 4);
                            fed = t + (double)n / RATE;
                        }
                        g_mutex_unlock(&m);
                        if (!started) { started = TRUE; set_state(r->gen, paused ? P_PAUSED : P_PLAYING); }
                    }
                }
                r->off += size;
                room(r->gen, AHEAD);
                continue;
            }
        } else if (id == 0x63A2) {
            if (size >= 12) skip = p[10] | p[11] << 8;
        } else {
            gint64 v = 0;
            for (int i = 0; i < size && i < 8; i++) v = v << 8 | p[i];
            if (id == 0xE7) cluster = v;
            else if (id == 0xB3) { Cue c = { v, -1 }; g_array_append_val(cues, c); }
            else if (cues->len) g_array_index(cues, Cue, cues->len - 1).pos = v;
        }
        r->off += size;
    }
    g_array_unref(cues);
    return res;
}

static gpointer audio_thread(gpointer u) {
    int done = 0; (void)u;
    OpusDecoder *dec = opus_decoder_create(RATE, 2, NULL);
    for (;;) {
        g_mutex_lock(&m);
        while (gen == done || !want_id) { done = gen; g_cond_wait(&wake, &m); }
        int g = done = gen;
        char *id = g_strdup(want_id);
        g_mutex_unlock(&m);

        char *err = NULL;
        Result res = FAILED;
        /* A 403 usually means the link expired or was issued to our other IP family: retry on IPv4. */
        for (int v4 = 0; v4 < 2 && res == FAILED; v4++) {
            char *url = yt_resolve(id, v4, &gen, g, &err);
            if (!url) { if (g_atomic_int_get(&gen) != g) res = CANCELLED; break; }
            Rd r = { .url = url, .gen = g, .v4 = v4, .buf = g_byte_array_sized_new(CHUNK * 2) };
            opus_decoder_ctl(dec, OPUS_RESET_STATE);
            g_mutex_lock(&m);
            if (v4 && fed > 0 && want_seek < 0) want_seek = fed; /* resume where it broke */
            g_mutex_unlock(&m);
            res = play(&r, dec);
            if (res == FAILED) {
                yt_forget(id);
                g_free(err);
                err = r.code ? g_strdup_printf("YouTube refused the stream (%ld)", r.code)
                             : g_strdup("Connection lost");
            }
            g_byte_array_unref(r.buf);
            g_free(url);
        }
        if (res == END) { set_state(g, P_STOPPED); g_idle_add(note_ended, GINT_TO_POINTER(g)); }
        else if (res == FAILED) {
            set_state(g, P_STOPPED);
            Note *n = g_new(Note, 1);
            n->gen = g; n->msg = err ? err : g_strdup("Could not play this track"); err = NULL;
            g_idle_add(note_failed, n);
        }
        g_free(err); g_free(id);
    }
    return NULL;
}

/* ---------------- main-thread API ---------------- */
gboolean player_init(void (*changed)(void), void (*ended)(void), void (*failed)(const char *)) {
    cb_changed = changed; cb_ended = ended; cb_failed = failed;
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_STREAM_ROLE, "Music");
    SDL_SetAppMetadata("Pipit", NULL, "org.pipit.Player");
    SDL_AudioSpec s = { SDL_AUDIO_S16, 2, RATE };
    if (!SDL_Init(SDL_INIT_AUDIO)) return FALSE;
    out = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &s, NULL, NULL);
    if (!out) return FALSE;
    g_thread_unref(g_thread_new("audio", audio_thread, NULL));
    return TRUE;
}
static void begin(const char *id, gboolean pause) {
    g_mutex_lock(&m);
    g_atomic_int_inc(&gen);
    g_free(want_id); want_id = g_strdup(id);
    want_seek = -1; fed = 0; paused = pause;
    state = id ? P_LOADING : P_STOPPED;
    SDL_ClearAudioStream(out);
    if (pause) SDL_PauseAudioStreamDevice(out); else SDL_ResumeAudioStreamDevice(out);
    g_cond_broadcast(&wake);
    g_mutex_unlock(&m);
    cb_changed();
}
void player_load(const char *id, gboolean pause) { begin(id, pause); }
void player_stop(void) { begin(NULL, TRUE); }
static gpointer prefetch(gpointer id) {
    g_free(yt_resolve(id, FALSE, NULL, 0, NULL));
    g_free(id);
    return NULL;
}
void player_prefetch(const char *id) { g_thread_unref(g_thread_new("prefetch", prefetch, g_strdup(id))); }
void player_pause(gboolean p) {
    g_mutex_lock(&m);
    paused = p;
    if (state == P_PLAYING || state == P_PAUSED) state = p ? P_PAUSED : P_PLAYING;
    if (p) SDL_PauseAudioStreamDevice(out); else SDL_ResumeAudioStreamDevice(out);
    g_mutex_unlock(&m);
    cb_changed();
}
void player_seek(double s) {
    g_mutex_lock(&m);
    if (state != P_STOPPED) { want_seek = MAX(s, 0); g_cond_broadcast(&wake); }
    g_mutex_unlock(&m);
}
void player_volume(double v) { SDL_SetAudioStreamGain(out, v * v); }
double player_pos(void) {
    g_mutex_lock(&m);
    double p = want_seek >= 0 ? want_seek : fed - (double)SDL_GetAudioStreamQueued(out) / BPS;
    g_mutex_unlock(&m);
    return MAX(p, 0);
}
PState player_state(void) { g_mutex_lock(&m); PState s = state; g_mutex_unlock(&m); return s; }
