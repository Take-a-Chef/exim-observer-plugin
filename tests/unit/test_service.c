/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The worker must recover from a full disk without manual cleanup of its own files. */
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
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static const struct rlimit no_space = {0, RLIM_INFINITY};
static const struct rlimit space = {RLIM_INFINITY, RLIM_INFINITY};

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
    (void)unlinkat(dir, "submit.sock", 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        assert(setrlimit(RLIMIT_FSIZE, limit) == 0);
        _exit(observer_forward(path, "/nonexistent/agent.sock", true, false));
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

int main(void) {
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
    submit(path);
    wait_for(dir, "wal-00000000000000000001");
    stop(pid);

    static const char *const files[] = {"server_id",  "sequence",    "events.status",
                                        "events.tmp", "submit.sock", "wal-00000000000000000001"};
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); ++i)
        (void)unlinkat(dir, files[i], 0);
    assert(close(dir) == 0 && rmdir(path) == 0);
    puts("worker recovery after failed writes passed");
    return 0;
}
