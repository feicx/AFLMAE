#ifndef AFLMAE_FORKSERVER_CLIENT_H
#define AFLMAE_FORKSERVER_CLIENT_H

/*
 * forkserver_client.h / forkserver_client.c
 *
 * Persistent fork-server client for AFLMAE.
 *
 * Spawns ONE afl-showmap child in -P (pipe) mode, then feeds every candidate
 * input to it over a bidirectional pipe. The fork server inside showmap is
 * started once and reused for all inputs, eliminating the per-system()-call
 * overhead of shell fork/exec + shm init + forkserver handshake + teardown.
 *
 * This replaces the previous pattern of calling
 *   system("./afl-showmap -t 1000 -i seeds/ -r -o results -- ./target @@")
 * for every batch of candidates.
 *
 * Frame protocol (binary, little-endian, matching afl-showmap.c -P mode):
 *   Request:  [u32 len][len bytes data]   (len=0 → graceful close)
 *   Response: [u32 status][u32 edge_count][edge_count × (u32 edge_id, u32 hit)]
 *
 *   status: 0=ok, 1=crash, 2=timeout, 3=error
 */

#include "map_analyzer.h"

#include <stddef.h>
#include <sys/types.h>

typedef struct {
    pid_t pid;       /* showmap child PID (0 if not started) */
    int   to_fd;     /* write requests here (showmap stdin)  */
    int   from_fd;   /* read responses here (showmap stdout) */
    int   active;    /* 1 if the child is running            */
} FsrvClient;

/*
 * Start a persistent afl-showmap child in pipe mode.
 *
 *   showmap_path  - path to the AFLMAE-adapted afl-showmap binary
 *   target_path   - path to the instrumented target binary
 *   timeout_ms    - per-input execution timeout (ms)
 *
 * Returns 0 on success, -1 on failure (caller should fall back to system()).
 */
int  fsrv_client_start(FsrvClient *c, const char *showmap_path,
                       const char *target_path, int timeout_ms);

/*
 * Execute one input on the persistent fork server.
 *
 *   c       - the client (must be started)
 *   input   - input bytes
 *   len     - input length
 *   cov_out - receives a newly allocated MapCoverage (caller frees with
 *             map_coverage_free); NULL on error/timeout
 *   crashed - receives 1 if the input crashed/timed out, 0 otherwise
 *
 * Returns 0 on success, -1 if the showmap child died (caller should restart
 * or fall back to system()).
 */
int  fsrv_client_exec(FsrvClient *c, const void *input, size_t len,
                      MapCoverage **cov_out, int *crashed);

/*
 * Gracefully shut down the showmap child (send EOF frame, waitpid).
 */
void fsrv_client_stop(FsrvClient *c);

#endif /* AFLMAE_FORKSERVER_CLIENT_H */
