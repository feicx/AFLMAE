/*
 * path_relinking.c — PR kernel plus the seed/corpus ownership layer.
 *
 * Contents, in order:
 *   - the lineage registry (id -> family-keyed lineages used by the
 *     scheduler's fairness and cooldown rules);
 *   - the persistent pipe-mode afl-showmap client globals;
 *   - tree serialization (outputEncodedData, with optional in-flight
 *     mutation) and exception-seed persistence;
 *   - seed and corpus ownership: createSeed/cloneSeed/freeSeed, the
 *     SeedCorpus with its live global-edge frequency table, admission
 *     and coverage-preserving removal, and evaluateTreeCoverage;
 *   - pathRelinking(): one GSD-descent trajectory with complete per-step
 *     neighborhood execution, SFD elite selection, immediate new-edge
 *     admission, the fusion-set archive and the trajectory-state hook
 *     consumed by the scheduler's Bridge.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

#include "constant.h"
#include "map_analyzer.h"
#include "parser.h"
#include "path_relinking.h"
#include "scanner.h"
#include "stats.h"
#include "forkserver_client.h"
#include "semantic.h"

/* ------------------------------------------------------------------ */
/* lineage registry                                                    */
/* ------------------------------------------------------------------ */

/* One archived trajectory state (tree + coverage copy) captured once the
 * trajectory enters the fusion region (distance < BETA * D0). The final
 * PRResult is the fusion entry with the best rare contribution. */
typedef struct {
    parsedTokenNode *tokens;
    MapCoverage *coverage;
    int nodeNums;
} FusionEntry;

/* Seed* -> lineage id mapping (append-only array, swap-with-last removal). */
typedef struct {
    seed *member;
    unsigned long lineageId;
} LineageMember;

typedef struct {
    unsigned long lineageId;
    unsigned long familyKey;   /* task lineages: unordered parent-seed-id pair hash */
} LineageState;

static LineageMember *g_lineageMembers = NULL;
static size_t g_lineageMemberCount = 0;
static size_t g_lineageMemberCapacity = 0;
static LineageState *g_lineageStates = NULL;
static size_t g_lineageStateCount = 0;
static size_t g_lineageStateCapacity = 0;
static unsigned long g_nextLineageId = 1;
static unsigned long g_activeLineageId = 0;

static LineageState *findLineageState(unsigned long lineageId){
    for (size_t i = 0; i < g_lineageStateCount; i++)
        if (g_lineageStates[i].lineageId == lineageId)
            return &g_lineageStates[i];
    return NULL;
}

static LineageState *ensureLineageState(unsigned long lineageId){
    LineageState *state = findLineageState(lineageId);
    if (state)
        return state;
    if (g_lineageStateCount >= g_lineageStateCapacity){
        size_t newCapacity = g_lineageStateCapacity ? g_lineageStateCapacity * 2 : 16;
        LineageState *newStates = (LineageState*)realloc(
            g_lineageStates, sizeof(LineageState) * newCapacity);
        if (!newStates)
            return NULL;
        g_lineageStates = newStates;
        g_lineageStateCapacity = newCapacity;
    }
    state = &g_lineageStates[g_lineageStateCount++];
    state->lineageId = lineageId;
    state->familyKey = lineageId;
    return state;
}

static unsigned long createLineage(void){
    unsigned long lineageId = g_nextLineageId++;
    return ensureLineageState(lineageId) ? lineageId : 0;
}

static unsigned long lookupLineage(seed *member){
    if (!member)
        return 0;
    for (size_t i = 0; i < g_lineageMemberCount; i++)
        if (g_lineageMembers[i].member == member)
            return g_lineageMembers[i].lineageId;
    return 0;
}

/* Lineage of `member`, lazily creating a fresh singleton lineage (whose
 * family key is its own id) for unregistered seeds. */
unsigned long lineageOf(seed *member){
    unsigned long lineageId = lookupLineage(member);
    if (lineageId)
        return lineageId;
    lineageId = createLineage();
    if (!lineageId)
        return 0;
    if (g_lineageMemberCount >= g_lineageMemberCapacity){
        size_t newCapacity = g_lineageMemberCapacity ? g_lineageMemberCapacity * 2 : 32;
        LineageMember *newMembers = (LineageMember*)realloc(
            g_lineageMembers, sizeof(LineageMember) * newCapacity);
        if (!newMembers)
            return 0;
        g_lineageMembers = newMembers;
        g_lineageMemberCapacity = newCapacity;
    }
    g_lineageMembers[g_lineageMemberCount].member = member;
    g_lineageMembers[g_lineageMemberCount].lineageId = lineageId;
    g_lineageMemberCount++;
    return lineageId;
}

/* (Re)bind `member` to an existing lineage id; 1 on success. */
int lineageAssign(seed *member, unsigned long lineageId){
    if (!member || !lineageId || !ensureLineageState(lineageId))
        return 0;
    for (size_t i = 0; i < g_lineageMemberCount; i++){
        if (g_lineageMembers[i].member == member){
            g_lineageMembers[i].lineageId = lineageId;
            return 1;
        }
    }
    if (g_lineageMemberCount >= g_lineageMemberCapacity){
        size_t newCapacity = g_lineageMemberCapacity ? g_lineageMemberCapacity * 2 : 32;
        LineageMember *newMembers = (LineageMember*)realloc(
            g_lineageMembers, sizeof(LineageMember) * newCapacity);
        if (!newMembers)
            return 0;
        g_lineageMembers = newMembers;
        g_lineageMemberCapacity = newCapacity;
    }
    g_lineageMembers[g_lineageMemberCount].member = member;
    g_lineageMembers[g_lineageMemberCount].lineageId = lineageId;
    g_lineageMemberCount++;
    return 1;
}

/* Drop `member` from the registry (called from freeSeed). */
void lineageRemove(seed *member){
    for (size_t i = 0; i < g_lineageMemberCount; i++){
        if (g_lineageMembers[i].member == member){
            g_lineageMembers[i] = g_lineageMembers[g_lineageMemberCount - 1];
            g_lineageMemberCount--;
            return;
        }
    }
}

void lineageBegin(void){
    lineageBeginFamily(0);
}

unsigned long lineageBeginFamily(unsigned long familyKey){
    unsigned long lineageId = createLineage();
    if (lineageId && familyKey){
        LineageState *state = findLineageState(lineageId);
        if (state)
            state->familyKey = familyKey;
    }
    return lineageId;
}

void lineageFinish(SeedCorpus *corpus){
    (void)corpus;
    g_activeLineageId = 0;
}

unsigned long lineageCurrent(void){
    return g_activeLineageId;
}

unsigned long lineageFamilyKey(unsigned long lineageId){
    LineageState *state = findLineageState(lineageId);
    return state ? state->familyKey : 0;
}

/* Persistent fork-server client (pipe mode).
 * When g_use_pipe=1, evaluateTreeCoverage/pathRelinking use fsrv_client_exec
 * instead of system("./afl-showmap ..."), eliminating per-call process
 * spawn overhead. Set AFLMAE_USE_PIPE=0 to disable (fall back to system()). */
FsrvClient g_fsrv;
int g_use_pipe = 0;

/* Compatibility entry point keeps one online SFD model for the process.
 * AFLMAE_SFD=0 selects the optimized legacy rank policy without changing
 * candidate generation or target executions. */
static SFDModel *g_sfdModel = NULL;

static int prSfdEnabled(void){
    const char *value = getenv("AFLMAE_SFD");
    if (!value || !*value)
        return 1;
    return strcmp(value, "0") != 0 &&
           strcmp(value, "false") != 0 &&
           strcmp(value, "FALSE") != 0 &&
           strcmp(value, "off") != 0 &&
           strcmp(value, "OFF") != 0;
}

static SFDModel *prSfdModel(void){
    if (!g_sfdModel)
        g_sfdModel = sfdModelCreate(256);
    return g_sfdModel;
}

void prSfdResetModel(void){
    sfdModelFree(g_sfdModel);
    g_sfdModel = NULL;
}

void prSfdGetStats(SFDStats *out){
    sfdModelGetStats(g_sfdModel, out);
}

void prSfdPrintStats(FILE *out){
    sfdModelPrintStats(g_sfdModel, out);
}

/* ------------------------------------------------------------------ */
/* tree serialization and seed persistence                             */
/* ------------------------------------------------------------------ */

/* Serialization context: output stream, optional candidate node counter,
 * and the previously emitted terminal (for discarded-token separators). */
typedef struct {
    FILE *fout;
    int *totalNum;
    const char *previousToken;
    int ok;
} encodedOutputContext;

/* A showmap result file counts as a crash report when it exists but holds
 * no coverage tuples (the companion .abnormal marker is checked by the
 * caller for the file-batch path). */
bool isCrashResultFile(const char *resultFilePath){
    if (!resultFilePath) return 1;

    FILE *f = fopen(resultFilePath, "rb");
    if (!f) {
        fprintf(stderr, "[!] Result file not found: %s (crash assumed)\n",
                resultFilePath);
        return 1;
    }

    fseek(f, 0, SEEK_END);
    long fsize = ftell(f);
    fseek(f, 0, SEEK_SET);

    if (fsize == 0) {
        fclose(f);
        return 1;
    }

    char line[256];
    bool has_data = 0;
    while (fgets(line, sizeof(line), f)) {
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\r')
            continue;
        uint32_t edge_id, hit_count;
        if (sscanf(line, "%u:%u", &edge_id, &hit_count) == 2) {
            has_data = 1;
            break;
        }
        if (sscanf(line, "%06u:%u", &edge_id, &hit_count) == 2) {
            has_data = 1;
            break;
        }
    }
    fclose(f);

    return !has_data;
}

/* 1 when dirPath names an existing directory. */
static int dirExists(const char *dirPath){
    if (!dirPath || !*dirPath) return 0;
    struct stat st;
    if (stat(dirPath, &st) != 0) return 0;
    return S_ISDIR(st.st_mode);
}

/* Persist the tree of a crashing/timeout candidate as
 * <exceptionDir>/crash_<id>.txt; returns the allocated path (caller frees)
 * or NULL when the directory is missing / the file cannot be created. */
char* saveExceptionSeedByTree(parsedTokenNode *tree, const char *exceptionDir, int crashId){
    if (!tree || !exceptionDir || !*exceptionDir) return NULL;
    if (!dirExists(exceptionDir)) return NULL;

    char idStr[32];
    snprintf(idStr, sizeof(idStr), "%04d", crashId);

    size_t pathLen = strlen(exceptionDir) + 1
                     + strlen(EXCEPTION_PREFIX)
                     + strlen(idStr)
                     + strlen(SEED_SUFFIX)
                     + 2;
    char *destPath = (char*)malloc(pathLen);
    if (!destPath) return NULL;

    snprintf(destPath, pathLen, "%s/%s%s%s", exceptionDir, EXCEPTION_PREFIX, idStr, SEED_SUFFIX);

    FILE *dst = fopen(destPath, "wb");
    if (!dst){
        fprintf(stderr, "[!] Cannot create exception file: %s\n", destPath);
        free(destPath);
        return NULL;
    }

    int serialized = outputEncodedData(dst, tree, NULL, NULL);
    if (fclose(dst) != 0)
        serialized = 0;
    if (!serialized){
        fprintf(stderr, "[!] Cannot serialize exception seed: %s\n",
                destPath);
        remove(destPath);
        free(destPath);
        return NULL;
    }

    printf("[!] Exception seed saved: %s\n", destPath);
    return destPath;
}

/* Write every corpus seed to <dir>/corpus_NNNN.txt (serialized trees);
 * the directory must already exist. Returns the number written. */
int exportCorpus(SeedCorpus *corpus, const char *dir){
    if (!corpus || !dir || !*dir)
        return 0;
    if (!dirExists(dir))
        return 0;
    int written = 0;
    for (int i = 0; i < corpus->size; i++){
        seed *s = corpus->seeds[i];
        if (!s || !s->tokens) continue;
        char name[64];
        snprintf(name, sizeof(name), "corpus_%04d%s", i, SEED_SUFFIX);
        size_t plen = strlen(dir) + 1 + strlen(name) + 2;
        char *path = (char*)malloc(plen);
        if (!path) continue;
        snprintf(path, plen, "%s/%s", dir, name);
        FILE *f = fopen(path, "wb");
        if (f){
            int serialized = outputEncodedData(f, s->tokens, NULL, NULL);
            if (fclose(f) != 0)
                serialized = 0;
            if (serialized)
                written++;
            else {
                fprintf(stderr, "[!] Cannot serialize corpus seed: %s\n",
                        path);
                remove(path);
            }
        }
        free(path);
    }
    printf("[+] Exported %d corpus seed(s) to %s\n", written, dir);
    return written;
}

/* Emit one terminal token only when its text still resolves to the declared
 * token class, inserting a discarded-token separator when the lexer requires
 * one between the previous and current token. */
void outputTerminalToken(encodedOutputContext *ctx, const char *token,
                         tokenTypeNode *expectedType) {
    if (ctx == NULL || ctx->fout == NULL ||
        !ctx->ok) {
        return;
    }

    if (token == NULL || token[0] == '\0' || expectedType == NULL ||
        resolveSingleTokenType(token) != expectedType) {
        ctx->ok = 0;
        return;
    }

    if (ctx->previousToken != NULL) {
        char *separator = NULL;

        if (!resolveDiscardedTokenSeparator(
                    ctx->previousToken, token, &separator)) {
            ctx->ok = 0;
            return;
        }
        if (separator != NULL) {
            if (fputs(separator, ctx->fout) == EOF)
                ctx->ok = 0;
            free(separator);
            if (!ctx->ok)
                return;
        }
    }

    if (fputs(token, ctx->fout) == EOF) {
        ctx->ok = 0;
        return;
    }
    ctx->previousToken = token;
}

/* Pre-order serialization of the forest. When `mutator` is given and its
 * location matches the current node id, the mutation is applied virtually:
 * method 0/1 replace the node's output with the mutator node (and its
 * children/siblings), method 3 skips the node (deletion), method 2 emits
 * the mutator node after the current node's output (insert-after). This
 * lets candidates be executed without materializing mutated trees. */
void outputEncodedDataInternal(encodedOutputContext *ctx, parsedTokenNode *node, mutator *mutator) {

    if (ctx == NULL || ctx->fout == NULL || node == NULL || !ctx->ok)
        return;

    if (ctx->totalNum != NULL)
        (*ctx->totalNum)++;

    if (mutator != NULL &&
        mutator->location == node->id) {

        if (mutator->mutateMethod == 0 ||
            mutator->mutateMethod == 1) {

            parsedTokenNode *newNode =
                    mutator->mutatorNode;

            if (newNode == NULL)
                return;

            if (newNode->type != NULL &&
                newNode->type->kind == 1) {
                outputTerminalToken(ctx, newNode->token,
                                    newNode->type->tokenType);
            }

            if (newNode->nextLayer != NULL) {
                outputEncodedDataInternal(
                        ctx,
                        newNode->nextLayer,
                        NULL);
            }

            if (newNode->nextNode != NULL) {
                outputEncodedDataInternal(
                        ctx,
                        newNode->nextNode,
                        NULL);
            }

            return;
        }

        if (mutator->mutateMethod == 3) {
            if (node->nextNode != NULL) {
                outputEncodedDataInternal(
                        ctx,
                        node->nextNode,
                        NULL);
            }

            return;
        }
    }

    if (node->type != NULL &&
        node->type->kind == 1) {
        outputTerminalToken(ctx, node->token, node->type->tokenType);
    }

    if (node->nextLayer != NULL) {
        outputEncodedDataInternal(
                ctx,
                node->nextLayer,
                mutator);
    }

    if (mutator != NULL &&
        mutator->location == node->id &&
        mutator->mutateMethod == 2) {

        if (mutator->mutatorNode != NULL) {
            outputEncodedDataInternal(
                    ctx,
                    mutator->mutatorNode,
                    NULL);
        }
    }
    else if (node->nextNode != NULL) {
        outputEncodedDataInternal(
                ctx,
                node->nextNode,
                mutator);
    }
}

/* Serialize a forest (optionally with one virtual mutation applied) to a
 * stream; *total_num receives the emitted candidate node count. */
int outputEncodedData(FILE *fout, parsedTokenNode *node, mutator *mutator, int *total_num) {
    if (fout == NULL || node == NULL)
        return 0;

    encodedOutputContext context = {
            .fout = fout,
            .totalNum = total_num,
            .previousToken = NULL,
            .ok = 1
    };

    outputEncodedDataInternal(&context, node, mutator);
    if (fflush(fout) != 0)
        context.ok = 0;
    return context.ok;
}

/* ------------------------------------------------------------------ */
/* seed and corpus ownership                                           */
/* ------------------------------------------------------------------ */

/* Wrap a tree and its coverage into a new seed. Takes ownership of both
 * arguments; scheduling metadata starts unassigned (id 0, no owner). */
seed* createSeed(parsedTokenNode *tokens, MapCoverage *coverage, int nodeNums){
    if (!tokens)
        return NULL;
    seed *s = (seed*)malloc(sizeof(seed));
    if (!s)
        return NULL;
    s->tokens = tokens;
    s->coverage = coverage;
    s->nodeNums = nodeNums;
    s->schedId = 0;
    s->owner = SEED_OWNER_NONE;
    s->inCorpus = 0;
    s->signature = NULL;
    s->typeIds = NULL;
    s->typeIdNum = 0;
    s->units = NULL;
    s->unitNum = 0;
    s->termTypeIds = NULL;
    s->termTypeNum = 0;
    s->repCount = 0;
    s->edgeArr = NULL;
    s->edgeNum = 0;
    return s;
}

seed* cloneSeed(seed *src){
    if (!src || !src->tokens)
        return NULL;
    seed *dst = (seed*)malloc(sizeof(seed));
    if (!dst)
        return NULL;
    dst->tokens = copyParsedTokenTree(src->tokens);
    copyParsedTokenTreeLevelProcess(dst->tokens);
    dst->coverage = src->coverage ? map_coverage_copy(src->coverage) : NULL;
    dst->nodeNums = src->nodeNums;
    /* Content-only clone: identity, ownership, lineage and scheduling
     * metadata are deliberately NOT inherited (a clone is a new seed). */
    dst->schedId = 0;
    dst->owner = SEED_OWNER_NONE;
    dst->inCorpus = 0;
    dst->signature = NULL;
    dst->typeIds = NULL;
    dst->typeIdNum = 0;
    dst->units = NULL;
    dst->unitNum = 0;
    dst->termTypeIds = NULL;
    dst->termTypeNum = 0;
    dst->repCount = 0;
    dst->edgeArr = NULL;
    dst->edgeNum = 0;
    return dst;
}

/* Release a seed and unregister its lineage (cached signature, type
 * bitmap and Φc units go with it). Only valid for seeds NOT owned by the
 * corpus. */
void freeSeed(seed *s){
    if (!s)
        return;
    lineageRemove(s);
    if (s->tokens)
        freeParsedTokenNode(s->tokens);
    if (s->coverage)
        map_coverage_free(s->coverage);
    if (s->signature)
        free(s->signature);
    if (s->typeIds)
        free(s->typeIds);
    if (s->units)
        free(s->units);
    if (s->termTypeIds)
        free(s->termTypeIds);
    if (s->edgeArr)
        free(s->edgeArr);
    free(s);
}

/* Free an individually-owned seed; corpus members are skipped (the corpus
 * owns them and frees them itself). */
void freeIndividual(seed *s){
    if (!s) return;
    if (s->inCorpus) return;
    freeSeed(s);
}

/* Create an empty corpus with its global edge-frequency table (hit_count
 * = number of member seeds covering the edge). */
SeedCorpus* corpusCreate(void){
    SeedCorpus *c = (SeedCorpus*)malloc(sizeof(SeedCorpus));
    if (!c)
        return NULL;
    c->size = 0;
    c->capacity = 8;
    c->seeds = (seed**)calloc(c->capacity, sizeof(seed*));
    c->globalEdges = map_coverage_create(DEFAULT_TABLE_SIZE);
    c->initCallCount = 0;
    return c;
}

/* Release every member seed, the seeds array and the global edge table. */
void corpusFree(SeedCorpus *c){
    if (!c)
        return;
    for (int i = 0; i < c->size; i++){
        seed *s = c->seeds[i];
        if (s){
            s->inCorpus = 0;
            freeSeed(s);
        }
    }
    free(c->seeds);
    if (c->globalEdges) map_coverage_free(c->globalEdges);
    free(c);
}

/* Take ownership of (tokens, coverage) as a new corpus member: registers
 * the seed under the active task lineage (or a fresh singleton lineage),
 * increments the per-edge frequencies and appends it. No novelty gate
 * here — callers (admitCandidateIfNovel, bootstrap, loader) decide. */
seed* corpusAdmit(SeedCorpus *c, parsedTokenNode *tokens, MapCoverage *coverage, int nodeNums){
    if (!c || !tokens) return NULL;

    if (c->size >= c->capacity){
        int newCap = c->capacity * 2;
        seed **arr = (seed**)realloc(c->seeds, sizeof(seed*) * newCap);
        if (!arr) return NULL;
        c->seeds = arr;
        c->capacity = newCap;
    }
    seed *s = createSeed(tokens, coverage, nodeNums);
    if (!s)
        return NULL;
    s->inCorpus = 1;
    s->owner = SEED_OWNER_CORPUS;
    if (g_activeLineageId)
        lineageAssign(s, g_activeLineageId);
    else
        lineageOf(s);
    if (coverage){
        for (size_t i = 0; i < coverage->table_size; i++){
            EdgeInfo *e = coverage->table[i];
            while (e){
                map_coverage_increment_edge(c->globalEdges, e->edge_id);
                e = e->next;
            }
        }
    }
    c->seeds[c->size++] = s;
    return s;
}

/* Remove a member seed, decrementing its edge frequencies (entries vanish at
 * zero, so the union of member coverage is preserved exactly by the surviving
 * set). corpusRemove also frees the seed; the Keep variant leaves it alive for
 * callers that still hold references and defer the free themselves. */
static void corpusRemoveInternal(SeedCorpus *c, seed *s, int doFree){
    if (!c || !s) return;
    int idx = -1;
    for (int i = 0; i < c->size; i++){
        if (c->seeds[i] == s){
            idx = i;
            break;
        }
    }
    if (idx < 0)
        return;
    if (s->coverage){
        for (size_t i = 0; i < s->coverage->table_size; i++){
            EdgeInfo *e = s->coverage->table[i];
            while (e){
                map_coverage_decrement_edge(c->globalEdges, e->edge_id);
                e = e->next;
            }
        }
    }
    s->inCorpus = 0;
    if (doFree)
        freeSeed(s);
    for (int i = idx; i < c->size - 1; i++)
        c->seeds[i] = c->seeds[i + 1];
    c->size--;
    c->seeds[c->size] = NULL;
}

void corpusRemove(SeedCorpus *c, seed *s){
    corpusRemoveInternal(c, s, 1);
}

void corpusRemoveKeep(SeedCorpus *c, seed *s){
    corpusRemoveInternal(c, s, 0);
}

/* |E(coverage) \ E(globalEdges)| against the live corpus table. */
size_t corpusNewEdgeCount(SeedCorpus *c, MapCoverage *coverage){
    return map_coverage_count_new_edges(coverage, c ? c->globalEdges : NULL);
}

/* R_Q = sum over the coverage's edges of 1/(1 + corpus frequency). */
double corpusRareContribution(SeedCorpus *c, MapCoverage *coverage){
    return map_coverage_rare_edge_contribution(coverage, c ? c->globalEdges : NULL);
}

/* Execute the serialized tree on the target and return its edge coverage
 * (one target execution; stats/phase accounting inside). Pipe mode uses
 * the persistent forkserver; on child death it permanently falls back to
 * the file-batch system() path. Caller owns the returned table (NULL on
 * failure). */
MapCoverage* evaluateTreeCoverage(parsedTokenNode *tokens){
    if (!tokens)
        return NULL;

    /* Pipe mode: serialize to memory, execute via persistent fork server. */
    if (g_use_pipe && g_fsrv.active){
        char *buf = NULL;
        size_t buflen = 0;
        FILE *ms = open_memstream(&buf, &buflen);
        if (!ms) return NULL;
        int serialized = semanticWritePrefix(ms) &&
            outputEncodedData(ms, tokens, NULL, NULL) &&
            semanticWriteSuffix(ms);
        if (fclose(ms) != 0)
            serialized = 0;
        if (!serialized){
            free(buf);
            return NULL;
        }

        statsAddTargetExecs(1);
        statsPhaseBegin(STATS_PHASE_TARGET_EXEC);
        MapCoverage *cov = NULL;
        int crashed = 0;
        if (fsrv_client_exec(&g_fsrv, buf, buflen, &cov, &crashed) != 0){
            /* showmap child died — fall back to system() for this call. */
            g_use_pipe = 0;
            fprintf(stderr, "[!] pipe mode showmap died, falling back to system()\n");
        }
        statsPhaseEnd(STATS_PHASE_TARGET_EXEC);
        statsPollPeakRSS();
        free(buf);
        if (g_use_pipe)
            return cov;
        /* if we fell back, continue to the system() path below */
    }

    const char *seedFile  = "seeds/eval";
    const char *resultFile = "results/eval";

    FILE *f = fopen(seedFile, "w");
    if (!f) return NULL;
    int serialized = semanticWritePrefix(f) &&
        outputEncodedData(f, tokens, NULL, NULL) &&
        semanticWriteSuffix(f);
    if (fclose(f) != 0)
        serialized = 0;
    if (!serialized){
        remove(seedFile);
        return NULL;
    }

    statsAddTargetExecs(1);
    statsPhaseBegin(STATS_PHASE_TARGET_EXEC);
    {
        char cmd[512];
        snprintf(cmd, sizeof(cmd), "./afl-showmap -t %d -i seeds/ -r -o results -- %s @@",
                 EXECUTE_MAXIMUM_TIME_MS, EXECUTE_TARGET_COMMAND);
        system(cmd);
    }
    statsPhaseEnd(STATS_PHASE_TARGET_EXEC);
    statsPollPeakRSS();

    MapCoverage *cov = map_coverage_create(DEFAULT_TABLE_SIZE);
    if (!map_coverage_load_from_file(cov, resultFile)){
        map_coverage_free(cov);
        cov = NULL;
    }
    remove(seedFile);
    remove(resultFile);
    return cov;
}

/* Append one fusion entry (ownership of tree/coverage moves in). */
void fusionSetAdd(FusionEntry **arr, int *size, int *cap,
                  parsedTokenNode *tokens, MapCoverage *coverage, int nodeNums){
    if (*size >= *cap){
        int nc = (*cap > 0) ? (*cap * 2) : 8;
        FusionEntry *na = (FusionEntry*)realloc(*arr, sizeof(FusionEntry) * nc);
        if (!na)
            return;
        *arr = na;
        *cap = nc;
    }
    (*arr)[*size].tokens = tokens;
    (*arr)[*size].coverage = coverage;
    (*arr)[*size].nodeNums = nodeNums;
    (*size)++;
}

/* Render a candidate index as its file name (file-batch path). */
void idxToStr(int idx, char *buf, size_t bufsz){
    snprintf(buf, bufsz, "%d", idx);
}

/* Materialize a candidate: copy the base tree, apply the mutation in
 * place, and return the mutated tree (the mutator's initTokens). */
parsedTokenNode* materializeCandidate(parsedTokenNode *baseTree, mutator *m){
    if (!baseTree || !m) return NULL;
    parsedTokenNode *copy = copyParsedTokenTree(baseTree);
    if (!copy)
        return NULL;
    copyParsedTokenTreeLevelProcess(copy);
    m->initTokens = copy;
    applyMutate(m);
    return m->initTokens;
}

static void freePendingMutatorList(mutator *head){
    while (head){
        mutator *next = head->next;
        if (head->mutateMethod != 3 && head->mutatorNode)
            freeParsedTokenNode(head->mutatorNode);
        free(head);
        head = next;
    }
}

/* Compute the whole batch's coverage potential before any admission.  The
 * live global table is unchanged during target execution, so this provides
 * the same frozen step snapshot without copying the complete corpus map. */
static void computeFrozenPotential(SeedCorpus *corpus, subSeed *candidate){
    if (!candidate || !candidate->coverage)
        return;
    MapCoverage *base = corpus ? corpus->globalEdges : NULL;
    candidate->potential.new_edges =
        map_coverage_count_new_edges(candidate->coverage, base);
    candidate->potential.rare_contribution =
        map_coverage_rare_edge_contribution(candidate->coverage, base);
}

/* Immediate new-edge admission for one executed candidate.  Potentials have
 * already been frozen for the complete batch; this function only applies the
 * live novelty gate, materializes the tree and stores a corpus-owned copy. */
static void admitCandidateIfNovel(SeedCorpus *corpus,
                                  parsedTokenNode *baseTree,
                                  subSeed *candidate,
                                  parsedTokenNode **materializedOut){
    if (!corpus || !baseTree || !candidate || !candidate->coverage ||
        !candidate->mutator || !materializedOut)
        return;

    if (corpusNewEdgeCount(corpus, candidate->coverage) == 0)
        return;

    STATS_INC_NEW_EDGE_CAND();

    parsedTokenNode *candidateTree = materializeCandidate(baseTree, candidate->mutator);
    if (!candidateTree)
        return;

    candidate->consumed = 1;
    *materializedOut = candidateTree;

    parsedTokenNode *corpusTree = copyParsedTokenTree(candidateTree);
    if (!corpusTree)
        return;
    copyParsedTokenTreeLevelProcess(corpusTree);

    MapCoverage *corpusCoverage = map_coverage_copy(candidate->coverage);
    if (!corpusCoverage){
        freeParsedTokenNode(corpusTree);
        return;
    }

    seed *admitted = corpusAdmit(corpus, corpusTree, corpusCoverage, candidate->nodeNums);
    if (!admitted){
        freeParsedTokenNode(corpusTree);
        map_coverage_free(corpusCoverage);
        return;
    }

    if (admitted && g_activeLineageId)
        lineageAssign(admitted, g_activeLineageId);

    candidate->admitted = 1;
    STATS_INC_CANDIDATE_ADMITTED();
}

/* ------------------------------------------------------------------ */
/* path relinking (PR kernel)                            */
/* ------------------------------------------------------------------ */

/* Trajectory-state reporting hook: called after every completed trajectory
 * advance with the current state (read-only; the hook clones what it keeps). */
static PrStateHook g_prStateHook = NULL;
static void *g_prStateCtx = NULL;

void prSetStateHook(PrStateHook hook, void *ctx){
    g_prStateHook = hook;
    g_prStateCtx = ctx;
}

/*
 * Run one relinking trajectory from initialSeed toward guideSeed.
 *
 * Loop while distance > ALPHA * D0: build the complete grammar-constrained
 * neighborhood (mutate()), execute every candidate, derive its observed
 * structure/behaviour delta, and sample the next state from at most GAMMA
 * highest-potential candidates.  GSD remains a strict eligibility condition,
 * not a potential score. Candidates discovering live new edges are admitted
 * to the corpus before descent selection. States
 * entering the fusion region (distance < BETA * D0) are archived in the
 * fusion set. The returned PRResult moves the best fusion entry out (or a
 * copy of the initial seed when nothing fused, flagged sameAsInitial);
 * stepsExecuted/timeLimited report progress and cooperative-stop status.
 * Inputs are only read; checkTime() returning 1 stops after the current
 * step. Crash candidates are persisted under exception/.
 */
PRResult pathRelinking(seed *initialSeed, seed *guideSeed, SeedCorpus *corpus, int (*checkTime)(void)){
    PRResult result;
    result.tokens = NULL;
    result.coverage = NULL;
    result.nodeNums = 0;
    result.stepsExecuted = 0;
    result.candidates = 0;
    result.sameAsInitial = 0;
    result.timeLimited = 0;

    if (!initialSeed || !guideSeed || !corpus ||
        !initialSeed->tokens || !guideSeed->tokens)
        return result;

    STATS_INC_PR_INVOCATION();
    STATS_INC_DOUBLE_SEED_OP();
    statsAddGSDCall(1);

    static int globalCrashId = 0;  /* crash seed counter, persists across PR calls */
    int originalDistance = parsedTokenDistance(initialSeed->tokens, guideSeed->tokens, NULL, NULL);
    if (originalDistance <= 0){
        result.tokens = copyParsedTokenTree(initialSeed->tokens);
        if (result.tokens)
            copyParsedTokenTreeLevelProcess(result.tokens);
        result.coverage = initialSeed->coverage ? map_coverage_copy(initialSeed->coverage) : NULL;
        result.nodeNums = initialSeed->nodeNums;
        result.sameAsInitial = 1;
        return result;
    }

    seed *current = createSeed(
        copyParsedTokenTree(initialSeed->tokens),
        initialSeed->coverage ? map_coverage_copy(initialSeed->coverage) : NULL,
        initialSeed->nodeNums);
    if (current && current->tokens)
        copyParsedTokenTreeLevelProcess(current->tokens);
    if (!current || !current->tokens){
        if (current)
            freeSeed(current);
        result.tokens = copyParsedTokenTree(initialSeed->tokens);
        if (result.tokens)
            copyParsedTokenTreeLevelProcess(result.tokens);
        result.coverage = initialSeed->coverage
            ? map_coverage_copy(initialSeed->coverage) : NULL;
        result.nodeNums = initialSeed->nodeNums;
        result.sameAsInitial = 1;
        return result;
    }

    int sfdActive = prSfdEnabled();
    SFDModel *sfdModel = sfdActive ? prSfdModel() : NULL;
    if (sfdActive && !sfdModel)
        sfdActive = 0;
    SFDTrace sfdTrace;
    sfdTraceInit(sfdModel, &sfdTrace);

    int distance = originalDistance;
    int guideItemsNum = guideSeed->nodeNums;

    FusionEntry *fusionSet = NULL;
    int fusionSetSize = 0, fusionSetCap = 0;
    int stepsDone = 0;
    int timeLimited = 0;
    int traceAborted = 0;

    printf("=== Path Relinking Begin ===\n");
    printf("[i] Initial Distance: %d\n", originalDistance);

    while (distance > ALPHA * originalDistance){
        if (checkTime && checkTime()){
            timeLimited = 1;
            break;
        }
        printf("[c] Current Distance %d\n", distance);
        mutator *mutatorSet = mutate(current->tokens, guideSeed->tokens, current->nodeNums, guideItemsNum);
        int mutatorNum = 0;
        for (mutator *p = mutatorSet; p != NULL; p = p->next)
            mutatorNum++;
        statsAddCandidateTotal(mutatorNum);
        if (mutatorNum == 0)
            break;

        subSeed *arr = (subSeed*)calloc(mutatorNum, sizeof(subSeed));
        if (!arr){
            freePendingMutatorList(mutatorSet);
            traceAborted = 1;
            break;
        }
        parsedTokenNode **materialized =
            (parsedTokenNode**)calloc(mutatorNum, sizeof(parsedTokenNode*));
        if (!materialized){
            free(arr);
            freePendingMutatorList(mutatorSet);
            traceAborted = 1;
            break;
        }

        char idxStr[32];
        int idx = 0;
        for (mutator *p = mutatorSet; p != NULL; p = p->next, idx++){
            arr[idx].mutator = p;
            arr[idx].distance = p->distance;
            arr[idx].consumed = 0;
            arr[idx].admitted = 0;
            arr[idx].coverage = NULL;
            p->mutatedNum = 0;
        }

        statsAddTargetExecs(mutatorNum);
        statsAddCandidateExecuted(mutatorNum);
        result.candidates += mutatorNum;   /* per-direction executed count */
        statsPhaseBegin(STATS_PHASE_TARGET_EXEC);

        if (g_use_pipe && g_fsrv.active){
            /* Pipe mode: execute each candidate via the persistent fork server. */
            int pipe_ok = 1;
            for (idx = 0; idx < mutatorNum && pipe_ok; idx++){
                char *buf = NULL; size_t buflen = 0;
                FILE *ms = open_memstream(&buf, &buflen);
                if (!ms){ pipe_ok = 0; break; }
                int serialized = semanticWritePrefix(ms) &&
                    outputEncodedData(ms, current->tokens,
                                      arr[idx].mutator,
                                      &arr[idx].mutator->mutatedNum) &&
                    semanticWriteSuffix(ms);
                if (fclose(ms) != 0)
                    serialized = 0;
                arr[idx].nodeNums = arr[idx].mutator->mutatedNum;

                if (!serialized){
                    free(buf);
                    arr[idx].consumed = 1;
                    arr[idx].potential.new_edges = 0;
                    arr[idx].potential.rare_contribution = 0.0;
                    continue;
                }

                MapCoverage *cov = NULL;
                int crashed = 0;
                if (fsrv_client_exec(&g_fsrv, buf, buflen, &cov, &crashed) != 0){
                    pipe_ok = 0;
                    g_use_pipe = 0;
                    fprintf(stderr, "[!] pipe mode showmap died, falling back to system()\n");
                }
                free(buf);

                if (g_use_pipe){
                    if (crashed || !cov || cov->unique_edges == 0){
                        statsAddCrash(1);
                        if (current->tokens){
                            parsedTokenNode *crashTree = materializeCandidate(current->tokens, arr[idx].mutator);
                            if (crashTree){
                                char *saved = saveExceptionSeedByTree(crashTree, EXCEPTION_DIR, globalCrashId++);
                                if (saved) free(saved);
                                freeParsedTokenNode(crashTree);
                            }
                        }
                        arr[idx].consumed = 1;
                        arr[idx].coverage = NULL;
                        arr[idx].potential.new_edges = 0;
                        arr[idx].potential.rare_contribution = 0.0;
                        if (cov) map_coverage_free(cov);
                    } else {
                        arr[idx].coverage = cov;
                    }
                }
            }
            statsPhaseEnd(STATS_PHASE_TARGET_EXEC);
            statsPollPeakRSS();
            if (!g_use_pipe){
                /* fell back: redo the candidate numbering for the system() path */
                int i2 = 0;
                for (mutator *p = mutatorSet; p != NULL; p = p->next, i2++){
                    if (arr[i2].coverage){
                        map_coverage_free(arr[i2].coverage);
                        arr[i2].coverage = NULL;
                    }
                    if (materialized[i2]){
                        freeParsedTokenNode(materialized[i2]);
                        materialized[i2] = NULL;
                    }
                    arr[i2].mutator = p;
                    arr[i2].nodeNums = 0;
                    arr[i2].consumed = 0;
                    arr[i2].admitted = 0;
                    arr[i2].potential.new_edges = 0;
                    arr[i2].potential.rare_contribution = 0.0;
                    p->mutatedNum = 0;
                }
            }
        }

        if (!g_use_pipe){
            /* Fallback system() path: write N seed files, one showmap batch. */
            int serializedCount = 0;
            for (idx = 0; idx < mutatorNum; idx++){
                idxToStr(idx, idxStr, sizeof(idxStr));
                char loc[80];
                snprintf(loc, sizeof(loc), "seeds/%s", idxStr);
                FILE *fout = fopen(loc, "w");
                if (fout){
                    int serialized = semanticWritePrefix(fout) &&
                        outputEncodedData(
                            fout, current->tokens, arr[idx].mutator,
                            &arr[idx].mutator->mutatedNum) &&
                        semanticWriteSuffix(fout);
                    if (fclose(fout) != 0)
                        serialized = 0;
                    if (serialized)
                        serializedCount++;
                    else {
                        remove(loc);
                        arr[idx].consumed = 1;
                    }
                }
                else {
                    arr[idx].consumed = 1;
                }
                arr[idx].nodeNums = arr[idx].mutator->mutatedNum;
            }

            if (serializedCount > 0){
                char prCmd[256];
                snprintf(prCmd, sizeof(prCmd), "./afl-showmap -t %d -i seeds/ -r -o results -- %s @@",
                         EXECUTE_MAXIMUM_TIME_MS, EXECUTE_TARGET_COMMAND);
                system(prCmd);
            }
            statsPhaseEnd(STATS_PHASE_TARGET_EXEC);
            statsPollPeakRSS();

            for (idx = 0; idx < mutatorNum; idx++){
                idxToStr(idx, idxStr, sizeof(idxStr));
                char rloc[200], sloc[200], mloc[200];
                snprintf(rloc, sizeof(rloc), "results/%s", idxStr);
                snprintf(sloc, sizeof(sloc), "seeds/%s", idxStr);
                snprintf(mloc, sizeof(mloc), "results/%s.abnormal", idxStr);

                if (arr[idx].consumed){
                    remove(rloc);
                    remove(sloc);
                    remove(mloc);
                    continue;
                }

                if (isCrashResultFile(rloc)  || access(mloc, F_OK) == 0){
                    statsAddCrash(1);
                    if (current->tokens){
                        parsedTokenNode *crashTree = materializeCandidate(current->tokens, arr[idx].mutator);
                        if (crashTree){
                            char *saved = saveExceptionSeedByTree(crashTree, EXCEPTION_DIR, globalCrashId++);
                            if (saved)
                                free(saved);
                            freeParsedTokenNode(crashTree);
                        }
                    }
                    arr[idx].consumed = 1;
                    arr[idx].coverage = NULL;
                    arr[idx].potential.new_edges = 0;
                    arr[idx].potential.rare_contribution = 0.0;
                    remove(rloc);
                    remove(sloc);
                    remove(mloc);
                    continue;
                }
                MapCoverage *cov = map_coverage_create(DEFAULT_TABLE_SIZE);
                if (cov && map_coverage_load_from_file(cov, rloc))
                    arr[idx].coverage = cov;
                else if (cov)
                    map_coverage_free(cov);
                remove(rloc); remove(sloc);
            }
        }

        /* Freeze every score against the same pre-admission corpus table,
         * then retain the original enumeration order for the live novelty
         * gate.  This removes an O(|E_corpus|) map copy per PR step. */
        for (idx = 0; idx < mutatorNum; idx++)
            if (arr[idx].coverage)
                computeFrozenPotential(corpus, &arr[idx]);
        for (idx = 0; idx < mutatorNum; idx++)
            if (arr[idx].coverage)
                admitCandidateIfNovel(corpus, current->tokens, &arr[idx],
                                      &materialized[idx]);

        int N = 0;
        int *validIdx = (int*)malloc(sizeof(int) * mutatorNum);
        if (!validIdx){
            traceAborted = 1;
            for (idx = 0; idx < mutatorNum; idx++){
                if (arr[idx].mutator && !arr[idx].consumed &&
                    arr[idx].mutator->mutateMethod != 3)
                    freeParsedTokenNode(arr[idx].mutator->mutatorNode);
                if (arr[idx].coverage) map_coverage_free(arr[idx].coverage);
                if (materialized[idx]) freeParsedTokenNode(materialized[idx]);
                free(arr[idx].mutator);
            }
            free(arr);
            free(materialized);
            break;
        }
        for (idx = 0; idx < mutatorNum; idx++){
            if (arr[idx].coverage && arr[idx].distance >= 0 && arr[idx].distance < distance)
                validIdx[N++] = idx;
        }
        statsAddCandidateValid(N);
        stepsDone++;

        if (N == 0){
            for (idx = 0; idx < mutatorNum; idx++){
                if (arr[idx].mutator && !arr[idx].consumed && arr[idx].mutator->mutateMethod != 3)
                    freeParsedTokenNode(arr[idx].mutator->mutatorNode);
                if (arr[idx].coverage) map_coverage_free(arr[idx].coverage);
                free(arr[idx].mutator);
                if (materialized[idx])
                    freeParsedTokenNode(materialized[idx]);
            }
            free(arr);
            free(materialized);
            free(validIdx);
            break;
        }

        int gamma = GAMMA > 0 ? GAMMA : 1;
        int eliteCapacity = gamma < N ? gamma : N;
        int *elite = (int*)malloc((size_t)eliteCapacity * sizeof(int));
        int sel = -1;
        if (elite){
            SFDNeighborhood neighborhood = {
                .current = current,
                .guide = guideSeed,
                .candidates = arr,
                .valid_indices = validIdx,
                .valid_count = N,
                .current_distance = distance,
                .original_distance = originalDistance,
                .gamma = gamma
            };
            SFDChoice choice = {
                .selected_index = -1,
                .elite_count = 0,
                .elite_indices = elite,
                .elite_capacity = eliteCapacity
            };
            statsPhaseBegin(STATS_PHASE_PR_CANDIDATE);
            int selected = sfdActive
                ? sfdSelectDescent(sfdModel, &sfdTrace, &neighborhood, &choice)
                : sfdSelectLegacyDescent(&neighborhood, &choice);
            if (!selected && sfdActive){
                sfdModelRecordFallback(sfdModel);
                selected = sfdSelectLegacyDescent(&neighborhood, &choice);
            }
            statsPhaseEnd(STATS_PHASE_PR_CANDIDATE);
            if (selected)
                sel = choice.selected_index;
            free(elite);
        }
        if (sel < 0){
            if (sfdActive)
                sfdModelRecordFallback(sfdModel);
            sel = validIdx[rand() % N];
        }

        mutator *sm = arr[sel].mutator;
        if (materialized[sel]){
            if (current->tokens)
                freeParsedTokenNode(current->tokens);
            current->tokens = materialized[sel];
            materialized[sel] = NULL;
        } else if (!arr[sel].consumed){
            sm->initTokens = current->tokens;
            applyMutate(sm);
            current->tokens = sm->initTokens;
            arr[sel].consumed = 1;
        }
        if (current->coverage)
            map_coverage_free(current->coverage);
        current->coverage = arr[sel].coverage;
        arr[sel].coverage = NULL;
        current->nodeNums = arr[sel].nodeNums;
        distance = arr[sel].distance;

        if (distance < BETA * originalDistance){
            parsedTokenNode *pt = copyParsedTokenTree(current->tokens);
            if (pt){
                copyParsedTokenTreeLevelProcess(pt);
                MapCoverage *pc = current->coverage ? map_coverage_copy(current->coverage) : NULL;
                fusionSetAdd(&fusionSet, &fusionSetSize, &fusionSetCap, pt, pc, current->nodeNums);
	    }
        }

        /* Report the advanced trajectory state to the outer scheduler
         * (Bridge admission decided there; this seed stays read-only). */
        if (g_prStateHook && current)
            g_prStateHook(current, g_prStateCtx);

        for (idx = 0; idx < mutatorNum; idx++){
            if (arr[idx].mutator && !arr[idx].consumed && arr[idx].mutator->mutateMethod != 3)
                freeParsedTokenNode(arr[idx].mutator->mutatorNode);
            if (arr[idx].coverage)
                map_coverage_free(arr[idx].coverage);
            if (materialized[idx])
                freeParsedTokenNode(materialized[idx]);
            free(arr[idx].mutator);
        }
        free(arr);
        free(materialized);
        free(validIdx);
    }

    if (fusionSetSize == 0){
        sfdTraceFinish(sfdModel, &sfdTrace, timeLimited || traceAborted);
        result.tokens = copyParsedTokenTree(initialSeed->tokens);
        if (result.tokens)
            copyParsedTokenTreeLevelProcess(result.tokens);
        result.coverage = initialSeed->coverage ? map_coverage_copy(initialSeed->coverage) : NULL;
        result.nodeNums = initialSeed->nodeNums;
        result.sameAsInitial = 1;
        result.stepsExecuted = stepsDone;
        result.timeLimited = timeLimited;
        free(fusionSet);
        if (current){
            if (current->tokens) freeParsedTokenNode(current->tokens);
            if (current->coverage) map_coverage_free(current->coverage);
            free(current);
        }
        printf("=== Path Relinking End ===\n");
        statsSetCrashTotal(globalCrashId);
        return result;
    }

    int bestIdx = 0;
    double bestR = -1.0;
    for (int k = 0; k < fusionSetSize; k++){
        double r = corpusRareContribution(corpus, fusionSet[k].coverage);
        if (r > bestR){
            bestR = r;
            bestIdx = k;
        }
    }
    result.tokens = fusionSet[bestIdx].tokens;
    result.coverage = fusionSet[bestIdx].coverage;
    result.nodeNums = fusionSet[bestIdx].nodeNums;
    result.stepsExecuted = stepsDone;
    result.timeLimited = timeLimited;
    sfdTraceFinish(sfdModel, &sfdTrace, timeLimited || traceAborted);
    for (int k = 0; k < fusionSetSize; k++){
        if (k == bestIdx)
            continue;
        if (fusionSet[k].tokens)
            freeParsedTokenNode(fusionSet[k].tokens);
        if (fusionSet[k].coverage)
            map_coverage_free(fusionSet[k].coverage);
    }
    free(fusionSet);

    if (current){
        if (current->tokens)
            freeParsedTokenNode(current->tokens);
        if (current->coverage)
            map_coverage_free(current->coverage);
        free(current);
    }
    printf("=== Path Relinking End ===\n");

    statsSetCrashTotal(globalCrashId);
    return result;
}
