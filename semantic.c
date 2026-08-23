/*
 * semantic.c -- static local-semantic rules for AFLMAE.
 *
 * The module is deliberately independent of Parser's recognition stack.  It
 * resolves a small rule package after the grammar is loaded, validates parsed
 * trees, supplies constrained minima to Mutator, and provides the semantic
 * path domain used by Generator.
 */

#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "constant.h"
#include "semantic.h"

#define SEMANTIC_FORMAT_VERSION 1
#define SEMANTIC_RULE_NAME "Semantic.rule"
#define SEMANTIC_WRAPPER_NAME "Outer.template"
#define SEMANTIC_MARKER "@@AFLMAE_SEED@@"
#define SEMANTIC_TEXT_MAX 1024
#define SEMANTIC_INF (INT_MAX / 4)

typedef struct {
    int id;
    char identify[64];
    char **keywords;
    int keywordsNum;
    int keywordsCap;
} SemanticTypeDef;

typedef struct {
    int loaded;
    SemanticTypeDef *types;
    int typesNum;

    SemanticPathSpec **roots;
    int rootsNum;
    SemanticPathSpec **allPaths;
    int allPathsNum;
    int allPathsCap;

    int *setMinLength;
    int *setMinTokens;
    int *setMinPathIndex;
    const SemanticPathSpec **setMinSpec;

    unsigned char *wrapperPrefix;
    size_t wrapperPrefixLen;
    unsigned char *wrapperSuffix;
    size_t wrapperSuffixLen;
    int wrapperLoaded;
} SemanticPackage;

static SemanticPackage g_sem;

/* ------------------------------------------------------------------ */
/* small utilities                                                     */
/* ------------------------------------------------------------------ */

static void semanticError(char *dst, size_t dstSize, const char *msg){
    if (dst && dstSize){
        snprintf(dst, dstSize, "%s", msg ? msg : "semantic error");
    }
}

static int parserSetIndex(const tokenPathSet *set){
    if (!set || !tokenPathSetArr || tokenPathSetsNum <= 0)
        return -1;
    ptrdiff_t d = set - tokenPathSetArr;
    if (d < 0 || d >= tokenPathSetsNum)
        return -1;
    return (int)d;
}

static tokenPathSet *findParserSetById(int id){
    for (int i = 0; i < tokenPathSetsNum; i++)
        if (tokenPathSetArr[i].id == id)
            return &tokenPathSetArr[i];
    return NULL;
}

static SemanticTypeDef *findSemanticType(int id){
    for (int i = 0; i < g_sem.typesNum; i++)
        if (g_sem.types[i].id == id)
            return &g_sem.types[i];
    return NULL;
}

static int pathVectorAppend(SemanticPathSpec *path){
    if (g_sem.allPathsNum >= g_sem.allPathsCap){
        int nc = g_sem.allPathsCap ? g_sem.allPathsCap * 2 : 16;
        SemanticPathSpec **np = (SemanticPathSpec**)realloc(
                g_sem.allPaths, sizeof(*np) * (size_t)nc);
        if (!np)
            return 0;
        g_sem.allPaths = np;
        g_sem.allPathsCap = nc;
    }
    g_sem.allPaths[g_sem.allPathsNum++] = path;
    return 1;
}

static int semanticRuleIdExists(int ruleId){
    for (int i = 0; i < g_sem.allPathsNum; i++)
        if (g_sem.allPaths[i]->ruleId == ruleId)
            return 1;
    return 0;
}

static int typeAddKeyword(SemanticTypeDef *type, const char *word){
    if (!type || !word || !*word)
        return 0;
    for (int i = 0; i < type->keywordsNum; i++)
        if (strcmp(type->keywords[i], word) == 0)
            return 1;
    if (type->keywordsNum >= type->keywordsCap){
        int nc = type->keywordsCap ? type->keywordsCap * 2 : 8;
        char **nw = (char**)realloc(type->keywords,
                                    sizeof(*nw) * (size_t)nc);
        if (!nw)
            return 0;
        type->keywords = nw;
        type->keywordsCap = nc;
    }
    type->keywords[type->keywordsNum] = strdup(word);
    if (!type->keywords[type->keywordsNum])
        return 0;
    type->keywordsNum++;
    return 1;
}

static int tokenTextMatchesType(const char *text, tokenTypeNode *required){
    tokenTypeNode *resolved;
    if (!text || !required)
        return 0;
    resolved = resolveSingleTokenType(text);
    return resolved && resolved->id == required->id;
}

static int semanticKeywordContains(int semanticTypeId,
                                   tokenTypeNode *required,
                                   const char *word){
    SemanticTypeDef *type = findSemanticType(semanticTypeId);
    if (!type || !required || !word)
        return 0;
    for (int i = 0; i < type->keywordsNum; i++)
        if (strcmp(type->keywords[i], word) == 0 &&
            tokenTextMatchesType(word, required))
            return 1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* package ownership                                                   */
/* ------------------------------------------------------------------ */

void semanticFree(void){
    for (int i = 0; i < g_sem.typesNum; i++){
        for (int j = 0; j < g_sem.types[i].keywordsNum; j++)
            free(g_sem.types[i].keywords[j]);
        free(g_sem.types[i].keywords);
    }
    free(g_sem.types);

    for (int i = 0; i < g_sem.allPathsNum; i++){
        SemanticPathSpec *p = g_sem.allPaths[i];
        if (!p) continue;
        for (int j = 0; j < p->constraintsNum; j++)
            free(p->constraints[j].exactString);
        free(p->constraints);
        free(p);
    }
    free(g_sem.roots);
    free(g_sem.allPaths);
    free(g_sem.setMinLength);
    free(g_sem.setMinTokens);
    free(g_sem.setMinPathIndex);
    free(g_sem.setMinSpec);
    free(g_sem.wrapperPrefix);
    free(g_sem.wrapperSuffix);
    memset(&g_sem, 0, sizeof(g_sem));
}

int semanticRulesEnabled(void){
    return g_sem.loaded && g_sem.rootsNum > 0;
}

int semanticWrapperEnabled(void){
    return g_sem.wrapperLoaded;
}

/* ------------------------------------------------------------------ */
/* rule file                                                           */
/* ------------------------------------------------------------------ */

static SemanticPathSpec *readSemanticPath(FILE *fin,
                                          int isRoot,
                                          int depth,
                                          int *ok){
    int ruleId, typeId, setId, pathIndex, constraintsNum;
    SemanticPathSpec *path;

    if (!ok || !*ok || depth >= MAX_NEST_DEPTH){
        if (ok) *ok = 0;
        return NULL;
    }
    if (fscanf(fin, "%d%d%d%d%d", &ruleId, &typeId, &setId,
               &pathIndex, &constraintsNum) != 5){
        *ok = 0;
        return NULL;
    }
    if (ruleId < 0 || semanticRuleIdExists(ruleId) || constraintsNum < 0 ||
        (isRoot && typeId < 0)){
        *ok = 0;
        return NULL;
    }

    tokenPathSet *set = findParserSetById(setId);
    if (!set || pathIndex < 0 || pathIndex >= set->tokenPathsNum){
        *ok = 0;
        return NULL;
    }

    path = (SemanticPathSpec*)calloc(1, sizeof(*path));
    if (!path){
        *ok = 0;
        return NULL;
    }
    path->ruleId = ruleId;
    path->semanticTypeId = typeId;
    path->isRoot = isRoot;
    path->tokenPathSet = set;
    path->tokenPath = &set->tokenPathArr[pathIndex];
    path->constraintsNum = constraintsNum;
    path->semanticMinLength = SEMANTIC_INF;
    path->semanticMinTokenCount = SEMANTIC_INF;
    if (constraintsNum){
        path->constraints = (SemanticSlotConstraint*)calloc(
                (size_t)constraintsNum, sizeof(*path->constraints));
        if (!path->constraints){
            free(path);
            *ok = 0;
            return NULL;
        }
    }
    if (!pathVectorAppend(path)){
        free(path->constraints);
        free(path);
        *ok = 0;
        return NULL;
    }

    for (int i = 0; i < constraintsNum; i++){
        int slotIndex;
        char kind[8];
        SemanticSlotConstraint *c = &path->constraints[i];
        if (fscanf(fin, "%d%7s", &slotIndex, kind) != 2 ||
            slotIndex < 0 || slotIndex >= path->tokenPath->num){
            *ok = 0;
            return path;
        }
        for (int j = 0; j < i; j++)
            if (path->constraints[j].slotIndex == slotIndex){
                *ok = 0;
                return path;
            }
        c->slotIndex = slotIndex;
        c->semanticTypeId = -1;
        c->semanticMinLength = SEMANTIC_INF;

        if (strcmp(kind, "S") == 0){
            char value[SEMANTIC_TEXT_MAX];
            if (fscanf(fin, "%1023s", value) != 1){
                *ok = 0;
                return path;
            }
            c->kind = SEM_SLOT_EXACT_STRING;
            c->exactString = strdup(value);
            if (!c->exactString){
                *ok = 0;
                return path;
            }
        }
        else if (strcmp(kind, "T") == 0){
            c->kind = SEM_SLOT_TYPE;
            if (fscanf(fin, "%d", &c->semanticTypeId) != 1){
                *ok = 0;
                return path;
            }
        }
        else if (strcmp(kind, "P") == 0){
            c->kind = SEM_SLOT_NESTED_PATH;
            c->nestedPath = readSemanticPath(fin, 0, depth + 1, ok);
            if (!*ok || !c->nestedPath)
                return path;
        }
        else{
            *ok = 0;
            return path;
        }
    }
    return path;
}

const SemanticSlotConstraint *semanticFindSlotConstraint(
        const SemanticPathSpec *path, int slotIndex){
    if (!path)
        return NULL;
    for (int i = 0; i < path->constraintsNum; i++)
        if (path->constraints[i].slotIndex == slotIndex)
            return &path->constraints[i];
    return NULL;
}

const SemanticPathSpec *semanticFindRootRule(tokenPathSet *set,
                                             int tokenPathIndex){
    /* Also used while the package is being resolved, before g_sem.loaded is
     * committed. */
    if (!set)
        return NULL;
    for (int i = 0; i < g_sem.rootsNum; i++){
        SemanticPathSpec *p = g_sem.roots[i];
        if (p->tokenPathSet == set &&
            p->tokenPath->tokenPathIndex == tokenPathIndex)
            return p;
    }
    return NULL;
}

static int validateRuleShapes(void){
    for (int i = 0; i < g_sem.allPathsNum; i++){
        SemanticPathSpec *p = g_sem.allPaths[i];
        if (p->semanticTypeId >= 0 && !findSemanticType(p->semanticTypeId)){
            fprintf(stderr, "[semantic] rule %d uses unknown type %d\n",
                    p->ruleId, p->semanticTypeId);
            return 0;
        }
        for (int j = 0; j < p->constraintsNum; j++){
            SemanticSlotConstraint *c = &p->constraints[j];
            tokenPathType *slot = &p->tokenPath->tokenArr[c->slotIndex];
            if (c->kind == SEM_SLOT_EXACT_STRING){
                if (slot->kind != 1 ||
                    !tokenTextMatchesType(c->exactString, slot->tokenType)){
                    fprintf(stderr,
                            "[semantic] rule %d slot %d has incompatible literal %s\n",
                            p->ruleId, c->slotIndex,
                            c->exactString ? c->exactString : "(null)");
                    return 0;
                }
            }
            else if (c->kind == SEM_SLOT_TYPE){
                if (!findSemanticType(c->semanticTypeId)){
                    fprintf(stderr,
                            "[semantic] rule %d slot %d uses unknown type %d\n",
                            p->ruleId, c->slotIndex, c->semanticTypeId);
                    return 0;
                }
                if (slot->kind == 1 &&
                    semanticCompatibleKeywordCount(c->semanticTypeId,
                                                   slot->tokenType) == 0){
                    fprintf(stderr,
                            "[semantic] rule %d slot %d has no compatible keyword\n",
                            p->ruleId, c->slotIndex);
                    return 0;
                }
            }
            else if (c->kind == SEM_SLOT_NESTED_PATH){
                if (slot->kind != 2 || !c->nestedPath ||
                    c->nestedPath->tokenPathSet != slot->nestedTokenType){
                    fprintf(stderr,
                            "[semantic] rule %d slot %d has incompatible nested path\n",
                            p->ruleId, c->slotIndex);
                    return 0;
                }
            }
        }
    }
    for (int i = 0; i < g_sem.rootsNum; i++)
        for (int j = i + 1; j < g_sem.rootsNum; j++)
            if (g_sem.roots[i]->tokenPathSet == g_sem.roots[j]->tokenPathSet &&
                g_sem.roots[i]->tokenPath->tokenPathIndex ==
                g_sem.roots[j]->tokenPath->tokenPathIndex){
                fprintf(stderr,
                        "[semantic] duplicate root binding for set %d path %d\n",
                        g_sem.roots[i]->tokenPathSet->id,
                        g_sem.roots[i]->tokenPath->tokenPathIndex);
                return 0;
            }
    return 1;
}

/* ------------------------------------------------------------------ */
/* constrained minima                                                  */
/* ------------------------------------------------------------------ */

int semanticCompatibleKeywordCount(int semanticTypeId,
                                   tokenTypeNode *tokenType){
    SemanticTypeDef *type = findSemanticType(semanticTypeId);
    int count = 0;
    if (!type || !tokenType)
        return 0;
    for (int i = 0; i < type->keywordsNum; i++)
        if (tokenTextMatchesType(type->keywords[i], tokenType))
            count++;
    return count;
}

const char *semanticCompatibleKeywordAt(int semanticTypeId,
                                        tokenTypeNode *tokenType,
                                        int compatibleIndex){
    SemanticTypeDef *type = findSemanticType(semanticTypeId);
    if (!type || !tokenType || compatibleIndex < 0)
        return NULL;
    for (int i = 0; i < type->keywordsNum; i++){
        if (!tokenTextMatchesType(type->keywords[i], tokenType))
            continue;
        if (compatibleIndex-- == 0)
            return type->keywords[i];
    }
    return NULL;
}

const char *semanticMinKeyword(int semanticTypeId,
                               tokenTypeNode *tokenType){
    const char *best = NULL;
    int n = semanticCompatibleKeywordCount(semanticTypeId, tokenType);
    for (int i = 0; i < n; i++){
        const char *w = semanticCompatibleKeywordAt(semanticTypeId,
                                                    tokenType, i);
        if (w && (!best || strlen(w) < strlen(best)))
            best = w;
    }
    return best;
}

static int minResolvedPathLengthForType(int semanticTypeId,
                                        tokenPathSet *set){
    int best = SEMANTIC_INF;
    for (int i = 0; i < g_sem.allPathsNum; i++){
        SemanticPathSpec *p = g_sem.allPaths[i];
        if (p->semanticTypeId == semanticTypeId &&
            p->tokenPathSet == set &&
            p->semanticMinLength < best)
            best = p->semanticMinLength;
    }
    return best;
}

static int minResolvedPathTokensForType(int semanticTypeId,
                                        tokenPathSet *set){
    int best = SEMANTIC_INF;
    for (int i = 0; i < g_sem.allPathsNum; i++){
        SemanticPathSpec *p = g_sem.allPaths[i];
        if (p->semanticTypeId == semanticTypeId &&
            p->tokenPathSet == set &&
            p->semanticMinTokenCount < best)
            best = p->semanticMinTokenCount;
    }
    return best;
}

static int semanticSlotMinLength(tokenPathType *slot,
                                 const SemanticSlotConstraint *c){
    if (!slot)
        return SEMANTIC_INF;
    if (!c){
        if (slot->kind == 1)
            return slot->tokenType && slot->tokenType->minLength >= 0
                ? slot->tokenType->minLength : SEMANTIC_INF;
        int si = parserSetIndex(slot->nestedTokenType);
        return si >= 0 ? g_sem.setMinLength[si] : SEMANTIC_INF;
    }
    if (c->kind == SEM_SLOT_EXACT_STRING)
        return c->exactString ? (int)strlen(c->exactString) : SEMANTIC_INF;
    if (c->kind == SEM_SLOT_NESTED_PATH)
        return c->nestedPath ? c->nestedPath->semanticMinLength
                             : SEMANTIC_INF;
    if (c->kind == SEM_SLOT_TYPE){
        if (slot->kind == 1){
            const char *w = semanticMinKeyword(c->semanticTypeId,
                                               slot->tokenType);
            return w ? (int)strlen(w) : SEMANTIC_INF;
        }
        return minResolvedPathLengthForType(c->semanticTypeId,
                                            slot->nestedTokenType);
    }
    return SEMANTIC_INF;
}

static int semanticSlotMinTokens(tokenPathType *slot,
                                 const SemanticSlotConstraint *c){
    if (!slot)
        return SEMANTIC_INF;
    if (!c){
        if (slot->kind == 1)
            return 1;
        int si = parserSetIndex(slot->nestedTokenType);
        return si >= 0 ? g_sem.setMinTokens[si] : SEMANTIC_INF;
    }
    if (c->kind == SEM_SLOT_EXACT_STRING)
        return 1;
    if (c->kind == SEM_SLOT_NESTED_PATH)
        return c->nestedPath ? c->nestedPath->semanticMinTokenCount
                             : SEMANTIC_INF;
    if (c->kind == SEM_SLOT_TYPE){
        if (slot->kind == 1)
            return semanticCompatibleKeywordCount(c->semanticTypeId,
                                                  slot->tokenType) > 0
                ? 1 : SEMANTIC_INF;
        return minResolvedPathTokensForType(c->semanticTypeId,
                                            slot->nestedTokenType);
    }
    return SEMANTIC_INF;
}

static int calculateSpecLength(SemanticPathSpec *spec){
    int total = 0;
    for (int i = 0; i < spec->tokenPath->num; i++){
        int v = semanticSlotMinLength(
                &spec->tokenPath->tokenArr[i],
                semanticFindSlotConstraint(spec, i));
        if (v >= SEMANTIC_INF || total > SEMANTIC_INF - v)
            return SEMANTIC_INF;
        total += v;
    }
    return total;
}

static int calculateSpecTokens(SemanticPathSpec *spec){
    int total = 0;
    for (int i = 0; i < spec->tokenPath->num; i++){
        int v = semanticSlotMinTokens(
                &spec->tokenPath->tokenArr[i],
                semanticFindSlotConstraint(spec, i));
        if (v >= SEMANTIC_INF || total > SEMANTIC_INF - v)
            return SEMANTIC_INF;
        total += v;
    }
    return total;
}

static int rawPathMinLength(tokenPath *path){
    int total = 0;
    for (int i = 0; i < path->num; i++){
        tokenPathType *slot = &path->tokenArr[i];
        int v;
        if (slot->kind == 1)
            v = slot->tokenType->minLength;
        else{
            int si = parserSetIndex(slot->nestedTokenType);
            v = si >= 0 ? g_sem.setMinLength[si] : SEMANTIC_INF;
        }
        if (v < 0 || v >= SEMANTIC_INF || total > SEMANTIC_INF - v)
            return SEMANTIC_INF;
        total += v;
    }
    return total;
}

static int rawPathMinTokens(tokenPath *path){
    int total = 0;
    for (int i = 0; i < path->num; i++){
        tokenPathType *slot = &path->tokenArr[i];
        int v;
        if (slot->kind == 1)
            v = 1;
        else{
            int si = parserSetIndex(slot->nestedTokenType);
            v = si >= 0 ? g_sem.setMinTokens[si] : SEMANTIC_INF;
        }
        if (v >= SEMANTIC_INF || total > SEMANTIC_INF - v)
            return SEMANTIC_INF;
        total += v;
    }
    return total;
}

static int solveSemanticMinima(void){
    int changed = 1;
    int rounds = 0;
    int roundCap = (g_sem.allPathsNum + tokenPathSetsNum + 4) * 16;

    g_sem.setMinLength = (int*)malloc(sizeof(int) * (size_t)tokenPathSetsNum);
    g_sem.setMinTokens = (int*)malloc(sizeof(int) * (size_t)tokenPathSetsNum);
    g_sem.setMinPathIndex = (int*)malloc(sizeof(int) * (size_t)tokenPathSetsNum);
    g_sem.setMinSpec = (const SemanticPathSpec**)calloc(
            (size_t)tokenPathSetsNum, sizeof(*g_sem.setMinSpec));
    if (!g_sem.setMinLength || !g_sem.setMinTokens ||
        !g_sem.setMinPathIndex || !g_sem.setMinSpec)
        return 0;

    for (int i = 0; i < tokenPathSetsNum; i++){
        g_sem.setMinLength[i] = SEMANTIC_INF;
        g_sem.setMinTokens[i] = SEMANTIC_INF;
        g_sem.setMinPathIndex[i] = -1;
    }

    while (changed && rounds++ < roundCap){
        changed = 0;
        for (int i = 0; i < g_sem.allPathsNum; i++){
            SemanticPathSpec *p = g_sem.allPaths[i];
            int len = calculateSpecLength(p);
            int tok = calculateSpecTokens(p);
            if (len < p->semanticMinLength){
                p->semanticMinLength = len;
                changed = 1;
            }
            if (tok < p->semanticMinTokenCount){
                p->semanticMinTokenCount = tok;
                changed = 1;
            }
        }

        for (int i = 0; i < tokenPathSetsNum; i++){
            tokenPathSet *set = &tokenPathSetArr[i];
            int bestLen = g_sem.setMinLength[i];
            int bestTok = g_sem.setMinTokens[i];
            int bestIndex = g_sem.setMinPathIndex[i];
            const SemanticPathSpec *bestSpec = g_sem.setMinSpec[i];
            for (int j = 0; j < set->tokenPathsNum; j++){
                const SemanticPathSpec *root = semanticFindRootRule(set, j);
                int len = root ? root->semanticMinLength
                               : rawPathMinLength(&set->tokenPathArr[j]);
                int tok = root ? root->semanticMinTokenCount
                               : rawPathMinTokens(&set->tokenPathArr[j]);
                if (len < bestLen){
                    bestLen = len;
                    bestIndex = j;
                    bestSpec = root;
                }
                if (tok < bestTok)
                    bestTok = tok;
            }
            if (bestLen < g_sem.setMinLength[i]){
                g_sem.setMinLength[i] = bestLen;
                g_sem.setMinPathIndex[i] = bestIndex;
                g_sem.setMinSpec[i] = bestSpec;
                changed = 1;
            }
            if (bestTok < g_sem.setMinTokens[i]){
                g_sem.setMinTokens[i] = bestTok;
                changed = 1;
            }
        }
    }

    for (int i = 0; i < g_sem.allPathsNum; i++){
        if (g_sem.allPaths[i]->semanticMinLength >= SEMANTIC_INF ||
            g_sem.allPaths[i]->semanticMinTokenCount >= SEMANTIC_INF){
            fprintf(stderr,
                    "[semantic] rule %d has no finite constrained instance\n",
                    g_sem.allPaths[i]->ruleId);
            return 0;
        }
    }
    return 1;
}

const SemanticPathSpec *semanticMinPathForType(int semanticTypeId,
                                               tokenPathSet *set){
    const SemanticPathSpec *best = NULL;
    for (int i = 0; i < g_sem.allPathsNum; i++){
        SemanticPathSpec *p = g_sem.allPaths[i];
        if (p->semanticTypeId != semanticTypeId || p->tokenPathSet != set)
            continue;
        if (!best || p->semanticMinLength < best->semanticMinLength)
            best = p;
    }
    return best;
}

int semanticEffectiveMinPath(tokenPathSet *set,
                             const SemanticPathSpec **semanticPath){
    int si = parserSetIndex(set);
    if (semanticPath)
        *semanticPath = NULL;
    if (!semanticRulesEnabled() || si < 0 ||
        !g_sem.setMinPathIndex || g_sem.setMinPathIndex[si] < 0)
        return set ? set->minPathIndex : -1;
    if (semanticPath)
        *semanticPath = g_sem.setMinSpec[si];
    return g_sem.setMinPathIndex[si];
}

/* ------------------------------------------------------------------ */
/* wrapper                                                             */
/* ------------------------------------------------------------------ */

static const unsigned char *findBytes(const unsigned char *hay,
                                      size_t hayLen,
                                      const unsigned char *needle,
                                      size_t needleLen){
    if (!hay || !needle || needleLen == 0 || hayLen < needleLen)
        return NULL;
    for (size_t i = 0; i + needleLen <= hayLen; i++)
        if (memcmp(hay + i, needle, needleLen) == 0)
            return hay + i;
    return NULL;
}

static int loadWrapper(const char *path){
    FILE *fin = fopen(path, "rb");
    if (!fin){
        if (errno == ENOENT)
            return 1;
        fprintf(stderr, "[semantic] cannot open wrapper %s\n", path);
        return 0;
    }
    if (fseek(fin, 0, SEEK_END) != 0){ fclose(fin); return 0; }
    long sz = ftell(fin);
    if (sz < 0 || fseek(fin, 0, SEEK_SET) != 0){ fclose(fin); return 0; }
    unsigned char *buf = (unsigned char*)malloc((size_t)sz + 1);
    if (!buf){ fclose(fin); return 0; }
    size_t got = fread(buf, 1, (size_t)sz, fin);
    fclose(fin);
    if (got != (size_t)sz){ free(buf); return 0; }

    const unsigned char *marker = (const unsigned char*)SEMANTIC_MARKER;
    size_t markerLen = strlen(SEMANTIC_MARKER);
    const unsigned char *first = findBytes(buf, got, marker, markerLen);
    if (!first || findBytes(first + markerLen,
                            got - (size_t)(first - buf) - markerLen,
                            marker, markerLen)){
        fprintf(stderr,
                "[semantic] Outer.template must contain exactly one %s\n",
                SEMANTIC_MARKER);
        free(buf);
        return 0;
    }
    g_sem.wrapperPrefixLen = (size_t)(first - buf);
    g_sem.wrapperSuffixLen = got - g_sem.wrapperPrefixLen - markerLen;
    if (g_sem.wrapperPrefixLen){
        g_sem.wrapperPrefix = (unsigned char*)malloc(g_sem.wrapperPrefixLen);
        if (!g_sem.wrapperPrefix){ free(buf); return 0; }
        memcpy(g_sem.wrapperPrefix, buf, g_sem.wrapperPrefixLen);
    }
    if (g_sem.wrapperSuffixLen){
        g_sem.wrapperSuffix = (unsigned char*)malloc(g_sem.wrapperSuffixLen);
        if (!g_sem.wrapperSuffix){ free(buf); return 0; }
        memcpy(g_sem.wrapperSuffix, first + markerLen,
               g_sem.wrapperSuffixLen);
    }
    free(buf);
    g_sem.wrapperLoaded = 1;
    return 1;
}

int semanticWritePrefix(FILE *out){
    if (!out || !g_sem.wrapperLoaded || g_sem.wrapperPrefixLen == 0)
        return 1;
    return fwrite(g_sem.wrapperPrefix, 1, g_sem.wrapperPrefixLen, out) ==
           g_sem.wrapperPrefixLen;
}

int semanticWriteSuffix(FILE *out){
    if (!out || !g_sem.wrapperLoaded || g_sem.wrapperSuffixLen == 0)
        return 1;
    return fwrite(g_sem.wrapperSuffix, 1, g_sem.wrapperSuffixLen, out) ==
           g_sem.wrapperSuffixLen;
}

int semanticLoadForSeedDir(const char *seedDir){
    char rulePath[1024];
    char wrapperPath[1024];
    FILE *fin;
    int version, ok = 1;

    semanticFree();
    if (!seedDir || !*seedDir)
        return 0;
    snprintf(rulePath, sizeof(rulePath), "%s/semantic/%s",
             seedDir, SEMANTIC_RULE_NAME);
    snprintf(wrapperPath, sizeof(wrapperPath), "%s/semantic/%s",
             seedDir, SEMANTIC_WRAPPER_NAME);

    fin = fopen(rulePath, "r");
    if (fin){
        int keywordSetNum, rootNum;
        if (fscanf(fin, "%d", &version) != 1 ||
            version != SEMANTIC_FORMAT_VERSION ||
            fscanf(fin, "%d", &g_sem.typesNum) != 1 ||
            g_sem.typesNum <= 0){
            ok = 0;
        }
        if (ok){
            g_sem.types = (SemanticTypeDef*)calloc(
                    (size_t)g_sem.typesNum, sizeof(*g_sem.types));
            if (!g_sem.types) ok = 0;
        }
        for (int i = 0; ok && i < g_sem.typesNum; i++){
            if (fscanf(fin, "%d%63s", &g_sem.types[i].id,
                       g_sem.types[i].identify) != 2){
                ok = 0; break;
            }
            for (int j = 0; j < i; j++)
                if (g_sem.types[j].id == g_sem.types[i].id ||
                    strcmp(g_sem.types[j].identify,
                           g_sem.types[i].identify) == 0)
                    ok = 0;
        }

        if (ok && (fscanf(fin, "%d", &keywordSetNum) != 1 ||
                   keywordSetNum < 0))
            ok = 0;
        int *keywordSetIds = ok && keywordSetNum
            ? (int*)malloc(sizeof(int) * (size_t)keywordSetNum) : NULL;
        if (ok && keywordSetNum && !keywordSetIds)
            ok = 0;
        for (int i = 0; ok && i < keywordSetNum; i++){
            int setId, typeId, words;
            if (fscanf(fin, "%d%d%d", &setId, &typeId, &words) != 3 ||
                words < 0){ ok = 0; break; }
            for (int j = 0; j < i; j++)
                if (keywordSetIds[j] == setId)
                    ok = 0;
            keywordSetIds[i] = setId;
            SemanticTypeDef *type = findSemanticType(typeId);
            if (!type){ ok = 0; break; }
            for (int j = 0; ok && j < words; j++){
                char word[SEMANTIC_TEXT_MAX];
                if (fscanf(fin, "%1023s", word) != 1 ||
                    !resolveSingleTokenType(word) ||
                    !typeAddKeyword(type, word))
                    ok = 0;
            }
        }
        free(keywordSetIds);

        if (ok && (fscanf(fin, "%d", &rootNum) != 1 || rootNum <= 0))
            ok = 0;
        if (ok){
            g_sem.roots = (SemanticPathSpec**)calloc(
                    (size_t)rootNum, sizeof(*g_sem.roots));
            if (!g_sem.roots) ok = 0;
        }
        for (int i = 0; ok && i < rootNum; i++){
            SemanticPathSpec *root = readSemanticPath(fin, 1, 0, &ok);
            if (!ok || !root) break;
            g_sem.roots[g_sem.rootsNum++] = root;
        }
        if (ok){
            char trailing[2];
            if (fscanf(fin, "%1s", trailing) == 1)
                ok = 0;
        }
        fclose(fin);

        if (!ok || !validateRuleShapes() || !solveSemanticMinima()){
            fprintf(stderr, "[semantic] invalid rule package: %s\n", rulePath);
            semanticFree();
            return -1;
        }
        g_sem.loaded = 1;
        fprintf(stderr,
                "[semantic] loaded types=%d paths=%d roots=%d from %s\n",
                g_sem.typesNum, g_sem.allPathsNum, g_sem.rootsNum, rulePath);
    }
    else if (errno != ENOENT){
        fprintf(stderr, "[semantic] cannot open %s\n", rulePath);
        return -1;
    }

    if (!loadWrapper(wrapperPath)){
        semanticFree();
        return -1;
    }
    if (g_sem.wrapperLoaded)
        fprintf(stderr, "[semantic] loaded execution wrapper from %s\n",
                wrapperPath);
    return 0;
}

/* ------------------------------------------------------------------ */
/* tree matching and side bindings                                    */
/* ------------------------------------------------------------------ */

static int pathMatchesNode(const SemanticPathSpec *spec,
                           parsedTokenNode *node,
                           int depth);

static const SemanticPathSpec *typedPathMatchingNode(int semanticTypeId,
                                                      parsedTokenNode *node,
                                                      int depth){
    if (!node || !node->type || node->type->kind != 2)
        return NULL;
    for (int i = 0; i < g_sem.allPathsNum; i++){
        SemanticPathSpec *p = g_sem.allPaths[i];
        if (p->semanticTypeId == semanticTypeId &&
            p->tokenPathSet == node->type->nestedTokenType &&
            p->tokenPath == node->type->nestedTokenPath &&
            pathMatchesNode(p, node, depth + 1))
            return p;
    }
    return NULL;
}

static int constraintMatchesNode(const SemanticSlotConstraint *c,
                                 tokenPathType *slot,
                                 parsedTokenNode *node,
                                 int depth){
    if (!c)
        return 1;
    if (!slot || !node || !node->type || !isTypeEqual(node->type, slot))
        return 0;
    if (c->kind == SEM_SLOT_EXACT_STRING)
        return slot->kind == 1 && node->token &&
               strcmp(node->token, c->exactString) == 0;
    if (c->kind == SEM_SLOT_TYPE){
        if (slot->kind == 1)
            return node->token && semanticKeywordContains(
                    c->semanticTypeId, slot->tokenType, node->token);
        return typedPathMatchingNode(c->semanticTypeId, node, depth) != NULL;
    }
    if (c->kind == SEM_SLOT_NESTED_PATH)
        return slot->kind == 2 && c->nestedPath &&
               pathMatchesNode(c->nestedPath, node, depth + 1);
    return 0;
}

static int pathMatchesNode(const SemanticPathSpec *spec,
                           parsedTokenNode *node,
                           int depth){
    if (!spec || !node || !node->type || node->type->kind != 2 ||
        depth >= MAX_NEST_DEPTH ||
        node->type->nestedTokenType != spec->tokenPathSet ||
        node->type->nestedTokenPath != spec->tokenPath)
        return 0;

    parsedTokenNode *child = node->nextLayer;
    for (int i = 0; i < spec->tokenPath->num; i++){
        tokenPathType *slot = &spec->tokenPath->tokenArr[i];
        const SemanticSlotConstraint *c =
            semanticFindSlotConstraint(spec, i);
        int count = 0;
        while (child && isTypeEqual(child->type, slot) &&
               (slot->multiple || count == 0)){
            if (!constraintMatchesNode(c, slot, child, depth + 1))
                return 0;
            count++;
            child = child->nextNode;
            if (!slot->multiple)
                break;
        }
        if (count == 0)
            return 0;
    }
    return child == NULL;
}

int semanticNodeSatisfiesConstraint(
        parsedTokenNode *node,
        tokenPathType *grammarSlot,
        const SemanticSlotConstraint *constraint){
    if (!node || !grammarSlot || !isTypeEqual(node->type, grammarSlot))
        return 0;
    return constraintMatchesNode(constraint, grammarSlot, node, 0);
}

int semanticPathMatchesNode(const SemanticPathSpec *path,
                            parsedTokenNode *node){
    return pathMatchesNode(path, node, 0);
}

static int maxNodeId(parsedTokenNode *node){
    int best = 0;
    for (parsedTokenNode *p = node; p; p = p->nextNode){
        if (p->id > best) best = p->id;
        int sub = maxNodeId(p->nextLayer);
        if (sub > best) best = sub;
    }
    return best;
}

static int scanBindingNode(parsedTokenNode *node,
                           SemanticBindingTable *table,
                           int inheritedOuter,
                           char *error,
                           size_t errorSize);

static int bindPathNode(parsedTokenNode *node,
                        const SemanticPathSpec *spec,
                        SemanticBindKind pathKind,
                        const SemanticSlotConstraint *ownerConstraint,
                        tokenPathType *ownerSlot,
                        int outerBoundary,
                        int isBoundary,
                        SemanticBindingTable *table,
                        char *error,
                        size_t errorSize){
    if (!pathMatchesNode(spec, node, 0)){
        char msg[256];
        snprintf(msg, sizeof(msg),
                 "rule %d does not match parsed node %d", spec->ruleId,
                 node ? node->id : -1);
        semanticError(error, errorSize, msg);
        return 0;
    }
    if (node->id < 0 || node->id >= table->capacity){
        semanticError(error, errorSize, "parsed node id out of binding range");
        return 0;
    }
    SemanticNodeBinding *nb = &table->byNodeId[node->id];
    nb->kind = pathKind;
    nb->pathSpec = spec;
    nb->slotConstraint = ownerConstraint;
    nb->grammarSlot = ownerSlot;
    nb->requiredTypeId = ownerConstraint && ownerConstraint->kind == SEM_SLOT_TYPE
        ? ownerConstraint->semanticTypeId : spec->semanticTypeId;
    nb->outerBoundaryId = outerBoundary;
    nb->isBoundary = isBoundary;

    parsedTokenNode *child = node->nextLayer;
    for (int i = 0; i < spec->tokenPath->num; i++){
        tokenPathType *slot = &spec->tokenPath->tokenArr[i];
        const SemanticSlotConstraint *c =
            semanticFindSlotConstraint(spec, i);
        int count = 0;
        while (child && isTypeEqual(child->type, slot) &&
               (slot->multiple || count == 0)){
            if (c){
                SemanticNodeBinding *cb = &table->byNodeId[child->id];
                cb->slotConstraint = c;
                cb->grammarSlot = slot;
                cb->outerBoundaryId = outerBoundary;
                if (slot->kind == 1){
                    cb->kind = c->kind == SEM_SLOT_EXACT_STRING
                        ? SEM_BIND_EXACT_STRING : SEM_BIND_TYPE_TERMINAL;
                    cb->requiredTypeId = c->semanticTypeId;
                }
                else if (c->kind == SEM_SLOT_NESTED_PATH){
                    if (!bindPathNode(child, c->nestedPath,
                                      SEM_BIND_EXACT_PATH, c, slot,
                                      outerBoundary, 0, table,
                                      error, errorSize))
                        return 0;
                }
                else if (c->kind == SEM_SLOT_TYPE){
                    const SemanticPathSpec *chosen = typedPathMatchingNode(
                            c->semanticTypeId, child, 0);
                    if (!chosen || !bindPathNode(child, chosen,
                                                SEM_BIND_TYPE_PATH, c, slot,
                                                outerBoundary, 0, table,
                                                error, errorSize))
                        return 0;
                }
                else{
                    semanticError(error, errorSize,
                                  "invalid nonterminal semantic constraint");
                    return 0;
                }
            }
            else if (!scanBindingNode(child, table, outerBoundary,
                                      error, errorSize)){
                return 0;
            }
            count++;
            child = child->nextNode;
            if (!slot->multiple)
                break;
        }
    }
    return 1;
}

static int scanBindingNode(parsedTokenNode *node,
                           SemanticBindingTable *table,
                           int inheritedOuter,
                           char *error,
                           size_t errorSize){
    (void)inheritedOuter;
    if (!node)
        return 1;
    if (node->type && node->type->kind == 2 &&
        node->type->nestedTokenPath){
        const SemanticPathSpec *root = semanticFindRootRule(
                node->type->nestedTokenType,
                node->type->nestedTokenPath->tokenPathIndex);
        if (root){
            return bindPathNode(node, root, SEM_BIND_ROOT_PATH,
                                NULL, NULL, node->id, 1,
                                table, error, errorSize);
        }
    }
    for (parsedTokenNode *child = node->nextLayer;
         child; child = child->nextNode)
        if (!scanBindingNode(child, table, 0, error, errorSize))
            return 0;
    return 1;
}

static int setProtectedCounts(parsedTokenNode *node,
                              SemanticBindingTable *table){
    if (!node)
        return 0;
    int count = 0;
    SemanticNodeBinding *b = node->id >= 0 && node->id < table->capacity
        ? &table->byNodeId[node->id] : NULL;
    if (b && b->isBoundary)
        count++;
    for (parsedTokenNode *child = node->nextLayer;
         child; child = child->nextNode)
        count += setProtectedCounts(child, table);
    if (b)
        b->protectedBoundaryCount = count;
    return count;
}

SemanticBindingTable *semanticBuildBindings(parsedTokenNode *tree,
                                            int *valid,
                                            char *error,
                                            size_t errorSize){
    if (valid) *valid = 1;
    if (error && errorSize) error[0] = '\0';
    if (!semanticRulesEnabled() || !tree)
        return NULL;

    int maxId = maxNodeId(tree);
    SemanticBindingTable *table = (SemanticBindingTable*)calloc(
            1, sizeof(*table));
    if (!table){
        if (valid) *valid = 0;
        semanticError(error, errorSize, "binding allocation failed");
        return NULL;
    }
    table->capacity = maxId + 1;
    table->byNodeId = (SemanticNodeBinding*)calloc(
            (size_t)table->capacity, sizeof(*table->byNodeId));
    if (!table->byNodeId){
        free(table);
        if (valid) *valid = 0;
        semanticError(error, errorSize, "binding allocation failed");
        return NULL;
    }

    for (parsedTokenNode *root = tree; root; root = root->nextNode){
        if (!scanBindingNode(root, table, 0, error, errorSize)){
            if (valid) *valid = 0;
            semanticFreeBindings(table);
            return NULL;
        }
    }
    for (parsedTokenNode *root = tree; root; root = root->nextNode)
        setProtectedCounts(root, table);
    return table;
}

int semanticValidateTree(parsedTokenNode *tree,
                         char *error,
                         size_t errorSize){
    int valid = 1;
    SemanticBindingTable *table = semanticBuildBindings(
            tree, &valid, error, errorSize);
    semanticFreeBindings(table);
    return valid;
}

void semanticFreeBindings(SemanticBindingTable *table){
    if (!table) return;
    free(table->byNodeId);
    free(table);
}

const SemanticNodeBinding *semanticBindingFor(
        const SemanticBindingTable *table,
        const parsedTokenNode *node){
    if (!table || !node || node->id < 0 || node->id >= table->capacity)
        return NULL;
    const SemanticNodeBinding *b = &table->byNodeId[node->id];
    return b->kind == SEM_BIND_NONE && !b->isBoundary &&
           b->protectedBoundaryCount == 0 ? NULL : b;
}

int semanticProtectedBoundaryCount(const SemanticBindingTable *table,
                                   const parsedTokenNode *node){
    const SemanticNodeBinding *b = semanticBindingFor(table, node);
    return b ? b->protectedBoundaryCount : 0;
}

/* ------------------------------------------------------------------ */
/* semantic path candidate domains                                    */
/* ------------------------------------------------------------------ */

static int candidateMatchesBinding(const SemanticNodeBinding *binding,
                                   tokenPathSet *requiredSet,
                                   const SemanticPathSpec *p){
    if (!binding || !p || p->tokenPathSet != requiredSet)
        return 0;
    if (binding->kind == SEM_BIND_EXACT_PATH)
        return p == binding->pathSpec;
    if (binding->kind == SEM_BIND_TYPE_PATH)
        return p->semanticTypeId == binding->requiredTypeId;
    if (binding->kind == SEM_BIND_ROOT_PATH)
        return p->isRoot && binding->pathSpec &&
               p->semanticTypeId == binding->pathSpec->semanticTypeId;
    return 0;
}

int semanticPathCandidateCount(const SemanticNodeBinding *binding,
                               tokenPathSet *requiredSet){
    int n = 0;
    if (!binding || !requiredSet)
        return 0;
    for (int i = 0; i < g_sem.allPathsNum; i++)
        if (candidateMatchesBinding(binding, requiredSet,
                                    g_sem.allPaths[i]))
            n++;
    return n;
}

const SemanticPathSpec *semanticPathCandidateAt(
        const SemanticNodeBinding *binding,
        tokenPathSet *requiredSet,
        int candidateIndex){
    if (!binding || !requiredSet || candidateIndex < 0)
        return NULL;
    for (int i = 0; i < g_sem.allPathsNum; i++){
        SemanticPathSpec *p = g_sem.allPaths[i];
        if (!candidateMatchesBinding(binding, requiredSet, p))
            continue;
        if (candidateIndex-- == 0)
            return p;
    }
    return NULL;
}

int semanticConstraintAllowsPath(const SemanticSlotConstraint *constraint,
                                 const SemanticPathSpec *path){
    if (!path)
        return 0;
    if (!constraint)
        return 1;
    if (constraint->kind == SEM_SLOT_NESTED_PATH)
        return constraint->nestedPath == path;
    if (constraint->kind == SEM_SLOT_TYPE)
        return path->semanticTypeId == constraint->semanticTypeId;
    return 0;
}

/* ------------------------------------------------------------------ */
/* exact-token semantic Generator                                    */
/* ------------------------------------------------------------------ */

/*
 * Generator's ordinary trie walk is intentionally left untouched.  When a
 * semantic package is active, this independent walker works on complete
 * tokenPath objects.  Its memo tables answer an exact question -- whether a
 * set or semantic path can emit exactly N lexical tokens -- so a constrained
 * path never has to be generated speculatively and then truncated.
 */
typedef struct {
    int cap;
    signed char *setMemo;   /* [tokenPathSetsNum][cap + 1] */
    signed char *specMemo;  /* [allPathsNum][cap + 1] */

    token *tokens;
    int tokenCount;
    int tokenCapacity;
} SemanticGenContext;

enum {
    SEM_MEMO_UNKNOWN = 0,
    SEM_MEMO_VISITING = 1,
    SEM_MEMO_FALSE = 2,
    SEM_MEMO_TRUE = 3
};

static size_t semanticUniformIndex(size_t count){
    const uint64_t range = (uint64_t)RAND_MAX + 1u;
    uint64_t limit, value;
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

static int semanticPathIndex(const SemanticPathSpec *spec){
    if (!spec)
        return -1;
    for (int i = 0; i < g_sem.allPathsNum; i++)
        if (g_sem.allPaths[i] == spec)
            return i;
    return -1;
}

static signed char *semanticSetMemoCell(SemanticGenContext *ctx,
                                        tokenPathSet *set,
                                        int tokenCount){
    int si = parserSetIndex(set);
    if (!ctx || si < 0 || tokenCount < 0 || tokenCount > ctx->cap)
        return NULL;
    return &ctx->setMemo[(size_t)si * (size_t)(ctx->cap + 1) +
                         (size_t)tokenCount];
}

static signed char *semanticSpecMemoCell(SemanticGenContext *ctx,
                                         const SemanticPathSpec *spec,
                                         int tokenCount){
    int pi = semanticPathIndex(spec);
    if (!ctx || pi < 0 || tokenCount < 0 || tokenCount > ctx->cap)
        return NULL;
    return &ctx->specMemo[(size_t)pi * (size_t)(ctx->cap + 1) +
                          (size_t)tokenCount];
}

static int semanticCanSet(SemanticGenContext *ctx,
                          tokenPathSet *set,
                          int tokenCount,
                          int depth);
static int semanticCanSpec(SemanticGenContext *ctx,
                           const SemanticPathSpec *spec,
                           int tokenCount,
                           int depth);

static int semanticCanBaseSlot(SemanticGenContext *ctx,
                               tokenPathType *slot,
                               const SemanticSlotConstraint *constraint,
                               int tokenCount,
                               int depth){
    if (!ctx || !slot || tokenCount < 0 || depth >= MAX_NEST_DEPTH)
        return 0;

    if (slot->kind == 1){
        if (tokenCount != 1 || !slot->tokenType)
            return 0;
        if (!constraint)
            return 1;
        if (constraint->kind == SEM_SLOT_EXACT_STRING)
            return constraint->exactString != NULL;
        if (constraint->kind == SEM_SLOT_TYPE)
            return semanticCompatibleKeywordCount(
                    constraint->semanticTypeId, slot->tokenType) > 0;
        return 0;
    }

    if (slot->kind != 2 || !slot->nestedTokenType)
        return 0;
    if (!constraint)
        return semanticCanSet(ctx, slot->nestedTokenType, tokenCount,
                              depth + 1);
    if (constraint->kind == SEM_SLOT_NESTED_PATH)
        return constraint->nestedPath &&
               constraint->nestedPath->tokenPathSet == slot->nestedTokenType &&
               semanticCanSpec(ctx, constraint->nestedPath, tokenCount,
                               depth + 1);
    if (constraint->kind == SEM_SLOT_TYPE){
        for (int i = 0; i < g_sem.allPathsNum; i++){
            SemanticPathSpec *candidate = g_sem.allPaths[i];
            if (candidate->semanticTypeId == constraint->semanticTypeId &&
                candidate->tokenPathSet == slot->nestedTokenType &&
                semanticCanSpec(ctx, candidate, tokenCount, depth + 1))
                return 1;
        }
    }
    return 0;
}

typedef struct {
    SemanticGenContext *ctx;
    tokenPath *path;
    const SemanticPathSpec *spec;
    signed char *memo;
    signed char *slotMemo;
    unsigned char *slotReady;
    int width;
    int limit;
    int depth;
} SemanticSequenceQuery;

static int semanticQueryCanSlot(SemanticSequenceQuery *query,
                                int slotIndex,
                                int tokenCount){
    if (!query || slotIndex < 0 || slotIndex >= query->path->num ||
        tokenCount < 0 || tokenCount > query->ctx->cap)
        return 0;
    tokenPathType *slot = &query->path->tokenArr[slotIndex];
    const SemanticSlotConstraint *constraint =
        semanticFindSlotConstraint(query->spec, slotIndex);
    signed char *row = &query->slotMemo[(size_t)slotIndex *
                                        (size_t)query->width];
    if (!query->slotReady[slotIndex]){
        unsigned char *base = (unsigned char*)calloc(
                (size_t)query->width, 1);
        if (!base)
            return 0;
        for (int n = 1; n <= query->limit; n++)
            base[n] = (unsigned char)semanticCanBaseSlot(
                    query->ctx, slot, constraint, n, query->depth);
        row[0] = SEM_MEMO_FALSE;
        for (int total = 1; total <= query->limit; total++){
            int possible = 0;
            if (!slot->multiple){
                possible = base[total] != 0;
            }
            else{
                for (int one = 1; one <= total; one++){
                    if (base[one] &&
                        (one == total ||
                         row[total - one] == SEM_MEMO_TRUE)){
                        possible = 1;
                        break;
                    }
                }
            }
            row[total] = possible ? SEM_MEMO_TRUE : SEM_MEMO_FALSE;
        }
        free(base);
        query->slotReady[slotIndex] = 1;
    }
    return row[tokenCount] == SEM_MEMO_TRUE;
}

static int semanticCanSequenceAt(SemanticSequenceQuery *query,
                                 int slotIndex,
                                 int tokenCount){
    if (!query || tokenCount < 0 || tokenCount > query->ctx->cap)
        return 0;
    if (slotIndex >= query->path->num)
        return tokenCount == 0;

    signed char *cell = &query->memo[(size_t)slotIndex *
                                     (size_t)query->width +
                                     (size_t)tokenCount];
    if (*cell == SEM_MEMO_TRUE)
        return 1;
    if (*cell == SEM_MEMO_FALSE || *cell == SEM_MEMO_VISITING)
        return 0;
    *cell = SEM_MEMO_VISITING;

    for (int used = 1; used <= tokenCount; used++){
        if (semanticQueryCanSlot(query, slotIndex, used) &&
            semanticCanSequenceAt(query, slotIndex + 1,
                                  tokenCount - used)){
            *cell = SEM_MEMO_TRUE;
            return 1;
        }
    }
    *cell = SEM_MEMO_FALSE;
    return 0;
}

static int semanticCanPathSequence(SemanticGenContext *ctx,
                                   tokenPath *path,
                                   const SemanticPathSpec *spec,
                                   int tokenCount,
                                   int depth){
    if (!ctx || !path || tokenCount < 0 || tokenCount > ctx->cap ||
        depth >= MAX_NEST_DEPTH)
        return 0;
    if (path->num == 0)
        return tokenCount == 0;

    SemanticSequenceQuery query;
    memset(&query, 0, sizeof(query));
    query.ctx = ctx;
    query.path = path;
    query.spec = spec;
    query.width = ctx->cap + 1;
    query.limit = tokenCount;
    query.depth = depth;
    query.memo = (signed char*)calloc(
            (size_t)path->num * (size_t)query.width, 1);
    query.slotMemo = (signed char*)calloc(
            (size_t)path->num * (size_t)query.width, 1);
    query.slotReady = (unsigned char*)calloc((size_t)path->num, 1);
    if (!query.memo || !query.slotMemo || !query.slotReady){
        free(query.memo);
        free(query.slotMemo);
        free(query.slotReady);
        return 0;
    }
    int result = semanticCanSequenceAt(&query, 0, tokenCount);
    free(query.memo);
    free(query.slotMemo);
    free(query.slotReady);
    return result;
}

static int semanticCanSpec(SemanticGenContext *ctx,
                           const SemanticPathSpec *spec,
                           int tokenCount,
                           int depth){
    signed char *cell;
    if (!ctx || !spec || tokenCount < 0 || tokenCount > ctx->cap ||
        depth >= MAX_NEST_DEPTH)
        return 0;
    cell = semanticSpecMemoCell(ctx, spec, tokenCount);
    if (!cell)
        return 0;
    if (*cell == SEM_MEMO_TRUE)
        return 1;
    if (*cell == SEM_MEMO_FALSE || *cell == SEM_MEMO_VISITING)
        return 0;
    *cell = SEM_MEMO_VISITING;
    int result = semanticCanPathSequence(ctx, spec->tokenPath, spec,
                                         tokenCount, depth);
    *cell = result ? SEM_MEMO_TRUE : SEM_MEMO_FALSE;
    return result;
}

static int semanticCanSet(SemanticGenContext *ctx,
                          tokenPathSet *set,
                          int tokenCount,
                          int depth){
    signed char *cell;
    if (!ctx || !set || tokenCount < 0 || tokenCount > ctx->cap ||
        depth >= MAX_NEST_DEPTH)
        return 0;
    cell = semanticSetMemoCell(ctx, set, tokenCount);
    if (!cell)
        return 0;
    if (*cell == SEM_MEMO_TRUE)
        return 1;
    if (*cell == SEM_MEMO_FALSE || *cell == SEM_MEMO_VISITING)
        return 0;
    *cell = SEM_MEMO_VISITING;

    for (int i = 0; i < set->tokenPathsNum; i++){
        const SemanticPathSpec *root = semanticFindRootRule(set, i);
        int possible = root
            ? semanticCanSpec(ctx, root, tokenCount, depth)
            : semanticCanPathSequence(ctx, &set->tokenPathArr[i], NULL,
                                      tokenCount, depth);
        if (possible){
            *cell = SEM_MEMO_TRUE;
            return 1;
        }
    }
    *cell = SEM_MEMO_FALSE;
    return 0;
}

static int semanticAppendToken(SemanticGenContext *ctx,
                               tokenTypeNode *type,
                               const char *fixedValue){
    char *value;
    if (!ctx || !type || ctx->tokenCount >= ctx->cap)
        return 0;
    value = fixedValue ? strdup(fixedValue) : generateRandomToken(type);
    if (!value)
        return 0;
    if (ctx->tokenCount >= ctx->tokenCapacity){
        int newCapacity = ctx->tokenCapacity > INT_MAX / 2
            ? INT_MAX : ctx->tokenCapacity * 2;
        token *resized;
        if (newCapacity <= ctx->tokenCapacity){
            free(value);
            return 0;
        }
        resized = (token*)realloc(ctx->tokens,
                                  sizeof(*resized) * (size_t)newCapacity);
        if (!resized){
            free(value);
            return 0;
        }
        ctx->tokens = resized;
        ctx->tokenCapacity = newCapacity;
    }
    token *out = &ctx->tokens[ctx->tokenCount++];
    memset(out, 0, sizeof(*out));
    out->value = value;
    out->token_id = type->id;
    out->token_type = type->effective;
    out->tokenIdentify = type->identify;
    out->size = (int)strlen(value);
    return 1;
}

static int semanticGenerateSet(SemanticGenContext *ctx,
                               tokenPathSet *set,
                               int tokenCount,
                               int depth);
static int semanticGenerateSpec(SemanticGenContext *ctx,
                                const SemanticPathSpec *spec,
                                int tokenCount,
                                int depth);

static int semanticGenerateBaseSlot(
        SemanticGenContext *ctx,
        tokenPathType *slot,
        const SemanticSlotConstraint *constraint,
        int tokenCount,
        int depth){
    if (!semanticCanBaseSlot(ctx, slot, constraint, tokenCount, depth))
        return 0;
    if (slot->kind == 1){
        const char *value = NULL;
        if (constraint && constraint->kind == SEM_SLOT_EXACT_STRING)
            value = constraint->exactString;
        else if (constraint && constraint->kind == SEM_SLOT_TYPE){
            int count = semanticCompatibleKeywordCount(
                    constraint->semanticTypeId, slot->tokenType);
            if (count <= 0)
                return 0;
            value = semanticCompatibleKeywordAt(
                    constraint->semanticTypeId, slot->tokenType,
                    (int)semanticUniformIndex((size_t)count));
        }
        return semanticAppendToken(ctx, slot->tokenType, value);
    }
    if (!constraint)
        return semanticGenerateSet(ctx, slot->nestedTokenType,
                                   tokenCount, depth + 1);
    if (constraint->kind == SEM_SLOT_NESTED_PATH)
        return semanticGenerateSpec(ctx, constraint->nestedPath,
                                    tokenCount, depth + 1);
    if (constraint->kind == SEM_SLOT_TYPE){
        const SemanticPathSpec *chosen = NULL;
        size_t feasible = 0;
        for (int i = 0; i < g_sem.allPathsNum; i++){
            SemanticPathSpec *candidate = g_sem.allPaths[i];
            if (candidate->semanticTypeId != constraint->semanticTypeId ||
                candidate->tokenPathSet != slot->nestedTokenType ||
                !semanticCanSpec(ctx, candidate, tokenCount, depth + 1))
                continue;
            feasible++;
            if (semanticUniformIndex(feasible) == 0)
                chosen = candidate;
        }
        return chosen && semanticGenerateSpec(ctx, chosen, tokenCount,
                                              depth + 1);
    }
    return 0;
}

static int semanticGenerateRepeatedSlot(
        SemanticGenContext *ctx,
        tokenPathType *slot,
        const SemanticSlotConstraint *constraint,
        int tokenCount,
        int depth){
    if (!slot->multiple)
        return semanticGenerateBaseSlot(ctx, slot, constraint,
                                        tokenCount, depth);

    unsigned char *reachable = (unsigned char*)calloc(
            (size_t)tokenCount + 1, 1);
    if (!reachable)
        return 0;
    reachable[0] = 1;
    for (int total = 1; total <= tokenCount; total++){
        for (int one = 1; one <= total; one++){
            if (reachable[total - one] &&
                semanticCanBaseSlot(ctx, slot, constraint, one, depth)){
                reachable[total] = 1;
                break;
            }
        }
    }
    if (!reachable[tokenCount]){
        free(reachable);
        return 0;
    }

    int remaining = tokenCount;
    while (remaining > 0){
        int chosen = -1;
        size_t feasible = 0;
        for (int one = 1; one <= remaining; one++){
            if (!semanticCanBaseSlot(ctx, slot, constraint, one, depth))
                continue;
            if (!reachable[remaining - one])
                continue;
            feasible++;
            if (semanticUniformIndex(feasible) == 0)
                chosen = one;
        }
        if (chosen <= 0 ||
            !semanticGenerateBaseSlot(ctx, slot, constraint, chosen, depth))
            goto failed;
        remaining -= chosen;
    }
    free(reachable);
    return tokenCount > 0;

failed:
    free(reachable);
    return 0;
}

static int semanticGeneratePathSequence(
        SemanticGenContext *ctx,
        tokenPath *path,
        const SemanticPathSpec *spec,
        int tokenCount,
        int depth){
    int remaining = tokenCount;
    SemanticSequenceQuery query;
    if (!path)
        return 0;
    if (path->num == 0)
        return tokenCount == 0;

    memset(&query, 0, sizeof(query));
    query.ctx = ctx;
    query.path = path;
    query.spec = spec;
    query.width = ctx->cap + 1;
    query.limit = tokenCount;
    query.depth = depth;
    query.memo = (signed char*)calloc(
            (size_t)path->num * (size_t)query.width, 1);
    query.slotMemo = (signed char*)calloc(
            (size_t)path->num * (size_t)query.width, 1);
    query.slotReady = (unsigned char*)calloc((size_t)path->num, 1);
    if (!query.memo || !query.slotMemo || !query.slotReady){
        free(query.memo);
        free(query.slotMemo);
        free(query.slotReady);
        return 0;
    }

    for (int i = 0; i < path->num; i++){
        tokenPathType *slot = &path->tokenArr[i];
        const SemanticSlotConstraint *constraint =
            semanticFindSlotConstraint(spec, i);
        int chosen = -1;
        size_t feasible = 0;
        for (int used = 1; used <= remaining; used++){
            if (!semanticQueryCanSlot(&query, i, used))
                continue;
            if (i + 1 < path->num){
                int suffixPossible = semanticCanSequenceAt(
                        &query, i + 1, remaining - used);
                if (!suffixPossible)
                    continue;
            }
            else if (remaining - used != 0){
                continue;
            }
            feasible++;
            if (semanticUniformIndex(feasible) == 0)
                chosen = used;
        }
        if (chosen <= 0 ||
            !semanticGenerateRepeatedSlot(ctx, slot, constraint,
                                          chosen, depth))
            goto failed;
        remaining -= chosen;
    }
    free(query.memo);
    free(query.slotMemo);
    free(query.slotReady);
    return remaining == 0;

failed:
    free(query.memo);
    free(query.slotMemo);
    free(query.slotReady);
    return 0;
}

static int semanticGenerateSpec(SemanticGenContext *ctx,
                                const SemanticPathSpec *spec,
                                int tokenCount,
                                int depth){
    return spec && semanticCanSpec(ctx, spec, tokenCount, depth) &&
           semanticGeneratePathSequence(ctx, spec->tokenPath, spec,
                                        tokenCount, depth);
}

static int semanticGenerateSet(SemanticGenContext *ctx,
                               tokenPathSet *set,
                               int tokenCount,
                               int depth){
    tokenPath *chosenPath = NULL;
    const SemanticPathSpec *chosenSpec = NULL;
    size_t feasible = 0;
    if (!semanticCanSet(ctx, set, tokenCount, depth))
        return 0;
    for (int i = 0; i < set->tokenPathsNum; i++){
        tokenPath *path = &set->tokenPathArr[i];
        const SemanticPathSpec *root = semanticFindRootRule(set, i);
        int possible = root
            ? semanticCanSpec(ctx, root, tokenCount, depth)
            : semanticCanPathSequence(ctx, path, NULL, tokenCount, depth);
        if (!possible)
            continue;
        feasible++;
        if (semanticUniformIndex(feasible) == 0){
            chosenPath = path;
            chosenSpec = root;
        }
    }
    if (!chosenPath)
        return 0;
    return chosenSpec
        ? semanticGenerateSpec(ctx, chosenSpec, tokenCount, depth)
        : semanticGeneratePathSequence(ctx, chosenPath, NULL,
                                       tokenCount, depth);
}

static void semanticFreeGeneratedTokens(token *tokens, int tokenCount){
    if (!tokens)
        return;
    for (int i = 0; i < tokenCount; i++)
        free(tokens[i].value);
    free(tokens);
}

token *semanticGenerateTokenStream(int *outCount,
                                   int minTokens,
                                   int maxTokens){
    SemanticGenContext ctx;
    tokenPathSet *chosenSet = NULL;
    int chosenCount = -1;
    size_t feasible = 0;

    if (outCount)
        *outCount = 0;
    if (!outCount || !semanticRulesEnabled() || minTokens < 0 ||
        maxTokens < minTokens || !tokenPathSetArr || tokenPathSetsNum <= 0)
        return NULL;
    if (maxTokens > GEN_REACH_CAP)
        maxTokens = GEN_REACH_CAP;
    if (minTokens > maxTokens)
        return NULL;

    memset(&ctx, 0, sizeof(ctx));
    ctx.cap = maxTokens;
    ctx.setMemo = (signed char*)calloc(
            (size_t)tokenPathSetsNum * (size_t)(ctx.cap + 1), 1);
    ctx.specMemo = (signed char*)calloc(
            (size_t)g_sem.allPathsNum * (size_t)(ctx.cap + 1), 1);
    if (!ctx.setMemo || !ctx.specMemo){
        free(ctx.setMemo);
        free(ctx.specMemo);
        return NULL;
    }

    for (int i = 0; i < tokenPathSetsNum; i++){
        tokenPathSet *set = &tokenPathSetArr[i];
        if (!set->isFirstLayer)
            continue;
        for (int count = minTokens; count <= maxTokens; count++){
            if (!semanticCanSet(&ctx, set, count, 0))
                continue;
            feasible++;
            if (semanticUniformIndex(feasible) == 0){
                chosenSet = set;
                chosenCount = count;
            }
        }
    }
    if (!chosenSet){
        free(ctx.setMemo);
        free(ctx.specMemo);
        return NULL;
    }

    ctx.tokenCapacity = INIT_CAP > 0 ? INIT_CAP : 1;
    if (ctx.tokenCapacity > ctx.cap && ctx.cap > 0)
        ctx.tokenCapacity = ctx.cap;
    if (ctx.tokenCapacity < 1)
        ctx.tokenCapacity = 1;
    ctx.tokens = (token*)malloc(sizeof(*ctx.tokens) *
                                (size_t)ctx.tokenCapacity);
    if (!ctx.tokens ||
        !semanticGenerateSet(&ctx, chosenSet, chosenCount, 0) ||
        ctx.tokenCount != chosenCount){
        semanticFreeGeneratedTokens(ctx.tokens, ctx.tokenCount);
        free(ctx.setMemo);
        free(ctx.specMemo);
        return NULL;
    }

    free(ctx.setMemo);
    free(ctx.specMemo);
    *outCount = ctx.tokenCount;
    return ctx.tokens;
}
