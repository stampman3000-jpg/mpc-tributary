/* The cap_* slots stay addressable. They must not arm or write a file.
 * No USB and no MPC. Compiles with test/run.sh.
 */
#include "../src/capture.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failures = 0;

static void check(int ok, const char *what) {
    printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) failures++;
}

static int dir_empty(const char *path) {
    DIR *d = opendir(path);
    struct dirent *e;
    int n = 0;
    if (!d) return 0;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) n++;
    }
    closedir(d);
    return n == 0;
}

int main(void) {
    char dir[] = "/tmp/tributary-inert-XXXXXX";
    char status[64], path[256];
    int16_t buf[512];
    int skip = 9, keep = 9;
    cap_time_t t;
    cap_t *c;
    if (!mkdtemp(dir)) {
        perror("mkdtemp");
        return 2;
    }
    c = cap_create("/media/EOS_DIGITAL/VST2 Plugins/example - VST - Tributary");
    check(c != NULL, "a copy can be created");
    cap_set_override(c, dir);
    cap_set_cb_socket(c, "/tmp/tributary-no-such-socket");
    cap_set_require_cb(c, 1);
    check(cap_arm(c) == 0 && !cap_arm_on(c) && cap_code(c) == CAP_IDLE,
          "arm does not start a take");
    check(!cap_cb_connected(c), "no socket is opened");
    memset(&t, 0, sizeof t);
    t.ppq = 0.0;
    t.bpm = 120.0;
    t.numer = 4;
    t.denom = 4;
    t.bar_start = 0.0;
    t.playing = 1;
    t.frames = 256;
    cap_transport(c, &t);
    memset(buf, 1, sizeof buf);
    cap_audio(c, buf, 256);
    cap_note_source(c, buf, 256, 512);
    cap_take_span(c, 256, &skip, &keep);
    check(skip == 0 && keep == 0, "a block contributes no samples");
    cap_write(c, buf, 256);
    cap_cancel(c);
    cap_status(c, status, sizeof status);
    cap_path(c, path, sizeof path);
    check(status[0] == '\0' && path[0] == '\0', "status and path stay blank");
    check(cap_last_file(c)[0] == '\0' && dir_empty(dir), "nothing is written");
    cap_destroy(c);
    rmdir(dir);
    printf("%s (%d failure%s)\n", failures ? "FAILED" : "ALL PASSED",
           failures, failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}
