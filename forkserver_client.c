/*
 * forkserver_client.c — see forkserver_client.h for documentation.
 */

#include "forkserver_client.h"
#include "constant.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <stdint.h>

/* Read exactly n bytes from fd. Returns 1=ok, 0=EOF, -1=error. */
static int read_exact(int fd, void *buf, size_t n){
    size_t off = 0;
    while (off < n){
        ssize_t r = read(fd, (char *)buf + off, n - off);
        if (r == 0) return 0;          /* EOF */
        if (r < 0){
            if (errno == EINTR) continue;
            return -1;
        }
        off += (size_t)r;
    }
    return 1;
}

/* Write exactly n bytes to fd. Returns 0=ok, -1=error. */
static int write_exact(int fd, const void *buf, size_t n){
    size_t off = 0;
    while (off < n){
        ssize_t w = write(fd, (const char *)buf + off, n - off);
        if (w < 0){
            if (errno == EINTR) continue;
            return -1;
        }
        off += (size_t)w;
    }
    return 0;
}

int fsrv_client_start(FsrvClient *c, const char *showmap_path,
                      const char *target_path, int timeout_ms){
    if (!c || !showmap_path || !target_path)
        return -1;
    memset(c, 0, sizeof(*c));

    int pipe_to[2] = { -1, -1 };    /* parent writes → child stdin  */
    int pipe_from[2] = { -1, -1 };  /* child stdout → parent reads  */

    if (pipe(pipe_to) != 0)  return -1;
    if (pipe(pipe_from) != 0){
        close(pipe_to[0]); close(pipe_to[1]);
        return -1;
    }

    char timeout_str[16];
    snprintf(timeout_str, sizeof(timeout_str), "%d", timeout_ms);

    pid_t pid = fork();
    if (pid < 0){
        close(pipe_to[0]); close(pipe_to[1]);
        close(pipe_from[0]); close(pipe_from[1]);
        return -1;
    }

    if (pid == 0){
        /* Child: exec afl-showmap -P -r -t <timeout> -- <target> @@ */
        dup2(pipe_to[0], STDIN_FILENO);
        dup2(pipe_from[1], STDOUT_FILENO);
        /* Redirect stderr to /dev/null to suppress showmap messages. */
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) dup2(devnull, STDERR_FILENO);

        close(pipe_to[0]); close(pipe_to[1]);
        close(pipe_from[0]); close(pipe_from[1]);

        /* Suppress ALL AFL++ output that would pollute the pipe (stdout). */
        setenv("AFL_QUIET", "1", 1);
        unsetenv("AFL_DEBUG");

        execl(showmap_path, "afl-showmap",
              "-P", "-r", "-t", timeout_str,
              "--", target_path, "@@", (char *)NULL);
        /* If exec fails, exit immediately. */
        _exit(127);
    }

    /* Parent */
    close(pipe_to[0]);
    close(pipe_from[1]);

    c->pid = pid;
    c->to_fd = pipe_to[1];
    c->from_fd = pipe_from[0];
    c->active = 1;

    /* Wait for the showmap child to signal readiness (4-byte magic).
       This ensures fork-server initialization is complete and any setup
       output has been flushed before we send the first request frame. */
    uint32_t ready = 0;
    int rr = read_exact(c->from_fd, &ready, 4);
    if (rr <= 0 || ready != 0x504F5245){
        fprintf(stderr, "[fsrv_client] showmap not ready (rr=%d magic=0x%x)\n",
                rr, ready);
        c->active = 0;
        close(c->to_fd); close(c->from_fd);
        return -1;
    }
    /* Wait briefly for the fork server to initialize. The first response
       will only come after the first request, so we just verify the child
       didn't immediately die. */
    return 0;
}

int fsrv_client_exec(FsrvClient *c, const void *input, size_t len,
                     MapCoverage **cov_out, int *crashed){
    if (!c || !c->active || !cov_out)
        return -1;
    *cov_out = NULL;
    if (crashed) *crashed = 0;

    /* Write request frame: [u32 len][data] */
    uint32_t len32 = (uint32_t)len;
    if (write_exact(c->to_fd, &len32, 4) != 0) goto dead;
    if (len > 0){
        if (write_exact(c->to_fd, input, len) != 0) goto dead;
    }

    /* Read response header: [u32 status][u32 edge_count] */
    uint32_t status = 0, edge_count = 0;
    int rr = read_exact(c->from_fd, &status, 4);
    if (rr <= 0) goto dead;
    if (read_exact(c->from_fd, &edge_count, 4) <= 0) goto dead;

    if (crashed)
        *crashed = (status == 1 || status == 2);

    /* Read edge tuples: edge_count × (u32 edge_id, u32 hit_count) */
    MapCoverage *cov = map_coverage_create(DEFAULT_TABLE_SIZE);
    if (!cov) return -1;

    for (uint32_t i = 0; i < edge_count; i++){
        uint32_t edge_id = 0, hit = 0;
        if (read_exact(c->from_fd, &edge_id, 4) <= 0){
            map_coverage_free(cov);
            goto dead;
        }
        if (read_exact(c->from_fd, &hit, 4) <= 0){
            map_coverage_free(cov);
            goto dead;
        }
        map_coverage_add_edge(cov, edge_id, hit);
    }

    *cov_out = cov;
    return 0;

dead:
    /* showmap child died; mark inactive. */
    c->active = 0;
    return -1;
}

void fsrv_client_stop(FsrvClient *c){
    if (!c || !c->active)
        return;
    /* Send EOF frame (len=0). */
    uint32_t zero = 0;
    write_exact(c->to_fd, &zero, 4);
    close(c->to_fd);
    close(c->from_fd);
    /* Wait for child to exit. */
    int status = 0;
    waitpid(c->pid, &status, 0);
    c->active = 0;
}
