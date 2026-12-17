/* Placeholders for the cap_* parameter slots.
 * Old projects still address these keys. Nothing here arms, records,
 * writes a file, or opens a socket.
 * Copyright (C) 2026 Stampman3000
 * This program is free software under the GNU General Public License, version 3.
 */
#include "capture.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>

static const int k_bars[CAP_BAR_COUNT] = { 1, 2, 3, 4, 5, 6, 7, 8, 16, 32, 64, 128 };

struct cap {
    atomic_int bars;
    atomic_int source;
    atomic_int dest;
    atomic_int auto_on;
    atomic_int sync_ms;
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
    return 3;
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
    static const int map[5] = { 0, 1, 3, 7, 8 };
    if (old_index < 0) old_index = 0;
    if (old_index > 4) old_index = 4;
    return map[old_index];
}

int cap_legacy_replayed_index(int replayed_index) {
    /* Old 5-option positions land on 0, 3, 6, 8, 11 once the list grew to 12.
     * Index 3 stays 3 so a default project is not shifted. */
    if (replayed_index == 6) return 3;
    if (replayed_index == 8) return 7;
    if (replayed_index == 11) return 8;
    return replayed_index;
}

cap_t *cap_create(const char *data_dir) {
    cap_t *c = calloc(1, sizeof *c);
    (void)data_dir;
    if (!c) return NULL;
    atomic_store_explicit(&c->bars, 4, memory_order_relaxed);
    atomic_store_explicit(&c->sync_ms, CAP_DEFAULT_SYNC_MS, memory_order_relaxed);
    return c;
}

void cap_destroy(cap_t *c) {
    free(c);
}

void cap_set_tag(cap_t *c, const char *device_name) { (void)c; (void)device_name; }
void cap_set_override(cap_t *c, const char *folder) { (void)c; (void)folder; }
void cap_set_cb_socket(cap_t *c, const char *path) { (void)c; (void)path; }
void cap_set_require_cb(cap_t *c, int required) { (void)c; (void)required; }
void cap_push_pos(cap_t *c, const cap_pos_t *pos) { (void)c; (void)pos; }
int cap_cb_connected(const cap_t *c) { (void)c; return 0; }
void cap_set_drive(cap_t *c, const char *data_dir) { (void)c; (void)data_dir; }
void cap_set_rate(cap_t *c, int rate) { (void)c; (void)rate; }

int cap_sync_frames(int ms, int rate) {
    if (ms < 0) ms = 0;
    if (ms > CAP_MAX_SYNC_MS) ms = CAP_MAX_SYNC_MS;
    if (rate < 8000) rate = CAP_SR;
    return (int)llround((double)ms * (double)rate / 1000.0);
}

void cap_set_latency(cap_t *c, int samples) {
    if (!c) return;
    if (samples < 0) samples = 0;
    int ms = (int)llround((double)samples * 1000.0 / (double)CAP_SR);
    if (ms < 0) ms = 0;
    if (ms > CAP_MAX_SYNC_MS) ms = CAP_MAX_SYNC_MS;
    atomic_store_explicit(&c->sync_ms, ms, memory_order_relaxed);
}

int cap_set_sync_ms(cap_t *c, int ms) {
    if (!c) return CAP_DEFAULT_SYNC_MS;
    if (ms < 0) ms = 0;
    if (ms > CAP_MAX_SYNC_MS) ms = CAP_MAX_SYNC_MS;
    atomic_store_explicit(&c->sync_ms, ms, memory_order_relaxed);
    return ms;
}

int cap_sync_ms(const cap_t *c) {
    return c ? atomic_load_explicit(&c->sync_ms, memory_order_relaxed) : CAP_DEFAULT_SYNC_MS;
}

int cap_set_len_index(cap_t *c, int index) {
    if (!c) return 0;
    atomic_store_explicit(&c->bars, bars_of(index), memory_order_relaxed);
    return index_of_bars(atomic_load_explicit(&c->bars, memory_order_relaxed));
}

int cap_set_bars(cap_t *c, int bars) {
    if (!c) return 4;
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
    atomic_store_explicit(&c->source, index, memory_order_relaxed);
    return index;
}

int cap_set_dest(cap_t *c, int index) {
    if (!c) return 0;
    if (index < 0) index = 0;
    if (index > 3) index = 3;
    atomic_store_explicit(&c->dest, index, memory_order_relaxed);
    return index;
}

int cap_set_auto(cap_t *c, int on) {
    if (!c) return 0;
    atomic_store_explicit(&c->auto_on, on ? 1 : 0, memory_order_relaxed);
    return on ? 1 : 0;
}

int cap_arm(cap_t *c) {
    (void)c;
    return 0;
}

void cap_cancel(cap_t *c) { (void)c; }

void cap_transport(cap_t *c, const cap_time_t *t) { (void)c; (void)t; }
void cap_audio(cap_t *c, const int16_t *lr, int frames) { (void)c; (void)lr; (void)frames; }
void cap_note_source(cap_t *c, const int16_t *lr, int frames, uint32_t ring_behind) {
    (void)c; (void)lr; (void)frames; (void)ring_behind;
}

void cap_take_span(cap_t *c, int frames, int *skip, int *keep) {
    (void)c; (void)frames;
    if (skip) *skip = 0;
    if (keep) *keep = 0;
}

void cap_write(cap_t *c, const int16_t *lr, int frames) { (void)c; (void)lr; (void)frames; }

int cap_keep_count(const cap_t *c) { (void)c; return 0; }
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
    return c ? atomic_load_explicit(&c->auto_on, memory_order_relaxed) : 0;
}
int cap_arm_on(const cap_t *c) { (void)c; return 0; }
int cap_code(const cap_t *c) { (void)c; return CAP_IDLE; }

int cap_status(const cap_t *c, char *buf, int n) {
    (void)c;
    if (!buf || n < 1) return 0;
    buf[0] = '\0';
    return 0;
}

int cap_path(const cap_t *c, char *buf, int n) {
    (void)c;
    if (!buf || n < 1) return 0;
    buf[0] = '\0';
    return 0;
}

int cap_wait(cap_t *c, int ms) { (void)c; (void)ms; return CAP_IDLE; }

const char *cap_last_file(const cap_t *c) { (void)c; return ""; }
