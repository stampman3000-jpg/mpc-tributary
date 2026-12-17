/* Offline host replay and callback CPU benchmark. Compile with -DREFERENCE
 * and an include path containing v1.4.0's src for the reference build. */
#ifdef REFERENCE
#include <probe.c>
#else
#include "../src/probe.c"
#endif

#define FRAMES 128
#define RUNS 6000
#define WARMUP 500

static uint32_t usb_frac;

static void feed(uint32_t frames) {
    uint32_t w = atomic_load(&g_w);
    for (uint32_t i = 0; i < frames; i++) {
        uint32_t sample = w + i;
        for (int p = 0; p < 8; p++) {
            unsigned ch = (unsigned)p * 2;
            uint32_t l = sample * (19 + ch * 6) + ch * 1123;
            uint32_t r = sample * (25 + ch * 6) + (ch + 1) * 1123;
            int16_t left = (int16_t)((int)(l & 16383u) - 8192);
            int16_t right = (int16_t)((int)(r & 16383u) - 8192);
#ifdef REFERENCE
            g_ring[sample & HEAR_MASK][ch] = left;
            g_ring[sample & HEAR_MASK][ch + 1] = right;
#else
            source_store(sample, (unsigned)p, left, right);
#endif
        }
    }
    atomic_store(&g_w, w + frames);
}

static uint32_t usb_frames(int frames) {
    uint64_t acc = usb_frac + (uint64_t)frames * HEAR_STEP;
    usb_frac = (uint32_t)(acc & 65535u);
    return (uint32_t)(acc >> 16);
}

static uint64_t ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

static void start(void) {
    atomic_store(&g_w, 0);
    atomic_store(&g_exited, 0);
    atomic_store(&g_alive, 1);
#ifdef REFERENCE
    memset(g_ring, 0, sizeof g_ring);
#else
    atomic_fetch_add(&g_hear_epoch, 1);
    for (unsigned p = 0; p < 8; p++)
        for (unsigned i = 0; i < HEAR_CAP; i++) source_store(i, p, 0, 0);
#endif
    usb_frac = 0;
}

static void *open_copy(const mpc_engine_t *e, int pairs, const char *level) {
    void *copy = e->create(NULL);
    for (int p = 0; p < pairs; p++) {
        char key[16];
        snprintf(key, sizeof key, "s%d", p);
        e->set_param(copy, key, "1");
    }
    e->set_param(copy, "level", level);
    e->set_param(copy, "active", "1");
    return copy;
}

static void bench(const mpc_engine_t *e, int copies, int pairs) {
    void *instance[3];
    int16_t out[3][FRAMES * 2];
    start();
    for (int i = 0; i < copies; i++) instance[i] = open_copy(e, pairs, "100");
    feed(256);
    uint64_t elapsed = 0;
    for (int b = 0; b < RUNS + WARMUP; b++) {
        uint64_t begin = ns();
        for (int i = 0; i < copies; i++) {
            e->song_pos(instance[i], 0.0, 120.0, 0, FRAMES);
            e->render(instance[i], out[i], FRAMES);
        }
        uint64_t spent = ns() - begin;
        if (b >= WARMUP) elapsed += spent;
        feed(usb_frames(FRAMES));
    }
    printf("%d pair(s), %d instance(s): %.3f us/block\n", pairs, copies,
           (double)elapsed / (RUNS * 1000.0));
    atomic_store(&g_alive, 0);
    for (int i = 0; i < copies; i++) e->destroy(instance[i]);
}

static int replay(const mpc_engine_t *e, const char *path, int join) {
    int16_t out[FRAMES * 2], other[FRAMES * 2];
    void *second = NULL;
    int same = 0, compared = 0, rc = 0;
    FILE *raw = fopen(path, "wb");
    if (!raw) return 2;
    start();
    void *first = open_copy(e, 8, "83");
    for (int b = 0; b < 58; b++) {
        if (join && b == 12) second = open_copy(e, 8, "83");
        int frames = b >= 22 && b < 38 ? 256 : 128;
        e->song_pos(first, 0.0, 120.0, 0, frames);
        if (second) e->song_pos(second, 0.0, 120.0, 0, frames);
        for (int piece = 0; piece < frames; piece += FRAMES) {
            e->render(first, out, FRAMES);
            if (fwrite(out, sizeof out, 1, raw) != 1) rc = 2;
            if (second) {
                e->render(second, other, FRAMES);
                same += memcmp(out, other, sizeof out) == 0;
                compared++;
            }
        }
        if (b == 0) feed(100);
        else if (b == 1) feed(180);
        else if (b < 43 || b > 47) feed(usb_frames(frames));
    }
    if (second) printf("Replay: %d/%d chunks match after the second instance joins\n", same, compared);
#ifndef REFERENCE
    if (same != compared) rc = 1;
#endif
    atomic_store(&g_alive, 0);
    if (second) e->destroy(second);
    e->destroy(first);
    if (fclose(raw)) rc = 2;
    return rc;
}

int main(int argc, char **argv) {
    const mpc_engine_t *e = mpc_engine();
    if (argc >= 2) return replay(e, argv[1], argc == 3 && !strcmp(argv[2], "join"));
    for (int pairs = 1; pairs <= 8; pairs += 7)
        for (int copies = 1; copies <= 3; copies++) bench(e, copies, pairs);
    return 0;
}
