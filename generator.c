/*
 * generator.c — length-conditioned random seed generation.
 *
 * Produces fresh grammar-conforming seeds to supplement apprentice
 * material:
 *   - buildSetMinTokenTable() precomputes each tokenPathSet's minimum token
 *     count as a fixpoint over its token paths;
 *   - ensureReach() builds per-trie-node reachability bitsets (the total
 *     token counts still completable from each node, bounded by
 *     GEN_REACH_CAP in callers);
 *   - generateWithMinTable() performs a random walk over the token-path
 *     tries, emitting a token stream whose total length lands in
 *     [minTokens, maxTokens];
 *   - parser() then turns the stream into a parsedTokenNode tree.
 * generateSeedWithLimits(min, max, startId) is the public entry; the
 * Scheduler calls it to supplement apprentice material.
 */

#include <stdio.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "generator.h"
#include "scanner.h"
#include "parser.h"
#include "constant.h"
#include "stats.h"
#include "ablation.h"
#include "semantic.h"

#define MIN_TOKEN_INFINITY (INT_MAX / 4)


/* One random-walk stack frame: trie node to resume at on return. */
typedef struct {
    tokenPathTrie *returnNode;
} WalkFrame;

/* ------------------------------------------------------------------ */
/* minimum-token table                                                */
/* ------------------------------------------------------------------ */

/* Saturating addition capped at MIN_TOKEN_INFINITY. */
int addMinTokens(int a, int b){
    if (a >= MIN_TOKEN_INFINITY || b >= MIN_TOKEN_INFINITY)
        return MIN_TOKEN_INFINITY;
    if (a > MIN_TOKEN_INFINITY - b)
        return MIN_TOKEN_INFINITY;
    return a + b;
}

/*
 * Index of set inside the global tokenPathSetArr array (pointer arithmetic
 * with alignment and bounds checks), or -1 when set does not belong to it.
 */
static int tokenPathSetIndex(const tokenPathSet *set){
    uintptr_t base;
    uintptr_t address;
    uintptr_t offset;

    if (set == NULL || tokenPathSetArr == NULL || tokenPathSetsNum <= 0)
        return -1;

    base = (uintptr_t)tokenPathSetArr;
    address = (uintptr_t)set;
    if (address < base)
        return -1;
    offset = address - base;
    if (offset % sizeof(*tokenPathSetArr) != 0
        || offset / sizeof(*tokenPathSetArr)
           >= (uintptr_t)tokenPathSetsNum)
        return -1;
    return (int)(offset / sizeof(*tokenPathSetArr));
}

/*
 * Minimum number of tokens any expansion of type can produce: 1 for a
 * terminal (kind 1), the precomputed set minimum for a nesting type
 * (kind 2), MIN_TOKEN_INFINITY otherwise.
 */
int minTokensForType(const tokenPathType *type,
                            const int *setMinTokens){
    int index;

    if (type == NULL)
        return MIN_TOKEN_INFINITY;
    if (type->kind == 1)
        return type->tokenType == NULL ? MIN_TOKEN_INFINITY : 1;
    if (type->kind != 2 || type->nestedTokenType == NULL)
        return MIN_TOKEN_INFINITY;

    index = tokenPathSetIndex(type->nestedTokenType);
    return index < 0 ? MIN_TOKEN_INFINITY : setMinTokens[index];
}

/*
 * Computes the minimum token count of every tokenPathSet as a fixpoint:
 * a set's minimum is the cheapest of its token paths, where a path's cost is
 * the sum of its items' minima. Returns a malloc'd table indexed by set
 * index, or NULL on failure.
 */
int *buildSetMinTokenTable(void){
    int *minimum;
    int changed;

    if (tokenPathSetArr == NULL || tokenPathSetsNum <= 0)
        return NULL;

    minimum = malloc((size_t)tokenPathSetsNum * sizeof(*minimum));
    if (minimum == NULL)
        return NULL;

    for (int i = 0; i < tokenPathSetsNum; i++)
        minimum[i] = MIN_TOKEN_INFINITY;

    do {
        changed = 0;
        for (int i = 0; i < tokenPathSetsNum; i++){
            tokenPathSet *set = &tokenPathSetArr[i];
            int best = minimum[i];

            for (int j = 0; j < set->tokenPathsNum; j++){
                tokenPath *path = &set->tokenPathArr[j];
                int pathMinimum = 0;

                for (int k = 0; k < path->num; k++){
                    int itemMinimum =
                            minTokensForType(&path->tokenArr[k], minimum);
                    pathMinimum = addMinTokens(pathMinimum, itemMinimum);
                    if (pathMinimum >= MIN_TOKEN_INFINITY)
                        break;
                }

                if (pathMinimum < best)
                    best = pathMinimum;
            }

            if (best < minimum[i]){
                minimum[i] = best;
                changed = 1;
            }
        }
    } while (changed);

    return minimum;
}

/* ------------------------------------------------------------------ */
/* random helpers and token buffer                                    */
/* ------------------------------------------------------------------ */

/* Uniform random index in [0, count) using rejection sampling. */
size_t uniformIndex(size_t count){
    const uint64_t range = (uint64_t)RAND_MAX + 1u;
    uint64_t limit;
    uint64_t value;

    if (count <= 1)
        return 0;
    if ((uint64_t)count > range)
        return (size_t)((uint64_t)rand() % (uint64_t)count);

    limit = range - range % (uint64_t)count;
    do {
        value = (uint64_t)rand();
    } while (value >= limit);
    return (size_t)(value % (uint64_t)count);
}

/* Frees a generated token array including each token's value. */
static void freeGeneratedTokens(token *tokens, int tokenCnt){
    if (tokens == NULL)
        return;
    for (int i = 0; i < tokenCnt; i++)
        free(tokens[i].value);
    free(tokens);
}

/*
 * Appends one randomly generated token of the given type to the growable
 * array, respecting the maxTokens cap. Returns 0 when generation or
 * reallocation fails.
 */
int appendGeneratedToken(token **tokens,
                                int *tokenCnt,
                                int *tokensCap,
                                tokenTypeNode *type,
                                int maxTokens){
    char *value;

    if (tokens == NULL || *tokens == NULL || tokenCnt == NULL
        || tokensCap == NULL || type == NULL || *tokenCnt >= maxTokens)
        return 0;

    value = generateRandomToken(type);
    if (value == NULL)
        return 0;

    if (*tokenCnt >= *tokensCap){
        int newCap = *tokensCap > INT_MAX / 2 ? INT_MAX : *tokensCap * 2;
        token *resized;

        if (newCap <= *tokensCap){
            free(value);
            return 0;
        }
        resized = realloc(*tokens, (size_t)newCap * sizeof(**tokens));
        if (resized == NULL){
            free(value);
            return 0;
        }
        *tokens = resized;
        *tokensCap = newCap;
    }

    memset(&(*tokens)[*tokenCnt], 0, sizeof(**tokens));
    (*tokens)[*tokenCnt].value = value;
    (*tokens)[*tokenCnt].token_id = type->id;
    (*tokens)[*tokenCnt].token_type = type->effective;
    (*tokens)[*tokenCnt].tokenIdentify = type->identify;
    (*tokens)[*tokenCnt].size = (int)strlen(value);
    (*tokenCnt)++;
    return 1;
}

/* ------------------------------------------------------------------ */
/* reachability bitsets                                               */
/* ------------------------------------------------------------------ */

/* Bit n of a reachability bitset p. */
#define REACH_BIT(p, n)  (((const uint64_t*)(p))[(size_t)(n) >> 6] & (1ULL << ((size_t)(n) & 63)))
/* Sets bit n of a reachability bitset p. */
#define REACH_SETBIT(p,n) (((uint64_t*)(p))[(size_t)(n) >> 6] |= (1ULL << ((size_t)(n) & 63)))

#define R_INFINITE  MIN_TOKEN_INFINITY

/* Trie node -> dense index entry used for bsearch lookups. */
typedef struct {
    tokenPathTrie *node;
    int            idx;
} RNodeEntry;

/*
 * Reachability state: sorted trie-node table (g_rnodes), per-node bitsets
 * (g_R: total token lengths completable from a node; g_edge: lengths
 * producible by one step out of a node), per-node minimum completable length
 * (g_rvals), and the maxLen (g_refLen) the tables were built for.
 */
RNodeEntry *g_rnodes  = NULL;
int         g_nnodes  = 0;
uint64_t   *g_R       = NULL;
uint64_t   *g_edge    = NULL;
int        *g_rvals   = NULL;
int         g_len     = 0;
int         g_words   = 0;
int         g_refLen  = -1;

/* qsort/bsearch comparator on the trie node pointer. */
int rnodeCmp(const void *a, const void *b){
    const RNodeEntry *x = (const RNodeEntry *)a;
    const RNodeEntry *y = (const RNodeEntry *)b;
    if (x->node < y->node) return -1;
    if (x->node > y->node) return 1;
    return 0;
}

/* Dense index of a trie node in g_rnodes, or -1 when unknown. */
int rnodeIdx(const tokenPathTrie *node){
    RNodeEntry key;
    RNodeEntry *r;
    if (node == NULL || g_nnodes == 0) return -1;
    key.node = (tokenPathTrie *)node;
    key.idx = 0;
    r = (RNodeEntry *)bsearch(&key, g_rnodes, (size_t)g_nnodes,
                              sizeof(RNodeEntry), rnodeCmp);
    return r ? r->idx : -1;
}

/* Reachability bitset of node, or NULL when unknown. */
uint64_t *reachBitsPtr(const tokenPathTrie *node){
    int i = rnodeIdx(node);
    return i >= 0 ? &g_R[(size_t)i * (size_t)g_words] : NULL;
}

/* One-step edge bitset of node, or NULL when unknown. */
uint64_t *edgeBitsPtr(const tokenPathTrie *node){
    int i = rnodeIdx(node);
    return i >= 0 ? &g_edge[(size_t)i * (size_t)g_words] : NULL;
}

/* Minimum total token length completable from node (R_INFINITE if none). */
int rOf(const tokenPathTrie *node){
    int i = rnodeIdx(node);
    return i >= 0 ? g_rvals[i] : R_INFINITE;
}

/* dst |= B shifted up by shift bits (bitset view of "add shift"). */
void reachShiftOr(uint64_t *dst, const uint64_t *B, int shift, int words){
    int ws, bs, w;
    if (shift <= 0){
        if (shift == 0)
            for (w = 0; w < words; w++) dst[w] |= B[w];
        return;
    }
    ws = shift >> 6; bs = shift & 63;
    for (w = words - 1; w >= 0; w--){
        uint64_t v = 0;
        int src = w - ws;
        if (src >= 0){
            v |= B[src] << bs;
            if (bs && src - 1 >= 0) v |= B[src - 1] >> (64 - bs);
        }
        dst[w] |= v;
    }
}

/* dst |= sumset of A and B (every a + b with a in A, b in B). */
void reachMinkOr(uint64_t *dst, const uint64_t *A, const uint64_t *B,
                        int words){
    int w;
    for (w = 0; w < words; w++){
        uint64_t bits = A[w];
        while (bits){
            int b = __builtin_ctzll(bits);
            bits &= bits - 1;
            reachShiftOr(dst, B, (w << 6) + b, words);
        }
    }
}

/* dst = sumset of A and B. */
void reachMinkSet(uint64_t *dst, const uint64_t *A, const uint64_t *B,
                         int words){
    memset(dst, 0, (size_t)words * sizeof(uint64_t));
    reachMinkOr(dst, A, B, words);
}

/* Whether target decomposes as a + b with a in A and b in B. */
int reachInSum(const uint64_t *A, const uint64_t *B, int target,
                      int words){
    int w, wmax;
    if (target < 0) return 0;
    wmax = target >> 6;
    if (wmax >= words) wmax = words - 1;
    for (w = 0; w <= wmax; w++){
        uint64_t bits = A[w];
        while (bits){
            int b = __builtin_ctzll(bits);
            int a;
            bits &= bits - 1;
            a = (w << 6) + b;
            if (a > target) break;
            if (B[((size_t)(target - a)) >> 6] & (1ULL << (((size_t)(target - a)) & 63)))
                return 1;
        }
    }
    return 0;
}

/* Number of nodes in the trie rooted at n. */
int countTrieNodes(const tokenPathTrie *n){
    int c;
    const struct tokenPathTrieSonNode *s;
    if (n == NULL) return 0;
    c = 1;
    for (s = n->sons; s != NULL; s = s->next)
        c += countTrieNodes(s->destination);
    return c;
}

/* Flattens the trie's nodes into g_rnodes, capped at 1e6 entries. */
void collectTrieNodes(tokenPathTrie *n){
    struct tokenPathTrieSonNode *s;
    if (n == NULL || g_nnodes >= 1000000) return;
    g_rnodes[g_nnodes].node = n;
    g_rnodes[g_nnodes].idx  = 0;
    g_nnodes++;
    for (s = n->sons; s != NULL; s = s->next)
        collectTrieNodes(s->destination);
}

/* Clears bits above len in the last word of a bitset. */
void maskLastWord(uint64_t *bits, int len, int words){
    int rem;
    if (words <= 0) return;
    rem = (len + 1) & 63;
    if (rem == 0) return;
    bits[words - 1] &= (1ULL << rem) - 1;
}

/*
 * (Re)builds the reachability tables for maximum length maxLen (cached by
 * g_refLen). Collects and dedupes every trie node, then iterates a fixpoint
 * that propagates the set of completable total lengths through terminal
 * (kind 1) edges and nesting (kind 2, min-sum) edges, including repeat
 * (`multiple`) self-loops; derives the one-step edge bitsets and each node's
 * minimum completable length. Returns 0 on success, -1 on failure.
 */
int ensureReach(int maxLen, const int *setMinTokens){
    int words, changed, iter;
    uint64_t *tmp;
    int i, w, s;

    if (maxLen < 0) maxLen = 0;
    if (g_refLen == maxLen && g_R != NULL) return 0;

    free(g_R); free(g_edge); free(g_rvals);
    g_R = NULL; g_edge = NULL; g_rvals = NULL;
    g_nnodes = 0; g_refLen = -1;

    words = (maxLen + 64) / 64;
    g_len   = maxLen;
    g_words = words;

    {
        int total = 0;
        for (s = 0; s < tokenPathSetsNum; s++)
            if (tokenPathSetArr[s].trie)
                total += countTrieNodes(tokenPathSetArr[s].trie);
        if (total <= 0) return -1;
        g_rnodes = (RNodeEntry *)realloc(g_rnodes,
                                         (size_t)total * sizeof(RNodeEntry));
        if (g_rnodes == NULL) return -1;
        g_nnodes = 0;
        for (s = 0; s < tokenPathSetsNum; s++)
            collectTrieNodes(tokenPathSetArr[s].trie);
        qsort(g_rnodes, (size_t)g_nnodes, sizeof(RNodeEntry), rnodeCmp);
        {
            int j = 0;
            for (i = 0; i < g_nnodes; i++){
                if (j > 0 && g_rnodes[j - 1].node == g_rnodes[i].node)
                    continue;
                g_rnodes[j].node = g_rnodes[i].node;
                g_rnodes[j].idx  = j;
                j++;
            }
            g_nnodes = j;
        }
    }

    g_R    = (uint64_t *)calloc((size_t)g_nnodes * (size_t)words, sizeof(uint64_t));
    g_edge = (uint64_t *)calloc((size_t)g_nnodes * (size_t)words, sizeof(uint64_t));
    g_rvals = (int *)malloc((size_t)g_nnodes * sizeof(int));
    tmp    = (uint64_t *)calloc((size_t)words, sizeof(uint64_t));
    if (g_R == NULL || g_edge == NULL || g_rvals == NULL || tmp == NULL){
        free(tmp); free(g_R); free(g_edge); free(g_rvals);
        g_R = NULL; g_edge = NULL; g_rvals = NULL;
        return -1;
    }

    for (i = 0; i < g_nnodes; i++){
        if (g_rnodes[i].node->terminatePath != NULL)
            REACH_SETBIT(&g_R[(size_t)i * words], 0);
    }

    iter = 0;
    do {
        changed = 0; iter++;
        for (i = 0; i < g_nnodes; i++){
            tokenPathTrie *v = g_rnodes[i].node;
            uint64_t *rv = &g_R[(size_t)i * words];
            struct tokenPathTrieSonNode *son;
            memcpy(tmp, rv, (size_t)words * sizeof(uint64_t));
            for (son = v->sons; son != NULL; son = son->next){
                tokenPathTrie *u = son->destination;
                tokenPathType *t;
                uint64_t *ru;
                if (u == NULL || u->Node == NULL) continue;
                t = u->Node; ru = reachBitsPtr(u);
                if (ru == NULL) continue;
                if (t->kind == 1){
                    reachShiftOr(tmp, ru, 1, words);
                } else if (t->kind == 2 && t->nestedTokenType != NULL){
                    uint64_t *rg = reachBitsPtr(t->nestedTokenType->trie);
                    if (rg != NULL) reachMinkOr(tmp, rg, ru, words);
                }
            }
            if (v->Node && v->Node->multiple){
                if (v->Node->kind == 1){
                    reachShiftOr(tmp, rv, 1, words);
                } else if (v->Node->kind == 2 && v->Node->nestedTokenType != NULL){
                    uint64_t *rg = reachBitsPtr(v->Node->nestedTokenType->trie);
                    if (rg != NULL) reachMinkOr(tmp, rg, rv, words);
                }
            }
            for (w = 0; w < words; w++){
                uint64_t nb = tmp[w] & ~rv[w];
                if (nb){ rv[w] |= nb; changed = 1; }
            }
        }
    } while (changed && iter < 64);

    for (i = 0; i < g_nnodes; i++){
        tokenPathTrie *v = g_rnodes[i].node;
        uint64_t *ev = &g_edge[(size_t)i * words];
        uint64_t *rv = &g_R[(size_t)i * words];
        memset(ev, 0, (size_t)words * sizeof(uint64_t));
        if (v->Node == NULL) continue;
        if (v->Node->kind == 1){
            reachShiftOr(ev, rv, 1, words);
        } else if (v->Node->kind == 2 && v->Node->nestedTokenType != NULL){
            uint64_t *rg = reachBitsPtr(v->Node->nestedTokenType->trie);
            if (rg != NULL) reachMinkOr(ev, rg, rv, words);
        }
    }

    for (i = 0; i < g_nnodes; i++){
        maskLastWord(&g_R[(size_t)i * words], maxLen, words);
        maskLastWord(&g_edge[(size_t)i * words], maxLen, words);
    }

    for (i = 0; i < g_nnodes; i++){
        uint64_t *rv = &g_R[(size_t)i * words];
        int val = R_INFINITE;
        for (w = 0; w < words; w++){
            if (rv[w]){
                int lb = __builtin_ctzll(rv[w]);
                val = (w << 6) + lb;
                break;
            }
        }
        g_rvals[i] = val;
    }

    free(tmp);
    g_refLen = maxLen;
    (void)setMinTokens;
    return 0;
}

/* ------------------------------------------------------------------ */
/* random walk over the tries                                         */
/* ------------------------------------------------------------------ */

/*
 * Random-walk move kinds: return from a nested-set call, emit a terminal,
 * call into a nested set, or enter a repeat construct (extra repetition of a
 * terminal or of a nested construct).
 */
typedef enum {
    C_RETURN = 0,
    C_EMIT,
    C_CALL,
    C_REPLEX,
    C_REPNEST
} CandKind;

/* One candidate move at the current walk position. */
typedef struct {
    CandKind                        kind;
    struct tokenPathTrieSonNode    *son;
    tokenPathTrie                  *v;
} Cand;

/*
 * Saturated lower bound on the emitted token count when the given move is
 * taken on top of running cost c: the step's own minimum, composed from
 * rOf() lookups and, for nested constructs, the set minima.
 */
static int successorCost(int c, const struct tokenPathTrieSonNode *son,
                         tokenPathTrie *repeatNode, CandKind kind,
                         int sc, const int *setMinTokens){
    switch (kind){
        case C_RETURN:
            return addMinTokens(c, sc);
        case C_EMIT: {
            tokenPathTrie *u = son->destination;
            return addMinTokens(c, addMinTokens(1, addMinTokens(rOf(u), sc)));
        }
        case C_CALL: {
            tokenPathTrie *u = son->destination;
            int rg = rOf(u->Node->nestedTokenType->trie);
            return addMinTokens(c, addMinTokens(rg, addMinTokens(rOf(u), sc)));
        }
        case C_REPLEX:
            return addMinTokens(c, addMinTokens(1, addMinTokens(rOf(repeatNode), sc)));
        case C_REPNEST: {
            tokenPathTrie *w = son->destination;
            int lw = minTokensForType(w->Node, setMinTokens);
            return addMinTokens(c, addMinTokens(lw, addMinTokens(rOf(w),
                                 addMinTokens(rOf(repeatNode), sc))));
        }
        default:
            return MIN_TOKEN_INFINITY;
    }
}

/*
 * Pushes a call frame resuming at returnNode and extends the stack
 * reachability: stackReach[p+1] holds the lengths achievable by completing
 * returnNode after any length in stackReach[p].
 */
void pushFrame(WalkFrame *stack, uint64_t *stackReach, int *sp,
                      tokenPathTrie *returnNode, int words){
    int p = *sp;
    stack[p].returnNode = returnNode;
    reachMinkSet(&stackReach[(size_t)(p + 1) * words],
                 reachBitsPtr(returnNode),
                 &stackReach[(size_t)p * words], words);
    *sp = p + 1;
}

/*
 * Random walk over startSet's token-path trie emitting a token stream of
 * total length T, where T is drawn uniformly from the lengths feasible for
 * the start set within [minTokens, effLen] (effLen is maxTokens capped at
 * GEN_REACH_CAP). At each step only moves that keep T reachable (checked
 * against the reachability and edge bitsets) become candidates. Returns a
 * malloc'd token array with *outCount set, or NULL on failure.
 */
token *generateWithMinTable(tokenPathSet *startSet, int *outCount, int minTokens, int maxTokens, const int *setMinTokens){
    int tokensCap;
    token *tokens;
    int tokenCnt = 0;
    int c = 0;
    WalkFrame *stack;
    uint64_t *stackReach;
    uint64_t *RV;
    tokenPathTrie *node;
    int sp = 0;
    int T, words, effLen;
    Cand cands[64];
    int ncand;
    int step, stepCap;

    if (outCount == NULL)
        return NULL;
    *outCount = 0;
    if (startSet == NULL || startSet->trie == NULL || minTokens < 0 || maxTokens < minTokens)
        return NULL;

    effLen = maxTokens;
    if (effLen > GEN_REACH_CAP)
        effLen = GEN_REACH_CAP;
    if (effLen < 1)
        effLen = 1;
    if (minTokens > effLen)
        return NULL;

    if (ensureReach(effLen, setMinTokens) != 0)
        return NULL;
    words = g_words;

    uint64_t *r0 = reachBitsPtr(startSet->trie);
    int *vals, n = 0, v;
    if (r0 == NULL)
        return NULL;
    vals = (int *)malloc(sizeof(int) * (size_t)(effLen - minTokens + 1));
    if (vals == NULL)
        return NULL;
    for (v = minTokens; v <= effLen; v++)
        if (REACH_BIT(r0, v))
            vals[n++] = v;
    if (n == 0){
        free(vals);
        return NULL;
    }
    T = vals[(int)uniformIndex((size_t)n)];
    free(vals);

    stack = (WalkFrame *)malloc(sizeof(WalkFrame) * MAX_NEST_DEPTH);
    stackReach = (uint64_t *)calloc((size_t)MAX_NEST_DEPTH * (size_t)words,
                                    sizeof(uint64_t));
    RV = (uint64_t *)calloc((size_t)words, sizeof(uint64_t));
    if (stack == NULL || stackReach == NULL || RV == NULL){
        free(stack); free(stackReach); free(RV); return NULL;
    }
    REACH_SETBIT(&stackReach[0], 0);

    tokensCap = INIT_CAP > 0 ? INIT_CAP : 1;
    if (maxTokens > 0 && tokensCap > maxTokens) tokensCap = maxTokens;
    if (tokensCap < 1) tokensCap = 1;
    tokens = (token *)malloc((size_t)tokensCap * sizeof(*tokens));
    if (tokens == NULL){
        free(stack); free(stackReach); free(RV); return NULL;
    }

    node = startSet->trie;
    stepCap = 8 * T + 4096;

    for (step = 0; step < stepCap; step++){
        int remaining = T - c;
        uint64_t *sr = &stackReach[(size_t)sp * words];
        struct tokenPathTrieSonNode *s;
        int pick;

        if (node == NULL) break;
        ncand = 0;

        if (node->terminatePath != NULL){
            if (sp == 0){
                if (remaining == 0){
                    cands[ncand].kind = C_RETURN; ncand++;
                }
            } else if (REACH_BIT(sr, remaining)){
                cands[ncand].kind = C_RETURN; ncand++;
            }
        }

        for (s = node->sons; s != NULL; s = s->next){
            tokenPathTrie *u = s->destination;
            uint64_t *eu;
            if (u == NULL || u->Node == NULL) continue;
            eu = edgeBitsPtr(u);
            if (eu == NULL) continue;
            if (reachInSum(eu, sr, remaining, words)){
                cands[ncand].kind = (u->Node->kind == 1) ? C_EMIT : C_CALL;
                cands[ncand].son = s;
                cands[ncand].v = NULL;
                ncand++;
                if (ncand >= 60) break;
            }
        }

        if (node->Node && node->Node->multiple){
            if (node->Node->kind == 1){
                if (remaining >= 1){
                    reachMinkSet(RV, reachBitsPtr(node), sr, words);
                    if (REACH_BIT(RV, remaining - 1)){
                        cands[ncand].kind = C_REPLEX;
                        cands[ncand].v = node;
                        cands[ncand].son = NULL;
                        ncand++;
                    }
                }
            } else if (node->Node->nestedTokenType != NULL){
                tokenPathSet *G = node->Node->nestedTokenType;
                uint64_t *rg;
                if (G->trie != NULL){
                    rg = reachBitsPtr(G->trie);
                    if (rg != NULL && !REACH_BIT(rg, 0)){
                        reachMinkSet(RV, reachBitsPtr(node), sr, words);
                        for (s = G->trie->sons; s != NULL; s = s->next){
                            tokenPathTrie *w = s->destination;
                            uint64_t *ew;
                            if (w == NULL || w->Node == NULL) continue;
                            ew = edgeBitsPtr(w);
                            if (ew == NULL) continue;
                            if (reachInSum(ew, RV, remaining, words)){
                                cands[ncand].kind = C_REPNEST;
                                cands[ncand].v = node;
                                cands[ncand].son = s;
                                ncand++;
                                if (ncand >= 60) break;
                            }
                        }
                    }
                }
            }
        }

        if (ncand == 0) break;

        pick = (int)uniformIndex((size_t)ncand);

        Cand *cd = &cands[pick];
        switch (cd->kind){
            case C_RETURN:
                if (sp == 0){
                    *outCount = tokenCnt;
                    free(stack); free(stackReach); free(RV);
                    return tokens;
                }
                sp--;
                node = stack[sp].returnNode;
                break;
            case C_EMIT:{
                tokenPathTrie *u = cd->son->destination;
                if (!appendGeneratedToken(&tokens, &tokenCnt, &tokensCap,u->Node->tokenType, maxTokens))
                    goto gen_fail;
                node = u; c++;
                break;
            }
            case C_CALL:{
                tokenPathTrie *u = cd->son->destination;
                tokenPathSet *G = u->Node->nestedTokenType;
                if (sp >= MAX_NEST_DEPTH - 1 || G == NULL || G->trie == NULL)
                    goto gen_fail;
                pushFrame(stack, stackReach, &sp, u, words);
                node = G->trie;
                break;
            }
            case C_REPLEX:{
                tokenPathTrie *v = cd->v;
                if (!appendGeneratedToken(&tokens, &tokenCnt, &tokensCap,v->Node->tokenType, maxTokens))
                    goto gen_fail;
                c++;
                break;
            }
            case C_REPNEST:{
                tokenPathTrie *v = cd->v;
                struct tokenPathTrieSonNode *a = cd->son;
                tokenPathTrie *w = a->destination;
                if (sp >= MAX_NEST_DEPTH - 2 || w == NULL || w->Node == NULL)
                    goto gen_fail;
                pushFrame(stack, stackReach, &sp, v, words);
                if (w->Node->kind == 1){
                    if (!appendGeneratedToken(&tokens, &tokenCnt, &tokensCap,w->Node->tokenType, maxTokens))
                        goto gen_fail;
                    c++;
                    node = w;
                } else {
                    tokenPathSet *G2 = w->Node->nestedTokenType;
                    if (G2 == NULL || G2->trie == NULL) goto gen_fail;
                    pushFrame(stack, stackReach, &sp, w, words);
                    node = G2->trie;
                }
                break;
            }
        }
    }

gen_fail:
    freeGeneratedTokens(tokens, tokenCnt);
    free(stack);
    free(stackReach);
    free(RV);
    return NULL;
}
/*
 * Convenience wrapper: builds the minimum-token table and runs
 * generateWithMinTable once with it.
 */
token *generateWithRandomWalk(tokenPathSet *startSet, int *outCount, int minTokens, int maxTokens){
    int *setMinTokens;
    token *result;

    if (outCount == NULL || minTokens < 0 || maxTokens < minTokens)
        return NULL;

    setMinTokens = buildSetMinTokenTable();
    if (setMinTokens == NULL)
        return NULL;
    result = generateWithMinTable(startSet, outCount, minTokens, maxTokens,
                                  setMinTokens);
    free(setMinTokens);
    return result;
}

/* ------------------------------------------------------------------ */
/* public entry points                                                */
/* ------------------------------------------------------------------ */

/* Default-limits generation (GENERATOR_DEFAULT_MIN/MAX_TOKENS). */
parsedTokenNode *generateSeed(void){
    return generateSeedWithLimits(GENERATOR_DEFAULT_MIN_TOKENS, GENERATOR_DEFAULT_MAX_TOKENS, 1);
}

/*
 * Public entry: generates one seed tree whose terminal count lies in
 * [minTokens, maxTokens]. Picks a random feasible first-layer set, runs
 * generateWithMinTable, re-parses the stream with parser() and assigns node
 * ids starting at startId. Retries up to GENERATOR_MAX_ATTEMPTS; returns
 * the tree or NULL.
 */
parsedTokenNode *generateSeedWithLimits(int minTokens, int maxTokens, int startId){
    int *setMinTokens;
    int feasibleFirstSets = 0;

    STATS_INC_GENERATOR_CALL();
    statsPhaseBegin(STATS_PHASE_GENERATOR);

    if (minTokens < 0 || maxTokens < minTokens || tokenPathSetArr == NULL
        || tokenPathSetsNum <= 0){
        statsPhaseEnd(STATS_PHASE_GENERATOR);
        return NULL;
    }

    /* Keep the legacy trie walk (including its rand() call sequence) exactly
     * unchanged when no semantic package is present. */
    if (semanticRulesEnabled()){
        for (int attempt = 0; attempt < GENERATOR_MAX_ATTEMPTS; attempt++){
            int tokenCount = 0;
            token *tokens = semanticGenerateTokenStream(
                    &tokenCount, minTokens, maxTokens);
            if (!tokens)
                continue;
            parsedTokenNode *root = parser(tokens, tokenCount);
            freeGeneratedTokens(tokens, tokenCount);
            if (!root)
                continue;

            int nextNodeId = startId > 0 ? startId : 1;
            setParsedTokenNodeIds(root, &nextNodeId);
            char semanticError[256];
            if (semanticValidateTree(root, semanticError,
                                     sizeof(semanticError))){
                statsPhaseEnd(STATS_PHASE_GENERATOR);
                return root;
            }
            freeParsedTokenNode(root);
        }
        statsPhaseEnd(STATS_PHASE_GENERATOR);
        return NULL;
    }

    setMinTokens = buildSetMinTokenTable();
    if (setMinTokens == NULL){
        statsPhaseEnd(STATS_PHASE_GENERATOR);
        return NULL;
    }

    for (int i = 0; i < tokenPathSetsNum; i++){
        if (tokenPathSetArr[i].isFirstLayer
            && tokenPathSetArr[i].trie != NULL
            && setMinTokens[i] <= maxTokens)
            feasibleFirstSets++;
    }
    if (feasibleFirstSets == 0){
        free(setMinTokens);
        statsPhaseEnd(STATS_PHASE_GENERATOR);
        return NULL;
    }

    for (int attempt = 0; attempt < GENERATOR_MAX_ATTEMPTS; attempt++){
        size_t pick = uniformIndex((size_t)feasibleFirstSets);
        tokenPathSet *startSet = NULL;
        int tokenCount = 0;
        token *tokens;
        parsedTokenNode *root;

        for (int i = 0; i < tokenPathSetsNum; i++){
            if (!tokenPathSetArr[i].isFirstLayer || tokenPathSetArr[i].trie == NULL || setMinTokens[i] > maxTokens)
                continue;
            if (pick == 0){
                startSet = &tokenPathSetArr[i];
                break;
            }
            pick--;
        }

        tokens = generateWithMinTable(startSet, &tokenCount, minTokens, maxTokens, setMinTokens);
        if (tokens == NULL)
            continue;

        if (tokenCount < minTokens || tokenCount > maxTokens){
            freeGeneratedTokens(tokens, tokenCount);
            continue;
        }

        /*FILE *fout = fopen("OM1.txt", "w");
        if(fout){
            for(int i = 0; i < tokenCount; i++){
                if(i > 0){
                    char *ss = findDiscardedTokenSeparator(tokens[i-1].value, tokens[i].value);
                    if(ss != NULL)
                        fputs(ss, fout);
                }
                fputs(tokens[i].value, fout);
            }
            fclose(fout);
        }
        printf("Parser!");*/

        root = parser(tokens, tokenCount);
        freeGeneratedTokens(tokens, tokenCount);

        if (root != NULL){
            int nextNodeId = startId > 0 ? startId : 1;
            setParsedTokenNodeIds(root, &nextNodeId);
            free(setMinTokens);
            statsPhaseEnd(STATS_PHASE_GENERATOR);
            return root;
        }
    }

    free(setMinTokens);
    statsPhaseEnd(STATS_PHASE_GENERATOR);
    return NULL;
}
