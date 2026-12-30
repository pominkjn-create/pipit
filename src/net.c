#include "pipit.h"
#include <curl/curl.h>
#include <json-glib/json-glib.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <string.h>
#include <unistd.h>

#define API "https://music.youtube.com/youtubei/v1/"
#define SEP " \xe2\x80\xa2 "

Track *track_new(const char *id, const char *title, const char *artist,
                 const char *album, const char *thumb, int dur) {
    Track *t = g_atomic_rc_box_new0(Track);
    t->id = g_strdup(id); t->title = g_strdup(title ? title : "Untitled");
    t->artist = g_strdup(artist ? artist : ""); t->album = g_strdup(album ? album : "");
    t->thumb = g_strdup(thumb ? thumb : ""); t->dur = dur;
    return t;
}
Track *track_ref(Track *t) { return g_atomic_rc_box_acquire(t); }
static void track_clear(gpointer p) {
    Track *t = p;
    g_free(t->id); g_free(t->title); g_free(t->artist); g_free(t->album); g_free(t->thumb);
}
void track_unref(gpointer t) { if (t) g_atomic_rc_box_release_full(t, track_clear); }
GPtrArray *tracks_new(void) { return g_ptr_array_new_with_free_func(track_unref); }

/* ---------------- HTTP ---------------- */
static GPrivate curl_key = G_PRIVATE_INIT((GDestroyNotify)curl_easy_cleanup);
void net_init(void) { curl_global_init(CURL_GLOBAL_DEFAULT); }

typedef struct { GByteArray *out; const int *gen; int want; } Sink;
static size_t on_data(char *p, size_t s, size_t n, void *u) {
    Sink *k = u;
    if (k->out->len + s * n > 32u << 20) return 0;
    g_byte_array_append(k->out, (guint8 *)p, s * n);
    return s * n;
}
static int on_progress(void *u, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d) {
    Sink *k = u; (void)a; (void)b; (void)c; (void)d;
    return k->gen && g_atomic_int_get(k->gen) != k->want;
}
static long request(const char *url, const char *range, const char *post, gboolean v4,
                    const int *gen, int want, GByteArray *out) {
    CURL *c = g_private_get(&curl_key);
    if (!c) g_private_set(&curl_key, c = curl_easy_init());
    curl_easy_reset(c); /* keeps the connection alive, clears options */
    Sink k = { out, gen, want };
    long code = 0;
    struct curl_slist *h = NULL;
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "https");
    curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS_STR, "https");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1000L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 15L);
    curl_easy_setopt(c, CURLOPT_BUFFERSIZE, 16384L);
    curl_easy_setopt(c, CURLOPT_MAXCONNECTS, 2L);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, on_data);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &k);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, on_progress);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, &k);
    if (v4) curl_easy_setopt(c, CURLOPT_IPRESOLVE, (long)CURL_IPRESOLVE_V4);
    if (range) curl_easy_setopt(c, CURLOPT_RANGE, range);
    if (post) {
        h = curl_slist_append(NULL, "Content-Type: application/json");
        curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
        curl_easy_setopt(c, CURLOPT_POSTFIELDS, post);
        curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
    }
    if (curl_easy_perform(c) == CURLE_OK) curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    curl_slist_free_all(h);
    return code;
}
long http_get(const char *url, const char *range, gboolean v4, const int *gen, int want,
              GByteArray *out) {
    return request(url, range, NULL, v4, gen, want, out);
}

/* ---------------- JSON helpers ---------------- */
/* Walks "a/b/0/c"; NULL when any step is missing. */
static JsonNode *at(JsonNode *n, const char *path) {
    char **p = g_strsplit(path, "/", -1);
    for (int i = 0; p[i] && n; i++) {
        if (JSON_NODE_HOLDS_OBJECT(n)) n = json_object_get_member(json_node_get_object(n), p[i]);
        else if (JSON_NODE_HOLDS_ARRAY(n)) {
            JsonArray *a = json_node_get_array(n);
            guint k = (guint)atoi(p[i]);
            n = k < json_array_get_length(a) ? json_array_get_element(a, k) : NULL;
        } else n = NULL;
    }
    g_strfreev(p);
    return n;
}
static const char *str(JsonNode *n, const char *path) {
    n = at(n, path);
    return n && JSON_NODE_HOLDS_VALUE(n) ? json_node_get_string(n) : NULL;
}
static void find(JsonNode *n, const char *key, GPtrArray *out) {
    if (JSON_NODE_HOLDS_OBJECT(n)) {
        JsonObjectIter it; const char *k; JsonNode *v;
        json_object_iter_init(&it, json_node_get_object(n));
        while (json_object_iter_next(&it, &k, &v))
            if (!strcmp(k, key)) g_ptr_array_add(out, v); else find(v, key, out);
    } else if (JSON_NODE_HOLDS_ARRAY(n)) {
        JsonArray *a = json_node_get_array(n);
        for (guint i = 0; i < json_array_get_length(a); i++) find(json_array_get_element(a, i), key, out);
    }
}
static char *runs(JsonNode *n) {
    GString *s = g_string_new(NULL);
    n = n ? at(n, "runs") : NULL;
    if (n && JSON_NODE_HOLDS_ARRAY(n)) {
        JsonArray *a = json_node_get_array(n);
        for (guint i = 0; i < json_array_get_length(a); i++) {
            const char *t = str(json_array_get_element(a, i), "text");
            if (t) g_string_append(s, t);
        }
    }
    return g_string_free(s, FALSE);
}
static int seconds(const char *s) { /* "1:02:03", or -1 */
    int total = 0, part = 0, colons = 0;
    if (!s || !g_ascii_isdigit(*s)) return -1;
    for (; *s; s++) {
        if (g_ascii_isdigit(*s)) part = part * 10 + *s - '0';
        else if (*s == ':') { total = (total + part) * 60; part = 0; colons++; }
        else return -1;
    }
    return colons ? total + part : -1;
}
static JsonNode *call(const char *endpoint, const char *key1, const char *val1,
                      const char *key2, const char *val2, const char *more) {
    JsonBuilder *b = json_builder_new();
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "context"); json_builder_begin_object(b);
    json_builder_set_member_name(b, "client"); json_builder_begin_object(b);
    json_builder_set_member_name(b, "clientName"); json_builder_add_string_value(b, "WEB_REMIX");
    json_builder_set_member_name(b, "clientVersion"); json_builder_add_string_value(b, "1.20261201.01.00");
    json_builder_set_member_name(b, "hl"); json_builder_add_string_value(b, "en");
    json_builder_end_object(b); json_builder_end_object(b);
    if (key1) { json_builder_set_member_name(b, key1); json_builder_add_string_value(b, val1); }
    if (key2) { json_builder_set_member_name(b, key2); json_builder_add_string_value(b, val2); }
    json_builder_end_object(b);
    JsonNode *root = json_builder_get_root(b);
    char *body = json_to_string(root, FALSE);
    json_node_unref(root); g_object_unref(b);

    char *esc = more ? g_uri_escape_string(more, NULL, FALSE) : NULL;
    char *url = esc ? g_strdup_printf(API "%s?prettyPrint=false&type=next&ctoken=%s&continuation=%s", endpoint, esc, esc)
                    : g_strdup_printf(API "%s?prettyPrint=false", endpoint);
    GByteArray *out = g_byte_array_new();
    long code = request(url, NULL, body, FALSE, NULL, 0, out);
    JsonNode *n = NULL;
    if (code == 200 && out->len) {
        JsonParser *p = json_parser_new_immutable();
        if (json_parser_load_from_data(p, (char *)out->data, out->len, NULL)) n = json_parser_steal_root(p);
        g_object_unref(p);
    }
    g_byte_array_unref(out);
    g_free(url); g_free(esc); g_free(body);
    return n;
}

/* ---------------- YouTube Music ---------------- */
GPtrArray *yt_search(const char *query, gboolean videos, char **more) {
    char *tok = *more; *more = NULL;
    JsonNode *n = tok ? call("search", NULL, NULL, NULL, NULL, tok)
                      : call("search", "query", query, "params",
                             videos ? "EgWKAQIQAWoKEAkQChAFEAMQBA==" : "EgWKAQIIAWoKEAkQBRAKEAMQBA==", NULL);
    g_free(tok);
    if (!n) return NULL;
    GPtrArray *res = tracks_new(), *items = g_ptr_array_new(), *c = g_ptr_array_new();
    find(n, "musicResponsiveListItemRenderer", items);
    for (guint i = 0; i < items->len; i++) {
        JsonNode *it = items->pdata[i];
        const char *id = str(it, "playlistItemData/videoId");
        if (!id) id = str(it, "overlay/musicItemThumbnailOverlayRenderer/content/musicPlayButtonRenderer/playNavigationEndpoint/watchEndpoint/videoId");
        if (!id) continue;
        #define COL "/musicResponsiveListItemFlexColumnRenderer/text"
        char *title = runs(at(it, "flexColumns/0" COL)), *meta = runs(at(it, "flexColumns/1" COL));
        char **f = g_strsplit(meta, SEP, -1);
        guint k = g_strv_length(f);
        int dur = k ? seconds(f[k - 1]) : -1;
        g_ptr_array_add(res, track_new(id, title, k ? f[0] : "", !videos && k > 2 ? f[1] : "",
            str(it, "thumbnail/musicThumbnailRenderer/thumbnail/thumbnails/0/url"), MAX(dur, 0)));
        g_strfreev(f); g_free(title); g_free(meta);
    }
    find(n, "nextContinuationData", c);
    if (c->len) *more = g_strdup(str(c->pdata[0], "continuation"));
    g_ptr_array_unref(items); g_ptr_array_unref(c);
    json_node_unref(n);
    return res;
}

GPtrArray *yt_radio(const char *id) {
    char *list = g_strconcat("RDAMVM", id, NULL);
    JsonNode *n = call("next", "videoId", id, "playlistId", list, NULL);
    g_free(list);
    if (!n) return NULL;
    GPtrArray *res = tracks_new(), *items = g_ptr_array_new();
    find(n, "playlistPanelVideoRenderer", items);
    for (guint i = 0; i < items->len; i++) {
        JsonNode *it = items->pdata[i];
        const char *vid = str(it, "videoId");
        if (!vid || !strcmp(vid, id)) continue;
        char *title = runs(at(it, "title")), *by = runs(at(it, "longBylineText")), *len = runs(at(it, "lengthText"));
        char **f = g_strsplit(by, SEP, -1);
        g_ptr_array_add(res, track_new(vid, title, f[0] ? f[0] : "", "",
            str(it, "thumbnail/thumbnails/0/url"), MAX(seconds(len), 0)));
        g_strfreev(f); g_free(title); g_free(by); g_free(len);
    }
    g_ptr_array_unref(items);
    json_node_unref(n);
    return res;
}

/* ---------------- stream URLs (yt-dlp) ---------------- */
typedef struct { char *url; gint64 until; } Hit;
static void hit_free(gpointer p) { Hit *h = p; g_free(h->url); g_free(h); }
static GMutex cache_m;
static GHashTable *cache;

void yt_forget(const char *id) {
    g_mutex_lock(&cache_m);
    if (cache) g_hash_table_remove(cache, id);
    g_mutex_unlock(&cache_m);
}

/* System yt-dlp if installed, else the private copy that install.sh downloaded. */
static gboolean ytdlp_argv(GPtrArray *a) {
    char *sys = g_find_program_in_path("yt-dlp");
    if (sys) { g_ptr_array_add(a, sys); return FALSE; }
    g_ptr_array_add(a, g_strdup("python3"));
    g_ptr_array_add(a, g_strdup("-I"));
    g_ptr_array_add(a, g_build_filename(g_get_user_data_dir(), "pipit", "yt-dlp", NULL));
    return TRUE;
}
static int run(GPtrArray *a, const int *gen, int want, GString *out, GString *err) {
    GPid pid; int fd[2], st = -1;
    g_ptr_array_add(a, NULL);
    if (!g_spawn_async_with_pipes(NULL, (char **)a->pdata, NULL,
            G_SPAWN_SEARCH_PATH | G_SPAWN_DO_NOT_REAP_CHILD, NULL, NULL, &pid, NULL, &fd[0], &fd[1], NULL)) return -1;
    struct pollfd p[2] = { { fd[0], POLLIN, 0 }, { fd[1], POLLIN, 0 } };
    gint64 end = g_get_monotonic_time() + (gint64)60 * G_USEC_PER_SEC;
    while (p[0].fd >= 0 || p[1].fd >= 0) {
        if (g_get_monotonic_time() > end || (gen && g_atomic_int_get(gen) != want)) { kill(pid, SIGTERM); break; }
        poll(p, 2, 100);
        for (int i = 0; i < 2; i++) if (p[i].fd >= 0 && p[i].revents) {
            char b[4096]; ssize_t r = read(p[i].fd, b, sizeof b);
            if (r > 0) g_string_append_len(i ? err : out, b, r); else p[i].fd = -1;
        }
    }
    close(fd[0]); close(fd[1]);
    waitpid(pid, &st, 0);
    g_spawn_close_pid(pid);
    return st;
}
static void args(GPtrArray *a, ...) {
    va_list v; const char *s;
    va_start(v, a);
    while ((s = va_arg(v, const char *))) g_ptr_array_add(a, g_strdup(s));
    va_end(v);
}

char *yt_resolve(const char *id, gboolean v4, const int *gen, int want, char **errmsg) {
    static int updated;
    gint64 now = g_get_real_time() / G_USEC_PER_SEC;
    char *url = NULL;
    g_mutex_lock(&cache_m);
    if (!cache) cache = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, hit_free);
    Hit *h = g_hash_table_lookup(cache, id);
    if (h && h->until > now) url = g_strdup(h->url);
    g_mutex_unlock(&cache_m);
    if (url) return url;

    for (int attempt = 0; attempt < 2 && !url; attempt++) {
        GPtrArray *a = g_ptr_array_new_with_free_func(g_free);
        GString *out = g_string_new(NULL), *err = g_string_new(NULL);
        gboolean own = ytdlp_argv(a);
        args(a, "--ignore-config", "--no-playlist", "--no-warnings", "--js-runtimes", "deno",
             "--js-runtimes", "quickjs", "-f", "ba[acodec=opus][ext=webm]", "--print", "urls", NULL);
        if (v4) args(a, "-4", NULL);
        args(a, "--", id, NULL);
        int st = run(a, gen, want, out, err);
        g_ptr_array_unref(a);
        gboolean cancelled = gen && g_atomic_int_get(gen) != want;
        g_strstrip(out->str);
        if (st == 0 && g_str_has_prefix(out->str, "https://")) {
            url = g_strndup(out->str, strcspn(out->str, "\n"));
            const char *e = strstr(url, "expire=");
            Hit *n = g_new(Hit, 1);
            n->url = g_strdup(url);
            n->until = (e ? g_ascii_strtoll(e + 7, NULL, 10) : now + 3600) - 1800;
            g_mutex_lock(&cache_m);
            if (g_hash_table_size(cache) > 50) g_hash_table_remove_all(cache);
            g_hash_table_replace(cache, g_strdup(id), n);
            g_mutex_unlock(&cache_m);
        } else if (!cancelled && errmsg) {
            char *m = strstr(err->str, "ERROR: ");
            g_free(*errmsg);
            *errmsg = m ? g_strndup(m + 7, strcspn(m + 7, "\n")) : g_strdup("yt-dlp could not be run");
        }
        g_string_free(out, TRUE); g_string_free(err, TRUE);
        if (url || cancelled) break;
        /* YouTube changes often: refresh our private yt-dlp once per session, then retry. */
        if (!own || !g_atomic_int_compare_and_exchange(&updated, 0, 1)) break;
        a = g_ptr_array_new_with_free_func(g_free);
        out = g_string_new(NULL); err = g_string_new(NULL);
        ytdlp_argv(a); args(a, "--ignore-config", "-U", NULL);
        run(a, gen, want, out, err);
        g_ptr_array_unref(a); g_string_free(out, TRUE); g_string_free(err, TRUE);
    }
    return url;
}
