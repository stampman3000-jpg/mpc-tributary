/* Host test for the probe's decision logic. Builds a fake sysfs and usbfs tree under /tmp/opfix
 * and drives the engine API the way the MPC does. The real USB claim needs the MPC, so the ioctls
 * here fail (a regular file is not a usbfs node); what is checked is which verdict each layout gets.
 * Run with test/run.sh (needs Linux headers, so it runs in the gcc container, not on the Mac).
 */
#define OP_SYSFS_USB "/tmp/opfix/sys/devices"
#define OP_DEV_USB "/tmp/opfix/dev/bus/usb"
#define OP_PROC_USB "/tmp/opfix/proc/bus/usb"
#define OP_LOG_PATHS "/tmp/opfix-nodir/x.log", "/tmp/opfix-log/tributary.log"

static void before_publish(void);
#define HEAR_TEST_BEFORE_PUBLISH before_publish
#include "../src/probe.c"

#include <assert.h>

static int failures = 0;

static void check(int ok, const char *what) {
    printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) failures++;
}

static char tmsg[180];

static int iabs(int v) { return v < 0 ? -v : v; }

static uint32_t host_dn(int frames, uint32_t *frac) {
    uint64_t acc = (uint64_t)(*frac) + (uint64_t)frames * (uint64_t)HEAR_STEP;
    *frac = (uint32_t)(acc & 0xffffu);
    return (uint32_t)(acc >> 16);
}

static void usb_write(uint32_t n) {
    uint32_t w = atomic_load(&g_w);
    for (uint32_t i = 0; i < n; i++) {
        int16_t s = (int16_t)(8000 + (((w + i) * 5u) & 4095u));
        source_store(w + i, 0, s, s);
    }
    atomic_store(&g_w, w + n);
}

/* The wrapper pulls render() in 128-frame pieces. One host block is `block` frames. */
static void wrapper_period(const mpc_engine_t *e, void *inst, int *pos, int block, int16_t *scratch) {
    for (int i = 0; i < block; i++) {
        if (*pos >= 128) {
            e->render(inst, scratch, 128);
            *pos = 0;
        }
        (*pos)++;
    }
}

static hear_clock_t test_clock(void) {
    hear_page_t *page = page_pin(atomic_load(&g_head) - 1);
    assert(page);
    hear_clock_t clock = page->clock;
    page_drop(page);
    return clock;
}

static int spare(void) {
    return (int)(atomic_load(&g_w) - test_clock().rpos);
}

static int source_sample(unsigned pos, unsigned ch) {
    return (int16_t)(atomic_load(&g_ring[ch / 2][pos & HEAR_MASK]) >> (16 * (ch % 2)));
}

static void fake_reader(void) {
    atomic_fetch_add(&g_hear_epoch, 1);
    atomic_store(&g_alive, 1);
}

static void host_periods(const mpc_engine_t *e, void *inst, int *pos, int block,
                         int periods, int late_at, uint32_t *frac, int16_t *scratch) {
    int owed = 0;
    for (int n = 0; n < periods; n++) {
        uint32_t del;
        e->song_pos(inst, 0.0, 120.0, 1, block);
        wrapper_period(e, inst, pos, block, scratch);
        del = host_dn(block, frac);
        if (late_at >= 0 && n == late_at && del > 64u) {
            owed = 64;
            del -= 64u;
        } else if (owed) {
            del += (uint32_t)owed;
            owed = 0;
        }
        if (del) usb_write(del);
    }
}

static _Thread_local int pause_publication;
static pthread_barrier_t race_started, race_resume;

static void before_publish(void) {
    if (!pause_publication) return;
    pthread_barrier_wait(&race_started);
    pthread_barrier_wait(&race_resume);
}

typedef struct {
    void *inst;
    int16_t out[256];
} race_render_t;

static void *race_render(void *arg) {
    race_render_t *job = arg;
    pause_publication = 1;
    mpc_engine()->render(job->inst, job->out, 128);
    return NULL;
}

static void check_render_race(const mpc_engine_t *e) {
    race_render_t a = { .inst = e->create(NULL) }, b = { .inst = e->create(NULL) };
    assert(a.inst && b.inst);
    int ok = pthread_barrier_init(&race_started, NULL, 2);
    assert(ok == 0);
    ok = pthread_barrier_init(&race_resume, NULL, 2);
    assert(ok == 0);
    atomic_store(&g_w, 0);
    usb_write(600);
    atomic_store(&g_exited, 0);
    fake_reader();
    e->set_param(a.inst, "active", "1");
    e->set_param(b.inst, "active", "1");
    e->song_pos(a.inst, 0.0, 120.0, 0, 128);
    e->song_pos(b.inst, 0.0, 120.0, 0, 128);
    unsigned start = atomic_load(&g_head);
    pthread_t thread;
    ok = pthread_create(&thread, NULL, race_render, &a);
    assert(ok == 0);
    pthread_barrier_wait(&race_started);
    usb_write(200);
    e->render(b.inst, b.out, 128);
    pthread_barrier_wait(&race_resume);
    pthread_join(thread, NULL);
    check(b.out[0] != 0 && !memcmp(a.out, b.out, sizeof a.out) &&
          atomic_load(&g_head) == start + 1 && test_clock().rpos >= 800 - HEAR_LAG_TIGHT,
          "overlapping callbacks use one winning page and advance the clock once");

    int same = 1;
    uint32_t frac = 0;
    for (unsigned n = 0; n < HEAR_PAGES * 3; n++) {
        usb_write(host_dn(128, &frac));
        if (n & 1) {
            e->render(a.inst, a.out, 128);
            e->render(b.inst, b.out, 128);
        } else {
            e->render(b.inst, b.out, 128);
            e->render(a.inst, a.out, 128);
        }
        if (memcmp(a.out, b.out, sizeof a.out)) same = 0;
    }
    check(same, "matching copies stay in sync as the output ring wraps");
    atomic_store(&g_alive, 0);
    e->destroy(a.inst);
    e->destroy(b.inst);
    pthread_barrier_destroy(&race_started);
    pthread_barrier_destroy(&race_resume);
}

static void sh(const char *cmd) {
    if (system(cmd) != 0) { fprintf(stderr, "setup failed: %s\n", cmd); exit(2); }
}

static void write_file(const char *path, const char *text) {
    FILE *f = fopen(path, "w");
    if (!f) { perror(path); exit(2); }
    fputs(text, f);
    fclose(f);
}

static void reset_fixture(void) {
    sh("rm -rf /tmp/opfix /tmp/opfix-log && mkdir -p /tmp/opfix/sys/devices /tmp/opfix/dev/bus/usb/003 /tmp/opfix/drivers /tmp/opfix-log");
}

static void add_device(const char *name, const char *vid, const char *pid, int bus, int dev) {
    char p[1024], txt[1100];
    snprintf(p, sizeof p, "%s/%s", OP_SYSFS_USB, name);
    snprintf(txt, sizeof txt, "mkdir -p '%s'", p);
    sh(txt);
    snprintf(p, sizeof p, "%s/%s/idVendor", OP_SYSFS_USB, name); write_file(p, vid);
    snprintf(p, sizeof p, "%s/%s/idProduct", OP_SYSFS_USB, name); write_file(p, pid);
    snprintf(p, sizeof p, "%s/%s/busnum", OP_SYSFS_USB, name); snprintf(txt, sizeof txt, "%d\n", bus); write_file(p, txt);
    snprintf(p, sizeof p, "%s/%s/devnum", OP_SYSFS_USB, name); snprintf(txt, sizeof txt, "%d\n", dev); write_file(p, txt);
    snprintf(p, sizeof p, "%s/%s/manufacturer", OP_SYSFS_USB, name); write_file(p, "Elektron\n");
    snprintf(p, sizeof p, "%s/%s/product", OP_SYSFS_USB, name); write_file(p, "Digitone II\n");
    snprintf(p, sizeof p, "%s/%s/speed", OP_SYSFS_USB, name); write_file(p, "480\n");
}

static void add_iface(const char *dev, int ifnum, const char *cls, const char *sub, const char *proto,
                      const char *driver, int with_ep83) {
    char dir[1024], p[1200], cmd[2048];
    snprintf(dir, sizeof dir, "%s/%s:1.%d", OP_SYSFS_USB, dev, ifnum);
    snprintf(cmd, sizeof cmd, "mkdir -p '%s'", dir);
    sh(cmd);
    snprintf(p, sizeof p, "%s/bInterfaceNumber", dir); { char t[8]; snprintf(t, sizeof t, "%d\n", ifnum); write_file(p, t); }
    snprintf(p, sizeof p, "%s/bInterfaceClass", dir); write_file(p, cls);
    snprintf(p, sizeof p, "%s/bInterfaceSubClass", dir); write_file(p, sub);
    snprintf(p, sizeof p, "%s/bInterfaceProtocol", dir); write_file(p, proto);
    snprintf(p, sizeof p, "%s/bNumEndpoints", dir); write_file(p, with_ep83 ? "2\n" : "0\n");
    if (driver) {
        snprintf(cmd, sizeof cmd, "mkdir -p /tmp/opfix/drivers && ln -sfn /tmp/opfix/drivers/%s '%s/driver'", driver, dir);
        sh(cmd);
    }
    if (with_ep83) {
        snprintf(cmd, sizeof cmd, "mkdir -p '%s/ep_83'", dir);
        sh(cmd);
        snprintf(p, sizeof p, "%s/ep_83/bEndpointAddress", dir); write_file(p, "83\n");
        snprintf(p, sizeof p, "%s/ep_83/type", dir); write_file(p, "Bulk\n");
        snprintf(p, sizeof p, "%s/ep_83/direction", dir); write_file(p, "in\n");
        snprintf(p, sizeof p, "%s/ep_83/wMaxPacketSize", dir); write_file(p, "0200\n");
    }
}

static void make_node(int bus, int dev) {
    char p[256];
    snprintf(p, sizeof p, "mkdir -p /tmp/opfix/dev/bus/usb/%03d && touch /tmp/opfix/dev/bus/usb/%03d/%03d", bus, bus, dev);
    sh(p);
}

static void press(const void *e_inst, const mpc_engine_t *e) {
    e->set_param((void *)e_inst, "run", "1");
}

static void readouts(const void *e_inst, const mpc_engine_t *e, char out[6][64]) {
    const char *keys[6] = { "p_v", "p_dev", "p_claim", "p_rel", "p_mid", "p_log" };
    for (int i = 0; i < 6; i++) {
        out[i][0] = '\0';
        e->get_param((void *)e_inst, keys[i], out[i], 64);
        assert(strlen(out[i]) <= 23);
    }
}

static int log_has(const char *needle) {
    FILE *f = fopen("/tmp/opfix-log/tributary.log", "r");
    if (!f) return 0;
    static char buf[LOG_CAP];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    buf[n] = '\0';
    fclose(f);
    return strstr(buf, needle) != NULL;
}

int main(void) {
    const mpc_engine_t *e = mpc_engine();
    void *inst = e->create(NULL);
    char r[6][64];

    reset_fixture();
    press(inst, e);
    readouts(inst, e, r);
    check(!strcmp(r[0], "NO DIGITONE II SEEN"), "empty bus: verdict says no Digitone II");
    check(!strcmp(r[1], "nothing found"), "empty bus: device readout");
    check(!strcmp(r[5], "saved: /sdcard") || !strcmp(r[5], "saved: EOS_DIGITAL"), "log falls back to a second path when the first is missing");
    check(log_has("=== tributary run 1"), "log file has run 1 header (via fallback path)");

    reset_fixture();
    add_device("3-1", "1935\n", "0b34\n", 3, 5);
    add_iface("3-1", 1, "ff\n", "00\n", "00\n", NULL, 1);
    add_iface("3-1", 4, "ff\n", "00\n", "00\n", NULL, 0);
    add_iface("3-1", 5, "01\n", "03\n", "00\n", "snd-usbmidi-lib", 0);
    press(inst, e);
    readouts(inst, e, r);
    check(!strcmp(r[0], "NO USBFS NODE"), "Digitone II with no usbfs node: verdict");
    check(!strcmp(r[1], "1935:0b34 bus3 dev5"), "Digitone II found: device readout");
    check(!strcmp(r[4], "IF5 MIDI untouched"), "MIDI interface driver unchanged");
    check(log_has("usbfs node /tmp/opfix/dev/bus/usb/003/005"), "log names the usbfs node it looked for");
    check(log_has("interface 3-1:1.1") && log_has("endpoint 0x83"), "log lists interface 1 and its endpoint");

    make_node(3, 5);
    press(inst, e);
    readouts(inst, e, r);
    check(!strcmp(r[0], "CLAIM FAILED"), "node exists but ioctls refuse it: verdict");
    check(!strcmp(r[2], "if1 claim: ENOTTY"), "claim readout shows the errno name");
    check(!strcmp(r[3], "not claimed"), "release readout says not claimed");
    check(log_has("open /tmp/opfix/dev/bus/usb/003/005: ok"), "log records the open");

    reset_fixture();
    add_device("3-1", "1935\n", "0b34\n", 3, 5);
    add_iface("3-1", 4, "ff\n", "00\n", "00\n", NULL, 0);
    add_iface("3-1", 5, "01\n", "03\n", "00\n", "snd-usbmidi-lib", 0);
    press(inst, e);
    readouts(inst, e, r);
    check(!strcmp(r[0], "D2 HAS NO IF1"), "no interface 1: verdict");
    check(!strcmp(r[2], "not tried"), "no interface 1: nothing claimed");

    reset_fixture();
    add_device("3-1", "1935\n", "0b34\n", 3, 5);
    add_iface("3-1", 1, "01\n", "03\n", "00\n", NULL, 0);
    make_node(3, 5);
    press(inst, e);
    readouts(inst, e, r);
    check(!strcmp(r[0], "IF1 IS MIDI, SKIPPED"), "interface 1 is USB MIDI: refused, verdict");
    check(!strcmp(r[2], "not tried"), "interface 1 is USB MIDI: no claim attempted");

    reset_fixture();
    add_device("3-1", "1935\n", "1034\n", 3, 6);
    add_iface("3-1", 1, "ff\n", "00\n", "00\n", NULL, 1);
    add_iface("3-1", 5, "01\n", "03\n", "00\n", "snd-usbmidi-lib", 0);
    mkdir("/tmp/opfix/dev/bus/usb/003/006", 0755);
    press(inst, e);
    readouts(inst, e, r);
    check(!strcmp(r[0], "OPEN FAILED"), "node is a directory, open fails: verdict");
    check(!strcmp(r[1], "1935:1034 bus3 dev6"), "Audio/MIDI pid is also recognised");
    check(!strcmp(r[2], "open: other"), "open failure readout");

    reset_fixture();
    add_device("1-1", "1d6b\n", "0002\n", 1, 1);
    press(inst, e);
    readouts(inst, e, r);
    check(!strcmp(r[0], "NO DIGITONE II SEEN"), "unrelated USB device only: verdict");

    reset_fixture();
    add_device("3-2", "1935\n", "0014\n", 3, 7);
    press(inst, e);
    readouts(inst, e, r);
    check(!strcmp(r[0], "NO DIGITONE II PID"), "other Elektron pid: verdict");

    char zero[64] = "";
    e->set_param(inst, "run", "0");
    e->get_param(inst, "p_v", zero, sizeof zero);
    check(!strcmp(zero, "NO DIGITONE II PID"), "releasing the button does not run the probe");

    unsigned char outb[OP_OUT_BYTES];
    fill_out_block(outb, 14);
    check(outb[0] == 0x07 && outb[1] == 0xff && outb[2] == 0x00 && outb[3] == 14, "silent out block carries header 07ff and the counter");
    check(outb[4] == 0 && outb[32] == 0 && outb[OP_OUT_BYTES - 1] == 0, "silent out block is otherwise zero");

    unsigned char pkts[4][OP_PKT_BYTES];
    int lens[4] = { OP_PKT_BYTES, OP_PKT_BYTES, OP_PKT_BYTES, OP_PKT_BYTES };
    struct burst_view view;
    memset(pkts, 0, sizeof pkts);
    for (int i = 0; i < 4; i++) {
        pkts[i][0] = 0x07;
        pkts[i][2] = (unsigned char)((1000 + i * 7) >> 8);
        pkts[i][3] = (unsigned char)(1000 + i * 7);
        pkts[i][32] = 0;
        pkts[i][33] = 0;
        pkts[i][34] = 0x03;
        pkts[i][35] = 0xe8; /* main sample 1000 */
    }
    view_burst(&pkts[0][0], lens, 4, &view);
    check(view.header == OP_HDR_MARK && view.counter_step && view.headers_same && view.bad_len == 0 && view.peak == 1000,
          "four 1012-byte packets with header 0700 and counter +7");

    pkts[2][3] = 0; /* counter no longer steps by 7 */
    view_burst(&pkts[0][0], lens, 4, &view);
    check(!view.counter_step, "a counter that does not rise by 7 is rejected");

    lens[1] = 100;
    view_burst(&pkts[0][0], lens, 4, &view);
    check(view.bad_len == 1, "a short packet is counted");

    {
        struct listen_stats st;
        unsigned char pkt[OP_PKT_BYTES];
        int prev_set = 0;
        uint16_t prev = 0;
        memset(&st, 0, sizeof st);
        st.header = -1;
        memset(pkt, 0, sizeof pkt);
        pkt[0] = 0x07;
        pkt[3] = 7;
        pkt[32] = 0x00;
        pkt[33] = 0x10;
        pkt[34] = 0x00; /* main L */
        note_packet(&st, pkt, OP_PKT_BYTES, &prev_set, &prev);
        check(st.peak[0] > 0 && st.peak[2] == 0 && st.nonzero > 0, "a level on main L is counted on main only");
        pkt[3] = 14;
        pkt[32] = pkt[33] = pkt[34] = 0;
        pkt[32 + 8] = 0x00;
        pkt[33 + 8] = 0x20;
        pkt[34 + 8] = 0x00; /* track 1 L sits after main L/R */
        note_packet(&st, pkt, OP_PKT_BYTES, &prev_set, &prev);
        check(st.peak[2] > 0 && st.counter_gaps == 0, "track 1 level is counted and the counter still steps by 7");
    }

    {
        unsigned char slot[4] = { 0x00, 0x10, 0x00, 0x00 };
        unsigned char narrow[3] = { 0x12, 0x34, 0x56 };
        check(ob_i16(slot) == 4096, "a 4-byte Overbridge slot becomes a 16-bit sample");
        check(ob_i16_3(narrow) == 0x1234, "a 3-byte Overbridge slot becomes a 16-bit sample");
    }
    {
        const tb_dev *dn = tb_by_pid(0x0b34);
        const tb_dev *dt = tb_by_pid(0x0b2c);
        unsigned char pkt[OP_PKT_BYTES];
        int off;
        check(dn && dn->tested && tb_in_block(dn) == 1012 && tb_out_block(dn) == 256,
              "Digitone II blocks are 1012 in and 256 out");
        check(dt && !dt->tested && dt->nsrc == 10 && dt->src[1].stereo == 0,
              "Digitakt has 10 sources and mono tracks, and is untested");
        check(tb_by_pid(0x0b35) && !tb_by_pid(0x0b35)->tested, "Digitone Keys is listed and untested");
        check(tb_by_pid(0x0b4a) && tb_by_pid(0x0b4a)->nsrc == 16, "Syntakt is listed");
        memset(pkt, 0, sizeof pkt);
        off = dt->src[1].off;
        pkt[32 + off + 1] = 0x20;
        g_dev = dt;
        for (int i = 0; i < TB_MAX; i++) atomic_store(&g_use[i], 0);
        atomic_store(&g_use[1], 1);
        atomic_store(&g_w, 0);
        push_frames(pkt);
        check(source_sample(0, 2) != 0 && source_sample(0, 2) == source_sample(0, 3) && source_sample(0, 0) == 0,
              "a mono track is copied to both sides and unused sources stay quiet");
        g_dev = NULL;
        for (int i = 0; i < TB_MAX; i++) atomic_store(&g_use[i], 0);
        atomic_store(&g_lamp, 0);
    }
    e->set_param(inst, "pair", "2");
    check(e->get_param(inst, "pair", r[0], 64) > 0 && !strcmp(r[0], "2"), "pair selector stores track 2");
    e->get_param(inst, "p_rel", r[0], 64);
    check(!strcmp(r[0], "track 2"), "pair selector names track 2");
    e->get_param(inst, "srcname", r[0], 64);
    check(!strcmp(r[0], "track 2"), "source name reads track 2");
    {
        int16_t silence[256];
        memset(silence, 0x5a, sizeof silence);
        e->render(inst, silence, 128);
        int quiet = 1;
        for (int i = 0; i < 256; i++) if (silence[i]) quiet = 0;
        check(quiet, "render is silence until HEAR is running");
    }
    {
        unsigned char pkt[OP_PKT_BYTES];
        void *other;
        int16_t out[256];
        int main_peak = 0, delay_peak = 0, i;
        int off = 0, size = 0;
        pair_at(17, &off, &size);
        memset(pkt, 0, sizeof pkt);
        pkt[32 + 1] = 0x10; /* main L */
        pkt[32 + off] = 0x40; /* delay L */
        for (i = 0; i < TB_MAX; i++) atomic_store(&g_use[i], 0);
        atomic_store(&g_use[0], 1);
        atomic_store(&g_use[17], 1);
        atomic_store(&g_w, 0);
        for (i = 0; i < 300; i++) push_frames(pkt);
        atomic_store(&g_exited, 0);
        fake_reader();
        other = e->create(NULL);
        e->set_param(inst, "pair", "0");
        e->set_param(other, "pair", "17");
        e->get_param(other, "p_rel", r[0], 64);
        check(!strcmp(r[0], "delay") && size == 3 && off == 116, "delay is the 3-byte pair after the tracks");
        e->set_param(inst, "active", "1");
        e->set_param(inst, "active", "1");
        check(atomic_load(&g_alive) == 1, "ACTIVE on again does not stop the stream");
        e->set_param(other, "active", "1");
        e->render(inst, out, 128);
        for (i = 0; i < 256; i++) {
            int a = out[i] < 0 ? -out[i] : out[i];
            if (a > main_peak) main_peak = a;
        }
        e->render(other, out, 128);
        for (i = 0; i < 256; i++) {
            int a = out[i] < 0 ? -out[i] : out[i];
            if (a > delay_peak) delay_peak = a;
        }
        check(main_peak > 1000 && delay_peak > 1000 && main_peak != delay_peak,
              "two copies play different pairs from the same blocks");
        e->set_param(inst, "s0", "1");
        e->set_param(inst, "s17", "1");
        e->get_param(inst, "srcname", r[0], 64);
        check(strstr(r[0], "main") && strstr(r[0], "delay"), "two switches name both sources");
        e->render(inst, out, 128);
        {
            int mix_peak = 0;
            for (i = 0; i < 256; i++) {
                int a = out[i] < 0 ? -out[i] : out[i];
                if (a > mix_peak) mix_peak = a;
            }
            check(mix_peak > main_peak && mix_peak > delay_peak,
                  "two switches sum onto one track");
        }
        e->set_param(other, "active", "0");
        check(atomic_load(&g_alive) == 1, "a follower turning ACTIVE off leaves the read running");
        e->destroy(other);
        check(atomic_load(&g_alive) == 1, "removing one copy leaves the shared read running");
        atomic_store(&g_alive, 0);
    }
    {
        /* A rising ramp stands in for the body of a kick: smooth, so a skip is obvious. */
        void *kick = e->create(NULL);
        int16_t out[128];
        int i, before, across = 0, max_step = 0;
        for (i = 0; i < 6000; i++) {
            int16_t s = (int16_t)(4000 + i);
            source_store(i, 0, s, s);
        }
        atomic_store(&g_exited, 0);
        fake_reader();
        atomic_store(&g_w, 3000);
        e->set_param(kick, "active", "1");
        e->render(kick, out, 16);
        before = out[30];
        /* Just outside the walk band. A long spare is faded back in the
         * buffer test below; this one must stay a walk, or the kick steps. */
        atomic_store(&g_w, test_clock().rpos + (uint32_t)test_clock().lag_target + (uint32_t)HEAR_NUDGE + 24u);
        e->render(kick, out, 64);
        across = out[0] - before;
        if (across < 0) across = -across;
        for (i = 2; i < 128; i += 2) {
            int d = out[i] - out[i - 2];
            if (d < 0) d = -d;
            if (d > max_step) max_step = d;
        }
        check(across <= 2 && max_step <= 2,
              "a small fat spare is walked, not jumped, so a low kick is not cut");
        for (i = 0; i < 32; i++) {
            source_store(test_clock().rpos + (unsigned)i, 0, 18000, 18000);
        }
        atomic_store(&g_w, test_clock().rpos + 3);
        e->render(kick, out, 32);
        {
            int held = 1;
            for (i = 0; i < 64; i++) if (out[i] < 16000) held = 0;
            check(held, "a late packet holds the last sample instead of dropping to silence");
        }
        e->destroy(kick);
        atomic_store(&g_alive, 0);
    }
    {
        /* The top of the Digitone's range. A straight line folds it back into the note. */
        void *tone = e->create(NULL);
        int16_t out[256];
        int i, peak = 0;
        for (i = 0; i < HEAR_CAP; i++) {
            int16_t s = (i & 1) ? -8000 : 8000;
            source_store(i, 0, s, s);
        }
        atomic_store(&g_exited, 0);
        fake_reader();
        atomic_store(&g_w, 4000);
        e->set_param(tone, "active", "1");
        e->render(tone, out, 128);
        for (i = 0; i < 256; i++) {
            int a = out[i] < 0 ? -out[i] : out[i];
            if (a > peak) peak = a;
        }
        check(peak < 200, "the Digitone's top end is filtered instead of folding into the melody");
        e->destroy(tone);
        atomic_store(&g_alive, 0);
    }
    {
        unsigned char pkt[OP_PKT_BYTES];
        uint32_t w0, w1;
        int f;
        memset(pkt, 0, sizeof pkt);
        pkt[0] = 0x07;
        pkt[3] = 7;
        for (f = 0; f < OP_FRAMES; f++) pkt[32 + f * OP_FRAME_BYTES + 1] = 0x10;
        g_dev = NULL;
        g_ctr_set = 0;
        for (f = 0; f < TB_MAX; f++) atomic_store(&g_use[f], 0);
        atomic_store(&g_use[0], 1);
        atomic_store(&g_w, 0);
        push_frames(pkt);
        w0 = atomic_load(&g_w);
        pkt[3] = 14;
        for (f = 0; f < OP_FRAMES; f++) pkt[32 + f * OP_FRAME_BYTES + 1] = 0x20;
        push_frames(pkt);
        w1 = atomic_load(&g_w);
        check(w1 == w0 + (uint32_t)OP_FRAMES && source_sample(w0, 0) != source_sample(0, 0),
              "the next block, counter +7, is written as itself");
        pkt[3] = 28; /* previous counter was 14, so this one skipped a block */
        for (f = 0; f < OP_FRAMES; f++) pkt[32 + f * OP_FRAME_BYTES + 1] = 0x30;
        push_frames(pkt);
        check(atomic_load(&g_w) == w1 + (uint32_t)OP_FRAMES * 2,
              "a missed block is filled before the next one");
        {
            int prev = source_sample(w1 - 1, 0);
            int late = source_sample(w1 + OP_FRAMES, 0);
            int raw = late - prev;
            int biggest = 0;
            int s;
            if (raw < 0) raw = -raw;
            for (s = 0; s <= OP_FRAMES; s++) {
                int a = s == 0 ? prev : source_sample(w1 + s - 1, 0);
                int b = source_sample(w1 + s, 0);
                int d = b - a;
                if (d < 0) d = -d;
                if (d > biggest) biggest = d;
            }
            check(raw > 1000 && biggest * 4 < raw,
                  "a missed block slides into the next one instead of ticking");
            check(late != prev, "the late block follows the slide");
        }
        g_ctr_set = 0;
        atomic_store(&g_lamp, 0);
        for (f = 0; f < TB_MAX; f++) atomic_store(&g_use[f], 0);
    }
    reset_fixture();
    e->set_param(inst, "hear", "1");
    {
        int saw = 0;
        for (int i = 0; i < 50; i++) {
            e->get_param(inst, "p_v", r[0], 64);
            if (!strcmp(r[0], "NO DIGITONE II SEEN")) { saw = 1; break; }
            usleep(20000);
        }
        check(saw, "HEAR on an empty bus reports that no Digitone II was seen");
    }

    {
        void *fresh = e->create(NULL);
        int16_t silence[16];
        const tb_dev *dt = tb_by_pid(0x0b2c);
        const tb_dev *sy = tb_by_pid(0x0b4a);
        memset(silence, 0, sizeof silence);
        e->get_param(fresh, "s0", r[0], 64);
        check(!strcmp(r[0], "1"), "a fresh copy starts with main on");
        e->set_param(fresh, "source", "5");
        e->set_param(fresh, "s0", "1");
        e->set_param(fresh, "s5", "0");
        e->get_param(fresh, "s0", r[0], 64);
        e->get_param(fresh, "s5", r[1], 64);
        e->get_param(fresh, "srcname", r[2], 64);
        check(!strcmp(r[0], "0") && !strcmp(r[1], "1") && !strcmp(r[2], "track 5"),
              "an old SOURCE restores only that output");
        e->render(fresh, silence, 8);
        e->set_param(fresh, "s0", "1");
        e->get_param(fresh, "srcname", r[0], 64);
        check(strstr(r[0], "main") && strstr(r[0], "track 5"),
              "main can be added once the project is playing");
        e->set_param(fresh, "source", "0");
        e->get_param(fresh, "s0", r[0], 64);
        e->get_param(fresh, "s5", r[1], 64);
        check(!strcmp(r[0], "1") && !strcmp(r[1], "1"),
              "a later SOURCE write does not clear the switches");
        g_dev = dt;
        e->get_param(fresh, "s0_name", r[0], 64);
        e->get_param(fresh, "s9_name", r[1], 64);
        e->get_param(fresh, "s10_name", r[2], 64);
        check(dt && !strcmp(r[0], "MAIN") && !strcmp(r[1], "IN") && !strcmp(r[2], " "),
              "Digitakt labels come from its own outputs");
        g_dev = sy;
        e->get_param(fresh, "s1_name", r[0], 64);
        e->get_param(fresh, "s13_name", r[1], 64);
        e->get_param(fresh, "s14_name", r[2], 64);
        check(sy && !strcmp(r[0], "1") && !strcmp(r[1], "AFX") && !strcmp(r[2], "D/R"),
              "Syntakt labels come from its own outputs");
        g_dev = NULL;
        e->get_param(fresh, "s17_name", r[0], 64);
        check(!strcmp(r[0], "DLY"), "with no device the Digitone II labels stay");
        e->destroy(fresh);
    }

    {
        void *a = e->create("/media/EOS_DIGITAL/VST2 Plugins/johnny - VST - Tributary");
        void *b = e->create("/media/EOS_DIGITAL/VST2 Plugins/johnny - VST - Tributary");
        int16_t oa[64], ob[64];
        char st[64], path[256];
        int i, same = 1;
        check(e->song_pos != 0, "transport hook is present");
        e->get_param(a, "cap_status", st, 64);
        e->get_param(a, "cap_path", path, sizeof path);
        e->get_param(a, "cap_arm", st, 64);
        check(!strcmp(st, "0") && path[0] == '\0' && !cap_arm_on(((probe_t *)a)->cap),
              "the old slots stay disarmed and name no folder");
        e->set_param(b, "cap_dir", "/tmp/opfix-cap");
        e->set_param(b, "cap_arm", "1");
        e->get_param(b, "cap_arm", st, 64);
        check(!strcmp(st, "0") && cap_code(((probe_t *)b)->cap) == CAP_IDLE
              && cap_last_file(((probe_t *)b)->cap)[0] == '\0',
              "arming the old slots does not start a take or write a file");
        for (i = 0; i < HEAR_CAP; i++) {
            source_store(i, 0, 7000, -7000);
        }
        atomic_store(&g_exited, 0);
        fake_reader();
        e->set_param(a, "active", "1");
        e->set_param(b, "active", "1");
        atomic_store(&g_w, 4000);
        e->set_param(b, "cap_arm", "1");
        e->song_pos(b, 0.5, 120.0, 0, 32);
        e->render(a, oa, 32);
        e->render(b, ob, 32);
        for (i = 0; i < 64; i++) if (oa[i] != ob[i]) same = 0;
        check(same && oa[0] == 7000 && oa[1] == -7000, "arming the old slots does not change the monitored audio");
        e->set_param(a, "level", "50");
        e->render(a, oa, 32);
        check(oa[0] == 3500 && oa[1] == -3500, "level 50 is half of this copy's mix");
        e->set_param(a, "level", "100");
        e->set_param(b, "cap_cancel", "1");
        e->get_param(b, "cap_arm", st, 64);
        check(!strcmp(st, "0") && cap_code(((probe_t *)b)->cap) == CAP_IDLE,
              "cancel leaves the old slots disarmed");
        e->destroy(a);
        e->destroy(b);
        atomic_store(&g_alive, 0);
    }

    char buf[64] = "";
    check(e->get_param(inst, "run", buf, sizeof buf) == 0, "trigger key has no readout text");
    {
        void *saved = e->create(NULL);
        void *loaded;
        e->set_param(saved, "s0", "0");
        e->set_param(saved, "s2", "1");
        e->set_param(saved, "s5", "1");
        e->set_param(saved, "level", "40");
        check(e->get_param(saved, "state", buf, sizeof buf) > 0, "the project can store the switches");
        check(!strncmp(buf, "T1 ", 3), "the saved chunk is a T1 line");
        loaded = e->create(NULL);
        e->set_param(loaded, "state", buf);
        e->set_param(loaded, "source", "0");
        e->set_param(loaded, "s0", "1");
        e->set_param(loaded, "s2", "0");
        e->get_param(loaded, "s0", r[0], 64);
        e->get_param(loaded, "s2", r[1], 64);
        e->get_param(loaded, "s5", r[2], 64);
        e->get_param(loaded, "level", r[3], 64);
        check(!strcmp(r[0], "0") && !strcmp(r[1], "1") && !strcmp(r[2], "1") && !strcmp(r[3], "40"),
              "a reloaded project keeps the switches and the level");
        e->destroy(saved);
        e->destroy(loaded);
    }

    {
        /* A T1 chunk carries level, active, and the mix, and an ACTIVE restore
         * comes back through the live path: the shared read re-points like a
         * switch press, and a SOURCE write after it cannot replace the routes. */
        void *woken;
        atomic_store(&g_exited, 0);
        fake_reader();
        woken = e->create(NULL);
        e->set_param(woken, "state", "T1 60 1 20");
        check(atomic_load(&g_use[5]) == 1 && atomic_load(&g_use[0]) == 0,
              "an ACTIVE T1 restore decodes exactly the saved output");
        e->get_param(woken, "s5", r[0], 64);
        e->get_param(woken, "level", r[1], 64);
        check(!strcmp(r[0], "1") && !strcmp(r[1], "60"),
              "a T1 restore brings back the level, the active flag, and the mix");
        e->set_param(woken, "source", "0");
        e->get_param(woken, "s5", r[0], 64);
        check(!strcmp(r[0], "1"), "a SOURCE write after a T1 restore cannot replace the routes");
        e->destroy(woken);
        check(atomic_load(&g_use[5]) == 0, "the decode goes back when the copy goes away");
        atomic_store(&g_alive, 0);
    }
    {
        /* A project loaded after audio has run must still refuse the switch
         * defaults the host replays after a load. */
        void *mid = e->create(NULL);
        int16_t quiet[16];
        memset(quiet, 0, sizeof quiet);
        e->render(mid, quiet, 8);
        e->set_param(mid, "s0", "0");
        e->set_param(mid, "state", "T1 40 0 22");
        e->set_param(mid, "s1", "0");
        e->set_param(mid, "s5", "0");
        e->set_param(mid, "source", "9");
        e->get_param(mid, "s1", r[0], 64);
        e->get_param(mid, "s5", r[1], 64);
        check(!strcmp(r[0], "1") && !strcmp(r[1], "1"),
              "a load mid-session re-arms the guard against replayed switch defaults");
        e->destroy(mid);
    }
    {
        /* 1.2.5 saved "v1 <mix> <level>" with no active flag. Old projects
         * still load, and they never wake the copy. */
        void *old = e->create(NULL);
        int i, owned = 0;
        e->set_param(old, "state", "v1 22 40");
        e->get_param(old, "s1", r[0], 64);
        e->get_param(old, "s5", r[1], 64);
        e->get_param(old, "level", r[2], 64);
        check(!strcmp(r[0], "1") && !strcmp(r[1], "1") && !strcmp(r[2], "40"),
              "a 1.2.5 v1 chunk still restores its level and routes");
        e->set_param(old, "source", "0");
        e->get_param(old, "s5", r[0], 64);
        check(!strcmp(r[0], "1"), "a SOURCE write after a v1 restore keeps the routes too");
        for (i = 0; i < TB_MAX; i++) if (atomic_load(&g_use[i])) owned = 1;
        check(!owned, "an inactive restore takes no decode ownership");
        e->destroy(old);
    }
    {
        /* A chunk that does not parse exactly is refused whole: the copy
         * keeps what it had. */
        void *stub = e->create(NULL);
        e->set_param(stub, "state", "T1 30 0 4");
        e->set_param(stub, "state", "T1 90 0 4 junk");
        e->set_param(stub, "state", "T1 90 0");
        e->set_param(stub, "state", "T2 90 0 4");
        e->set_param(stub, "state", "T1  90 0 4");
        e->set_param(stub, "state", "T1 190 0 4");
        e->get_param(stub, "level", r[0], 64);
        e->get_param(stub, "s2", r[1], 64);
        check(!strcmp(r[0], "30") && !strcmp(r[1], "1"),
              "a damaged T1 chunk is refused whole");
        e->destroy(stub);
    }
    {
        /* Sweep all 12 Bars entries through set_param -> get_param -> state save -> reload. */
        int ok = 1;
        for (int idx = 0; idx < CAP_BAR_COUNT; idx++) {
            void *a = e->create(NULL);
            void *b = e->create(NULL);
            char set_s[16], got_s[16], st_buf[64], rel_s[16];
            snprintf(set_s, sizeof set_s, "%d", idx);
            e->set_param(a, "cap_len", set_s);
            e->get_param(a, "cap_len", got_s, sizeof got_s);
            e->get_param(a, "state", st_buf, sizeof st_buf);
            e->set_param(b, "state", st_buf);
            /* Simulate host replaying default cap_len after chunk restore. */
            e->set_param(b, "cap_len", "3");
            e->get_param(b, "cap_len", rel_s, sizeof rel_s);
            if (strcmp(got_s, set_s) != 0 || strcmp(rel_s, set_s) != 0) ok = 0;
            e->destroy(a);
            e->destroy(b);
        }
        check(ok, "all 12 Bars steps round-trip through cap_len and state save/reload");
    }
    {
        /* Clock, arm, and a direct write must leave the row alone and write nothing. */
        void *rc = e->create(NULL);
        probe_t *rp = (probe_t *)rc;
        char arm_s[16];
        int16_t dummy[512];
        for (int i = 0; i < 256; i++) {
            dummy[i * 2] = (int16_t)(1000 + i);
            dummy[i * 2 + 1] = (int16_t)(-1000 - i);
        }
        e->set_param(rc, "level", "40");
        e->set_param(rc, "s5", "1");
        e->set_param(rc, "cap_dir", "/tmp/opfix-cap");
        e->set_param(rc, "cap_len", "0");
        e->set_param(rc, "cap_arm", "1");
        e->song_pos(rc, 0.0, 120.0, 1, 256);
        e->render(rc, dummy, 256);
        cap_audio(rp->cap, dummy, 256);
        cap_write(rp->cap, dummy, 32);
        e->set_param(rc, "cap_cancel", "1");
        e->set_param(rc, "cap_arm", "1");
        e->get_param(rc, "cap_arm", arm_s, sizeof arm_s);
        e->get_param(rc, "s5", r[0], 64);
        e->get_param(rc, "level", r[1], 64);
        check(!strcmp(arm_s, "0") && cap_code(rp->cap) == CAP_IDLE
              && cap_last_file(rp->cap)[0] == '\0',
              "arm, clock, and write leave no file and stay idle");
        check(!strcmp(r[0], "1") && !strcmp(r[1], "40"),
              "arm, clock, and write do not move the level or the routes");
        e->destroy(rc);
    }
    {
        /* Sync ms param: default 100, range 0..300, T3 save/reload, old chunks default to 100. */
        void *a = e->create(NULL);
        void *b = e->create(NULL);
        char buf[64], s1[16], s2[16];
        e->get_param(a, "cap_sync", s1, sizeof s1);
        check(!strcmp(s1, "100"), "cap_sync defaults to 100 ms");
        e->set_param(a, "cap_sync", "185");
        e->set_param(a, "cap_len", "5"); /* 6 bars */
        e->get_param(a, "state", buf, sizeof buf);
        check(!strncmp(buf, "T3 ", 3), "non-default cap_sync saves as T3 chunk");
        e->set_param(b, "state", buf);
        e->set_param(b, "cap_sync", "100"); /* stale host replay before audio */
        e->get_param(b, "cap_sync", s1, sizeof s1);
        e->get_param(b, "cap_len", s2, sizeof s2);
        check(!strcmp(s1, "185") && !strcmp(s2, "5"),
              "T3 chunk restores cap_sync and cap_len across stale replay");
        e->set_param(b, "state", "T3 80 0 1 4 110");
        e->get_param(b, "cap_sync", s1, sizeof s1);
        check(!strcmp(s1, "110"), "old T3 chunk with 110 ms still loads 110 ms");
        e->set_param(b, "state", "T1 80 0 1");
        e->get_param(b, "cap_sync", s1, sizeof s1);
        check(!strcmp(s1, "100"), "old T1 chunk defaults cap_sync to 100 ms");
        e->destroy(a);
        e->destroy(b);
    }

    {
        /* MPC buffer sizes, the way the wrapper calls the engine: song_pos gets the
         * real block, then render runs in 128-frame pieces. USB is delivered after
         * the block, which is the worst case on the audio thread. */
        void *lag = e->create(NULL);
        int16_t scratch[256];
        int pos = 128;
        uint32_t frac = 0;
        int blocks[4] = { 128, 192, 256, 512 };
        int wants[4] = { 256, 512, 512, 1024 };
        int i;
        for (i = 0; i < HEAR_CAP; i++) {
            int16_t v = (int16_t)(5000 + (i & 2047));
            source_store(i, 0, v, v);
        }
        atomic_store(&g_exited, 0);
        fake_reader();
        atomic_store(&g_w, 8000);
        e->set_param(lag, "active", "1");
        for (i = 0; i < 4; i++) {
            int dry0 = i ? test_clock().dry : 0;
            int behind, err;
            host_periods(e, lag, &pos, blocks[i], 36, 12, &frac, scratch);
            behind = spare();
            err = iabs(behind - test_clock().lag_target);
            snprintf(tmsg, sizeof tmsg,
                     "buffer %d keeps its spare (target %d, behind %d, dry %d)",
                     blocks[i], test_clock().lag_target, behind, (test_clock().dry - dry0));
            check(test_clock().lag_target == wants[i] && test_clock().dry == dry0 && err <= snap_distance(blocks[i]), tmsg);
        }
        {
            int behind;
            int dry0 = test_clock().dry;
            host_periods(e, lag, &pos, 256, 24, -1, &frac, scratch);
            e->song_pos(lag, 0.0, 120.0, 1, 128);
            wrapper_period(e, lag, &pos, 128, scratch);
            usb_write(host_dn(128, &frac));
            behind = spare();
            snprintf(tmsg, sizeof tmsg,
                     "256 -> 128 is back on the tight spare after one block (behind %d, target %d, dry %d)",
                     behind, test_clock().lag_target, test_clock().dry - dry0);
            check(test_clock().lag_target == 256 && test_clock().dry == dry0 && iabs(behind - 256) < 140, tmsg);
            host_periods(e, lag, &pos, 128, 16, 4, &frac, scratch);
            behind = spare();
            snprintf(tmsg, sizeof tmsg,
                     "256 -> 128 stays tight within 50 ms (behind %d, dry %d)",
                     behind, test_clock().dry - dry0);
            check(test_clock().dry == dry0 && iabs(behind - 256) < 140 && behind < 400, tmsg);
        }
        {
            int behind;
            int dry0;
            host_periods(e, lag, &pos, 128, 12, -1, &frac, scratch);
            dry0 = test_clock().dry;
            e->song_pos(lag, 0.0, 120.0, 1, 256);
            wrapper_period(e, lag, &pos, 256, scratch);
            usb_write(host_dn(256, &frac));
            behind = spare();
            snprintf(tmsg, sizeof tmsg,
                     "128 -> 256 takes the long spare without a dry read (behind %d, target %d, dry %d)",
                     behind, test_clock().lag_target, (test_clock().dry - dry0));
            check(test_clock().lag_target == 512 && test_clock().dry == dry0 && iabs(behind - 512) < 140, tmsg);
        }
        e->destroy(lag);
        atomic_store(&g_alive, 0);
    }
    {
        /* A far spare fades. The first sample stays on the wave we were playing,
         * and the read is on the target afterwards instead of walking there. */
        void *far = e->create(NULL);
        int16_t out[128];
        int i, before, across = 0, max_step = 0;
        uint32_t r0, moved;
        for (i = 0; i < HEAR_CAP; i++) {
            int16_t v = (int16_t)(4000 + i / 2);
            source_store(i, 0, v, v);
        }
        atomic_store(&g_exited, 0);
        fake_reader();
        atomic_store(&g_w, 6000);
        e->set_param(far, "active", "1");
        e->render(far, out, 32);
        before = out[62];
        r0 = test_clock().rpos;
        atomic_store(&g_w, test_clock().rpos + (uint32_t)test_clock().lag_target + 800u);
        e->render(far, out, 64);
        across = out[0] - before;
        if (across < 0) across = -across;
        for (i = 2; i < 128; i += 2) {
            int d = out[i] - out[i - 2];
            if (d < 0) d = -d;
            if (d > max_step) max_step = d;
        }
        moved = test_clock().rpos - r0;
        snprintf(tmsg, sizeof tmsg,
                 "a far spare fades onto the target (step %d, first %d, moved %u, behind %d)",
                 max_step, across, moved, spare());
        check(across <= 8 && max_step <= 40 && moved > 400 && iabs(spare() - test_clock().lag_target) < 160, tmsg);
        e->destroy(far);
        atomic_store(&g_alive, 0);
    }

    check_render_race(e);
    e->destroy(inst);
    printf("%s (%d failure%s)\n", failures ? "FAILED" : "ALL PASSED", failures, failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}
