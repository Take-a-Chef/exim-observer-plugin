/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The worker must cope with a full disk, a lack of descriptors, a burst of events, a clock step
 * and an agent that closes the session. */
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
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static const struct rlimit no_space = {0, RLIM_INFINITY};
static const struct rlimit space = {RLIM_INFINITY, RLIM_INFINITY};
enum { BURST = 200 };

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

static void record_name(char name[32], int sequence) {
    assert(snprintf(name, 32, "wal-%020d", sequence) == 24);
}

static pid_t start(int dir, const char *path, const struct rlimit *limit, bool durable) {
    char agent[64];
    assert(snprintf(agent, sizeof(agent), "%s/agent.sock", path) < (int)sizeof(agent));
    (void)unlinkat(dir, "submit.sock", 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        /* A failed assertion must not leave the worker behind. */
        assert(prctl(PR_SET_PDEATHSIG, SIGKILL) == 0);
        assert(setrlimit(RLIMIT_FSIZE, limit) == 0);
        _exit(observer_forward(path, agent, durable, false));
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

/* A message has one event per recipient, and Exim sends them faster than the worker syncs them. */
static void test_burst(int dir, const char *path, pid_t pid) {
    int status;
    assert(kill(pid, SIGSTOP) == 0 && waitpid(pid, &status, WUNTRACED) == pid);
    assert(WIFSTOPPED(status));
    for (int i = 0; i < BURST; ++i)
        assert(observer_submit(path, geteuid(), "msg:recipient", "1abcde-012345-AB", NULL, NULL,
                               NULL));
    assert(kill(pid, SIGCONT) == 0);
    for (int i = 0; i < BURST; ++i) {
        char name[32];
        record_name(name, 2 + i);
        wait_for(dir, name);
    }
}

static int listen_agent(const char *path) {
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    assert(snprintf(address.sun_path, sizeof(address.sun_path), "%s/agent.sock", path) > 0);
    int agent = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    assert(agent >= 0);
    assert(bind(agent, (const struct sockaddr *)&address, sizeof(address)) == 0);
    assert(listen(agent, 4) == 0);
    return agent;
}

/* The next attempt must not wait for the wall clock to catch up. */
static void test_clock_step(int dir, const char *path) {
    *clock_step = -3600;
    int agent = listen_agent(path);
    assert(observer_readable(agent, 10000));
    assert(close(agent) == 0 && unlinkat(dir, "agent.sock", 0) == 0);
}

/* Accept the next session with every capability that the worker offers. */
static int accept_session(int agent) {
    uint8_t wire[EXOB_MAX_FRAME];
    exob_frame hello;
    assert(observer_readable(agent, 10000));
    int peer = accept4(agent, NULL, NULL, SOCK_CLOEXEC);
    assert(peer >= 0 && observer_readable(peer, 10000));
    assert(observer_receive(peer, wire, sizeof(wire), &hello) == EXOB_ERROR_OK);
    const exob_field *offered = observer_field(&hello, EXOB_FIELD_CAPABILITIES);
    assert(hello.type == EXOB_MSG_HELLO && offered);
    const uint8_t version[] = {EXOB_MAJOR, EXOB_MINOR};
    const exob_frame ack = {.version = {EXOB_MAJOR, EXOB_MINOR},
                            .type = EXOB_MSG_HELLO_ACK,
                            .field_count = 2,
                            .fields = {{EXOB_FIELD_SELECTED_VERSION, 2, version}, *offered}};
    assert(observer_send(peer, &ack));
    return peer;
}

/* An agent closes the sessions that are idle. No event may be lost for that. */
static void test_closed_session(int dir, const char *path) {
    int agent = listen_agent(path);
    pid_t pid = start(dir, path, &space, false);
    for (int i = 0; i < 2; ++i) {
        submit(path);
        int peer = accept_session(agent);
        uint8_t wire[EXOB_MAX_FRAME];
        exob_frame event;
        assert(observer_readable(peer, 10000));
        assert(observer_receive(peer, wire, sizeof(wire), &event) == EXOB_ERROR_OK);
        assert(event.type == EXOB_MSG_NATIVE_EVENT);
        assert(close(peer) == 0);
    }
    assert(close(agent) == 0);
    stop(pid);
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

    pid_t pid = start(dir, path, &no_space, true);
    (void)usleep(100000);
    assert(!present(dir, "events.status"));
    assert(prlimit(pid, RLIMIT_FSIZE, &space, NULL) == 0);
    wait_for(dir, "events.status");
    stop(pid);

    pid = start(dir, path, &no_space, true);
    submit(path);
    int status;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 1);
    assert(!present(dir, "sequence.new"));

    pid = start(dir, path, &space, true);
    test_no_descriptors(dir, path, pid);
    test_burst(dir, path, pid);
    test_clock_step(dir, path);
    stop(pid);
    for (int i = 0; i < BURST + 1; ++i) {
        char name[32];
        record_name(name, 1 + i);
        assert(unlinkat(dir, name, 0) == 0);
    }
    test_closed_session(dir, path);

    static const char *const files[] = {"server_id",  "sequence",    "events.status",
                                        "events.tmp", "submit.sock", "agent.sock"};
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); ++i)
        (void)unlinkat(dir, files[i], 0);
    assert(close(dir) == 0 && rmdir(path) == 0);
    puts("full disk, descriptor, burst, clock step and closed session tests passed");
    return 0;
}
