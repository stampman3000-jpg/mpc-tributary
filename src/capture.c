/* Records Tributary's own output for a whole number of bars.
 * The take starts on a bar line from the host transport, then waits out the
 * monitoring spare so the file lines up with sequenced material.
 * Copyright (C) 2026 Stampman3000
 * This program is free software under the GNU General Public License, version 3.
 */
#include "capture.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <stdatomic.h>

#define CAP_PATH 1024
#define CAP_CB_DEFAULT_SOCK "/run/mpc-ext.sock"
#define CAP_CB_POS_HIST 8
#define CAP_CB_FIT_WIN 16
/* Fixed 2 MB SPSC streaming ring buffer (524,288 stereo int16 frames = 10.9 s at 48 kHz). */
#define CAP_RING_FRAMES (512u * 1024u)
#define CAP_RING_MASK (CAP_RING_FRAMES - 1u)
/* Sliding window (~50 ms at 128-frame host renders) to smooth USB ring fill. */
#define CAP_FILL_WIN 16
#ifdef TRIB_CAPTURE_DEBUG
#define CAP_DBG_N 24
#define CAP_DBG_TAIL 8
#define CAP_DBG_MAX_BYTES (200u * 1024u)
#define CAP_DBG_WRAP_N 8
#endif

typedef struct {
    atomic_uint seq; /* even = stable, odd = writer updating */
    cap_pos_t pos;
} cap_cb_slot_t;

enum { ST_IDLE = 0, ST_ARMED, ST_DELAY, ST_REC, ST_SAVING };

#ifdef TRIB_CAPTURE_DEBUG
typedef struct {
    double ppq;
    double expect;
    double hop;
    double bpm;
    double cycle_start;
    double cycle_end;
    int frames;
    int playing;
    int cycle;
    int mode;
    int valid;
} cap_dbg_t;
#endif

static const int k_bars[CAP_BAR_COUNT] = { 1, 2, 3, 4, 5, 6, 7, 8, 16, 32, 64, 128 };

struct cap {
    pthread_t thread;
    int thread_on;
    atomic_int quit;
    atomic_uint take_id;
    atomic_int take_abort;
    atomic_int writer_busy;
    atomic_int mode;
    atomic_int status;
    atomic_int err;
    atomic_int bars;
    atomic_int source;
    atomic_int dest;
    atomic_int auto_rearm;
    atomic_int latency;
    atomic_int sync_ms;
    atomic_int rearm;
    atomic_uint filled;
    atomic_uint total;
    atomic_uint bar_frames;
    atomic_int bpm_milli;
    atomic_int show_bars;
    int16_t *ring;
    atomic_uint ring_r;
    atomic_uint ring_w;
    int skip, keep;
    int rec_left;
    int delay_left;
    int last_valid;
    int last_frames;
    int lat_num, lat_den;
    int saw_stopped;
    int wait_audio;
    int play_active;
    uint32_t start_wait_frames;
    uint32_t first_audio_frames;
    uint32_t src_ring_behind;
    uint32_t fill_hist[CAP_FILL_WIN];
    int fill_pos;
    int fill_count;
    uint64_t stream_sample_pos;
    double last_ppq;
    double last_bpm;
    double rec_bpm;
    char drive[CAP_PATH];
    char override[CAP_PATH];
    char tag[8];
    char job_dir[CAP_PATH];
    char job_tag[8];
    char file[CAP_PATH];
    int job_bars;
    int rate;
    int job_rate;
    /* Clip Bridge clock client (background thread + lock-free seqlock). */
    pthread_t cb_thread;
    int cb_thread_on;
    atomic_int cb_quit;
    atomic_int cb_required;
    atomic_int cb_connected;
    atomic_int cb_sock_gen;
    char cb_sock_path[256];
    cap_cb_slot_t cb_slot;
    uint64_t cb_last_ts_us;
    int cb_prev_playing;
    int64_t cb_prev_tick;
    double cb_prev_bpm;
    uint32_t cb_prev_epoch;
    uint64_t cb_base_ts_us;
    double cb_fit_rel[CAP_CB_FIT_WIN];
    int cb_fit_pos;
    int cb_fit_n;
    int cb_stall_count;
    int cb_wrap_pending;
    double cb_wrap_target_rel_us;
    int cb_wrap_reason_wrap;
    double cb_wrap_ppq_before;
#ifdef TRIB_CAPTURE_DEBUG
    cap_pos_t dbg_pos_hist[CAP_CB_POS_HIST];
    int dbg_pos_hist_pos;
    int dbg_pos_hist_n;
    cap_pos_t dbg_pos_snap[CAP_CB_POS_HIST];
    int dbg_pos_snap_n;
    int dbg_use_cb;
    double dbg_step1_us;
    uint64_t dbg_block_ts_us;
    int dbg_chosen_start_sample;
    double dbg_jitter_min_us;
    double dbg_jitter_max_us;
    double dbg_jitter_rms_us;
    int dbg_jitter_n;
    cap_dbg_t dbg_ring[CAP_DBG_N];
    int dbg_pos;
    int dbg_count;
    int dbg_tail;
    cap_dbg_t dbg_snap[CAP_DBG_N];
    int dbg_snap_n;
    char dbg_dir[CAP_PATH];
    atomic_int dbg_job;
    double dbg_start_ppq;
    uint64_t dbg_start_sample_pos;
    int dbg_start_boundary;
    uint32_t dbg_start_ring_behind;
    uint32_t dbg_start_ring_instant;
    uint32_t dbg_ring_min;
    uint32_t dbg_ring_max;
    uint32_t dbg_first_audio_frames;
    int dbg_measured_file_frames;
    int dbg_measured_host_frames;
    int dbg_sync_ms;
    int dbg_sync_host_frames;
    int dbg_total_host_frames;
    int dbg_total_file_frames;
    uint32_t dbg_leading_zeros;
    uint32_t dbg_total_zeros;
    int dbg_saw_nonzero;
    int dbg_first_onset_frame;
    char dbg_start_reason[8];
    double dbg_ppq_before;
    double dbg_ppq_after;
    int dbg_wrap_sample;
    double dbg_armed_from[CAP_DBG_WRAP_N];
    double dbg_armed_to[CAP_DBG_WRAP_N];
    int dbg_armed_wait[CAP_DBG_WRAP_N];
    int dbg_armed_wraps;
#endif
};

static long long length_at(int bars, int numer, int denom, double bpm, int rate) {
    if (bars < 1 || numer < 1 || denom < 1 || rate < 8000 || !(bpm >= 1.0)) return 0;
    double x = (double)bars * (double)numer * 4.0 * (double)rate * 60.0
               / ((double)denom * bpm);
    if (!(x >= 1.0)) return 0;
    if (x > (double)CAP_MAX_FRAMES + 1.0) return (long long)CAP_MAX_FRAMES + 1;
    return llround(x);
}

long long cap_length_frames(int bars, int numer, int denom, double bpm) {
    return length_at(bars, numer, denom, bpm, CAP_SR);
}

static int bars_of(int index) {
    if (index < 0) index = 0;
    if (index >= CAP_BAR_COUNT) index = CAP_BAR_COUNT - 1;
    return k_bars[index];
}

static int index_of_bars(int bars) {
    for (int i = 0; i < CAP_BAR_COUNT; i++) if (k_bars[i] == bars) return i;
    return 3; /* default: 4 bars */
}

int cap_bars_for_index(int index) {
    return bars_of(index);
}

const char *cap_len_label(int index) {
    static const char *const k_labels[CAP_BAR_COUNT] = {
        "1", "2", "3", "4", "5", "6", "7", "8", "16", "32", "64", "128"
    };
    if (index < 0) index = 0;
    if (index >= CAP_BAR_COUNT) index = CAP_BAR_COUNT - 1;
    return k_labels[index];
}

int cap_norm_to_len_index(double norm) {
    if (norm <= 0.0) return 0;
    if (norm >= 1.0) return CAP_BAR_COUNT - 1;
    int idx = (int)llround(norm * (double)(CAP_BAR_COUNT - 1));
    if (idx < 0) idx = 0;
    if (idx >= CAP_BAR_COUNT) idx = CAP_BAR_COUNT - 1;
    return idx;
}

double cap_len_index_to_norm(int index) {
    if (index < 0) index = 0;
    if (index >= CAP_BAR_COUNT) index = CAP_BAR_COUNT - 1;
    return (double)index / (double)(CAP_BAR_COUNT - 1);
}

int cap_legacy_len_index(int old_index) {
    static const int map[5] = { 0, 1, 3, 7, 8 }; /* 1, 2, 4, 8, 16 bars */
    if (old_index < 0) old_index = 0;
    if (old_index > 4) old_index = 4;
    return map[old_index];
}

int cap_legacy_replayed_index(int replayed_index) {
    /* Old 5-option normalized positions (0, 0.25, 0.5, 0.75, 1.0) quantize to
     * 0, 3, 6, 8, 11 under 12 options. Index 3 stays 3 (4 bars) so new default
     * projects are never shifted; 0, 6, 8, 11 map back to 1, 4, 8, 16 bars. */
    if (replayed_index == 6) return 3;
    if (replayed_index == 8) return 7;
    if (replayed_index == 11) return 8;
    return replayed_index;
}

static int recording(const cap_t *c) {
    int m = atomic_load_explicit(&c->mode, memory_order_acquire);
    return m == ST_DELAY || m == ST_REC || m == ST_SAVING;
}

static void set_err(cap_t *c, int err) {
    c->keep = 0;
    c->rec_left = 0;
    c->delay_left = 0;
    c->wait_audio = c->saw_stopped ? 1 : 0;
    if (c->saw_stopped) c->last_valid = 0;
    c->start_wait_frames = 0;
    c->first_audio_frames = 0;
    c->cb_wrap_pending = 0;
#ifdef TRIB_CAPTURE_DEBUG
    if (err != CAP_ERR_MOVE) {
        c->dbg_pos = 0;
        c->dbg_count = 0;
        c->dbg_tail = 0;
    }
#endif
    atomic_store_explicit(&c->take_abort, 1, memory_order_release);
    atomic_store_explicit(&c->err, err, memory_order_relaxed);
    atomic_store_explicit(&c->mode, ST_IDLE, memory_order_release);
    atomic_store_explicit(&c->status, CAP_ERROR, memory_order_release);
}

static int dir_ok(const char *path) {
    struct stat st;
    return path && path[0] && stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static void join_path(char *out, size_t n, const char *root, const char *leaf) {
    if (!root || !root[0]) {
        snprintf(out, n, "%s", leaf);
        return;
    }
    size_t k = strlen(root);
    if (k && root[k - 1] == '/') snprintf(out, n, "%s%s", root, leaf);
    else snprintf(out, n, "%s/%s", root, leaf);
}

/* Another stick under /media, not the drive this plugin loaded from. */
static int find_usb(const cap_t *c, char *out, size_t n) {
    const char *skip = NULL;
    if (c->drive[0] && strncmp(c->drive, "/media/", 7) == 0) skip = c->drive + 7;
    DIR *d = opendir("/media");
    if (!d) return -1;
    struct dirent *e;
    int found = 0;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        if (skip && !strcmp(e->d_name, skip)) continue;
        char p[CAP_PATH];
        snprintf(p, sizeof p, "/media/%s", e->d_name);
        if (!dir_ok(p)) continue;
        snprintf(out, n, "%s", p);
        found = 1;
        break;
    }
    closedir(d);
    return found ? 0 : -1;
}

/* A memory card can be named anything. Prefer one that already holds plugins. */
static int media_root(char *out, size_t n) {
    DIR *d = opendir("/media");
    if (!d) return -1;
    char any[CAP_PATH];
    any[0] = '\0';
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char p[CAP_PATH];
        snprintf(p, sizeof p, "/media/%s", e->d_name);
        if (!dir_ok(p)) continue;
        char sub[CAP_PATH];
        join_path(sub, sizeof sub, p, "VST2 Plugins");
        int plugins = dir_ok(sub);
        join_path(sub, sizeof sub, p, "synths");
        plugins = plugins || dir_ok(sub);
        join_path(sub, sizeof sub, p, "Synths");
        plugins = plugins || dir_ok(sub);
        if (plugins) {
            snprintf(out, n, "%s", p);
            closedir(d);
            return 0;
        }
        if (!any[0]) snprintf(any, sizeof any, "%s", p);
    }
    closedir(d);
    if (!any[0]) return -1;
    snprintf(out, n, "%s", any);
    return 0;
}

static int resolve_dir(const cap_t *c, char *out, size_t n) {
    if (c->override[0]) {
        snprintf(out, n, "%s", c->override);
        return 0;
    }
    int dest = atomic_load_explicit(&c->dest, memory_order_relaxed);
    if (dest <= 0 || dest == 2) {
        /* Same drive the plugin loaded from, whatever that card is called.
         * "sd" is that drive too, unless the plugin itself is not on a card. */
        if (c->drive[0] && (dest <= 0 || strncmp(c->drive, "/media/", 7) == 0)) {
            join_path(out, n, c->drive, "Tributary Captures");
            return 0;
        }
        char root[CAP_PATH];
        if (media_root(root, sizeof root) == 0) {
            join_path(out, n, root, "Tributary Captures");
            return 0;
        }
        if (dest <= 0 && dir_ok("/storage")) {
            snprintf(out, n, "/storage/Tributary Captures");
            return 0;
        }
        return -1;
    }
    if (dest == 1) {
        if (!dir_ok("/storage")) return -1;
        snprintf(out, n, "/storage/Tributary Captures");
        return 0;
    }
    char usb[CAP_PATH];
    if (find_usb(c, usb, sizeof usb) != 0) return -1;
    join_path(out, n, usb, "Tributary Captures");
    return 0;
}

static void ensure_folder(cap_t *c) {
    char dir[CAP_PATH];
    if (resolve_dir(c, dir, sizeof dir) != 0) return;
    if (mkdir(dir, 0755) != 0 && errno != EEXIST) return;
}

void cap_set_drive(cap_t *c, const char *data_dir) {
    if (!c) return;
    c->drive[0] = '\0';
    if (!data_dir || !data_dir[0]) return;
    snprintf(c->drive, sizeof c->drive, "%s", data_dir);
    for (int hop = 0; hop < 6; hop++) {
        size_t n = strlen(c->drive);
        while (n > 1 && c->drive[n - 1] == '/') c->drive[--n] = '\0';
        char *sl = strrchr(c->drive, '/');
        if (!sl || sl == c->drive) break;
        const char *base = sl + 1;
        int strip = !strcmp(base, ".") || !strcmp(base, "VST2 Plugins")
                    || !strcmp(base, "Synths") || !strcmp(base, "synths")
                    || strstr(base, " - VST - ") || strstr(base, " - MPC - ");
        size_t bl = strlen(base);
        if (!strip && bl > 3 && !strcmp(base + bl - 3, ".so")) strip = 1;
        if (!strip) break;
        *sl = '\0';
    }
}

static void apply_tag(cap_t *c, const char *name) {
    const char *t = "EL";
    if (!name || !name[0]) t = "EL";
    else if (!strcmp(name, "Digitone II")) t = "DN2";
    else if (!strcmp(name, "Digitakt II")) t = "DT2";
    else if (!strcmp(name, "Digitakt")) t = "DT";
    else if (!strcmp(name, "Digitone")) t = "DN";
    else if (!strcmp(name, "Digitone Keys")) t = "DNK";
    else if (!strcmp(name, "Analog Four MKII")) t = "AF2";
    else if (!strcmp(name, "Analog Rytm MKII")) t = "AR2";
    else if (!strcmp(name, "Analog Heat")) t = "AH";
    else if (!strcmp(name, "Analog Heat MKII")) t = "AH2";
    else if (!strcmp(name, "Analog Heat +FX")) t = "AHF";
    else if (!strcmp(name, "Syntakt")) t = "ST";
    else if (strlen(name) <= 6 && !strchr(name, ' ')) t = name;
    snprintf(c->tag, sizeof c->tag, "%s", t);
}

void cap_set_rate(cap_t *c, int rate) {
    if (!c || recording(c)) return;
    if (rate < 8000) rate = CAP_SR;
    c->rate = rate;
}

void cap_set_tag(cap_t *c, const char *device_name) {
    if (!c || recording(c)) return;
    apply_tag(c, device_name);
}

static uint64_t cap_monotonic_us(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * UINT64_C(1000000) + (uint64_t)(ts.tv_nsec / 1000L);
}

static void cb_publish_pos(cap_t *c, const cap_pos_t *p) {
    uint32_t s = atomic_load_explicit(&c->cb_slot.seq, memory_order_relaxed);
    atomic_store_explicit(&c->cb_slot.seq, s + 1u, memory_order_release);
    c->cb_slot.pos = *p;
    atomic_store_explicit(&c->cb_slot.seq, s + 2u, memory_order_release);
}

static int cb_read_pos(const cap_t *c, cap_pos_t *out) {
    for (int tries = 0; tries < 4; tries++) {
        uint32_t s1 = atomic_load_explicit(&c->cb_slot.seq, memory_order_acquire);
        if (s1 & 1u) continue;
        if (s1 == 0) return 0;
        cap_pos_t tmp = c->cb_slot.pos;
        atomic_thread_fence(memory_order_acquire);
        uint32_t s2 = atomic_load_explicit(&c->cb_slot.seq, memory_order_acquire);
        if (s1 == s2) { *out = tmp; return 1; }
    }
    return 0;
}

static int cb_parse_transport_line(const char *line, cap_pos_t *out) {
    if (!line || strncmp(line, "TRANSPORT ", 10) != 0) return 0;
    cap_pos_t p;
    memset(&p, 0, sizeof p);
    p.numer = 4;
    p.denom = 4;
    int got_tick = 0, got_ts = 0;
    const char *s = line + 10;
    while (*s) {
        while (*s == ' ') s++;
        if (!*s || *s == '\n' || *s == '\r') break;
        const char *tok = s;
        while (*s && *s != ' ' && *s != '\n' && *s != '\r') s++;
        const char *eq = memchr(tok, '=', (size_t)(s - tok));
        if (!eq) continue;
        size_t klen = (size_t)(eq - tok);
        const char *val = eq + 1;
        if (klen == 7 && !memcmp(tok, "playing", 7)) p.playing = atoi(val) != 0;
        else if (klen == 3 && !memcmp(tok, "bpm", 3)) p.bpm = strtod(val, NULL);
        else if (klen == 6 && !memcmp(tok, "ts_num", 6)) { int v = atoi(val); if (v >= 1) p.numer = v; }
        else if (klen == 6 && !memcmp(tok, "ts_den", 6)) { int v = atoi(val); if (v >= 1) p.denom = v; }
        else if (klen == 8 && !memcmp(tok, "seq_tick", 8)) { p.seq_tick = strtoll(val, NULL, 10); got_tick = 1; }
        else if (klen == 7 && !memcmp(tok, "seq_len", 7)) p.seq_len = strtoll(val, NULL, 10);
        else if (klen == 5 && !memcmp(tok, "ts_us", 5)) { p.ts_us = strtoull(val, NULL, 10); got_ts = 1; }
        else if (klen == 5 && !memcmp(tok, "epoch", 5)) p.epoch = (uint32_t)strtoul(val, NULL, 10);
    }
    if (!got_tick || !got_ts) return 0;
    *out = p;
    return 1;
}

static int cb_connect_nonblock(const char *path) {
    if (!path || !path[0]) return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
#ifdef SO_NOSIGPIPE
    {
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    }
#endif
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    size_t plen = strlen(path);
    if (plen >= sizeof sa.sun_path) { close(fd); return -1; }
    memcpy(sa.sun_path, path, plen + 1u);
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) < 0) {
        if (errno != EINPROGRESS) { close(fd); return -1; }
        struct pollfd pfd = { fd, POLLOUT, 0 };
        if (poll(&pfd, 1, 200) <= 0) { close(fd); return -1; }
        int err = 0;
        socklen_t elen = sizeof err;
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) != 0 || err != 0) {
            close(fd);
            return -1;
        }
    }
    return fd;
}

static int cb_poll_pos_once(int fd, cap_pos_t *out) {
    const char *req = "POS\n";
    size_t sent = 0;
    while (sent < 4) {
        struct pollfd pfd = { fd, POLLOUT, 0 };
        if (poll(&pfd, 1, 150) <= 0) return -1;
#ifdef MSG_NOSIGNAL
        ssize_t n = send(fd, req + sent, 4 - sent, MSG_NOSIGNAL);
#else
        ssize_t n = send(fd, req + sent, 4 - sent, 0);
#endif
        if (n <= 0) {
            if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            return -1;
        }
        sent += (size_t)n;
    }
    char rbuf[4096];
    size_t used = 0;
    int got_transport = 0;
    for (;;) {
        char *nl;
        while ((nl = memchr(rbuf, '\n', used)) != NULL) {
            *nl = '\0';
            if (strncmp(rbuf, "TRANSPORT ", 10) == 0) {
                if (cb_parse_transport_line(rbuf, out)) got_transport = 1;
            } else if (strncmp(rbuf, "END", 3) == 0) {
                return got_transport ? 0 : -1;
            } else if (strncmp(rbuf, "ERR", 3) == 0) {
                return -1;
            }
            size_t adv = (size_t)(nl - rbuf) + 1u;
            used -= adv;
            if (used > 0) memmove(rbuf, nl + 1, used);
        }
        if (used >= sizeof rbuf - 1u) return -1;
        struct pollfd pfd = { fd, POLLIN, 0 };
        if (poll(&pfd, 1, 200) <= 0) return -1;
        ssize_t n = recv(fd, rbuf + used, sizeof rbuf - 1u - used, 0);
        if (n <= 0) {
            if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            return -1;
        }
        used += (size_t)n;
    }
}

static void cb_sleep_ms(cap_t *c, int ms, int gen) {
    for (int waited = 0; waited < ms; waited += 25) {
        if (atomic_load_explicit(&c->cb_quit, memory_order_acquire)) return;
        if (atomic_load_explicit(&c->cb_sock_gen, memory_order_acquire) != gen) return;
        int m = atomic_load_explicit(&c->mode, memory_order_acquire);
        if (ms > 25 && (m == ST_ARMED || m == ST_DELAY || m == ST_REC)) return;
        int step = (ms - waited) < 25 ? (ms - waited) : 25;
        struct timespec ts = { 0, (long)step * 1000000L };
        nanosleep(&ts, NULL);
    }
}

static void *cb_thread_main(void *arg) {
    cap_t *c = arg;
    int fd = -1;
    int seen_gen = -1;
    while (!atomic_load_explicit(&c->cb_quit, memory_order_acquire)) {
        int gen = atomic_load_explicit(&c->cb_sock_gen, memory_order_acquire);
        if (gen != seen_gen) {
            if (fd >= 0) { close(fd); fd = -1; }
            seen_gen = gen;
        }
        char path[256];
        snprintf(path, sizeof path, "%s", c->cb_sock_path);
        if (!path[0]) {
            cb_sleep_ms(c, 100, gen);
            continue;
        }
        if (fd < 0) {
            fd = cb_connect_nonblock(path);
            if (fd < 0) {
                atomic_store_explicit(&c->cb_connected, 0, memory_order_release);
                cb_sleep_ms(c, 2000, gen);
                continue;
            }
        }
        cap_pos_t pos;
    memset(&pos, 0, sizeof pos);
        if (cb_poll_pos_once(fd, &pos) == 0) {
            cb_publish_pos(c, &pos);
            atomic_store_explicit(&c->cb_connected, 1, memory_order_release);
            int m = atomic_load_explicit(&c->mode, memory_order_acquire);
            int wait_ms = (m == ST_ARMED || m == ST_DELAY || m == ST_REC) ? 6 : 200;
            cb_sleep_ms(c, wait_ms, gen);
        } else {
            close(fd);
            fd = -1;
            atomic_store_explicit(&c->cb_connected, 0, memory_order_release);
            cb_sleep_ms(c, 2000, gen);
        }
    }
    if (fd >= 0) close(fd);
    return NULL;
}

void cap_set_cb_socket(cap_t *c, const char *path) {
    if (!c) return;
    c->cb_sock_path[0] = '\0';
    if (path && path[0]) snprintf(c->cb_sock_path, sizeof c->cb_sock_path, "%s", path);
    atomic_store_explicit(&c->cb_connected, 0, memory_order_release);
    atomic_fetch_add_explicit(&c->cb_sock_gen, 1, memory_order_release);
}

void cap_set_require_cb(cap_t *c, int required) {
    if (!c) return;
    atomic_store_explicit(&c->cb_required, required ? 1 : 0, memory_order_release);
}

void cap_push_pos(cap_t *c, const cap_pos_t *pos) {
    if (!c || !pos) return;
    cb_publish_pos(c, pos);
    atomic_store_explicit(&c->cb_connected, 1, memory_order_release);
}

int cap_cb_connected(const cap_t *c) {
    return c ? atomic_load_explicit(&c->cb_connected, memory_order_acquire) : 0;
}

void cap_set_override(cap_t *c, const char *folder) {
    if (!c || recording(c)) return;
    c->override[0] = '\0';
    if (folder) snprintf(c->override, sizeof c->override, "%s", folder);
}

int cap_sync_frames(int ms, int rate) {
    if (ms < 0) ms = 0;
    if (ms > CAP_MAX_SYNC_MS) ms = CAP_MAX_SYNC_MS;
    if (rate < 8000) rate = CAP_SR;
    return (int)llround((double)ms * (double)rate / 1000.0);
}

void cap_set_latency(cap_t *c, int samples) {
    if (!c || recording(c)) return;
    if (samples < 0) samples = 0;
    if (samples > CAP_SR) samples = CAP_SR;
    atomic_store_explicit(&c->latency, samples, memory_order_relaxed);
    int ms = (int)llround((double)samples * 1000.0 / (double)CAP_SR);
    if (ms < 0) ms = 0;
    if (ms > CAP_MAX_SYNC_MS) ms = CAP_MAX_SYNC_MS;
    atomic_store_explicit(&c->sync_ms, ms, memory_order_relaxed);
}

int cap_set_sync_ms(cap_t *c, int ms) {
    if (!c) return CAP_DEFAULT_SYNC_MS;
    if (ms < 0) ms = 0;
    if (ms > CAP_MAX_SYNC_MS) ms = CAP_MAX_SYNC_MS;
    if (recording(c)) return atomic_load_explicit(&c->sync_ms, memory_order_relaxed);
    atomic_store_explicit(&c->sync_ms, ms, memory_order_relaxed);
    atomic_store_explicit(&c->latency, cap_sync_frames(ms, CAP_SR), memory_order_relaxed);
    return ms;
}

int cap_sync_ms(const cap_t *c) {
    return c ? atomic_load_explicit(&c->sync_ms, memory_order_relaxed) : CAP_DEFAULT_SYNC_MS;
}

int cap_set_len_index(cap_t *c, int index) {
    if (!c) return 0;
    if (recording(c)) return index_of_bars(atomic_load_explicit(&c->bars, memory_order_relaxed));
    atomic_store_explicit(&c->bars, bars_of(index), memory_order_relaxed);
    return index_of_bars(atomic_load_explicit(&c->bars, memory_order_relaxed));
}

int cap_set_bars(cap_t *c, int bars) {
    if (!c) return 4;
    if (recording(c)) return atomic_load_explicit(&c->bars, memory_order_relaxed);
    for (int i = 0; i < CAP_BAR_COUNT; i++) {
        if (k_bars[i] == bars) {
            atomic_store_explicit(&c->bars, bars, memory_order_relaxed);
            return bars;
        }
    }
    return atomic_load_explicit(&c->bars, memory_order_relaxed);
}

int cap_bars(const cap_t *c) {
    return c ? atomic_load_explicit(&c->bars, memory_order_relaxed) : 4;
}

int cap_set_source(cap_t *c, int index) {
    if (!c) return 0;
    if (index < 0) index = 0;
    if (index > 21) index = 21;
    if (recording(c)) return atomic_load_explicit(&c->source, memory_order_relaxed);
    atomic_store_explicit(&c->source, index, memory_order_relaxed);
    return index;
}

int cap_set_dest(cap_t *c, int index) {
    if (!c) return 0;
    if (index < 0) index = 0;
    if (index > 3) index = 3;
    if (recording(c)) return atomic_load_explicit(&c->dest, memory_order_relaxed);
    atomic_store_explicit(&c->dest, index, memory_order_relaxed);
    return index;
}

int cap_set_auto(cap_t *c, int on) {
    if (!c) return 0;
    atomic_store_explicit(&c->auto_rearm, on ? 1 : 0, memory_order_relaxed);
    return on ? 1 : 0;
}

#ifdef TRIB_CAPTURE_DEBUG
static const char *mode_name(int mode) {
    switch (mode) {
    case ST_IDLE: return "IDLE";
    case ST_ARMED: return "ARM";
    case ST_DELAY: return "DLY";
    case ST_REC: return "REC";
    case ST_SAVING: return "SAVE";
    default: return "?";
    }
}

static void trim_debug_file(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0 || (size_t)st.st_size <= CAP_DBG_MAX_BYTES) return;
    size_t keep = CAP_DBG_MAX_BYTES / 2u;
    FILE *f = fopen(path, "rb");
    if (!f) return;
    if (fseek(f, (long)((size_t)st.st_size - keep), SEEK_SET) != 0) {
        fclose(f);
        return;
    }
    char *buf = malloc(keep + 1u);
    if (!buf) {
        fclose(f);
        return;
    }
    size_t got = fread(buf, 1, keep, f);
    fclose(f);
    buf[got] = '\0';
    const char *start = strstr(buf, "\n# Tributary capture-debug");
    if (start) start++;
    else {
        const char *nl = strchr(buf, '\n');
        start = nl ? nl + 1 : buf;
    }
    f = fopen(path, "wb");
    if (f) {
        size_t rem = got - (size_t)(start - buf);
        if (rem > 0) fwrite(start, 1, rem, f);
        fclose(f);
    }
    free(buf);
}

static void write_debug_dump(cap_t *c) {
    char dir[CAP_PATH];
    char path[CAP_PATH];
    snprintf(dir, sizeof dir, "%s", c->dbg_dir);
    if (!dir[0]) return;
    if (mkdir(dir, 0755) != 0 && errno != EEXIST) return;
    join_path(path, sizeof path, dir, "capture-debug.txt");
    trim_debug_file(path);
    FILE *f = fopen(path, "a");
    if (!f) return;
    time_t now = time(NULL);
    struct tm tm;
    char stamp[32];
    localtime_r(&now, &tm);
    strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M:%S", &tm);
    fprintf(f, "# Tributary capture-debug (CAP_ERR_MOVE) %s\n", stamp);
    fprintf(f, "# idx mode play        ppq     expect        hop     bpm frames cyc  cyc_start    cyc_end\n");
    int n = c->dbg_snap_n;
    if (n > CAP_DBG_N) n = CAP_DBG_N;
    for (int i = 0; i < n; i++) {
        const cap_dbg_t *e = &c->dbg_snap[i];
        if (e->valid) {
            fprintf(f, "%3d %-4s %4d %10.6f %10.6f %10.6f %7.2f %6d %3d %10.6f %10.6f\n",
                    i, mode_name(e->mode), e->playing, e->ppq, e->expect, e->hop,
                    e->bpm, e->frames, e->cycle, e->cycle_start, e->cycle_end);
        } else {
            fprintf(f, "%3d %-4s %4d %10.6f %10s %10s %7.2f %6d %3d %10.6f %10.6f\n",
                    i, mode_name(e->mode), e->playing, e->ppq, "-", "-",
                    e->bpm, e->frames, e->cycle, e->cycle_start, e->cycle_end);
        }
    }
    fclose(f);
}

static void write_take_debug(const cap_t *c, const char *dir, const char *wav_path, uint32_t frames) {
    char path[CAP_PATH];
    if (!dir || !dir[0]) return;
    join_path(path, sizeof path, dir, "capture-debug.txt");
    trim_debug_file(path);
    FILE *f = fopen(path, "a");
    if (!f) return;
    time_t now = time(NULL);
    struct tm tm;
    char stamp[32];
    localtime_r(&now, &tm);
    strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M:%S", &tm);
    int rate = c->job_rate >= 8000 ? c->job_rate : CAP_SR;
    double meas_ms = (double)c->dbg_measured_file_frames * 1000.0 / (double)rate;
    fprintf(f, "# Tributary capture-debug (TAKE_START) %s\n", stamp);
    fprintf(f, "file=%s\n", wav_path ? wav_path : "");
    fprintf(f, "source=%s start_reason=%s ppq_before=%.6f ppq_after=%.6f wrap_sample=%d\n",
            c->dbg_use_cb ? "clipbridge" : "host",
            c->dbg_start_reason[0] ? c->dbg_start_reason : "?",
            c->dbg_ppq_before, c->dbg_ppq_after, c->dbg_wrap_sample);
    if (c->dbg_use_cb) {
        fprintf(f, "step1_us=%.1f block_ts_us=%llu chosen_start_sample=%d\n",
                c->dbg_step1_us, (unsigned long long)c->dbg_block_ts_us, c->dbg_chosen_start_sample);
        fprintf(f, "poll_jitter_us n=%d min=%.1f max=%.1f rms=%.1f\n",
                c->dbg_jitter_n, c->dbg_jitter_min_us, c->dbg_jitter_max_us, c->dbg_jitter_rms_us);
        if (c->dbg_pos_snap_n > 0) {
            fprintf(f, "pos_samples=%d:", c->dbg_pos_snap_n);
            for (int i = 0; i < c->dbg_pos_snap_n; i++) {
                fprintf(f, " [tick=%lld/%lld ts=%llu]",
                        (long long)c->dbg_pos_snap[i].seq_tick,
                        (long long)c->dbg_pos_snap[i].seq_len,
                        (unsigned long long)c->dbg_pos_snap[i].ts_us);
            }
            fprintf(f, "\n");
        }
    }
    fprintf(f, "start_ppq=%.6f boundary_sample=%d sample_pos=%llu\n",
            c->dbg_start_ppq, c->dbg_start_boundary, (unsigned long long)c->dbg_start_sample_pos);
    if (c->dbg_armed_wraps > 0) {
        fprintf(f, "armed_back_jumps=%d:", c->dbg_armed_wraps);
        int nw = c->dbg_armed_wraps > CAP_DBG_WRAP_N ? CAP_DBG_WRAP_N : c->dbg_armed_wraps;
        for (int i = 0; i < nw; i++)
            fprintf(f, " %.6f->%.6f(w=%d)", c->dbg_armed_from[i], c->dbg_armed_to[i], c->dbg_armed_wait[i]);
        fprintf(f, "\n");
    }
    fprintf(f, "usb_ring_boundary=%u usb_ring_instant=%u usb_ring_min=%u usb_ring_max=%u\n",
            c->dbg_start_ring_behind, c->dbg_start_ring_instant, c->dbg_ring_min, c->dbg_ring_max);
    fprintf(f, "measured_delay_frames=%d (host=%d) measured_delay_ms=%.2f\n",
            c->dbg_measured_file_frames, c->dbg_measured_host_frames, meas_ms);
    fprintf(f, "sync_ms=%d total_offset_host_frames=%d total_offset_file_frames=%d\n",
            c->dbg_sync_ms, c->dbg_total_host_frames, c->dbg_total_file_frames);
    fprintf(f, "midi_start_to_audio_frames=%u (%.1f ms at 44.1k)\n",
            c->dbg_first_audio_frames, (double)c->dbg_first_audio_frames * 1000.0 / (double)CAP_SR);
    fprintf(f, "first_onset_frame=%d leading_zero_frames=%u total_zero_frames=%u written_frames=%u\n",
            c->dbg_first_onset_frame, c->dbg_leading_zeros, c->dbg_total_zeros, frames);
    fclose(f);
}
#endif

static int write_wav_header(FILE *f, uint32_t frames, uint32_t rate) {
    uint32_t data_bytes = frames * 6u;
    uint32_t byterate = rate * 6u;
    uint8_t hdr[44];
    memset(hdr, 0, sizeof hdr);
    memcpy(hdr, "RIFF", 4);
    hdr[4] = (uint8_t)(36u + data_bytes);
    hdr[5] = (uint8_t)((36u + data_bytes) >> 8);
    hdr[6] = (uint8_t)((36u + data_bytes) >> 16);
    hdr[7] = (uint8_t)((36u + data_bytes) >> 24);
    memcpy(hdr + 8, "WAVEfmt ", 8);
    hdr[16] = 16;
    hdr[20] = 1;
    hdr[22] = 2;
    hdr[24] = (uint8_t)rate; hdr[25] = (uint8_t)(rate >> 8);
    hdr[26] = (uint8_t)(rate >> 16); hdr[27] = (uint8_t)(rate >> 24);
    hdr[28] = (uint8_t)byterate; hdr[29] = (uint8_t)(byterate >> 8);
    hdr[30] = (uint8_t)(byterate >> 16); hdr[31] = (uint8_t)(byterate >> 24);
    hdr[32] = 6;
    hdr[34] = 24;
    memcpy(hdr + 36, "data", 4);
    hdr[40] = (uint8_t)data_bytes; hdr[41] = (uint8_t)(data_bytes >> 8);
    hdr[42] = (uint8_t)(data_bytes >> 16); hdr[43] = (uint8_t)(data_bytes >> 24);
    return fwrite(hdr, 1, 44, f) == 44 ? 0 : -1;
}

static int drain_ring_chunk(cap_t *c, FILE *f, uint32_t *written, uint32_t total) {
    uint32_t r = atomic_load_explicit(&c->ring_r, memory_order_relaxed);
    uint32_t w = atomic_load_explicit(&c->ring_w, memory_order_acquire);
    uint32_t avail = w - r;
    if (avail == 0) return 0;
    uint8_t chunk[6 * 256];
    while (avail > 0 && *written < total) {
        uint32_t n = avail > 256u ? 256u : avail;
        uint32_t rem = total - *written;
        if (n > rem) n = rem;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t pos = (r + i) & CAP_RING_MASK;
            for (int ch = 0; ch < 2; ch++) {
                int32_t s = (int32_t)c->ring[pos * 2u + (uint32_t)ch] << 8;
                uint8_t *d = chunk + (i * 2u + (uint32_t)ch) * 3u;
                d[0] = (uint8_t)s;
                d[1] = (uint8_t)(s >> 8);
                d[2] = (uint8_t)(s >> 16);
            }
        }
        if (fwrite(chunk, 6, n, f) != n) return -1;
        r += n;
        *written += n;
        avail -= n;
        atomic_store_explicit(&c->ring_r, r, memory_order_release);
    }
    return 1;
}

static void *writer_main(void *arg) {
    cap_t *c = arg;
    uint32_t seen_id = 0;
    for (;;) {
#ifdef TRIB_CAPTURE_DEBUG
        if (atomic_load_explicit(&c->dbg_job, memory_order_acquire) == 1) {
            write_debug_dump(c);
            atomic_store_explicit(&c->dbg_job, 0, memory_order_release);
            continue;
        }
#endif
        uint32_t cur_id = atomic_load_explicit(&c->take_id, memory_order_acquire);
        if (cur_id == seen_id) {
            if (atomic_load_explicit(&c->quit, memory_order_acquire)) break;
            struct timespec ts = { 0, 2 * 1000 * 1000 };
            nanosleep(&ts, NULL);
            continue;
        }
        seen_id = cur_id;
        atomic_store_explicit(&c->writer_busy, 1, memory_order_release);

        uint32_t total = atomic_load_explicit(&c->total, memory_order_acquire);
        int bpm = atomic_load_explicit(&c->bpm_milli, memory_order_acquire);
        int bars = c->job_bars;
        uint32_t rate = c->job_rate >= 8000 ? (uint32_t)c->job_rate : (uint32_t)CAP_SR;
        char dir[CAP_PATH];
        char tag[8];
        snprintf(dir, sizeof dir, "%s", c->job_dir);
        snprintf(tag, sizeof tag, "%s", c->job_tag);

        int rc = -1;
        int aborted = 0;
        char path[CAP_PATH];
        path[0] = '\0';
        FILE *f = NULL;

        if (total > 0 && dir[0] && bpm > 0 && bars > 0) {
            if (mkdir(dir, 0755) == 0 || errno == EEXIST) {
                time_t now = time(NULL);
                struct tm tm;
                localtime_r(&now, &tm);
                char stamp[32];
                strftime(stamp, sizeof stamp, "%Y%m%d-%H%M", &tm);
                int bpm_i = (bpm + 500) / 1000;
                int bars_i = bars;
                if (bpm_i < 1) bpm_i = 1;
                if (bpm_i > 999) bpm_i = 999;
                if (bars_i < 1) bars_i = 1;
                if (bars_i > 128) bars_i = 128;
                size_t dl = strlen(dir);
                int named = 0;
                for (int n = 0; n < 1000 && !named; n++) {
                    char leaf[64];
                    int nw = n == 0
                        ? snprintf(leaf, sizeof leaf, "%s_%dbpm_%dbars_%s.wav", tag, bpm_i, bars_i, stamp)
                        : snprintf(leaf, sizeof leaf, "%s_%dbpm_%dbars_%s-%d.wav", tag, bpm_i, bars_i, stamp, n + 1);
                    if (nw < 1 || nw >= (int)sizeof leaf || dl + 1u + (size_t)nw >= sizeof path)
                        break;
                    memcpy(path, dir, dl);
                    path[dl] = '/';
                    memcpy(path + dl + 1, leaf, (size_t)nw + 1u);
                    if (access(path, F_OK) != 0) named = 1;
                }
                if (named) f = fopen(path, "wb");
                if (f) rc = write_wav_header(f, total, rate);
            }
        }

        uint32_t written = 0;
        while (rc == 0) {
            if (atomic_load_explicit(&c->take_abort, memory_order_acquire)
                || atomic_load_explicit(&c->quit, memory_order_acquire)) {
                aborted = 1;
                break;
            }
            int dr = drain_ring_chunk(c, f, &written, total);
            if (dr < 0) { rc = -1; break; }
            if (written >= total) break;
            if (dr == 0) {
                int m = atomic_load_explicit(&c->mode, memory_order_acquire);
                if (m == ST_SAVING) {
                    /* Final pass after ST_SAVING in case ring_w advanced before check. */
                    dr = drain_ring_chunk(c, f, &written, total);
                    if (dr < 0) { rc = -1; break; }
                    if (written >= total || dr == 0) break;
                } else if (m == ST_IDLE) {
                    aborted = 1;
                    break;
                } else {
                    struct timespec ts = { 0, 10 * 1000 * 1000 };
                    nanosleep(&ts, NULL);
                }
            }
        }

        if (f) {
            if (!aborted && rc == 0 && written == total) {
                if (fseek(f, 0, SEEK_SET) != 0 || write_wav_header(f, written, rate) != 0)
                    rc = -1;
            } else if (!aborted) {
                rc = -1;
            }
            if (fclose(f) != 0) rc = -1;
            if (aborted || rc != 0) unlink(path);
        }

        if (!aborted) {
            if (rc == 0) {
                snprintf(c->file, sizeof c->file, "%s", path);
#ifdef TRIB_CAPTURE_DEBUG
                write_take_debug(c, dir, path, written);
#endif
                atomic_store_explicit(&c->err, CAP_ERR_NONE, memory_order_relaxed);
                atomic_store_explicit(&c->status, CAP_SAVED, memory_order_release);
                if (atomic_load_explicit(&c->auto_rearm, memory_order_relaxed))
                    atomic_store_explicit(&c->rearm, 1, memory_order_release);
                else
                    atomic_store_explicit(&c->rearm, 0, memory_order_release);
            } else if (!atomic_load_explicit(&c->take_abort, memory_order_acquire)) {
                atomic_store_explicit(&c->err, CAP_ERR_DISK, memory_order_relaxed);
                atomic_store_explicit(&c->status, CAP_ERROR, memory_order_release);
                atomic_store_explicit(&c->rearm, 0, memory_order_release);
            }
            atomic_store_explicit(&c->writer_busy, 0, memory_order_release);
            atomic_store_explicit(&c->mode, ST_IDLE, memory_order_release);
        } else {
            atomic_store_explicit(&c->writer_busy, 0, memory_order_release);
        }
    }
    return NULL;
}

static int ensure_thread(cap_t *c) {
    if (c->thread_on) return 0;
    atomic_store_explicit(&c->quit, 0, memory_order_relaxed);
    if (pthread_create(&c->thread, NULL, writer_main, c) != 0) return -1;
    c->thread_on = 1;
    return 0;
}

int cap_arm(cap_t *c) {
    if (!c) return -1;
    if (atomic_load_explicit(&c->cb_required, memory_order_acquire)
        && !atomic_load_explicit(&c->cb_connected, memory_order_acquire)) {
        return -1;
    }
    int mode = atomic_load_explicit(&c->mode, memory_order_acquire);
    if (mode == ST_ARMED || mode == ST_DELAY || mode == ST_REC || mode == ST_SAVING) return 0;
    char dir[CAP_PATH];
    if (resolve_dir(c, dir, sizeof dir) != 0) {
        set_err(c, CAP_ERR_FOLDER);
        return -1;
    }
    ensure_folder(c);
    if (!c->ring) {
        c->ring = malloc((size_t)CAP_RING_FRAMES * 2u * sizeof(int16_t));
        if (!c->ring) {
            set_err(c, CAP_ERR_DISK);
            return -1;
        }
    }
    if (ensure_thread(c) != 0) {
        set_err(c, CAP_ERR_DISK);
        return -1;
    }
    for (int wait = 0; wait < 100 && atomic_load_explicit(&c->writer_busy, memory_order_acquire); wait++) {
        struct timespec ts = { 0, 5 * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
    snprintf(c->job_dir, sizeof c->job_dir, "%s", dir);
    snprintf(c->job_tag, sizeof c->job_tag, "%s", c->tag[0] ? c->tag : "EL");
    c->job_bars = atomic_load_explicit(&c->bars, memory_order_relaxed);
    c->file[0] = '\0';
    c->keep = 0;
    c->skip = 0;
    c->rec_left = 0;
    c->delay_left = 0;
    c->wait_audio = c->saw_stopped ? 1 : 0;
    if (c->saw_stopped) c->last_valid = 0;
    c->start_wait_frames = 0;
    c->first_audio_frames = 0;
    c->cb_wrap_pending = 0;
#ifdef TRIB_CAPTURE_DEBUG
    c->dbg_pos = 0;
    c->dbg_count = 0;
    c->dbg_tail = 0;
    c->dbg_armed_wraps = 0;
#endif
    atomic_store_explicit(&c->ring_r, 0, memory_order_relaxed);
    atomic_store_explicit(&c->ring_w, 0, memory_order_relaxed);
    atomic_store_explicit(&c->take_abort, 0, memory_order_relaxed);
    atomic_store_explicit(&c->filled, 0, memory_order_relaxed);
    atomic_store_explicit(&c->rearm, 0, memory_order_relaxed);
    atomic_store_explicit(&c->err, CAP_ERR_NONE, memory_order_relaxed);
    atomic_store_explicit(&c->mode, ST_ARMED, memory_order_release);
    atomic_store_explicit(&c->status, CAP_ARMED, memory_order_release);
    return 1;
}

void cap_cancel(cap_t *c) {
    if (!c) return;
    int mode = atomic_load_explicit(&c->mode, memory_order_acquire);
    if (mode == ST_SAVING || mode == ST_IDLE) return;
    c->keep = 0;
    c->rec_left = 0;
    c->delay_left = 0;
    c->wait_audio = c->saw_stopped ? 1 : 0;
    if (c->saw_stopped) c->last_valid = 0;
    c->start_wait_frames = 0;
    c->first_audio_frames = 0;
    c->cb_wrap_pending = 0;
#ifdef TRIB_CAPTURE_DEBUG
    c->dbg_pos = 0;
    c->dbg_count = 0;
    c->dbg_tail = 0;
    c->dbg_armed_wraps = 0;
#endif
    atomic_store_explicit(&c->take_abort, 1, memory_order_release);
    atomic_store_explicit(&c->rearm, 0, memory_order_relaxed);
    atomic_store_explicit(&c->mode, ST_IDLE, memory_order_release);
    atomic_store_explicit(&c->status, CAP_CANCELLED, memory_order_release);
}

cap_t *cap_create(const char *data_dir) {
    cap_t *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    atomic_store_explicit(&c->bars, 4, memory_order_relaxed);
    atomic_store_explicit(&c->sync_ms, CAP_DEFAULT_SYNC_MS, memory_order_relaxed);
    atomic_store_explicit(&c->latency, cap_sync_frames(CAP_DEFAULT_SYNC_MS, CAP_SR), memory_order_relaxed);
    atomic_store_explicit(&c->status, CAP_IDLE, memory_order_relaxed);
    apply_tag(c, "EL");
    c->rate = CAP_SR;
    c->job_rate = CAP_SR;
    atomic_store_explicit(&c->cb_required, 1, memory_order_relaxed);
    atomic_store_explicit(&c->cb_connected, 0, memory_order_relaxed);
    snprintf(c->cb_sock_path, sizeof c->cb_sock_path, "%s", CAP_CB_DEFAULT_SOCK);
    if (pthread_create(&c->cb_thread, NULL, cb_thread_main, c) == 0)
        c->cb_thread_on = 1;
    cap_set_drive(c, data_dir);
    ensure_folder(c);
    return c;
}

void cap_destroy(cap_t *c) {
    if (!c) return;
    atomic_store_explicit(&c->take_abort, 1, memory_order_release);
    atomic_store_explicit(&c->mode, ST_IDLE, memory_order_release);
    if (c->cb_thread_on) {
        atomic_store_explicit(&c->cb_quit, 1, memory_order_release);
        pthread_join(c->cb_thread, NULL);
        c->cb_thread_on = 0;
    }
    if (c->thread_on) {
        atomic_store_explicit(&c->quit, 1, memory_order_release);
        pthread_join(c->thread, NULL);
        c->thread_on = 0;
    }
    free(c->ring);
    free(c);
}

static int on_bar_line(double ppq, double bar, double tol) {
    if (!(bar > 0)) return 0;
    double m = fmod(ppq, bar);
    if (m < 0) m += bar;
    if (m > bar * 0.5) m = bar - m;
    return m <= tol;
}

static void note_block(cap_t *c, const cap_time_t *t) {
    c->last_ppq = t->ppq;
    c->last_bpm = t->bpm;
    c->last_frames = t->frames;
    c->last_valid = 1;
}

#ifdef TRIB_CAPTURE_DEBUG
static void dbg_record(cap_t *c, const cap_time_t *t, int mode, int playing,
                       int has_expect, double expect, double hop) {
    cap_dbg_t *e = &c->dbg_ring[c->dbg_pos];
    e->ppq = t->ppq;
    e->expect = has_expect ? expect : 0.0;
    e->hop = has_expect ? hop : 0.0;
    e->bpm = t->bpm;
    e->frames = t->frames;
    e->playing = playing ? 1 : 0;
    e->cycle = t->cycle;
    e->cycle_start = t->cycle_start;
    e->cycle_end = t->cycle_end;
    e->mode = mode;
    e->valid = has_expect ? 1 : 0;
    c->dbg_pos = (c->dbg_pos + 1) % CAP_DBG_N;
    if (c->dbg_count < CAP_DBG_N) c->dbg_count++;
}

static void dbg_trigger(cap_t *c) {
    if (atomic_load_explicit(&c->dbg_job, memory_order_acquire) != 0) return;
    int n = c->dbg_count;
    if (n > CAP_DBG_N) n = CAP_DBG_N;
    int start = (c->dbg_pos - n + CAP_DBG_N) % CAP_DBG_N;
    for (int i = 0; i < n; i++)
        c->dbg_snap[i] = c->dbg_ring[(start + i) % CAP_DBG_N];
    c->dbg_snap_n = n;
    memcpy(c->dbg_dir, c->job_dir, sizeof c->dbg_dir);
    atomic_store_explicit(&c->dbg_job, 1, memory_order_release);
}
#endif

static int is_wrap(const cap_t *c, const cap_time_t *t, double hop) {
    /* Allow one host block plus small MPC playhead jitter (~0.05 beat, well
     * below a 16th note) so straddling wraps are kept while mid-bar jumps abort. */
    const double jitter = 0.05;
    double sample_ppq = t->bpm / (60.0 * (double)CAP_SR);
    double last_end = c->last_ppq + (double)c->last_frames * c->last_bpm / (60.0 * (double)CAP_SR);
    if (!(hop < -sample_ppq)) return 0;
    if (t->cycle && t->cycle_end > t->cycle_start) {
        double tol_e = sample_ppq * (double)c->last_frames + jitter;
        double tol_s = sample_ppq * (double)t->frames + jitter;
        return fabs(t->ppq - t->cycle_start) <= tol_s
               && fabs(last_end - t->cycle_end) <= tol_e;
    }
    int numer = t->numer >= 1 ? t->numer : 4;
    int denom = t->denom >= 1 ? t->denom : 4;
    double bar = (double)numer * 4.0 / (double)denom;
    /* The next block can start up to one block past the bar it wrapped to.
     * On MPC One hardware, a looping sequence with no cycle flags can wrap
     * back to a bar line (e.g. 0.0) well before the expected bar end (0.86 to
     * 1.39+ beats early observed). Any backward jump (> 1 beat) that lands on
     * a bar line while playing at the same tempo is treated as a loop wrap;
     * forward jumps and mid-bar landings still abort with CAP_ERR_MOVE. */
    double tol = sample_ppq * (double)(c->last_frames > t->frames ? c->last_frames : t->frames) + jitter;
    return on_bar_line(t->ppq, bar, tol);
}

static uint32_t smooth_ring_fill(const cap_t *c) {
    if (c->fill_count < 1) return c->src_ring_behind;
    uint64_t sum = 0;
    for (int i = 0; i < c->fill_count; i++) sum += c->fill_hist[i];
    return (uint32_t)((sum + (uint64_t)(c->fill_count / 2)) / (uint64_t)c->fill_count);
}

static int begin_take(cap_t *c, const cap_time_t *t, int wrap_sample, int past_samples,
                      const char *reason, double ppq_before) {
    int numer = t->numer >= 1 ? t->numer : 4;
    int denom = t->denom >= 1 ? t->denom : 4;
    int bars = atomic_load_explicit(&c->bars, memory_order_relaxed);
    int rate = c->rate >= 8000 ? c->rate : CAP_SR;
    long long len = length_at(bars, numer, denom, t->bpm, rate);
    if (len < 1 || len > CAP_MAX_FRAMES) {
        set_err(c, CAP_ERR_LONG);
        return 0;
    }
    int sync_host = atomic_load_explicit(&c->latency, memory_order_relaxed);
    uint32_t ring_avg = smooth_ring_fill(c);
    int buf_host = (int)llround((double)ring_avg * (double)CAP_SR / (double)rate);
    if (buf_host < 0) buf_host = 0;
    if (buf_host > CAP_SR) buf_host = CAP_SR;
    int total_host = sync_host + buf_host;
    if (past_samples > 0) {
        total_host -= past_samples;
        if (total_host < 0) total_host = 0;
    }
    c->rec_bpm = t->bpm;
    c->lat_num = numer;
    c->lat_den = denom;
    c->job_bars = bars;
    c->job_rate = rate;
    atomic_store_explicit(&c->show_bars, bars, memory_order_relaxed);
    atomic_store_explicit(&c->total, (unsigned)len, memory_order_relaxed);
    atomic_store_explicit(&c->bar_frames,
                          (unsigned)length_at(1, numer, denom, t->bpm, rate),
                          memory_order_relaxed);
    atomic_store_explicit(&c->bpm_milli, (int)llround(t->bpm * 1000.0), memory_order_relaxed);
    atomic_store_explicit(&c->filled, 0, memory_order_relaxed);
    atomic_store_explicit(&c->ring_r, 0, memory_order_relaxed);
    atomic_store_explicit(&c->ring_w, 0, memory_order_relaxed);
    atomic_store_explicit(&c->take_abort, 0, memory_order_relaxed);
    c->rec_left = (int)len;
#ifdef TRIB_CAPTURE_DEBUG
    snprintf(c->dbg_start_reason, sizeof c->dbg_start_reason, "%s", reason ? reason : "?");
    c->dbg_ppq_before = ppq_before;
    c->dbg_ppq_after = t->ppq;
    c->dbg_wrap_sample = wrap_sample;
    c->dbg_start_ppq = t->ppq;
    c->dbg_start_sample_pos = c->stream_sample_pos;
    c->dbg_start_boundary = wrap_sample;
    c->dbg_start_ring_behind = ring_avg;
    c->dbg_start_ring_instant = c->src_ring_behind;
    c->dbg_ring_min = c->src_ring_behind;
    c->dbg_ring_max = c->src_ring_behind;
    c->dbg_first_audio_frames = c->first_audio_frames;
    c->dbg_measured_file_frames = (int)ring_avg;
    c->dbg_measured_host_frames = buf_host;
    c->dbg_sync_ms = atomic_load_explicit(&c->sync_ms, memory_order_relaxed);
    c->dbg_sync_host_frames = sync_host;
    c->dbg_total_host_frames = total_host;
    c->dbg_total_file_frames = (int)llround((double)total_host * (double)rate / (double)CAP_SR);
    c->dbg_leading_zeros = 0;
    c->dbg_total_zeros = 0;
    c->dbg_saw_nonzero = 0;
    c->dbg_first_onset_frame = -1;
#else
    (void)reason;
    (void)ppq_before;
#endif
    int start = wrap_sample + total_host;
    if (start < 0) start = 0;
#ifdef TRIB_CAPTURE_DEBUG
    c->dbg_chosen_start_sample = start;
#endif
    if (start < t->frames) {
        c->skip = start;
        c->keep = t->frames - start;
        if (c->keep > c->rec_left) c->keep = c->rec_left;
        c->delay_left = 0;
        atomic_store_explicit(&c->mode, ST_REC, memory_order_release);
    } else {
        c->skip = 0;
        c->keep = 0;
        c->delay_left = start - t->frames;
        atomic_store_explicit(&c->mode, ST_DELAY, memory_order_release);
    }
    atomic_store_explicit(&c->status, CAP_RECORDING, memory_order_release);
    atomic_fetch_add_explicit(&c->take_id, 1u, memory_order_release);
    return 1;
}

static void cb_fit_clear(cap_t *c) {
    c->cb_base_ts_us = 0;
    c->cb_fit_pos = 0;
    c->cb_fit_n = 0;
    c->cb_stall_count = 0;
    c->cb_wrap_pending = 0;
}

static double cb_fit_mean_rel(const cap_t *c) {
    if (c->cb_fit_n < 1) return 0.0;
    double sum = 0.0;
    for (int i = 0; i < c->cb_fit_n; i++) sum += c->cb_fit_rel[i];
    return sum / (double)c->cb_fit_n;
}

static void cb_fit_reset_one(cap_t *c, uint64_t ts_us, int64_t seq_tick, double us_per_tick) {
    c->cb_base_ts_us = ts_us;
    c->cb_fit_rel[0] = -(double)seq_tick * us_per_tick;
    c->cb_fit_pos = 1 % CAP_CB_FIT_WIN;
    c->cb_fit_n = 1;
    c->cb_stall_count = 0;
}

static void cb_fit_push(cap_t *c, uint64_t ts_us, int64_t seq_tick, double us_per_tick) {
    if (c->cb_fit_n < 1 || c->cb_base_ts_us == 0) {
        cb_fit_reset_one(c, ts_us, seq_tick, us_per_tick);
        return;
    }
    double rel = (double)((int64_t)(ts_us - c->cb_base_ts_us)) - (double)seq_tick * us_per_tick;
    double mean = cb_fit_mean_rel(c);
    /* Reject mixing across a jump, stall recovery, or wrap (> 50 ms step-1 shift). */
    if (fabs(rel - mean) > 50000.0) {
        cb_fit_reset_one(c, ts_us, seq_tick, us_per_tick);
        return;
    }
    c->cb_fit_rel[c->cb_fit_pos] = rel;
    c->cb_fit_pos = (c->cb_fit_pos + 1) % CAP_CB_FIT_WIN;
    if (c->cb_fit_n < CAP_CB_FIT_WIN) c->cb_fit_n++;
    c->cb_stall_count = 0;
}

#ifdef TRIB_CAPTURE_DEBUG
static void cb_fit_stats(const cap_t *c, double *out_min, double *out_max, double *out_rms) {
    if (c->cb_fit_n < 1) {
        *out_min = 0.0; *out_max = 0.0; *out_rms = 0.0;
        return;
    }
    double mean = cb_fit_mean_rel(c);
    double mn = 0.0, mx = 0.0, sq = 0.0;
    for (int i = 0; i < c->cb_fit_n; i++) {
        double d = c->cb_fit_rel[i] - mean;
        if (i == 0 || d < mn) mn = d;
        if (i == 0 || d > mx) mx = d;
        sq += d * d;
    }
    *out_min = mn;
    *out_max = mx;
    *out_rms = sqrt(sq / (double)c->cb_fit_n);
}
#endif

static void cap_transport_cb(cap_t *c, const cap_time_t *t, const cap_pos_t *pos) {
    uint64_t block_ts = t->block_ts_us ? t->block_ts_us : cap_monotonic_us();
    int playing = pos->playing && pos->bpm > 0.0 && t->frames > 0;

    if (t->frames > 0) c->stream_sample_pos += (uint64_t)t->frames;
    if (!playing) {
        c->saw_stopped = 1;
        c->play_active = 0;
        cb_fit_clear(c);
    } else {
        c->saw_stopped = 0;
        if (!c->play_active) {
            c->play_active = 1;
            c->start_wait_frames = 0;
        }
    }

    int mode = atomic_load_explicit(&c->mode, memory_order_acquire);
    int is_new_pos = (pos->ts_us != 0 && pos->ts_us != c->cb_last_ts_us);
    if (is_new_pos) {
        uint64_t prev_ts = c->cb_last_ts_us;
        int64_t prev_tick = c->cb_prev_tick;
        c->cb_last_ts_us = pos->ts_us;
#ifdef TRIB_CAPTURE_DEBUG
        c->dbg_pos_hist[c->dbg_pos_hist_pos] = *pos;
        c->dbg_pos_hist_pos = (c->dbg_pos_hist_pos + 1) % CAP_CB_POS_HIST;
        if (c->dbg_pos_hist_n < CAP_CB_POS_HIST) c->dbg_pos_hist_n++;
#endif
        if (playing && pos->bpm > 0.0) {
            double us_per_tick = 60000000.0 / (pos->bpm * 960.0);
            int tempo_changed = c->cb_prev_bpm > 0.0 && fabs(pos->bpm - c->cb_prev_bpm) > 0.05;
            int epoch_changed = c->cb_prev_epoch != 0 && pos->epoch != c->cb_prev_epoch;
            if (!c->cb_prev_playing || tempo_changed || epoch_changed) {
                /* Wait for seq_tick to actually advance before locking step 1 so
                 * count-in / stationary seq_tick == 0 plateaus never poison the fit. */
                cb_fit_clear(c);
            } else if (pos->seq_tick < prev_tick) {
                /* Real wrap back to sequence start (seq_tick -> ~0). */
                cb_fit_reset_one(c, pos->ts_us, pos->seq_tick, us_per_tick);
                if (mode == ST_ARMED && !c->wait_audio) {
                    c->cb_wrap_pending = 1;
                    c->cb_wrap_target_rel_us = c->cb_fit_rel[0];
                    c->cb_wrap_reason_wrap = 1;
                    c->cb_wrap_ppq_before = (double)prev_tick / 960.0;
                }
            } else if (pos->seq_tick > prev_tick) {
                /* Advancing seq_tick: verify rate consistency before updating window. */
                int sane = 1;
                if (prev_ts != 0 && pos->ts_us > prev_ts) {
                    double dt_us = (double)(pos->ts_us - prev_ts);
                    double dtick_us = (double)(pos->seq_tick - prev_tick) * us_per_tick;
                    if (dt_us > 1000.0 && fabs(dtick_us - dt_us) > dt_us * 0.5 + 30000.0)
                        sane = 0;
                }
                if (sane) cb_fit_push(c, pos->ts_us, pos->seq_tick, us_per_tick);
                else cb_fit_reset_one(c, pos->ts_us, pos->seq_tick, us_per_tick);
            } else {
                /* Stationary seq_tick (e.g. count-in or duplicate UI frame): never mix into fit. */
                if (++c->cb_stall_count >= 3) cb_fit_clear(c);
            }
            c->cb_prev_tick = pos->seq_tick;
            c->cb_prev_bpm = pos->bpm;
            c->cb_prev_epoch = pos->epoch;
        }
        c->cb_prev_playing = playing;
    }

    c->skip = 0;
    c->keep = 0;
    if (mode == ST_SAVING) return;
    if (mode == ST_IDLE) {
        if (atomic_exchange_explicit(&c->rearm, 0, memory_order_acq_rel)) {
            c->wait_audio = !playing ? 1 : 0;
            c->cb_wrap_pending = 0;
            atomic_store_explicit(&c->mode, ST_ARMED, memory_order_release);
            atomic_store_explicit(&c->status, CAP_ARMED, memory_order_release);
            mode = ST_ARMED;
        } else {
            return;
        }
    }
    if (mode != ST_ARMED && mode != ST_DELAY && mode != ST_REC) return;

    if (!playing) {
        if (mode == ST_DELAY || mode == ST_REC) set_err(c, CAP_ERR_STOP);
        else {
            c->wait_audio = 1;
            c->cb_wrap_pending = 0;
            c->start_wait_frames = 0;
            c->first_audio_frames = 0;
        }
        return;
    }

    int numer = pos->numer >= 1 ? pos->numer : 4;
    int denom = pos->denom >= 1 ? pos->denom : 4;
    if (mode == ST_DELAY || mode == ST_REC) {
        if (fabs(pos->bpm - c->rec_bpm) > 0.05) {
            set_err(c, CAP_ERR_TEMPO);
            return;
        }
        if (numer != c->lat_num || denom != c->lat_den) {
            set_err(c, CAP_ERR_METER);
            return;
        }
    }

    if (mode == ST_ARMED && !c->wait_audio && c->cb_base_ts_us != 0 && pos->bpm > 0.0) {
        double block_dur_us = (double)t->frames * 1000000.0 / (double)CAP_SR;
        double block_rel_us = (double)((int64_t)(block_ts - c->cb_base_ts_us));
        int fire = 0;
        double target_rel_us = 0.0;
        int reason_wrap = 1;
        double ppq_before = (double)pos->seq_tick / 960.0;

        if (c->cb_wrap_pending) {
            target_rel_us = c->cb_wrap_target_rel_us;
            reason_wrap = c->cb_wrap_reason_wrap;
            ppq_before = c->cb_wrap_ppq_before;
            fire = 1;
        } else if (c->cb_fit_n >= 2 && pos->seq_len > 0) {
            double us_per_tick = 60000000.0 / (pos->bpm * 960.0);
            double loop_us = (double)pos->seq_len * us_per_tick;
            double rem_ticks_us = (double)(pos->seq_len - pos->seq_tick) * us_per_tick;
            /* Only extrapolate to the loop wrap when POS is actually in the final
             * 250 ms before seq_len -> 0; never fire mid-loop (e.g. bar 2 of 2). */
            if (pos->seq_tick >= 0 && rem_ticks_us <= 250000.0) {
                double mean_rel = cb_fit_mean_rel(c);
                double next_wrap_rel = mean_rel + loop_us;
                double delta_us = next_wrap_rel - block_rel_us;
                if (delta_us <= block_dur_us && delta_us >= -250000.0) {
                    target_rel_us = next_wrap_rel;
                    reason_wrap = 1;
                    ppq_before = (double)pos->seq_tick / 960.0;
                    fire = 1;
                }
            }
        }

        if (fire) {
            double delta_us = target_rel_us - block_rel_us;
            int boundary_offset = (int)llround(delta_us * (double)CAP_SR / 1000000.0);
            cap_time_t ct = *t;
            ct.bpm = pos->bpm;
            ct.numer = numer;
            ct.denom = denom;
            ct.ppq = (double)pos->seq_tick / 960.0;
#ifdef TRIB_CAPTURE_DEBUG
            c->dbg_use_cb = 1;
            c->dbg_step1_us = (double)c->cb_base_ts_us + target_rel_us;
            c->dbg_block_ts_us = block_ts;
            c->dbg_jitter_n = c->cb_fit_n;
            cb_fit_stats(c, &c->dbg_jitter_min_us, &c->dbg_jitter_max_us, &c->dbg_jitter_rms_us);
            int np = c->dbg_pos_hist_n;
            if (np > CAP_CB_POS_HIST) np = CAP_CB_POS_HIST;
            int pstart = (c->dbg_pos_hist_pos - np + CAP_CB_POS_HIST) % CAP_CB_POS_HIST;
            for (int i = 0; i < np; i++)
                c->dbg_pos_snap[i] = c->dbg_pos_hist[(pstart + i) % CAP_CB_POS_HIST];
            c->dbg_pos_snap_n = np;
#endif
            c->cb_wrap_pending = 0;
            if (!begin_take(c, &ct, boundary_offset, 0,
                            reason_wrap ? "wrap" : "start",
                            ppq_before))
                return;
        }
    } else if (mode == ST_DELAY) {
        if (c->delay_left >= t->frames) {
            c->delay_left -= t->frames;
        } else {
            c->skip = c->delay_left;
            c->keep = t->frames - c->delay_left;
            if (c->keep > c->rec_left) c->keep = c->rec_left;
            c->delay_left = 0;
            atomic_store_explicit(&c->mode, ST_REC, memory_order_release);
        }
    } else if (mode == ST_REC) {
        c->skip = 0;
        c->keep = t->frames;
        if (c->keep > c->rec_left) c->keep = c->rec_left;
    }
}

void cap_transport(cap_t *c, const cap_time_t *t) {
    if (!c || !t) return;
    cap_pos_t pos;
    memset(&pos, 0, sizeof pos);
    if (atomic_load_explicit(&c->cb_connected, memory_order_acquire) && cb_read_pos(c, &pos)) {
        cap_transport_cb(c, t, &pos);
        return;
    }
    if (atomic_load_explicit(&c->cb_required, memory_order_acquire)) {
        c->skip = 0;
        c->keep = 0;
        return;
    }
#ifdef TRIB_CAPTURE_DEBUG
    c->dbg_use_cb = 0;
#endif
    int playing = t->playing && t->bpm > 0.0 && t->ppq >= 0.0 && t->frames > 0;
    int prev_playing = c->play_active;
    int play_started = playing && !prev_playing;
    if (t->frames > 0) c->stream_sample_pos += (uint64_t)t->frames;
    if (!playing) {
        c->saw_stopped = 1;
        c->play_active = 0;
    } else {
        c->saw_stopped = 0;
        if (!c->play_active) {
            c->play_active = 1;
            c->start_wait_frames = 0;
        }
    }
    int mode = atomic_load_explicit(&c->mode, memory_order_acquire);
    c->skip = 0;
    c->keep = 0;
    if (mode == ST_SAVING) return;
    if (mode == ST_IDLE) {
#ifdef TRIB_CAPTURE_DEBUG
        if (c->dbg_tail > 0) {
            dbg_record(c, t, mode, playing, 0, 0.0, 0.0);
            if (--c->dbg_tail == 0) dbg_trigger(c);
        }
#endif
        if (atomic_exchange_explicit(&c->rearm, 0, memory_order_acq_rel)) {
            c->wait_audio = !playing ? 1 : 0;
            if (!playing) c->last_valid = 0;
#ifdef TRIB_CAPTURE_DEBUG
            c->dbg_pos = 0;
            c->dbg_count = 0;
            c->dbg_tail = 0;
            c->dbg_armed_wraps = 0;
#endif
            atomic_store_explicit(&c->mode, ST_ARMED, memory_order_release);
            atomic_store_explicit(&c->status, CAP_ARMED, memory_order_release);
            mode = ST_ARMED;
        } else {
            if (playing) note_block(c, t);
            else c->last_valid = 0;
            return;
        }
    }
    if (mode != ST_ARMED && mode != ST_DELAY && mode != ST_REC) return;

    if (!playing) {
#ifdef TRIB_CAPTURE_DEBUG
        dbg_record(c, t, mode, 0, 0, 0.0, 0.0);
#endif
        if (mode == ST_DELAY || mode == ST_REC) set_err(c, CAP_ERR_STOP);
        else {
            c->last_valid = 0;
            c->wait_audio = 1;
            c->start_wait_frames = 0;
            c->first_audio_frames = 0;
        }
        return;
    }

    int was_valid = c->last_valid;
    double prev_ppq = c->last_ppq;
    int prev_frames = c->last_frames;
    if (c->last_valid) {
        double expect = c->last_ppq + (double)c->last_frames * c->last_bpm
                        / (60.0 * (double)CAP_SR);
        double hop = t->ppq - expect;
#ifdef TRIB_CAPTURE_DEBUG
        dbg_record(c, t, mode, 1, 1, expect, hop);
#endif
        /* The MPC's playhead wanders by about a thousandth of a beat every
         * block, and a tempo nudge can tug it back by a few hundredths.
         * A step inside one beat is still this playhead. A bigger step is
         * a real jump, unless the sequence just looped back to a bar. */
        if (fabs(hop) > 1.0) {
            if (!is_wrap(c, t, hop)) {
                if (mode == ST_ARMED) c->last_valid = 0;
                else {
#ifdef TRIB_CAPTURE_DEBUG
                    c->dbg_tail = CAP_DBG_TAIL;
                    dbg_trigger(c);
#endif
                    set_err(c, CAP_ERR_MOVE);
                    return;
                }
            }
        }
    } else {
#ifdef TRIB_CAPTURE_DEBUG
        dbg_record(c, t, mode, 1, 0, 0.0, 0.0);
#endif
    }

    if (mode == ST_DELAY || mode == ST_REC) {
        if (fabs(t->bpm - c->rec_bpm) > 0.01) {
            set_err(c, CAP_ERR_TEMPO);
            return;
        }
        int numer = t->numer >= 1 ? t->numer : 4;
        int denom = t->denom >= 1 ? t->denom : 4;
        if (numer != c->lat_num || denom != c->lat_den) {
            set_err(c, CAP_ERR_METER);
            return;
        }
    }

    if (mode == ST_ARMED) {
        /* Only start on real step 1:
         *  (a) play start from stopped (ppq near sequence start, !was_valid), or
         *  (b) a loop wrap (backward ppq jump landing near sequence start).
         * Never start on a bar line computed mid-loop from ppq. */
        double sample_ppq = t->bpm / (60.0 * (double)CAP_SR);
        double seq_start = (t->cycle && t->cycle_end > t->cycle_start) ? t->cycle_start : 0.0;
        int max_f = was_valid && prev_frames > t->frames ? prev_frames : t->frames;
        double tol = sample_ppq * (double)max_f + 0.05;
        int back_jump = was_valid && (t->ppq < prev_ppq - sample_ppq);
#ifdef TRIB_CAPTURE_DEBUG
        if (back_jump) {
            int slot = c->dbg_armed_wraps % CAP_DBG_WRAP_N;
            c->dbg_armed_from[slot] = prev_ppq;
            c->dbg_armed_to[slot] = t->ppq;
            c->dbg_armed_wait[slot] = c->wait_audio;
            c->dbg_armed_wraps++;
        }
#endif
        if (!c->wait_audio && fabs(t->ppq - seq_start) <= tol) {
            int past = 0;
            if (t->ppq > seq_start) {
                past = (int)llround((t->ppq - seq_start) * 60.0 * (double)CAP_SR / t->bpm);
                if (past < 0) past = 0;
            }
            if (back_jump) {
                if (!begin_take(c, t, 0, past, "wrap", prev_ppq)) return;
            } else if (play_started) {
                if (!begin_take(c, t, 0, past, "start", -1.0)) return;
            }
        }
    } else if (mode == ST_DELAY) {
        if (c->delay_left >= t->frames) {
            c->delay_left -= t->frames;
        } else {
            c->skip = c->delay_left;
            c->keep = t->frames - c->delay_left;
            if (c->keep > c->rec_left) c->keep = c->rec_left;
            c->delay_left = 0;
            atomic_store_explicit(&c->mode, ST_REC, memory_order_release);
        }
    } else if (mode == ST_REC) {
        c->skip = 0;
        c->keep = t->frames;
        if (c->keep > c->rec_left) c->keep = c->rec_left;
    }
    note_block(c, t);
}

void cap_note_source(cap_t *c, const int16_t *lr, int frames, uint32_t ring_behind) {
    if (!c || frames < 1) return;
    c->src_ring_behind = ring_behind;
    c->fill_hist[c->fill_pos] = ring_behind;
    c->fill_pos = (c->fill_pos + 1) % CAP_FILL_WIN;
    if (c->fill_count < CAP_FILL_WIN) c->fill_count++;
    int mode = atomic_load_explicit(&c->mode, memory_order_acquire);
#ifdef TRIB_CAPTURE_DEBUG
    if (mode == ST_DELAY || mode == ST_REC) {
        if (ring_behind < c->dbg_ring_min) c->dbg_ring_min = ring_behind;
        if (ring_behind > c->dbg_ring_max) c->dbg_ring_max = ring_behind;
    }
#endif
    if (!lr) return;
    if (mode != ST_ARMED) return;
    if (!c->wait_audio || !c->play_active) return;
    for (int i = 0; i < frames; i++) {
        if (lr[i * 2] != 0 || lr[i * 2 + 1] != 0) {
            c->first_audio_frames = c->start_wait_frames + (uint32_t)i;
            c->wait_audio = 0;
            return;
        }
    }
    c->start_wait_frames += (uint32_t)frames;
}

void cap_audio(cap_t *c, const int16_t *lr, int frames) {
    if (!c || !lr || frames < 1) return;
    cap_note_source(c, lr, frames, 0);
    if (atomic_load_explicit(&c->mode, memory_order_acquire) != ST_REC) return;
    int skip = c->skip;
    int keep = c->keep;
    c->keep = 0;
    if (keep < 1 || skip >= frames) return;
    if (skip < 0) skip = 0;
    if (skip + keep > frames) keep = frames - skip;
    cap_write(c, lr + (size_t)skip * 2, keep);
}

void cap_take_span(cap_t *c, int frames, int *skip, int *keep) {
    if (skip) *skip = 0;
    if (keep) *keep = 0;
    if (!c || frames < 1) return;
    if (atomic_load_explicit(&c->mode, memory_order_acquire) != ST_REC) return;
    int s = c->skip;
    int k = c->keep;
    if (s < 0) s = 0;
    if (k < 0) k = 0;
    if (s >= frames) {
        c->skip = s - frames;
        return;
    }
    int use = frames - s;
    if (use > k) use = k;
    if (skip) *skip = s;
    if (keep) *keep = use;
    c->skip = 0;
    c->keep = k - use;
}

void cap_write(cap_t *c, const int16_t *lr, int frames) {
    if (!c || !lr || frames < 1) return;
    if (atomic_load_explicit(&c->mode, memory_order_acquire) != ST_REC) return;
    uint32_t filled = atomic_load_explicit(&c->filled, memory_order_relaxed);
    uint32_t total = atomic_load_explicit(&c->total, memory_order_relaxed);
    if (filled >= total) return;
    if (filled + (uint32_t)frames > total) frames = (int)(total - filled);
    if (frames < 1 || !c->ring) return;
#ifdef TRIB_CAPTURE_DEBUG
    for (int i = 0; i < frames; i++) {
        int l = lr[i * 2];
        int r_s = lr[i * 2 + 1];
        int z = (l == 0 && r_s == 0);
        if (z) {
            c->dbg_total_zeros++;
            if (!c->dbg_saw_nonzero) c->dbg_leading_zeros++;
        } else {
            c->dbg_saw_nonzero = 1;
            if (c->dbg_first_onset_frame < 0 && (l > 256 || l < -256 || r_s > 256 || r_s < -256))
                c->dbg_first_onset_frame = (int)(filled + (uint32_t)i);
        }
    }
#endif
    uint32_t r = atomic_load_explicit(&c->ring_r, memory_order_acquire);
    uint32_t w = atomic_load_explicit(&c->ring_w, memory_order_relaxed);
    if (CAP_RING_FRAMES - (w - r) < (uint32_t)frames) {
        set_err(c, CAP_ERR_DISK);
        return;
    }
    uint32_t pos = w & CAP_RING_MASK;
    uint32_t first = CAP_RING_FRAMES - pos;
    if (first > (uint32_t)frames) first = (uint32_t)frames;
    memcpy(c->ring + (size_t)pos * 2u, lr, (size_t)first * 2u * sizeof(int16_t));
    uint32_t second = (uint32_t)frames - first;
    if (second > 0)
        memcpy(c->ring, lr + (size_t)first * 2u, (size_t)second * 2u * sizeof(int16_t));
    atomic_store_explicit(&c->ring_w, w + (uint32_t)frames, memory_order_release);
    filled += (uint32_t)frames;
    c->rec_left -= frames;
    atomic_store_explicit(&c->filled, filled, memory_order_release);
    if (c->rec_left < 1 || filled >= total) {
        atomic_store_explicit(&c->mode, ST_SAVING, memory_order_release);
    }
}

int cap_keep_count(const cap_t *c) { return c ? c->keep : 0; }
int cap_source(const cap_t *c) {
    return c ? atomic_load_explicit(&c->source, memory_order_relaxed) : 0;
}
int cap_len_index(const cap_t *c) {
    if (!c) return 3;
    return index_of_bars(atomic_load_explicit(&c->bars, memory_order_relaxed));
}
int cap_dest(const cap_t *c) {
    return c ? atomic_load_explicit(&c->dest, memory_order_relaxed) : 0;
}
int cap_auto(const cap_t *c) {
    return c ? atomic_load_explicit(&c->auto_rearm, memory_order_relaxed) : 0;
}
int cap_arm_on(const cap_t *c) {
    if (!c) return 0;
    int m = atomic_load_explicit(&c->mode, memory_order_acquire);
    return m == ST_ARMED || m == ST_DELAY || m == ST_REC;
}
int cap_code(const cap_t *c) {
    return c ? atomic_load_explicit(&c->status, memory_order_acquire) : CAP_IDLE;
}

int cap_status(const cap_t *c, char *buf, int n) {
    if (!c || !buf || n < 2) return 0;
    int st = atomic_load_explicit(&c->status, memory_order_acquire);
    int err = atomic_load_explicit(&c->err, memory_order_relaxed);
    if (st == CAP_IDLE && atomic_load_explicit(&c->cb_required, memory_order_acquire)
        && !atomic_load_explicit(&c->cb_connected, memory_order_acquire))
        return snprintf(buf, n, "Needs Clip Bridge");
    if (st == CAP_ARMED) return snprintf(buf, n, "Armed");
    if (st == CAP_RECORDING) {
        unsigned one = atomic_load_explicit(&c->bar_frames, memory_order_relaxed);
        unsigned filled = atomic_load_explicit(&c->filled, memory_order_relaxed);
        unsigned bars = (unsigned)atomic_load_explicit(&c->show_bars, memory_order_relaxed);
        if (bars < 1) bars = (unsigned)atomic_load_explicit(&c->bars, memory_order_relaxed);
        unsigned cur = 1;
        if (one > 0) cur = filled / one + 1;
        if (cur < 1) cur = 1;
        if (cur > bars) cur = bars;
        return snprintf(buf, n, "Recording %u/%u", cur, bars);
    }
    if (st == CAP_SAVED) return snprintf(buf, n, "Saved");
    if (st == CAP_CANCELLED) return snprintf(buf, n, "Cancelled");
    if (st == CAP_ERROR) {
        const char *why = "could not save";
        if (err == CAP_ERR_TEMPO) why = "tempo changed";
        else if (err == CAP_ERR_STOP) why = "transport stopped";
        else if (err == CAP_ERR_MOVE) why = "transport moved";
        else if (err == CAP_ERR_METER) why = "meter changed";
        else if (err == CAP_ERR_LONG) why = "too long";
        else if (err == CAP_ERR_FOLDER) why = "no folder";
        return snprintf(buf, n, "Error: %s", why);
    }
    return snprintf(buf, n, "Idle");
}

int cap_path(const cap_t *c, char *buf, int n) {
    if (!c || !buf || n < 2) return 0;
    char dir[CAP_PATH];
    if (resolve_dir(c, dir, sizeof dir) != 0) return snprintf(buf, n, "not plugged in");
    return snprintf(buf, n, "%s", dir);
}

int cap_wait(cap_t *c, int ms) {
    if (!c) return CAP_IDLE;
    int step = 5;
    for (int waited = 0; waited <= ms; waited += step) {
        int st = atomic_load_explicit(&c->status, memory_order_acquire);
        int mode = atomic_load_explicit(&c->mode, memory_order_acquire);
        if (st == CAP_SAVED || st == CAP_ERROR || st == CAP_CANCELLED) {
            if (mode != ST_SAVING
                && atomic_load_explicit(&c->writer_busy, memory_order_acquire) == 0
#ifdef TRIB_CAPTURE_DEBUG
                && atomic_load_explicit(&c->dbg_job, memory_order_acquire) == 0
#endif
                )
                return st;
        }
        struct timespec ts = { 0, step * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
    return atomic_load_explicit(&c->status, memory_order_acquire);
}

const char *cap_last_file(const cap_t *c) {
    if (!c || !c->file[0]) return "";
    return c->file;
}
