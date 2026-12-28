/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The worker must recover without help from a full disk, a lack of descriptors or a clock step. */
#ifdef NDEBUG
#error "tests require assertions"
#endif
#include "service.h"
#include <assert.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static const struct rlimit no_space = {0, RLIM_INFINITY};
static const struct rlimit space = {RLIM_INFINITY, RLIM_INFINITY};

/* The worker's wall clock is this many seconds away from the real one. */
static _Atomic(time_t) *clock_step;

time_t time(time_t *result) {
    struct timespec now;
    assert(clock_gettime(CLOCK_REALTIME, &now) == 0);
    const time_t seconds = now.tv_sec + *clock_step;
    if (result)
        *result = seconds;
    return seconds;
}

static void provision(int dir, const char *name, const char *value) {
    int fd = openat(dir, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    assert(fd >= 0 && write(fd, value, strlen(value)) == (ssize_t)strlen(value));
    assert(close(fd) == 0);
}

static bool present(int dir, const char *name) {
    struct stat st;
    return fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) == 0;
}

static void wait_for(int dir, const char *name) {
    for (int i = 0; i < 500 && !present(dir, name); ++i)
        (void)usleep(10000);
    assert(present(dir, name));
}

static pid_t start(int dir, const char *path, const struct rlimit *limit) {
    char agent[64];
    assert(snprintf(agent, sizeof(agent), "%s/agent.sock", path) < (int)sizeof(agent));
    (void)unlinkat(dir, "submit.sock", 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        assert(setrlimit(RLIMIT_FSIZE, limit) == 0);
        _exit(observer_forward(path, agent, true, false));
    }
    wait_for(dir, "submit.sock");
    return pid;
}

static void submit(const char *path) {
    /* The socket appears between bind and listen. */
    bool sent = false;
    for (int i = 0; i < 500 && !sent; ++i) {
        sent =
            observer_submit(path, geteuid(), "msg:complete", "1abcde-012345-AB", NULL, NULL, NULL);
        if (!sent)
            (void)usleep(10000);
    }
    assert(sent);
}

static void stop(pid_t pid) {
    int status;
    assert(kill(pid, SIGTERM) == 0 && waitpid(pid, &status, 0) == pid);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);
}

static double cpu_seconds(pid_t pid) {
    clockid_t clock;
    struct timespec used;
    assert(clock_getcpuclockid(pid, &clock) == 0 && clock_gettime(clock, &used) == 0);
    return (double)used.tv_sec + (double)used.tv_nsec / 1e9;
}

/* A connection that cannot be accepted yet must wait without using the processor. */
static void test_no_descriptors(int dir, const char *path, pid_t pid) {
    struct rlimit files;
    assert(prlimit(pid, RLIMIT_NOFILE, NULL, &files) == 0);
    const struct rlimit none = {1, files.rlim_max};
    assert(prlimit(pid, RLIMIT_NOFILE, &none, NULL) == 0);
    submit(path);
    const double before = cpu_seconds(pid);
    (void)usleep(500000);
    assert(cpu_seconds(pid) - before < 0.05);
    assert(prlimit(pid, RLIMIT_NOFILE, &files, NULL) == 0);
    wait_for(dir, "wal-00000000000000000001");
}

/* The next attempt must not wait for the wall clock to catch up. */
static void test_clock_step(const char *path) {
    *clock_step = -3600;
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    assert(snprintf(address.sun_path, sizeof(address.sun_path), "%s/agent.sock", path) > 0);
    int agent = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    assert(agent >= 0);
    assert(bind(agent, (const struct sockaddr *)&address, sizeof(address)) == 0);
    assert(listen(agent, 4) == 0);
    assert(observer_readable(agent, 10000));
    assert(close(agent) == 0);
}

int main(void) {
    clock_step =
        mmap(NULL, sizeof(*clock_step), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(clock_step != MAP_FAILED);
    char path[] = "/tmp/exim-observer-XXXXXX";
    assert(mkdtemp(path));
    int dir = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    assert(dir >= 0);
    provision(dir, "server_id", "unit\n");
    provision(dir, "sequence", "0\n");
    /* The limit then fails writes with EFBIG, like ENOSPC on a full disk. */
    const sighandler_t previous = signal(SIGXFSZ, SIG_IGN);
    assert(previous != SIG_ERR);

    pid_t pid = start(dir, path, &no_space);
    (void)usleep(100000);
    assert(!present(dir, "events.status"));
    assert(prlimit(pid, RLIMIT_FSIZE, &space, NULL) == 0);
    wait_for(dir, "events.status");
    stop(pid);

    pid = start(dir, path, &no_space);
    submit(path);
    int status;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 1);
    assert(!present(dir, "sequence.new"));

    pid = start(dir, path, &space);
    test_no_descriptors(dir, path, pid);
    test_clock_step(path);
    stop(pid);

    static const char *const files[] = {
        "server_id",   "sequence",   "events.status",           "events.tmp",
        "submit.sock", "agent.sock", "wal-00000000000000000001"};
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); ++i)
        (void)unlinkat(dir, files[i], 0);
    assert(close(dir) == 0 && rmdir(path) == 0);
    puts("worker recovery after failed writes, missing descriptors and a clock step passed");
    return 0;
}
