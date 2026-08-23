#ifndef SRC_MUTATOR_H
#define SRC_MUTATOR_H

/*
 * mutator.h — shared types and PR/corpus API.
 *
 * Declares the mutation record (mutator), the sensitivity/local-distance
 * interfaces used by the neighborhood construction, the seed/SeedCorpus
 * ownership model, and the pathRelinking entry point plus its hooks.
 * Implementations live in mutator*.c, path_relinking.c and distance.c.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

#include "map_analyzer.h"

/* One pending neighborhood candidate: a mutation (mutatorNode applied at
 * `location` by mutateMethod 0=replace/1=insert before/2=insert after/
 * 3=delete) together with its GSD toward the guide. `next` chains the
 * neighborhood list produced by mutate(). */
typedef struct parsedTokenNode parsedTokenNode;
typedef struct mutator mutator;
typedef struct seed seed;
typedef struct subSeed subSeed;
typedef struct seedCorpus SeedCorpus;
typedef struct prResult PRResult;

struct mutator{
    parsedTokenNode *mutatorNode;
    parsedTokenNode *initTokens, *guideTokens;
    int distance, mutatedNum;
    int location, mutateMethod;
    mutator *next;
};

typedef struct {
    bool built;
    bool valid;
    int distance;
    int leafCount;
    int withPartners;
    int structural;
    int maxId;
} MutatorSensitivityStats;

typedef enum {
    MUTATOR_SENS_OP_DELETE = 0,
    MUTATOR_SENS_OP_INSERT = 1,
    MUTATOR_SENS_OP_REPLACE = 2
} MutatorSensitivityOperationKind;

typedef struct {
    MutatorSensitivityOperationKind kind;
    int position;
    int byte;
} MutatorSensitivityOperation;

typedef enum {
    MUTATOR_SENSITIVITY_UNAVAILABLE = 0,
    MUTATOR_SENSITIVITY_NO_OPERATION = 1,
    MUTATOR_SENSITIVITY_OPERATION_FOUND = 2
} MutatorSensitivityOperationResult;

typedef struct {
    bool available;
    int estimatedDistance;
    int bestSlack;
    int support;
    int absoluteWeightChange;
    int candidateItems;
} MutatorLocalScore;

/* Ownership of a seed object. Q (corpus), Bridge and the Generator temp set
 * own seeds; teacher/apprentice views in the scheduler only keep stable IDs. */
typedef enum {
    SEED_OWNER_NONE = 0,
    SEED_OWNER_CORPUS,
    SEED_OWNER_BRIDGE,
    SEED_OWNER_GENERATOR
} SeedOwner;

/* One core structural unit of a seed's Φc set (see scheduler.c):
 * `key` is a hash identifying the unit, `ctx` is the owning token-path-set
 * id — a unit can only migrate into a partner that shares its context. */
typedef struct {
    unsigned long long key;
    unsigned long long ctx;
} SeedUnit;

struct seed{
    parsedTokenNode *tokens;
    MapCoverage *coverage;
    int nodeNums;
    unsigned long schedId;      /* stable scheduler ID, assigned on owner-entry */
    int owner;                  /* SeedOwner */
    bool inCorpus;              /* fast flag; the ownership table is authoritative */
    char *signature;            /* cached structural signature (lazily built) */
    unsigned long *typeIds;     /* cached sorted nested-type ids (lazily built) */
    int typeIdNum;
    SeedUnit *units;            /* cached Φc units, sorted by key (lazily built) */
    int unitNum;
    unsigned long *termTypeIds; /* cached sorted terminal type ids (lazily built) */
    int termTypeNum;
    int repCount;               /* cached repetition-continuation occurrences */
    uint32_t *edgeArr;          /* cached sorted coverage edge ids (lazily built) */
    int edgeNum;
};

struct subSeed{
    mutator *mutator;
    MapCoverage *coverage;
    int nodeNums;
    int distance;
    CoveragePotential potential;
    int indexDis;
    int indexCov;
    int rankSum;
    bool consumed;
    bool admitted;
};


struct seedCorpus{
    seed **seeds;
    int size;
    int capacity;
    MapCoverage *globalEdges;   /* per-edge covering-seed frequency table */
    long initCallCount;         /* legacy clock, kept for ABI stability */
};

/* Result of one pathRelinking() trajectory; tokens/coverage ownership
 * moves to the caller (see the pathRelinking contract in mutator.h). */
struct prResult{
    parsedTokenNode *tokens;
    MapCoverage *coverage;
    int nodeNums;
    int stepsExecuted;      /* completed neighborhood steps */
    int candidates;         /* executed candidates (target runs) this call */
    bool sameAsInitial;     /* result is a copy of the initial seed */
    bool timeLimited;       /* trajectory aborted by cooperative timeout */
};

bool mutatorSensitivityBuild(parsedTokenNode *cur, parsedTokenNode *guide, bool debug);
void mutatorSensitivityFree(void);
bool mutatorSensitivityContextValid(int expectedDistance);
void mutatorSensitivityGetStats(MutatorSensitivityStats *stats);
bool mutatorSensitivityComputeBeneficial(int curId, unsigned char *delBen, unsigned char *repBen, unsigned char *insBen, int tokenLen, bool *outStructural);
MutatorSensitivityOperationResult mutatorSensitivityFindTokenOperation(parsedTokenNode *node, int originDistance, MutatorSensitivityOperation *outOperation, char **outToken);
bool mutatorSensitivityMutateToken(parsedTokenNode *node, mutator *candidate, int originDistance);
void mutatorSensitivityDebugLeaf(int curId);

bool mutatorLocalBegin(int maxCurrentId);
void mutatorLocalFinish(int originDistance, bool valid);
void mutatorLocalFree(void);
void mutatorLocalRecordPair(int currentId, parsedTokenNode *guideNode, int globalSlack, int originalPairDistance);
void mutatorLocalRecordWeightSubtree(parsedTokenNode *currentNode, int globalSlack, int weightCoefficient);
bool mutatorLocalScoreNonLeaf(parsedTokenNode *currentNode, parsedTokenNode *candidateNode, MutatorLocalScore *outScore);
bool mutatorLocalScoreBetter(const MutatorLocalScore *candidate, const MutatorLocalScore *best);

void updateUpperSize(parsedTokenNode *node, int value);

mutator* mutate(parsedTokenNode *initParsedTokens, parsedTokenNode *guideParsedTokens, int initParsedTokenSize, int guideParsedTokenSize);
void applyMutate(mutator *mutator);
/* Returns 1 only when every terminal kept its declared token class and every
 * adjacent pair had a lexer-safe boundary. */
int outputEncodedData(FILE *fout, parsedTokenNode *node, mutator *mutator, int *total_num);
parsedTokenNode* copySubtree(parsedTokenNode *src);

/* Trajectory-state reporting: invoked by pathRelinking after every completed
 * trajectory advance with the current state (read-only; the hook must clone
 * the state itself if it decides to keep it). */
typedef void (*PrStateHook)(seed *state, void *ctx);
void prSetStateHook(PrStateHook hook, void *ctx);

/* checkTime returns non-zero to request a cooperative stop; pathRelinking then
 * finishes the current step, keeps corpus admissions made so far and returns
 * the best completed state instead of exiting the process. */
PRResult pathRelinking(seed *initialSeed, seed *guideSeed, SeedCorpus *corpus, int (*checkTime)(void));

/* Lineage registry (implemented in path_relinking.c). familyKey groups task
 * lineages produced by the same unordered parent pair so repeated pairing of
 * the same parents cannot bypass fairness rules via fresh lineage IDs. */
void lineageBegin(void);
unsigned long lineageBeginFamily(unsigned long familyKey);
void lineageFinish(SeedCorpus *corpus);
unsigned long lineageCurrent(void);
unsigned long lineageOf(seed *member);
int lineageAssign(seed *member, unsigned long lineageId);
unsigned long lineageFamilyKey(unsigned long lineageId);

MapCoverage* evaluateTreeCoverage(parsedTokenNode *tokens);

seed* createSeed(parsedTokenNode *tokens, MapCoverage *coverage, int nodeNums);
seed* cloneSeed(seed *src);
void  freeSeed(seed *s);
void  freeIndividual(seed *s);

SeedCorpus* corpusCreate(void);
void  corpusFree(SeedCorpus *c);
seed* corpusAdmit(SeedCorpus *c, parsedTokenNode *tokens, MapCoverage *coverage, int nodeNums);
void  corpusRemove(SeedCorpus *c, seed *s);
void  corpusRemoveKeep(SeedCorpus *c, seed *s);   /* remove without freeing */
size_t corpusNewEdgeCount(SeedCorpus *c, MapCoverage *coverage);
double corpusRareContribution(SeedCorpus *c, MapCoverage *coverage);
int  exportCorpus(SeedCorpus *corpus, const char *dir);

void validateSensitivity(parsedTokenNode *initParsedTokens, parsedTokenNode *guideParsedTokens);

#endif
