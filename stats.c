/*
 * stats.c — see stats.h for documentation.
 *
 * Implementation notes:
 *  - Wall-clock timing uses clock_gettime(CLOCK_MONOTONIC) when available
 *    (Linux), otherwise falls back to clock()/CLOCKS_PER_SEC. Phase timing is
 *    accumulated as seconds in a double so repeated calls simply add up.
 *  - Peak RSS is read via getrusage(RUSAGE_SELF) on POSIX (Linux reports
 *    ru_maxrss in KB). A no-op fallback is used on non-POSIX builds so the
 *    module still compiles for the Windows debug build.
 *  - The module allocates one internal struct at statsInit(). Every public
 *    function tolerates a NULL state (uninitialized) by returning early, so
 *    call sites in the fuzzing loop never need to guard.
 */

#include "stats.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(__unix__) || defined(__linux__) || defined(__APPLE__)
  #include <sys/time.h>
  #include <sys/resource.h>
  #define AFLMAE_HAVE_GETRUSAGE 1
  #define AFLMAE_HAVE_CLOCK_GETTIME 1
#else
  #define AFLMAE_HAVE_GETRUSAGE 0
  #if defined(_POSIX_C_SOURCE) && _POSIX_C_SOURCE >= 199309L
    #define AFLMAE_HAVE_CLOCK_GETTIME 1
  #else
    #define AFLMAE_HAVE_CLOCK_GETTIME 0
  #endif
#endif

typedef struct {
    int active; /* nesting guard: 0 = not currently timing */
    double accumulated_sec;
} PhaseSlot;

typedef struct {
    int initialized;
    double start_wall_sec;   /* statsInit time */
    double last_coverage_sec;

    /* counters */
    long target_execs;
    long candidate_total;
    long candidate_executed;
    long candidate_valid;
    long candidate_admitted;
    long new_edge_candidates;
    long crashes;
    long pr_invocations;
    long double_seed_ops;
    long scanner_calls;
    long parser_calls;
    long gsd_calls;
    long dl_calls;
    long generator_calls;
    long partner_select_calls;

    /* peak memory (KB) */
    long peak_rss_kb;

    /* coverage time series */
    char *ts_path;          /* malloc'd, may be NULL */
    FILE *ts_fp;            /* kept open for append, may be NULL */
    char *scheduler_dir;
    FILE *edge_fp;
    FILE *task_fp;
    int   ts_count;

    PhaseSlot phase[STATS_PHASE_COUNT];
} StatsState;

static StatsState g_stats;

static void join_path(char *buf, size_t bufsz, const char *dir, const char *name);

/* ----- time helpers ----- */

static double now_wall_sec(void){
#if AFLMAE_HAVE_CLOCK_GETTIME
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
#else
    return (double)clock() / (double)CLOCKS_PER_SEC;
#endif
}

/* ----- lifecycle ----- */

int statsInit(void){
    if (g_stats.initialized)
        return 0;
    memset(&g_stats, 0, sizeof(g_stats));
    g_stats.start_wall_sec = now_wall_sec();
    g_stats.last_coverage_sec = g_stats.start_wall_sec;
    g_stats.initialized = 1;
    statsPollPeakRSS();
    return 0;
}

void statsFree(void){
    if (!g_stats.initialized) return;
    if (g_stats.ts_fp){
        fflush(g_stats.ts_fp);
        fclose(g_stats.ts_fp);
        g_stats.ts_fp = NULL;
    }
    if (g_stats.ts_path){
        free(g_stats.ts_path);
        g_stats.ts_path = NULL;
    }
    if (g_stats.edge_fp) fclose(g_stats.edge_fp);
    if (g_stats.task_fp) fclose(g_stats.task_fp);
    free(g_stats.scheduler_dir);
    g_stats.edge_fp = g_stats.task_fp = NULL;
    g_stats.scheduler_dir = NULL;
    /* keep initialized flag so late callers no-op rather than crash */
}

void statsSetTimeSeriesPath(const char *path){
    if (!g_stats.initialized || !path) return;
    if (g_stats.ts_fp){ fclose(g_stats.ts_fp); g_stats.ts_fp = NULL; }
    if (g_stats.ts_path){ free(g_stats.ts_path); g_stats.ts_path = NULL; }
    g_stats.ts_path = strdup(path);
    if (g_stats.ts_path){
        g_stats.ts_fp = fopen(g_stats.ts_path, "w");
        if (g_stats.ts_fp){
            fprintf(g_stats.ts_fp, "elapsed_sec,unique_edges,corpus_size,total_execs,peak_rss_kb\n");
            fflush(g_stats.ts_fp);
        }
    }
}

void statsSetSchedulerLogDir(const char *out_dir){
    char edge[1024], task[1024];
    if (!g_stats.initialized || !out_dir) return;
    free(g_stats.scheduler_dir);
    g_stats.scheduler_dir = strdup(out_dir);
    join_path(edge, sizeof(edge), out_dir, "interaction_edges.csv");
    join_path(task, sizeof(task), out_dir, "tasks.csv");
    g_stats.edge_fp = fopen(edge, "w");
    g_stats.task_fp = fopen(task, "w");
    if (g_stats.edge_fp)
        fprintf(g_stats.edge_fp, "round,quantum,phase,teacher_id,apprentice_id,source,fresh,hist,eligible,predicted,t_min,t_sum,b_r\n");
    if (g_stats.task_fp)
        fprintf(g_stats.task_fp, "task_index,quantum,phase,teacher_id,apprentice_id,source,feedback_ran,productive,teach_edges,teach_admissions,teach_candidates,teach_bridge,teach_wall_sec,feedback_edges,feedback_admissions,feedback_candidates,feedback_bridge,feedback_wall_sec\n");
}

void statsRecordInteractionEdge(int round, long quantum, const char *phase,
                                unsigned long teacher_id, unsigned long apprentice_id,
                                const char *source, int fresh, int history,
                                int eligible, int predicted, double migration_min,
                                double migration_sum, double complement){
    if (!g_stats.edge_fp) return;
    fprintf(g_stats.edge_fp, "%d,%ld,%s,%lu,%lu,%s,%d,%d,%d,%d,%.6f,%.6f,%.6f\n",
            round, quantum, phase ? phase : "UNKNOWN", teacher_id, apprentice_id,
            source ? source : "UNKNOWN", fresh, history, eligible, predicted,
            migration_min, migration_sum, complement);
    fflush(g_stats.edge_fp);
}

void statsRecordTask(long task_index, long quantum, const char *phase,
                     unsigned long teacher_id, unsigned long apprentice_id,
                     const char *source, int feedback_ran, int productive,
                     int teach_edges, int teach_admissions, int teach_candidates,
                     int teach_bridge, double teach_wall,
                     int feedback_edges, int feedback_admissions,
                     int feedback_candidates, int feedback_bridge,
                     double feedback_wall){
    if (!g_stats.task_fp) return;
    fprintf(g_stats.task_fp, "%ld,%ld,%s,%lu,%lu,%s,%d,%d,%d,%d,%d,%d,%.6f,%d,%d,%d,%d,%.6f\n",
            task_index, quantum, phase ? phase : "UNKNOWN", teacher_id, apprentice_id,
            source ? source : "UNKNOWN", feedback_ran, productive, teach_edges,
            teach_admissions, teach_candidates, teach_bridge, teach_wall,
            feedback_edges, feedback_admissions, feedback_candidates, feedback_bridge,
            feedback_wall);
    fflush(g_stats.task_fp);
}



static void add_long(long *target, long n){
    if (!g_stats.initialized || !target) return;
    *target += n;
}

void statsAddTargetExecs(long n)        { add_long(&g_stats.target_execs, n); }
void statsAddCandidateTotal(long n)     { add_long(&g_stats.candidate_total, n); }
void statsAddCandidateExecuted(long n)  { add_long(&g_stats.candidate_executed, n); }
void statsAddCandidateValid(long n)     { add_long(&g_stats.candidate_valid, n); }
void statsAddCandidateAdmitted(long n)  { add_long(&g_stats.candidate_admitted, n); }
void statsAddNewEdgeCandidate(long n)   { add_long(&g_stats.new_edge_candidates, n); }
void statsAddCrash(long n)              { add_long(&g_stats.crashes, n); }
void statsAddPRInvocation(long n)       { add_long(&g_stats.pr_invocations, n); }
void statsAddDoubleSeedOp(long n)       { add_long(&g_stats.double_seed_ops, n); }
void statsAddScannerCall(long n)        { add_long(&g_stats.scanner_calls, n); }
void statsAddParserCall(long n)         { add_long(&g_stats.parser_calls, n); }
void statsAddGSDCall(long n)            { add_long(&g_stats.gsd_calls, n); }
void statsAddDLCall(long n)             { add_long(&g_stats.dl_calls, n); }
void statsAddGeneratorCall(long n)      { add_long(&g_stats.generator_calls, n); }
void statsAddPartnerSelectCall(long n)  { add_long(&g_stats.partner_select_calls, n); }

long statsGetTargetExecs(void){
    return g_stats.initialized ? g_stats.target_execs : 0;
}

void statsSetCrashTotal(long n){
    if (!g_stats.initialized) return;
    g_stats.crashes = n;
}

/* ----- phase timing ----- */

void statsPhaseBegin(StatsPhase phase){
    if (!g_stats.initialized || phase < 0 || phase >= STATS_PHASE_COUNT) return;
    if (g_stats.phase[phase].active) return; /* no nested timing */
    g_stats.phase[phase].active = 1;
    /* mark start by storing -1 sentinel; we add (now - start) on end */
    g_stats.phase[phase].accumulated_sec -= now_wall_sec();
}

void statsPhaseEnd(StatsPhase phase){
    if (!g_stats.initialized || phase < 0 || phase >= STATS_PHASE_COUNT) return;
    if (!g_stats.phase[phase].active) return;
    g_stats.phase[phase].accumulated_sec += now_wall_sec();
    g_stats.phase[phase].active = 0;
}

/* ----- memory ----- */

void statsPollPeakRSS(void){
#if AFLMAE_HAVE_GETRUSAGE
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) != 0) return;
    long kb = (long)ru.ru_maxrss;
  #if defined(__APPLE__)
    kb /= 1024; /* macOS reports bytes */
  #endif
    if (kb > g_stats.peak_rss_kb)
        g_stats.peak_rss_kb = kb;
#else
    (void)0;
#endif
}

void statsSetPeakRSSKB(long kb){
    if (!g_stats.initialized) return;
    if (kb > g_stats.peak_rss_kb) g_stats.peak_rss_kb = kb;
}

/* ----- coverage time series ----- */

void statsRecordCoverage(double elapsed_sec, uint32_t unique_edges,
                         int corpus_size, long total_execs){
    if (!g_stats.initialized) return;
    g_stats.last_coverage_sec = elapsed_sec;
    statsPollPeakRSS();
    if (g_stats.ts_fp){
        fprintf(g_stats.ts_fp, "%.3f,%u,%d,%ld,%ld\n",
                elapsed_sec, unique_edges, corpus_size, total_execs,
                g_stats.peak_rss_kb);
        fflush(g_stats.ts_fp);
    }
    g_stats.ts_count++;
}

/* ----- export ----- */

static const char *phase_name(StatsPhase p){
    switch (p){
        case STATS_PHASE_SCANNER:        return "scanner";
        case STATS_PHASE_PARSER:         return "parser";
        case STATS_PHASE_GSD:            return "gsd";
        case STATS_PHASE_GLOBAL_MATCH:   return "global_match";
        case STATS_PHASE_TERMINAL_FILTER:return "terminal_filter";
        case STATS_PHASE_LOCAL_DISTANCE: return "local_distance_dl";
        case STATS_PHASE_GSD_VERIFY:     return "gsd_verify";
        case STATS_PHASE_PR_CANDIDATE:   return "pr_candidate_mgmt";
        case STATS_PHASE_GENERATOR:      return "generator";
        case STATS_PHASE_TARGET_EXEC:    return "target_exec";
        case STATS_PHASE_PARTNER_SELECT: return "partner_select";
        case STATS_PHASE_CORPUS_MAINT:   return "corpus_maint";
        default: return "unknown";
    }
}

static void join_path(char *buf, size_t bufsz, const char *dir, const char *name){
    size_t n = strlen(dir);
    int need_sep = (n > 0 && dir[n-1] != '/' && dir[n-1] != '\\');
    if (need_sep)
        snprintf(buf, bufsz, "%s/%s", dir, name);
    else
        snprintf(buf, bufsz, "%s%s", dir, name);
}

int statsExport(const char *outDir){
    if (!g_stats.initialized || !outDir) return -1;
    double total_elapsed = now_wall_sec() - g_stats.start_wall_sec;
    statsPollPeakRSS();

    char path[1024];
    FILE *f;

    /* summary.csv */
    join_path(path, sizeof(path), outDir, "summary.csv");
    f = fopen(path, "w");
    if (!f){ fprintf(stderr, "[stats] cannot write %s\n", path); return -1; }
    fprintf(f, "field,value\n");
    fprintf(f, "elapsed_sec,%.3f\n", total_elapsed);
    fprintf(f, "target_execs,%ld\n", g_stats.target_execs);
    fprintf(f, "candidate_total,%ld\n", g_stats.candidate_total);
    fprintf(f, "candidate_executed,%ld\n", g_stats.candidate_executed);
    fprintf(f, "candidate_valid,%ld\n", g_stats.candidate_valid);
    fprintf(f, "candidate_admitted,%ld\n", g_stats.candidate_admitted);
    fprintf(f, "new_edge_candidates,%ld\n", g_stats.new_edge_candidates);
    fprintf(f, "crashes,%ld\n", g_stats.crashes);
    fprintf(f, "pr_invocations,%ld\n", g_stats.pr_invocations);
    fprintf(f, "double_seed_ops,%ld\n", g_stats.double_seed_ops);
    fprintf(f, "execs_per_sec,%.4f\n",
            total_elapsed > 0 ? (double)g_stats.target_execs / total_elapsed : 0.0);
    fprintf(f, "peak_rss_kb,%ld\n", g_stats.peak_rss_kb);
    fclose(f);

    /* counts.csv (call counters) */
    join_path(path, sizeof(path), outDir, "counts.csv");
    f = fopen(path, "w");
    if (!f){ return -1; }
    fprintf(f, "counter,value\n");
    fprintf(f, "scanner_calls,%ld\n", g_stats.scanner_calls);
    fprintf(f, "parser_calls,%ld\n", g_stats.parser_calls);
    fprintf(f, "gsd_calls,%ld\n", g_stats.gsd_calls);
    fprintf(f, "dl_calls,%ld\n", g_stats.dl_calls);
    fprintf(f, "generator_calls,%ld\n", g_stats.generator_calls);
    fprintf(f, "partner_select_calls,%ld\n", g_stats.partner_select_calls);
    fprintf(f, "pr_invocations,%ld\n", g_stats.pr_invocations);
    fprintf(f, "double_seed_ops,%ld\n", g_stats.double_seed_ops);
    fprintf(f, "target_execs,%ld\n", g_stats.target_execs);
    fprintf(f, "candidate_total,%ld\n", g_stats.candidate_total);
    fprintf(f, "candidate_executed,%ld\n", g_stats.candidate_executed);
    fprintf(f, "candidate_valid,%ld\n", g_stats.candidate_valid);
    fprintf(f, "candidate_admitted,%ld\n", g_stats.candidate_admitted);
    fprintf(f, "new_edge_candidates,%ld\n", g_stats.new_edge_candidates);
    fprintf(f, "crashes,%ld\n", g_stats.crashes);
    fclose(f);

    /* phase_timing.csv */
    join_path(path, sizeof(path), outDir, "phase_timing.csv");
    f = fopen(path, "w");
    if (!f){ return -1; }
    fprintf(f, "phase,accumulated_sec\n");
    double total_phase = 0.0;
    for (int i = 0; i < STATS_PHASE_COUNT; i++){
        double t = g_stats.phase[i].accumulated_sec;
        if (t < 0) t = 0; /* still active / unbalanced */
        fprintf(f, "%s,%.6f\n", phase_name((StatsPhase)i), t);
        total_phase += t;
    }
    fprintf(f, "total_phase,%.6f\n", total_phase);
    fprintf(f, "wall_total,%.6f\n", total_elapsed);
    fclose(f);

    return 0;
}

void statsPrintSummary(FILE *fp){
    if (!fp) fp = stdout;
    if (!g_stats.initialized){ fprintf(fp, "[stats] not initialized\n"); return; }
    double total_elapsed = now_wall_sec() - g_stats.start_wall_sec;
    statsPollPeakRSS();
    fprintf(fp, "=== AFLMAE Experiment Statistics ===\n");
    fprintf(fp, "Elapsed wall time       : %.2f s\n", total_elapsed);
    fprintf(fp, "Target executions       : %ld\n", g_stats.target_execs);
    fprintf(fp, "Execs/sec               : %.2f\n",
            total_elapsed > 0 ? (double)g_stats.target_execs / total_elapsed : 0.0);
    fprintf(fp, "Candidates generated    : %ld\n", g_stats.candidate_total);
    fprintf(fp, "Candidates executed     : %ld\n", g_stats.candidate_executed);
    fprintf(fp, "Candidates valid        : %ld\n", g_stats.candidate_valid);
    fprintf(fp, "Candidates admitted     : %ld\n", g_stats.candidate_admitted);
    fprintf(fp, "New-edge candidates     : %ld\n", g_stats.new_edge_candidates);
    fprintf(fp, "Crashes/timeouts        : %ld\n", g_stats.crashes);
    fprintf(fp, "PR invocations          : %ld\n", g_stats.pr_invocations);
    fprintf(fp, "Double-seed operations  : %ld\n", g_stats.double_seed_ops);
    fprintf(fp, "Peak RSS                : %ld KB\n", g_stats.peak_rss_kb);
    fprintf(fp, "Scanner/Parser/GSD/d_l  : %ld / %ld / %ld / %ld\n",
            g_stats.scanner_calls, g_stats.parser_calls,
            g_stats.gsd_calls, g_stats.dl_calls);
    fprintf(fp, "=====================================\n");
}
