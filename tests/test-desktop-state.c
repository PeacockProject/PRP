// Host regression tests for prp_desktop_state.c (prpd state file parsing,
// marker freshness and task.lock probing). Compiled and run by
// test-desktop-state.sh.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../gui/prp_desktop_state.h"

static int g_pass, g_fail;

static void ok(const char *what) {
    g_pass++;
    (void)what;
}

static void bad(const char *what, const char *detail) {
    g_fail++;
    fprintf(stderr, "FAIL: %s (%s)\n", what, detail ? detail : "");
}

static void expect_str(const char *what, const char *want, const char *got) {
    if(got && strcmp(want, got) == 0) ok(what);
    else bad(what, got ? got : "(null)");
}

static void expect_int(const char *what, int want, int got) {
    if(want == got) ok(what);
    else {
        char buf[64];
        snprintf(buf, sizeof(buf), "want %d got %d", want, got);
        bad(what, buf);
    }
}

static void expect_bool(const char *what, int want, int got) {
    if((want != 0) == (got != 0)) ok(what);
    else bad(what, want ? "want true" : "want false");
}

static void write_file(const char *dir, const char *name, const char *text) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *f = fopen(path, "w");
    if(!f) {
        perror(path);
        exit(2);
    }
    fputs(text, f);
    fclose(f);
}

static void unlink_join(const char *dir, const char *name) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    unlink(path);
}

static void test_parser(void) {
    prp_desktop_snapshot_t s;
    const char *json =
        "{\"desktop\":true,\"sessionId\":\"s-7f3a\",\"updatedAt\":1712345678,"
        "\"deviceName\":\"Xiaomi Mi A2 Lite\",\"codename\":\"xiaomi-daisy\","
        "\"activeTask\":{\"id\":\"t3\",\"kind\":\"install\",\"state\":\"running\","
        "\"step\":2,\"stepTotal\":6,\"title\":\"Resolving \\\"packages\\\" \\u00e9\","
        "\"percent\":42,\"startedAt\":1712345600},"
        "\"lastResult\":{\"taskId\":\"t2\",\"kind\":\"flavor\",\"state\":\"done\"}}";
    prp_desktop_parse_state_json(json, &s);
    expect_bool("activeTask object sets task_active", 1, s.task_active);
    expect_str("task id parsed", "t3", s.task_id);
    expect_str("task kind parsed", "install", s.task_kind);
    expect_str("task state parsed", "running", s.task_state);
    expect_str("task title unescaped", "Resolving \"packages\" \xc3\xa9", s.task_title);
    expect_int("task step", 2, s.task_step);
    expect_int("task stepTotal", 6, s.task_step_total);
    expect_int("task percent", 42, s.task_percent);
    expect_str("deviceName parsed", "Xiaomi Mi A2 Lite", s.device_name);
    expect_str("codename parsed", "xiaomi-daisy", s.codename);
    expect_str("sessionId parsed", "s-7f3a", s.session_id);

    // activeTask:null means no task even if lastResult is populated.
    const char *idle =
        "{\"desktop\":true,\"sessionId\":null,\"deviceName\":\"Phone\","
        "\"activeTask\":null,\"lastResult\":{\"taskId\":\"t1\",\"state\":\"done\"}}";
    prp_desktop_parse_state_json(idle, &s);
    expect_bool("null activeTask clears task_active", 0, s.task_active);
    expect_str("idle deviceName", "Phone", s.device_name);
    expect_int("percent clamped/zero when no task", 0, s.task_percent);

    // Percent out of range is clamped; key lookup ignores nested names.
    const char *clamp =
        "{\"desktop\":true,\"deviceName\":\"Top\","
        "\"activeTask\":{\"id\":\"t9\",\"kind\":\"install\",\"state\":\"running\","
        "\"step\":3,\"stepTotal\":6,\"title\":\"Installing\",\"percent\":250}}";
    prp_desktop_parse_state_json(clamp, &s);
    expect_int("percent clamped to 100", 100, s.task_percent);
    expect_str("top-level deviceName not shadowed", "Top", s.device_name);

    // Empty / malformed input must not crash and yields zeros.
    prp_desktop_parse_state_json("", &s);
    expect_bool("empty json task inactive", 0, s.task_active);
    prp_desktop_parse_state_json("{\"activeTask\":", &s);
    expect_bool("truncated json task inactive", 0, s.task_active);
}

int main(void) {
    const char *base = getenv("TMPDIR");
    if(!base || !*base) base = "/tmp";
    char templ[512];
    snprintf(templ, sizeof(templ), "%s/prp-desktop-state-test.XXXXXX", base);
    char *dir = mkdtemp(templ);
    if(!dir) {
        perror("mkdtemp");
        return 2;
    }

    test_parser();

    // Missing files: disconnected, no task.
    prp_desktop_snapshot_t s;
    expect_int("missing dir not connected", 0, prp_desktop_read_state(dir, &s));
    expect_bool("missing dir task inactive", 0, s.task_active);

    // State with active task, no marker: disconnected, task active.
    write_file(dir, "state",
        "{\"desktop\":false,\"sessionId\":null,\"deviceName\":\"Daisy\",\"codename\":\"daisy\","
        "\"activeTask\":{\"id\":\"t1\",\"kind\":\"install\",\"state\":\"running\","
        "\"step\":4,\"stepTotal\":6,\"title\":\"Installing the system\",\"percent\":67}}");
    expect_int("marker missing => disconnected", 0, prp_desktop_read_state(dir, &s));
    expect_bool("task active without marker", 1, s.task_active);
    expect_str("title from state file", "Installing the system", s.task_title);
    expect_int("percent from state file", 67, s.task_percent);

    // Marker present and fresh => connected.
    write_file(dir, "desktop", "s-1234 1712345678\n");
    expect_int("fresh marker => connected", 1, prp_desktop_read_state(dir, &s));
    expect_bool("connected snapshot flag", 1, s.desktop_connected);

    // Stale marker (older than the lease slack) => disconnected.
    char mpath[512];
    snprintf(mpath, sizeof(mpath), "%s/desktop", dir);
    struct timespec times[2];
    times[0].tv_sec = time(NULL) - 3600;
    times[0].tv_nsec = 0;
    times[1] = times[0];
    if(utimensat(AT_FDCWD, mpath, times, 0) != 0) {
        perror("utimensat");
        return 2;
    }
    expect_int("stale marker => disconnected", 0, prp_desktop_read_state(dir, &s));
    expect_bool("stale marker flag cleared", 0, s.desktop_connected);
    unlink_join(dir, "desktop");

    // task.lock probe: unlocked when nobody holds it, held while a child has flock.
    expect_bool("task.lock absent => not held", 0, prp_desktop_task_lock_held(dir));
    char lpath[512];
    snprintf(lpath, sizeof(lpath), "%s/task.lock", dir);
    int lfd = open(lpath, O_CREAT | O_RDWR, 0600);
    if(lfd < 0) {
        perror("open task.lock");
        return 2;
    }
    close(lfd);
    expect_bool("unheld task.lock => not held", 0, prp_desktop_task_lock_held(dir));

    int pfd[2];
    if(pipe(pfd) != 0) return 2;
    pid_t pid = fork();
    if(pid == 0) {
        close(pfd[0]);
        int fd = open(lpath, O_RDWR);
        if(fd < 0) _exit(3);
        if(flock(fd, LOCK_EX) != 0) _exit(4);
        char c = 'x';
        (void)write(pfd[1], &c, 1);
        for(;;) pause();
    }
    close(pfd[1]);
    char c = 0;
    if(read(pfd[0], &c, 1) != 1) {
        fprintf(stderr, "lock child failed\n");
        return 2;
    }
    close(pfd[0]);
    expect_bool("child-held task.lock => held", 1, prp_desktop_task_lock_held(dir));
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    expect_bool("released task.lock => not held", 0, prp_desktop_task_lock_held(dir));

    // PRP_STATE_DIR env fallback and explicit override.
    setenv("PRP_STATE_DIR", dir, 1);
    expect_str("state dir env fallback", dir, prp_desktop_state_dir(NULL));
    expect_str("state dir explicit override", "/tmp/elsewhere", prp_desktop_state_dir("/tmp/elsewhere"));
    unsetenv("PRP_STATE_DIR");
    expect_str("state dir default", "/run/prpd", prp_desktop_state_dir(NULL));

    unlink_join(dir, "state");
    unlink_join(dir, "task.lock");
    rmdir(dir);

    printf("\ndesktop-state tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
