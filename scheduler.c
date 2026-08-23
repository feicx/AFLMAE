/*
 * scheduler.c — generation-based Master-Apprentice Evolution.
 *
 * Active framework:
 *   - fixed M/A populations execute P complete matching rounds;
 *   - one Pair is the single directed operator PR(A,M);
 *   - only PathSet's final R_Q enters the generation return archive;
 *   - the next M population is selected exclusively from that archive;
 *   - A selection prioritizes unused external seeds, then ready Q/Bridge/
 *     former-M seeds under the MU pair-count tabu; Generator fills gaps;
 *   - Link(A<-M) is grammar/semantic feasibility, while global rare-edge
 *     responsibility and DiPri-style coverage isolation drive Pareto matching.
 *
 * The older scheduler helpers remain below as private compatibility code for
 * existing experiment-log structures; schedRunRound() uses only G-MAE.
 *
 * Legacy design retained for source-level comparison:
 * Outer framework around the untouched PR kernel:
 *   - one master-apprentice SESSION = one scheduling quantum q; the teach
 *     direction PR(A,M) always runs, the feedback direction PR(M,A) only
 *     when eligible (§10);
 *   - every executed direction settles into O_d = <g, kappa, cands, wall,
 *     ok>; each seed keeps the last K_Pop exposures per ROLE (Guide /
 *     Initial), and role states (ACTIVE/PROVISIONAL/DECLINING/INEFFECTIVE,
 *     RECEPTIVE/UNTESTED/...) are DERIVED per round — one costly success
 *     cannot clear accumulated cost evidence;
 *   - teachers/apprentices are bounded views over a stable-id registry;
 *     group selection orders by role-state tier, then a 5-dim capability
 *     vector <Eff^time, Eff^exec, Rel, R_Q, Under>, with D_Φ separation;
 *   - pairing admissibility (U-migration + behavioral difference) and the
 *     static priority keys (T_min/T_Σ/B_t^R, fairness) are kept, PRECEDED
 *     by directed-benefit keys <Eff_D^time, Eff_D^exec, Rel_G, Rel_I>;
 *     the L_t^+ benefit filter keeps maximum matching on worthwhile edges
 *     with a minimum-verification fallback;
 *   - PR and the Generator compete per slot under one maintenance-interval
 *     efficiency ledger with guaranteed minimum observation (§13/§14);
 *   - Bridge stores at most ONE best non-persistent result per direction
 *     and tracks conversion credit (ConvPrior) per participation (§15);
 *   - tau_P / tau_L cooldowns, family keys and without-replacement
 *     rotation measured in quanta; source-aware four-phase scheduling;
 *     coverage-preserving corpus maintenance every NCYCLE quanta.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <time.h>

#include "scheduler.h"
#include "constant.h"
#include "parser.h"
#include "scanner.h"
#include "generator.h"
#include "stats.h"

/* Scheduler-private ownership class for final R_Q seeds.  SeedOwner remains
 * ABI-compatible with the uploaded semantic branch. */
#define SEED_OWNER_EVOLUTION 4

/* parsedTokenDistance returns INT_MAX/4 on infeasible pairs. */
#define SCHED_GSD_INF (INT_MAX / 4)
#define SCHED_TEACHER_CANDIDATE_BUDGET 12000L
#define SCHED_TEACHER_WALL_BUDGET 45.0

typedef enum {
    SCHED_SRC_INIT = 0,   /* initial corpus seed */
    SCHED_SRC_PR,         /* admitted during a PR task / trajectory state */
    SCHED_SRC_GEN         /* produced by the Generator */
} SeedSource;

typedef enum {
    SCHED_SOURCE_CORPUS = 0,
    SCHED_SOURCE_BRIDGE,
    SCHED_SOURCE_GENERATOR
} SchedulerSource;

typedef enum {
    SCHED_PHASE_DISCOVER = 0,
    SCHED_PHASE_ASSIMILATE,
    SCHED_PHASE_TRANSFER,
    SCHED_PHASE_VERIFY
} SchedulerPhase;

static const char *schedulerPhaseName(int phase){
    switch (phase){
        case SCHED_PHASE_DISCOVER:   return "DISCOVER";
        case SCHED_PHASE_ASSIMILATE: return "ASSIMILATE";
        case SCHED_PHASE_TRANSFER:   return "TRANSFER";
        case SCHED_PHASE_VERIFY:     return "VERIFY";
        default:                     return "UNKNOWN";
    }
}

static const char *schedulerSourceName(int source){
    switch (source){
        case SCHED_SOURCE_CORPUS:    return "CORPUS";
        case SCHED_SOURCE_BRIDGE:    return "BRIDGE";
        case SCHED_SOURCE_GENERATOR: return "GENERATOR";
        default:                     return "UNKNOWN";
    }
}

typedef enum {
    GROUP_MODE_FULL = 0,        /* regular full refresh */
    GROUP_MODE_KEEP_TEACHERS,   /* z == 1: keep teachers, rebuild apprentices */
    GROUP_MODE_REBUILD_EXCL     /* z >= 2: rebuild both, prev teachers excluded first */
} GroupMode;

/* Role identifiers for the experience windows. */
#define SCHED_ROLE_G 0   /* seed acted as Guide */
#define SCHED_ROLE_I 1   /* seed acted as Initial */

/* Result of one directed PR execution d = (initial, guide):
 * g = new global edges, kappa = corpus admissions, cands = executed
 * candidates, b = Bridge submissions (0/1 at direction granularity),
 * wall = wall-clock seconds, ok = 1[kappa > 0]. */
typedef struct {
    int g, kappa, cands, b;
    double wall;
    int ok;
    int fused;
    int timeLimited;
} DirOutcome;

/* Directed-pair history (sparse, only actually-executed directions). */
typedef struct {
    unsigned long iid, gid;     /* initial id, guide id (ordered by role) */
    int count, succ, edges, adm, cands;
    double wall;
} DirRule;

/* Per-source efficiency statistics inside one maintenance interval
 * (design doc §13); index 0 = PR, 1 = Generator. */
typedef struct {
    long deltaEdges;            /* new global edges discovered */
    long execs;                 /* executed candidate/target counts */
    double wall;                /* accumulated wall-clock seconds */
} SrcStat;

/* ------------------------------------------------------------------ */
/* small helpers                                                       */
/* ------------------------------------------------------------------ */

typedef struct {
    unsigned long *v;
    int n, cap;
} IdList;

static void idPush(IdList *l, unsigned long id){
    if (l->n >= l->cap){
        int nc = l->cap ? l->cap * 2 : 16;
        unsigned long *nv = (unsigned long*)realloc(l->v, sizeof(unsigned long) * nc);
        if (!nv)
            return;
        l->v = nv;
        l->cap = nc;
    }
    l->v[l->n++] = id;
}

static int idHas(const IdList *l, unsigned long id){
    for (int i = 0; i < l->n; i++)
        if (l->v[i] == id)
            return 1;
    return 0;
}

static void idRemoveValue(IdList *l, unsigned long id){
    for (int i = 0; i < l->n; i++){
        if (l->v[i] == id){
            for (int j = i; j < l->n - 1; j++)
                l->v[j] = l->v[j + 1];
            l->n--;
            return;
        }
    }
}

static unsigned long pairKeyHash(unsigned long a, unsigned long b){
    unsigned long lo = a < b ? a : b;
    unsigned long hi = a < b ? b : a;
    return (lo * 2654435761ul) ^ (hi + 0x9E3779B9ul);
}

/* ------------------------------------------------------------------ */
/* registry and scheduler state                                        */
/* ------------------------------------------------------------------ */

typedef struct {
    unsigned long id;
    seed *s;                  /* NULL once the seed has been freed */
    int owner;                /* SeedOwner */
    int source;               /* SeedSource */
    unsigned long lineageId;
    unsigned long familyKey;
    int taskUses;             /* U(S) */
    long lastQuantum;
    int offspringCur;         /* corpus offspring this round */
    int offspringPrev;        /* corpus offspring previous round */
    int bridgeFails;          /* consecutive non-converting Bridge trials */
    int everScheduled;
    long birthQuantum;
    /* G-MAE lifecycle.  The tabu clock is the number of completed directed
     * PR pairs, not scheduler calls or PR steps. */
    long apprenticeReadyAt;
    int externalPriorityUsed;
    double coverageDistanceSum;
    /* role-experience windows (design doc §5): the last K_POP exposures of
     * this seed as Guide and as Initial; metrics are derived on demand. */
    DirOutcome *winG;
    int winGHead, winGCount;
    DirOutcome *winI;
    int winIHead, winICount;
    /* Bridge conversion bookkeeping (design doc §15) */
    int bridgeTrials;
    int bridgeConverts;
    long recentTeacherCandidates;
    double recentTeacherWall;
} SchedMeta;

typedef struct {
    unsigned long lo, hi;     /* unordered seed id pair */
    long nextQuantum;         /* tau_P */
    int count;                /* SeenPairs usage count */
} PairRule;

typedef struct {
    unsigned long lo, hi;     /* unordered family key pair */
    long nextQuantum;         /* tau_L */
} FamRule;

typedef struct {
    unsigned long lo, hi;
    int d;
} GsdEntry;

/* Pair-metrics cache keyed by the ordered role pair (M,A).  Static Link data
 * is computed once; behavior weights refresh against the frozen live Corpus
 * frequency table at each scheduling boundary. */
typedef struct {
    unsigned long lo, hi;
    long ver;
    double bR;
    double bM, bA;          /* directed rare behavior M\\A and A\\M */
    int ok, reach, deltaNonEmpty, uAM, uMA, unionUnits, aux1, aux2;
} PMEntry;

typedef struct {
    unsigned long mid, aid;     /* directed role identity M -> A */
} GenPairRule;

struct Scheduler {
    SeedCorpus *corpus;
    long quantum;
    long taskIndex;
    int sourceStagnation[2]; /* PR and Generator stop independently */
    int phase;                /* SchedulerPhase */
    long quantaSinceMaint;
    int rounds;
    int generation;
    int roundInGeneration;
    int groupsReady;
    int recoveryMode;
    int finished;

    SchedMeta **metaBlocks;  /* META_BLOCK-sized chunks; entries never move */
    int metaBlockCount;
    int metaCount;           /* ids are dense: entry i has id i+1 */
    unsigned long nextId;
    int registeredUpTo;       /* corpus watermark for increment scans */

    seed **bridge;            /* owned, |bridge| <= K_POP */
    int bridgeCount;
    seed **temps;             /* generator temp set, owned, this round only */
    int tempCount, tempCap;
    seed **reap;              /* mid-round retired seeds, freed at round end */
    int reapCount, reapCap;
    seed **teachers;          /* round view */
    int teacherCount;
    seed **apps;              /* round view */
    int appCount;

    /* G-MAE ownership.  Only final PathSet returns enter returns[].
     * activeOwned[] keeps selected non-corpus M/A seeds alive across all
     * P pair rounds of one generation. */
    seed **returns;
    int returnCount, returnCap;
    seed **activeOwned;
    int activeOwnedCount, activeOwnedCap;
    GenPairRule *genPairs;
    int genPairCount, genPairCap;

    IdList prevTeachers, prevApps, frontier, roundNew, genRound;
    IdList rrFams, rrSeeds;   /* without-replacement rotation state */

    PairRule *pairs;
    int pairCount, pairCap;
    FamRule *fams;
    int famCount, famCap;
    GsdEntry *gsd;
    int gsdCount, gsdCap;
    PMEntry *pmc;             /* pair-metrics cache keyed by (lo, hi) ids */
    int pmcCount, pmcCap;
    long pmVer;               /* bumped per round: bR weight refresh token */

    DirRule *dirs;            /* directed-pair history (sparse) */
    int dirCount, dirCap;
    SrcStat src[2];           /* per-maintenance-interval PR/Gen statistics */
    unsigned long qualShotId; /* this round's guide-qualification candidate */
    int qualShotUsed;
    int (*timeCheck)(void);
    int timeUp;
};

static Scheduler *g_sched = NULL;

int schedTimeUp(void){
    return (g_sched && g_sched->timeUp) ? 1 : 0;
}

void schedNotifyTimeUp(void){
    if (g_sched)
        g_sched->timeUp = 1;
}

void schedSetTimeCheck(Scheduler *s, int (*checkTime)(void)){
    if (s)
        s->timeCheck = checkTime;
}

long schedQuantumCount(Scheduler *s){
    return s ? s->quantum : 0;
}

#define META_BLOCK 256

/* Metas live in fixed-size blocks so that growing the registry never moves
 * existing entries: SchedMeta pointers held across registerSeed() stay valid. */
static SchedMeta *metaAt(Scheduler *sc, int i){
    return &sc->metaBlocks[i / META_BLOCK][i % META_BLOCK];
}

static SchedMeta *metaById(Scheduler *sc, unsigned long id){
    /* registerSeed assigns ++nextId immediately before appending, so ids are
     * dense: id == index + 1 */
    if (id == 0 || id > (unsigned long)sc->metaCount)
        return NULL;
    return metaAt(sc, (int)(id - 1));
}

static SchedMeta *metaOf(Scheduler *sc, seed *s){
    if (!s || !s->schedId)
        return NULL;
    return metaById(sc, s->schedId);
}

static SchedMeta *registerSeed(Scheduler *sc, seed *s, int owner, int source){
    if (!s)
        return NULL;
    if (s->schedId){
        SchedMeta *ex = metaById(sc, s->schedId);
        if (ex)
            return ex;
    }
    if (sc->metaCount >= sc->metaBlockCount * META_BLOCK){
        SchedMeta **nb = (SchedMeta**)realloc(
            sc->metaBlocks,
            (size_t)(sc->metaBlockCount + 1) * sizeof(SchedMeta*));
        if (!nb)
            return NULL;
        sc->metaBlocks = nb;
        SchedMeta *blk = (SchedMeta*)malloc((size_t)META_BLOCK * sizeof(SchedMeta));
        if (!blk)
            return NULL;   /* spare pointer slot stays unused until retry */
        sc->metaBlocks[sc->metaBlockCount++] = blk;
    }
    unsigned long id = ++sc->nextId;
    s->schedId = id;
    s->owner = owner;
    SchedMeta *m = metaAt(sc, sc->metaCount++);
    memset(m, 0, sizeof(*m));
    m->id = id;
    m->s = s;
    m->owner = owner;
    m->source = source;
    m->lineageId = lineageOf(s);
    m->familyKey = lineageFamilyKey(m->lineageId);
    m->birthQuantum = sc->quantum;
    return m;
}

static void killMeta(Scheduler *sc, seed *s){
    SchedMeta *m = metaOf(sc, s);
    if (m)
        m->s = NULL;
}

/* ------------------------------------------------------------------ */
/* role experience: windows, derived states, directed history, sources  */
/*                                                                     */
/* Design doc §4-6: every executed PR direction d = (initial, guide)   */
/* settles into O_d = <g, kappa, cands, wall, ok>; each seed keeps the  */
/* last K_POP exposures per ROLE (not per round), and role states are  */
/* DERIVED each round from the windows (never sticky), so one costly   */
/* success cannot clear accumulated cost evidence.                     */
/* ------------------------------------------------------------------ */

/* Monotonic wall-clock seconds. */
static double schedWallSec(void){
    struct timespec ts;
#ifdef CLOCK_MONOTONIC
    clock_gettime(CLOCK_MONOTONIC, &ts);
#else
    clock_gettime(CLOCK_REALTIME, &ts);
#endif
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* eps used by every wall-normalized efficiency (fixed, not tunable). */
#define SCHED_TIME_EPS 1.0

/* Append one exposure to a seed's role window (ring of size K_POP). */
static void pushOutcome(Scheduler *sc, SchedMeta *m, int role, DirOutcome o){
    if (!m)
        return;
    DirOutcome **win;
    int *head, *cnt;
    if (role == SCHED_ROLE_G){
        if (!m->winG){
            m->winG = (DirOutcome*)calloc((size_t)(K_POP > 0 ? K_POP : 1),
                                          sizeof(DirOutcome));
            if (!m->winG)
                return;
        }
        win = &m->winG; head = &m->winGHead; cnt = &m->winGCount;
    } else {
        if (!m->winI){
            m->winI = (DirOutcome*)calloc((size_t)(K_POP > 0 ? K_POP : 1),
                                          sizeof(DirOutcome));
            if (!m->winI)
                return;
        }
        win = &m->winI; head = &m->winIHead; cnt = &m->winICount;
    }
    (*win)[*head] = o;
    *head = (*head + 1) % (K_POP > 0 ? K_POP : 1);
    if (*cnt < K_POP)
        (*cnt)++;
}

/* Window aggregates: exposures a, successes p, new edges e, candidates c,
 * wall time l (seconds). */
static void roleStats(Scheduler *sc, SchedMeta *m, int role,
                      int *a, int *p, long *e, long *c, double *l){
    *a = *p = 0; *e = *c = 0; *l = 0.0;
    if (!m)
        return;
    DirOutcome *win = (role == SCHED_ROLE_G) ? m->winG : m->winI;
    int cnt = (role == SCHED_ROLE_G) ? m->winGCount : m->winICount;
    if (!win)
        return;
    (void)sc;
    for (int i = 0; i < cnt; i++){
        DirOutcome *o = &win[i];
        *a += 1;
        *p += o->ok ? 1 : 0;
        *e += o->g;
        *c += o->cands;
        *l += o->wall;
    }
}

static double roleRel(int p, int a){
    return (1.0 + (double)p) / (2.0 + (double)a);
}

static double roleEffExec(long e, long c){
    return (double)e / (1.0 + (double)c);
}

static double roleEffTime(long e, double l){
    return (double)e / (SCHED_TIME_EPS + l);
}

/* Derived role capability triplet <Eff_exec, Eff_time, Rel>. */
typedef struct {
    double effExec, effTime, rel;
    int a, p;
    long e, c;
    double l;
    double under;
} RoleCap;

static void roleCapability(Scheduler *sc, SchedMeta *m, int role, RoleCap *out){
    roleStats(sc, m, role, &out->a, &out->p, &out->e, &out->c, &out->l);
    out->effExec = roleEffExec(out->e, out->c);
    out->effTime = roleEffTime(out->e, out->l);
    out->rel = roleRel(out->p, out->a);
    out->under = 1.0 / (1.0 + (double)out->c);
}

/* Derived role state tiers (small = better):
 *   Guide:    0 ACTIVE, 1 PROVISIONAL, 2 DECLINING, 3 INEFFECTIVE
 *   Initial:  0 RECEPTIVE, 1 UNTESTED, 2 DECLINING, 3 INEFFECTIVE
 * A capable (p>0) seed is DECLINING when some other candidate with
 * positive yield dominates its (Eff_exec, Eff_time, Rel) triplet. */
static int roleTier(Scheduler *sc, SchedMeta *m, int role, RoleCap *cap){
    roleCapability(sc, m, role, cap);
    if (cap->a == 0)
        return 1;                       /* PROVISIONAL / UNTESTED */
    if (cap->p == 0 && cap->a >= K_POP)
        return 3;                       /* INEFFECTIVE: full window, no yield */
    if (cap->p == 0)
        return 2;                       /* failures so far, window not full */
    /* domination scan over the current round views */
    seed **arr = (role == SCHED_ROLE_G) ? sc->teachers : sc->apps;
    int n = (role == SCHED_ROLE_G) ? sc->teacherCount : sc->appCount;
    for (int i = 0; i < n; i++){
        SchedMeta *o = metaOf(sc, arr[i]);
        if (!o || o == m)
            continue;
        RoleCap oc;
        roleCapability(sc, o, role, &oc);
        if (oc.p <= 0)
            continue;
        if (oc.effExec >= cap->effExec && oc.effTime >= cap->effTime &&
            oc.rel >= cap->rel &&
            (oc.effExec > cap->effExec || oc.effTime > cap->effTime ||
             oc.rel > cap->rel))
            return 2;                   /* DECLINING: suppressed */
    }
    return 0;                           /* ACTIVE / RECEPTIVE */
}

/* Find-or-create the directed history record for (iid initial, gid guide). */
static DirRule *dirRule(Scheduler *sc, unsigned long iid, unsigned long gid){
    for (int i = 0; i < sc->dirCount; i++)
        if (sc->dirs[i].iid == iid && sc->dirs[i].gid == gid)
            return &sc->dirs[i];
    if (sc->dirCount >= sc->dirCap){
        int nc = sc->dirCap ? sc->dirCap * 2 : 64;
        DirRule *nd = (DirRule*)realloc(sc->dirs, sizeof(DirRule) * nc);
        if (!nd)
            return NULL;
        sc->dirs = nd;
        sc->dirCap = nc;
    }
    DirRule *r = &sc->dirs[sc->dirCount++];
    memset(r, 0, sizeof(*r));
    r->iid = iid;
    r->gid = gid;
    return r;
}

static void updateDirRule(Scheduler *sc, unsigned long iid, unsigned long gid,
                          DirOutcome o){
    DirRule *r = dirRule(sc, iid, gid);
    if (!r)
        return;
    r->count++;
    r->succ += o.ok ? 1 : 0;
    r->edges += o.g;
    r->adm += o.kappa;
    r->cands += o.cands;
    r->wall += o.wall;
}

/* Directed-efficiency pair for the priority tuple; when the direction has
 * no history the role product acts as an exploration prior (never zero). */
static void dirEfficiency(Scheduler *sc, unsigned long iid, unsigned long gid,
                          double prior, double *effT, double *effE){
    for (int i = 0; i < sc->dirCount; i++){
        if (sc->dirs[i].iid == iid && sc->dirs[i].gid == gid){
            *effT = roleEffTime(sc->dirs[i].edges, sc->dirs[i].wall);
            *effE = roleEffExec(sc->dirs[i].edges, sc->dirs[i].cands);
            return;
        }
    }
    *effT = prior;
    *effE = prior;
}

static double coverageJaccardDistance(seed *x, seed *y);

/* Register every corpus seed appended since the watermark; records them in
 * roundNew for the Frontier of the next round. Returns the new count. */
static int scanCorpusIncrements(Scheduler *sc){
    SeedCorpus *c = sc->corpus;
    int added = 0;
    for (int i = sc->registeredUpTo; i < c->size; i++){
        seed *s = c->seeds[i];
        SchedMeta *m = registerSeed(sc, s, SEED_OWNER_CORPUS, SCHED_SRC_PR);
        if (m){
            /* DiPri-style behavior isolation is maintained incrementally.
             * Each unordered corpus pair is added exactly when its later
             * endpoint is first registered. */
            for (int j = 0; j < i; j++){
                SchedMeta *old = metaOf(sc, c->seeds[j]);
                if (!old || old->owner != SEED_OWNER_CORPUS || !old->s)
                    continue;
                double d = coverageJaccardDistance(s, old->s);
                m->coverageDistanceSum += d;
                old->coverageDistanceSum += d;
            }
            m->apprenticeReadyAt = sc->quantum + MU;
            idPush(&sc->roundNew, m->id);
        }
        added++;
    }
    sc->registeredUpTo = c->size;
    return added;
}

/* ------------------------------------------------------------------ */
/* structural signature and exchangeable types                         */
/* ------------------------------------------------------------------ */

typedef struct {
    char *buf;
    size_t len, cap;
} SigBuf;

static void sbReserve(SigBuf *b, size_t extra){
    if (b->len + extra + 1 <= b->cap)
        return;
    size_t nc = b->cap ? b->cap * 2 : 256;
    while (nc < b->len + extra + 1)
        nc *= 2;
    char *nb = (char*)realloc(b->buf, nc);
    if (!nb)
        return;
    b->buf = nb;
    b->cap = nc;
}

static void sbPut(SigBuf *b, const char *s){
    size_t l = strlen(s);
    sbReserve(b, l);
    if (!b->buf)
        return;
    memcpy(b->buf + b->len, s, l);
    b->len += l;
    b->buf[b->len] = '\0';
}

static void sbPutUint(SigBuf *b, unsigned long v){
    char tmp[32];
    snprintf(tmp, sizeof(tmp), "%lu", v);
    sbPut(b, tmp);
}

/* Sigma(S): Basic node = <1, tokenTypeID>; Nested node =
 * <2, nestedTokenTypeID, childCount, Sigma(children)...>. Ordered, no text. */
static void sigWalk(parsedTokenNode *n, SigBuf *b){
    for (; n; n = n->nextNode){
        if (!n->type){
            sbPut(b, "?");
            continue;
        }
        if (n->type->kind == 1){
            sbPut(b, "t");
            sbPutUint(b, n->type->tokenType ? (unsigned long)n->type->tokenType->id : 0ul);
            sbPut(b, ";");
        } else {
            unsigned long kids = 0;
            for (parsedTokenNode *k = n->nextLayer; k; k = k->nextNode)
                kids++;
            sbPut(b, "n");
            sbPutUint(b, n->type->nestedTokenType ? (unsigned long)n->type->nestedTokenType->id : 0ul);
            sbPut(b, ".");
            sbPutUint(b, kids);
            sbPut(b, "(");
            if (n->nextLayer)
                sigWalk(n->nextLayer, b);
            sbPut(b, ")");
        }
    }
}

static char *buildSignature(parsedTokenNode *root){
    SigBuf b = {NULL, 0, 0};
    sbPut(&b, "");
    if (!b.buf)
        return NULL;
    sigWalk(root, &b);
    return b.buf;
}

static const char *seedSignature(seed *s){
    if (!s || !s->tokens)
        return NULL;
    if (!s->signature)
        s->signature = buildSignature(s->tokens);
    return s->signature;
}

static int cmpULong(const void *a, const void *b){
    unsigned long x = *(const unsigned long*)a;
    unsigned long y = *(const unsigned long*)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}

/* ExchangeableTypes(S): sorted distinct nested type ids present in the tree
 * (kind == 2 nodes). Compatibility == non-empty intersection. */
static void collectNestedTypes(parsedTokenNode *n, unsigned long *ids, int *count){
    for (; n; n = n->nextNode){
        if (n->type && n->type->kind == 2 && n->type->nestedTokenType)
            ids[(*count)++] = (unsigned long)n->type->nestedTokenType->id;
        if (n->nextLayer)
            collectNestedTypes(n->nextLayer, ids, count);
    }
}

static int countNodes(parsedTokenNode *n){
    int c = 0;
    for (; n; n = n->nextNode){
        c++;
        if (n->nextLayer)
            c += countNodes(n->nextLayer);
    }
    return c;
}

static void seedTypeIds(seed *s){
    if (!s || s->typeIds || !s->tokens)
        return;
    int bound = countNodes(s->tokens);
    if (bound <= 0)
        bound = 1;
    unsigned long *raw = (unsigned long*)malloc(sizeof(unsigned long) * bound);
    if (!raw)
        return;
    int count = 0;
    collectNestedTypes(s->tokens, raw, &count);
    if (count > 1)
        qsort(raw, (size_t)count, sizeof(unsigned long), cmpULong);
    int unique = 0;
    for (int i = 0; i < count; i++)
        if (i == 0 || raw[i] != raw[i - 1])
            raw[unique++] = raw[i];
    s->typeIds = raw;
    s->typeIdNum = unique;
}

/* Returns the intersection size of both exchangeable-type sets. */
static int typeIntersect(seed *a, seed *b){
    if (!a || !b)
        return 0;
    seedTypeIds(a);
    seedTypeIds(b);
    int i = 0, j = 0, shared = 0;
    while (i < a->typeIdNum && j < b->typeIdNum){
        if (a->typeIds[i] == b->typeIds[j]){
            shared++;
            i++;
            j++;
        } else if (a->typeIds[i] < b->typeIds[j]){
            i++;
        } else {
            j++;
        }
    }
    return shared;
}

/* ------------------------------------------------------------------ */
/* core structural units (Φc), U-migratability and D_Φ                 */
/*                                                                     */
/* A unit is one core structural feature of a seed's tree:             */
/*   - production choice  = (tokenPathSet id, tokenPathIndex) per      */
/*     nonterminal node;                                                */
/*   - parent-child role  = (parent set id, child kind, child type id) */
/*     per tree edge.                                                    */
/* `ctx` records the owning set id: a unit can only migrate into a      */
/* partner sharing that exchangeable context. Terminal text, raw       */
/* repetition counts and node totals are deliberately NOT units        */
/* (scale-independence, per the design document).                      */
/* ------------------------------------------------------------------ */

static unsigned long long unitHash3(unsigned long long a, unsigned long long b,
                                    unsigned long long c){
    unsigned long long h = 1469598103934665603ull;
    h ^= a; h *= 1099511628211ull;
    h ^= b; h *= 1099511628211ull;
    h ^= c; h *= 1099511628211ull;
    return h;
}

/* Type identity of a node as used by units/signatures:
 * kind==1 -> tokenType->id, kind==2 -> nestedTokenType->id. */
static unsigned long nodeTypeId(parsedTokenNode *n){
    if (!n || !n->type)
        return 0;
    if (n->type->kind == 1)
        return n->type->tokenType ? (unsigned long)n->type->tokenType->id : 0ul;
    return n->type->nestedTokenType ? (unsigned long)n->type->nestedTokenType->id : 0ul;
}

static int cmpSeedUnit(const void *a, const void *b){
    unsigned long long x = ((const SeedUnit*)a)->key;
    unsigned long long y = ((const SeedUnit*)b)->key;
    return x < y ? -1 : (x > y ? 1 : 0);
}

static void unitWalk(parsedTokenNode *n, unsigned long parentCtx,
                     SeedUnit *units, int *unitCount,
                     unsigned long *terms, int *termCount, int *repCount){
    for (; n; n = n->nextNode){
        if (!n->type)
            continue;
        unsigned long sid = 0;
        if (n->type->kind == 2 && n->type->nestedTokenType){
            sid = (unsigned long)n->type->nestedTokenType->id;
            if (n->type->nestedTokenPath)
                units[(*unitCount)++] = (SeedUnit){
                    unitHash3(0xB0ull, (unsigned long long)sid,
                              (unsigned long long)n->type->nestedTokenPath->tokenPathIndex),
                    (unsigned long long)sid};
            if (n->type->multiple && n->lastNode &&
                isParsedTokenSameType(n->lastNode, n))
                (*repCount)++;
        } else if (n->type->kind == 1 && n->type->tokenType){
            terms[(*termCount)++] = (unsigned long)n->type->tokenType->id;
        }
        if (parentCtx){
            unsigned long cid = nodeTypeId(n);
            units[(*unitCount)++] = (SeedUnit){
                unitHash3(0xA0ull, (unsigned long long)parentCtx,
                          (((unsigned long long)(n->type->kind & 0xFF) << 40) ^ (unsigned long long)cid)),
                (unsigned long long)parentCtx};
        }
        if (n->nextLayer)
            unitWalk(n->nextLayer, sid, units, unitCount, terms, termCount, repCount);
    }
}

/* Lazily build the Φc unit set, terminal type set and repetition count
 * of a seed (trees are immutable once owned, so one shot suffices). */
static void seedCoreInfo(seed *s){
    if (!s || s->units || !s->tokens)
        return;
    int bound = countNodes(s->tokens);
    if (bound < 1)
        bound = 1;
    /* each node contributes up to two units: its production choice and
     * its parent-child role */
    SeedUnit *units = (SeedUnit*)malloc(sizeof(SeedUnit) * (size_t)(2 * bound));
    unsigned long *terms = (unsigned long*)malloc(sizeof(unsigned long) * (size_t)bound);
    if (!units || !terms){
        free(units);
        free(terms);
        return;
    }
    int unitCount = 0, termCount = 0, repCount = 0;
    unitWalk(s->tokens, 0, units, &unitCount, terms, &termCount, &repCount);
    qsort(units, (size_t)unitCount, sizeof(SeedUnit), cmpSeedUnit);
    int unique = 0;
    for (int i = 0; i < unitCount; i++)
        if (i == 0 || units[i].key != units[i - 1].key)
            units[unique++] = units[i];
    qsort(terms, (size_t)termCount, sizeof(unsigned long), cmpULong);
    int tunique = 0;
    for (int i = 0; i < termCount; i++)
        if (i == 0 || terms[i] != terms[i - 1])
            terms[tunique++] = terms[i];
    s->units = units;
    s->unitNum = unique;
    s->termTypeIds = terms;
    s->termTypeNum = tunique;
    s->repCount = repCount;
}

/* Binary search an exchangeable-context set id in a seed's sorted
 * nested-type ids. */
static int ctxShared(seed *s, unsigned long ctx){
    int lo = 0, hi = s->typeIdNum - 1;
    while (lo <= hi){
        int mid = (lo + hi) / 2;
        if (s->typeIds[mid] == ctx)
            return 1;
        if (s->typeIds[mid] < ctx)
            lo = mid + 1;
        else
            hi = mid - 1;
    }
    return 0;
}

/* U_{to<-from}: number of `from` units absent from `to` whose owning
 * context is exchangeable with `to` (implantable). */
static int unitMigratable(seed *from, seed *to){
    seedCoreInfo(from);
    seedCoreInfo(to);
    seedTypeIds(from);
    seedTypeIds(to);
    int cnt = 0, i = 0, j = 0;
    while (i < from->unitNum){
        while (j < to->unitNum && to->units[j].key < from->units[i].key)
            j++;
        if (j < to->unitNum && to->units[j].key == from->units[i].key){
            i++;
            continue;
        }
        if (ctxShared(from, from->units[i].ctx) && ctxShared(to, from->units[i].ctx))
            cnt++;
        i++;
    }
    return cnt;
}

/* D_Φ = |Φc(x) △ Φc(y)| / |Φc(x) ∪ Φc(y)| — scale-independent core
 * structural distance used for group diversity separation. */
static double unitJaccardDist(seed *x, seed *y){
    seedCoreInfo(x);
    seedCoreInfo(y);
    int diff = 0, uni = 0, i = 0, j = 0;
    while (i < x->unitNum || j < y->unitNum){
        if (j >= y->unitNum || (i < x->unitNum && x->units[i].key < y->units[j].key)){
            diff++;
            uni++;
            i++;
        } else if (i >= x->unitNum || y->units[j].key < x->units[i].key){
            diff++;
            uni++;
            j++;
        } else {
            uni++;
            i++;
            j++;
        }
    }
    return uni > 0 ? (double)diff / (double)uni : 0.0;
}

/* ------------------------------------------------------------------ */
/* coverage metrics                                                    */
/* ------------------------------------------------------------------ */

static int coverageEqual(MapCoverage *x, MapCoverage *y){
    if (!x || !y)
        return x == y;
    if (x->unique_edges != y->unique_edges)
        return 0;
    for (size_t t = 0; t < x->table_size; t++){
        for (EdgeInfo *e = x->table[t]; e; e = e->next){
            if (!map_coverage_has_edge(y, e->edge_id))
                return 0;
            if (map_coverage_get_hit_count(y, e->edge_id) != e->hit_count)
                return 0;
        }
    }
    return 1;
}

static int cmpUint32(const void *a, const void *b){
    uint32_t x = *(const uint32_t*)a, y = *(const uint32_t*)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}

/* Cached sorted coverage-edge array. Seed coverage is immutable after
 * creation, so this is built once per seed and reused by every pairing
 * query (behaviorWeightedRatio, pmComputeStatic). */
static void seedEdgeArr(seed *s){
    if (!s || s->edgeArr || !s->coverage || !s->coverage->table)
        return;
    size_t total = 0;
    for (size_t t = 0; t < s->coverage->table_size; t++)
        for (EdgeInfo *e = s->coverage->table[t]; e; e = e->next)
            total++;
    uint32_t *v = (uint32_t*)malloc(sizeof(uint32_t) * (total ? total : 1));
    if (!v)
        return;
    int n = 0;
    for (size_t t = 0; t < s->coverage->table_size; t++)
        for (EdgeInfo *e = s->coverage->table[t]; e; e = e->next)
            v[n++] = e->edge_id;
    if (n > 1)
        qsort(v, (size_t)n, sizeof(uint32_t), cmpUint32);
    s->edgeArr = v;
    s->edgeNum = n;
}

/* DiPri-style distance over sparse AFL edge sets.  It is deliberately
 * independent of syntax: grammar structure is a Link feasibility signal,
 * while this value measures execution-behavior isolation. */
static double coverageJaccardDistance(seed *x, seed *y){
    if (!x || !y)
        return 0.0;
    seedEdgeArr(x);
    seedEdgeArr(y);
    int i = 0, j = 0, inter = 0, uni = 0;
    while (i < x->edgeNum || j < y->edgeNum){
        if (j >= y->edgeNum ||
            (i < x->edgeNum && x->edgeArr[i] < y->edgeArr[j])){
            i++;
        } else if (i >= x->edgeNum || y->edgeArr[j] < x->edgeArr[i]){
            j++;
        } else {
            i++;
            j++;
            inter++;
        }
        uni++;
    }
    return uni > 0 ? 1.0 - (double)inter / (double)uni : 0.0;
}

static double behaviorOutlier(Scheduler *sc, seed *s){
    SchedMeta *m = metaOf(sc, s);
    int n = sc && sc->corpus ? sc->corpus->size : 0;
    if (n <= 0)
        return 0.0;
    if (s->inCorpus && m && n > 1)
        return m->coverageDistanceSum / (double)(n - 1);
    double sum = 0.0;
    int count = 0;
    for (int i = 0; i < n; i++){
        if (sc->corpus->seeds[i] == s)
            continue;
        sum += coverageJaccardDistance(s, sc->corpus->seeds[i]);
        count++;
    }
    return count > 0 ? sum / (double)count : 0.0;
}

static double rareResponsibility(Scheduler *sc, seed *s){
    if (!s || !s->coverage)
        return 0.0;
    seedEdgeArr(s);
    return corpusRareContribution(sc->corpus, s->coverage) /
           (double)(s->edgeNum > 0 ? s->edgeNum : 1);
}

/* Frequency-weighted behavioral complementarity:
 *
 *   B_t^R = sum_{e in E(M) d E(A)} 1/(1+freq(e))
 *         / sum_{e in E(M) u E(A)} 1/(1+freq(e))
 *
 * freq(e) is the corpus global-edge table's covering-seed count. Common
 * parsing edges contribute little, differences on rare behavioral
 * regions contribute much — consistent with the R_Q rare-edge weighting
 * and introducing no new parameter. Edges unknown to the corpus (freq 0,
 * e.g. Bridge seeds after a reduction) weigh 1. *deltaNonEmpty reports
 * whether E(M) △ E(A) is non-empty at all. */
static double behaviorWeightedRatio(Scheduler *sc, seed *M, seed *A,
                                    int *deltaNonEmpty){
    if (deltaNonEmpty)
        *deltaNonEmpty = 0;
    if (!M || !A || !M->coverage || !A->coverage)
        return 0.0;
    seedEdgeArr(M);
    seedEdgeArr(A);
    if (!M->edgeArr || !A->edgeArr)
        return 0.0;
    MapCoverage *g = sc->corpus->globalEdges;
    const uint32_t *a = M->edgeArr, *b = A->edgeArr;
    int na = M->edgeNum, nb = A->edgeNum, i = 0, j = 0;
    double deltaSum = 0.0, unionSum = 0.0;
    while (i < na || j < nb){
        uint32_t freq;
        if (j >= nb || (i < na && a[i] < b[j])){
            freq = g ? map_coverage_get_hit_count(g, a[i]) : 0;
            double w = 1.0 / (1.0 + (double)freq);
            unionSum += w;
            deltaSum += w;
            i++;
        } else if (i >= na || b[j] < a[i]){
            freq = g ? map_coverage_get_hit_count(g, b[j]) : 0;
            double w = 1.0 / (1.0 + (double)freq);
            unionSum += w;
            deltaSum += w;
            j++;
        } else {
            freq = g ? map_coverage_get_hit_count(g, a[i]) : 0;
            unionSum += 1.0 / (1.0 + (double)freq);
            i++;
            j++;
        }
    }
    if (deltaNonEmpty)
        *deltaNonEmpty = deltaSum > 0.0;
    return unionSum > 0.0 ? deltaSum / unionSum : 0.0;
}

/* Pair-level complementarity metrics used by admissibility and the
 * priority tuple (T_min / T_Σ / B_t^R / C_aux). */
typedef struct {
    int uAM;         /* U_{A<-M}: master units implantable into apprentice */
    int uMA;         /* U_{M<-A}: apprentice units implantable into master */
    int unionUnits;  /* |Φc(M) u Φc(A)| */
    double bR;       /* frequency-weighted behavioral complementarity */
    double bM;       /* rare behavior teachable by M: E(M) \\ E(A) */
    double bA;       /* behavior retained only by A: E(A) \\ E(M) */
    int aux1;        /* terminal-category symmetric difference */
    int aux2;        /* repetition-continuation difference */
} PairMetrics;

/* Directional behavioral complementarity.  Unlike the old symmetric ratio,
 * these values preserve the roles: bM estimates what the guide can teach and
 * bA prevents a useful apprentice context from being erased by pairing. */
static void behaviorDirectional(Scheduler *sc, seed *M, seed *A,
                                double *bM, double *bA){
    *bM = *bA = 0.0;
    if (!M || !A || !M->coverage || !A->coverage)
        return;
    seedEdgeArr(M);
    seedEdgeArr(A);
    if (!M->edgeArr || !A->edgeArr)
        return;
    MapCoverage *g = sc->corpus->globalEdges;
    int i = 0, j = 0;
    while (i < M->edgeNum || j < A->edgeNum){
        if (j >= A->edgeNum ||
            (i < M->edgeNum && M->edgeArr[i] < A->edgeArr[j])){
            uint32_t f = g ? map_coverage_get_hit_count(g, M->edgeArr[i]) : 0;
            *bM += 1.0 / (1.0 + (double)f);
            i++;
        } else if (i >= M->edgeNum || A->edgeArr[j] < M->edgeArr[i]){
            uint32_t f = g ? map_coverage_get_hit_count(g, A->edgeArr[j]) : 0;
            *bA += 1.0 / (1.0 + (double)f);
            j++;
        } else {
            i++;
            j++;
        }
    }
}

/* Static Link(A<-M): shared grammar context plus at least one unit that can
 * move from M into A.  Reverse migration and coverage difference are measured
 * but are not hard constraints. */
static void pmComputeStatic(seed *M, seed *A, PMEntry *e){
    e->ok = 0;
    e->reach = typeIntersect(M, A) > 0;
    if (!e->reach)
        return;
    {
        seedEdgeArr(M);
        seedEdgeArr(A);
        if (!M->edgeArr || !A->edgeArr)
            return;
        int i = 0, j = 0;
        while (i < M->edgeNum && j < A->edgeNum){
            if (M->edgeArr[i] == A->edgeArr[j]){ i++; j++; }
            else { break; }   /* first non-shared edge ⇒ delta non-empty */
        }
        e->deltaNonEmpty = (i < M->edgeNum) || (j < A->edgeNum);
    }
    e->uAM = unitMigratable(M, A);
    if (e->uAM <= 0)
        return;
    /* The G-MAE operator is directed PR(A,M); reverse migration is measured
     * for diagnostics only and is no longer an admissibility requirement. */
    e->uMA = unitMigratable(A, M);
    seedCoreInfo(M);
    seedCoreInfo(A);
    int i = 0, j = 0, uni = 0;
    while (i < M->unitNum || j < A->unitNum){
        if (j >= A->unitNum || (i < M->unitNum && M->units[i].key < A->units[j].key))
            i++;
        else if (i >= M->unitNum || A->units[j].key < M->units[i].key)
            j++;
        else {
            i++;
            j++;
        }
        uni++;
    }
    e->unionUnits = uni;
    i = 0; j = 0;
    e->aux1 = 0;
    while (i < M->termTypeNum || j < A->termTypeNum){
        if (j >= A->termTypeNum || (i < M->termTypeNum &&
                                    M->termTypeIds[i] < A->termTypeIds[j]))
            i++;
        else if (i >= M->termTypeNum ||
                 A->termTypeIds[j] < M->termTypeIds[i])
            j++;
        else {
            i++;
            j++;
        }
        e->aux1++;
    }
    e->aux2 = M->repCount - A->repCount;
    if (e->aux2 < 0)
        e->aux2 = -e->aux2;
    e->ok = 1;
}

/* Find-or-create the cache entry for the ordered role pair (M,A).  G-MAE's
 * Link and B_M/B_A are directional, so (M,A) and (A,M) must not alias. */
static PMEntry *pmEntry(Scheduler *sc, seed *M, seed *A,
                        unsigned long lo, unsigned long hi){
    for (int i = 0; i < sc->pmcCount; i++)
        if (sc->pmc[i].lo == lo && sc->pmc[i].hi == hi)
            return &sc->pmc[i];
    if (sc->pmcCount >= sc->pmcCap){
        int nc = sc->pmcCap ? sc->pmcCap * 2 : 128;
        PMEntry *np = (PMEntry*)realloc(sc->pmc, sizeof(PMEntry) * nc);
        if (!np)
            return NULL;
        sc->pmc = np;
        sc->pmcCap = nc;
    }
    PMEntry *e = &sc->pmc[sc->pmcCount++];
    memset(e, 0, sizeof *e);
    e->lo = lo;
    e->hi = hi;
    e->ver = -1;   /* force one bR refresh on first use */
    pmComputeStatic(M, A, e);
    return e;
}

/* Directional Link(A<-M): shared exchangeable context and a non-empty
 * M-to-A migration set.  Semantic constraints remain authoritative inside
 * Mutator/PR.  Behavior is a ranking signal, not an admissibility gate. */
static int pairAdmissible(Scheduler *sc, seed *M, seed *A, PairMetrics *out){
    if (!M || !A || M == A || !M->tokens || !A->tokens)
        return 0;
    if (M->schedId && A->schedId){
        PMEntry *e = pmEntry(sc, M, A, M->schedId, A->schedId);
        if (e){
            if (e->ver != sc->pmVer){
                e->bR = behaviorWeightedRatio(sc, M, A, NULL);
                behaviorDirectional(sc, M, A, &e->bM, &e->bA);
                e->ver = sc->pmVer;
            }
            if (out){
                out->uAM = e->uAM;
                out->uMA = e->uMA;
                out->unionUnits = e->unionUnits;
                out->bR = e->bR;
                out->bM = e->bM;
                out->bA = e->bA;
                out->aux1 = e->aux1;
                out->aux2 = e->aux2;
            }
            return e->ok;
        }
    }
    /* unregistered seeds (no stable id): compute without caching */
    if (typeIntersect(M, A) <= 0)
        return 0;   /* Reach failed: no legal grammar-preserving transform */
    double bR = behaviorWeightedRatio(sc, M, A, NULL);
    int uAM = unitMigratable(M, A);
    if (uAM <= 0)
        return 0;   /* master has nothing implantable to teach */
    int uMA = unitMigratable(A, M);
    if (out){
        out->uAM = uAM;
        out->uMA = uMA;
        out->bR = bR;
        behaviorDirectional(sc, M, A, &out->bM, &out->bA);
        seedCoreInfo(M);
        seedCoreInfo(A);
        int i = 0, j = 0, uni = 0;
        while (i < M->unitNum || j < A->unitNum){
            if (j >= A->unitNum || (i < M->unitNum && M->units[i].key < A->units[j].key))
                i++;
            else if (i >= M->unitNum || A->units[j].key < M->units[i].key)
                j++;
            else {
                i++;
                j++;
            }
            uni++;
        }
        out->unionUnits = uni;
        out->aux1 = 0;
        seedCoreInfo(M);
        seedCoreInfo(A);
        i = 0; j = 0;
        while (i < M->termTypeNum || j < A->termTypeNum){
            if (j >= A->termTypeNum || (i < M->termTypeNum &&
                                        M->termTypeIds[i] < A->termTypeIds[j]))
                i++;
            else if (i >= M->termTypeNum ||
                     A->termTypeIds[j] < M->termTypeIds[i])
                j++;
            else {
                i++;
                j++;
            }
            out->aux1++;
        }
        out->aux2 = M->repCount - A->repCount;
        if (out->aux2 < 0)
            out->aux2 = -out->aux2;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* GSD cache                                                           */
/* ------------------------------------------------------------------ */

static int gsdBetween(Scheduler *sc, seed *a, seed *b){
    if (!a || !b || !a->tokens || !b->tokens)
        return SCHED_GSD_INF;
    if (a == b)
        return 0;
    unsigned long lo = a->schedId < b->schedId ? a->schedId : b->schedId;
    unsigned long hi = a->schedId < b->schedId ? b->schedId : a->schedId;
    for (int i = 0; i < sc->gsdCount; i++){
        if (sc->gsd[i].lo == lo && sc->gsd[i].hi == hi)
            return sc->gsd[i].d;
    }
    int d = parsedTokenDistance(a->tokens, b->tokens, NULL, NULL);
    statsAddGSDCall(1);
    if (sc->gsdCount >= sc->gsdCap){
        int nc = sc->gsdCap ? sc->gsdCap * 2 : 64;
        GsdEntry *ng = (GsdEntry*)realloc(sc->gsd, sizeof(GsdEntry) * nc);
        if (!ng)
            return d;
        sc->gsd = ng;
        sc->gsdCap = nc;
    }
    sc->gsd[sc->gsdCount].lo = lo;
    sc->gsd[sc->gsdCount].hi = hi;
    sc->gsd[sc->gsdCount].d = d;
    sc->gsdCount++;
    return d;
}

/* ------------------------------------------------------------------ */
/* pair / lineage-family cooling (tau_P, tau_L)                        */
/* ------------------------------------------------------------------ */

static PairRule *findPairRule(Scheduler *sc, unsigned long a, unsigned long b){
    unsigned long lo = a < b ? a : b;
    unsigned long hi = a < b ? b : a;
    for (int i = 0; i < sc->pairCount; i++)
        if (sc->pairs[i].lo == lo && sc->pairs[i].hi == hi)
            return &sc->pairs[i];
    return NULL;
}

static void coolPair(Scheduler *sc, unsigned long a, unsigned long b, long q){
    PairRule *r = findPairRule(sc, a, b);
    if (!r){
        if (sc->pairCount >= sc->pairCap){
            int nc = sc->pairCap ? sc->pairCap * 2 : 64;
            PairRule *np = (PairRule*)realloc(sc->pairs, sizeof(PairRule) * nc);
            if (!np)
                return;
            sc->pairs = np;
            sc->pairCap = nc;
        }
        r = &sc->pairs[sc->pairCount++];
        r->lo = a < b ? a : b;
        r->hi = a < b ? b : a;
        r->count = 0;
        r->nextQuantum = 0;
    }
    r->count++;
    r->nextQuantum = q + (MU_COOL > 0 ? MU_COOL : 0) + 1;
}

static int pairUsable(Scheduler *sc, unsigned long a, unsigned long b, long q){
    PairRule *r = findPairRule(sc, a, b);
    return (!r || q >= r->nextQuantum) ? 1 : 0;
}

static int pairHistory(Scheduler *sc, unsigned long a, unsigned long b){
    PairRule *r = findPairRule(sc, a, b);
    return r ? r->count : 0;
}

static FamRule *findFamRule(Scheduler *sc, unsigned long a, unsigned long b){
    unsigned long lo = a < b ? a : b;
    unsigned long hi = a < b ? b : a;
    for (int i = 0; i < sc->famCount; i++)
        if (sc->fams[i].lo == lo && sc->fams[i].hi == hi)
            return &sc->fams[i];
    return NULL;
}

static void coolFam(Scheduler *sc, unsigned long a, unsigned long b, long q){
    if (a == b)
        return;
    FamRule *r = findFamRule(sc, a, b);
    if (!r){
        if (sc->famCount >= sc->famCap){
            int nc = sc->famCap ? sc->famCap * 2 : 64;
            FamRule *nf = (FamRule*)realloc(sc->fams, sizeof(FamRule) * nc);
            if (!nf)
                return;
            sc->fams = nf;
            sc->famCap = nc;
        }
        r = &sc->fams[sc->famCount++];
        r->lo = a < b ? a : b;
        r->hi = a < b ? b : a;
    }
    r->nextQuantum = q + (MU_COOL > 0 ? MU_COOL : 0) + 1;
}

static int famUsable(Scheduler *sc, unsigned long a, unsigned long b, long q){
    FamRule *r = findFamRule(sc, a, b);
    return (!r || q >= r->nextQuantum) ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* lineage without-replacement rotation                                */
/* ------------------------------------------------------------------ */

static void rrMark(Scheduler *sc, unsigned long fam, unsigned long id){
    if (!idHas(&sc->rrFams, fam))
        idPush(&sc->rrFams, fam);
    if (!idHas(&sc->rrSeeds, id))
        idPush(&sc->rrSeeds, id);
}

static int rrFamUsed(Scheduler *sc, unsigned long fam){
    return idHas(&sc->rrFams, fam);
}

static int rrSeedUsed(Scheduler *sc, unsigned long id){
    return idHas(&sc->rrSeeds, id);
}

/* Reset the rotation cycle when every live family has been used once. */
static void maybeResetRotation(Scheduler *sc){
    for (int i = 0; i < sc->metaCount; i++){
        SchedMeta *m = metaAt(sc, i);
        if (!m->s)
            continue;
        if (m->owner != SEED_OWNER_CORPUS && m->owner != SEED_OWNER_BRIDGE)
            continue;
        if (!idHas(&sc->rrFams, m->familyKey))
            return;   /* some live family still unused this cycle */
    }
    sc->rrFams.n = 0;
    sc->rrSeeds.n = 0;
}

/* ------------------------------------------------------------------ */
/* Pareto fronts                                                       */
/* ------------------------------------------------------------------ */

typedef struct {
    int idx;
    double v[6];
    int front;
} DomItem;

static int vecDominates(const double *a, const double *b, int dims){
    int strict = 0;
    for (int i = 0; i < dims; i++){
        if (a[i] < b[i])
            return 0;
        if (a[i] > b[i])
            strict = 1;
    }
    return strict;
}

static void assignFronts(DomItem *items, int n, int dims){
    if (n <= 0)
        return;
    int *done = (int*)calloc((size_t)n, sizeof(int));
    if (!done)
        return;
    int assigned = 0, front = 1;
    while (assigned < n){
        for (int i = 0; i < n; i++)
            if (!done[i])
                items[i].front = front;
        for (int i = 0; i < n; i++){
            if (done[i])
                continue;
            for (int j = 0; j < n; j++){
                if (done[j] || j == i)
                    continue;
                if (vecDominates(items[j].v, items[i].v, dims)){
                    items[i].front = front + 1;
                    break;
                }
            }
        }
        for (int i = 0; i < n; i++){
            if (!done[i] && items[i].front == front){
                done[i] = 1;
                assigned++;
            }
        }
        front++;
    }
    free(done);
}

/* ------------------------------------------------------------------ */
/* group selection                                                     */
/* ------------------------------------------------------------------ */

static int metaIsLiveCorpus(SchedMeta *m){
    return m && m->s && m->owner == SEED_OWNER_CORPUS && m->s->inCorpus;
}

static double metaRare(Scheduler *sc, SchedMeta *m){
    if (!m || !m->s || !m->s->coverage)
        return 0.0;
    return corpusRareContribution(sc->corpus, m->s->coverage);
}

static double metaInvUse(SchedMeta *m){
    return 1.0 / (1.0 + (m ? m->taskUses : 0));
}

static int metaDq(SchedMeta *m){
    return m ? (m->offspringCur + m->offspringPrev) : 0;
}

/* Insertion of top-K by key descending (stable: equal keys keep the earlier
 * inserted, i.e. lower seed id). Keeps at most K entries. */
typedef struct {
    unsigned long id;
    double key;
} TopKItem;

static void topkInsert(TopKItem *list, int *n, int K, unsigned long id, double key){
    if (*n >= K && key <= list[*n - 1].key)
        return;
    int i = 0;
    while (i < *n && key <= list[i].key)
        i++;
    int end = (*n >= K) ? *n - 1 : *n;
    for (int j = end; j > i; j--)
        list[j] = list[j - 1];
    list[i].id = id;
    list[i].key = key;
    if (*n < K)
        (*n)++;
}

static void poolPushLive(Scheduler *sc, IdList *pool, unsigned long id){
    if (idHas(pool, id))
        return;
    if (metaIsLiveCorpus(metaById(sc, id)))
        idPush(pool, id);
}

static int cmpIdOnly(const void *a, const void *b){
    unsigned long x = *(const unsigned long*)a;
    unsigned long y = *(const unsigned long*)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}

static void poolSortDedup(IdList *pool){
    if (pool->n > 1)
        qsort(pool->v, (size_t)pool->n, sizeof(unsigned long), cmpIdOnly);
    int unique = 0;
    for (int i = 0; i < pool->n; i++)
        if (i == 0 || pool->v[i] != pool->v[i - 1])
            pool->v[unique++] = pool->v[i];
    pool->n = unique;
}

/* Selection preference inside a front: unused family, unused seed, higher
 * rare contribution, then stable id. Returns negative if a before b. */
static int rotationPref(Scheduler *sc, SchedMeta *ma, SchedMeta *mb){
    int fa = !rrFamUsed(sc, ma->familyKey);
    int fb = !rrFamUsed(sc, mb->familyKey);
    if (fa != fb)
        return fa ? -1 : 1;
    int sa = !rrSeedUsed(sc, ma->id);
    int sb = !rrSeedUsed(sc, mb->id);
    if (sa != sb)
        return sa ? -1 : 1;
    return 0;
}

/* Does the candidate cover an edge not covered by any selected teacher? */
static int coversExclusiveEdge(Scheduler *sc, seed *cand, seed **selected, int nSel){
    if (!cand || !cand->coverage)
        return 0;
    for (size_t t = 0; t < cand->coverage->table_size; t++){
        for (EdgeInfo *e = cand->coverage->table[t]; e; e = e->next){
            int covered = 0;
            for (int i = 0; i < nSel; i++){
                if (selected[i] && selected[i]->coverage &&
                    map_coverage_has_edge(selected[i]->coverage, e->edge_id)){
                    covered = 1;
                    break;
                }
            }
            if (!covered)
                return 1;
        }
    }
    return 0;
}

static void addTeacher(Scheduler *sc, seed *s){
    if (sc->teacherCount < K_POP && s)
        sc->teachers[sc->teacherCount++] = s;
}

static void selectTeachers(Scheduler *sc, GroupMode mode){
    sc->teacherCount = 0;
    int K = K_POP;

    if (mode == GROUP_MODE_KEEP_TEACHERS){
        for (int i = 0; i < sc->prevTeachers.n; i++){
            SchedMeta *m = metaById(sc, sc->prevTeachers.v[i]);
            if (metaIsLiveCorpus(m))
                addTeacher(sc, m->s);
        }
        if (sc->teacherCount > 0)
            return;
        /* all previous teachers died: fall through to a full refresh */
    }

    /* ---------- candidate pool ---------- */
    IdList pool = {NULL, 0, 0};
    int excludePrev = (mode == GROUP_MODE_REBUILD_EXCL);
    if (!excludePrev)
        for (int i = 0; i < sc->prevTeachers.n; i++)
            poolPushLive(sc, &pool, sc->prevTeachers.v[i]);
    for (int i = 0; i < sc->frontier.n; i++)
        poolPushLive(sc, &pool, sc->frontier.v[i]);

    /* TopK by rare contribution over Q */
    {
        TopKItem *top = (TopKItem*)calloc((size_t)(K > 0 ? K : 1), sizeof(TopKItem));
        int n = 0;
        for (int i = 0; i < sc->metaCount; i++){
            SchedMeta *m = metaAt(sc, i);
            if (!metaIsLiveCorpus(m))
                continue;
            topkInsert(top, &n, K, m->id, metaRare(sc, m));
        }
        for (int i = 0; i < n; i++)
            poolPushLive(sc, &pool, top[i].id);
        free(top);
    }
    /* TopK by least task usage over Q */
    {
        TopKItem *top = (TopKItem*)calloc((size_t)(K > 0 ? K : 1), sizeof(TopKItem));
        int n = 0;
        for (int i = 0; i < sc->metaCount; i++){
            SchedMeta *m = metaAt(sc, i);
            if (!metaIsLiveCorpus(m))
                continue;
            topkInsert(top, &n, K, m->id, -(double)m->taskUses);
        }
        for (int i = 0; i < n; i++)
            poolPushLive(sc, &pool, top[i].id);
        free(top);
    }
    poolSortDedup(&pool);

    /* ---------- Guide-capability vectors and role-state tiers ---------- */
    int n = pool.n;
    DomItem *items = NULL;
    int *order = NULL;
    int *tier = NULL;
    if (n > 0){
        items = (DomItem*)calloc((size_t)n, sizeof(DomItem));
        order = (int*)calloc((size_t)n, sizeof(int));
        tier = (int*)calloc((size_t)n, sizeof(int));
    }
    for (int i = 0; i < n; i++){
        SchedMeta *m = metaById(sc, pool.v[i]);
        RoleCap cg;
        tier[i] = roleTier(sc, m, SCHED_ROLE_G, &cg);
        items[i].idx = i;
        items[i].v[0] = cg.effTime;
        items[i].v[1] = cg.effExec;
        items[i].v[2] = cg.rel;
        items[i].v[3] = metaRare(sc, m);
        items[i].v[4] = cg.under;
    }
    assignFronts(items, n, 5);

    /* order: role-state tier first (ACTIVE < PROVISIONAL < DECLINING <
     * INEFFECTIVE), then Pareto front, then rotation preference, rare
     * value and stable id. */
    for (int i = 0; i < n; i++)
        order[i] = i;
    for (int i = 1; i < n; i++){
        int cur = order[i];
        int j = i - 1;
        while (j >= 0){
            int oj = order[j];
            int cmp;
            if (tier[oj] != tier[cur])
                cmp = tier[oj] < tier[cur] ? 1 : -1;
            else if (items[oj].front != items[cur].front)
                cmp = items[oj].front < items[cur].front ? 1 : -1;
            else {
                SchedMeta *ma = metaById(sc, pool.v[oj]);
                SchedMeta *mb = metaById(sc, pool.v[cur]);
                cmp = rotationPref(sc, ma, mb);
                if (cmp == 0)
                    cmp = (metaRare(sc, ma) < metaRare(sc, mb)) ? 1 :
                          (metaRare(sc, ma) > metaRare(sc, mb)) ? -1 : 0;
                if (cmp == 0 && ma && mb)
                    cmp = ma->id < mb->id ? -1 : (ma->id > mb->id ? 1 : 0);
            }
            if (cmp > 0){
                order[j + 1] = order[j];
                j--;
            } else {
                break;
            }
        }
        order[j + 1] = cur;
    }
    int orderLen = n;

    /* ---------- pass 1: at most one teacher per family ---------- */
    IdList usedFams = {NULL, 0, 0};
    char *taken = (char*)calloc((size_t)(n > 0 ? n : 1), 1);
    for (int oi = 0; oi < orderLen && sc->teacherCount < K; oi++){
        int i = order[oi];
        SchedMeta *m = metaById(sc, pool.v[i]);
        if (!metaIsLiveCorpus(m) || taken[i])
            continue;
        if (idHas(&usedFams, m->familyKey))
            continue;
        taken[i] = 1;
        idPush(&usedFams, m->familyKey);
        addTeacher(sc, m->s);
    }
    /* ---------- pass 2: second member needs an exclusive edge ---------- */
    for (int oi = 0; oi < orderLen && sc->teacherCount < K; oi++){
        int i = order[oi];
        SchedMeta *m = metaById(sc, pool.v[i]);
        if (!metaIsLiveCorpus(m) || taken[i])
            continue;
        if (!coversExclusiveEdge(sc, m->s, sc->teachers, sc->teacherCount))
            continue;
        taken[i] = 1;
        addTeacher(sc, m->s);
    }
    /* ---------- pass 3: INEFFECTIVE backfill only when short ----------- */
    for (int oi = 0; oi < orderLen && sc->teacherCount < K; oi++){
        int i = order[oi];
        SchedMeta *m = metaById(sc, pool.v[i]);
        if (!metaIsLiveCorpus(m) || taken[i])
            continue;
        taken[i] = 1;
        addTeacher(sc, m->s);
    }
    /* ---------- z >= 2 backfill from excluded previous teachers --------- */
    if (excludePrev && sc->teacherCount < K){
        printf("[sched] ROTATION_UNAVAILABLE: backfilling previous teachers "
               "(teachers=%d)\n", sc->teacherCount);
        for (int i = 0; i < sc->prevTeachers.n && sc->teacherCount < K; i++){
            SchedMeta *m = metaById(sc, sc->prevTeachers.v[i]);
            if (metaIsLiveCorpus(m) && !idHas(&pool, m->id))
                addTeacher(sc, m->s);
            else if (metaIsLiveCorpus(m)){
                /* already in pool but not selected: check not already added */
                int dup = 0;
                for (int t = 0; t < sc->teacherCount; t++)
                    if (sc->teachers[t] == m->s){ dup = 1; break; }
                if (!dup)
                    addTeacher(sc, m->s);
            }
        }
    }

    free(taken);
    free(items);
    free(order);
    free(tier);
    free(pool.v);
    free(usedFams.v);
}

/* Is there at least one current teacher forming an admissible pair with
 * c (identity/lineage plus U-migration and behavioral difference, but
 * ignoring cooldowns)? Apprentices without any admissible teacher are
 * filtered out before selection. */
static int hasAdmissibleTeacher(Scheduler *sc, seed *c){
    SchedMeta *mc = metaOf(sc, c);
    if (!mc)
        return 0;
    for (int i = 0; i < sc->teacherCount; i++){
        seed *t = sc->teachers[i];
        if (!t || t == c)
            continue;
        SchedMeta *mt = metaOf(sc, t);
        if (!mt || mt->familyKey == mc->familyKey)
            continue;
        if (pairAdmissible(sc, t, c, NULL))
            return 1;
    }
    return 0;
}

static int isTeacherMember(Scheduler *sc, seed *s){
    for (int i = 0; i < sc->teacherCount; i++)
        if (sc->teachers[i] == s)
            return 1;
    return 0;
}

static void addApprentice(Scheduler *sc, seed *s){
    if (sc->appCount < K_POP && s)
        sc->apps[sc->appCount++] = s;
}

static int apprenticeUsable(Scheduler *sc, SchedMeta *m){
    if (!m || !m->s)
        return 0;
    if (m->owner != SEED_OWNER_CORPUS && m->owner != SEED_OWNER_BRIDGE &&
        m->owner != SEED_OWNER_GENERATOR)
        return 0;
    if (m->owner == SEED_OWNER_CORPUS && !m->s->inCorpus)
        return 0;
    if (isTeacherMember(sc, m->s))
        return 0;
    return hasAdmissibleTeacher(sc, m->s);
}

static void selectApprentices(Scheduler *sc, int excludePrev){
    sc->appCount = 0;
    int K = K_POP;

    /* valid previous apprentices: still owned by Q or the Bridge */
    IdList validPrev = {NULL, 0, 0};
    for (int i = 0; i < sc->prevApps.n; i++){
        SchedMeta *m = metaById(sc, sc->prevApps.v[i]);
        if (m && m->s &&
            ((m->owner == SEED_OWNER_CORPUS && m->s->inCorpus) ||
             m->owner == SEED_OWNER_BRIDGE))
            idPush(&validPrev, m->id);
    }

    IdList pool = {NULL, 0, 0};
    if (!excludePrev)
        for (int i = 0; i < validPrev.n; i++)
            idPush(&pool, validPrev.v[i]);
    /* Front: fresh corpus seeds incubate as apprentices first (§8) */
    for (int i = 0; i < sc->frontier.n; i++)
        poolPushLive(sc, &pool, sc->frontier.v[i]);
    for (int i = 0; i < sc->bridgeCount; i++){
        SchedMeta *m = metaOf(sc, sc->bridge[i]);
        if (m)
            idPush(&pool, m->id);
    }
    for (int i = 0; i < sc->genRound.n; i++)
        idPush(&pool, sc->genRound.v[i]);
    for (int i = 0; i < sc->tempCount; i++){
        SchedMeta *m = metaOf(sc, sc->temps[i]);
        if (m)
            idPush(&pool, m->id);
    }
    {
        TopKItem *top = (TopKItem*)calloc((size_t)(K > 0 ? K : 1), sizeof(TopKItem));
        int n = 0;
        for (int i = 0; i < sc->metaCount; i++){
            SchedMeta *m = metaAt(sc, i);
            if (!metaIsLiveCorpus(m))
                continue;
            topkInsert(top, &n, K, m->id, -(double)m->taskUses);
        }
        for (int i = 0; i < n; i++)
            idPush(&pool, top[i].id);
        free(top);
    }
    poolSortDedup(&pool);

    /* filter first so vectors are only computed for usable candidates */
    IdList usable = {NULL, 0, 0};
    for (int i = 0; i < pool.n; i++){
        SchedMeta *m = metaById(sc, pool.v[i]);
        if (apprenticeUsable(sc, m))
            idPush(&usable, m->id);
    }

    /* Initial-capability vectors and role-state tiers (RECEPTIVE <
     * UNTESTED < DECLINING < INEFFECTIVE). */
    int n = usable.n;
    DomItem *items = NULL;
    int *tier = NULL;
    if (n > 0){
        items = (DomItem*)calloc((size_t)n, sizeof(DomItem));
        tier = (int*)calloc((size_t)n, sizeof(int));
        for (int i = 0; i < n; i++){
            SchedMeta *m = metaById(sc, usable.v[i]);
            RoleCap ci;
            tier[i] = roleTier(sc, m, SCHED_ROLE_I, &ci);
            items[i].idx = i;
            items[i].v[0] = ci.effTime;
            items[i].v[1] = ci.effExec;
            items[i].v[2] = ci.rel;
            items[i].v[3] = metaRare(sc, m);
            items[i].v[4] = ci.under;
        }
        assignFronts(items, n, 5);
    }

    /* single ordering: tier, then front, then rotation preference, id */
    int *order = NULL;
    if (n > 0)
        order = (int*)calloc((size_t)n, sizeof(int));
    for (int i = 0; i < n; i++)
        order[i] = i;
    for (int i = 1; i < n; i++){
        int cur = order[i];
        int j = i - 1;
        while (j >= 0){
            int oj = order[j];
            int cmp;
            if (tier[oj] != tier[cur])
                cmp = tier[oj] < tier[cur] ? 1 : -1;
            else if (items[oj].front != items[cur].front)
                cmp = items[oj].front < items[cur].front ? 1 : -1;
            else {
                SchedMeta *ma = metaById(sc, usable.v[oj]);
                SchedMeta *mb = metaById(sc, usable.v[cur]);
                cmp = rotationPref(sc, ma, mb);
                if (cmp == 0 && ma && mb)
                    cmp = ma->id < mb->id ? -1 : (ma->id > mb->id ? 1 : 0);
            }
            if (cmp > 0){
                order[j + 1] = order[j];
                j--;
            } else {
                break;
            }
        }
        order[j + 1] = cur;
    }

    /* fill in tier order; the splitting group uses max-min D_Φ separation */
    {
        int oi = 0;
        while (oi < n && sc->appCount < K){
            /* collect the next contiguous (tier, front) group */
            int g = oi;
            while (g < n && tier[order[g]] == tier[order[oi]] &&
                   items[order[g]].front == items[order[oi]].front)
                g++;
            int fn = g - oi;
            int *idxs = (int*)calloc((size_t)(fn > 0 ? fn : 1), sizeof(int));
            for (int i = 0; i < fn; i++)
                idxs[i] = order[oi + i];

            if (sc->appCount + fn <= K){
                for (int i = 0; i < fn; i++){
                    SchedMeta *m = metaById(sc, usable.v[idxs[i]]);
                    addApprentice(sc, m->s);
                }
            } else {
                int remaining = K - sc->appCount;
                char *used = (char*)calloc((size_t)(fn > 0 ? fn : 1), 1);
                while (remaining > 0){
                    int best = -1;
                    double bestSep = -1.0;
                    for (int i = 0; i < fn; i++){
                        if (used[i])
                            continue;
                        SchedMeta *mi = metaById(sc, usable.v[idxs[i]]);
                        double sep = 2.0;
                        for (int a = 0; a < sc->appCount; a++){
                            double d = unitJaccardDist(mi->s, sc->apps[a]);
                            if (d < sep)
                                sep = d;
                        }
                        if (best < 0 || sep > bestSep){
                            best = i;
                            bestSep = sep;
                        } else if (sep == bestSep){
                            SchedMeta *mb = metaById(sc, usable.v[idxs[best]]);
                            int cmp = rotationPref(sc, mi, mb);
                            if (cmp < 0)
                                best = i;
                            else if (cmp == 0 && mb && mi->id < mb->id)
                                best = i;
                        }
                    }
                    if (best < 0)
                        break;
                    used[best] = 1;
                    SchedMeta *m = metaById(sc, usable.v[idxs[best]]);
                    addApprentice(sc, m->s);
                    remaining--;
                }
                free(used);
            }
            free(idxs);
            oi = g;
        }
    }

    /* backfill from excluded previous apprentices */
    if (excludePrev && sc->appCount < K){
        for (int i = 0; i < validPrev.n && sc->appCount < K; i++){
            SchedMeta *m = metaById(sc, validPrev.v[i]);
            if (apprenticeUsable(sc, m)){
                int dup = 0;
                for (int a = 0; a < sc->appCount; a++)
                    if (sc->apps[a] == m->s){ dup = 1; break; }
                if (!dup)
                    addApprentice(sc, m->s);
            }
        }
    }

    free(items);
    free(tier);
    free(order);
    free(pool.v);
    free(usable.v);
    free(validPrev.v);
}

/* ------------------------------------------------------------------ */
/* legal edges and maximum matching                                    */
/* ------------------------------------------------------------------ */

typedef struct {
    int m, a;                /* indices into round views */
    double effDTime;         /* teach-direction wall efficiency   (desc) */
    double effDExec;         /* teach-direction exec efficiency   (desc) */
    double relGM;            /* Rel_G(master)                     (desc) */
    double relIA;            /* Rel_I(apprentice)                 (desc) */
    double tMin;             /* min(U_AM, U_MA) / |Φc u Φc|        (desc) */
    double tSum;             /* (U_AM + U_MA) / |Φc u Φc|         (desc) */
    double bR;               /* frequency-weighted behavior ratio (desc) */
    int fresh;               /* never-used concrete pair                  */
    int aux1;                /* terminal-category symmetric difference    */
    int aux2;                /* repetition-continuation difference        */
    int usesSum;
    int hist;                /* pair usage count */
    int eligible;            /* L_t^+ benefit eligibility (fallback rule) */
    int predicted;           /* retained in stats; always true without learning */
    int source;
    unsigned long mid, aid;
} SchedEdge;

/* Pair priority (lexicographic, no weighting): directed benefit first
 * (Eff_D^time, Eff_D^exec, Rel_G(M), Rel_I(A) — design doc §12), then the
 * static complementarity keys (T_min, T_Σ, B_t^R), then fresh pairs,
 * auxiliary differences, usage fairness, pair history and stable ids. GSD
 * is NOT part of pairing — it is only computed by PR once a task is
 * fixed. */
static int cmpEdge(const void *x, const void *y){
    const SchedEdge *a = (const SchedEdge*)x;
    const SchedEdge *b = (const SchedEdge*)y;
    if (a->effDTime != b->effDTime)
        return a->effDTime > b->effDTime ? -1 : 1;
    if (a->effDExec != b->effDExec)
        return a->effDExec > b->effDExec ? -1 : 1;
    if (a->relGM != b->relGM)
        return a->relGM > b->relGM ? -1 : 1;
    if (a->relIA != b->relIA)
        return a->relIA > b->relIA ? -1 : 1;
    if (a->tMin != b->tMin)
        return a->tMin > b->tMin ? -1 : 1;
    if (a->tSum != b->tSum)
        return a->tSum > b->tSum ? -1 : 1;
    if (a->bR != b->bR)
        return a->bR > b->bR ? -1 : 1;
    if (a->fresh != b->fresh)
        return a->fresh ? -1 : 1;
    if (a->aux1 != b->aux1)
        return a->aux1 > b->aux1 ? -1 : 1;
    if (a->aux2 != b->aux2)
        return a->aux2 > b->aux2 ? -1 : 1;
    if (a->usesSum != b->usesSum)
        return a->usesSum < b->usesSum ? -1 : 1;
    if (a->hist != b->hist)
        return a->hist < b->hist ? -1 : 1;
    if (a->mid != b->mid)
        return a->mid < b->mid ? -1 : 1;
    if (a->aid != b->aid)
        return a->aid < b->aid ? -1 : 1;
    return 0;
}

/* Diversity duty (design doc §12 case 3): an endpoint that is the only
 * representative of its family among the round views, or that covers an
 * edge no other round-view member covers. */
static int familyOrCoverageDuty(Scheduler *sc, SchedMeta *mm, SchedMeta *ma){
    for (int pass = 0; pass < 2; pass++){
        SchedMeta *m = pass ? ma : mm;
        int sole = 1;
        for (int i = 0; i < sc->teacherCount && sole; i++){
            SchedMeta *o = metaOf(sc, sc->teachers[i]);
            if (o && o != m && o->familyKey == m->familyKey)
                sole = 0;
        }
        for (int i = 0; i < sc->appCount && sole; i++){
            SchedMeta *o = metaOf(sc, sc->apps[i]);
            if (o && o != m && o->familyKey == m->familyKey)
                sole = 0;
        }
        if (sole)
            return 1;
    }
    /* exclusive-coverage duty among the round views */
    for (int pass = 0; pass < 2; pass++){
        seed *cand = pass ? ma->s : mm->s;
        if (!cand || !cand->coverage)
            continue;
        for (size_t t = 0; t < cand->coverage->table_size; t++){
            for (EdgeInfo *e = cand->coverage->table[t]; e; e = e->next){
                int covered = 0;
                for (int i = 0; i < sc->teacherCount && !covered; i++){
                    seed *o = sc->teachers[i];
                    if (o != cand && o->coverage &&
                        map_coverage_has_edge(o->coverage, e->edge_id))
                        covered = 1;
                }
                for (int i = 0; i < sc->appCount && !covered; i++){
                    seed *o = sc->apps[i];
                    if (o != cand && o->coverage &&
                        map_coverage_has_edge(o->coverage, e->edge_id))
                        covered = 1;
                }
                if (!covered)
                    return 1;
            }
        }
    }
    return 0;
}

/* L_t^+ benefit eligibility of the TEACH direction (A initial, M guide):
 * no directed history (exploration chance), or a history with positive
 * edge yield, or the endpoint carries family/coverage diversity duty. */
static int edgeEligible(Scheduler *sc, SchedMeta *mm, SchedMeta *ma){
    for (int i = 0; i < sc->dirCount; i++){
        if (sc->dirs[i].iid == ma->id && sc->dirs[i].gid == mm->id){
            if (sc->dirs[i].edges > 0)
                return 1;
            /* failed before: keep only for diversity duty */
            return familyOrCoverageDuty(sc, mm, ma);
        }
    }
    return 1;   /* unknown direction: exploration opportunity */
}

static int teacherBudgetAvailable(const SchedMeta *m){
    return m && m->recentTeacherCandidates < SCHED_TEACHER_CANDIDATE_BUDGET &&
           m->recentTeacherWall < SCHED_TEACHER_WALL_BUDGET;
}

/* Build the admissible interaction graph over the round views: an edge
 * exists iff identity/lineage, Admissible_t (Reach + both U directions +
 * behavioral difference) and the cooldowns hold. Edges carry the directed
 * benefit keys and the static complementarity metrics. */
static int buildEdges(Scheduler *sc, SchedEdge **out, int allowTauL){
    int cap = 64;
    SchedEdge *edges = (SchedEdge*)malloc(sizeof(SchedEdge) * cap);
    int n = 0;
    for (int mi = 0; mi < sc->teacherCount; mi++){
        seed *M = sc->teachers[mi];
        if (!M)
            continue;
        SchedMeta *mm = metaOf(sc, M);
        if (!mm || !teacherBudgetAvailable(mm))
            continue;

        RoleCap cg;
        roleCapability(sc, mm, SCHED_ROLE_G, &cg);
        for (int ai = 0; ai < sc->appCount; ai++){
            seed *A = sc->apps[ai];
            if (!A || A == M)
                continue;
            SchedMeta *ma = metaOf(sc, A);
            if (!ma || ma->familyKey == mm->familyKey)
                continue;
            PairMetrics pm;
            if (!pairAdmissible(sc, M, A, &pm))
                continue;
            if (!pairUsable(sc, mm->id, ma->id, sc->quantum))
                continue;
            if (!allowTauL && !famUsable(sc, mm->familyKey, ma->familyKey, sc->quantum))
                continue;
            if (n >= cap){
                cap *= 2;
                SchedEdge *ne = (SchedEdge*)realloc(edges, sizeof(SchedEdge) * cap);
                if (!ne){
                    free(edges);
                    *out = NULL;
                    return 0;
                }
                edges = ne;
            }
            SchedEdge *e = &edges[n++];
            e->m = mi;
            e->a = ai;
            e->hist = pairHistory(sc, mm->id, ma->id);
            e->fresh = (e->hist == 0);
            double denom = pm.unionUnits > 0 ? (double)pm.unionUnits : 1.0;
            double um = (double)pm.uAM / denom;
            double ua = (double)pm.uMA / denom;
            e->tMin = um < ua ? um : ua;
            e->tSum = um + ua;
            e->bR = pm.bR;
            e->aux1 = pm.aux1;
            e->aux2 = pm.aux2;
            e->usesSum = mm->taskUses + ma->taskUses;
            e->mid = mm->id;
            e->aid = ma->id;
            RoleCap ci;
            roleCapability(sc, ma, SCHED_ROLE_I, &ci);
            e->relGM = cg.rel;
            e->relIA = ci.rel;
            dirEfficiency(sc, ma->id, mm->id, cg.rel * ci.rel,
                          &e->effDTime, &e->effDExec);
            e->eligible = edgeEligible(sc, mm, ma);
            int source = ma->owner == SEED_OWNER_BRIDGE ? SCHED_SOURCE_BRIDGE :
                         (ma->owner == SEED_OWNER_GENERATOR ||
                          ma->source == SCHED_SRC_GEN ? SCHED_SOURCE_GENERATOR :
                          SCHED_SOURCE_CORPUS);
            e->source = source;
            e->predicted = 1;
            if (e->eligible)
                statsRecordInteractionEdge(sc->rounds, sc->quantum,
                                           schedulerPhaseName(sc->phase),
                                           e->mid, e->aid,
                                           schedulerSourceName(e->source),
                                           e->fresh, e->hist, e->eligible,
                                           e->predicted, e->tMin, e->tSum, e->bR);
        }
    }
    if (n > 1)
        qsort(edges, (size_t)n, sizeof(SchedEdge), cmpEdge);
    *out = edges;
    return n;
}

/* Kuhn's algorithm; skipA emulates removing one apprentice column (the
 * corresponding teacher row is simply never tried by the caller). */
static int kuhnTry(int u, const char *adj, int nA, int skipA,
                   char *vis, int *matchA){
    for (int v = 0; v < nA; v++){
        if (v == skipA || vis[v])
            continue;
        if (!adj[u * nA + v])
            continue;
        vis[v] = 1;
        if (matchA[v] < 0 || kuhnTry(matchA[v], adj, nA, skipA, vis, matchA)){
            matchA[v] = u;
            return 1;
        }
    }
    return 0;
}

static int maxMatchSkip(const char *adj, int nT, int nA, int skipM, int skipA){
    if (nT <= 0 || nA <= 0)
        return 0;
    int *matchA = (int*)malloc(sizeof(int) * (size_t)nA);
    char *vis = (char*)malloc((size_t)nA);
    if (!matchA || !vis){
        free(matchA);
        free(vis);
        return 0;
    }
    for (int v = 0; v < nA; v++)
        matchA[v] = -1;
    int result = 0;
    for (int u = 0; u < nT; u++){
        if (u == skipM)
            continue;
        memset(vis, 0, (size_t)nA);
        if (kuhnTry(u, adj, nA, skipA, vis, matchA))
            result++;
    }
    free(matchA);
    free(vis);
    return result;
}

static char *edgesToAdj(Scheduler *sc, SchedEdge *edges, int n){
    int nT = sc->teacherCount, nA = sc->appCount;
    char *adj = (char*)calloc((size_t)(nT > 0 ? nT : 1) * (size_t)(nA > 0 ? nA : 1), 1);
    if (!adj)
        return NULL;
    for (int i = 0; i < n; i++)
        adj[edges[i].m * nA + edges[i].a] = 1;
    return adj;
}

/* Highest-priority edge that belongs to some maximum matching of the
 * L_t^+ benefit-eligible subgraph. When the filter would empty the graph,
 * fall back to the full admissible graph (minimum-verification rule,
 * design doc §12 case 4). */
static int pickBestEdge(Scheduler *sc, SchedEdge *edges, int n){
    if (n <= 0 || !sc->teacherCount || !sc->appCount)
        return -1;
    int *subset = (int*)malloc(sizeof(int) * (size_t)n);
    if (!subset)
        return -1;
    int ns = 0;
    for (int i = 0; i < n; i++)
        if (edges[i].eligible)
            subset[ns++] = i;
    if (ns == 0){
        for (int i = 0; i < n; i++)
            subset[ns++] = i;
        printf("[sched] benefit filter empty: falling back to full graph\n");
    }
    int nT = sc->teacherCount, nA = sc->appCount;
    char *adj = (char*)calloc((size_t)(nT > 0 ? nT : 1) * (size_t)(nA > 0 ? nA : 1), 1);
    int pick = -1;
    if (adj){
        for (int i = 0; i < ns; i++)
            adj[edges[subset[i]].m * nA + edges[subset[i]].a] = 1;
        int total = maxMatchSkip(adj, nT, nA, -1, -1);
        for (int i = 0; i < ns && pick < 0; i++){
            int e = subset[i];
            if (maxMatchSkip(adj, nT, nA, edges[e].m, edges[e].a) == total - 1)
                pick = e;
        }
        free(adj);
    }
    free(subset);
    return pick;
}

/* ------------------------------------------------------------------ */
/* Generator supplement                                                */
/* ------------------------------------------------------------------ */

static seed *generateOneSeed(void){
    parsedTokenNode *pt = generateSeedWithLimits(GENERATOR_SEED_TOKEN_MINIMUM,
                                                 GENERATOR_SEED_TOKEN_MAXIMUM, 1);
    if (!pt)
        return NULL;
    int maxId = 1;
    setParsedTokenNodeIds(pt, &maxId);
    for (parsedTokenNode *p = pt; p; p = p->nextNode){
        updateRelativeDepth(p);
        updateRelativeLevel(p);
        setParsedTokenItemNums(p);
    }
    MapCoverage *cov = evaluateTreeCoverage(pt);
    if (!cov){
        freeParsedTokenNode(pt);
        return NULL;
    }
    seed *s = createSeed(pt, cov, pt->itemsNum);
    if (!s){
        freeParsedTokenNode(pt);
        map_coverage_free(cov);
        return NULL;
    }
    return s;
}

static void pushTemp(Scheduler *sc, seed *s){
    if (sc->tempCount >= sc->tempCap){
        int nc = sc->tempCap ? sc->tempCap * 2 : 8;
        seed **nt = (seed**)realloc(sc->temps, sizeof(seed*) * nc);
        if (!nt)
            return;
        sc->temps = nt;
        sc->tempCap = nc;
    }
    sc->temps[sc->tempCount++] = s;
    /* the nu-gate proved this seed enlarges the admissible matching, so it
     * joins THIS round's apprentice view immediately (design doc §14);
     * without this, a fully-teacher corpus could never form a session */
    if (sc->appCount < K_POP){
        int dup = 0;
        for (int i = 0; i < sc->appCount; i++)
            if (sc->apps[i] == s){ dup = 1; break; }
        if (!dup)
            sc->apps[sc->appCount++] = s;
    }
}

/* Maximum admissible matching over teachers x (apprentice view u already
 * kept generator temps u optional extra candidate), under the round's
 * tau_L exemption mode. Implements the Generator retention rule
 * nu(G_t^adm + g) > nu(G_t^adm). */
static int admMatchWithTemps(Scheduler *sc, int allowTauL, seed *extra){
    int nT = sc->teacherCount;
    int nA = sc->appCount + sc->tempCount + (extra ? 1 : 0);
    if (nT <= 0 || nA <= 0)
        return 0;
    char *adj = (char*)calloc((size_t)nT * (size_t)nA, 1);
    if (!adj)
        return 0;
    for (int mi = 0; mi < nT; mi++){
        seed *M = sc->teachers[mi];
        SchedMeta *mm = M ? metaOf(sc, M) : NULL;
        if (!mm)
            continue;
        int col = 0;
        for (int ai = 0; ai < sc->appCount; ai++, col++){
            seed *A = sc->apps[ai];
            SchedMeta *ma = A ? metaOf(sc, A) : NULL;
            if (ma && ma->familyKey != mm->familyKey &&
                pairUsable(sc, mm->id, ma->id, sc->quantum) &&
                (allowTauL || famUsable(sc, mm->familyKey, ma->familyKey, sc->quantum)) &&
                pairAdmissible(sc, M, A, NULL))
                adj[mi * nA + col] = 1;
        }
        for (int ti = 0; ti < sc->tempCount; ti++, col++){
            seed *A = sc->temps[ti];
            SchedMeta *ma = A ? metaOf(sc, A) : NULL;
            if (ma && ma->familyKey != mm->familyKey &&
                pairUsable(sc, mm->id, ma->id, sc->quantum) &&
                (allowTauL || famUsable(sc, mm->familyKey, ma->familyKey, sc->quantum)) &&
                pairAdmissible(sc, M, A, NULL))
                adj[mi * nA + col] = 1;
        }
        if (extra){
            SchedMeta *ma = metaOf(sc, extra);
            if (ma && ma->familyKey != mm->familyKey &&
                pairUsable(sc, mm->id, ma->id, sc->quantum) &&
                (allowTauL || famUsable(sc, mm->familyKey, ma->familyKey, sc->quantum)) &&
                pairAdmissible(sc, M, extra, NULL))
                adj[mi * nA + col] = 1;
        }
    }
    int result = maxMatchSkip(adj, nT, nA, -1, -1);
    free(adj);
    return result;
}

/* Source-priority classification (design doc section 5): new global edges
 * -> Corpus; otherwise kept only while the candidate raises the maximum
 * admissible matching (nu(G+g) > nu(G)); everything else is released. */
/* want seeds, useExempt = round's tau_L exemption mode; *attempts (optional)
 * receives the number of generated-and-evaluated seeds (source stats). */
static int generatorSupplement(Scheduler *sc, int want, int useExempt,
                               long *attempts){
    if (attempts)
        *attempts = 0;
    int produced = 0;
    int base = admMatchWithTemps(sc, useExempt, NULL);
    for (int i = 0; i < want && !sc->timeUp; i++){
        seed *s = generateOneSeed();
        if (!s)
            break;
        if (attempts)
            (*attempts)++;
        if (s->coverage && corpusNewEdgeCount(sc->corpus, s->coverage) > 0){
            lineageBeginFamily(0);
            seed *adm = corpusAdmit(sc->corpus, s->tokens, s->coverage, s->nodeNums);
            lineageFinish(sc->corpus);
            if (adm){
                scanCorpusIncrements(sc);
                SchedMeta *m = metaOf(sc, adm);
                if (m){
                    m->source = SCHED_SRC_GEN;
                    idPush(&sc->genRound, m->id);
                }
                produced++;
                printf("[sched] generator seed %lu -> Corpus\n", adm->schedId);
            } else {
                freeParsedTokenNode(s->tokens);
                map_coverage_free(s->coverage);
                s->tokens = NULL;
                s->coverage = NULL;
            }
            free(s);   /* the corpus owns the admitted copy */
        } else {
            /* register first so family/cooldown lookups work, then keep
             * the seed only if it enlarges the admissible matching */
            registerSeed(sc, s, SEED_OWNER_GENERATOR, SCHED_SRC_GEN);
            int withG = admMatchWithTemps(sc, useExempt, s);
            if (withG > base){
                pushTemp(sc, s);
                base = withG;
                produced++;
                printf("[sched] generator seed %lu -> temp apprentice set "
                       "(match %d)\n", s->schedId, withG);
            } else {
                killMeta(sc, s);
                freeSeed(s);
            }
        }
    }
    return produced;
}

/* ------------------------------------------------------------------ */
/* Bridge: online bounded trajectory archive                           */
/* ------------------------------------------------------------------ */

/* Round views (teachers/apps) and task parents hold raw seed pointers for the
 * whole round, so seeds retired from the Bridge or the corpus mid-round must
 * not be freed until the views are rebuilt. Quarantine them here; the physical
 * free happens in reapFlush() at round end. */
static void reapSeed(Scheduler *sc, seed *s){
    if (!s)
        return;
    if (sc->reapCount >= sc->reapCap){
        int nc = sc->reapCap ? sc->reapCap * 2 : 16;
        seed **nr = (seed**)realloc(sc->reap, sizeof(seed*) * nc);
        if (!nr){
            freeSeed(s);   /* cannot quarantine: free immediately */
            return;
        }
        sc->reap = nr;
        sc->reapCap = nc;
    }
    sc->reap[sc->reapCount++] = s;
}

static void reapFlush(Scheduler *sc){
    for (int i = 0; i < sc->reapCount; i++)
        freeSeed(sc->reap[i]);
    sc->reapCount = 0;
}

static void evictBridge(Scheduler *sc, int idx){
    seed *b = sc->bridge[idx];
    killMeta(sc, b);
    sc->bridge[idx] = sc->bridge[--sc->bridgeCount];
    reapSeed(sc, b);
}

/* Bridge value V_B = <ConvPrior, R_Q, Under_I> (design doc §15):
 * conversion credit first, then rare-edge knowledge, then Initial-side
 * underexposure. 1 if x is strictly better. */
static int bridgeBetter(Scheduler *sc, seed *x, seed *y){
    SchedMeta *mx = metaOf(sc, x);
    SchedMeta *my = metaOf(sc, y);
    double cx = mx ? (1.0 + (double)mx->bridgeConverts) / (2.0 + (double)mx->bridgeTrials) : 0.5;
    double cy = my ? (1.0 + (double)my->bridgeConverts) / (2.0 + (double)my->bridgeTrials) : 0.5;
    if (cx != cy)
        return cx > cy;
    double rx = (x && x->coverage) ? corpusRareContribution(sc->corpus, x->coverage) : 0.0;
    double ry = (y && y->coverage) ? corpusRareContribution(sc->corpus, y->coverage) : 0.0;
    if (rx != ry)
        return rx > ry;
    RoleCap ix, iy;
    roleCapability(sc, mx, SCHED_ROLE_I, &ix);
    roleCapability(sc, my, SCHED_ROLE_I, &iy);
    if (ix.under != iy.under)
        return ix.under > iy.under;
    return 0;
}

static int bridgeEquivalent(seed *a, const char *sigA, seed *b){
    const char *sigB = seedSignature(b);
    if (!sigA || !sigB || strcmp(sigA, sigB) != 0)
        return 0;
    return coverageEqual(a->coverage, b->coverage);
}

/* ns: unregistered content clone; sig: freshly built signature (ownership
 * passes to ns on insertion, freed by the caller otherwise). prot1/prot2 are
 * the current task's parents: they stay pinned for the duration of the task
 * (Path Relinking keeps reading their trees), so they must never be evicted
 * by an equivalence replacement or a capacity competition. */
static int bridgeAdmit(Scheduler *sc, seed *ns, char *sig, seed *prot1, seed *prot2){
    if (!ns || !sig){
        freeSeed(ns);
        free(sig);
        return 0;
    }
    /* corpus equivalence: the corpus owner always wins */
    for (int i = 0; i < sc->corpus->size; i++){
        seed *q = sc->corpus->seeds[i];
        if (bridgeEquivalent(ns, sig, q)){
            freeSeed(ns);
            free(sig);
            return 0;
        }
    }
    /* bridge equivalence */
    for (int i = 0; i < sc->bridgeCount; i++){
        seed *b = sc->bridge[i];
        if (bridgeEquivalent(ns, sig, b)){
            if (b == prot1 || b == prot2){
                /* pinned parent: keep it, drop the equivalent twin */
                freeSeed(ns);
                free(sig);
                return 0;
            }
            SchedMeta *mb = metaOf(sc, b);
            /* keep order: fewer uses, fewer bridge failures, smaller id */
            if (mb && (mb->taskUses > 0 || mb->bridgeFails > 0)){
                evictBridge(sc, i);   /* the fresh copy replaces the worn twin */
                i--;                  /* re-check the swapped-in member */
            } else {
                freeSeed(ns);
                free(sig);
                return 0;
            }
        }
    }
    if (sc->bridgeCount < K_POP){
        ns->signature = sig;
        registerSeed(sc, ns, SEED_OWNER_BRIDGE, SCHED_SRC_PR);
        sc->bridge[sc->bridgeCount++] = ns;
        printf("[sched] bridge admit id=%lu size=%d\n", ns->schedId, sc->bridgeCount);
        return 1;
    }
    /* full: compete with the lowest-priority member (parents stay pinned) */
    int worst = -1;
    for (int i = 0; i < sc->bridgeCount; i++){
        seed *b = sc->bridge[i];
        if (b == prot1 || b == prot2)
            continue;
        if (worst < 0 || bridgeBetter(sc, sc->bridge[worst], b))
            worst = i;
    }
    if (worst < 0){
        freeSeed(ns);   /* every slot is a pinned parent */
        free(sig);
        return 0;
    }
    seed *w = sc->bridge[worst];
    unsigned long wid = w->schedId;
    if (bridgeBetter(sc, ns, w)){
        evictBridge(sc, worst);
        ns->signature = sig;
        registerSeed(sc, ns, SEED_OWNER_BRIDGE, SCHED_SRC_PR);
        sc->bridge[sc->bridgeCount++] = ns;
        printf("[sched] bridge replace id=%lu (ousted %lu)\\n", ns->schedId, wid);
        return 1;
    }
    /* lexicographic tie: prefer the structurally more separated newcomer
     * measured in the scale-independent D_Φ */
    int tie = !bridgeBetter(sc, w, ns);
    if (tie){
        double sepNew = 2.0, sepOld = 2.0;
        for (int i = 0; i < sc->bridgeCount; i++){
            if (i == worst)
                continue;
            double dn = unitJaccardDist(ns, sc->bridge[i]);
            double dow = unitJaccardDist(w, sc->bridge[i]);
            if (dn < sepNew)
                sepNew = dn;
            if (dow < sepOld)
                sepOld = dow;
        }
        if (sepNew > sepOld){
            evictBridge(sc, worst);
            ns->signature = sig;
            registerSeed(sc, ns, SEED_OWNER_BRIDGE, SCHED_SRC_PR);
            sc->bridge[sc->bridgeCount++] = ns;
            printf("[sched] bridge replace id=%lu (ousted %lu)\\n", ns->schedId, wid);
            return 1;
        }
    }
    freeSeed(ns);
    free(sig);
    return 0;
}

/* Is this signature already present among live owners (Q or Bridge)? */
static int signatureSeenAnywhere(Scheduler *sc, const char *sig){
    if (!sig)
        return 1;
    for (int i = 0; i < sc->corpus->size; i++){
        const char *qs = seedSignature(sc->corpus->seeds[i]);
        if (qs && strcmp(qs, sig) == 0)
            return 1;
    }
    for (int i = 0; i < sc->bridgeCount; i++){
        const char *bs = seedSignature(sc->bridge[i]);
        if (bs && strcmp(bs, sig) == 0)
            return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* task execution                                                      */
/* ------------------------------------------------------------------ */

/* PRResult disposition: corpus admission (safety branch), else release.
 * Called AFTER bridgeTrySubmit: only results carrying no live new edges
 * reach the Bridge path, so the two dispositions never overlap. */
static void disposeResult(Scheduler *sc, PRResult *r){
    if (!r->tokens){
        if (r->coverage)
            map_coverage_free(r->coverage);
        r->coverage = NULL;
        return;
    }
    if (!r->sameAsInitial && r->coverage &&
        corpusNewEdgeCount(sc->corpus, r->coverage) > 0){
        seed *adm = corpusAdmit(sc->corpus, r->tokens, r->coverage, r->nodeNums);
        if (!adm){
            freeParsedTokenNode(r->tokens);
            map_coverage_free(r->coverage);
        }
        r->tokens = NULL;
        r->coverage = NULL;
        return;
    }
    freeParsedTokenNode(r->tokens);
    r->tokens = NULL;
    if (r->coverage)
        map_coverage_free(r->coverage);
    r->coverage = NULL;
}

/* Direction-level Bridge submission (design doc §15): each executed PR
 * direction contributes AT MOST ONE candidate — the best non-persistent
 * result returned by PR. A result with live new edges is left for corpus
 * admission; otherwise it enters the Bridge when interaction-novel or
 * structurally unseen. *submitted receives 1 when a clone was kept. */
static void bridgeTrySubmit(Scheduler *sc, PRResult *r, seed *init, seed *guide,
                            unsigned long taskLineage, int *submitted){
    if (submitted)
        *submitted = 0;
    if (!r->tokens || r->sameAsInitial)
        return;
    if (r->coverage && corpusNewEdgeCount(sc->corpus, r->coverage) > 0)
        return;   /* new-edge result: belongs to the corpus, not Bridge */
    /* I_birth of the result relative to the direction's parents */
    int iBirth = 0;
    if (r->coverage){
        for (size_t t = 0; t < r->coverage->table_size; t++){
            for (EdgeInfo *e = r->coverage->table[t]; e; e = e->next){
                if (!map_coverage_has_edge(init->coverage, e->edge_id) &&
                    !map_coverage_has_edge(guide->coverage, e->edge_id))
                    iBirth++;
            }
        }
    }
    char *sig = buildSignature(r->tokens);
    int sigNew = sig ? !signatureSeenAnywhere(sc, sig) : 0;
    if (iBirth > 0 || sigNew){
        seed tmp;
        memset(&tmp, 0, sizeof(tmp));
        tmp.tokens = r->tokens;
        tmp.coverage = r->coverage;
        tmp.nodeNums = r->nodeNums;
        seed *ns = cloneSeed(&tmp);
        if (ns){
            lineageAssign(ns, taskLineage);
            int kept = bridgeAdmit(sc, ns, sig, init, guide);
            if (submitted)
                *submitted = kept;
            sig = NULL;   /* ownership passed (or freed) inside bridgeAdmit */
        }
    }
    free(sig);
}

/* Feedback-direction eligibility (design doc §10): runs when the teach
 * direction already paid off, or the apprentice has effective Guide
 * history with a benefit-acceptable reverse direction, or the apprentice
 * is this round's single guide-qualification candidate. */
static int feedbackEligible(Scheduler *sc, seed *M, seed *A, int teachOk){
    if (teachOk)
        return 1;
    SchedMeta *ma = metaOf(sc, A);
    if (!ma)
        return 0;
    RoleCap cg;
    int tierG = roleTier(sc, ma, SCHED_ROLE_G, &cg);
    if (cg.p > 0 && tierG <= 1){
        /* Reverse direction is M initial -> A guide. */
        SchedMeta *mm = metaOf(sc, M);
        if (mm && edgeEligible(sc, ma, mm))
            return 1;
    }
    if (ma->winGCount == 0 && !sc->qualShotUsed &&
        sc->qualShotId && A->schedId == sc->qualShotId){
        sc->qualShotUsed = 1;
        printf("[sched] guide-qualification shot: apprentice %lu\n", A->schedId);
        return 1;
    }
    return 0;
}

/* Bridge conversion bookkeeping for a Bridge-owned session parent
 * (design doc §15): one trial per participation, conversion credit when
 * the session admitted corpus seeds, eviction after two consecutive
 * non-converting trials. */
static void bridgeParentTrial(Scheduler *sc, seed *parent, int productive){
    SchedMeta *m = metaOf(sc, parent);
    if (!m || m->owner != SEED_OWNER_BRIDGE || !m->s)
        return;
    m->bridgeTrials++;
    if (productive){
        m->bridgeConverts++;
        m->bridgeFails = 0;
    } else {
        m->bridgeFails++;
    }
    if (m->bridgeFails >= 2){
        for (int i = 0; i < sc->bridgeCount; i++){
            if (sc->bridge[i] == m->s){
                printf("[sched] bridge evict id=%lu (two non-converting trials)\n",
                       m->id);
                evictBridge(sc, i);
                return;
            }
        }
    }
}

/* Run ONE directed PR (initial -> guide) and settle its outcome:
 * wall time, executed candidates, discovered global edges and corpus
 * admissions (watermark deltas), one optional Bridge submission, then
 * the direction's role-window updates. */
static DirOutcome runDirection(Scheduler *sc, seed *init, seed *guide,
                               unsigned long taskLineage){
    DirOutcome o;
    memset(&o, 0, sizeof(o));
    uint32_t e0 = sc->corpus->globalEdges ? sc->corpus->globalEdges->unique_edges : 0;
    int c0 = sc->corpus->size;
    double t0 = schedWallSec();

    PRResult r = pathRelinking(init, guide, sc->corpus, sc->timeCheck);
    o.cands = r.candidates;
    o.fused = r.tokens && !r.sameAsInitial;
    o.timeLimited = r.timeLimited;

    bridgeTrySubmit(sc, &r, init, guide, taskLineage, &o.b);
    disposeResult(sc, &r);

    uint32_t e1 = sc->corpus->globalEdges ? sc->corpus->globalEdges->unique_edges : 0;
    o.g = (int)(e1 - e0);
    o.kappa = sc->corpus->size - c0;
    o.wall = schedWallSec() - t0;
    o.ok = o.kappa > 0;
    return o;
}

/* One master-apprentice session: teach direction PR(A,M) always runs;
 * the feedback direction PR(M,A) runs only when eligible. Cooldowns and
 * lineage isolation settle once per session. Returns kappa_session. */
static int executeTask(Scheduler *sc, seed *M, seed *A){
    long qTask = sc->quantum;
    /* capture ids up front: bridge parents may be evicted (freed) below */
    unsigned long idM = M->schedId;
    unsigned long idA = A->schedId;
    unsigned long famM = 0, famA = 0;
    SchedMeta *mm = metaOf(sc, M);
    SchedMeta *ma = metaOf(sc, A);
    if (mm)
        famM = mm->familyKey;
    if (ma)
        famA = ma->familyKey;
    unsigned long famPair = pairKeyHash(idM, idA);
    unsigned long taskLineage = lineageBeginFamily(famPair);

    double t0 = schedWallSec();

    /* teach direction: the apprentice absorbs the master (A initial, M guide) */
    DirOutcome ot = runDirection(sc, A, M, taskLineage);
    pushOutcome(sc, ma, SCHED_ROLE_I, ot);
    pushOutcome(sc, mm, SCHED_ROLE_G, ot);
    updateDirRule(sc, idA, idM, ot);

    /* conditional feedback direction */
    DirOutcome of;
    memset(&of, 0, sizeof(of));
    int ranFeed = 0;
    if (!sc->timeUp && feedbackEligible(sc, M, A, ot.ok)){
        of = runDirection(sc, M, A, taskLineage);
        ranFeed = 1;
        pushOutcome(sc, mm, SCHED_ROLE_I, of);
        pushOutcome(sc, ma, SCHED_ROLE_G, of);
        updateDirRule(sc, idM, idA, of);
    }

    lineageFinish(sc->corpus);
    int increments = scanCorpusIncrements(sc);
    int kSess = ot.kappa + of.kappa;
    if (increments > 0)
        statsAddCandidateAdmitted(increments);
    if (ot.g + of.g > 0)
        statsAddNewEdgeCandidate(ot.g + of.g);

    sc->quantum = qTask + 1;
    sc->taskIndex++;

    if (mm){
        mm->recentTeacherCandidates += ot.cands;
        mm->recentTeacherWall += ot.wall;
        mm->taskUses++;
        mm->lastQuantum = sc->quantum;
        mm->everScheduled = 1;
        if (kSess > 0)
            mm->offspringCur++;
        rrMark(sc, famM, mm->id);
    }
    if (ma){
        ma->recentTeacherCandidates += of.cands;
        ma->recentTeacherWall += of.wall;
        ma->taskUses++;
        ma->lastQuantum = sc->quantum;
        ma->everScheduled = 1;
        if (kSess > 0)
            ma->offspringCur++;
        rrMark(sc, famA, ma->id);
    }
    bridgeParentTrial(sc, M, kSess > 0);
    bridgeParentTrial(sc, A, kSess > 0);

    coolPair(sc, idM, idA, qTask);
    coolFam(sc, famM, famA, qTask);
    coolFam(sc, famPair, famM, qTask);   /* new-lineage temporary isolation */
    coolFam(sc, famPair, famA, qTask);

    /* source statistics (PR) for the maintenance interval */
    sc->src[0].deltaEdges += ot.g + of.g;
    sc->src[0].execs += ot.cands + of.cands;
    sc->src[0].wall += schedWallSec() - t0;

    statsRecordTask(sc->taskIndex, qTask, schedulerPhaseName(sc->phase),
                    idM, idA,
                    ma ? schedulerSourceName(ma->owner == SEED_OWNER_BRIDGE ? SCHED_SOURCE_BRIDGE :
                                             (ma->owner == SEED_OWNER_GENERATOR ? SCHED_SOURCE_GENERATOR : SCHED_SOURCE_CORPUS)) : "UNKNOWN",
                    ranFeed, kSess > 0, ot.g, ot.kappa, ot.cands, ot.b, ot.wall,
                    of.g, of.kappa, of.cands, of.b, of.wall);

    printf("[sched] session q=%ld pair=<%lu,%lu> %s teach(g=%d k=%d c=%d b=%d %.2fs)%s"
           "(g=%d k=%d c=%d b=%d %.2fs)\n",
           qTask, idM, idA,
           kSess > 0 ? "PRODUCTIVE" : "UNPRODUCTIVE",
           ot.g, ot.kappa, ot.cands, ot.b, ot.wall,
           ranFeed ? " feedback" : " no-feedback",
           of.g, of.kappa, of.cands, of.b, of.wall);

    return kSess > 0 ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* maintenance: corpus reduction + dead reference pruning              */
/* ------------------------------------------------------------------ */

static int gBehaviorStructureEquivalent(seed *x, seed *y);
static int gActiveViewHas(Scheduler *sc, seed *s);
static void pruneIdFromCaches(Scheduler *sc, unsigned long id);

static int seedRemovable(Scheduler *sc, seed *s){
    SchedMeta *m = metaOf(sc, s);
    if (!m)
        return 0;
    if (s->owner != SEED_OWNER_CORPUS || !s->inCorpus)
        return 0;
    if (m->source == SCHED_SRC_INIT && !m->externalPriorityUsed)
        return 0;   /* unused external inheritance material */
    if (gActiveViewHas(sc, s))
        return 0;
    if (!s->coverage)
        return 0;
    for (size_t t = 0; t < s->coverage->table_size; t++){
        for (EdgeInfo *e = s->coverage->table[t]; e; e = e->next){
            if (map_coverage_get_hit_count(sc->corpus->globalEdges, e->edge_id) <= 1)
                return 0;   /* exclusive edge */
        }
    }
    return 1;
}

static double seedMinDist(Scheduler *sc, seed *s){
    double minD = 2.0;
    for (int i = 0; i < sc->corpus->size; i++){
        seed *t = sc->corpus->seeds[i];
        if (t == s)
            continue;
        double d = coverageJaccardDistance(s, t);
        if (d < minD)
            minD = d;
    }
    return minD;
}

/* Coverage-preserving generation-boundary reduction.  Removal uses behavior
 * isolation and rare-edge responsibility; grammar structure only detects an
 * exact behavior+structure duplicate and never predicts execution value. */
static void reduceCorpusSched(Scheduler *sc){
    int changed = 1;
    while (changed){
        changed = 0;
        seed *victim = NULL;
        int victimDup = 0;
        double victimDelta = 2.0, victimRho = 1e300;
        for (int i = 0; i < sc->corpus->size; i++){
            seed *s = sc->corpus->seeds[i];
            if (!seedRemovable(sc, s))
                continue;
            int duplicate = 0;
            for (int j = 0; j < sc->corpus->size; j++){
                if (j != i && gBehaviorStructureEquivalent(
                                s, sc->corpus->seeds[j])){
                    duplicate = 1;
                    break;
                }
            }
            double delta = seedMinDist(sc, s);
            double rho = rareResponsibility(sc, s);
            if (!victim || duplicate > victimDup ||
                (duplicate == victimDup && delta < victimDelta) ||
                (duplicate == victimDup && delta == victimDelta &&
                 rho < victimRho)){
                victim = s;
                victimDup = duplicate;
                victimDelta = delta;
                victimRho = rho;
            }
        }
        if (victim){
            SchedMeta *vm = metaOf(sc, victim);
            unsigned long id = victim->schedId;
            for (int i = 0; i < sc->corpus->size; i++){
                seed *other = sc->corpus->seeds[i];
                if (other == victim)
                    continue;
                SchedMeta *om = metaOf(sc, other);
                if (om)
                    om->coverageDistanceSum -=
                        coverageJaccardDistance(victim, other);
            }
            corpusRemoveKeep(sc->corpus, victim);
            if (vm) vm->s = NULL;
            pruneIdFromCaches(sc, id);
            freeSeed(victim);
            changed = 1;
        }
    }
    sc->registeredUpTo = sc->corpus->size;
}

static void pruneIdFromCaches(Scheduler *sc, unsigned long id){
    int w = 0;
    for (int i = 0; i < sc->pairCount; i++)
        if (sc->pairs[i].lo != id && sc->pairs[i].hi != id)
            sc->pairs[w++] = sc->pairs[i];
    sc->pairCount = w;
    w = 0;
    for (int i = 0; i < sc->gsdCount; i++)
        if (sc->gsd[i].lo != id && sc->gsd[i].hi != id)
            sc->gsd[w++] = sc->gsd[i];
    sc->gsdCount = w;
    w = 0;
    for (int i = 0; i < sc->pmcCount; i++)
        if (sc->pmc[i].lo != id && sc->pmc[i].hi != id)
            sc->pmc[w++] = sc->pmc[i];
    sc->pmcCount = w;
    /* directed history records touching the dead seed (design doc §17) */
    w = 0;
    for (int i = 0; i < sc->dirCount; i++)
        if (sc->dirs[i].iid != id && sc->dirs[i].gid != id)
            sc->dirs[w++] = sc->dirs[i];
    sc->dirCount = w;
}

static void doMaintenance(Scheduler *sc){
    int before = sc->corpus->size;
    seed **snapshot = NULL;
    if (before > 0){
        snapshot = (seed**)malloc(sizeof(seed*) * (size_t)before);
        if (snapshot)
            memcpy(snapshot, sc->corpus->seeds, sizeof(seed*) * (size_t)before);
    }
    statsPhaseBegin(STATS_PHASE_CORPUS_MAINT);
    reduceCorpusSched(sc);
    statsPhaseEnd(STATS_PHASE_CORPUS_MAINT);
    if (snapshot){
        for (int i = 0; i < before; i++){
            seed *s = snapshot[i];
            int alive = 0;
            for (int j = 0; j < sc->corpus->size; j++){
                if (sc->corpus->seeds[j] == s){
                    alive = 1;
                    break;
                }
            }
            if (alive)
                continue;
            killMeta(sc, s);
            unsigned long id = s->schedId;
            idRemoveValue(&sc->frontier, id);
            idRemoveValue(&sc->prevTeachers, id);
            idRemoveValue(&sc->prevApps, id);
            idRemoveValue(&sc->genRound, id);
            idRemoveValue(&sc->roundNew, id);
            pruneIdFromCaches(sc, id);
        }
        free(snapshot);
    }
    sc->registeredUpTo = sc->corpus->size;
    /* next maintenance interval: fresh source-observation window (§13.5) */
    memset(sc->src, 0, sizeof(sc->src));
    for (int i = 0; i < sc->metaCount; i++){
        SchedMeta *m = metaAt(sc, i);
        m->recentTeacherCandidates = 0;
        m->recentTeacherWall = 0.0;
    }
    printf("[sched] maintenance done (corpus=%d)\n", sc->corpus->size);
}

/* ------------------------------------------------------------------ */
/* round driver                                                        */
/* ------------------------------------------------------------------ */

static void saveRoundViews(Scheduler *sc){
    sc->prevTeachers.n = 0;
    for (int i = 0; i < sc->teacherCount; i++)
        if (sc->teachers[i])
            idPush(&sc->prevTeachers, sc->teachers[i]->schedId);
    sc->prevApps.n = 0;
    for (int i = 0; i < sc->appCount; i++)
        if (sc->apps[i])
            idPush(&sc->prevApps, sc->apps[i]->schedId);
}

static void removeFromView(seed **arr, int *n, seed *target){
    int idx = -1;
    for (int i = 0; i < *n; i++){
        if (arr[i] == target){
            idx = i;
            break;
        }
    }
    if (idx < 0)
        return;
    for (int i = idx; i < *n - 1; i++)
        arr[i] = arr[i + 1];
    (*n)--;
}

/* This round's guide-qualification candidate (design doc §10): pick one
 * never-guided, structurally distinct, not-clearly-ineffective apprentice
 * that may receive the round's single reverse-direction verification. */
static void pickQualShot(Scheduler *sc){
    sc->qualShotId = 0;
    int best = -1;
    double bestDist = -1.0;
    for (int i = 0; i < sc->appCount; i++){
        seed *a = sc->apps[i];
        SchedMeta *m = metaOf(sc, a);
        if (!m || m->winGCount > 0)
            continue;                       /* already guided before */
        RoleCap ci;
        if (roleTier(sc, m, SCHED_ROLE_I, &ci) == 3)
            continue;                       /* INEFFECTIVE as Initial */
        /* structural distance to the teacher group (min D_Φ, maximized) */
        double dist = 2.0;
        for (int t = 0; t < sc->teacherCount; t++){
            double d = unitJaccardDist(a, sc->teachers[t]);
            if (d < dist)
                dist = d;
        }
        if (best < 0 || dist > bestDist ||
            (dist == bestDist && m->id < sc->apps[best]->schedId)){
            best = i;
            bestDist = dist;
        }
    }
    if (best >= 0)
        sc->qualShotId = sc->apps[best]->schedId;
}

/* ------------------------------------------------------------------ */
/* source arbitration: PR vs Generator (design doc §13/§14)            */
/* ------------------------------------------------------------------ */

#define SRC_NONE 0
#define SRC_PR   1
#define SRC_GEN  2

/* Decide which search source receives the next quantum. Within one
 * maintenance interval both sources are guaranteed at least one
 * observation; afterwards the (Eff^time, Eff^exec) pair decides, with a
 * lower accumulated wall exposure winning ties, with source stagnation
 * selecting the next four-phase action. */
static int decideSource(Scheduler *sc, SchedEdge *best){
    int genFeasible = (MU_COOL > 0) || (best == NULL);
    if (best == NULL)
        return genFeasible ? SRC_GEN : SRC_NONE;
    if (sc->src[0].execs == 0)
        return SRC_PR;                       /* PR unobserved this interval */
    if (genFeasible && sc->src[1].execs == 0)
        return SRC_GEN;                      /* Generator's observation */
    if (!genFeasible)
        return SRC_PR;
    double prT = roleEffTime(sc->src[0].deltaEdges, sc->src[0].wall);
    double prE = roleEffExec(sc->src[0].deltaEdges, sc->src[0].execs);
    double gT = roleEffTime(sc->src[1].deltaEdges, sc->src[1].wall);
    double gE = roleEffExec(sc->src[1].deltaEdges, sc->src[1].execs);
    int genDom = (gT >= prT && gE >= prE && (gT > prT || gE > prE));
    int prDom = (prT >= gT && prE >= gE && (prT > gT || prE > gE));
    if (genDom)
        return SRC_GEN;
    if (prDom)
        return SRC_PR;
    if (sc->sourceStagnation[0] >= 2 &&
        sc->sourceStagnation[1] < sc->sourceStagnation[0])
        return SRC_GEN;
    return (sc->src[1].wall <= sc->src[0].wall) ? SRC_GEN : SRC_PR;
}

/* One Generator quantum under source arbitration: watermark accounting
 * for the source statistics, one bounded supplement call. Returns the
 * number of new global edges gained this quantum. */
static int genQuantum(Scheduler *sc, int useExempt){
    if (sc->timeCheck && sc->timeCheck())
        return 0;                            /* cooperative stop */
    uint32_t e0 = sc->corpus->globalEdges ? sc->corpus->globalEdges->unique_edges : 0;
    double t0 = schedWallSec();
    long attempts = 0;
    generatorSupplement(sc, 1, useExempt, &attempts);
    uint32_t e1 = sc->corpus->globalEdges ? sc->corpus->globalEdges->unique_edges : 0;
    sc->src[1].deltaEdges += (long)(e1 - e0);
    sc->src[1].execs += attempts;
    sc->src[1].wall += schedWallSec() - t0;
    if (e1 > e0)
        sc->sourceStagnation[1] = 0;
    else
        sc->sourceStagnation[1]++;
    sc->phase = SCHED_PHASE_DISCOVER;
    sc->quantum++;
    scanCorpusIncrements(sc);
    printf("[sched] generator quantum (attempts=%ld edges=+%u)\n",
           attempts, (unsigned)(e1 - e0));
    return (int)(e1 - e0);
}

/* ================================================================== */
/* Generation-based MAE (G-MAE)                                       */
/* ================================================================== */

static int gSeedArrayHas(seed **arr, int n, seed *s){
    for (int i = 0; i < n; i++)
        if (arr[i] == s)
            return 1;
    return 0;
}

static int gSeedArrayPush(seed ***arr, int *n, int *cap, seed *s){
    if (!s || gSeedArrayHas(*arr, *n, s))
        return s != NULL;
    if (*n >= *cap){
        int nc = *cap ? *cap * 2 : 16;
        seed **nv = (seed**)realloc(*arr, sizeof(seed*) * (size_t)nc);
        if (!nv)
            return 0;
        *arr = nv;
        *cap = nc;
    }
    (*arr)[(*n)++] = s;
    return 1;
}

static void gSeedArrayRemove(seed **arr, int *n, seed *s){
    for (int i = 0; i < *n; i++){
        if (arr[i] == s){
            arr[i] = arr[--(*n)];
            return;
        }
    }
}

static void gSetOwner(Scheduler *sc, seed *s, int owner){
    if (!s)
        return;
    s->owner = owner;
    SchedMeta *m = metaOf(sc, s);
    if (m)
        m->owner = owner;
}

static int gBehaviorStructureEquivalent(seed *x, seed *y){
    if (!x || !y || !coverageEqual(x->coverage, y->coverage))
        return 0;
    const char *sx = seedSignature(x);
    const char *sy = seedSignature(y);
    return sx && sy && strcmp(sx, sy) == 0;
}

static int gPairWasUsed(Scheduler *sc, seed *M, seed *A){
    for (int i = 0; i < sc->genPairCount; i++)
        if (sc->genPairs[i].mid == M->schedId &&
            sc->genPairs[i].aid == A->schedId)
            return 1;
    return 0;
}

static void gMarkPairUsed(Scheduler *sc, seed *M, seed *A){
    if (!M || !A || gPairWasUsed(sc, M, A))
        return;
    if (sc->genPairCount >= sc->genPairCap){
        int nc = sc->genPairCap ? sc->genPairCap * 2 : 32;
        GenPairRule *nv = (GenPairRule*)realloc(
                sc->genPairs, sizeof(GenPairRule) * (size_t)nc);
        if (!nv)
            return;
        sc->genPairs = nv;
        sc->genPairCap = nc;
    }
    sc->genPairs[sc->genPairCount].mid = M->schedId;
    sc->genPairs[sc->genPairCount].aid = A->schedId;
    sc->genPairCount++;
}

/* Move the one R_Q returned by PathSet into the current generation archive.
 * No trajectory intermediate is eligible.  Behavior+structure duplicates
 * are collapsed immediately, so at most P*K distinct candidates
 * can compete for the next teacher population. */
static seed *gArchiveReturn(Scheduler *sc, PRResult *r,
                            unsigned long taskLineage){
    if (!r || !r->tokens || r->sameAsInitial){
        if (r && r->tokens)
            freeParsedTokenNode(r->tokens);
        if (r && r->coverage)
            map_coverage_free(r->coverage);
        if (r){ r->tokens = NULL; r->coverage = NULL; }
        return NULL;
    }
    parsedTokenNode *tokens = r->tokens;
    MapCoverage *coverage = r->coverage;
    seed *rq = createSeed(tokens, coverage, r->nodeNums);
    r->tokens = NULL;
    r->coverage = NULL;
    if (!rq){
        freeParsedTokenNode(tokens);
        if (coverage) map_coverage_free(coverage);
        return NULL;
    }
    lineageAssign(rq, taskLineage);

    /* Safety: candidates normally enter Q during PR as soon as they expose a
     * live edge.  If the selected PathSet state still owns a new edge, admit
     * a content clone without consuming the evolutionary R_Q identity. */
    if (rq->coverage && corpusNewEdgeCount(sc->corpus, rq->coverage) > 0){
        seed *qc = cloneSeed(rq);
        if (qc){
            seed *adm = corpusAdmit(sc->corpus, qc->tokens, qc->coverage,
                                    qc->nodeNums);
            if (adm){
                qc->tokens = NULL;
                qc->coverage = NULL;
            }
            freeSeed(qc);
        }
    }

    for (int i = 0; i < sc->returnCount; i++){
        if (gBehaviorStructureEquivalent(rq, sc->returns[i])){
            freeSeed(rq);
            return sc->returns[i];
        }
    }
    SchedMeta *m = registerSeed(sc, rq, SEED_OWNER_EVOLUTION, SCHED_SRC_PR);
    if (!m || !gSeedArrayPush(&sc->returns, &sc->returnCount,
                              &sc->returnCap, rq)){
        if (m) m->s = NULL;
        freeSeed(rq);
        return NULL;
    }
    gSetOwner(sc, rq, SEED_OWNER_EVOLUTION);
    return rq;
}

/* Exactly one directed teaching operation: PR(A,M).  Search contribution
 * (all live new-edge candidates) is admitted by PR immediately; evolution
 * contribution is only the final R_Q archived above. */
static int gExecutePair(Scheduler *sc, seed *M, seed *A){
    if (!M || !A)
        return 0;
    unsigned long idM = M->schedId, idA = A->schedId;
    unsigned long taskLineage = lineageBeginFamily(pairKeyHash(idM, idA));
    uint32_t e0 = sc->corpus->globalEdges
        ? sc->corpus->globalEdges->unique_edges : 0;
    int c0 = sc->corpus->size;
    double t0 = schedWallSec();

    PRResult r = pathRelinking(A, M, sc->corpus, sc->timeCheck);
    int candidates = r.candidates;
    int timeLimited = r.timeLimited;
    seed *rq = gArchiveReturn(sc, &r, taskLineage);
    lineageFinish(sc->corpus);
    int increments = scanCorpusIncrements(sc);
    if (increments > 0)
        statsAddCandidateAdmitted(increments);

    uint32_t e1 = sc->corpus->globalEdges
        ? sc->corpus->globalEdges->unique_edges : 0;
    int edges = (int)(e1 - e0);
    int admissions = sc->corpus->size - c0;
    double wall = schedWallSec() - t0;

    sc->quantum++;             /* the tabu clock: one completed Pair PR */
    sc->taskIndex++;
    gMarkPairUsed(sc, M, A);
    SchedMeta *mm = metaOf(sc, M);
    SchedMeta *ma = metaOf(sc, A);
    if (mm){
        mm->taskUses++;
        mm->lastQuantum = sc->quantum;
        mm->everScheduled = 1;
    }
    if (ma){
        ma->taskUses++;
        ma->lastQuantum = sc->quantum;
        ma->everScheduled = 1;
        ma->externalPriorityUsed = 1;
        ma->apprenticeReadyAt = sc->quantum + MU;
    }
    if (edges > 0)
        statsAddNewEdgeCandidate(edges);

    statsRecordTask(sc->taskIndex, sc->quantum - 1, "G-MAE",
                    idM, idA, ma && ma->source == SCHED_SRC_INIT ? "EXTERNAL" :
                    (ma && ma->owner == SEED_OWNER_BRIDGE ? "BRIDGE" :
                     (ma && ma->source == SCHED_SRC_GEN ? "GENERATOR" : "CORPUS")),
                    0, rq != NULL, edges, admissions, candidates,
                    rq ? 1 : 0, wall, 0, 0, 0, 0, 0.0);

    printf("[g-mae] pair q=%ld g=%d.%d <M=%lu,A=%lu> "
           "RQ=%s edges=+%d corpus=+%d candidates=%d wall=%.2fs%s\n",
           sc->quantum - 1, sc->generation, sc->roundInGeneration,
           idM, idA, rq ? "yes" : "no", edges, admissions,
           candidates, wall, timeLimited ? " time-limited" : "");
    return rq != NULL;
}

typedef struct {
    int m, a;
    int tier;              /* 0 Hybrid, 1 Teach, 2 syntax-only exploration */
    int front;
    int externalFresh;
    int pairFresh;
    double bM, bA;
    double rhoM, deltaM, deltaA;
    double negCost;
    unsigned long mid, aid;
} GEdge;

typedef struct {
    int m, a;
} GPairChoice;

static int gBuildEdges(Scheduler *sc, seed **masters, int nM,
                       seed **apps, int nA, int allowExplore, int avoidUsed,
                       GEdge **out){
    int cap = 64, n = 0;
    GEdge *edges = (GEdge*)malloc(sizeof(GEdge) * (size_t)cap);
    if (!edges){
        *out = NULL;
        return 0;
    }
    for (int mi = 0; mi < nM; mi++){
        seed *M = masters[mi];
        if (!M)
            continue;
        for (int ai = 0; ai < nA; ai++){
            seed *A = apps[ai];
            if (!A || A == M)
                continue;
            if (avoidUsed && gPairWasUsed(sc, M, A))
                continue;
            PairMetrics pm;
            memset(&pm, 0, sizeof(pm));
            if (!pairAdmissible(sc, M, A, &pm))
                continue;                   /* directional Link(A <- M) */
            int tier = pm.bM > 0.0 ? (pm.bA > 0.0 ? 0 : 1) : 2;
            if (tier == 2 && !allowExplore)
                continue;
            if (n >= cap){
                cap *= 2;
                GEdge *ne = (GEdge*)realloc(edges,
                        sizeof(GEdge) * (size_t)cap);
                if (!ne){
                    free(edges);
                    *out = NULL;
                    return 0;
                }
                edges = ne;
            }
            SchedMeta *am = metaOf(sc, A);
            GEdge *e = &edges[n++];
            memset(e, 0, sizeof(*e));
            e->m = mi;
            e->a = ai;
            e->tier = tier;
            e->externalFresh = am && am->source == SCHED_SRC_INIT &&
                               !am->externalPriorityUsed;
            e->pairFresh = !gPairWasUsed(sc, M, A);
            e->bM = pm.bM;
            e->bA = pm.bA;
            e->rhoM = rareResponsibility(sc, M);
            e->deltaM = behaviorOutlier(sc, M);
            e->deltaA = behaviorOutlier(sc, A);
            int d0 = gsdBetween(sc, A, M);
            e->negCost = d0 >= SCHED_GSD_INF ? -1e30 :
                         -(1.0 - BETA) * (double)d0;
            e->mid = M->schedId;
            e->aid = A->schedId;
        }
    }

    /* Pareto rank is assigned within each semantic tier; a syntax-only edge
     * can never outrank a behavior-bearing edge merely by being cheap. */
    for (int tier = 0; tier <= 2; tier++){
        int count = 0;
        for (int i = 0; i < n; i++)
            if (edges[i].tier == tier)
                count++;
        if (!count)
            continue;
        DomItem *items = (DomItem*)calloc((size_t)count, sizeof(DomItem));
        if (!items)
            continue;
        int k = 0;
        for (int i = 0; i < n; i++){
            if (edges[i].tier != tier)
                continue;
            items[k].idx = i;
            items[k].v[0] = edges[i].bM;
            items[k].v[1] = edges[i].bA;
            items[k].v[2] = edges[i].rhoM;
            items[k].v[3] = edges[i].deltaM;
            items[k].v[4] = edges[i].deltaA;
            items[k].v[5] = edges[i].negCost;
            k++;
        }
        assignFronts(items, count, 6);
        for (int i = 0; i < count; i++)
            edges[items[i].idx].front = items[i].front;
        free(items);
    }
    *out = edges;
    return n;
}

static int gKuhnMasked(int u, const char *adj, int nA,
                       const char *dropM, const char *dropA,
                       char *seen, int *matchA){
    for (int a = 0; a < nA; a++){
        if (dropA[a] || seen[a] || !adj[u * nA + a])
            continue;
        seen[a] = 1;
        if (matchA[a] < 0 ||
            gKuhnMasked(matchA[a], adj, nA, dropM, dropA, seen, matchA)){
            matchA[a] = u;
            return 1;
        }
    }
    return 0;
}

static int gMaxMatchMasked(const char *adj, int nM, int nA,
                           const char *dropM, const char *dropA){
    if (!adj || nM <= 0 || nA <= 0)
        return 0;
    int *matchA = (int*)malloc(sizeof(int) * (size_t)nA);
    char *seen = (char*)malloc((size_t)nA);
    if (!matchA || !seen){
        free(matchA); free(seen);
        return 0;
    }
    for (int i = 0; i < nA; i++) matchA[i] = -1;
    int result = 0;
    for (int m = 0; m < nM; m++){
        if (dropM[m])
            continue;
        memset(seen, 0, (size_t)nA);
        if (gKuhnMasked(m, adj, nA, dropM, dropA, seen, matchA))
            result++;
    }
    free(matchA); free(seen);
    return result;
}

static double gEdgeDiversity(seed **masters, seed **apps, const GEdge *e,
                             const GPairChoice *chosen, int nChosen){
    if (nChosen == 0)
        return 1.0;
    double best = 2.0;
    for (int i = 0; i < nChosen; i++){
        double d;
        d = coverageJaccardDistance(masters[e->m], masters[chosen[i].m]);
        if (d < best) best = d;
        d = coverageJaccardDistance(apps[e->a], apps[chosen[i].a]);
        if (d < best) best = d;
    }
    return best;
}

static int gEdgeBetter(seed **masters, seed **apps,
                       const GEdge *x, const GEdge *y,
                       const GPairChoice *chosen, int nChosen){
    if (!y)
        return 1;
    /* After maximum cardinality, unused external apprentices are the first
     * inheritance source, followed by behavior-bearing tier and Pareto rank. */
    if (x->externalFresh != y->externalFresh)
        return x->externalFresh > y->externalFresh;
    if (x->tier != y->tier)
        return x->tier < y->tier;
    if (x->front != y->front)
        return x->front < y->front;
    if (x->pairFresh != y->pairFresh)
        return x->pairFresh > y->pairFresh;
    double dx = gEdgeDiversity(masters, apps, x, chosen, nChosen);
    double dy = gEdgeDiversity(masters, apps, y, chosen, nChosen);
    if (dx != dy)
        return dx > dy;
    if (x->bM != y->bM) return x->bM > y->bM;
    if (x->bA != y->bA) return x->bA > y->bA;
    if (x->rhoM != y->rhoM) return x->rhoM > y->rhoM;
    if (x->deltaM != y->deltaM) return x->deltaM > y->deltaM;
    if (x->deltaA != y->deltaA) return x->deltaA > y->deltaA;
    if (x->negCost != y->negCost) return x->negCost > y->negCost;
    if (x->mid != y->mid) return x->mid < y->mid;
    return x->aid < y->aid;
}

/* Lexicographically choose high-value edges without reducing maximum
 * cardinality.  At each position, an edge is accepted only if the remaining
 * graph can still complete the original maximum matching. */
static int gSelectMatching(Scheduler *sc, seed **masters, int nM,
                           seed **apps, int nA, int allowExplore,
                           int avoidUsed, int limit,
                           GPairChoice *chosen){
    GEdge *edges = NULL;
    int nE = gBuildEdges(sc, masters, nM, apps, nA,
                         allowExplore, avoidUsed, &edges);
    if (nE <= 0){
        free(edges);
        return 0;
    }
    char *adj = (char*)calloc((size_t)nM * (size_t)nA, 1);
    char *dropM = (char*)calloc((size_t)nM, 1);
    char *dropA = (char*)calloc((size_t)nA, 1);
    if (!adj || !dropM || !dropA){
        free(adj); free(dropM); free(dropA); free(edges);
        return 0;
    }
    for (int i = 0; i < nE; i++)
        adj[edges[i].m * nA + edges[i].a] = 1;
    int target = gMaxMatchMasked(adj, nM, nA, dropM, dropA);
    if (target > limit) target = limit;
    int nChosen = 0;
    while (nChosen < target){
        int best = -1;
        for (int i = 0; i < nE; i++){
            GEdge *e = &edges[i];
            if (dropM[e->m] || dropA[e->a])
                continue;
            dropM[e->m] = 1;
            dropA[e->a] = 1;
            int rest = gMaxMatchMasked(adj, nM, nA, dropM, dropA);
            dropM[e->m] = 0;
            dropA[e->a] = 0;
            if (rest < target - nChosen - 1)
                continue;
            if (best < 0 || gEdgeBetter(masters, apps, e, &edges[best],
                                         chosen, nChosen))
                best = i;
        }
        if (best < 0)
            break;
        chosen[nChosen].m = edges[best].m;
        chosen[nChosen].a = edges[best].a;
        dropM[edges[best].m] = 1;
        dropA[edges[best].a] = 1;
        nChosen++;
    }
    free(adj); free(dropM); free(dropA); free(edges);
    return nChosen;
}

static int gActiveViewHas(Scheduler *sc, seed *s){
    return gSeedArrayHas(sc->teachers, sc->teacherCount, s) ||
           gSeedArrayHas(sc->apps, sc->appCount, s);
}

static double gSyntaxNoveltyInBridge(Scheduler *sc, seed *s){
    double min = 2.0;
    int seen = 0;
    for (int i = 0; i < sc->bridgeCount; i++){
        seed *b = sc->bridge[i];
        if (b == s)
            continue;
        double d = unitJaccardDist(s, b);
        if (d < min) min = d;
        seen = 1;
    }
    return seen ? min : 1.0;
}

/* Store only final, non-selected R_Q seeds.  Pareto pruning is behavior-first
 * (rare responsibility, coverage outlier); syntax breaks ties to avoid
 * retaining multiple equivalent exchange contexts. */
static int gBridgeStore(Scheduler *sc, seed *s){
    if (!s)
        return 0;
    for (int i = 0; i < sc->corpus->size; i++){
        if (gBehaviorStructureEquivalent(s, sc->corpus->seeds[i])){
            killMeta(sc, s);
            freeSeed(s);
            return 0;
        }
    }
    for (int i = 0; i < sc->bridgeCount; i++){
        if (gBehaviorStructureEquivalent(s, sc->bridge[i])){
            killMeta(sc, s);
            freeSeed(s);
            return 0;
        }
    }
    if (sc->bridgeCount < K_POP){
        sc->bridge[sc->bridgeCount++] = s;
        gSetOwner(sc, s, SEED_OWNER_BRIDGE);
        return 1;
    }

    int n = sc->bridgeCount + 1;
    seed **all = (seed**)malloc(sizeof(seed*) * (size_t)n);
    DomItem *items = (DomItem*)calloc((size_t)n, sizeof(DomItem));
    if (!all || !items){
        free(all); free(items);
        killMeta(sc, s); freeSeed(s);
        return 0;
    }
    for (int i = 0; i < sc->bridgeCount; i++) all[i] = sc->bridge[i];
    all[n - 1] = s;
    for (int i = 0; i < n; i++){
        items[i].idx = i;
        items[i].v[0] = rareResponsibility(sc, all[i]);
        items[i].v[1] = behaviorOutlier(sc, all[i]);
    }
    assignFronts(items, n, 2);
    int victim = -1, worstFront = -1;
    double worstSyntax = 2.0;
    for (int i = 0; i < n; i++){
        seed *cand = all[i];
        if (gActiveViewHas(sc, cand))
            continue;
        int front = items[i].front;
        double syn = (i == n - 1) ? gSyntaxNoveltyInBridge(sc, cand) :
                                    gSyntaxNoveltyInBridge(sc, cand);
        if (victim < 0 || front > worstFront ||
            (front == worstFront && syn < worstSyntax) ||
            (front == worstFront && syn == worstSyntax &&
             cand->schedId > all[victim]->schedId)){
            victim = i;
            worstFront = front;
            worstSyntax = syn;
        }
    }
    if (victim < 0)
        victim = n - 1;
    if (victim == n - 1){
        killMeta(sc, s);
        freeSeed(s);
        free(all); free(items);
        return 0;
    }
    seed *old = sc->bridge[victim];
    sc->bridge[victim] = s;
    gSetOwner(sc, s, SEED_OWNER_BRIDGE);
    killMeta(sc, old);
    freeSeed(old);
    free(all); free(items);
    return 1;
}

static void gCandidatePush(seed ***arr, int *n, int *cap, seed *s){
    (void)gSeedArrayPush(arr, n, cap, s);
}

static void gCollectApprenticeCandidates(Scheduler *sc,
                                         seed ***out, int *n, int *cap){
    *out = NULL; *n = 0; *cap = 0;
    /* Fresh external inputs have a one-use priority bypass.  Every other
     * persistent corpus seed must first complete its pair-count tabu. */
    for (int i = 0; i < sc->corpus->size; i++){
        seed *s = sc->corpus->seeds[i];
        SchedMeta *m = metaOf(sc, s);
        if (!m)
            continue;
        int freshExternal = m->source == SCHED_SRC_INIT &&
                            !m->externalPriorityUsed;
        if (freshExternal || sc->quantum >= m->apprenticeReadyAt)
            gCandidatePush(out, n, cap, s);
    }
    for (int i = 0; i < sc->bridgeCount; i++){
        seed *s = sc->bridge[i];
        SchedMeta *m = metaOf(sc, s);
        if (!m || sc->quantum >= m->apprenticeReadyAt)
            gCandidatePush(out, n, cap, s);
    }
    /* A former teacher may descend to the student side after its active
     * generation.  Generator-only students are intentionally not recycled. */
    for (int i = 0; i < sc->activeOwnedCount; i++){
        seed *s = sc->activeOwned[i];
        SchedMeta *m = metaOf(sc, s);
        if (s->owner == SEED_OWNER_EVOLUTION &&
            (!m || sc->quantum >= m->apprenticeReadyAt))
            gCandidatePush(out, n, cap, s);
    }
}

static int gMatchingSize(Scheduler *sc, seed **masters, int nM,
                         seed **apps, int nA, int allowExplore){
    int lim = nM < nA ? nM : nA;
    GPairChoice *tmp = (GPairChoice*)malloc(
            sizeof(GPairChoice) * (size_t)(lim > 0 ? lim : 1));
    if (!tmp)
        return 0;
    int n = gSelectMatching(sc, masters, nM, apps, nA,
                            allowExplore, 0, lim, tmp);
    free(tmp);
    return n;
}

/* Generator is not a candidate pool.  It is invoked only to align an
 * apprentice to currently unmatched masters; a generated seed survives the
 * construction phase iff it strictly increases maximum matching size. */
static void gGeneratorAlign(Scheduler *sc, seed **masters, int nM,
                            seed ***apps, int *nA, int *capA,
                            seed ***generated, int *nGen, int *capGen){
    int base = gMatchingSize(sc, masters, nM, *apps, *nA, 0);
    int target = nM < K_POP ? nM : K_POP;
    int attempts = 0;
    int attemptLimit = (K_POP > 0 ? K_POP : 1) * 32;
    while (base < target && attempts++ < attemptLimit && !sc->timeUp){
        if (sc->timeCheck && sc->timeCheck())
            break;
        seed *s = generateOneSeed();
        if (!s)
            continue;
        seed *candidate = s;
        int owned = 1;
        if (s->coverage && corpusNewEdgeCount(sc->corpus, s->coverage) > 0){
            seed *adm = corpusAdmit(sc->corpus, s->tokens, s->coverage,
                                    s->nodeNums);
            if (adm){
                s->tokens = NULL; s->coverage = NULL;
                freeSeed(s);
                candidate = adm;
                owned = 0;
                scanCorpusIncrements(sc);
                SchedMeta *m = metaOf(sc, adm);
                if (m){
                    m->source = SCHED_SRC_GEN;
                    /* Reserved for this construction despite future tabu. */
                    m->apprenticeReadyAt = sc->quantum + MU;
                }
            }
        }
        if (owned){
            SchedMeta *m = registerSeed(sc, candidate,
                                        SEED_OWNER_GENERATOR, SCHED_SRC_GEN);
            if (!m){ freeSeed(candidate); continue; }
        }
        gCandidatePush(apps, nA, capA, candidate);
        int with = gMatchingSize(sc, masters, nM, *apps, *nA, 0);
        if (with > base){
            base = with;
            if (owned)
                gCandidatePush(generated, nGen, capGen, candidate);
            printf("[g-mae] Generator aligned A=%lu (matching=%d/%d)\n",
                   candidate->schedId, base, target);
        } else {
            gSeedArrayRemove(*apps, nA, candidate);
            if (owned){
                killMeta(sc, candidate);
                freeSeed(candidate);
            }
        }
    }
}

static int gBootstrapMasterBetter(Scheduler *sc, seed *x, seed *y,
                                  seed **selected, int nSelected){
    if (!y) return 1;
    double rx = rareResponsibility(sc, x), ry = rareResponsibility(sc, y);
    double dx = behaviorOutlier(sc, x), dy = behaviorOutlier(sc, y);
    if (rx != ry) return rx > ry;
    if (dx != dy) return dx > dy;
    double sx = 1.0, sy = 1.0;
    for (int i = 0; i < nSelected; i++){
        double d = coverageJaccardDistance(x, selected[i]);
        if (d < sx) sx = d;
        d = coverageJaccardDistance(y, selected[i]);
        if (d < sy) sy = d;
    }
    if (sx != sy) return sx > sy;
    return x->schedId < y->schedId;
}

/* Generation zero is the only exception to "M comes from R_Q": split the
 * external bank into disjoint bootstrap roles, then let Generator align the
 * missing apprentice side. */
static int gBootstrapGroups(Scheduler *sc){
    seed **external = NULL;
    int nExt = 0, capExt = 0;
    for (int i = 0; i < sc->corpus->size; i++){
        SchedMeta *m = metaOf(sc, sc->corpus->seeds[i]);
        if (m && m->source == SCHED_SRC_INIT)
            gCandidatePush(&external, &nExt, &capExt, m->s);
    }
    if (nExt <= 0){
        free(external);
        return 0;
    }
    int wantM = (nExt + 1) / 2;
    if (wantM > K_POP) wantM = K_POP;
    if (wantM < 1) wantM = 1;
    seed **masters = (seed**)calloc((size_t)wantM, sizeof(seed*));
    char *picked = (char*)calloc((size_t)nExt, 1);
    if (!masters || !picked){
        free(external); free(masters); free(picked);
        return 0;
    }
    int nM = 0;
    while (nM < wantM){
        int best = -1;
        for (int i = 0; i < nExt; i++)
            if (!picked[i] &&
                (best < 0 || gBootstrapMasterBetter(sc, external[i],
                                                     external[best], masters, nM)))
                best = i;
        if (best < 0) break;
        picked[best] = 1;
        masters[nM++] = external[best];
    }
    seed **apps = NULL, **generated = NULL;
    int nA = 0, capA = 0, nGen = 0, capGen = 0;
    for (int i = 0; i < nExt; i++)
        if (!picked[i])
            gCandidatePush(&apps, &nA, &capA, external[i]);

    gGeneratorAlign(sc, masters, nM, &apps, &nA, &capA,
                    &generated, &nGen, &capGen);
    int lim = nM < K_POP ? nM : K_POP;
    GPairChoice *choice = (GPairChoice*)malloc(
            sizeof(GPairChoice) * (size_t)(lim > 0 ? lim : 1));
    int nChoice = choice ? gSelectMatching(sc, masters, nM, apps, nA,
                                           0, 0, lim, choice) : 0;
    if (nChoice < lim && choice)
        nChoice = gSelectMatching(sc, masters, nM, apps, nA,
                                  1, 0, lim, choice);

    sc->teacherCount = sc->appCount = 0;
    for (int i = 0; i < nChoice; i++){
        sc->teachers[sc->teacherCount++] = masters[choice[i].m];
        sc->apps[sc->appCount++] = apps[choice[i].a];
    }
    for (int i = 0; i < nGen; i++){
        seed *s = generated[i];
        if (gSeedArrayHas(sc->apps, sc->appCount, s)){
            gSeedArrayPush(&sc->activeOwned, &sc->activeOwnedCount,
                           &sc->activeOwnedCap, s);
        } else {
            killMeta(sc, s);
            freeSeed(s);
        }
    }
    free(external); free(masters); free(picked); free(apps);
    free(generated); free(choice);
    sc->groupsReady = sc->teacherCount > 0 && sc->appCount > 0;
    sc->roundInGeneration = 0;
    sc->genPairCount = 0;
    printf("[g-mae] bootstrap |M_0|=%d |A_0|=%d external=%d\n",
           sc->teacherCount, sc->appCount, nExt);
    return sc->groupsReady;
}

static void gSettleOwnedAfterSelection(Scheduler *sc,
                                       seed **oldActive, int nOldActive,
                                       seed **oldReturns, int nOldReturns,
                                       seed **generated, int nGenerated){
    seed **next = NULL;
    int nNext = 0, capNext = 0;
    for (int pass = 0; pass < 3; pass++){
        seed **arr = pass == 0 ? oldActive : (pass == 1 ? oldReturns : generated);
        int n = pass == 0 ? nOldActive : (pass == 1 ? nOldReturns : nGenerated);
        for (int i = 0; i < n; i++){
            seed *s = arr[i];
            if (!s)
                continue;
            if (gActiveViewHas(sc, s)){
                if (s->owner != SEED_OWNER_BRIDGE && !s->inCorpus){
                    if (pass == 1 || s->owner == SEED_OWNER_EVOLUTION)
                        gSetOwner(sc, s, SEED_OWNER_EVOLUTION);
                    gSeedArrayPush(&next, &nNext, &capNext, s);
                }
                continue;
            }
            if (pass == 1 || s->owner == SEED_OWNER_EVOLUTION){
                gBridgeStore(sc, s);       /* unselected final R_Q only */
            } else if (!s->inCorpus && s->owner != SEED_OWNER_BRIDGE){
                killMeta(sc, s);
                freeSeed(s);
            }
        }
    }
    free(sc->activeOwned);
    sc->activeOwned = next;
    sc->activeOwnedCount = nNext;
    sc->activeOwnedCap = capNext;
    sc->returnCount = 0;
}

/* Build M_{g+1}, A_{g+1} jointly from R_g and the relaxed apprentice pool.
 * Generator is queried only when the core Hybrid/Teach graph cannot reach K;
 * syntax-only exploration is the final fallback. */
static int gRebuildGroups(Scheduler *sc){
    seed **masters = sc->returns;
    int nM = sc->returnCount;
    seed **recoveryMasters = NULL;
    seed **oldActive = sc->activeOwned;
    int nOldActive = sc->activeOwnedCount;
    seed **oldReturns = NULL;
    int nOldReturns = nM;
    if (nM > 0){
        oldReturns = (seed**)malloc(sizeof(seed*) * (size_t)nM);
        if (!oldReturns)
            return 0;
        memcpy(oldReturns, masters, sizeof(seed*) * (size_t)nM);
    }

    seed **apps = NULL, **generated = NULL;
    int nA = 0, capA = 0, nGenerated = 0, capGenerated = 0;
    gCollectApprenticeCandidates(sc, &apps, &nA, &capA);

    if (nM <= 0){
        /* No R_Q means no legitimate promotion.  Keep the old teachers only
         * as recovery guides and do not advance the generation counter. */
        nM = sc->teacherCount;
        recoveryMasters = (seed**)malloc(
                sizeof(seed*) * (size_t)(nM > 0 ? nM : 1));
        if (!recoveryMasters){
            free(oldReturns); free(apps);
            return 0;
        }
        memcpy(recoveryMasters, sc->teachers,
               sizeof(seed*) * (size_t)nM);
        masters = recoveryMasters;
        sc->recoveryMode = 1;
    }
    gGeneratorAlign(sc, masters, nM, &apps, &nA, &capA,
                    &generated, &nGenerated, &capGenerated);
    int lim = nM < K_POP ? nM : K_POP;
    GPairChoice *choice = (GPairChoice*)malloc(
            sizeof(GPairChoice) * (size_t)(lim > 0 ? lim : 1));
    int nChoice = choice ? gSelectMatching(sc, masters, nM, apps, nA,
                                           0, 0, lim, choice) : 0;
    if (nChoice < lim && choice)
        nChoice = gSelectMatching(sc, masters, nM, apps, nA,
                                  1, 0, lim, choice);

    if (nChoice <= 0){
        printf("[g-mae] generation switch deferred: no feasible Link; "
               "retaining current groups for recovery\n");
        for (int i = 0; i < nGenerated; i++){
            killMeta(sc, generated[i]);
            freeSeed(generated[i]);
        }
        free(apps); free(generated); free(choice); free(oldReturns);
        free(recoveryMasters);
        sc->recoveryMode = 1;
        sc->roundInGeneration = 0;
        sc->genPairCount = 0;
        sc->groupsReady = sc->teacherCount > 0 && sc->appCount > 0;
        return sc->groupsReady;
    }

    sc->teacherCount = sc->appCount = 0;
    for (int i = 0; i < nChoice; i++){
        sc->teachers[sc->teacherCount++] = masters[choice[i].m];
        sc->apps[sc->appCount++] = apps[choice[i].a];
    }
    gSettleOwnedAfterSelection(sc, oldActive, nOldActive,
                               oldReturns, nOldReturns,
                               generated, nGenerated);
    free(oldReturns); free(apps); free(generated); free(choice);
    free(recoveryMasters);

    if (nOldReturns > 0){
        sc->generation++;
        sc->recoveryMode = 0;
    } else {
        sc->recoveryMode = 1;
    }
    sc->roundInGeneration = 0;
    sc->genPairCount = 0;
    sc->groupsReady = 1;
    printf("[g-mae] groups ready g=%d recovery=%d |M|=%d |A|=%d "
           "Q=%d B=%d\n", sc->generation, sc->recoveryMode,
           sc->teacherCount, sc->appCount,
           sc->corpus->size, sc->bridgeCount);
    return 1;
}

static int gRunPopulationPairRound(Scheduler *sc){
    int lim = sc->teacherCount < sc->appCount
        ? sc->teacherCount : sc->appCount;
    if (lim <= 0)
        return 0;
    GPairChoice *choice = (GPairChoice*)malloc(
            sizeof(GPairChoice) * (size_t)lim);
    if (!choice)
        return 0;
    /* First avoid exact pairs already used in this generation; retain it only
     * when doing so cannot complete the population-wide round. */
    int n = gSelectMatching(sc, sc->teachers, sc->teacherCount,
                            sc->apps, sc->appCount, 1, 1, lim, choice);
    if (n < lim)
        n = gSelectMatching(sc, sc->teachers, sc->teacherCount,
                            sc->apps, sc->appCount, 1, 0, lim, choice);
    int completed = 0;
    for (int i = 0; i < n; i++){
        if (sc->timeCheck && sc->timeCheck())
            break;
        gExecutePair(sc, sc->teachers[choice[i].m], sc->apps[choice[i].a]);
        completed++;
    }
    free(choice);
    if (completed == lim){
        sc->roundInGeneration++;
        sc->rounds++;
    }
    return completed;
}

/* Retained temporarily as an internal reference for experiment-log
 * compatibility.  The public driver below is the G-MAE lifecycle. */
static int schedRunLegacyRound(Scheduler *sc){
    sc->rounds++;
    sc->pmVer++;   /* new round: refresh cached bR weights on first use */
    int quanta = 0;
    maybeResetRotation(sc);
    sc->qualShotUsed = 0;
    sc->qualShotId = 0;

    /* Translate source-aware phases to the existing group rebuilding policy. */
    GroupMode mode = GROUP_MODE_FULL;
    if (sc->tempCount > 0)
        sc->phase = SCHED_PHASE_ASSIMILATE;
    else if (sc->sourceStagnation[0] >= 2 && sc->bridgeCount > 0)
        sc->phase = SCHED_PHASE_VERIFY;
    else if (sc->sourceStagnation[0] >= 2)
        sc->phase = SCHED_PHASE_DISCOVER;
    else
        sc->phase = SCHED_PHASE_TRANSFER;
    if (sc->phase == SCHED_PHASE_ASSIMILATE)
        mode = GROUP_MODE_KEEP_TEACHERS;
    else if (sc->phase == SCHED_PHASE_VERIFY)
        mode = GROUP_MODE_REBUILD_EXCL;

    /* Low-conversion Bridge states expire only in their bounded VERIFY phase. */
    if (sc->phase == SCHED_PHASE_VERIFY){
        for (int i = 0; i < sc->bridgeCount; ){
            SchedMeta *m = metaOf(sc, sc->bridge[i]);
            if (m && m->bridgeTrials >= 3 && m->bridgeConverts == 0){
                printf("[sched] bridge evict id=%lu (VERIFY expired)\n", m->id);
                evictBridge(sc, i);
            } else {
                i++;
            }
        }
    }

    printf("=== Round %d start [%s] (pr_z=%d gen_z=%d, q=%ld, corpus=%d, bridge=%d) ===\n",
           sc->rounds, schedulerPhaseName(sc->phase),
           sc->sourceStagnation[0], sc->sourceStagnation[1], sc->quantum,
           sc->corpus->size, sc->bridgeCount);

    statsPhaseBegin(STATS_PHASE_PARTNER_SELECT);
    statsAddPartnerSelectCall(1);
    selectTeachers(sc, mode);
    saveRoundViews(sc);
    selectApprentices(sc, sc->sourceStagnation[0] >= 1);
    saveRoundViews(sc);
    pickQualShot(sc);
    statsPhaseEnd(STATS_PHASE_PARTNER_SELECT);

    /* matching with a one-time tau_L exemption trial */
    int useExempt = 0;
    SchedEdge *edges = NULL;
    int nEdges = buildEdges(sc, &edges, 0);
    char *adj = edgesToAdj(sc, edges, nEdges);
    int match = maxMatchSkip(adj, sc->teacherCount, sc->appCount, -1, -1);
    free(adj);
    int desired = K_POP < sc->teacherCount ? K_POP : sc->teacherCount;

    if (sc->teacherCount > 0 && match < desired){
        SchedEdge *e2 = NULL;
        int n2 = buildEdges(sc, &e2, 1);
        char *adj2 = edgesToAdj(sc, e2, n2);
        int m2 = maxMatchSkip(adj2, sc->teacherCount, sc->appCount, -1, -1);
        free(adj2);
        if (m2 > match){
            free(edges);
            edges = e2;
            nEdges = n2;
            match = m2;
            useExempt = 1;
            printf("[sched] lineage-cooldown exemption applied (match %d)\n", match);
        } else {
            free(e2);
        }
    }
    free(edges);
    edges = NULL;
    (void)desired;

    /* construction-phase opportunity (design doc §14 case 1): when no
     * executable teach edge exists at all, one bounded supplement fills
     * the round view — kept temps join sc->apps via pushTemp, so the
     * slot loop starts from a matchable graph instead of GEN-only. */
    {
        nEdges = buildEdges(sc, &edges, useExempt);
        int match0 = 0;
        if (nEdges > 0){
            char *adj0 = edgesToAdj(sc, edges, nEdges);
            match0 = maxMatchSkip(adj0, sc->teacherCount, sc->appCount, -1, -1);
            free(adj0);
        }
        free(edges);
        edges = NULL;
        if (match0 == 0 && MU_COOL > 0 && sc->teacherCount > 0){
            uint32_t e0 = sc->corpus->globalEdges
                ? sc->corpus->globalEdges->unique_edges : 0;
            double t0 = schedWallSec();
            long attempts = 0;
            int want = desired > 0 ? desired : 1;
            generatorSupplement(sc, want, useExempt, &attempts);
            uint32_t e1 = sc->corpus->globalEdges
                ? sc->corpus->globalEdges->unique_edges : 0;
            sc->src[1].deltaEdges += (long)(e1 - e0);
            sc->src[1].execs += attempts;
            sc->src[1].wall += schedWallSec() - t0;
            scanCorpusIncrements(sc);
        }
    }

    /* slot loop: source arbitration decides PR session vs Generator */
    int genEmptyStreak = 0;
    int genDry = 0;
    while (!sc->timeUp){
        if (sc->timeCheck && sc->timeCheck())
            break;   /* cooperative wall-clock stop covers GEN-only streaks */
        nEdges = buildEdges(sc, &edges, useExempt);
        int pick = -1;
        if (nEdges > 0)
            pick = pickBestEdge(sc, edges, nEdges);
        SchedEdge bestCopy;
        SchedEdge *bestPtr = NULL;
        if (pick >= 0){
            bestCopy = edges[pick];
            bestPtr = &bestCopy;
        }
        free(edges);
        edges = NULL;

        int src = decideSource(sc, bestPtr);
        if (src == SRC_NONE)
            break;
        if (src == SRC_GEN){
            int gained = genQuantum(sc, useExempt);
            quanta++;
            if (gained == 0 && bestPtr == NULL){
                if (++genEmptyStreak >= 2)
                    break;   /* nothing executable and generation is dry */
            }
            if (gained == 0){
                if (++genDry >= K_POP)
                    break;   /* long dry streak: rebuild groups next round */
            } else {
                genDry = 0;
                genEmptyStreak = 0;
            }
            continue;
        }
        genDry = 0;
        genEmptyStreak = 0;
        if (!bestPtr)
            break;   /* arbitration chose PR but no edge exists */

        seed *M = sc->teachers[bestCopy.m];
        seed *A = sc->apps[bestCopy.a];
        int productive = executeTask(sc, M, A);
        quanta++;
        if (!teacherBudgetAvailable(metaOf(sc, M)))
            removeFromView(sc->teachers, &sc->teacherCount, M);
        removeFromView(sc->apps, &sc->appCount, A);
        if (productive)
            sc->sourceStagnation[0] = 0;
        else
            sc->sourceStagnation[0]++;

    }

    /* recovery quantum when no legal pair could be formed at all */
    if (quanta == 0 && !sc->timeUp){
        genQuantum(sc, useExempt);
        quanta++;
    }

    /* offspring contribution window shift */
    for (int i = 0; i < sc->metaCount; i++){
        SchedMeta *m = metaAt(sc, i);
        m->offspringPrev = m->offspringCur;
        m->offspringCur = 0;
    }

    /* Frontier := this round's corpus increments (stable, bounded 2*K_POP) */
    sc->frontier.n = 0;
    for (int i = 0; i < sc->roundNew.n && i < 2 * K_POP; i++)
        idPush(&sc->frontier, sc->roundNew.v[i]);
    sc->roundNew.n = 0;
    sc->genRound.n = 0;

    /* maintenance */
    sc->quantaSinceMaint += quanta;
    if (sc->quantaSinceMaint >= NCYCLE){
        doMaintenance(sc);
        sc->quantaSinceMaint = 0;
    }

    /* generator temp set lives only inside a round */
    for (int i = 0; i < sc->tempCount; i++){
        killMeta(sc, sc->temps[i]);
        freeSeed(sc->temps[i]);
    }
    sc->tempCount = 0;

    sc->teacherCount = 0;
    sc->appCount = 0;

    /* deferred frees: round views and maintenance snapshots are done */
    reapFlush(sc);

    printf("=== Round %d end (quanta=%d, phase=%s, pr_z=%d, gen_z=%d, corpus=%d, |E|=%u) ===\n",
           sc->rounds, quanta, schedulerPhaseName(sc->phase),
           sc->sourceStagnation[0], sc->sourceStagnation[1], sc->corpus->size,
           sc->corpus->globalEdges ? sc->corpus->globalEdges->unique_edges : 0u);
    return quanta;
}

int schedRunRound(Scheduler *sc){
    if (!sc || sc->finished || sc->timeUp)
        return 0;
    if (sc->timeCheck && sc->timeCheck())
        return 0;
    sc->pmVer++;       /* freeze/refresh global rare weights at boundaries */

    if (!sc->groupsReady){
        statsPhaseBegin(STATS_PHASE_PARTNER_SELECT);
        statsAddPartnerSelectCall(1);
        int ok = sc->generation == 0 && sc->rounds == 0
            ? gBootstrapGroups(sc) : gRebuildGroups(sc);
        statsPhaseEnd(STATS_PHASE_PARTNER_SELECT);
        if (!ok)
            return 0;
    }

    printf("=== G-MAE generation %d pair-round %d/%d "
           "(|M|=%d |A|=%d Q=%d B=%d R=%d q=%ld) ===\n",
           sc->generation, sc->roundInGeneration + 1, P,
           sc->teacherCount, sc->appCount, sc->corpus->size,
           sc->bridgeCount, sc->returnCount, sc->quantum);
    int completed = gRunPopulationPairRound(sc);
    if (completed <= 0)
        return 0;

    if (sc->roundInGeneration >= P){
        /* Every current seed has completed one PR in each of P
         * population-wide rounds.  Only now may group roles change. */
        statsPhaseBegin(STATS_PHASE_PARTNER_SELECT);
        statsAddPartnerSelectCall(1);
        int switched = gRebuildGroups(sc);
        statsPhaseEnd(STATS_PHASE_PARTNER_SELECT);
        if (!switched)
            sc->groupsReady = 0;
        else {
            int before = sc->corpus->size;
            reduceCorpusSched(sc);
            printf("[g-mae] generation-boundary corpus reduction %d -> %d\n",
                   before, sc->corpus->size);
        }
    }
    reapFlush(sc);
    return completed;
}

/* ------------------------------------------------------------------ */
/* lifecycle                                                           */
/* ------------------------------------------------------------------ */

Scheduler *schedCreate(SeedCorpus *corpus){
    Scheduler *sc = (Scheduler*)calloc(1, sizeof(Scheduler));
    if (!sc)
        return NULL;
    sc->corpus = corpus;
    int K = K_POP;
    sc->bridge = (seed**)calloc((size_t)(K > 0 ? K : 1), sizeof(seed*));
    sc->teachers = (seed**)calloc((size_t)(K > 0 ? K : 1), sizeof(seed*));
    sc->apps = (seed**)calloc((size_t)(K > 0 ? K : 1), sizeof(seed*));
    sc->temps = (seed**)calloc((size_t)(K > 4 ? K : 4), sizeof(seed*));
    sc->tempCap = K > 4 ? K : 4;
    if (!sc->bridge || !sc->teachers || !sc->apps || !sc->temps){
        schedFree(sc);
        return NULL;
    }
    scanCorpusIncrements(sc);   /* register the initial corpus */
    /* Everything loaded before scheduler creation is the external seed bank.
     * It receives one priority apprentice opportunity and no initial tabu. */
    for (int i = 0; i < corpus->size; i++){
        SchedMeta *m = metaOf(sc, corpus->seeds[i]);
        if (m){
            m->source = SCHED_SRC_INIT;
            m->apprenticeReadyAt = 0;
        }
    }
    sc->roundNew.n = 0;         /* initial seeds are not PR frontier material */
    g_sched = sc;
    printf("[g-mae] scheduler created (alpha=%.3f beta=%.3f gamma=%d "
           "P=%d K=%d mu=%d corpus=%d)\n",
           ALPHA, BETA, GAMMA, P, K, MU, corpus->size);
    return sc;
}

void schedFree(Scheduler *s){
    if (!s || s->finished)
        return;
    s->finished = 1;
    for (int i = 0; i < s->bridgeCount; i++)
        freeSeed(s->bridge[i]);
    for (int i = 0; i < s->tempCount; i++)
        freeSeed(s->temps[i]);
    for (int i = 0; i < s->returnCount; i++)
        freeSeed(s->returns[i]);
    for (int i = 0; i < s->activeOwnedCount; i++)
        freeSeed(s->activeOwned[i]);
    free(s->bridge);
    free(s->temps);
    free(s->teachers);
    free(s->apps);
    free(s->returns);
    free(s->activeOwned);
    free(s->genPairs);
    /* role windows live inside the meta blocks: free BEFORE the blocks */
    for (int i = 0; i < s->metaCount; i++){
        SchedMeta *m = metaAt(s, i);
        free(m->winG);
        free(m->winI);
    }
    for (int i = 0; i < s->metaBlockCount; i++)
        free(s->metaBlocks[i]);
    free(s->metaBlocks);
    for (int i = 0; i < s->reapCount; i++)
        freeSeed(s->reap[i]);
    free(s->reap);
    free(s->pairs);
    free(s->fams);
    free(s->gsd);
    free(s->pmc);
    free(s->dirs);
    free(s->prevTeachers.v);
    free(s->prevApps.v);
    free(s->frontier.v);
    free(s->roundNew.v);
    free(s->genRound.v);
    free(s->rrFams.v);
    free(s->rrSeeds.v);
    if (g_sched == s)
        g_sched = NULL;
    free(s);
}
