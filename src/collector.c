#define _GNU_SOURCE
#include "db.h"
#include "sqlite_dl.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define CONN_CAP 16384
#define AGG_CAP  8192
#define MAX_INBOUND_USERS 64
#define MAX_HTTP_BODY (8 * 1024 * 1024)

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_reload = 0;

static void on_sigterm(int sig) {
    (void)sig;
    g_stop = 1;
}

static void on_sighup(int sig) {
    (void)sig;
    g_reload = 1;
}

typedef struct {
    char clash_host[64];
    int clash_port;
    char clash_secret[128];
    char db_path[256];
    char inbound_users_path[256];
    int poll_ms;
    int flush_sec;
} collector_cfg_t;

typedef struct {
    char key[64];
    char user[64];
} inbound_user_map_t;

static inbound_user_map_t g_iumap[MAX_INBOUND_USERS];
static int g_iumap_len = 0;

static void load_inbound_users(const char *path) {
    g_iumap_len = 0;
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f) && g_iumap_len < MAX_INBOUND_USERS) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        if (len == 0 || line[0] == '#') continue;
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        *tab = '\0';
        const char *k = line;
        const char *v = tab + 1;
        if (*k && *v) {
            snprintf(g_iumap[g_iumap_len].key, sizeof(g_iumap[g_iumap_len].key), "%s", k);
            snprintf(g_iumap[g_iumap_len].user, sizeof(g_iumap[g_iumap_len].user), "%s", v);
            g_iumap_len++;
        }
    }
    fclose(f);
}

static const char *lookup_inbound_user(const char *type_tag) {
    for (int i = 0; i < g_iumap_len; i++) {
        if (strcmp(g_iumap[i].key, type_tag) == 0) {
            return g_iumap[i].user;
        }
    }
    return NULL;
}

static int load_config(const char *path, collector_cfg_t *cfg) {
    snprintf(cfg->clash_host, sizeof(cfg->clash_host), "127.0.0.1");
    cfg->clash_port = 19090;
    cfg->clash_secret[0] = '\0';
    snprintf(cfg->db_path, sizeof(cfg->db_path), "/var/lib/proxy-traffic-stat/stats.db");
    snprintf(cfg->inbound_users_path, sizeof(cfg->inbound_users_path), "/etc/proxy-traffic-stat/inbound_users.tsv");
    cfg->poll_ms = 1000;
    cfg->flush_sec = 300;

    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        if (len == 0 || line[0] == '#') continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        const char *k = line;
        const char *v = eq + 1;
        if (strcmp(k, "CLASH_HOST") == 0) {
            snprintf(cfg->clash_host, sizeof(cfg->clash_host), "%s", v);
        } else if (strcmp(k, "CLASH_PORT") == 0) {
            cfg->clash_port = atoi(v);
        } else if (strcmp(k, "CLASH_SECRET") == 0) {
            snprintf(cfg->clash_secret, sizeof(cfg->clash_secret), "%s", v);
        } else if (strcmp(k, "DB_PATH") == 0) {
            snprintf(cfg->db_path, sizeof(cfg->db_path), "%s", v);
        } else if (strcmp(k, "INBOUND_USERS_PATH") == 0) {
            snprintf(cfg->inbound_users_path, sizeof(cfg->inbound_users_path), "%s", v);
        } else if (strcmp(k, "POLL_MS") == 0) {
            int p = atoi(v);
            if (p >= 200 && p <= 5000) cfg->poll_ms = p;
        } else if (strcmp(k, "FLUSH_SEC") == 0) {
            int fl = atoi(v);
            if (fl >= 30 && fl <= 3600) cfg->flush_sec = fl;
        }
    }
    fclose(f);
    return 0;
}

/* ---------------- Hash Helpers & Tables ---------------- */

static uint64_t fnv1a(const char *s) {
    uint64_t h = 14695981039346656037ULL;
    while (*s) {
        h ^= (unsigned char)*s++;
        h *= 1099511628211ULL;
    }
    return h;
}

typedef struct {
    uint8_t state; /* 0=empty, 1=used, 2=tomb */
    char id[40];
    uint64_t last_up;
    uint64_t last_down;
    uint64_t last_tick;
} conn_slot_t;

static conn_slot_t *g_conns = NULL;
static size_t g_conn_used = 0;

static void conn_rehash_and_sweep(uint64_t cur_tick) {
    conn_slot_t *fresh = calloc(CONN_CAP, sizeof(conn_slot_t));
    if (!fresh) return;
    size_t new_used = 0;
    for (size_t i = 0; i < CONN_CAP; i++) {
        if (g_conns[i].state == 1 && (cur_tick - g_conns[i].last_tick) <= 15) {
            uint64_t idx = fnv1a(g_conns[i].id) & (CONN_CAP - 1);
            while (fresh[idx].state == 1) {
                idx = (idx + 1) & (CONN_CAP - 1);
            }
            fresh[idx] = g_conns[i];
            new_used++;
        }
    }
    free(g_conns);
    g_conns = fresh;
    g_conn_used = new_used;
}

static void conn_update(const char *id, uint64_t up, uint64_t down, uint64_t tick,
                        uint64_t *delta_up, uint64_t *delta_down) {
    *delta_up = 0;
    *delta_down = 0;
    if (g_conn_used > (CONN_CAP * 65) / 100) {
        conn_rehash_and_sweep(tick);
    }

    uint64_t idx = fnv1a(id) & (CONN_CAP - 1);
    ssize_t first_tomb = -1;
    for (size_t probe = 0; probe < CONN_CAP; probe++) {
        conn_slot_t *s = &g_conns[idx];
        if (s->state == 0) {
            size_t ins = (first_tomb >= 0) ? (size_t)first_tomb : (size_t)idx;
            conn_slot_t *dst = &g_conns[ins];
            dst->state = 1;
            snprintf(dst->id, sizeof(dst->id), "%s", id);
            dst->last_up = up;
            dst->last_down = down;
            dst->last_tick = tick;
            g_conn_used++;
            *delta_up = up;
            *delta_down = down;
            return;
        }
        if (s->state == 2) {
            if (first_tomb < 0) first_tomb = (ssize_t)idx;
        } else if (strcmp(s->id, id) == 0) {
            *delta_up = (up >= s->last_up) ? (up - s->last_up) : 0;
            *delta_down = (down >= s->last_down) ? (down - s->last_down) : 0;
            s->last_up = up;
            s->last_down = down;
            s->last_tick = tick;
            return;
        }
        idx = (idx + 1) & (CONN_CAP - 1);
    }
}

typedef struct {
    uint8_t used;
    agg_row_t row;
} agg_slot_t;

static agg_slot_t *g_agg = NULL;
static size_t g_agg_used = 0;

static uint64_t hash_agg_key(const char *cip, const char *usr, const char *tgt) {
    uint64_t h = fnv1a(cip);
    h ^= fnv1a(usr) * 0x9e3779b97f4a7c15ULL;
    h ^= fnv1a(tgt) * 0xbf58476d1ce4e5b9ULL;
    return h;
}

static void agg_add(const char *cip, const char *usr, const char *tgt,
                    uint64_t rx, uint64_t tx, int *need_flush) {
    if (rx == 0 && tx == 0) return;
    uint64_t idx = hash_agg_key(cip, usr, tgt) & (AGG_CAP - 1);
    for (size_t probe = 0; probe < AGG_CAP; probe++) {
        agg_slot_t *s = &g_agg[idx];
        if (!s->used) {
            s->used = 1;
            snprintf(s->row.client_ip, sizeof(s->row.client_ip), "%s", cip);
            snprintf(s->row.user, sizeof(s->row.user), "%s", usr);
            snprintf(s->row.target, sizeof(s->row.target), "%s", tgt);
            s->row.rx_bytes = rx;
            s->row.tx_bytes = tx;
            g_agg_used++;
            if (g_agg_used >= (AGG_CAP * 70) / 100) *need_flush = 1;
            return;
        }
        if (strcmp(s->row.client_ip, cip) == 0 &&
            strcmp(s->row.user, usr) == 0 &&
            strcmp(s->row.target, tgt) == 0) {
            s->row.rx_bytes += rx;
            s->row.tx_bytes += tx;
            return;
        }
        idx = (idx + 1) & (AGG_CAP - 1);
    }
    *need_flush = 1;
}

static int flush_agg_to_db(sqlite_api_t *api, sqlite3 *db, const char *stat_date) {
    agg_row_t *list = NULL;
    size_t cnt = 0;
    if (g_agg_used > 0) {
        list = malloc(g_agg_used * sizeof(agg_row_t));
        if (!list) return -1;
        for (size_t i = 0; i < AGG_CAP; i++) {
            if (g_agg[i].used) {
                list[cnt++] = g_agg[i].row;
            }
        }
    }
    char updated_at[40];
    format_iso_now(updated_at, sizeof(updated_at));
    int rc = db_flush_staging(api, db, stat_date, updated_at, list, cnt);
    free(list);
    if (rc == 0) {
        memset(g_agg, 0, AGG_CAP * sizeof(agg_slot_t));
        g_agg_used = 0;
    }
    return rc;
}

/* ---------------- Minimal HTTP/1.1 Keep-Alive Client ---------------- */

typedef struct {
    int fd;
    char *buf;
    size_t cap;
    size_t len;
} http_conn_t;

static void http_close(http_conn_t *hc) {
    if (hc->fd >= 0) {
        close(hc->fd);
        hc->fd = -1;
    }
    hc->len = 0;
}

static int http_connect(http_conn_t *hc, const char *host, int port) {
    http_close(hc);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    struct timeval tv = { .tv_sec = 3, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &sa.sin_addr) != 1) {
        close(fd);
        return -1;
    }
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        close(fd);
        return -1;
    }
    hc->fd = fd;
    hc->len = 0;
    return 0;
}

static int http_ensure_cap(http_conn_t *hc, size_t needed) {
    if (needed <= hc->cap) return 0;
    if (needed > MAX_HTTP_BODY + 16384) return -1;
    size_t new_cap = hc->cap ? hc->cap : 65536;
    while (new_cap < needed) new_cap *= 2;
    if (new_cap > MAX_HTTP_BODY + 16384) new_cap = MAX_HTTP_BODY + 16384;
    char *nb = realloc(hc->buf, new_cap);
    if (!nb) return -1;
    hc->buf = nb;
    hc->cap = new_cap;
    return 0;
}

static int send_all(int fd, const char *data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, data + sent, len - sent, MSG_NOSIGNAL);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return -1;
        }
        sent += (size_t)n;
    }
    return 0;
}

static char *find_header_end(char *buf, size_t len) {
    if (len < 4) return NULL;
    for (size_t i = 0; i + 3 < len; i++) {
        if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n') {
            return buf + i + 4;
        }
    }
    return NULL;
}

static int http_get_connections(http_conn_t *hc, const collector_cfg_t *cfg,
                                char **out_body, size_t *out_len) {
    if (hc->fd < 0 && http_connect(hc, cfg->clash_host, cfg->clash_port) != 0) {
        return -1;
    }

    char req[512];
    int req_len = snprintf(req, sizeof(req),
        "GET /connections HTTP/1.1\r\n"
        "Host: %s:%d\r\n"
        "Authorization: Bearer %s\r\n"
        "Connection: keep-alive\r\n\r\n",
        cfg->clash_host, cfg->clash_port, cfg->clash_secret);
    if (req_len <= 0 || req_len >= (int)sizeof(req)) return -1;

    if (send_all(hc->fd, req, (size_t)req_len) != 0) {
        if (http_connect(hc, cfg->clash_host, cfg->clash_port) != 0 ||
            send_all(hc->fd, req, (size_t)req_len) != 0) {
            http_close(hc);
            return -1;
        }
    }

    hc->len = 0;
    if (http_ensure_cap(hc, 65536) != 0) return -1;

    char *body_start = NULL;
    while ((body_start = find_header_end(hc->buf, hc->len)) == NULL) {
        if (hc->len >= 16384) {
            http_close(hc);
            return -1;
        }
        ssize_t n = recv(hc->fd, hc->buf + hc->len, hc->cap - hc->len - 1, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            http_close(hc);
            return -1;
        }
        hc->len += (size_t)n;
        hc->buf[hc->len] = '\0';
    }

    size_t hdr_len = (size_t)(body_start - hc->buf);
    hc->buf[hdr_len - 1] = '\0';
    int status = 0;
    if (sscanf(hc->buf, "HTTP/%*d.%*d %d", &status) != 1 || status != 200) {
        http_close(hc);
        return -1;
    }

    long content_len = -1;
    int chunked = 0;
    int conn_close = 0;
    char *line = hc->buf;
    while (line && line < hc->buf + hdr_len - 1) {
        char *eol = strstr(line, "\r\n");
        if (eol) *eol = '\0';
        if (strncasecmp(line, "Content-Length:", 15) == 0) {
            content_len = atol(line + 15);
        } else if (strncasecmp(line, "Transfer-Encoding:", 18) == 0 &&
                   strcasestr(line + 18, "chunked") != NULL) {
            chunked = 1;
        } else if (strncasecmp(line, "Connection:", 11) == 0 &&
                   strcasestr(line + 11, "close") != NULL) {
            conn_close = 1;
        }
        if (!eol) break;
        line = eol + 2;
    }

    if (!chunked && content_len >= 0) {
        if (content_len > MAX_HTTP_BODY) {
            http_close(hc);
            return -1;
        }
        size_t total_need = hdr_len + (size_t)content_len;
        if (http_ensure_cap(hc, total_need + 1) != 0) {
            http_close(hc);
            return -1;
        }
        while (hc->len < total_need) {
            ssize_t n = recv(hc->fd, hc->buf + hc->len, total_need - hc->len, 0);
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                http_close(hc);
                return -1;
            }
            hc->len += (size_t)n;
        }
        hc->buf[total_need] = '\0';
        *out_body = hc->buf + hdr_len;
        *out_len = (size_t)content_len;
        if (conn_close) {
            /* Caller parses *out_body before next http_get_connections call, keep fd closed after? */
            close(hc->fd);
            hc->fd = -1;
        }
        return 0;
    }

    if (chunked) {
        /* Read until terminating 0\r\n\r\n chunk */
        size_t pos = hdr_len;
        char *decoded = malloc(65536);
        size_t dec_cap = 65536, dec_len = 0;
        if (!decoded) { http_close(hc); return -1; }

        for (;;) {
            /* Ensure we have a chunk size line */
            char *crlf = NULL;
            while ((crlf = memmem(hc->buf + pos, hc->len - pos, "\r\n", 2)) == NULL) {
                if (http_ensure_cap(hc, hc->len + 16384) != 0) { free(decoded); http_close(hc); return -1; }
                ssize_t n = recv(hc->fd, hc->buf + hc->len, hc->cap - hc->len - 1, 0);
                if (n <= 0) {
                    if (n < 0 && errno == EINTR) continue;
                    free(decoded); http_close(hc); return -1;
                }
                hc->len += (size_t)n;
            }
            *crlf = '\0';
            unsigned long csz = strtoul(hc->buf + pos, NULL, 16);
            pos = (size_t)((crlf + 2) - hc->buf);
            if (csz == 0) {
                /* Wait for trailing \r\n */
                while (hc->len - pos < 2) {
                    if (http_ensure_cap(hc, hc->len + 64) != 0) break;
                    ssize_t n = recv(hc->fd, hc->buf + hc->len, hc->cap - hc->len - 1, 0);
                    if (n <= 0) break;
                    hc->len += (size_t)n;
                }
                break;
            }
            if (dec_len + csz > MAX_HTTP_BODY) { free(decoded); http_close(hc); return -1; }
            while (hc->len - pos < csz + 2) {
                if (http_ensure_cap(hc, pos + csz + 2 + 16384) != 0) { free(decoded); http_close(hc); return -1; }
                ssize_t n = recv(hc->fd, hc->buf + hc->len, hc->cap - hc->len - 1, 0);
                if (n <= 0) {
                    if (n < 0 && errno == EINTR) continue;
                    free(decoded); http_close(hc); return -1;
                }
                hc->len += (size_t)n;
            }
            if (dec_len + csz + 1 > dec_cap) {
                while (dec_cap < dec_len + csz + 1) dec_cap *= 2;
                char *nd = realloc(decoded, dec_cap);
                if (!nd) { free(decoded); http_close(hc); return -1; }
                decoded = nd;
            }
            memcpy(decoded + dec_len, hc->buf + pos, csz);
            dec_len += csz;
            pos += csz + 2;
        }
        decoded[dec_len] = '\0';
        if (http_ensure_cap(hc, dec_len + 1) != 0) { free(decoded); http_close(hc); return -1; }
        memcpy(hc->buf, decoded, dec_len + 1);
        free(decoded);
        *out_body = hc->buf;
        *out_len = dec_len;
        if (conn_close) {
            close(hc->fd);
            hc->fd = -1;
        }
        return 0;
    }

    http_close(hc);
    return -1;
}

/* ---------------- Streaming JSON Parser for /connections ---------------- */

typedef struct {
    const char *p;
    const char *end;
} jp_t;

static void jp_ws(jp_t *j) {
    while (j->p < j->end) {
        char c = *j->p;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') j->p++;
        else break;
    }
}

static int jp_expect(jp_t *j, char ch) {
    jp_ws(j);
    if (j->p < j->end && *j->p == ch) {
        j->p++;
        return 0;
    }
    return -1;
}

static int jp_read_string(jp_t *j, char *out, size_t cap) {
    jp_ws(j);
    if (j->p >= j->end || *j->p != '"') return -1;
    j->p++;
    size_t n = 0;
    while (j->p < j->end) {
        unsigned char c = (unsigned char)*j->p++;
        if (c == '"') {
            if (cap > 0) out[n < cap ? n : cap - 1] = '\0';
            return 0;
        }
        if (c == '\\') {
            if (j->p >= j->end) return -1;
            unsigned char e = (unsigned char)*j->p++;
            unsigned char val = e;
            switch (e) {
                case '"': case '\\': case '/': val = e; break;
                case 'b': val = '\b'; break;
                case 'f': val = '\f'; break;
                case 'n': val = '\n'; break;
                case 'r': val = '\r'; break;
                case 't': val = '\t'; break;
                case 'u':
                    for (int k = 0; k < 4 && j->p < j->end; k++) j->p++;
                    val = '?';
                    break;
                default: val = e; break;
            }
            if (n + 1 < cap) out[n++] = (char)val;
        } else {
            if (n + 1 < cap) out[n++] = (char)c;
        }
    }
    return -1;
}

static int jp_read_uint64(jp_t *j, uint64_t *out) {
    jp_ws(j);
    if (j->p >= j->end || !isdigit((unsigned char)*j->p)) return -1;
    uint64_t v = 0;
    while (j->p < j->end && isdigit((unsigned char)*j->p)) {
        v = v * 10 + (uint64_t)(*j->p - '0');
        j->p++;
    }
    *out = v;
    return 0;
}

static int jp_skip_value(jp_t *j, int depth) {
    if (depth > 32) return -1;
    jp_ws(j);
    if (j->p >= j->end) return -1;
    char c = *j->p;
    if (c == '"') {
        return jp_read_string(j, NULL, 0);
    }
    if (c == '{') {
        j->p++;
        jp_ws(j);
        if (j->p < j->end && *j->p == '}') { j->p++; return 0; }
        for (;;) {
            if (jp_read_string(j, NULL, 0) != 0) return -1;
            if (jp_expect(j, ':') != 0) return -1;
            if (jp_skip_value(j, depth + 1) != 0) return -1;
            jp_ws(j);
            if (j->p < j->end && *j->p == ',') { j->p++; continue; }
            if (j->p < j->end && *j->p == '}') { j->p++; return 0; }
            return -1;
        }
    }
    if (c == '[') {
        j->p++;
        jp_ws(j);
        if (j->p < j->end && *j->p == ']') { j->p++; return 0; }
        for (;;) {
            if (jp_skip_value(j, depth + 1) != 0) return -1;
            jp_ws(j);
            if (j->p < j->end && *j->p == ',') { j->p++; continue; }
            if (j->p < j->end && *j->p == ']') { j->p++; return 0; }
            return -1;
        }
    }
    /* number, true, false, null */
    while (j->p < j->end) {
        c = *j->p;
        if (c == ',' || c == '}' || c == ']' || c == ' ' || c == '\t' || c == '\r' || c == '\n') break;
        j->p++;
    }
    return 0;
}

typedef struct {
    char id[40];
    uint64_t upload;
    uint64_t download;
    char source_ip[48];
    char dest_ip[48];
    char dest_port[16];
    char host[128];
    char type[64];
    char user[64];
} parsed_conn_t;

static int parse_metadata_obj(jp_t *j, parsed_conn_t *pc) {
    if (jp_expect(j, '{') != 0) return -1;
    jp_ws(j);
    if (j->p < j->end && *j->p == '}') { j->p++; return 0; }
    char key[48];
    for (;;) {
        if (jp_read_string(j, key, sizeof(key)) != 0) return -1;
        if (jp_expect(j, ':') != 0) return -1;
        if (strcmp(key, "sourceIP") == 0) {
            if (jp_read_string(j, pc->source_ip, sizeof(pc->source_ip)) != 0) return -1;
        } else if (strcmp(key, "destinationIP") == 0) {
            if (jp_read_string(j, pc->dest_ip, sizeof(pc->dest_ip)) != 0) return -1;
        } else if (strcmp(key, "destinationPort") == 0) {
            if (jp_read_string(j, pc->dest_port, sizeof(pc->dest_port)) != 0) return -1;
        } else if (strcmp(key, "host") == 0) {
            if (jp_read_string(j, pc->host, sizeof(pc->host)) != 0) return -1;
        } else if (strcmp(key, "type") == 0) {
            if (jp_read_string(j, pc->type, sizeof(pc->type)) != 0) return -1;
        } else if (strcmp(key, "user") == 0) {
            jp_ws(j);
            if (j->p < j->end && *j->p == '"') {
                if (jp_read_string(j, pc->user, sizeof(pc->user)) != 0) return -1;
            } else {
                if (jp_skip_value(j, 2) != 0) return -1;
            }
        } else {
            if (jp_skip_value(j, 2) != 0) return -1;
        }
        jp_ws(j);
        if (j->p < j->end && *j->p == ',') { j->p++; continue; }
        if (j->p < j->end && *j->p == '}') { j->p++; return 0; }
        return -1;
    }
}

static int parse_conn_obj(jp_t *j, parsed_conn_t *pc) {
    memset(pc, 0, sizeof(*pc));
    if (jp_expect(j, '{') != 0) return -1;
    jp_ws(j);
    if (j->p < j->end && *j->p == '}') { j->p++; return 0; }
    char key[48];
    for (;;) {
        if (jp_read_string(j, key, sizeof(key)) != 0) return -1;
        if (jp_expect(j, ':') != 0) return -1;
        if (strcmp(key, "id") == 0) {
            if (jp_read_string(j, pc->id, sizeof(pc->id)) != 0) return -1;
        } else if (strcmp(key, "upload") == 0) {
            if (jp_read_uint64(j, &pc->upload) != 0) return -1;
        } else if (strcmp(key, "download") == 0) {
            if (jp_read_uint64(j, &pc->download) != 0) return -1;
        } else if (strcmp(key, "metadata") == 0) {
            if (parse_metadata_obj(j, pc) != 0) return -1;
        } else {
            if (jp_skip_value(j, 1) != 0) return -1;
        }
        jp_ws(j);
        if (j->p < j->end && *j->p == ',') { j->p++; continue; }
        if (j->p < j->end && *j->p == '}') { j->p++; return 0; }
        return -1;
    }
}

static void format_target(const parsed_conn_t *pc, char *out, size_t cap) {
    if (pc->host[0] != '\0') {
        snprintf(out, cap, "%s", pc->host);
        return;
    }
    if (pc->dest_ip[0] != '\0') {
        if (pc->dest_port[0] != '\0' && strcmp(pc->dest_port, "0") != 0) {
            if (strchr(pc->dest_ip, ':') != NULL) {
                snprintf(out, cap, "[%s]:%s", pc->dest_ip, pc->dest_port);
            } else {
                snprintf(out, cap, "%s:%s", pc->dest_ip, pc->dest_port);
            }
        } else {
            snprintf(out, cap, "%s", pc->dest_ip);
        }
        return;
    }
    snprintf(out, cap, "unknown");
}

static void process_connections_json(const char *json, size_t len, uint64_t tick, int *need_flush) {
    jp_t j = { .p = json, .end = json + len };
    if (jp_expect(&j, '{') != 0) return;
    jp_ws(&j);
    if (j.p < j.end && *j.p == '}') return;

    char key[48];
    for (;;) {
        if (jp_read_string(&j, key, sizeof(key)) != 0) return;
        if (jp_expect(&j, ':') != 0) return;
        if (strcmp(key, "connections") == 0) {
            jp_ws(&j);
            if (j.p < j.end && *j.p == '[') {
                j.p++;
                jp_ws(&j);
                if (j.p < j.end && *j.p == ']') {
                    j.p++;
                } else {
                    for (;;) {
                        parsed_conn_t pc;
                        if (parse_conn_obj(&j, &pc) != 0) return;
                        if (pc.id[0] != '\0') {
                            uint64_t dup = 0, ddown = 0;
                            conn_update(pc.id, pc.upload, pc.download, tick, &dup, &ddown);
                            if (dup > 0 || ddown > 0) {
                                const char *cip = pc.source_ip[0] ? pc.source_ip : "unknown";
                                const char *usr = pc.user[0] ? pc.user : lookup_inbound_user(pc.type);
                                if (!usr) usr = pc.type;
                                char tgt[128];
                                format_target(&pc, tgt, sizeof(tgt));
                                /* rx = download (to client), tx = upload (from client) */
                                agg_add(cip, usr, tgt, ddown, dup, need_flush);
                            }
                        }
                        jp_ws(&j);
                        if (j.p < j.end && *j.p == ',') { j.p++; continue; }
                        if (j.p < j.end && *j.p == ']') { j.p++; break; }
                        return;
                    }
                }
            } else {
                if (jp_skip_value(&j, 1) != 0) return;
            }
        } else {
            if (jp_skip_value(&j, 1) != 0) return;
        }
        jp_ws(&j);
        if (j.p < j.end && *j.p == ',') { j.p++; continue; }
        if (j.p < j.end && *j.p == '}') return;
        return;
    }
}

int main(int argc, char **argv) {
    const char *cfg_path = "/etc/proxy-traffic-stat/collector.conf";
    int archive_now = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
            cfg_path = argv[++i];
        } else if (strcmp(argv[i], "--archive-now") == 0) {
            archive_now = 1;
        } else {
            fprintf(stderr, "Usage: %s [--config PATH] [--archive-now]\n", argv[0]);
            return 2;
        }
    }

    collector_cfg_t cfg;
    if (load_config(cfg_path, &cfg) != 0) {
        fprintf(stderr, "Failed to read config: %s\n", cfg_path);
        return 1;
    }

    sqlite_api_t sapi;
    if (sqlite_api_load(&sapi) != 0) {
        fprintf(stderr, "Failed to load libsqlite3\n");
        return 1;
    }

    sqlite3 *db = NULL;
    if (db_open_rw(&sapi, cfg.db_path, &db) != 0 || db_init_schema(&sapi, db) != 0) {
        fprintf(stderr, "Failed to initialize DB: %s\n", cfg.db_path);
        if (db) sapi.close_v2(db);
        sqlite_api_unload(&sapi);
        return 1;
    }

    char today[16];
    format_today_date(today, sizeof(today));

    if (archive_now) {
        int rc = db_archive_old_days(&sapi, db, today);
        sapi.close_v2(db);
        sqlite_api_unload(&sapi);
        return rc == 0 ? 0 : 1;
    }

    load_inbound_users(cfg.inbound_users_path);

    struct sigaction sa_term = {0};
    sa_term.sa_handler = on_sigterm;
    sigaction(SIGTERM, &sa_term, NULL);
    sigaction(SIGINT, &sa_term, NULL);

    struct sigaction sa_hup = {0};
    sa_hup.sa_handler = on_sighup;
    sigaction(SIGHUP, &sa_hup, NULL);

    g_conns = calloc(CONN_CAP, sizeof(conn_slot_t));
    g_agg = calloc(AGG_CAP, sizeof(agg_slot_t));
    if (!g_conns || !g_agg) {
        fprintf(stderr, "Out of memory\n");
        return 1;
    }

    http_conn_t hc = { .fd = -1, .buf = NULL, .cap = 0, .len = 0 };
    uint64_t tick = 0;
    time_t last_flush = time(NULL);
    char active_date[16];
    snprintf(active_date, sizeof(active_date), "%s", today);

    /* Ensure initial updated_at exists and any stale past days are archived */
    db_archive_old_days(&sapi, db, active_date);
    flush_agg_to_db(&sapi, db, active_date);

    while (!g_stop) {
        if (g_reload) {
            g_reload = 0;
            load_inbound_users(cfg.inbound_users_path);
        }

        tick++;
        char *body = NULL;
        size_t blen = 0;
        int need_flush = 0;

        if (http_get_connections(&hc, &cfg, &body, &blen) == 0 && body != NULL) {
            process_connections_json(body, blen, tick, &need_flush);
        }

        time_t now = time(NULL);
        format_today_date(today, sizeof(today));

        if (strcmp(today, active_date) != 0) {
            flush_agg_to_db(&sapi, db, active_date);
            db_archive_old_days(&sapi, db, today);
            snprintf(active_date, sizeof(active_date), "%s", today);
            last_flush = now;
        } else if (need_flush || (now - last_flush) >= cfg.flush_sec) {
            flush_agg_to_db(&sapi, db, active_date);
            last_flush = now;
        }

        struct timespec ts = {
            .tv_sec = cfg.poll_ms / 1000,
            .tv_nsec = (long)(cfg.poll_ms % 1000) * 1000000L
        };
        nanosleep(&ts, NULL);
    }

    flush_agg_to_db(&sapi, db, active_date);
    http_close(&hc);
    free(hc.buf);
    free(g_conns);
    free(g_agg);
    sapi.close_v2(db);
    sqlite_api_unload(&sapi);
    return 0;
}
