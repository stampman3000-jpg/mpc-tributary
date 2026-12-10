/* Desktop tests for bar-locked capture. No USB, no MPC.
 * The clock fed in here is the one the official MPC host reports on each block:
 * playhead, tempo, meter, bar start, playing, and loop points.
 */
#include "../src/capture.h"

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

static int failures = 0;

static void check(int ok, const char *what) {
    printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) failures++;
}

static int16_t tone(int k) {
    return (int16_t)((k * 17) % 20001 - 10000);
}

static int g_sine_start;
static int g_sine_period;

static int16_t sine_at(int k) {
    int p = k - g_sine_start;
    double x = sin(2.0 * 3.14159265358979323846 * (double)p / (double)g_sine_period);
    return (int16_t)llround(x * 12000.0);
}

static int g_click_delay;
static int16_t click16_at(int k) {
    int p = k - g_click_delay;
    if (p < 0) return 0;
    /* 16th note at 120 BPM, 44.1 kHz = 5512.5 samples. Put a 4-sample click on every 16th. */
    int step = (int)floor((double)p / 5512.5);
    int pos = (int)llround((double)step * 5512.5);
    return (p >= pos && p < pos + 4) ? 12000 : 10;
}

static double step_ppq(double ppq, double bpm, int frames) {
    return ppq + (double)frames * bpm / (60.0 * 44100.0);
}

static void feed(cap_t *c, double ppq, double bpm, int numer, int denom, double bar_start,
                 int playing, int cycle, double c0, double c1, int frames, int k, int16_t (*sig)(int)) {
    int16_t buf[1024];
    if (frames > 512) frames = 512;
    for (int i = 0; i < frames; i++) {
        int16_t s = sig(k + i);
        buf[i * 2] = s;
        buf[i * 2 + 1] = (int16_t)(-s / 2);
    }
    cap_time_t t;
    memset(&t, 0, sizeof t);
    t.ppq = ppq;
    t.bpm = bpm;
    t.numer = numer;
    t.denom = denom;
    t.bar_start = bar_start;
    t.playing = playing;
    t.cycle = cycle;
    t.cycle_start = c0;
    t.cycle_end = c1;
    t.frames = frames;
    cap_transport(c, &t);
    cap_audio(c, buf, frames);
}

static int run(cap_t *c, double ppq, double bpm, int numer, int denom, double bar_start,
               int cycle, double c0, double c1, int frames, int16_t (*sig)(int)) {
    int k = 0;
    int guard = (int)(cap_length_frames(16, numer, denom, bpm) / frames) + 8000;
    if (guard < 100) guard = 100;
    if (guard > 400000) guard = 400000;
    for (int n = 0; n < guard; n++) {
        int st = cap_code(c);
        if (st == CAP_SAVED || st == CAP_ERROR || st == CAP_CANCELLED) break;
        if (st == CAP_RECORDING && !cap_arm_on(c)) break;
        feed(c, ppq, bpm, numer, denom, bar_start, 1, cycle, c0, c1, frames, k, sig);
        k += frames;
        double next = step_ppq(ppq, bpm, frames);
        if (cycle && c1 > c0 && next >= c1) next = c0 + (next - c1);
        else if (!cycle && numer == 4 && denom == 4 && next >= 4.0 && ppq < 4.0 && bpm == 120.0 && c1 == -4.0)
            next -= 4.0;
        ppq = next;
    }
    return cap_wait(c, 4000);
}

static int read_wav(const char *path, int16_t **lr, int *frames) {
    FILE *f = fopen(path, "rb");
    uint8_t hdr[44];
    uint32_t data_bytes;
    if (!f) return -1;
    if (fread(hdr, 1, 44, f) != 44) { fclose(f); return -1; }
    if (memcmp(hdr, "RIFF", 4) || memcmp(hdr + 8, "WAVE", 4) || memcmp(hdr + 36, "data", 4)) {
        fclose(f);
        return -1;
    }
    if (hdr[20] != 1 || hdr[22] != 2 || hdr[34] != 24) { fclose(f); return -1; }
    if (hdr[24] != (44100 & 255) || hdr[25] != ((44100 >> 8) & 255)) { fclose(f); return -1; }
    data_bytes = (uint32_t)hdr[40] | ((uint32_t)hdr[41] << 8) | ((uint32_t)hdr[42] << 16) | ((uint32_t)hdr[43] << 24);
    if (data_bytes % 6u) { fclose(f); return -1; }
    *frames = (int)(data_bytes / 6u);
    *lr = malloc((size_t)(*frames) * 2u * sizeof(int16_t));
    if (!*lr) { fclose(f); return -1; }
    for (int i = 0; i < *frames * 2; i++) {
        uint8_t b[3];
        int32_t s;
        if (fread(b, 1, 3, f) != 3) { free(*lr); fclose(f); return -1; }
        s = (int32_t)b[0] | ((int32_t)b[1] << 8) | ((int32_t)b[2] << 16);
        if (b[2] & 0x80) s |= ~0xFFFFFF;
        (*lr)[i] = (int16_t)(s >> 8);
    }
    fclose(f);
    return 0;
}

static cap_t *fresh(const char *dir, int bars_index, int latency) {
    cap_t *c = cap_create(NULL);
    cap_set_cb_socket(c, NULL);
    cap_set_require_cb(c, 0);
    cap_set_override(c, dir);
    cap_set_tag(c, "DN2");
    cap_set_len_index(c, bars_index);
    cap_set_latency(c, latency);
    return c;
}

typedef struct {
    int srv_fd;
    volatile int stop;
    int polls_served;
} fake_cb_srv_t;

static void *fake_cb_srv_main(void *arg) {
    fake_cb_srv_t *s = arg;
    while (!s->stop) {
        struct pollfd pfd = { s->srv_fd, POLLIN, 0 };
        if (poll(&pfd, 1, 50) <= 0) continue;
        int cfd = accept(s->srv_fd, NULL, NULL);
        if (cfd < 0) continue;
        char buf[256];
        while (!s->stop) {
            struct pollfd cpfd = { cfd, POLLIN, 0 };
            if (poll(&cpfd, 1, 50) <= 0) continue;
            ssize_t n = recv(cfd, buf, sizeof buf - 1, 0);
            if (n <= 0) break;
            buf[n] = '\0';
            if (strstr(buf, "POS")) {
                struct timespec ts;
                clock_gettime(CLOCK_MONOTONIC, &ts);
                uint64_t us = (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000L);
                char resp[512];
                int len = snprintf(resp, sizeof resp,
                    "TRANSPORT playing=1 rec=0 bpm=120.00 ts_num=4 ts_den=4 seq_tick=%d seq_len=7680 ts_us=%llu epoch=1\n"
                    "CLIP col=0 row=0 state=4 tick=0 len=7680 loop_len=0\n"
                    "END count=1\n",
                    (s->polls_served * 12) % 7680, (unsigned long long)us);
                if (send(cfd, resp, (size_t)len, 0) <= 0) break;
                s->polls_served++;
            }
        }
        close(cfd);
    }
    return NULL;
}

static int sample_of(double ppq, double target, double bpm) {
    return (int)llround((target - ppq) * 60.0 * 44100.0 / bpm);
}

int main(void) {
    char dir[] = "/tmp/tributary-capture-XXXXXX";
    char status[128], path[1024];
    if (!mkdtemp(dir)) { perror("mkdtemp"); return 2; }

    check(CAP_LATENCY_SAMPLES == 470, "the monitoring spare is 470 MPC samples");
    check(cap_length_frames(4, 4, 4, 120.0) == 352800, "4 bars at 120 is 352800 samples");
    check(cap_length_frames(1, 4, 4, 120.0) == 88200, "1 bar at 120 is 88200 samples");
    check(cap_length_frames(2, 3, 4, 120.0) == 132300, "2 bars of 3/4 at 120 is 132300 samples");
    check(cap_length_frames(128, 4, 4, 60.0) <= CAP_MAX_FRAMES, "128 bars at 60 fits under the cap");
    check(cap_length_frames(128, 4, 4, 50.0) > CAP_MAX_FRAMES, "128 bars at 50 is over the cap");

    {
        static const int want[CAP_BAR_COUNT] = { 1, 2, 3, 4, 5, 6, 7, 8, 16, 32, 64, 128 };
        cap_t *c = cap_create(NULL);
        int order_ok = 1;
        check(cap_bars(c) == 4 && cap_len_index(c) == 3, "bars defaults to 4 (index 3)");
        for (int i = 0; i < CAP_BAR_COUNT; i++) {
            int got_idx = cap_set_len_index(c, i);
            double norm = cap_len_index_to_norm(i);
            char num_s[16];
            snprintf(num_s, sizeof num_s, "%d", want[i]);
            if (got_idx != i || cap_bars(c) != want[i] || cap_bars_for_index(i) != want[i]
                || strcmp(cap_len_label(i), num_s) != 0
                || cap_norm_to_len_index(norm) != i)
                order_ok = 0;
            /* Float values near step edges (MPC sends floats that aren't exact multiples of 1/11). */
            if (cap_norm_to_len_index(norm - 0.04) != i && i > 0) order_ok = 0;
            if (cap_norm_to_len_index(norm + 0.04) != i && i < CAP_BAR_COUNT - 1) order_ok = 0;
            if (cap_norm_to_len_index(norm - 1e-4) != i) order_ok = 0;
            if (cap_norm_to_len_index(norm + 1e-4) != i) order_ok = 0;
            if (i > 0 && cap_norm_to_len_index(norm - (0.5 / (double)(CAP_BAR_COUNT - 1)) - 1e-4) != i - 1)
                order_ok = 0;
            if (i < CAP_BAR_COUNT - 1 && cap_norm_to_len_index(norm + (0.5 / (double)(CAP_BAR_COUNT - 1)) + 1e-4) != i + 1)
                order_ok = 0;
        }
        check(order_ok, "bars steps through 1,2,3,4,5,6,7,8,16,32,64,128 with exact labels and edge rounding");
        /* Recording at Bars=6 (index 5) must record exactly 6 bars, not 7. */
        {
            cap_t *c6 = fresh(dir, 5, 0);
            int16_t *lr = NULL;
            int n = 0;
            cap_arm(c6);
            int st = run(c6, 0.0, 240.0, 4, 4, -1, 0, 0, 0, 128, tone);
            int want_n = (int)cap_length_frames(6, 4, 4, 240.0);
            check(st == CAP_SAVED && strstr(cap_last_file(c6), "_6bars_") != NULL
                  && read_wav(cap_last_file(c6), &lr, &n) == 0 && n == want_n,
                  "Bars=6 (index 5) records and names exactly 6 bars");
            free(lr);
            cap_destroy(c6);
        }
        check(cap_set_len_index(c, -1) == 0 && cap_bars(c) == 1, "negative bars index clamps to 1");
        check(cap_set_len_index(c, 99) == CAP_BAR_COUNT - 1 && cap_bars(c) == 128,
              "high bars index clamps to 128");
        check(cap_set_bars(c, 32) == 32 && cap_len_index(c) == 9, "cap_set_bars sets valid values");
        check(cap_set_bars(c, 9) == 32 && cap_bars(c) == 32, "cap_set_bars ignores invalid values");
        check(cap_bars_for_index(cap_legacy_len_index(0)) == 1
              && cap_bars_for_index(cap_legacy_len_index(1)) == 2
              && cap_bars_for_index(cap_legacy_len_index(2)) == 4
              && cap_bars_for_index(cap_legacy_len_index(3)) == 8
              && cap_bars_for_index(cap_legacy_len_index(4)) == 16,
              "old 5-entry bars indices map to the same bar counts");
        check(cap_bars_for_index(cap_legacy_replayed_index(0)) == 1
              && cap_bars_for_index(cap_legacy_replayed_index(3)) == 4
              && cap_bars_for_index(cap_legacy_replayed_index(6)) == 4
              && cap_bars_for_index(cap_legacy_replayed_index(8)) == 8
              && cap_bars_for_index(cap_legacy_replayed_index(11)) == 16,
              "old host-replayed normalized bars indices map sensibly");
        cap_destroy(c);
    }

    {
        cap_t *c = cap_create("/media/EOS_DIGITAL/VST2 Plugins/johnny - VST - Tributary");
        cap_path(c, path, sizeof path);
        check(!strcmp(path, "/media/EOS_DIGITAL/Tributary Captures"),
              "default folder is Tributary Captures on the plugin drive");
        cap_destroy(c);
        c = cap_create("/media/SOMECARD/synths/johnny - VST - Tributary/tributary.so");
        cap_path(c, path, sizeof path);
        check(!strcmp(path, "/media/SOMECARD/Tributary Captures"),
              "a card with any name still gets Tributary Captures at its root");
        cap_set_dest(c, 1);
        cap_path(c, path, sizeof path);
        if (access("/storage", F_OK) == 0)
            check(!strcmp(path, "/storage/Tributary Captures"), "internal folder is on /storage");
        else
            check(!strcmp(path, "not plugged in"), "internal folder says so when /storage is absent");
        cap_destroy(c);
    }

    {
        cap_t *c = cap_create(NULL);
        cap_path(c, path, sizeof path);
        if (access("/media/EOS_DIGITAL", F_OK) == 0)
            check(!strcmp(path, "/media/EOS_DIGITAL/Tributary Captures"),
                  "no plugin path still uses the SD card");
        else
            check(!strcmp(path, "not plugged in"),
                  "no plugin path and no SD says not plugged in");
        cap_destroy(c);
    }

    {
        cap_t *c = fresh(dir, 2, 0);
        check(cap_arm(c) == 1, "arm waits for a bar");
        cap_status(c, status, sizeof status);
        check(!strcmp(status, "Armed"), "status says Armed");
        feed(c, 1.0, 120.0, 4, 4, -1, 0, 0, 0, 0, 128, 0, tone);
        cap_status(c, status, sizeof status);
        check(!strcmp(status, "Armed"), "stop while armed stays armed");
        feed(c, 3.0, 100.0, 4, 4, -1, 1, 0, 0, 0, 128, 0, tone);
        cap_status(c, status, sizeof status);
        check(!strcmp(status, "Armed"), "a jump before the bar does not throw the take away");
        cap_cancel(c);
        cap_status(c, status, sizeof status);
        check(!strcmp(status, "Cancelled"), "cancel drops an armed take");
        cap_destroy(c);
    }

    {
        int blocks[] = { 32, 128, 256 };
        for (int bi = 0; bi < 3; bi++) {
            int frames = blocks[bi];
            cap_t *c = fresh(dir, 0, 0);
            char what[80];
            int16_t *lr = NULL;
            int n = 0;
            cap_arm(c);
            /* 1-bar loop wrapping at 4.0 -> 0.0 (c1 == -4.0 triggers bar wrap in run()). */
            int st = run(c, 3.5, 120.0, 4, 4, -1, 0, 0, -4.0, frames, tone);
            cap_status(c, status, sizeof status);
            snprintf(what, sizeof what, "wrap start saves at block %d", frames);
            check(st == CAP_SAVED, what);
            if (st == CAP_SAVED && read_wav(cap_last_file(c), &lr, &n) == 0) {
                int len = (int)cap_length_frames(1, 4, 4, 120.0);
                snprintf(what, sizeof what, "one bar is %d samples at block %d", len, frames);
                check(n == len && lr[2] == tone((int)(lr[0] == tone(0) ? 1 : (sample_of(3.5, 4.0, 120.0) / frames + 1) * frames + 1)), what);
                free(lr);
            } else if (st != CAP_SAVED) {
                printf("    status: %s\n", status);
            }
            cap_destroy(c);
        }
    }

    {
        int start = 10;
        cap_t *c = fresh(dir, 0, 10);
        int16_t *lr = NULL;
        int n = 0;
        cap_arm(c);
        int st = run(c, 0.0, 120.0, 4, 4, -1, 0, 0, 0, 128, tone);
        check(st == CAP_SAVED, "a take with a 10 sample wait saves");
        if (st == CAP_SAVED && read_wav(cap_last_file(c), &lr, &n) == 0) {
            check(lr[0] == tone(start) && lr[0] != tone(start - 10),
                  "the file starts after the latency, on the audio that belongs to the bar");
            free(lr);
        }
        cap_destroy(c);
    }

    {
        int start = CAP_LATENCY_SAMPLES;
        cap_t *c = fresh(dir, 3, CAP_LATENCY_SAMPLES);
        int16_t *lr = NULL;
        int n = 0;
        char first[1024];
        struct stat st1, st2;
        cap_arm(c);
        int st = run(c, 0.0, 120.0, 4, 4, -1, 0, 0, 0, 128, tone);
        cap_status(c, status, sizeof status);
        snprintf(first, sizeof first, "%s", cap_last_file(c));
        check(st == CAP_SAVED && strstr(first, "DN2_120bpm_4bars_") && strstr(first, ".wav"),
              "the file is named with the machine, tempo, bars, and time");
        if (st == CAP_SAVED && read_wav(first, &lr, &n) == 0) {
            check(n == 352800 && lr[0] == tone(start) && lr[1] == (int16_t)(-tone(start) / 2),
                  "4 bars is exactly 352800 stereo samples, shifted by the real spare");
            free(lr);
        } else {
            printf("    status: %s\n", status);
        }
        stat(first, &st1);
        cap_arm(c);
        st = run(c, 0.0, 120.0, 4, 4, -1, 0, 0, 0, 128, tone);
        stat(first, &st2);
        check(st == CAP_SAVED && strcmp(first, cap_last_file(c)) != 0 && st1.st_size == st2.st_size,
              "a second take does not overwrite the first file");
        cap_destroy(c);
    }

    {
        g_sine_period = 352800;
        g_sine_start = 0;
        cap_t *c = fresh(dir, 3, 0);
        int16_t *lr = NULL;
        int n = 0;
        cap_arm(c);
        int st = run(c, 0.0, 120.0, 4, 4, -1, 0, 0, 0, 128, sine_at);
        check(st == CAP_SAVED, "a periodic take saves");
        if (st == CAP_SAVED && read_wav(cap_last_file(c), &lr, &n) == 0 && n == g_sine_period) {
            int seam = (int)lr[0] - (int)lr[(n - 1) * 2];
            int natural = (int)sine_at(g_sine_start + n) - (int)sine_at(g_sine_start + n - 1);
            check(lr[0] == sine_at(g_sine_start) && lr[(n - 1) * 2] == sine_at(g_sine_start + n - 1)
                  && sine_at(g_sine_start + n) == sine_at(g_sine_start) && seam == natural,
                  "played back to back, the join is the next sample of the same wave");
            free(lr);
        } else {
            cap_status(c, status, sizeof status);
            printf("    status: %s frames %d\n", status, n);
        }
        cap_destroy(c);
    }

    {
        cap_t *c = fresh(dir, 1, 0);
        cap_arm(c);
        int st = run(c, 0.0, 120.0, 3, 4, -1, 0, 0, 0, 64, tone);
        int16_t *lr = NULL;
        int n = 0;
        check(st == CAP_SAVED, "a 3/4 take saves when the meter is passed in");
        if (st == CAP_SAVED && read_wav(cap_last_file(c), &lr, &n) == 0) {
            check(n == 132300 && lr[0] == tone(0), "2 bars of 3/4 are 132300 samples");
            free(lr);
        }
        cap_destroy(c);
    }

    {
        cap_t *c = fresh(dir, 11, 0);
        cap_set_rate(c, 48000);
        cap_arm(c);
        feed(c, 0.0, 60.0, 4, 4, -1, 1, 0, 0, 0, 128, 0, tone);
        cap_status(c, status, sizeof status);
        check(!strcmp(status, "Recording 1/128"), "128 bars at 60 (48 kHz) is accepted");
        cap_cancel(c);
        cap_destroy(c);
        c = fresh(dir, 11, 0);
        cap_set_rate(c, 48000);
        cap_arm(c);
        feed(c, 0.0, 59.0, 4, 4, -1, 1, 0, 0, 0, 128, 0, tone);
        cap_status(c, status, sizeof status);
        check(!strcmp(status, "Error: too long") && cap_last_file(c)[0] == '\0',
              "slower than 60 BPM at 128 bars (48 kHz) is refused");
        cap_destroy(c);
    }

    {
        cap_t *c = fresh(dir, 0, 0);
        FILE *f;
        uint8_t hdr[44];
        cap_set_rate(c, 48000);
        cap_arm(c);
        int st = run(c, 0.0, 120.0, 4, 4, -1, 0, 0, 0, 128, tone);
        f = fopen(cap_last_file(c), "rb");
        check(st == CAP_SAVED && f && fread(hdr, 1, 44, f) == 44
              && hdr[24] == (48000 & 255) && hdr[25] == ((48000 >> 8) & 255)
              && ((uint32_t)hdr[40] | ((uint32_t)hdr[41] << 8) | ((uint32_t)hdr[42] << 16)) / 6u == 96000u,
              "a 48 kHz take is one bar of the Digitone rate, 96000 samples");
        if (f) fclose(f);
        cap_destroy(c);
    }

    {
        cap_t *c = fresh(dir, 0, 0);
        double ppq = 0;
        cap_arm(c);
        for (int i = 0; i < 30; i++) {
            feed(c, ppq, 120.0, 4, 4, -1, 1, 0, 0, 0, 128, i * 128, tone);
            ppq = step_ppq(ppq, 120.0, 128);
        }
        feed(c, ppq, 140.0, 4, 4, -1, 1, 0, 0, 0, 128, 30 * 128, tone);
        cap_status(c, status, sizeof status);
        check(!strcmp(status, "Error: tempo changed") && cap_last_file(c)[0] == '\0',
              "a tempo change throws the take away");
        cap_destroy(c);
    }

    {
        cap_t *c = fresh(dir, 0, 0);
        cap_arm(c);
        feed(c, 0.0, 120.0, 4, 4, -1, 1, 0, 0, 0, 128, 0, tone);
        feed(c, step_ppq(0.0, 120.0, 128), 120.0, 4, 4, -1, 0, 0, 0, 0, 128, 128, tone);
        cap_status(c, status, sizeof status);
        check(!strcmp(status, "Error: transport stopped"), "stop during a take throws it away");
        cap_destroy(c);
    }

    {
        cap_t *c = fresh(dir, 0, 0);
        cap_arm(c);
        feed(c, 0.0, 120.0, 4, 4, -1, 1, 0, 0, 0, 128, 0, tone);
        feed(c, 2.0, 120.0, 4, 4, -1, 1, 0, 0, 0, 128, 128, tone);
        cap_status(c, status, sizeof status);
        check(!strcmp(status, "Error: transport moved"), "a jump in the middle of a bar throws the take away");
        cap_destroy(c);
        c = fresh(dir, 0, 0);
        cap_arm(c);
        {
            double ppq = 0;
            int k = 0;
            int st = CAP_IDLE;
            for (int n = 0; n < 2000; n++) {
                st = cap_code(c);
                if (st == CAP_SAVED || st == CAP_ERROR || st == CAP_CANCELLED) break;
                double shown = ppq + (n ? 0.0009 : 0);
                feed(c, shown, 120.0, 4, 4, -1, 1, 0, 0, 0, 128, k, tone);
                k += 128;
                ppq = step_ppq(ppq, 120.0, 128);
            }
            check(cap_wait(c, 4000) == CAP_SAVED, "the MPC's small position wobble does not throw the take away");
        }
        cap_destroy(c);
    }

    {
        cap_t *c = fresh(dir, 1, 0);
        int16_t *lr = NULL;
        int n = 0;
        cap_arm(c);
        int st = run(c, 0.0, 120.0, 4, 4, -1, 1, 0.0, 4.0, 128, tone);
        cap_status(c, status, sizeof status);
        check(st == CAP_SAVED, "a loop that jumps back to the loop start keeps recording");
        if (st == CAP_SAVED && read_wav(cap_last_file(c), &lr, &n) == 0) {
            int bar = 88200;
            check(n == bar * 2 && lr[0] == tone(0) && lr[bar * 2] == tone(bar)
                  && lr[(n - 1) * 2] == tone(n - 1),
                  "across the loop point the samples stay in order");
            free(lr);
        } else {
            printf("    status: %s\n", status);
        }
        cap_destroy(c);
    }

    {
        cap_t *c = fresh(dir, 1, 0);
        int16_t *lr = NULL;
        int n = 0;
        cap_arm(c);
        /* c1 == -4 asks the driver to wrap every bar without telling the plugin. */
        int st = run(c, 0.0, 120.0, 4, 4, -1, 0, 0, -4.0, 128, tone);
        cap_status(c, status, sizeof status);
        check(st == CAP_SAVED, "a bar-to-bar jump with no loop points still keeps the take");
        if (st == CAP_SAVED && read_wav(cap_last_file(c), &lr, &n) == 0) {
            check(n == 176400 && lr[88200 * 2] == tone(88200),
                  "the second bar continues the same waveform");
            free(lr);
        } else {
            printf("    status: %s\n", status);
        }
        cap_destroy(c);
    }

    {
        cap_t *c = fresh(dir, 0, 0);
        cap_arm(c);
        /* Start at 0.0 in an 8-beat cycle, advance to 4.0, then jump 4.0 -> 0.0 (not the loop end 8.0). */
        double ppq = 0.0;
        for (int step = 0; step < 6; step++, ppq += 0.75)
            feed(c, ppq, 120.0, 4, 4, -1, 1, 1, 0.0, 8.0, 128, step * 128, tone);
        feed(c, 0.0, 120.0, 4, 4, 0.0, 1, 1, 0.0, 8.0, 128, 6 * 128, tone);
        cap_status(c, status, sizeof status);
        check(!strcmp(status, "Error: transport moved"),
              "a jump to another bar is thrown away when it is not the loop");
        cap_destroy(c);
    }

    {
        /* Real MPC jitter on a straddling wrap: at 126 BPM and 128 frames,
         * one block is 0.006095 beats; +0.0003 beat jitter puts the wrapped
         * block at 0.006385, past the old (128+2) sample tolerance. */
        cap_t *c = fresh(dir, 0, 0);
        cap_arm(c);
        feed(c, 15.999990, 126.0, 4, 4, -1, 1, 0, 0, 0, 128, 0, tone);
        feed(c, 0.006385, 126.0, 4, 4, -1, 1, 0, 0, 0, 128, 128, tone);
        cap_status(c, status, sizeof status);
        check(cap_code(c) == CAP_RECORDING,
              "a jittered straddling wrap without loop points keeps recording");
        cap_cancel(c);
        cap_destroy(c);

        c = fresh(dir, 0, 0);
        cap_arm(c);
        feed(c, 15.999990, 126.0, 4, 4, -1, 1, 1, 0.0, 16.0, 128, 0, tone);
        feed(c, 0.006385, 126.0, 4, 4, -1, 1, 1, 0.0, 16.0, 128, 128, tone);
        check(cap_code(c) == CAP_RECORDING,
              "a jittered straddling wrap with loop points keeps recording");
        cap_cancel(c);
        cap_destroy(c);

        /* A backward jump landing mid-bar (13.5 -> 6.2) must still abort. */
        c = fresh(dir, 0, 0);
        cap_arm(c);
        {
            double ppq = 0.0;
            for (int step = 0; step < 19; step++, ppq += 0.75)
                feed(c, ppq, 120.0, 4, 4, -1, 1, 0, 0, 0, 256, step * 256, tone);
            feed(c, 6.2, 120.0, 4, 4, -1, 1, 0, 0, 0, 256, 19 * 256, tone);
        }
        cap_status(c, status, sizeof status);
        check(!strcmp(status, "Error: transport moved"),
              "a backward jump landing mid-bar (13.5 -> 6.2) still aborts");
        cap_wait(c, 4000);
        {
            char dbg_path[1024];
            snprintf(dbg_path, sizeof dbg_path, "%s/capture-debug.txt", dir);
#ifdef TRIB_CAPTURE_DEBUG
            char dbg_buf[16384];
            size_t got = 0;
            FILE *f = fopen(dbg_path, "rb");
            if (f) {
                if (fseek(f, 0, SEEK_END) == 0) {
                    long sz = ftell(f);
                    if (sz > (long)(sizeof dbg_buf - 1))
                        fseek(f, sz - (long)(sizeof dbg_buf - 1), SEEK_SET);
                    else
                        fseek(f, 0, SEEK_SET);
                }
                got = fread(dbg_buf, 1, sizeof dbg_buf - 1, f);
                dbg_buf[got] = '\0';
                fclose(f);
            }
            check(f != NULL && strstr(dbg_buf, "CAP_ERR_MOVE") && strstr(dbg_buf, "6.200000")
                  && strstr(dbg_buf, "TAKE_START") && strstr(dbg_buf, "measured_delay_frames="),
                  "transport moved and takes append to capture-debug.txt when TRIB_CAPTURE_DEBUG is enabled");
#else
            check(access(dbg_path, F_OK) != 0,
                  "release build does not write capture-debug.txt");
#endif
        }
        cap_destroy(c);

        /* A forward jump to another bar (0.0 -> 4.0) must still abort. */
        c = fresh(dir, 0, 0);
        cap_arm(c);
        feed(c, 0.0, 120.0, 4, 4, -1, 1, 0, 0, 0, 256, 0, tone);
        feed(c, 4.0, 120.0, 4, 4, -1, 1, 0, 0, 0, 256, 256, tone);
        cap_status(c, status, sizeof status);
        check(!strcmp(status, "Error: transport moved"),
              "a forward jump to another bar still aborts");
        cap_destroy(c);
    }

    {
        /* Exact MPC One early-wrap traces (cyc=0, 120 BPM, 256-frame blocks, 44.1 kHz):
         *  1) 1-bar loop wrapping at 2.595828 -> 0.000000 -> 0.004172 (~1.39 beats early)
         *  2) 7-bar loop wrapping at 27.122902 -> 0.000000 -> 0.005215 (~0.87 beats early)
         *  3) 2-bar loop wrapping at 7.132290 -> 0.000000 (~0.86 beats early)
         * Recorded at 1, 4, 7, and 8 bars with continuous audio and exact lengths. */
        int bar_indices[4] = { 0, 3, 6, 7 };
        int bar_counts[4]  = { 1, 4, 7, 8 };
        double wrap_at[3]     = { 2.595828, 27.122902, 7.132290 };
        double first_after[3] = { 0.004172, 0.005215, 0.011610 };
        const char *trace_name[3] = {
            "1-bar MPC trace (2.60 -> 0)",
            "7-bar MPC trace (27.12 -> 0)",
            "2-bar MPC trace (7.13 -> 0)"
        };

        for (int ti = 0; ti < 3; ti++) {
            for (int bi = 0; bi < 4; bi++) {
                cap_t *c = fresh(dir, bar_indices[bi], 0);
                double ppq = 0.0;
                int k = 0;
                int just_wrapped = 0;
                int st = CAP_IDLE;
                char what[128];
                cap_arm(c);
                for (int n = 0; n < 20000; n++) {
                    st = cap_code(c);
                    if (st == CAP_SAVED || st == CAP_ERROR || st == CAP_CANCELLED) break;
                    if (st == CAP_RECORDING && !cap_arm_on(c)) break;
                    feed(c, ppq, 120.0, 4, 4, -1, 1, 0, 0, 0, 256, k, tone);
                    k += 256;
                    if (just_wrapped) {
                        ppq = first_after[ti];
                        just_wrapped = 0;
                    } else if (ppq >= wrap_at[ti]) {
                        ppq = 0.0;
                        just_wrapped = 1;
                    } else {
                        ppq = step_ppq(ppq, 120.0, 256);
                        if (ppq > wrap_at[ti]) ppq = wrap_at[ti];
                    }
                    if ((n & 127) == 127) usleep(2000);
                }
                st = cap_wait(c, 4000);
                snprintf(what, sizeof what, "%s saves at %d bar%s",
                         trace_name[ti], bar_counts[bi], bar_counts[bi] == 1 ? "" : "s");
                check(st == CAP_SAVED, what);
                if (st == CAP_SAVED) {
                    int16_t *lr = NULL;
                    int n = 0;
                    int want = (int)cap_length_frames(bar_counts[bi], 4, 4, 120.0);
                    snprintf(what, sizeof what, "%s at %d bar%s is continuous and exact (%d frames)",
                             trace_name[ti], bar_counts[bi], bar_counts[bi] == 1 ? "" : "s", want);
                    check(read_wav(cap_last_file(c), &lr, &n) == 0 && n == want
                          && lr[0] == tone(0) && lr[(n - 1) * 2] == tone(n - 1), what);
                    free(lr);
                }
                cap_destroy(c);
            }
        }
    }

    {
        /* Arming just before an early wrap (2.584354 -> 2.595828 -> 0.0 -> 0.004172)
         * starts cleanly on the 0.0 block with zero lost or duplicated samples. */
        cap_t *c = fresh(dir, 0, 0);
        int16_t *lr = NULL;
        int n = 0;
        int k = 0;
        int st = CAP_IDLE;
        cap_arm(c);
        feed(c, 2.584354, 120.0, 4, 4, -1, 1, 0, 0, 0, 256, k, tone); k += 256;
        feed(c, 2.595828, 120.0, 4, 4, -1, 1, 0, 0, 0, 256, k, tone); k += 256;
        check(cap_code(c) == CAP_ARMED, "still armed right before an early wrap");
        int take_start = k;
        feed(c, 0.000000, 120.0, 4, 4, -1, 1, 0, 0, 0, 256, k, tone); k += 256;
        check(cap_code(c) == CAP_RECORDING, "early wrap to 0.0 starts the armed take cleanly");
        double ppq = 0.004172;
        for (int b = 0; b < 5000; b++) {
            st = cap_code(c);
            if (st == CAP_SAVED || st == CAP_ERROR || st == CAP_CANCELLED) break;
            if (st == CAP_RECORDING && !cap_arm_on(c)) break;
            feed(c, ppq, 120.0, 4, 4, -1, 1, 0, 0, 0, 256, k, tone);
            k += 256;
            ppq = step_ppq(ppq, 120.0, 256);
            if (ppq >= 2.595828) ppq = 0.0;
        }
        st = cap_wait(c, 4000);
        int want = (int)cap_length_frames(1, 4, 4, 120.0);
        check(st == CAP_SAVED && read_wav(cap_last_file(c), &lr, &n) == 0 && n == want
              && lr[0] == tone(take_start) && lr[(n - 1) * 2] == tone(take_start + n - 1),
              "arming before an early wrap records exact continuous samples from 0.0");
        free(lr);
        cap_destroy(c);
    }

    {
        /* Randomised early-wrap test: wrap departures anywhere from 0.1 to 3.9
         * beats early in both a 1-bar (4-beat) and 4-bar (16-beat) loop. */
        uint32_t rng = 0x12345678u;
        double loop_lens[2] = { 4.0, 16.0 };
        int ok = 1;
        for (int li = 0; li < 2; li++) {
            double loop_len = loop_lens[li];
            for (int trial = 0; trial < 12; trial++) {
                rng = rng * 1664525u + 1013904223u;
                double early = 0.1 + 3.8 * ((double)(rng >> 8) / (double)0x1000000u);
                double wrap_pos = loop_len - early;
                cap_t *c = fresh(dir, 3, 0); /* 4-bar take */
                double ppq = 0.0;
                int k = 0;
                int st = CAP_IDLE;
                int16_t *lr = NULL;
                int n = 0;
                int want = (int)cap_length_frames(4, 4, 4, 120.0);
                cap_arm(c);
                for (int step = 0; step < 10000; step++) {
                    st = cap_code(c);
                    if (st == CAP_SAVED || st == CAP_ERROR || st == CAP_CANCELLED) break;
                    if (st == CAP_RECORDING && !cap_arm_on(c)) break;
                    feed(c, ppq, 120.0, 4, 4, -1, 1, 0, 0, 0, 256, k, tone);
                    k += 256;
                    ppq = step_ppq(ppq, 120.0, 256);
                    if (ppq >= wrap_pos) ppq = 0.0;
                }
                st = cap_wait(c, 4000);
                if (st != CAP_SAVED || read_wav(cap_last_file(c), &lr, &n) != 0
                    || n != want || lr[0] != tone(0) || lr[(n - 1) * 2] != tone(n - 1)) {
                    ok = 0;
                }
                free(lr);
                cap_destroy(c);
            }
        }
        check(ok, "random early wraps (0.1..3.9 beats early) in 1-bar and 4-bar loops never error");
    }

    {
        /* MIDI-start silence reproduction: armed while stopped in a 2-bar looping
         * sequence, then play starts at ppq 0.0 with 1.457 s (64,254 frames at 44.1k)
         * of exact digital zeros before Digitone audio begins. Capture must skip
         * the silent 0.0, wait for non-zero audio, and start on the next wrap to 0.0
         * with zero leading zeros. */
        cap_t *c = fresh(dir, 0, 0);
        int16_t zeros[512];
        int16_t *lr = NULL;
        int n = 0;
        int k = 0;
        int st = CAP_IDLE;
        int wrap_sample = -1;
        memset(zeros, 0, sizeof zeros);
        /* Transport stopped before arming. */
        feed(c, 0.0, 120.0, 4, 4, -1, 0, 0, 0, 0, 256, 0, tone);
        cap_arm(c);
        double ppq = 0.0;
        const int silent_frames = 64254; /* 1.457 s at 44.1 kHz */
        for (int b = 0; b < 5000; b++) {
            st = cap_code(c);
            if (st == CAP_SAVED || st == CAP_ERROR || st == CAP_CANCELLED) break;
            if (st == CAP_RECORDING && !cap_arm_on(c)) break;
            if (ppq == 0.0 && k > silent_frames && wrap_sample < 0) wrap_sample = k;
            cap_time_t t;
            memset(&t, 0, sizeof t);
            t.ppq = ppq; t.bpm = 120.0; t.numer = 4; t.denom = 4;
            t.bar_start = -1.0; t.playing = 1; t.frames = 256;
            cap_transport(c, &t);
            if (k + 256 <= silent_frames) {
                cap_audio(c, zeros, 256);
            } else {
                int16_t buf[512];
                for (int i = 0; i < 256; i++) {
                    int16_t s = (k + i < silent_frames) ? 0 : tone(k + i);
                    buf[i * 2] = s;
                    buf[i * 2 + 1] = (int16_t)(-s / 2);
                }
                cap_audio(c, buf, 256);
            }
            k += 256;
            ppq = step_ppq(ppq, 120.0, 256);
            if (ppq >= 7.132290) ppq = 0.0;
        }
        st = cap_wait(c, 4000);
        int want = (int)cap_length_frames(1, 4, 4, 120.0);
        check(st == CAP_SAVED && wrap_sample > silent_frames
              && read_wav(cap_last_file(c), &lr, &n) == 0 && n == want
              && lr[0] == tone(wrap_sample) && lr[0] != 0,
              "armed while stopped waits past 1.457 s MIDI-start silence and starts on the next wrap");
        free(lr);
        cap_destroy(c);
    }

    {
        /* Armed mid-loop in a 2-bar loop at 120 BPM whose host ppq wraps early by
         * 0.856, 0.866, and 1.39 beats: never starts on computed bar line 4.0,
         * waits for the real wrap to 0.0, and lands the step-1 click within 1 ms
         * of frame 0 (after Sync + buffer offsets) from every mid-loop arm point. */
        double early_beats[3] = { 0.856, 0.866, 1.39 };
        double arm_points[4]  = { 1.2, 3.9, 5.5, 6.4 };
        int all_ok = 1;
        for (int ei = 0; ei < 3; ei++) {
            double wrap_pos = 8.0 - early_beats[ei];
            for (int ai = 0; ai < 4; ai++) {
                cap_t *c = fresh(dir, 1, 0); /* 2 bars */
                int16_t *lr = NULL;
                int n = 0;
                int sync_ms = 40;
                int buf_ms = 25;
                uint32_t ring_fill = (uint32_t)cap_sync_frames(buf_ms, CAP_SR);
                int total_delay = cap_sync_frames(sync_ms + buf_ms, CAP_SR);
                double ppq = arm_points[ai];
                int k = 0, armed = 0, wrap_k = -1, st = CAP_IDLE;
                cap_set_sync_ms(c, sync_ms);
                for (int b = 0; b < 6000; b++) {
                    st = cap_code(c);
                    if (st == CAP_SAVED || st == CAP_ERROR || st == CAP_CANCELLED) break;
                    if (st == CAP_RECORDING && !cap_arm_on(c)) break;
                    if (!armed && b == 20) { cap_arm(c); armed = 1; }
                    if (armed && ppq == 0.0 && wrap_k < 0) wrap_k = k;
                    /* Reference click sits at wrap_k + total_delay (real step 1 after Sync+buffer). */
                    int16_t buf[512];
                    for (int i = 0; i < 256; i++) {
                        int16_t s = (wrap_k >= 0 && k + i >= wrap_k + total_delay
                                     && k + i < wrap_k + total_delay + 4) ? 12000 : 10;
                        buf[i * 2] = s;
                        buf[i * 2 + 1] = (int16_t)(-s / 2);
                    }
                    cap_time_t t;
                    memset(&t, 0, sizeof t);
                    t.ppq = ppq; t.bpm = 120.0; t.numer = 4; t.denom = 4;
                    t.bar_start = -1.0; t.playing = 1; t.frames = 256;
                    cap_transport(c, &t);
                    /* Must NEVER start before the actual wrap to 0.0 (even when crossing ppq=4.0). */
                    if (armed && wrap_k < 0 && cap_code(c) == CAP_RECORDING) all_ok = 0;
                    cap_note_source(c, buf, 256, ring_fill);
                    int skip = 0, keep = 0;
                    cap_take_span(c, 256, &skip, &keep);
                    if (keep > 0) cap_write(c, buf + (size_t)skip * 2, keep);
                    k += 256;
                    ppq = step_ppq(ppq, 120.0, 256);
                    if (ppq >= wrap_pos) ppq = 0.0;
                }
                st = cap_wait(c, 4000);
                int want = (int)cap_length_frames(2, 4, 4, 120.0);
                int first_click = -1;
                if (st == CAP_SAVED && read_wav(cap_last_file(c), &lr, &n) == 0 && n == want) {
                    for (int i = 0; i < n && i < 400; i++)
                        if (lr[i * 2] >= 10000) { first_click = i; break; }
                }
                if (st != CAP_SAVED || n != want || first_click < 0 || first_click > 44)
                    all_ok = 0;
                free(lr);
                cap_destroy(c);
            }
        }
        check(all_ok,
              "mid-loop arm in 2-bar early-wrap loops (0.856/0.866/1.39 early) starts only at wrap with click 0 within 1 ms");
    }

    {
        /* Sync latency compensation: source clicks on every 16th delayed by
         * 110 ms, 0 ms, and 300 ms. Frame 0 must land on click 0 (within 1 block)
         * and the 16th click (step 15) must be complete in the take. */
        int sync_vals[3] = { 110, 0, 300 };
        for (int si = 0; si < 3; si++) {
            int ms = sync_vals[si];
            cap_t *c = fresh(dir, 0, 0);
            int16_t *lr = NULL;
            int n = 0;
            char what[128];
            g_click_delay = cap_sync_frames(ms, CAP_SR);
            check(cap_set_sync_ms(c, ms) == ms && cap_sync_ms(c) == ms,
                  "cap_set_sync_ms stores requested ms");
            cap_arm(c);
            int st = run(c, 0.0, 120.0, 4, 4, -1, 0, 0, 0, 256, click16_at);
            int want = (int)cap_length_frames(1, 4, 4, 120.0);
            int last16 = (int)llround(15.0 * 5512.5);
            snprintf(what, sizeof what,
                     "Sync %d ms aligns beat-1 click to frame 0 and keeps the last 16th complete", ms);
            check(st == CAP_SAVED && read_wav(cap_last_file(c), &lr, &n) == 0 && n == want
                  && lr[0] == 12000 && lr[last16 * 2] == 12000 && lr[(n - 1) * 2] == 10, what);
            free(lr);
            cap_destroy(c);
        }

        /* Early MPC One loop-wrap traces with 110 ms Sync offset applied. */
        double wrap_at[2] = { 2.595828, 27.122902 };
        double first_after[2] = { 0.004172, 0.005215 };
        for (int ti = 0; ti < 2; ti++) {
            cap_t *c = fresh(dir, 3, 0); /* 4 bars */
            int16_t *lr = NULL;
            int n = 0;
            int delay = cap_sync_frames(110, CAP_SR);
            double ppq = 0.0;
            int k = 0, just_wrapped = 0, st = CAP_IDLE;
            cap_set_sync_ms(c, 110);
            cap_arm(c);
            for (int b = 0; b < 10000; b++) {
                st = cap_code(c);
                if (st == CAP_SAVED || st == CAP_ERROR || st == CAP_CANCELLED) break;
                if (st == CAP_RECORDING && !cap_arm_on(c)) break;
                feed(c, ppq, 120.0, 4, 4, -1, 1, 0, 0, 0, 256, k, tone);
                k += 256;
                if (just_wrapped) { ppq = first_after[ti]; just_wrapped = 0; }
                else if (ppq >= wrap_at[ti]) { ppq = 0.0; just_wrapped = 1; }
                else { ppq = step_ppq(ppq, 120.0, 256); if (ppq > wrap_at[ti]) ppq = wrap_at[ti]; }
            }
            st = cap_wait(c, 4000);
            int want = (int)cap_length_frames(4, 4, 4, 120.0);
            check(st == CAP_SAVED && read_wav(cap_last_file(c), &lr, &n) == 0 && n == want
                  && lr[0] == tone(delay) && lr[(n - 1) * 2] == tone(delay + want - 1),
                  "early MPC wrap trace saves with exact 110 ms Sync offset");
            free(lr);
            cap_destroy(c);
        }

        /* Auto buffer-delay compensation: fixed Sync = 40 ms, variable USB ring
         * buffer delay per take (5 ms, 35 ms, 65 ms) with realistic +-28 frame
         * bundle jitter. Click 0 must land within 1 ms (<= 44 frames at 44.1k)
         * of frame 0 in every take. */
        int buf_ms_vals[3] = { 5, 35, 65 };
        for (int bi = 0; bi < 3; bi++) {
            int buf_ms = buf_ms_vals[bi];
            cap_t *c = fresh(dir, 0, 0); /* 1 bar */
            int16_t *lr = NULL;
            int n = 0;
            char what[128];
            cap_set_sync_ms(c, 40);
            /* Source clicks delayed by (buf_ms + 40 ms) relative to beat 4.0 bar start. */
            int warmup_blocks = 24;
            double ppq = 3.0;
            int k = 0;
            uint32_t base_ring = (uint32_t)cap_sync_frames(buf_ms, CAP_SR);
            /* Warm up the 16-block fill smoother with +-28 frame sawtooth jitter. */
            for (int w = 0; w < warmup_blocks; w++) {
                int16_t zbuf[512];
                memset(zbuf, 0, sizeof zbuf);
                cap_time_t t;
                memset(&t, 0, sizeof t);
                t.ppq = ppq; t.bpm = 120.0; t.numer = 4; t.denom = 4;
                t.bar_start = -1.0; t.playing = 1; t.frames = 256;
                cap_transport(c, &t);
                uint32_t jit = base_ring + (uint32_t)((w & 1) ? 20 : -20);
                cap_note_source(c, zbuf, 256, jit);
                k += 256;
                ppq = step_ppq(ppq, 120.0, 256);
            }
            int bar_sample = -1;
            cap_arm(c);
            int st = CAP_IDLE;
            for (int b = 0; b < 4000; b++) {
                st = cap_code(c);
                if (st == CAP_SAVED || st == CAP_ERROR || st == CAP_CANCELLED) break;
                if (st == CAP_RECORDING && !cap_arm_on(c)) break;
                if (ppq == 0.0 && bar_sample < 0) {
                    bar_sample = k;
                    g_click_delay = bar_sample + cap_sync_frames(buf_ms + 40, CAP_SR);
                }
                int16_t buf[512];
                for (int i = 0; i < 256; i++) {
                    int16_t s = bar_sample >= 0 ? click16_at(k + i) : 0;
                    buf[i * 2] = s;
                    buf[i * 2 + 1] = (int16_t)(-s / 2);
                }
                cap_time_t t;
                memset(&t, 0, sizeof t);
                t.ppq = ppq; t.bpm = 120.0; t.numer = 4; t.denom = 4;
                t.bar_start = -1.0; t.playing = 1; t.frames = 256;
                cap_transport(c, &t);
                uint32_t jit = base_ring + (uint32_t)((b & 1) ? 20 : -20);
                cap_note_source(c, buf, 256, jit);
                /* Write directly without resetting fill_hist to 0 (unlike cap_audio). */
                int skip = 0, keep = 0;
                cap_take_span(c, 256, &skip, &keep);
                if (keep > 0) cap_write(c, buf + (size_t)skip * 2, keep);
                k += 256;
                ppq = step_ppq(ppq, 120.0, 256);
                if (ppq >= 4.0) ppq = 0.0;
            }
            st = cap_wait(c, 4000);
            int want = (int)cap_length_frames(1, 4, 4, 120.0);
            int first_click = -1;
            if (st == CAP_SAVED && read_wav(cap_last_file(c), &lr, &n) == 0 && n == want) {
                for (int i = 0; i < n && i < 400; i++) {
                    if (lr[i * 2] >= 10000) { first_click = i; break; }
                }
            }
            snprintf(what, sizeof what,
                     "auto buffer-delay (%d ms ring + 40 ms Sync) lands click 0 within 1 ms (got frame %d)",
                     buf_ms, first_click);
            check(st == CAP_SAVED && n == want && first_click >= 0 && first_click <= 44, what);
            free(lr);
            cap_destroy(c);
        }
    }

    {
        /* Plain 4-bar (16-beat) looping sequence at 120 BPM, 256-frame blocks,
         * with realistic MPC One 960-PPQN tick quantization jitter, recorded at
         * 1, 4, and 8 bars. */
        int bar_indices[3] = { 0, 3, 7 }; /* 1, 4, 8 bars */
        int bar_counts[3]  = { 1, 4, 8 };
        for (int bi = 0; bi < 3; bi++) {
            cap_t *c = fresh(dir, bar_indices[bi], 0);
            double ppq = 0.0;
            int k = 0;
            int st = CAP_IDLE;
            char what[96];
            cap_arm(c);
            for (int n = 0; n < 20000; n++) {
                st = cap_code(c);
                if (st == CAP_SAVED || st == CAP_ERROR || st == CAP_CANCELLED) break;
                double shown = floor(ppq * 960.0 + 0.5) / 960.0;
                if (shown >= 16.0) shown -= 16.0;
                feed(c, shown, 120.0, 4, 4, -1, 1, 0, 0, 0, 256, k, tone);
                k += 256;
                ppq = step_ppq(ppq, 120.0, 256);
                if (ppq >= 16.0) ppq -= 16.0;
                /* Yield briefly on 8-bar takes so the streaming writer drains the ring. */
                if ((n & 127) == 127) usleep(2000);
            }
            st = cap_wait(c, 4000);
            snprintf(what, sizeof what, "4-bar loop with MPC One jitter saves at %d bar%s",
                     bar_counts[bi], bar_counts[bi] == 1 ? "" : "s");
            check(st == CAP_SAVED, what);
            if (st == CAP_SAVED) {
                int16_t *lr = NULL;
                int n = 0;
                int want = (int)cap_length_frames(bar_counts[bi], 4, 4, 120.0);
                snprintf(what, sizeof what, "4-bar loop at %d bar%s has exact length %d",
                         bar_counts[bi], bar_counts[bi] == 1 ? "" : "s", want);
                check(read_wav(cap_last_file(c), &lr, &n) == 0 && n == want, what);
                free(lr);
            }
            cap_destroy(c);
        }
    }

    {
        cap_t *c = fresh(dir, 0, 0);
        cap_set_auto(c, 1);
        cap_arm(c);
        int st = run(c, 0.0, 120.0, 4, 4, -1, 0, 0, 0, 256, tone);
        check(st == CAP_SAVED, "auto re-arm still saves the take");
        for (int i = 0; i < 5 && cap_code(c) != CAP_ARMED; i++)
            feed(c, 0.5, 120.0, 4, 4, -1, 1, 0, 0, 0, 128, 0, tone);
        cap_status(c, status, sizeof status);
        check(!strcmp(status, "Armed"), "auto re-arm waits for the next bar");
        cap_cancel(c);
        cap_destroy(c);
    }

    {
        cap_t *c = fresh("/tmp/tributary-missing-parent/nope", 0, 0);
        cap_arm(c);
        int st = run(c, 0.0, 120.0, 4, 4, -1, 0, 0, 0, 256, tone);
        cap_status(c, status, sizeof status);
        check(st == CAP_ERROR && !strcmp(status, "Error: could not save"),
              "a missing folder is an error, not a crashed take");
        cap_destroy(c);
    }

    {
        /* Clip Bridge missing socket: status says Needs Clip Bridge, Arm does nothing,
         * and playing host ppq does not trigger any fallback take. */
        cap_t *c = cap_create(NULL);
        cap_set_cb_socket(c, "/tmp/tributary-no-such-cb.sock");
        cap_set_override(c, dir);
        cap_status(c, status, sizeof status);
        check(!strcmp(status, "Needs Clip Bridge") && cap_arm(c) == -1 && cap_code(c) == CAP_IDLE,
              "missing Clip Bridge socket reports Needs Clip Bridge and refuses Arm");
        feed(c, 0.0, 120.0, 4, 4, -1, 1, 0, 0, 0, 256, 0, tone);
        cap_status(c, status, sizeof status);
        check(!strcmp(status, "Needs Clip Bridge"),
              "missing Clip Bridge never silently falls back to host ppq");
        cap_destroy(c);
    }

    {
        /* Clip Bridge fake POS source with +-3 ms poll jitter + early-wrapping host ppq
         * (0.856, 0.866, 1.39 beats early) + mid-loop arm points. Step-1 click must land
         * within 1 ms (<= 44 frames at 44.1 kHz) of frame 0 after Sync + buffer offsets. */
        double early_beats[3] = { 0.856, 0.866, 1.39 };
        int arm_blocks[4] = { 80, 220, 380, 520 };
        uint32_t rng = 0x51a7beefu;
        int all_ok = 1;
        for (int ei = 0; ei < 3; ei++) {
            double host_wrap_pos = 8.0 - early_beats[ei];
            for (int ai = 0; ai < 4; ai++) {
                cap_t *c = cap_create(NULL);
                cap_set_cb_socket(c, NULL); /* fake POS injected directly, cb_required stays 1 */
                cap_set_override(c, dir);
                cap_set_tag(c, "DN2");
                cap_set_len_index(c, 1); /* 2 bars */
                int sync_ms = 40;
                int buf_ms = 25;
                cap_set_sync_ms(c, sync_ms);
                uint32_t ring_fill = (uint32_t)cap_sync_frames(buf_ms, CAP_SR);
                int total_delay = cap_sync_frames(sync_ms + buf_ms, CAP_SR);
                const uint64_t t0_us = 10000000ULL;
                const uint64_t loop_us = 4000000ULL; /* 2 bars at 120 BPM = 4.0 s */
                const double us_per_tick = 60000000.0 / (120.0 * 960.0);
                double host_ppq = 0.0;
                int k = 0, armed = 0, st = CAP_IDLE;
                for (int b = 0; b < 4000; b++) {
                    st = cap_code(c);
                    if (st == CAP_SAVED || st == CAP_ERROR || st == CAP_CANCELLED) break;
                    if (st == CAP_RECORDING && !cap_arm_on(c)) break;
                    uint64_t blk_us = t0_us + (uint64_t)llround((double)k * 1000000.0 / (double)CAP_SR);
                    /* Inject a POS poll every block (~5.8 ms) with +-3 ms timestamp jitter
                     * relative to the true musical seq_tick at blk_us. */
                    rng = rng * 1664525u + 1013904223u;
                    int jit_us = (int)((rng >> 8) % 6001u) - 3000; /* -3000..+3000 us */
                    uint64_t in_loop_us = (blk_us - t0_us) % loop_us;
                    cap_pos_t pos;
                    memset(&pos, 0, sizeof pos);
                    pos.playing = 1;
                    pos.bpm = 120.0;
                    pos.numer = 4;
                    pos.denom = 4;
                    pos.seq_len = 7680;
                    pos.seq_tick = (int64_t)llround((double)in_loop_us / us_per_tick) % 7680;
                    pos.ts_us = (uint64_t)((int64_t)blk_us + jit_us);
                    pos.epoch = 1;
                    cap_push_pos(c, &pos);

                    if (!armed && b == arm_blocks[ai]) {
                        if (cap_arm(c) != 1) all_ok = 0;
                        armed = 1;
                    }
                    /* True step-1 clicks occur every 176400 frames (4.0 s) + total_delay. */
                    int16_t buf[512];
                    for (int i = 0; i < 256; i++) {
                        int m = (k + i - total_delay) % 176400;
                        if (m < 0) m += 176400;
                        int16_t s = (k + i >= total_delay && m < 4) ? 12000 : 10;
                        buf[i * 2] = s;
                        buf[i * 2 + 1] = (int16_t)(-s / 2);
                    }
                    cap_time_t t;
                    memset(&t, 0, sizeof t);
                    t.ppq = host_ppq; t.bpm = 120.0; t.numer = 4; t.denom = 4;
                    t.bar_start = -1.0; t.playing = 1; t.frames = 256;
                    t.block_ts_us = blk_us;
                    cap_transport(c, &t);
                    cap_note_source(c, buf, 256, ring_fill);
                    int skip = 0, keep = 0;
                    cap_take_span(c, 256, &skip, &keep);
                    if (keep > 0) cap_write(c, buf + (size_t)skip * 2, keep);
                    k += 256;
                    /* Deliberately bad early-wrapping host ppq (ignored by Clip Bridge mode). */
                    host_ppq = step_ppq(host_ppq, 120.0, 256);
                    if (host_ppq >= host_wrap_pos) host_ppq = 0.0;
                }
                st = cap_wait(c, 4000);
                int16_t *lr = NULL;
                int n = 0;
                int want = (int)cap_length_frames(2, 4, 4, 120.0);
                int first_click = -1;
                if (st == CAP_SAVED && read_wav(cap_last_file(c), &lr, &n) == 0 && n == want) {
                    for (int i = 0; i < n && i < 400; i++)
                        if (lr[i * 2] >= 10000) { first_click = i; break; }
                    if (first_click < 0) {
                        /* Also check if click landed slightly before 0 (end of loop). */
                        for (int i = n - 44; i < n; i++)
                            if (lr[i * 2] >= 10000) { first_click = n - i; break; }
                    }
                }
                if (st != CAP_SAVED || n != want || first_click < 0 || first_click > 44)
                    all_ok = 0;
                free(lr);
                cap_destroy(c);
            }
        }
        check(all_ok,
              "Clip Bridge POS (+-3 ms jitter, early-wrapping host ppq, mid-loop arms) lands click 0 within 1 ms");
#ifdef TRIB_CAPTURE_DEBUG
        {
            char dpath[1024];
            snprintf(dpath, sizeof dpath, "%s/capture-debug.txt", dir);
            FILE *df = fopen(dpath, "rb");
            char dbuf[16384];
            size_t dn = 0;
            if (df) {
                fseek(df, 0, SEEK_END);
                long sz = ftell(df);
                long off = sz > (long)(sizeof dbuf - 1) ? sz - (long)(sizeof dbuf - 1) : 0;
                fseek(df, off, SEEK_SET);
                dn = fread(dbuf, 1, sizeof dbuf - 1, df);
                fclose(df);
            }
            dbuf[dn] = '\0';
            check(strstr(dbuf, "source=clipbridge") != NULL
                  && strstr(dbuf, "step1_us=") != NULL
                  && strstr(dbuf, "block_ts_us=") != NULL
                  && strstr(dbuf, "chosen_start_sample=") != NULL
                  && strstr(dbuf, "poll_jitter_us") != NULL
                  && strstr(dbuf, "pos_samples=") != NULL,
                  "debug build logs Clip Bridge step1, block_ts, jitter stats, and POS samples");
        }
#endif
    }

    {
        /* Regression for MPC One hardware trace (50 ms POS polling, ts_us ~1.09e10,
         * 2-bar seq_len=7680 at 120 BPM, 2 s stationary seq_tick=0 plateau before
         * advancing ticks 0..3126..3794..7680, plus variable USB ring delay 10.96 ms
         * and 28.35 ms). Must NOT fire mid-loop at bar 2 (tick ~3840); must lock
         * onto the real wrap (7680->0) and land click 0 within 1 ms (<= 44 frames). */
        const double usb_ms_cases[2] = { 10.96, 28.35 };
        const int arm_at_block[2] = { 10, 620 }; /* 10 = during plateau, 620 = mid-loop (~tick 3126) */
        int all_ok = 1;
        for (int ci = 0; ci < 2; ci++) {
            cap_t *c = cap_create(NULL);
            cap_set_cb_socket(c, NULL);
            cap_set_override(c, dir);
            cap_set_tag(c, "DN2");
            cap_set_len_index(c, 1); /* 2 bars */
            int sync_ms = 100;
            cap_set_sync_ms(c, sync_ms);
            uint32_t ring_fill = (uint32_t)llround(usb_ms_cases[ci] * (double)CAP_SR / 1000.0);
            int total_delay = cap_sync_frames(sync_ms, CAP_SR) + (int)ring_fill;
            const uint64_t t0_us = 10914153853ULL; /* ~1.09e10 like real MPC One uptime */
            const uint64_t plateau_us = 2000000ULL; /* 2.0 s stationary seq_tick == 0 */
            const uint64_t loop_us = 4000000ULL;    /* 2 bars at 120 BPM */
            const double us_per_tick = 60000000.0 / (120.0 * 960.0);
            uint64_t next_poll_us = t0_us;
            uint32_t rng = 0x12345678u + (uint32_t)ci * 997u;
            int k = 0, armed = 0, st = CAP_IDLE;
            int started_early = 0;
            for (int b = 0; b < 5000; b++) {
                st = cap_code(c);
                if (st == CAP_SAVED || st == CAP_ERROR || st == CAP_CANCELLED) break;
                if (st == CAP_RECORDING && !cap_arm_on(c)) break;
                uint64_t blk_us = t0_us + (uint64_t)llround((double)k * 1000000.0 / (double)CAP_SR);
                /* Poll POS every ~50 ms (matching MPC UI thread drain rate) with +-2 ms jitter. */
                if (blk_us >= next_poll_us) {
                    rng = rng * 1664525u + 1013904223u;
                    int jit_us = (int)((rng >> 8) % 4001u) - 2000; /* -2..+2 ms */
                    cap_pos_t pos;
                    memset(&pos, 0, sizeof pos);
                    pos.playing = 1;
                    pos.bpm = 120.0;
                    pos.numer = 4;
                    pos.denom = 4;
                    pos.seq_len = 7680;
                    if (blk_us < t0_us + plateau_us) {
                        pos.seq_tick = 0;
                    } else {
                        uint64_t in_loop = (blk_us - (t0_us + plateau_us)) % loop_us;
                        pos.seq_tick = (int64_t)llround((double)in_loop / us_per_tick) % 7680;
                    }
                    pos.ts_us = (uint64_t)((int64_t)blk_us + jit_us);
                    pos.epoch = 1;
                    cap_push_pos(c, &pos);
                    next_poll_us += 50000ULL;
                }
                if (!armed && b == arm_at_block[ci]) {
                    if (cap_arm(c) != 1) all_ok = 0;
                    armed = 1;
                }
                /* Step-1 clicks occur at real sequence wraps: t0 + plateau + m * loop + total_delay.
                 * In frames: 88200 (2.0 s plateau) + m * 176400 + total_delay. */
                int16_t buf[512];
                for (int i = 0; i < 256; i++) {
                    int rel = (k + i) - 88200 - total_delay;
                    int hit = 0;
                    if (rel >= 0) {
                        int m = rel % 176400;
                        if (m < 4) hit = 1;
                    }
                    int16_t s = hit ? 12000 : 10;
                    buf[i * 2] = s;
                    buf[i * 2 + 1] = (int16_t)(-s / 2);
                }
                cap_time_t t;
                memset(&t, 0, sizeof t);
                t.ppq = 0.0; t.bpm = 120.0; t.numer = 4; t.denom = 4;
                t.bar_start = -1.0; t.playing = 1; t.frames = 256;
                t.block_ts_us = blk_us;
                cap_transport(c, &t);
                /* Must NOT start before the real wrap at t0 + plateau_us + loop_us (6.0 s = k 264600). */
                if (cap_code(c) == CAP_RECORDING && blk_us < t0_us + plateau_us + loop_us - 10000ULL)
                    started_early = 1;
                cap_note_source(c, buf, 256, ring_fill);
                int skip = 0, keep = 0;
                cap_take_span(c, 256, &skip, &keep);
                if (keep > 0) cap_write(c, buf + (size_t)skip * 2, keep);
                k += 256;
            }
            st = cap_wait(c, 4000);
            int16_t *lr = NULL;
            int n = 0;
            int want = (int)cap_length_frames(2, 4, 4, 120.0);
            int first_click = -1;
            if (st == CAP_SAVED && read_wav(cap_last_file(c), &lr, &n) == 0 && n == want) {
                for (int i = 0; i < n && i < 400; i++)
                    if (lr[i * 2] >= 10000) { first_click = i; break; }
                if (first_click < 0) {
                    for (int i = n - 44; i < n; i++)
                        if (lr[i * 2] >= 10000) { first_click = n - i; break; }
                }
            }
            if (started_early || st != CAP_SAVED || n != want || first_click < 0 || first_click > 44)
                all_ok = 0;
            free(lr);
            cap_destroy(c);
        }
        check(all_ok,
              "50 ms POS trace with 2 s tick=0 plateau & 10.96/28.35 ms USB delay starts on 7680->0 wrap within 1 ms");
    }

    {
        /* Real temporary Unix domain socket speaking Clip Bridge Protocol v2 POS reply. */
        char sock_path[96];
        snprintf(sock_path, sizeof sock_path, "%s/cb.sock", dir);
        unlink(sock_path);
        int srv = socket(AF_UNIX, SOCK_STREAM, 0);
        struct sockaddr_un sa;
        memset(&sa, 0, sizeof sa);
        sa.sun_family = AF_UNIX;
        snprintf(sa.sun_path, sizeof sa.sun_path, "%s", sock_path);
        int bound = (srv >= 0 && bind(srv, (struct sockaddr *)&sa, sizeof sa) == 0 && listen(srv, 2) == 0);
        if (bound) {
            fake_cb_srv_t st_srv = { srv, 0, 0 };
            pthread_t th;
            pthread_create(&th, NULL, fake_cb_srv_main, &st_srv);
            cap_t *c = cap_create(NULL);
            cap_set_override(c, dir);
            cap_set_cb_socket(c, sock_path);
            for (int w = 0; w < 100 && !cap_cb_connected(c); w++) usleep(10000);
            cap_status(c, status, sizeof status);
            check(cap_cb_connected(c) == 1 && !strcmp(status, "Idle") && cap_arm(c) == 1,
                  "Unix socket Clip Bridge server connects, polls POS, and enables Arm");
            cap_cancel(c);
            cap_destroy(c);
            st_srv.stop = 1;
            shutdown(srv, SHUT_RDWR);
            close(srv);
            pthread_join(th, NULL);
            unlink(sock_path);
        } else {
            if (srv >= 0) close(srv);
            check(0, "Unix socket Clip Bridge server setup");
        }
    }

    printf("%s (%d failure%s)\n", failures ? "FAILED" : "ALL PASSED", failures, failures == 1 ? "" : "s");
    printf("files in %s\n", dir);
    return failures ? 1 : 0;
}
