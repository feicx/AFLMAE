/*
 * mutator_sensitivity.c — sensitivity analysis over the guide-subtree distance.
 *
 * Decides which single-token operation (delete / insert / replace, per byte
 * position) on a terminal token is most likely to reduce the full tree-edit
 * GSD between the current seed and the guide:
 *   - buildSensitivityContext() normalizes both trees and runs the banded
 *     level-alignment DP (sensProcessLevel), which yields the origin
 *     distance D0 plus per-leaf guide partners and structural marks;
 *   - sensComputeBeneficial() turns partner alignments into per-position
 *     benefit bitmaps (delBen / repBen / insBen);
 *   - mutatorSensitivityFindTokenOperation() and
 *     mutatorSensitivityMutateToken() select and apply one concrete
 *     operation as a mutator candidate.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <stdint.h>

#include "scanner.h"
#include "parser.h"
#include "mutator.h"

#ifndef INT_INF
#define INT_INF (INT_MAX / 4)
#endif

#define OP_DELETE  0
#define OP_INSERT  1
#define OP_REPLACE 2

struct stateNode;

/* ------------------------------------------------------------------ */
/* internal types and context state                                   */
/* ------------------------------------------------------------------ */

/* Sensitivity record for one current-side terminal node. */
typedef struct {
    int curId;
    int *partnerIds;
    int partnerCount;
    int partnerCapacity;
    bool structural;
} LeafSens;

/* One cached (node, node) -> subtree distance entry. */
typedef struct {
    const parsedTokenNode *firstNode;
    const parsedTokenNode *secondNode;
    int distance;
    unsigned char used;
} SensDistEntry;

/* One cached normalized child-list view, keyed by its source node. */
typedef struct {
    const parsedTokenNode *sourceNode;
    parsedTokenNode *view;
    unsigned char used;
} SensViewEntry;

/* Open-addressing hash table of SensViewEntry, keyed by sourceNode. */
typedef struct {
    SensViewEntry *entries;
    size_t capacity;
    size_t count;
} SensViewCache;

/* Band of a DP matrix: column c of row r lives at values[r*width + (c - r)],
 * so only a fixed-width diagonal stripe is materialized. */
typedef struct {
    int rows;
    int width;
    int *values;
} SensBand;

/* Global sensitivity-analysis context owned by this file (sensCtx). */
typedef struct {
    LeafSens *leaves;
    int leafCount;
    int leafCapacity;
    int *idToLeafIndex;
    int maxId;
    parsedTokenNode *normCur;
    parsedTokenNode *normGuide;
    parsedTokenNode **idToCurNode;
    parsedTokenNode **idToGuideNode;
    SensViewCache curChildViews;
    SensViewCache guideChildViews;
    SensDistEntry *distCache;
    size_t distCacheCapacity;
    size_t distCacheCount;
    int D0;
    bool valid;
    bool allocationFailed;
} SensContext;

SensContext sensCtx;
bool sensCtxBuilt = 0;
int sensDbgDepth = 0;
int sensDbgOn = 0;

void freeSensitivityContext();
bool separatorWalkSingleToken(const char *text, struct stateNode **endState);
tokenTypeNode *separatorResolvedType(const char *text, struct stateNode *endState);

/* ------------------------------------------------------------------ */
/* small helpers                                                      */
/* ------------------------------------------------------------------ */

/* Computes a * b with overflow check; returns 0 on overflow. */
bool sensSizeProduct(size_t a, size_t b, size_t *out){
    if(a != 0 && b > SIZE_MAX / a)
        return 0;
    *out = a * b;
    return 1;
}

/* Number of nodes in the sibling list starting at head. */
int sensCountSiblings(parsedTokenNode *head){
    int n = 0;
    for(parsedTokenNode *p = head; p != NULL; p = p->nextNode) n++;
    return n;
}

/* Minimum of three ints. */
int sensMin3(int a, int b, int c){
    int m = a; if(b < m) m = b; if(c < m) m = c; return m;
}

/* Frees a horizontally linked list of copied subtree roots. */
void sensFreeCopiedTreeList(parsedTokenNode *head){
    while(head != NULL){
        parsedTokenNode *next = head->nextNode;
        head->nextNode = NULL;
        freeParsedTokenNode(head);
        head = next;
    }
}

/* Records map[node->id] = node for every node under node, children before
 * siblings. */
void sensFillIdMap(parsedTokenNode *node, parsedTokenNode **map, int maxId){
    if(node == NULL)
        return;
    if(node->id >= 0 && node->id <= maxId) map[node->id] = node;
    sensFillIdMap(node->nextLayer, map, maxId);
    sensFillIdMap(node->nextNode, map, maxId);
}

/* Largest node id found under node, across children and siblings. */
int sensFindMaxId(parsedTokenNode *node, int curMax){
    if(node == NULL)
        return curMax;
    if(node->id > curMax) curMax = node->id;
    curMax = sensFindMaxId(node->nextLayer, curMax);
    return sensFindMaxId(node->nextNode, curMax);
}

/* Total number of nodes reachable via nextLayer and nextNode. */
size_t sensCountTreeNodes(parsedTokenNode *node){
    if(node == NULL)
        return 0;
    return 1 + sensCountTreeNodes(node->nextLayer) +
           sensCountTreeNodes(node->nextNode);
}

/* ------------------------------------------------------------------ */
/* node-pair distance cache                                           */
/* ------------------------------------------------------------------ */

/* splitmix64-style bit mix of a pointer value. */
uint64_t sensMixPointer(const void *pointer){
    uint64_t z = (uint64_t)(uintptr_t)pointer;
    z ^= z >> 30;
    z *= UINT64_C(0xbf58476d1ce4e5b9);
    z ^= z >> 27;
    z *= UINT64_C(0x94d049bb133111eb);
    z ^= z >> 31;
    return z;
}

/* Combined hash of an ordered node pair, used by the distance cache. */
uint64_t sensDistHash(const parsedTokenNode *firstNode,
                      const parsedTokenNode *secondNode){
    uint64_t x = sensMixPointer(firstNode);
    uint64_t y = sensMixPointer(secondNode);
    return x ^ (y + UINT64_C(0x9e3779b97f4a7c15) +
                (x << 6) + (x >> 2));
}

/* Rehashes the distance cache into a table of newCapacity (power of two). */
bool sensDistCacheResize(SensContext *ctx, size_t newCapacity){
    SensDistEntry *newTable = (SensDistEntry*)calloc(newCapacity, sizeof(SensDistEntry));
    if(newTable == NULL)
        return 0;

    if(ctx->distCache != NULL){
        for(size_t i = 0; i < ctx->distCacheCapacity; i++){
            SensDistEntry entry = ctx->distCache[i];
            if(!entry.used)
                continue;
            size_t pos = (size_t)sensDistHash(
                    entry.firstNode, entry.secondNode) &
                         (newCapacity - 1);
            while(newTable[pos].used)
                pos = (pos + 1) & (newCapacity - 1);
            newTable[pos] = entry;
        }
        free(ctx->distCache);
    }

    ctx->distCache = newTable;
    ctx->distCacheCapacity = newCapacity;
    return 1;
}

/* Allocates the distance cache sized for about expectedEntries pairs. */
bool sensDistCacheInit(SensContext *ctx, size_t expectedEntries){
    size_t capacity = 1024;
    if(expectedEntries > SIZE_MAX / 2)
        return 0;
    size_t target = expectedEntries * 2;
    while(capacity < target){
        if(capacity > SIZE_MAX / 2)
            return 0;
        capacity *= 2;
    }
    return sensDistCacheResize(ctx, capacity);
}

/* Looks up the cached distance for a node pair; returns 0 when absent. */
bool sensDistCacheGet(SensContext *ctx, const parsedTokenNode *firstNode, const parsedTokenNode *secondNode, int *distance){
    if(ctx->distCache == NULL || ctx->distCacheCapacity == 0)
        return 0;
    size_t pos = (size_t)sensDistHash(
            firstNode, secondNode) & (ctx->distCacheCapacity - 1);
    size_t start = pos;
    while(ctx->distCache[pos].used){
        if(ctx->distCache[pos].firstNode == firstNode &&
           ctx->distCache[pos].secondNode == secondNode){
            *distance = ctx->distCache[pos].distance;
            return 1;
        }
        pos = (pos + 1) & (ctx->distCacheCapacity - 1);
        if(pos == start)
            break;
    }
    return 0;
}

/* Inserts or updates a cached pair distance, growing the table at 70% load. */
bool sensDistCachePut(SensContext *ctx, const parsedTokenNode *firstNode, const parsedTokenNode *secondNode, int distance){
    if(ctx->distCache == NULL || ctx->distCacheCapacity == 0)
        return 0;
    if((ctx->distCacheCount + 1) * 10 >= ctx->distCacheCapacity * 7){
        if(ctx->distCacheCapacity > SIZE_MAX / 2 ||
           !sensDistCacheResize(ctx, ctx->distCacheCapacity * 2))
            return 0;
    }

    size_t pos = (size_t)sensDistHash(
            firstNode, secondNode) & (ctx->distCacheCapacity - 1);
    while(ctx->distCache[pos].used){
        if(ctx->distCache[pos].firstNode == firstNode &&
           ctx->distCache[pos].secondNode == secondNode){
            ctx->distCache[pos].distance = distance;
            return 1;
        }
        pos = (pos + 1) & (ctx->distCacheCapacity - 1);
    }
    ctx->distCache[pos].firstNode = firstNode;
    ctx->distCache[pos].secondNode = secondNode;
    ctx->distCache[pos].distance = distance;
    ctx->distCache[pos].used = 1;
    ctx->distCacheCount++;
    return 1;
}

/* ------------------------------------------------------------------ */
/* normalized child-view cache                                        */
/* ------------------------------------------------------------------ */

/* Rehashes the view cache into newCapacity (power of two) slots. */
bool sensViewCacheResize(SensViewCache *cache, size_t newCapacity){
    SensViewEntry *newTable =
            (SensViewEntry*)calloc(newCapacity, sizeof(SensViewEntry));
    if(newTable == NULL)
        return 0;

    if(cache->entries != NULL){
        for(size_t i = 0; i < cache->capacity; i++){
            SensViewEntry entry = cache->entries[i];
            if(!entry.used)
                continue;
            size_t pos = (size_t)sensMixPointer(entry.sourceNode) &
                         (newCapacity - 1);
            while(newTable[pos].used)
                pos = (pos + 1) & (newCapacity - 1);
            newTable[pos] = entry;
        }
        free(cache->entries);
    }

    cache->entries = newTable;
    cache->capacity = newCapacity;
    return 1;
}

/* Allocates the view cache sized for about expectedEntries nodes. */
bool sensViewCacheInit(SensViewCache *cache, size_t expectedEntries){
    size_t capacity = 64;
    if(expectedEntries > SIZE_MAX / 2)
        return 0;
    size_t target = expectedEntries * 2;
    while(capacity < target){
        if(capacity > SIZE_MAX / 2)
            return 0;
        capacity *= 2;
    }
    return sensViewCacheResize(cache, capacity);
}

/* Returns the cached normalized view for sourceNode, or NULL. */
static parsedTokenNode *sensViewCacheGet(
        SensViewCache *cache,
        const parsedTokenNode *sourceNode){
    if(cache->entries == NULL || cache->capacity == 0)
        return NULL;
    size_t pos = (size_t)sensMixPointer(sourceNode) &
                 (cache->capacity - 1);
    size_t start = pos;
    while(cache->entries[pos].used){
        if(cache->entries[pos].sourceNode == sourceNode)
            return cache->entries[pos].view;
        pos = (pos + 1) & (cache->capacity - 1);
        if(pos == start)
            break;
    }
    return NULL;
}

/* Stores view for sourceNode, growing the table at 70% load. */
static bool sensViewCachePut(
        SensViewCache *cache,
        const parsedTokenNode *sourceNode,
        parsedTokenNode *view){
    if(cache->entries == NULL || cache->capacity == 0)
        return 0;
    if((cache->count + 1) * 10 >= cache->capacity * 7){
        if(cache->capacity > SIZE_MAX / 2 ||
           !sensViewCacheResize(cache, cache->capacity * 2))
            return 0;
    }

    size_t pos = (size_t)sensMixPointer(sourceNode) &
                 (cache->capacity - 1);
    while(cache->entries[pos].used){
        if(cache->entries[pos].sourceNode == sourceNode){
            cache->entries[pos].view = view;
            return 1;
        }
        pos = (pos + 1) & (cache->capacity - 1);
    }
    cache->entries[pos].sourceNode = sourceNode;
    cache->entries[pos].view = view;
    cache->entries[pos].used = 1;
    cache->count++;
    return 1;
}

/* Frees every cached view and the table itself. */
void sensViewCacheFree(SensViewCache *cache){
    if(cache->entries != NULL){
        for(size_t i = 0; i < cache->capacity; i++){
            if(cache->entries[i].used &&
               cache->entries[i].view != NULL){
                sensFreeCopiedTreeList(cache->entries[i].view);
            }
        }
    }
    free(cache->entries);
    memset(cache, 0, sizeof(*cache));
}

/* ------------------------------------------------------------------ */
/* banded DP matrix                                                   */
/* ------------------------------------------------------------------ */

/* Allocates a rows x width band filled with INT_INF. */
bool sensBandInit(SensBand *band, int rows, int width){
    memset(band, 0, sizeof(*band));
    if(rows <= 0 || width <= 0)
        return 0;
    size_t count;
    if(!sensSizeProduct((size_t)rows, (size_t)width, &count) ||
       count > SIZE_MAX / sizeof(int))
        return 0;
    band->values = (int*)malloc(count * sizeof(int));
    if(band->values == NULL)
        return 0;
    band->rows = rows;
    band->width = width;
    for(size_t i = 0; i < count; i++)
        band->values[i] = INT_INF;
    return 1;
}

/* Releases the band's storage. */
void sensBandFree(SensBand *band){
    free(band->values);
    memset(band, 0, sizeof(*band));
}

/* Reads band[row][column]; out-of-band coordinates read as INT_INF. */
int sensBandGet(const SensBand *band, int row, int column){
    int offset = column - row;
    if(row < 0 || row >= band->rows || offset < 0 || offset >= band->width)
        return INT_INF;
    return band->values[(size_t)row * band->width + offset];
}

/* Writes band[row][column]; out-of-band writes are dropped. */
void sensBandSet(SensBand *band, int row, int column, int value){
    int offset = column - row;
    if(row < 0 || row >= band->rows || offset < 0 || offset >= band->width)
        return;
    band->values[(size_t)row * band->width + offset] = value;
}

/* Turns each row into a running prefix minimum (left to right). */
void sensBandMakePrefixMin(SensBand *band){
    for(int i = 0; i < band->rows; i++){
        int best = INT_INF;
        for(int offset = 0; offset < band->width; offset++){
            size_t idx = (size_t)i * band->width + offset;
            if(band->values[idx] < best)
                best = band->values[idx];
            band->values[idx] = best;
        }
    }
}

/* Turns each row into a running suffix minimum (right to left). */
void sensBandMakeSuffixMin(SensBand *band){
    for(int i = 0; i < band->rows; i++){
        int best = INT_INF;
        for(int offset = band->width - 1; offset >= 0; offset--){
            size_t idx = (size_t)i * band->width + offset;
            if(band->values[idx] < best)
                best = band->values[idx];
            band->values[idx] = best;
        }
    }
}

/* After sensBandMakePrefixMin: minimum over columns row..column (clamped
 * into the row's band). */
int sensBandPrefixGet(const SensBand *band, int row, int column){
    if(row < 0 || row >= band->rows || column < row)
        return INT_INF;
    int lastColumn = row + band->width - 1;
    if(column > lastColumn)
        column = lastColumn;
    return sensBandGet(band, row, column);
}

/* After sensBandMakeSuffixMin: minimum over columns column..band end
 * (clamped into the row's band). */
int sensBandSuffixGet(const SensBand *band, int row, int column){
    if(row < 0 || row >= band->rows)
        return INT_INF;
    int lastColumn = row + band->width - 1;
    if(column > lastColumn)
        return INT_INF;
    if(column < row)
        column = row;
    return sensBandGet(band, row, column);
}

/* ------------------------------------------------------------------ */
/* leaf bookkeeping                                                   */
/* ------------------------------------------------------------------ */

/* Creates the LeafSens slot for curId on first touch. */
void sensEnsureLeaf(SensContext *ctx, int curId){
    if(curId < 0 || curId > ctx->maxId)
        return;
    if(ctx->idToLeafIndex[curId] >= 0)
        return;
    if(ctx->leafCount >= ctx->leafCapacity){
        int newCapacity = ctx->leafCapacity * 2 + 16;
        LeafSens *newLeaves = (LeafSens*)realloc(ctx->leaves, (size_t)newCapacity * sizeof(LeafSens));
        if(newLeaves == NULL){
            ctx->allocationFailed = 1;
            return;
        }
        ctx->leaves = newLeaves;
        ctx->leafCapacity = newCapacity;
    }
    int idx = ctx->leafCount++;
    ctx->leaves[idx].curId = curId;
    ctx->leaves[idx].partnerIds = NULL;
    ctx->leaves[idx].partnerCount = 0;
    ctx->leaves[idx].partnerCapacity = 0;
    ctx->leaves[idx].structural = 0;
    ctx->idToLeafIndex[curId] = idx;
}

/* Records guideId as a partner of leaf curId, skipping duplicates. */
void sensAddPartner(SensContext *ctx, int curId, int guideId){
    if(curId < 0 || curId > ctx->maxId)
        return;
    sensEnsureLeaf(ctx, curId);
    int idx = ctx->idToLeafIndex[curId];
    if(idx < 0)
        return;
    for(int i = 0; i < ctx->leaves[idx].partnerCount; i++)
        if(ctx->leaves[idx].partnerIds[i] == guideId) return;
    if(ctx->leaves[idx].partnerCount >= ctx->leaves[idx].partnerCapacity){
        int newCapacity = ctx->leaves[idx].partnerCapacity * 2 + 4;
        int *newPartners = (int*)realloc(ctx->leaves[idx].partnerIds,(size_t)newCapacity * sizeof(int));
        if(newPartners == NULL){
            ctx->allocationFailed = 1;
            return;
        }
        ctx->leaves[idx].partnerIds = newPartners;
        ctx->leaves[idx].partnerCapacity = newCapacity;
    }
    ctx->leaves[idx].partnerIds[ctx->leaves[idx].partnerCount++] = guideId;
}

/* Flags leaf curId as structurally mismatched. */
void sensMarkStructural(SensContext *ctx, int curId){
    if(curId < 0 || curId > ctx->maxId) return;
    sensEnsureLeaf(ctx, curId);
    int idx = ctx->idToLeafIndex[curId];
    if(idx >= 0)
        ctx->leaves[idx].structural = 1;
}

/* Marks every terminal (kind 1) node under node structural; kind-2 nodes
 * recurse into their children instead. */
void sensMarkSubtreeStructural(SensContext *ctx, parsedTokenNode *node){
    if(node == NULL) return;
    if(node->type && node->type->kind == 1){
        sensMarkStructural(ctx, node->id);
    } else {
        for(parsedTokenNode *p = node->nextLayer; p != NULL; p = p->nextNode)
            sensMarkSubtreeStructural(ctx, p);
    }
}

/*
 * Returns the cached normalized copy of a kind-2 node's child list, using the
 * current-side or guide-side cache depending on currentSide. Each view is
 * copyParsedTokenTree + parallelSelfNesting + level/depth/itemNum refresh,
 * so distances computed on views match the top-level normalization.
 */
parsedTokenNode *sensGetNormalizedChildView(SensContext *ctx, parsedTokenNode *node, bool currentSide){
    if(ctx == NULL || node == NULL || node->type == NULL || node->type->kind != 2 || node->nextLayer == NULL){
        return NULL;
    }

    SensViewCache *cache = currentSide ? &ctx->curChildViews : &ctx->guideChildViews;
    if(cache->entries == NULL){
        ctx->allocationFailed = 1;
        return NULL;
    }

    parsedTokenNode *cached = sensViewCacheGet(cache, node);
    if(cached != NULL)
        return cached;

    parsedTokenNode *view = copyParsedTokenTree(node->nextLayer);
    if(view == NULL){
        ctx->allocationFailed = 1;
        return NULL;
    }

    parallelSelfNesting(view);
    for(parsedTokenNode *p = view; p != NULL; p = p->nextNode){
        updateRelativeLevel(p);
        updateRelativeDepth(p);
        setParsedTokenItemNums(p);
    }
    if(!sensViewCachePut(cache, node, view)){
        sensFreeCopiedTreeList(view);
        ctx->allocationFailed = 1;
        return NULL;
    }
    return view;
}

/* ------------------------------------------------------------------ */
/* Levenshtein helpers                                                */
/* ------------------------------------------------------------------ */

/* Forward Levenshtein DP: fwd[i][j] = edit distance of sx[..i) vs sy[..j). */
void sensLevForward(const char *sx, const char *sy, int *fwd, int stride){
    int lenX = (int)strlen(sx), lenY = (int)strlen(sy);
    for(int i = 0; i <= lenX; i++)
        fwd[(size_t)i * stride] = i;
    for(int j = 0; j <= lenY; j++)
        fwd[j] = j;
    for(int i = 1; i <= lenX; i++)
        for(int j = 1; j <= lenY; j++){
            int cost = ((unsigned char)sx[i-1] == (unsigned char)sy[j-1]) ? 0 : 1;
            fwd[(size_t)i * stride + j] = sensMin3(fwd[(size_t)(i-1) * stride + j] + 1,fwd[(size_t)i * stride + j-1] + 1,fwd[(size_t)(i-1) * stride + j-1] + cost);
        }
}

/* Backward Levenshtein DP: bwd[i][j] = edit distance of sx[i..) vs sy[j..). */
void sensLevBackward(const char *sx, const char *sy, int *bwd, int stride){
    int lenX = (int)strlen(sx), lenY = (int)strlen(sy);
    for(int j = 0; j <= lenY; j++)
        bwd[(size_t)lenX * stride + j] = lenY - j;
    for(int i = lenX-1; i >= 0; i--){
        bwd[(size_t)i * stride + lenY] = lenX - i;
        for(int j = lenY-1; j >= 0; j--){
            int cost = ((unsigned char)sx[i] == (unsigned char)sy[j]) ? 0 : 1;
            bwd[(size_t)i * stride + j] = sensMin3(
                    bwd[(size_t)(i+1) * stride + j] + 1,
                    bwd[(size_t)i * stride + j+1] + 1,
                    bwd[(size_t)(i+1) * stride + j+1] + cost);
        }
    }
}

/* ------------------------------------------------------------------ */
/* banded level alignment: core DP and extraction                     */
/* ------------------------------------------------------------------ */

/*
 * Core DP: banded alignment of two sibling lists at one nesting level.
 * Always computes the level distance (band width = |B| - |A| + 1, so each
 * shorter-side node matches at most one longer-side node; the result adds
 * the weights of the unmatched longer-side nodes). When extractMode != 0 it
 * additionally extracts sensitivity data: leaf partners and structural marks
 * (extractMode 1, the top-level D0 pass, marks only cells on an optimal
 * alignment path), local-distance pair and weight records for
 * mutator_local.c (all modes), and recursion into same-type kind-2 pairs.
 * firstIsCurrent tells which argument side belongs to the current seed;
 * inheritedSlack carries the enclosing alignment's slack. Returns the level
 * distance or INT_INF on allocation/overflow failure.
 */
int sensProcessLevel(parsedTokenNode *firstHead, parsedTokenNode *secondHead, bool firstIsCurrent, SensContext *ctx, int extractMode, int inheritedSlack){
    if(firstHead == NULL || secondHead == NULL) return INT_INF;

    int firstSize = sensCountSiblings(firstHead);
    int secondSize = sensCountSiblings(secondHead);

    parsedTokenNode *aHead, *bHead;
    int sizeA, sizeB;
    bool aIsCurrent;
    if(firstSize <= secondSize){
        aHead = firstHead;
        sizeA = firstSize;
        bHead = secondHead;
        sizeB = secondSize;
        aIsCurrent = firstIsCurrent;
    } else {
        aHead = secondHead;
        sizeA = secondSize;
        bHead = firstHead;
        sizeB = firstSize;
        aIsCurrent = !firstIsCurrent;
    }

    parsedTokenNode **aArr = (parsedTokenNode**)calloc(sizeA, sizeof(parsedTokenNode*));
    parsedTokenNode **bArr = (parsedTokenNode**)calloc(sizeB, sizeof(parsedTokenNode*));
    if(aArr == NULL || bArr == NULL){
        free(aArr);
        free(bArr);
        return INT_INF;
    }
    { int i = 0; for(parsedTokenNode *p = aHead; p; p = p->nextNode) aArr[i++] = p; }
    { int i = 0; for(parsedTokenNode *p = bHead; p; p = p->nextNode) bArr[i++] = p; }

    long long sumB = 0;
    for(int j = 0; j < sizeB; j++)
        sumB += bArr[j]->size + bArr[j]->itemsNum;

    int bandWidth = sizeB - sizeA + 1;
    SensBand f = {0}, fwd = {0}, bwd = {0};
    if(!sensBandInit(&f, sizeA, bandWidth) ||
       !sensBandInit(&fwd, sizeA, bandWidth)){
        sensBandFree(&f);
        sensBandFree(&fwd);
        free(aArr);
        free(bArr);
        return INT_INF;
    }

    for(int i = 0; i < sizeA; i++){
        int firstJ = i;
        int lastJ = i + bandWidth - 1;
        for(int j = firstJ; j <= lastJ; j++){
            int value;
            if(!isParsedTokenSameType(aArr[i], bArr[j])){
                value = aArr[i]->size + bArr[j]->size +
                        aArr[i]->itemsNum + bArr[j]->itemsNum;
                sensBandSet(&f, i, j, value);
                continue;
            }
            if(aArr[i]->type->kind == 1){
                int dist = editDistance(aArr[i]->token, bArr[j]->token);
                if(dist < 0 || dist >= INT_INF){
                    sensBandSet(&f, i, j, INT_INF);
                    continue;
                }
                value = dist - bArr[j]->size - bArr[j]->itemsNum;
            } else {
                parsedTokenNode *firstNode = aArr[i];
                parsedTokenNode *secondNode = bArr[j];
                int dist;
                if(!sensDistCacheGet(
                        ctx, firstNode, secondNode, &dist)){
                    parsedTokenNode *firstChildren =
                            sensGetNormalizedChildView(
                                    ctx, firstNode, aIsCurrent);
                    parsedTokenNode *secondChildren =
                            sensGetNormalizedChildView(
                                    ctx, secondNode, !aIsCurrent);
                    dist = sensProcessLevel(
                            firstChildren,
                            secondChildren,
                            aIsCurrent,
                            ctx,
                            0,
                            0);
                    if(!sensDistCachePut(
                            ctx, firstNode, secondNode, dist))
                        ctx->allocationFailed = 1;
                }
                if(dist < 0 || dist >= INT_INF){
                    sensBandSet(&f, i, j, INT_INF);
                    continue;
                }
                value = dist - bArr[j]->size - bArr[j]->itemsNum;
            }
            sensBandSet(&f, i, j, value);
        }
    }

    for(int j = 0; j < bandWidth; j++)
        sensBandSet(&fwd, 0, j, sensBandGet(&f, 0, j));

    for(int i = 1; i < sizeA; i++){
        int minPrev = INT_INF;
        int lastJ = i + bandWidth - 1;
        for(int j = i; j <= lastJ; j++){
            int predecessor = sensBandGet(&fwd, i - 1, j - 1);
            if(predecessor < minPrev)
                minPrev = predecessor;
            int local = sensBandGet(&f, i, j);
            if(minPrev < INT_INF && local < INT_INF)
                sensBandSet(&fwd, i, j, minPrev + local);
        }
    }

    int minDp = INT_INF;
    for(int j = sizeA - 1; j < sizeA - 1 + bandWidth; j++){
        int value = sensBandGet(&fwd, sizeA - 1, j);
        if(value < minDp)
            minDp = value;
    }
    int dbg_nActive=0, dbg_nRecurse=0, dbg_nPartner=0, dbg_nStructMM=0, dbg_nStructUn=0;
    if(extractMode != 0 && ctx != NULL &&
       minDp < INT_INF && sizeA > 0){
        if(sensDbgOn) sensDbgDepth++;
        if(!sensBandInit(&bwd, sizeA, bandWidth)){
            sensBandFree(&f);
            sensBandFree(&fwd);
            free(aArr);
            free(bArr);
            if(sensDbgOn) sensDbgDepth--;
            return INT_INF;
        }

        for(int j = sizeA - 1; j < sizeA - 1 + bandWidth; j++)
            sensBandSet(&bwd, sizeA - 1, j,
                        sensBandGet(&f, sizeA - 1, j));

        for(int i = sizeA - 2; i >= 0; i--){
            int sufMin = INT_INF;
            int lastJ = i + bandWidth - 1;
            for(int j = lastJ; j >= i; j--){
                int successor = sensBandGet(&bwd, i + 1, j + 1);
                if(successor < sufMin)
                    sufMin = successor;
                int local = sensBandGet(&f, i, j);
                if(sufMin < INT_INF && local < INT_INF)
                    sensBandSet(&bwd, i, j, local + sufMin);
            }
        }

        for(int i = 0; i < sizeA; i++){
            int lastJ = i + bandWidth - 1;
            for(int j = i; j <= lastJ; j++){
                int forward = sensBandGet(&fwd, i, j);
                int backward = sensBandGet(&bwd, i, j);
                int local = sensBandGet(&f, i, j);
                if(forward >= INT_INF || backward >= INT_INF || local >= INT_INF)
                    continue;
                long long total = (long long)forward + backward - local;
                bool sameType = isParsedTokenSameType(aArr[i], bArr[j]);
                parsedTokenNode *currentNode =
                        aIsCurrent ? aArr[i] : bArr[j];
                parsedTokenNode *guideNode =
                        aIsCurrent ? bArr[j] : aArr[i];
                long long levelSlackValue = total - minDp;
                long long globalSlackValue =
                        (long long)inheritedSlack + levelSlackValue;
                int globalSlack =
                        globalSlackValue >= INT_INF
                        ? INT_INF
                        : (int)globalSlackValue;

                bool onOptimalPath = total == minDp;

                if(sameType && currentNode->type->kind == 2 &&
                   globalSlack < INT_INF){
                    long long pairDistanceValue =
                            (long long)local +
                            bArr[j]->size + bArr[j]->itemsNum;
                    if(pairDistanceValue >= 0 &&
                       pairDistanceValue < INT_INF){
                        mutatorLocalRecordPair(
                                currentNode->id,
                                guideNode,
                                globalSlack,
                                (int)pairDistanceValue);
                    }
                }
                else if(!sameType && globalSlack < INT_INF){
                    mutatorLocalRecordWeightSubtree(
                            currentNode,
                            globalSlack,
                            aIsCurrent ? 1 : 2);
                }

                if(sameType && aArr[i]->type->kind == 2 && globalSlack < INT_INF){
                    int childMode =
                            extractMode == 1 && onOptimalPath ? 1 : 2;
                    parsedTokenNode *firstChildren =
                            sensGetNormalizedChildView(
                                    ctx, aArr[i], aIsCurrent);
                    parsedTokenNode *secondChildren =
                            sensGetNormalizedChildView(
                                    ctx, bArr[j], !aIsCurrent);
                    int nestedDistance = sensProcessLevel(
                            firstChildren,
                            secondChildren,
                            aIsCurrent,
                            ctx,
                            childMode,
                            globalSlack);
                    if(nestedDistance >= INT_INF){
                        sensBandFree(&bwd);
                        sensBandFree(&f);
                        sensBandFree(&fwd);
                        free(aArr);
                        free(bArr);
                        if(sensDbgOn) sensDbgDepth--;
                        return INT_INF;
                    }
                    if(extractMode == 1 && onOptimalPath){
                        dbg_nActive++;
                        dbg_nRecurse++;
                    }
                    continue;
                }

                if(extractMode != 1 || !onOptimalPath)
                    continue;

                dbg_nActive++;
                if(sameType && aArr[i]->type->kind == 1){
                    dbg_nPartner++;
                    if(aIsCurrent)
                        sensAddPartner(ctx, aArr[i]->id, bArr[j]->id);
                    else
                        sensAddPartner(ctx, bArr[j]->id, aArr[i]->id);
                }
                else {
                    dbg_nStructMM++;
                    if(aIsCurrent)
                        sensMarkSubtreeStructural(ctx, aArr[i]);
                    else
                        sensMarkSubtreeStructural(ctx, bArr[j]);
                }
            }
        }


        sensBandMakePrefixMin(&fwd);
        sensBandMakeSuffixMin(&bwd);

        if(!aIsCurrent){
            for(int j = 0; j < sizeB; j++){
                int best = INT_INF;
                if(sizeA > 0 && j + 1 < sizeB){
                    int val = sensBandSuffixGet(&bwd, 0, j + 1);
                    if(val < best)
                        best = val;
                }
                if(sizeA > 0 && j >= 1){
                    int val = sensBandPrefixGet(&fwd, sizeA - 1, j - 1);
                    if(val < best)
                        best = val;
                }
                for(int k = 0; k < sizeA - 1; k++){
                    int left = (j >= 1) ? sensBandPrefixGet(&fwd, k, j - 1) : INT_INF;
                    int right = (j + 1 < sizeB) ? sensBandSuffixGet(&bwd, k + 1, j + 1) : INT_INF;
                    if(left < INT_INF && right < INT_INF){
                        long long val = (long long)left + (long long)right;
                        if(val < best) best = (int)val;
                    }
                }
                if(extractMode == 1 && best == minDp){
                    dbg_nStructUn++;
                    sensMarkSubtreeStructural(ctx, bArr[j]);
                }
                if(best < INT_INF){
                    long long globalSlackValue =
                            (long long)inheritedSlack + best - minDp;
                    int globalSlack =
                            globalSlackValue >= INT_INF
                            ? INT_INF
                            : (int)globalSlackValue;
                    if(globalSlack < INT_INF){
                        mutatorLocalRecordWeightSubtree(
                                bArr[j], globalSlack, 1);
                    }
                }
            }
        }

        if(sensDbgOn){
            fprintf(stderr, "[SDAG] d=%d aIsCur=%d sizeA=%d sizeB=%d minDp=%d active=%d recurse=%d partner=%d structMM=%d structUn=%d\n",
                    sensDbgDepth, (int)aIsCurrent, sizeA, sizeB, minDp, dbg_nActive, dbg_nRecurse, dbg_nPartner, dbg_nStructMM, dbg_nStructUn);
            sensDbgDepth--;
        }

        sensBandFree(&bwd);
    }

    sensBandFree(&f);
    sensBandFree(&fwd);
    free(aArr);
    free(bArr);

    long long result = (long long)minDp + sumB;
    if(minDp >= INT_INF || result >= INT_INF) return INT_INF;
    return (int)result;
}

/* ------------------------------------------------------------------ */
/* context lifecycle and introspection                                */
/* ------------------------------------------------------------------ */

/*
 * Builds the global sensitivity context for a (current, guide) pair:
 * deep-copies and normalizes both trees (parallelSelfNesting plus
 * level/depth/itemNum refresh), builds the id maps and the distance/view
 * caches, then runs the extract-mode DP pass that fills D0, leaf partners
 * and structural marks. The local-distance side is bracketed by
 * mutatorLocalBegin/Finish.
 */
void buildSensitivityContext(parsedTokenNode *cur, parsedTokenNode *guide){
    if(sensCtxBuilt || sensCtx.normCur || sensCtx.normGuide ||
       sensCtx.distCache || sensCtx.idToLeafIndex)
        freeSensitivityContext();
    memset(&sensCtx, 0, sizeof(SensContext));
    sensCtx.valid = 0;
    sensCtxBuilt = 0;

    parsedTokenNode *a = copyParsedTokenTree(cur);
    parsedTokenNode *b = copyParsedTokenTree(guide);
    if(a == NULL || b == NULL){
        if(a) sensFreeCopiedTreeList(a);
        if(b) sensFreeCopiedTreeList(b);
        return;
    }

    parallelSelfNesting(a);
    parallelSelfNesting(b);
    for(parsedTokenNode *p = a; p != NULL; p = p->nextNode){
        updateRelativeLevel(p);
        updateRelativeDepth(p);
        setParsedTokenItemNums(p);
    }
    for(parsedTokenNode *p = b; p != NULL; p = p->nextNode){
        updateRelativeLevel(p);
        updateRelativeDepth(p);
        setParsedTokenItemNums(p);
    }

    sensCtx.normCur = a;
    sensCtx.normGuide = b;

    int maxId = 0;
    maxId = sensFindMaxId(a, maxId);
    maxId = sensFindMaxId(b, maxId);
    if(maxId < 0 || maxId > INT_MAX - 2){
        freeSensitivityContext();
        return;
    }
    sensCtx.maxId = maxId;
    size_t mapCount = (size_t)maxId + 2;
    sensCtx.idToCurNode =
            (parsedTokenNode**)calloc(mapCount, sizeof(parsedTokenNode*));
    sensCtx.idToGuideNode =
            (parsedTokenNode**)calloc(mapCount, sizeof(parsedTokenNode*));
    sensCtx.idToLeafIndex = (int*)malloc(mapCount * sizeof(int));
    if(sensCtx.idToCurNode == NULL || sensCtx.idToGuideNode == NULL ||
       sensCtx.idToLeafIndex == NULL){
        freeSensitivityContext();
        return;
    }
    sensFillIdMap(a, sensCtx.idToCurNode, maxId);
    sensFillIdMap(b, sensCtx.idToGuideNode, maxId);

    for(int i = 0; i <= maxId + 1; i++) sensCtx.idToLeafIndex[i] = -1;
    size_t nodeCount = sensCountTreeNodes(a) + sensCountTreeNodes(b);
    if(!sensDistCacheInit(&sensCtx, nodeCount) ||
       !sensViewCacheInit(&sensCtx.curChildViews, nodeCount) ||
       !sensViewCacheInit(&sensCtx.guideChildViews, nodeCount)){
        freeSensitivityContext();
        return;
    }

    bool localStarted = mutatorLocalBegin(maxId);
    sensCtx.D0 = sensProcessLevel(a, b, 1, &sensCtx, 1, 0);

    sensCtx.valid = (sensCtx.D0 < INT_INF && !sensCtx.allocationFailed);
    mutatorLocalFinish(sensCtx.D0, sensCtx.valid && localStarted);
    sensCtxBuilt = 1;
}

/* Releases every resource owned by the global sensitivity context. */
void freeSensitivityContext(){
    if(sensCtx.leaves){
        for(int i = 0; i < sensCtx.leafCount; i++)
            free(sensCtx.leaves[i].partnerIds);
        free(sensCtx.leaves);
    }
    free(sensCtx.idToLeafIndex);
    free(sensCtx.idToCurNode);
    free(sensCtx.idToGuideNode);
    sensViewCacheFree(&sensCtx.curChildViews);
    sensViewCacheFree(&sensCtx.guideChildViews);
    free(sensCtx.distCache);
    mutatorLocalFree();
    if(sensCtx.normCur) sensFreeCopiedTreeList(sensCtx.normCur);
    if(sensCtx.normGuide) sensFreeCopiedTreeList(sensCtx.normGuide);
    memset(&sensCtx, 0, sizeof(SensContext));
    sensCtxBuilt = 0;
}

/*
 * Public entry: builds the sensitivity context for (cur, guide), enabling
 * stderr tracing when debug != 0. Returns 1 iff the context was built and
 * the D0 pass succeeded.
 */
bool mutatorSensitivityBuild(parsedTokenNode *cur, parsedTokenNode *guide, bool debug){
    sensDbgOn = debug;
    sensDbgDepth = 0;
    buildSensitivityContext(cur, guide);
    sensDbgOn = 0;
    return sensCtxBuilt && sensCtx.valid;
}

/* Frees the sensitivity context (safe when nothing is built). */
void mutatorSensitivityFree(void){
    freeSensitivityContext();
}

/*
 * Returns 1 iff a context is built, valid, and its origin distance D0 still
 * equals expectedDistance (guards against stale contexts).
 */
bool mutatorSensitivityContextValid(int expectedDistance){
    return sensCtxBuilt && sensCtx.valid && sensCtx.D0 == expectedDistance;
}

/*
 * Reports context counters (built/valid flags, D0, leaf count, maxId, leaves
 * with partners, structural leaves) into *stats; no-op when stats is NULL.
 */
void mutatorSensitivityGetStats(MutatorSensitivityStats *stats){
    if(stats == NULL)
        return;
    memset(stats, 0, sizeof(*stats));
    stats->built = sensCtxBuilt;
    stats->valid = sensCtx.valid;
    stats->distance = sensCtx.D0;
    stats->leafCount = sensCtx.leafCount;
    stats->maxId = sensCtx.maxId;
    for(int i = 0; i < sensCtx.leafCount; i++){
        if(sensCtx.leaves[i].partnerCount > 0)
            stats->withPartners++;
        if(sensCtx.leaves[i].structural)
            stats->structural++;
    }
}

/* Prints one leaf's partner list and structural flag to stderr (debug aid). */
void mutatorSensitivityDebugLeaf(int curId){
    if(!sensCtxBuilt){
        fprintf(stderr, "  [DBG] no ctx\n");
        return;
    }
    if(curId < 0 || curId > sensCtx.maxId){
        fprintf(stderr, "  [DBG] curId %d out of range (maxId=%d)\n",
                curId, sensCtx.maxId);
        return;
    }
    int idx = sensCtx.idToLeafIndex[curId];
    if(idx < 0){
        fprintf(stderr, "  [DBG] curId %d NOT in leaf index\n", curId);
        return;
    }
    LeafSens *leaf = &sensCtx.leaves[idx];
    fprintf(stderr, "  [DBG] curId %d partners=%d structural=%d",
            curId, leaf->partnerCount, (int)leaf->structural);
    for(int i = 0; i < leaf->partnerCount; i++)
        fprintf(stderr, " g%d", leaf->partnerIds[i]);
    fprintf(stderr, "\n");
}

/* ------------------------------------------------------------------ */
/* benefit bitmaps for byte operations                                */
/* ------------------------------------------------------------------ */

/* FNV-1a hash of a token string. */
size_t sensTokenHash(const char *token){
    size_t hash = (size_t)1469598103934665603ULL;
    while(*token != '\0'){
        hash ^= (unsigned char)*token++;
        hash *= (size_t)1099511628211ULL;
    }
    return hash;
}


/*
 * Inserts token into the open-addressing set table (capacity slots) and
 * reports whether it was already present; used to skip duplicate guide
 * partners that share the same token text.
 */
bool sensGuideTokenAlreadySeen(const char **table, size_t capacity, const char *token){
    if(table == NULL || capacity == 0 || token == NULL)
        return 0;

    size_t position = sensTokenHash(token) & (capacity - 1);
    while(table[position] != NULL){
        if(strcmp(table[position], token) == 0)
            return 1;
        position = (position + 1) & (capacity - 1);
    }
    table[position] = token;
    return 0;
}

/*
 * Fills the benefit bitmaps for current-side terminal node curId:
 *   delBen[p]            deleting byte p may reduce the distance;
 *   repBen[p*256 + c]    replacing byte p with c may reduce it;
 *   insBen[p*256 + c]    inserting byte c before p may reduce it
 *                        (p == tokenLen means appending).
 * Runs forward/backward Levenshtein tables against every distinct guide
 * partner token: an edit is beneficial when an optimal edit script of cost
 * d - 1 passes through it. Structural leaves mark every delete position
 * beneficial (whole-token deletion) and report *outStructural = 1. Returns
 * 0 on allocation failure, 1 otherwise (also when curId is unknown to the
 * context, in which case the bitmaps stay zeroed).
 */
bool sensComputeBeneficial(int curId, unsigned char *delBen, unsigned char *repBen, unsigned char *insBen, int tokenLen, bool *outStructural){

    *outStructural = 0;
    if(!sensCtxBuilt || curId < 0 || curId > sensCtx.maxId) return 1;
    int idx = sensCtx.idToLeafIndex[curId];
    if(idx < 0) return 1;

    LeafSens *leaf = &sensCtx.leaves[idx];

    if(leaf->structural){
        *outStructural = 1;
        for(int p = 0; p < tokenLen; p++) delBen[p] = 1;
    }

    if(sensCtx.idToCurNode[curId] == NULL) return 1;
    const char *sx = sensCtx.idToCurNode[curId]->token;
    if(sx == NULL) return 1;
    int lenX = tokenLen;

    const char **seenGuideTokens = NULL;
    size_t seenCapacity = 0;
    if(leaf->partnerCount > 1){
        size_t required = (size_t)leaf->partnerCount * 2;
        if(required / 2 == (size_t)leaf->partnerCount){
            seenCapacity = 8;
            while(seenCapacity < required &&
                  seenCapacity <= SIZE_MAX / 2)
                seenCapacity <<= 1;
            if(seenCapacity >= required)
                seenGuideTokens = (const char**)calloc(
                        seenCapacity, sizeof(const char*));
        }
    }

    for(int pi = 0; pi < leaf->partnerCount; pi++){
        int guideId = leaf->partnerIds[pi];
        if(guideId < 0 || guideId > sensCtx.maxId) continue;
        parsedTokenNode *gnode = sensCtx.idToGuideNode[guideId];
        if(gnode == NULL || gnode->token == NULL) continue;
        const char *sy = gnode->token;
        if(sensGuideTokenAlreadySeen(
                seenGuideTokens, seenCapacity, sy))
            continue;
        int lenY = (int)strlen(sy);
        if(lenY == 0 && lenX == 0) continue;

        int stride = lenY + 1;
        size_t levCells;
        if(!sensSizeProduct((size_t)lenX + 1, (size_t)stride, &levCells) ||
           levCells > SIZE_MAX / sizeof(int)){
            free(seenGuideTokens);
            return 0;
        }
        int *fwd = (int*)malloc(levCells * sizeof(int));
        int *bwd = (int*)malloc(levCells * sizeof(int));
        if(fwd == NULL || bwd == NULL){
            free(fwd);
            free(bwd);
            free(seenGuideTokens);
            return 0;
        }
        sensLevForward(sx, sy, fwd, stride);
        sensLevBackward(sx, sy, bwd, stride);
        int d = fwd[(size_t)lenX * stride + lenY];

        for(int p = 0; p < lenX; p++){
            int delCost = INT_INF;
            for(int j = 0; j <= lenY; j++){
                int val = fwd[(size_t)p * stride + j] +
                          bwd[(size_t)(p+1) * stride + j];
                if(val < delCost) delCost = val;
            }
            if(delCost == d - 1) delBen[p] = 1;

            for(int j = 0; j < lenY; j++){
                int val = fwd[(size_t)p * stride + j] +
                          bwd[(size_t)(p+1) * stride + j+1];
                if(val == d - 1){
                    unsigned char uc = (unsigned char)sy[j];
                    repBen[(size_t)p * 256 + uc] = 1;
                }
            }

            for(int j = 0; j < lenY; j++){
                int val = fwd[(size_t)p * stride + j] + bwd[(size_t)p * stride + j+1];
                if(val == d - 1){
                    unsigned char uc = (unsigned char)sy[j];
                    insBen[(size_t)p * 256 + uc] = 1;
                }
            }
        }

        int p = lenX;
        for(int j = 0; j < lenY; j++){
            int val = fwd[(size_t)p * stride + j] +
                      bwd[(size_t)p * stride + j+1];
            if(val == d - 1){
                unsigned char uc = (unsigned char)sy[j];
                insBen[(size_t)p * 256 + uc] = 1;
            }
        }

        free(fwd);
        free(bwd);
    }
    free(seenGuideTokens);
    return 1;
}

/* Thin public wrapper around sensComputeBeneficial(). */
bool mutatorSensitivityComputeBeneficial(
        int curId,
        unsigned char *delBen,
        unsigned char *repBen,
        unsigned char *insBen,
        int tokenLen,
        bool *outStructural){
    return sensComputeBeneficial(
            curId, delBen, repBen, insBen, tokenLen, outStructural);
}

/* ------------------------------------------------------------------ */
/* concrete operation construction                                    */
/* ------------------------------------------------------------------ */

/*
 * Builds the token string produced by one byte-level operation: OP_DELETE
 * removes byte opPos, OP_INSERT inserts opByte at opPos, OP_REPLACE
 * overwrites byte opPos with opByte. Returns a malloc'd string, or NULL when
 * the operation is out of range or would be a no-op.
 */
char *sensBuildTokenOperation(const char *token, int tokenLen, int opKind, int opPos, int opByte){
    if(token == NULL || tokenLen < 0)
        return NULL;

    if(opKind == OP_DELETE){
        if(opPos < 0 || opPos >= tokenLen)
            return NULL;
        char *result = (char*)malloc((size_t)tokenLen);
        if(result == NULL)
            return NULL;
        if(opPos > 0)
            memcpy(result, token, (size_t)opPos);
        if(opPos + 1 < tokenLen)
            memcpy(result + opPos, token + opPos + 1,
                   (size_t)(tokenLen - opPos - 1));
        result[tokenLen - 1] = '\0';
        return result;
    }

    if(opByte <= 0 || opByte >= 256)
        return NULL;

    if(opKind == OP_INSERT){
        if(opPos < 0 || opPos > tokenLen)
            return NULL;
        char *result = (char*)malloc((size_t)tokenLen + 2);
        if(result == NULL)
            return NULL;
        if(opPos > 0)
            memcpy(result, token, (size_t)opPos);
        result[opPos] = (char)(unsigned char)opByte;
        if(opPos < tokenLen)
            memcpy(result + opPos + 1, token + opPos,
                   (size_t)(tokenLen - opPos));
        result[tokenLen + 1] = '\0';
        return result;
    }

    if(opKind == OP_REPLACE){
        if(opPos < 0 || opPos >= tokenLen ||
           (unsigned char)token[opPos] == (unsigned char)opByte)
            return NULL;
        char *result = (char*)malloc((size_t)tokenLen + 1);
        if(result == NULL)
            return NULL;
        memcpy(result, token, (size_t)tokenLen + 1);
        result[opPos] = (char)(unsigned char)opByte;
        return result;
    }

    return NULL;
}

/*
 * Re-scans token with the separator walker and checks that it still resolves
 * to expectedType; rejects operations that would break the token's type.
 */
bool sensTokenHasExpectedType(const char *token, tokenTypeNode *expectedType){
    if(token == NULL || expectedType == NULL)
        return 0;
    struct stateNode *endState = NULL;
    if(!separatorWalkSingleToken(token, &endState))
        return 0;
    return separatorResolvedType(token, endState) == expectedType;
}

/*
 * Builds the operation and, if its result keeps the expected token type,
 * fills *outOperation and *outToken (caller frees the token). Returns 0 on
 * rejection or allocation failure.
 */
bool sensTryConcreteOperation(parsedTokenNode *node, int tokenLen, int opKind, int opPos,
                                int opByte, MutatorSensitivityOperation *outOperation, char **outToken){
    char *result = sensBuildTokenOperation(
            node->token, tokenLen, opKind, opPos, opByte);
    if(result == NULL)
        return 0;
    if(!sensTokenHasExpectedType(result, node->type->tokenType)){
        free(result);
        return 0;
    }

    outOperation->kind = (MutatorSensitivityOperationKind)opKind;
    outOperation->position = opPos;
    outOperation->byte = opByte;
    *outToken = result;
    return 1;
}

/*
 * Scans the benefit bitmaps in position order (delete first, then insert and
 * replace per byte value) and returns the first operation that survives the
 * type check; insertions at the end-of-token position are tried last.
 */
bool sensSelectConcreteOperation(parsedTokenNode *node, int tokenLen, const unsigned char *delBen, const unsigned char *repBen,
                                    const unsigned char *insBen, bool structural, MutatorSensitivityOperation *outOperation, char **outToken){

    for(int pos = 0; pos < tokenLen; pos++){
        if(structural || delBen[pos]){
            if(sensTryConcreteOperation(
                    node, tokenLen, OP_DELETE, pos, 0,
                    outOperation, outToken))
                return 1;
        }

        for(int byte = 1; byte < 256; byte++){
            if(insBen[(size_t)pos * 256 + byte]){
                if(sensTryConcreteOperation(
                        node, tokenLen, OP_INSERT, pos, byte,
                        outOperation, outToken))
                    return 1;
            }
            if(repBen[(size_t)pos * 256 + byte]){
                if(sensTryConcreteOperation(
                        node, tokenLen, OP_REPLACE, pos, byte,
                        outOperation, outToken))
                    return 1;
            }
        }
    }

    for(int byte = 1; byte < 256; byte++){
        if(insBen[(size_t)tokenLen * 256 + byte]){
            if(sensTryConcreteOperation(
                    node, tokenLen, OP_INSERT, tokenLen, byte,
                    outOperation, outToken))
                return 1;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* public token-operation API                                         */
/* ------------------------------------------------------------------ */

/*
 * Chooses the token operation for terminal node against the built context
 * (which must still match originDistance). Allocates the delBen/repBen/insBen
 * bitmaps, runs sensComputeBeneficial, then sensSelectConcreteOperation.
 * Returns MUTATOR_SENSITIVITY_OPERATION_FOUND with *outOperation and
 * *outToken set, MUTATOR_SENSITIVITY_NO_OPERATION when no beneficial edit
 * survives the type check, or MUTATOR_SENSITIVITY_UNAVAILABLE when the
 * node/context is unusable or allocation fails.
 */
MutatorSensitivityOperationResult mutatorSensitivityFindTokenOperation(parsedTokenNode *node, int originDistance, MutatorSensitivityOperation *outOperation, char **outToken){
    if(outToken != NULL)
        *outToken = NULL;
    if(node == NULL || node->type == NULL ||
       node->type->kind != 1 || node->type->tokenType == NULL ||
       node->token == NULL || outOperation == NULL || outToken == NULL)
        return MUTATOR_SENSITIVITY_UNAVAILABLE;

    int tokenLen = (int)strlen(node->token);
    if(tokenLen <= 0 || !mutatorSensitivityContextValid(originDistance))
        return MUTATOR_SENSITIVITY_UNAVAILABLE;

    size_t repCount;
    size_t insCount;
    if(!sensSizeProduct((size_t)tokenLen, 256, &repCount) ||
       !sensSizeProduct((size_t)tokenLen + 1, 256, &insCount))
        return MUTATOR_SENSITIVITY_UNAVAILABLE;

    unsigned char *delBen =
            (unsigned char*)calloc((size_t)tokenLen, sizeof(unsigned char));
    unsigned char *repBen =
            (unsigned char*)calloc(repCount, sizeof(unsigned char));
    unsigned char *insBen =
            (unsigned char*)calloc(insCount, sizeof(unsigned char));
    if(delBen == NULL || repBen == NULL || insBen == NULL){
        free(delBen);
        free(repBen);
        free(insBen);
        return MUTATOR_SENSITIVITY_UNAVAILABLE;
    }

    bool structural = 0;
    bool computed = sensComputeBeneficial(
            node->id, delBen, repBen, insBen, tokenLen, &structural);
    if(!computed){
        free(delBen);
        free(repBen);
        free(insBen);
        return MUTATOR_SENSITIVITY_UNAVAILABLE;
    }

    bool found = sensSelectConcreteOperation(
            node, tokenLen, delBen, repBen, insBen, structural,
            outOperation, outToken);
    free(delBen);
    free(repBen);
    free(insBen);
    return found
           ? MUTATOR_SENSITIVITY_OPERATION_FOUND
           : MUTATOR_SENSITIVITY_NO_OPERATION;
}

/*
 * Applies the chosen token operation in place on candidate->mutatorNode:
 * swaps in the mutated token, refreshes its size, and records the expected
 * post-mutation distance (originDistance - 1). Returns 0 when the context
 * cannot serve this node, 1 otherwise.
 */
bool mutatorSensitivityMutateToken(parsedTokenNode *node, mutator *candidate, int originDistance){
    if(node == NULL || candidate == NULL ||
       candidate->mutatorNode == NULL || node->token == NULL)
        return 0;

    MutatorSensitivityOperation operation;
    char *newToken = NULL;
    MutatorSensitivityOperationResult result =
            mutatorSensitivityFindTokenOperation(
                    node, originDistance, &operation, &newToken);
    if(result == MUTATOR_SENSITIVITY_UNAVAILABLE)
        return 0;

    if(result == MUTATOR_SENSITIVITY_OPERATION_FOUND){
        candidate->distance = originDistance - 1;
        free(candidate->mutatorNode->token);
        candidate->mutatorNode->token = newToken;
        candidate->mutatorNode->size = (int)strlen(newToken);
    }
    return 1;
}