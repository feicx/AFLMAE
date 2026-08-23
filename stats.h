#ifndef AFLMAE_STATS_H
#define AFLMAE_STATS_H

/*
 * stats.h / stats.c
 *
 * Centralized experiment statistics for AFLMAE (RQ1/RQ3/RQ4 reporting).
 *
 * Collects the metrics required by the thesis experiment plan:
 *   - target executions, candidate totals, validity, admissions (RQ1, RQ3)
 *   - crash tally (RQ1)
 *   - per-phase accumulated time (RQ4 internal time breakdown)
 *   - peak RSS (RQ1/RQ4 resource metrics)
 *   - coverage over time series (for coverage curves + AUC, RQ1/RQ4)
 *
 * All counters are process-global and updated from the fuzzing loop.
 * statsExport() writes summary.csv / coverage_over_time.csv /
 * phase_timing.csv / counts.csv into a results directory.
 *
 * The module is dependency-free (only libc) and intentionally tolerant:
 * every add/record call checks for a NULL internal state so callers do not
 * need to guard every site.
 */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* ----- phase identifiers (RQ4 §10.2) ----- */
typedef enum {
    STATS_PHASE_SCANNER = 0,
    STATS_PHASE_PARSER,
    STATS_PHASE_GSD,
    STATS_PHASE_GLOBAL_MATCH,    /* globally optimal hierarchical matching */
    STATS_PHASE_TERMINAL_FILTER, /* terminal-token candidate filter */
    STATS_PHASE_LOCAL_DISTANCE,  /* d_l pre-filter */
    STATS_PHASE_GSD_VERIFY,      /* full GSD verification of candidates */
    STATS_PHASE_PR_CANDIDATE,    /* path-relinking candidate management */
    STATS_PHASE_GENERATOR,
    STATS_PHASE_TARGET_EXEC,     /* afl-showmap batch execution */
    STATS_PHASE_PARTNER_SELECT,  /* corpus partner selection */
    STATS_PHASE_CORPUS_MAINT,    /* corpus memory maintenance / reduction */
    STATS_PHASE_COUNT
} StatsPhase;

/* ----- lifecycle ----- */

/* Initialize the stats subsystem. Safe to call once at program start.
 * Creates the internal state and records the wall-clock start time.
 * Returns 0 on success, non-zero on allocation failure. */
int  statsInit(void);

/* Release internal buffers (does NOT free the time-series file if open). */
void statsFree(void);

/* ----- counters ----- */

void statsAddTargetExecs(long n);          /* inputs sent to target in a batch */
void statsAddCandidateTotal(long n);       /* generated neighbourhood candidates */
void statsAddCandidateExecuted(long n);    /* candidates actually executed */
void statsAddCandidateValid(long n);       /* syntactically valid candidates */
void statsAddCandidateAdmitted(long n);    /* admitted to the corpus */
void statsAddNewEdgeCandidate(long n);     /* candidates producing new edges */
void statsAddCrash(long n);                /* observed crashes / timeouts */
void statsAddPRInvocation(long n);         /* pathRelinking() calls */
void statsAddDoubleSeedOp(long n);         /* dual-seed operations */
void statsAddScannerCall(long n);
void statsAddParserCall(long n);
void statsAddGSDCall(long n);              /* full parsedTokenDistance calls */
void statsAddDLCall(long n);               /* local distance d_l calls */
void statsAddGeneratorCall(long n);
void statsAddPartnerSelectCall(long n);
void statsSetCrashTotal(long n);           /* overwrite crash total (e.g. globalCrashId) */

/* Read back the current total target executions counter (for time-series
 * sampling where the caller doesn't track its own count). */
long statsGetTargetExecs(void);

/* Convenience single-shot helpers */
#define STATS_INC_TARGET_EXEC()        statsAddTargetExecs(1)
#define STATS_INC_CANDIDATE_TOTAL()    statsAddCandidateTotal(1)
#define STATS_INC_CANDIDATE_EXECUTED() statsAddCandidateExecuted(1)
#define STATS_INC_CANDIDATE_VALID()    statsAddCandidateValid(1)
#define STATS_INC_CANDIDATE_ADMITTED() statsAddCandidateAdmitted(1)
#define STATS_INC_NEW_EDGE_CAND()      statsAddNewEdgeCandidate(1)
#define STATS_INC_CRASH()              statsAddCrash(1)
#define STATS_INC_PR_INVOCATION()      statsAddPRInvocation(1)
#define STATS_INC_DOUBLE_SEED_OP()     statsAddDoubleSeedOp(1)
#define STATS_INC_SCANNER_CALL()       statsAddScannerCall(1)
#define STATS_INC_PARSER_CALL()        statsAddParserCall(1)
#define STATS_INC_GSD_CALL()           statsAddGSDCall(1)
#define STATS_INC_DL_CALL()            statsAddDLCall(1)
#define STATS_INC_GENERATOR_CALL()     statsAddGeneratorCall(1)

/* ----- phase timing -----
 * Use STATS_TIME_BLOCK(phase) { ... } to accumulate wall time of a region.
 * The region may return/continue; elapsed seconds are added on close. */
void statsPhaseBegin(StatsPhase phase);
void statsPhaseEnd(StatsPhase phase);

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
/* C11 / GNU: statement-expression macro. Falls back to manual begin/end. */
#define STATS_TIME_BLOCK(phase) \
    for (int _stats_once_##phase = (statsPhaseBegin(phase), 0); !_stats_once_##phase; statsPhaseEnd(phase), _stats_once_##phase = 1)
#else
#define STATS_TIME_BLOCK(phase) \
    for (int _stats_once_##phase = (statsPhaseBegin(phase), 0); !_stats_once_##phase; statsPhaseEnd(phase), _stats_once_##phase = 1)
#endif

/* ----- peak memory ----- */
/* Poll ru_maxrss and keep the maximum (KB on Linux). Called periodically. */
void statsPollPeakRSS(void);
void statsSetPeakRSSKB(long kb);

/* ----- coverage time series (RQ1/RQ4 coverage curves + AUC) -----
 * Records an (elapsed_seconds, unique_edges, corpus_size, total_execs) sample.
 * If a ts output path was configured via statsSetTimeSeriesPath, each sample is
 * also flushed immediately so partial data survives a crash / timeout. */
void statsRecordCoverage(double elapsed_sec, uint32_t unique_edges,
                         int corpus_size, long total_execs);
void statsSetTimeSeriesPath(const char *path);
void statsSetSchedulerLogDir(const char *out_dir);
void statsRecordInteractionEdge(int round, long quantum, const char *phase,
                                unsigned long teacher_id, unsigned long apprentice_id,
                                const char *source, int fresh, int history,
                                int eligible, int predicted, double migration_min,
                                double migration_sum, double complement);
void statsRecordTask(long task_index, long quantum, const char *phase,
                     unsigned long teacher_id, unsigned long apprentice_id,
                     const char *source, int feedback_ran, int productive,
                     int teach_edges, int teach_admissions, int teach_candidates,
                     int teach_bridge, double teach_wall,
                     int feedback_edges, int feedback_admissions,
                     int feedback_candidates, int feedback_bridge,
                     double feedback_wall);

/* ----- export ----- */

/* Write all CSV outputs into `outDir`. Returns 0 on success. */
int  statsExport(const char *outDir);

/* Print a human-readable summary to fp (use stdout for console). */
void statsPrintSummary(FILE *fp);

#endif /* AFLMAE_STATS_H */
