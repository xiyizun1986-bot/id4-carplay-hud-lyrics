// lyric_hud: render the car's current CarPlay lyric line into HUDR rectangles.
//
// Runs entirely on the head unit: loopback HTTP GET -> glyph atlas raster ->
// /dev/shm/hud_rect.bin. No SSH, no Python, no system font dependency.
//
// Usage:
//   lyric_hud --render "TEXT" OUT.bin SEQ      one-shot render (verification)
//   lyric_hud                                  daemon loop
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define CANVAS_W 1120
#define CANVAS_H 780
#define REGION_X 142
#define REGION_Y 324
#define REGION_W 886
#define REGION_H 48
#define GLYPH_SCALE_NUM 3
#define GLYPH_SCALE_DEN 4
#define MAX_RECTS 4096

#define POLL_INTERVAL 0.8
#define STALE_AFTER 2.0
#define PAUSE_AFTER 2.0
#define JUMP_BACK_MS 1500
#define STATIC_TITLE_MS 25000

#define ATLAS_PATH "/data/local/hud/lyric/hud_glyphs.hlat"
#define FRAME_PATH "/dev/shm/hud_rect.bin"
#define FRAME_TMP "/dev/shm/hud_rect.tmp"
#define LOCK_PATH "/data/local/hud/lyric/lyric_hud.lock"
#define REGION_OVERRIDE "/data/local/hud/lyric/region_y"

#define HOST_V6 "::1"
#define HOST_PORT 49533
#define REQUEST_PATH "/smartphoneintegration/playbackItems/"

static volatile sig_atomic_t g_run = 1;

struct glyph_atlas {
    int cell_w, cell_h;
    uint32_t count;
    uint8_t *advance;
    uint8_t *bits;   /* packed cells, top-down */
    size_t bits_len;
};

struct rect {
    int32_t x, y, w, h;
    uint8_t r, g, b, a;
};

static struct glyph_atlas g_atlas;
static uint8_t g_cov[REGION_H * REGION_W];
static struct rect g_rects[MAX_RECTS];
static int g_region_y = REGION_Y;
static int g_clear_low = -1;   /* lowest y the next frame must wipe */
static int g_clear_high = -1;  /* top edge the next frame must wipe */

/* ---------- text ranges, must match lyric_atlas.swift ---------- */
struct urange { uint32_t lo, hi; };
static const struct urange k_ranges[] = {
    {0x20, 0x7e}, {0xa0, 0xff}, {0x2000, 0x206f},
    {0x3000, 0x303f}, {0xff00, 0xffef}, {0x4e00, 0x9fff}
};
#define N_RANGES ((int)(sizeof(k_ranges) / sizeof(k_ranges[0])))

static int glyph_index(uint32_t cp) {
    uint32_t base = 0;
    for (int i = 0; i < N_RANGES; i++) {
        if (cp >= k_ranges[i].lo && cp <= k_ranges[i].hi)
            return (int)(base + (cp - k_ranges[i].lo));
        base += k_ranges[i].hi - k_ranges[i].lo + 1;
    }
    return -1;
}

static void logmsg(const char *fmt, ...) {
    char stamp[32];
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(stamp, sizeof(stamp), "%H:%M:%S", &tm);
    printf("%s ", stamp);
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
    fflush(stdout);
}

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* Optional live knob: /data/local/hud/lyric/region_y carries a new y for the
 * lyric band. The y axis of the HUD surface points up, so a larger value sits
 * higher above the speed row. */
static int region_override(int current) {
    static double last_check;
    double now = now_sec();
    if (now - last_check < 5.0) return current;
    last_check = now;
    FILE *fp = fopen(REGION_OVERRIDE, "r");
    if (!fp) return current;
    int value = -1;
    int parsed = fscanf(fp, "%d", &value);
    fclose(fp);
    if (parsed != 1 || value < 0 || value + REGION_H > CANVAS_H) return current;
    if (value != current) logmsg("region_y %d -> %d", current, value);
    return value;
}


/* ---------- atlas ---------- */
static int atlas_load(const char *path) {
    FILE *fp = fopen(path, "rb");
    if (!fp) { logmsg("atlas open failed: %s", strerror(errno)); return -1; }
    unsigned char hdr[24];
    if (fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr) || memcmp(hdr, "HLAT", 4)) {
        logmsg("atlas header invalid");
        fclose(fp);
        return -1;
    }
    uint32_t fields[4];
    memcpy(fields, hdr + 4, sizeof(fields));
    g_atlas.cell_w = (int)fields[1];
    g_atlas.cell_h = (int)fields[2];
    g_atlas.count = fields[3];
    if (g_atlas.cell_w <= 0 || g_atlas.cell_h <= 0 || g_atlas.cell_w % 8) {
        logmsg("atlas cell size invalid");
        fclose(fp);
        return -1;
    }
    fseek(fp, 0, SEEK_END);
    long size = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (size <= (long)(sizeof(hdr) + g_atlas.count)) {
        logmsg("atlas truncated");
        fclose(fp);
        return -1;
    }
    uint8_t *raw = malloc((size_t)size);
    if (!raw) { fclose(fp); return -1; }
    fseek(fp, 0, SEEK_SET);
    if (fread(raw, 1, (size_t)size, fp) != (size_t)size) {
        logmsg("atlas read failed");
        free(raw);
        fclose(fp);
        return -1;
    }
    fclose(fp);
    g_atlas.advance = raw + sizeof(hdr);
    g_atlas.bits = g_atlas.advance + g_atlas.count;
    g_atlas.bits_len = (size_t)size - sizeof(hdr) - g_atlas.count;
    logmsg("atlas loaded glyphs=%u cell=%dx%d", g_atlas.count, g_atlas.cell_w, g_atlas.cell_h);
    return 0;
}

static const uint8_t *glyph_bitmap(int index) {
    if (index < 0 || (uint32_t)index >= g_atlas.count) return NULL;
    size_t stride = (size_t)g_atlas.cell_h * (g_atlas.cell_w / 8);
    size_t offset = (size_t)index * stride;
    if (offset + stride > g_atlas.bits_len) return NULL;
    return g_atlas.bits + offset;
}

static int glyph_alpha(const uint8_t *cell, int x, int y) {
    const uint8_t *row = cell + (size_t)y * (g_atlas.cell_w / 8);
    return (row[x >> 3] >> (x & 7)) & 1;
}

/* ---------- layout ---------- */
static int utf8_next(const char *s, size_t len, size_t *pos, uint32_t *cp) {
    if (*pos >= len) return 0;
    unsigned char c = (unsigned char)s[*pos];
    size_t need;
    uint32_t value;
    if (c < 0x80) { *cp = c; *pos += 1; return 1; }
    else if ((c & 0xe0) == 0xc0) { need = 1; value = c & 0x1f; }
    else if ((c & 0xf0) == 0xe0) { need = 2; value = c & 0x0f; }
    else if ((c & 0xf8) == 0xf0) { need = 3; value = c & 0x07; }
    else { *cp = 0xfffd; *pos += 1; return 1; }
    if (*pos + need >= len) { *cp = 0xfffd; *pos += 1; return 1; }
    for (size_t i = 1; i <= need; i++) {
        unsigned char cc = (unsigned char)s[*pos + i];
        if ((cc & 0xc0) != 0x80) { *cp = 0xfffd; *pos += 1; return 1; }
        value = (value << 6) | (cc & 0x3f);
    }
    *pos += need + 1;
    *cp = value;
    return 1;
}

static int scale_glyph(int pixels) {
    return (pixels * GLYPH_SCALE_NUM + GLYPH_SCALE_DEN / 2) / GLYPH_SCALE_DEN;
}

/* Compose the upright line, centered both axes. */
static void compose(const char *text, size_t len) {
    memset(g_cov, 0, sizeof(g_cov));
    if (!text || len == 0) return;

    int glyphs[512];
    int n = 0;
    size_t pos = 0;
    while (pos < len && n < 512) {
        uint32_t cp;
        if (!utf8_next(text, len, &pos, &cp)) break;
        int index = glyph_index(cp);
        glyphs[n++] = index >= 0 ? index : glyph_index('?');
    }
    if (n == 0) return;

    int total = 0;
    for (int i = 0; i < n; i++) {
        total += scale_glyph(g_atlas.advance[glyphs[i]]);
    }
    /* Truncate overlong lines with an ellipsis, keep inside the region. */
    int limit = REGION_W - 24;
    if (total > limit) {
        int ellipsis_glyph = glyph_index(0x2026);
        int ellipsis = scale_glyph(g_atlas.advance[ellipsis_glyph]);
        int keep = 0, width = 0;
        while (keep < n) {
            int advance = scale_glyph(g_atlas.advance[glyphs[keep]]);
            if (width + advance + ellipsis > limit) break;
            width += advance;
            keep++;
        }
        if (keep >= 512) keep = 511;
        glyphs[keep] = ellipsis_glyph;
        n = keep + 1;
        total = width + ellipsis;
    }

    int x0 = (REGION_W - total) / 2;
    if (x0 < 0) x0 = 0;
    int cell_w = scale_glyph(g_atlas.cell_w);
    int cell_h = scale_glyph(g_atlas.cell_h);
    int y0 = (REGION_H - cell_h) / 2;
    int pen = x0;
    for (int i = 0; i < n; i++) {
        int index = glyphs[i];
        const uint8_t *cell = glyph_bitmap(index);
        int advance = scale_glyph(g_atlas.advance[index]);
        if (cell) {
            /* Forward-map every source pixel so no stroke is dropped when shrinking. */
            for (int y = 0; y < g_atlas.cell_h; y++) {
                int ty = y0 + y * cell_h / g_atlas.cell_h;
                if (ty < 0 || ty >= REGION_H) continue;
                for (int x = 0; x < g_atlas.cell_w; x++) {
                    if (!glyph_alpha(cell, x, y)) continue;
                    int tx = pen + x * cell_w / g_atlas.cell_w;
                    if (tx < 0 || tx >= REGION_W) continue;
                    g_cov[ty * REGION_W + tx] = 1;
                }
            }
        }
        pen += advance;
    }
}

/* ---------- output ---------- */
static int build_frame(uint32_t seq, const char *text, size_t len, int *out_count) {
    compose(text, len);
    int count = 0;
    /* After a region move the wipe has to reach back to the old spot: a clear
     * frame written alone is overwritten by the next text frame before the HUD
     * ever swaps, which is how a stale line survived under the new one. */
    int bg_y = (g_clear_low >= 0 && g_clear_low < g_region_y) ? g_clear_low : g_region_y;
    int bg_end = g_region_y + REGION_H;
    if (g_clear_high > bg_end) bg_end = g_clear_high;
    if (bg_end > CANVAS_H) bg_end = CANVAS_H;
    g_rects[count].x = REGION_X;
    g_rects[count].y = bg_y;
    g_rects[count].w = REGION_W;
    g_rects[count].h = bg_end - bg_y;
    g_rects[count].r = 0; g_rects[count].g = 0; g_rects[count].b = 0; g_rects[count].a = 255;
    count++;

    const int stride = 1; /* one pixel per row keeps strokes intact at the smaller glyph size */
    for (int y = 0; y < REGION_H; y += stride) {
        int src = REGION_H - 1 - y; /* optical path needs a vertical mirror */
        if (src < 0 || src >= REGION_H) continue;
        int x = 0;
        while (x < REGION_W) {
            if (!g_cov[src * REGION_W + x]) { x += stride; continue; }
            int start = x;
            x += stride;
            while (x < REGION_W && g_cov[src * REGION_W + x]) x += stride;
            if (count >= MAX_RECTS) break;
            struct rect *r = &g_rects[count++];
            r->x = REGION_X + start;
            r->y = g_region_y + y;
            r->w = x - start;
            r->h = stride;
            r->r = r->g = r->b = 255;
            r->a = 255;
        }
        if (count >= MAX_RECTS) break;
    }
    if (count >= MAX_RECTS) {
        logmsg("glyph runs exceeded limit, blanking lyric area");
        count = 1;
    }
    *out_count = count;
    (void)seq;
    return 0;
}

static int write_frame_file(const char *path, uint32_t seq, int count) {
    FILE *fp = fopen(path, "wb");
    if (!fp) { logmsg("frame open failed: %s", strerror(errno)); return -1; }
    uint32_t head[2] = {seq, (uint32_t)count};
    int failed = fwrite("HUDR", 1, 4, fp) != 4 ||
                 fwrite(head, sizeof(head), 1, fp) != 1;
    for (int i = 0; !failed && i < count; i++) {
        int32_t geom[4] = {g_rects[i].x, g_rects[i].y, g_rects[i].w, g_rects[i].h};
        uint8_t rgba[4] = {g_rects[i].r, g_rects[i].g, g_rects[i].b, g_rects[i].a};
        failed = fwrite(geom, sizeof(geom), 1, fp) != 1 ||
                 fwrite(rgba, sizeof(rgba), 1, fp) != 1;
    }
    if (fflush(fp) != 0) failed = 1;
    if (fclose(fp) != 0) failed = 1;
    if (failed) {
        logmsg("frame write failed: %s", strerror(errno));
        unlink(path);
        return -1;
    }
    return 0;
}

/* Publish atomically for the running AR process. */
static int publish_frame(uint32_t seq, int count) {
    if (write_frame_file(FRAME_TMP, seq, count) != 0) return -1;
    if (rename(FRAME_TMP, FRAME_PATH) != 0) {
        logmsg("frame rename failed: %s", strerror(errno));
        return -1;
    }
    return 0;
}

/* ---------- HTTP ---------- */
static int http_get(char *out, size_t cap, size_t *out_len) {
    int fd = socket(AF_INET6, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct timeval tv = {2, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in6 addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin6_family = AF_INET6;
    addr.sin6_port = htons(HOST_PORT);
    if (inet_pton(AF_INET6, HOST_V6, &addr.sin6_addr) != 1) { close(fd); return -1; }
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) { close(fd); return -1; }

    char request[256];
    int req_len = snprintf(request, sizeof(request),
        "GET %s HTTP/1.0\r\nHost: [%s]:%d\r\nAccept: application/json\r\nConnection: close\r\n\r\n",
        REQUEST_PATH, HOST_V6, HOST_PORT);
    if (req_len <= 0 || (size_t)req_len >= sizeof(request) ||
        send(fd, request, (size_t)req_len, MSG_NOSIGNAL) != req_len) {
        close(fd);
        return -1;
    }

    size_t used = 0;
    while (used + 1 < cap) {
        ssize_t got = recv(fd, out + used, cap - 1 - used, 0);
        if (got < 0) { close(fd); return -1; }
        if (got == 0) break;
        used += (size_t)got;
    }
    close(fd);
    out[used] = '\0';
    *out_len = used;
    if (used == 0 || strncmp(out, "HTTP/1.", 7) || !strstr(out, " 200 ") ||
        !strstr(out, "\r\n\r\n")) {
        errno = EIO;
        return -1;
    }
    return 0;
}

/* ---------- tiny JSON field extraction ---------- */
static int json_unescape(const char *src, size_t len, char *dst, size_t cap) {
    size_t o = 0;
    for (size_t i = 0; i < len && o + 1 < cap; i++) {
        if (src[i] != '\\') { dst[o++] = src[i]; continue; }
        if (++i >= len) break;
        switch (src[i]) {
            case 'n': dst[o++] = '\n'; break;
            case 't': dst[o++] = '\t'; break;
            case 'r': dst[o++] = '\r'; break;
            case 'b': dst[o++] = '\b'; break;
            case 'f': dst[o++] = '\f'; break;
            case 'u': {
                if (i + 4 >= len) { i = len; break; }
                char hex[5] = {src[i + 1], src[i + 2], src[i + 3], src[i + 4], 0};
                unsigned cp = (unsigned)strtoul(hex, NULL, 16);
                i += 4;
                if (cp < 0x80) dst[o++] = (char)cp;
                else if (cp < 0x800) {
                    dst[o++] = (char)(0xc0 | (cp >> 6));
                    dst[o++] = (char)(0x80 | (cp & 0x3f));
                } else {
                    dst[o++] = (char)(0xe0 | (cp >> 12));
                    dst[o++] = (char)(0x80 | ((cp >> 6) & 0x3f));
                    dst[o++] = (char)(0x80 | (cp & 0x3f));
                }
                break;
            }
            default: dst[o++] = src[i]; break;
        }
    }
    dst[o] = '\0';
    return (int)o;
}

static int json_string(const char *body, const char *key, char *dst, size_t cap) {
    char pattern[64];
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    const char *p = strstr(body, pattern);
    if (!p) return 0;
    p = strchr(p + strlen(pattern), ':');
    if (!p) return 0;
    p++;
    while (*p == ' ') p++;
    if (*p != '"') return 0;
    p++;
    const char *end = p;
    while (*end && *end != '"') {
        if (*end == '\\' && end[1]) end++;
        end++;
    }
    json_unescape(p, (size_t)(end - p), dst, cap);
    return 1;
}

static int json_number(const char *body, const char *key, double *value) {
    char pattern[64];
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    const char *p = strstr(body, pattern);
    if (!p) return 0;
    p = strchr(p + strlen(pattern), ':');
    if (!p) return 0;
    p++;
    while (*p == ' ') p++;
    if (!(*p == '-' || (*p >= '0' && *p <= '9'))) return 0;
    *value = strtod(p, NULL);
    return 1;
}

/* ---------- frame emission ---------- */
static uint32_t g_seq;
static char g_last_sent[512];

static int emit(const char *text, size_t len) {
    int count = 0;
    g_seq++;
    build_frame(g_seq, text, len, &count);
    if (publish_frame(g_seq, count) != 0) return -1;
    g_clear_low = -1;
    g_clear_high = -1;
    if (len > 0) snprintf(g_last_sent, sizeof(g_last_sent), "%.*s", (int)len, text);
    else g_last_sent[0] = '\0';
    logmsg("HUD seq=%u rects=%d lyric=\"%.*s\"", g_seq, count, (int)(len > 60 ? 60 : len), text);
    return 0;
}

static int clear_if_shown(const char *reason) {
    if (!g_last_sent[0]) return 0;
    logmsg("clear (%s)", reason);
    return emit("", 0);
}

struct lyric_title {
    char first[512];
    double first_position;
    int have_first_position;
    int has_changed;
};

static int is_placeholder(const char *title) {
    /* Compare complete phrases after removing spacing and common separators. */
    char compact[512];
    size_t written = 0;
    while (*title && written + 1 < sizeof(compact)) {
        if ((unsigned char)*title < 0x80 &&
            (isspace((unsigned char)*title) || strchr(",.!:[]()", *title))) {
            title++;
        } else if (!strncmp(title, "，", 3) || !strncmp(title, "。", 3) ||
                   !strncmp(title, "：", 3) || !strncmp(title, "！", 3) ||
                   !strncmp(title, "（", 3) || !strncmp(title, "）", 3) ||
                   !strncmp(title, "【", 3) || !strncmp(title, "】", 3) ||
                   !strncmp(title, "　", 3)) {
            title += 3;
        } else {
            compact[written++] = *title++;
        }
    }
    compact[written] = '\0';
    return !strcmp(compact, "纯音乐请欣赏") || !strcmp(compact, "纯音乐请您欣赏") ||
           !strcmp(compact, "此歌曲为没有填词的纯音乐请您欣赏") ||
           !strcmp(compact, "此歌曲为没有填词的纯音乐请欣赏") ||
           !strcmp(compact, "暂无歌词") || !strcmp(compact, "无歌词") ||
           !strcmp(compact, "纯音乐");
}

static int is_credit_line(const char *title) {
    /* Credit lines such as "作词: 某人" are streamed as titles but are not lyrics. */
    static const char *const prefixes[] = {
        "作词", "作曲", "编曲", "制作人", "混音", "母带", "监制", "出品", "词", "曲"
    };
    while (*title == ' ' || *title == '\t') title++;
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
        size_t n = strlen(prefixes[i]);
        if (strncmp(title, prefixes[i], n) != 0) continue;
        const char *p = title + n;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == ':' || !strncmp(p, "：", 3)) return 1;
    }
    return 0;
}

static int is_static_title(struct lyric_title *state, const char *title,
                           int have_position, double position) {
    if (!state->first[0]) snprintf(state->first, sizeof(state->first), "%s", title);
    if (strcmp(title, state->first) != 0) state->has_changed = 1;
    if (state->has_changed || !have_position) return 0;
    if (!state->have_first_position) {
        state->first_position = position;
        state->have_first_position = 1;
    }
    return position - state->first_position >= STATIC_TITLE_MS;
}

static uint32_t initial_sequence(void) {
    uint32_t seq = 0;
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        ssize_t got = read(fd, &seq, sizeof(seq));
        close(fd);
        if (got == (ssize_t)sizeof(seq) && seq != 0) return seq;
    }
    seq = (uint32_t)time(NULL) ^ (uint32_t)(now_sec() * 1000000.0) ^ (uint32_t)getpid();
    return seq ? seq : 1;
}

/* ---------- daemon ---------- */
static void on_signal(int sig) { (void)sig; g_run = 0; }

static int run_daemon(void) {
    int lock_fd = open(LOCK_PATH, O_CREAT | O_RDWR, 0644);
    if (lock_fd < 0) {
        logmsg("lock open failed: %s", strerror(errno));
        return 1;
    }
    if (flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
        logmsg("another instance holds the lock, exiting");
        close(lock_fd);
        return 0;
    }
    char pid[16];
    int len = snprintf(pid, sizeof(pid), "%d\n", (int)getpid());
    if (ftruncate(lock_fd, 0) == 0) {
        lseek(lock_fd, 0, SEEK_SET);
        write(lock_fd, pid, (size_t)len);
    }

    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);

    static char body[262144];
    char title[512];
    char item[128];
    double position = 0;
    int have_position = 0;
    double last_position = 0;
    int have_last_position = 0;
    char last_item[128] = {0};
    double still_since = 0;
    int paused = 0;
    struct lyric_title track_title = {0};
    double last_ok = now_sec();

    g_seq = initial_sequence();
    logmsg("lyric_hud_start pid=%d poll=%.1fs stale=%.1fs pause=%.1fs",
           (int)getpid(), POLL_INTERVAL, STALE_AFTER, PAUSE_AFTER);

    while (g_run) {
        double cycle = now_sec();
        int tuned_y = region_override(g_region_y);
        if (tuned_y != g_region_y) {
            g_clear_low = tuned_y < g_region_y ? tuned_y : g_region_y;
            g_clear_high = (tuned_y > g_region_y ? tuned_y : g_region_y) + REGION_H;
            g_region_y = tuned_y;
            g_last_sent[0] = '\0'; /* redraw the current line so the wipe ships with it */
        }
        size_t len = 0;
        if (http_get(body, sizeof(body), &len) != 0 || len == 0) {
            logmsg("poll failed: %s", strerror(errno));
            if (now_sec() - last_ok > STALE_AFTER) clear_if_shown("poll failure");
        } else {
            const char *json = strstr(body, "\r\n\r\n");
            json = json ? json + 4 : body;
            double now = now_sec();
            int got_title = json_string(json, "title", title, sizeof(title));
            int got_item = json_string(json, "id", item, sizeof(item));
            have_position = json_number(json, "currentPlayPosition", &position);

            if (!got_title) {
                clear_if_shown("no playback item");
                have_last_position = 0;
                last_item[0] = '\0';
                track_title = (struct lyric_title){0};
                still_since = 0;
                paused = 0;
            } else {
                int item_changed = last_item[0] && got_item && strcmp(item, last_item) != 0;
                int jumped_back = have_position && have_last_position &&
                                  position < last_position - JUMP_BACK_MS;
                if (item_changed || jumped_back) {
                    logmsg("reset id=%s position=%.0f", got_item ? item : "?", position);
                    paused = 0;
                    still_since = now;
                    track_title = (struct lyric_title){0};
                    clear_if_shown("item change");
                }
                if (got_item) snprintf(last_item, sizeof(last_item), "%s", item);

                if (have_position) {
                    if (have_last_position && !item_changed && !jumped_back) {
                        if (position == last_position) {
                            if (still_since == 0) still_since = now;
                            if (!paused && now - still_since >= PAUSE_AFTER) {
                                paused = 1;
                                logmsg("pause detected position=%.0f", position);
                            }
                        } else {
                            if (paused) logmsg("playback resumed position=%.0f", position);
                            paused = 0;
                            still_since = now;
                        }
                    } else {
                        paused = 0;
                        still_since = now;
                    }
                    last_position = position;
                    have_last_position = 1;
                }

                if (paused) {
                    clear_if_shown("paused");
                } else if (title[0] == '\0') {
                    clear_if_shown("empty title");
                } else if (is_placeholder(title)) {
                    clear_if_shown("instrumental or missing lyrics");
                } else if (is_credit_line(title)) {
                    clear_if_shown("credit line");
                } else if (is_static_title(&track_title, title, have_position, position)) {
                    clear_if_shown("unchanged playback title");
                } else if (strcmp(title, g_last_sent) != 0) {
                    emit(title, strlen(title));
                }
            }
            last_ok = now;
        }
        double delay = POLL_INTERVAL - (now_sec() - cycle);
        if (delay > 0) {
            struct timespec ts;
            ts.tv_sec = (time_t)delay;
            ts.tv_nsec = (long)((delay - (double)ts.tv_sec) * 1e9);
            nanosleep(&ts, NULL);
        }
    }
    clear_if_shown("shutdown");
    logmsg("lyric_hud_stop");
    return 0;
}

int main(int argc, char **argv) {
    const char *region_y = getenv("LYRIC_Y");
    if (region_y && *region_y) {
        char *end = NULL;
        long value = strtol(region_y, &end, 10);
        if (end && *end == '\0' && value >= 0 && value + REGION_H <= CANVAS_H) {
            g_region_y = (int)value;
        } else {
            logmsg("ignore invalid LYRIC_Y=%s", region_y);
        }
    }

    const char *atlas = getenv("LYRIC_ATLAS");
    if (!atlas) atlas = ATLAS_PATH;
    if (atlas_load(atlas) != 0) return 3;

    if (argc >= 5 && strcmp(argv[1], "--render") == 0) {
        uint32_t seq = (uint32_t)strtoul(argv[4], NULL, 10);
        int count = 0;
        build_frame(seq, argv[2], strlen(argv[2]), &count);
        if (write_frame_file(argv[3], seq, count) != 0) return 4;
        printf("text=%s seq=%u rects=%d\n", argv[2], seq, count);
        return 0;
    }
    return run_daemon();
}
