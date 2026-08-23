/*
 * main.c — framework entry point: boot, scheduler loop, shutdown.
 *
 * Startup loads the grammar (Scanner + Parser rule files), starts the
 * persistent forkserver, loads or bootstraps the initial corpus, then hands
 * control to the master-apprentice pairing scheduler (scheduler.c) for the
 * whole experiment. The wall-clock callback (checkTimeCallback) cooperatively
 * stops PR trajectories; finishFramework() runs once at the end for the
 * statistics export, corpus dump and teardown. All fuzzing policy lives in
 * scheduler.c — this file only wires the environment together.
 */
#include <stdio.h>
#include <time.h>
#include <string.h>
#include <stdlib.h>
#include <dirent.h>
#include <limits.h>
#include <sys/stat.h>

#include "scanner.h"
#include "parser.h"
#include "mutator.h"
#include "map_analyzer.h"
#include "generator.h"
#include "constant.h"
#include "stats.h"
#include "ablation.h"
#include "forkserver_client.h"
#include "scheduler.h"
#include "semantic.h"

/* Persistent fork-server globals (defined in path_relinking.c). */
extern FsrvClient g_fsrv;
extern int g_use_pipe;

/* mkdir -p equivalent (best effort, creates parents). */
static void ensureDir(const char *path){
    if (!path || !*path) return;
    struct stat st;
    if (stat(path, &st) == 0) return;
    if (mkdir(path, 0755) == 0) return;
    /* try creating parent then child */
    char buf[1024];
    strncpy(buf, path, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';
    size_t len = strlen(buf);
    for (size_t i = 1; i < len; i++){
        if (buf[i] == '/'){
            buf[i] = '\0';
            mkdir(buf, 0755);
            buf[i] = '/';
        }
    }
    mkdir(path, 0755);
}

/* Create the framework's working directories on startup. */
static void ensureWorkingDirs(void){
    const char *dirs[5] = { "seeds", "results", EXCEPTION_DIR,
                            CORPUS_INPUT_DIR, CORPUS_OUTPUT_DIR };
    for (int i = 0; i < 5; i++)
        ensureDir(dirs[i]);
}

/* Remove stale files left in the file-batch scratch directories. */
void cleanupWorkingDirs(void){
    const char *dirs[2] = { "seeds", "results" };
    for (int d = 0; d < 2; d++){
        DIR *dir = opendir(dirs[d]);
        if (!dir) continue;
        struct dirent *entry;
        int removed = 0;
        while ((entry = readdir(dir)) != NULL){
            if (strcmp(entry->d_name, ".") == 0 ||
                strcmp(entry->d_name, "..") == 0)
                continue;
            char path[512];
            snprintf(path, sizeof(path), "%s/%s", dirs[d], entry->d_name);
            if (remove(path) == 0)
                removed++;
        }
        closedir(dir);
        if (removed)
            fprintf(stderr, "[*] Cleaned %d stale file(s) from %s/\n", removed, dirs[d]);
    }
}

/* Load every regular file of dirPath as an initial seed: scan -> parse ->
 * execute -> corpusAdmit (each file under its own singleton lineage). */
void loadSeedPool(SeedCorpus *corpus, const char *dirPath){
    DIR *dir = opendir(dirPath);
    if (!dir) return;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL){
        if (strcmp(entry->d_name, ".") == 0 ||
            strcmp(entry->d_name, "..") == 0)
            continue;
        char fullPath[512];
        snprintf(fullPath, sizeof(fullPath), "%s/%s", dirPath, entry->d_name);
        struct stat entryStat;
        if (stat(fullPath, &entryStat) != 0 || !S_ISREG(entryStat.st_mode))
            continue;
        token *tokens = NULL;
        int tokenNum = scanner(fullPath, &tokens, fsmErrorProcess);
        if (tokenNum <= 0){
            fprintf(stderr, "[!] load seed %s failed\n", entry->d_name);
            if (tokens)
                free(tokens);
            continue;
        }
        parsedTokenNode *pt = parser(tokens, tokenNum);
        free(tokens);
        if (!pt){
            fprintf(stderr, "[!] load seed %s failed\n", entry->d_name);
            continue;
        }
        int maxId = 1;
        setParsedTokenNodeIds(pt, &maxId);
        for (parsedTokenNode *p = pt; p; p = p->nextNode){
            updateRelativeDepth(p);
            updateRelativeLevel(p);
            setParsedTokenItemNums(p);
        }
        if (semanticRulesEnabled()){
            char semanticError[256];
            if (!semanticValidateTree(pt, semanticError,
                                      sizeof(semanticError))){
                fprintf(stderr,
                        "[!] reject seed %s: semantic constraint failed: %s\n",
                        entry->d_name,
                        semanticError[0] ? semanticError : "unknown error");
                freeParsedTokenNode(pt);
                continue;
            }
        }
        MapCoverage *cov = evaluateTreeCoverage(pt);
        corpusAdmit(corpus, pt, cov, pt->itemsNum);
    }
    closedir(dir);
}

/* Normalize a generated tree (ids, depth/level, item counts). */
parsedTokenNode* bootstrapTree(parsedTokenNode *pt){
    int maxId = 1;
    setParsedTokenNodeIds(pt, &maxId);
    for (parsedTokenNode *p = pt; p; p = p->nextNode){
        updateRelativeDepth(p);
        updateRelativeLevel(p);
        setParsedTokenItemNums(p);
    }
    return pt;
}

SeedCorpus *corpus;
Scheduler *sched;
time_t startTime;

/* Periodic coverage sampling: record a (time, edges) point at most every
   STATS_SAMPLE_INTERVAL_SEC seconds, so a long run produces a usable curve
   even when a round is dominated by long pathRelinking calls. */
#define STATS_SAMPLE_INTERVAL_SEC 5
static time_t lastSampleSec = 0;

/* Record a (time, edges) coverage sample at most every
   STATS_SAMPLE_INTERVAL_SEC seconds so long rounds still produce a usable
   curve (checkTimeCallback may be called from deep inside a trajectory). */
static void maybeSampleCoverage(int force){
    time_t now = time(NULL);
    double elapsed = difftime(now, startTime);
    if (force || lastSampleSec == 0 ||
        difftime(now, lastSampleSec) >= (double)STATS_SAMPLE_INTERVAL_SEC){
        statsRecordCoverage(
            elapsed,
            corpus->globalEdges ? corpus->globalEdges->unique_edges : 0u,
            corpus->size, statsGetTargetExecs());
        lastSampleSec = now;
    }
}

/* Cooperative timeout callback handed to the scheduler / Path Relinking.
   Returns 1 to request a graceful stop; the process exits only after the
   frameworks have unwound and finishFramework() has reported. */
int checkTimeCallback(void){
    maybeSampleCoverage(0);
    if (difftime(time(NULL), startTime) > (double)TOTAL_FRAMEWORK_SECONDS){
        maybeSampleCoverage(1);
        schedNotifyTimeUp();
        return 1;
    }
    return 0;
}

/* Unified shutdown path: final statistics export, per-seed dump, corpus
 * export, then teardown of scheduler, corpus, forkserver and stats. */
static void finishFramework(void){
    printf("=== Corpus-Memory MAE Finished ===\n");
    printf("Completed Pair PRs: %ld\n", schedQuantumCount(sched));
    printf("Corpus size: %d\n", corpus->size);
    printf("Global edges |E|: %u\n", corpus->globalEdges ? corpus->globalEdges->unique_edges : 0u);
    statsExport(ablationRunResultsDir());
    statsPrintSummary(stdout);
    for (int i = 0; i < corpus->size; i++){
        seed *s = corpus->seeds[i];
        printf("--- Seed %d (nodes=%d edges=%u id=%lu) ---\n",
               i, s->nodeNums,
               s->coverage ? s->coverage->unique_edges : 0u,
               s->schedId);
        if(s->nodeNums < 100)
            for (parsedTokenNode *p = s->tokens; p; p = p->nextNode)
                printParsedTokenTree(p);
        else{
            printf("[!] The seed %d is too large to be printed onto the screen!\n\n", i);
        }
    }
    exportCorpus(corpus, CORPUS_OUTPUT_DIR);

    if (sched)
        schedFree(sched);
    corpusFree(corpus);
    if (g_use_pipe) fsrv_client_stop(&g_fsrv);
    semanticFree();
    statsFree();
}

/* Boot sequence: config/env, stats, grammar loading, forkserver, corpus
 * bootstrap (Generator when corpus_input is empty), then scheduling rounds
 * until the wall-clock budget is exhausted. */
int main(void){
    /* Load experiment configuration from AFLMAE_* environment variables. */
    ablationLoadEnv();
    setvbuf(stdout, NULL, _IONBF, 0);  /* unbuffered stdout (fork-safe) */
    ablationPrintConfig(stdout);

    statsInit();
    ensureWorkingDirs();
    ensureDir(ablationRunResultsDir());
    {
        char tsPath[1100];
        snprintf(tsPath, sizeof(tsPath), "%s/coverage_over_time.csv",
                 ablationRunResultsDir());
        statsSetTimeSeriesPath(tsPath);
        statsSetSchedulerLogDir(ablationRunResultsDir());
    }

    /* Reproducibility: fixed RNG seed when AFLMAE_SEED is set. */
    {
        unsigned long fixedSeed = ablationRandSeed();
        if (fixedSeed){
            srand((unsigned int)fixedSeed);
            printf("[+] Fixed RNG seed: %lu\n", fixedSeed);
        } else {
            srand((unsigned int)time(NULL));
        }
    }

    statsPhaseBegin(STATS_PHASE_SCANNER);
    readToken(TOKEN_LIBRARY_LOCATION, fsmErrorProcess);
    readFSM(FSM_LIBRARY_LOCATION, fsmErrorProcess);
    statsPhaseEnd(STATS_PHASE_SCANNER);
    statsPhaseBegin(STATS_PHASE_PARSER);
    readTokenSet(PARSER_LIBRARY_LOCATION, parserErrorProcess);
    statsPhaseEnd(STATS_PHASE_PARSER);
    statsAddScannerCall(1);
    statsAddScannerCall(1);
    statsAddParserCall(1);

    /* Semantic.rule and Outer.template are optional seed-library metadata.
     * A missing package is the exact legacy mode; a malformed present file
     * is a startup error. */
    if (semanticLoadForSeedDir(ablationSeedDir()) < 0){
        statsFree();
        return 1;
    }

    cleanupWorkingDirs();

    /* Start persistent fork-server (pipe mode) unless explicitly disabled.
       AFLMAE_USE_PIPE=0 falls back to per-call system(). */
    {
        const char *pv = getenv("AFLMAE_USE_PIPE");
        g_use_pipe = (pv == NULL || atoi(pv) != 0);
    }
    if (g_use_pipe){
        if (fsrv_client_start(&g_fsrv, "./afl-showmap",
                              EXECUTE_TARGET_COMMAND, EXECUTE_MAXIMUM_TIME_MS) == 0){
            printf("[+] Persistent fork-server started (pipe mode)\n");
        } else {
            printf("[!] pipe mode failed, falling back to system()\n");
            g_use_pipe = 0;
        }
    }

    corpus = corpusCreate();
    loadSeedPool(corpus, ablationSeedDir());
    printf("[+] Loaded %d initial seed(s) from %s\n",
           corpus->size, ablationSeedDir());

    if (semanticRulesEnabled() && corpus->size == 0){
        fprintf(stderr,
                "semantic rules are active but no valid seed remains\n");
        corpusFree(corpus);
        if (g_use_pipe) fsrv_client_stop(&g_fsrv);
        semanticFree();
        statsFree();
        return 1;
    }

    if (corpus->size == 0){
        /* Bootstrap: generate one seed so the first round has material. */
        parsedTokenNode *pt = generateSeedWithLimits(GENERATOR_SEED_TOKEN_MINIMUM, GENERATOR_SEED_TOKEN_MAXIMUM, 1);
        if (!pt){
            fprintf(stderr, "bootstrap generation failed\n");
            return 1;
        }
        bootstrapTree(pt);
        MapCoverage *cov = evaluateTreeCoverage(pt);
        if (!corpusAdmit(corpus, pt, cov, pt->itemsNum)){
            fprintf(stderr, "bootstrap admission failed\n");
            freeParsedTokenNode(pt);
            if (cov) map_coverage_free(cov);
            return 1;
        }
    }

    startTime = time(NULL);

    sched = schedCreate(corpus);
    if (!sched){
        fprintf(stderr, "scheduler creation failed\n");
        finishFramework();
        return 1;
    }
    schedSetTimeCheck(sched, checkTimeCallback);

    while (!checkTimeCallback()){
        int completedPairs = schedRunRound(sched);
        maybeSampleCoverage(0);
        if (completedPairs <= 0)
            break;
    }

    finishFramework();
    return 0;
}
