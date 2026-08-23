/*
 * parser.c — token-path-set parser producing nested token trees.
 *
 * Syntactic layer above the scanner. readTokenSet() loads the numbered
 * TokenSet.rule grammar into tokenPathSetArr and, during preprocessing,
 * merges the shared prefixes of each set's alternative token paths into
 * per-set tokenPathTrie structures (plus minimum-length solving).
 * parser() then consumes the scanner's token stream with a viable-branch
 * candidate-set algorithm (parserCandidate states with one-token
 * lookahead); the recorded ENTER/CONSUME/EXIT/WRAP history is replayed by
 * rebuildTree() into a parsedTokenNode forest (nextNode = sibling chain,
 * nextLayer = first child). The resulting trees feed GSD tree-edit
 * distance, the Mutator, the Generator's min-length tables, and the
 * Scheduler's structural signatures (kind==1 -> type->tokenType->id,
 * kind==2 -> type->nestedTokenType->id).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "constant.h"
#include "scanner.h"
#include "rb_tree.h"
#include "queue.h"
#include "parser.h"

/* ------------------------------------------------------------------ */
/* parse actions and internal parser state                            */
/* ------------------------------------------------------------------ */

/* Action codes recorded in each candidate's parse history; rebuildTree()
 * replays them to materialize the output tree. */
#define PARSE_ACT_CONSUME  1
#define PARSE_ACT_ENTER    2
#define PARSE_ACT_EXIT     3
#define PARSE_ACT_WRAP     4

/* One entry of a candidate's parse history (refcounted, shared by clones):
 * the action taken, the consumed token (CONSUME), the set involved
 * (ENTER/WRAP), the completed token path (EXIT), repetition flags, and the
 * link to the previous record. */
typedef struct parseRecord {
    unsigned int refs;
    int action;
    token *tk;
    tokenPathSet *set;
    tokenPathTrie *retNode;
    tokenPath *path;
    int multiple;
    int childMultiple;
    struct parseRecord *prev;
} parseRecord;

/* One frame of a candidate's immediate stack: the pending set instance
 * (completedSet) being expanded at trie node currentTrieNode, its
 * self-recursion depth (nestedLevel) and repetition flag. Frames are
 * refcounted and shared between clones. */
typedef struct immStackFrame {
    unsigned int refs;
    int nestedLevel;
    tokenPathTrie *currentTrieNode;
    tokenPathSet *completedSet;
    int multiple;
    struct immStackFrame *prev;
} immStackFrame;

/* One viable parse branch: current trie node, immediate stack and parse
 * history, terminal-processing and invalidation flags, plus intrusive
 * doubly-linked list links forming the candidate frontier. */
typedef struct parserCandidate {
    tokenPathTrie *node;
    struct immStackFrame *stack;
    struct parseRecord *history;
    int terminalProcessed;
    int invalid;
    struct parserCandidate *next, *last;
} parserCandidate;

/* One chain of trie edges leading from a set's trie root through nested
 * nonterminal expansions down to a terminal (depth = chain length). */
typedef struct firstMatchDescriptor {
    struct tokenPathTrieSonNode **edges;
    int depth;
} firstMatchDescriptor;

/* Cached first-match descriptors of one set for one terminal token id. */
typedef struct {
    int tokenId;
    int numDescs;
    struct firstMatchDescriptor *descs;
} FirstPathCacheEntry;

/* Per-set cache: FirstPathCacheEntry array kept sorted by tokenId. */
typedef struct {
    int numEntries;
    int capEntries;
    FirstPathCacheEntry *entries;
} FirstPathSetCache;

/* A (parent set, trie edge) pair referencing a child set at its root. */
typedef struct {
    tokenPathSet *parentSet;
    tokenPathTrie *trieEdge;
} ParentEdge;

/* Reverse index entry: which parent sets can start with a given set. */
typedef struct {
    int numParents;
    int capParents;
    ParentEdge *parents;
} ParentSetIndex;

/* Loaded grammar: all token-path sets plus the module-level lookup
 * indexes (parent index, first-path cache) built after readTokenSet(). */
int tokenPathSetsNum;
tokenPathSet *tokenPathSetArr;
struct tokenPathSetSolver *tokenPathSetSolverArr;
ParentSetIndex *g_parentIndex = NULL;
FirstPathSetCache *g_firstPathCache = NULL;

/* Debug builds only: track live history records and stack frames. */
#ifdef PARSER_STATE_DEBUG
static size_t g_liveParseRecords = 0;
static size_t g_liveStackFrames = 0;
#define PARSER_RECORD_ALLOCATED() (++g_liveParseRecords)
#define PARSER_RECORD_FREED()     (--g_liveParseRecords)
#define PARSER_FRAME_ALLOCATED()  (++g_liveStackFrames)
#define PARSER_FRAME_FREED()      (--g_liveStackFrames)
#else
#define PARSER_RECORD_ALLOCATED() ((void)0)
#define PARSER_RECORD_FREED()     ((void)0)
#define PARSER_FRAME_ALLOCATED()  ((void)0)
#define PARSER_FRAME_FREED()      ((void)0)
#endif


/* Internal helpers (definitions below). */
void initParentIndex();
void initFirstPathCache();
int lookupFirstPaths(tokenPathSet *set, int tokenTypeId, struct firstMatchDescriptor **outDescs);
void collectFirstMatches(tokenPathSet *set, token *tk, int *visited, struct tokenPathTrieSonNode **path, int pathLen, struct firstMatchDescriptor **out, int *outN, int *outCap);
static int parserStateCanConsume(parserCandidate *cand, int tokenTypeId);
static void parserTerminalProcessNew(parserCandidate *cand,
                                     parserCandidate **candSet,
                                     int lookaheadTokenId, int atEnd);
void immFree(immStackFrame *s);


/* ------------------------------------------------------------------ */
/* refcounted parse history and immediate stack                       */
/* ------------------------------------------------------------------ */

/* Bump the reference count of a history record (chains are shared by clones). */
void historyRetain(parseRecord *rec) {
    if (rec)
        rec->refs++;
}

/* Prepend a new record for `action` to the history chain `head`; the new
 * record owns one reference and links back to head. Returns the new head,
 * or NULL on allocation failure (head is left untouched). */
parseRecord* historyAppend(parseRecord *head, int action) {
    parseRecord *rec = (parseRecord*)calloc(1, sizeof(parseRecord));
    if (!rec) return NULL;
    PARSER_RECORD_ALLOCATED();
    rec->refs = 1;
    rec->action = action;
    rec->prev = head;
    return rec;
}

/* Drop one reference from rec; a record falling to zero is freed and the
 * drop cascades down its ->prev chain. */
void historyFree(parseRecord *rec) {
    while (rec) {
        if (rec->refs == 0)
            return;
        rec->refs--;
        if (rec->refs != 0)
            return;
        parseRecord *prev = rec->prev;
        PARSER_RECORD_FREED();
        free(rec);
        rec = prev;
    }
}

/* Bump the reference count of a stack frame. */
void immRetain(immStackFrame *frame) {
    if (frame)
        frame->refs++;
}

/* Allocate a frame pushed on top of `prev` for a set instance entered at
 * trie node `trieNode`; nestedLevel tracks self-recursion depth. Returns
 * the new top, or NULL on allocation failure. */
immStackFrame* immPush(immStackFrame *prev, int nestedLevel, tokenPathTrie *trieNode) {
    immStackFrame *frame =
            (immStackFrame*)calloc(1, sizeof(immStackFrame));
    if (!frame)
        return NULL;
    PARSER_FRAME_ALLOCATED();
    frame->refs = 1;
    frame->nestedLevel = nestedLevel;
    frame->currentTrieNode = trieNode;
    frame->completedSet = NULL;
    frame->multiple = 0;
    frame->prev = prev;
    return frame;
}

/* immPush() variant that also records the set being completed and its
 * repetition flag on the new frame. */
immStackFrame* immPushSet(immStackFrame *prev, int nestedLevel, tokenPathTrie *trieNode, tokenPathSet *completedSet, int multiple) {
    immStackFrame *frame = immPush(prev, nestedLevel, trieNode);
    if (frame) {
        frame->completedSet = completedSet;
        frame->multiple = multiple;
    }
    return frame;
}

/* Pop the top frame: its contents are first copied into *out (when
 * non-NULL) so the caller can inspect them after the free, then the frame
 * is released and the previous frame is returned with an extra reference
 * for the caller. A frame whose ->prev points at itself is a sticky
 * bottom sentinel and is returned unchanged. */
immStackFrame* immPop(immStackFrame *top, immStackFrame *out) {
    if (!top)
        return NULL;
    if (out) {
        out->nestedLevel = top->nestedLevel;
        out->currentTrieNode = top->currentTrieNode;
        out->completedSet = top->completedSet;
        out->multiple = top->multiple;
    }
    if (top->prev == top)
        return top;

    immStackFrame *prev = top->prev;
    immRetain(prev);
    immFree(top);
    return prev;
}

/* Return the top frame (the stack is a singly linked list). */
immStackFrame* immPeek(immStackFrame *s) {
    return s;
}

/* True when the stack has no frames. */
int immIsEmpty(immStackFrame *s) {
    return s == NULL;
}

/* Drop one reference per frame down the chain, freeing each frame whose
 * count reaches zero. */
void immFree(immStackFrame *s) {
    while (s) {
        if (s->refs == 0)
            return;
        s->refs--;
        if (s->refs != 0)
            return;
        immStackFrame *prev = s->prev;
        PARSER_FRAME_FREED();
        free(s);
        s = prev;
    }
}

/* ------------------------------------------------------------------ */
/* tree assembly from parse history                                   */
/* ------------------------------------------------------------------ */

/* Follow nextNode links to the tail of a sibling chain. */
parsedTokenNode* lastSibling(parsedTokenNode *n) {
    while (n && n->nextNode)
        n = n->nextNode;
    return n;
}

/* Append `child` to the end of parent's child list (parent->nextLayer is
 * the first child), wiring layer and lastLayer accordingly. */
void attachChild(parsedTokenNode *parent, parsedTokenNode *child) {
    child->lastLayer = parent;
    child->layer = parent->layer + 1;
    if (parent->nextLayer == NULL) {
        parent->nextLayer = child;
    } else {
        parsedTokenNode *last = lastSibling(parent->nextLayer);
        last->nextNode = child;
        child->lastNode = last;
    }
}

/* Append `node` as a new top-level tree of the forest kept in *root. */
void attachRoot(parsedTokenNode **root, parsedTokenNode *node) {
    if (*root == NULL) {
        *root = node;
    } else {
        parsedTokenNode *last = lastSibling(*root);
        last->nextNode = node;
        node->lastNode = last;
    }
}

/* Free a top-level sibling chain together with each tree hanging under
 * it; used to clean up partially built forests on rebuild failure. */
void freeRebuiltForest(parsedTokenNode *root) {
    parsedTokenNode *next;
    while (root) {
        next = root->nextNode;
        root->nextNode = NULL;
        freeParsedTokenNode(root);
        root = next;
    }
}

/* Replay a candidate's action history into a parsedTokenNode forest. The
 * records are first reversed into chronological order; CONSUME emits a
 * terminal node (kind 1), ENTER/EXIT open and close set nodes (kind 2)
 * via an explicit stack, and WRAP retroactively wraps the most recently
 * completed node in an extra self-nesting level. Relative levels and
 * depths, item counts and node ids are assigned afterwards. Returns the
 * forest root, or NULL on allocation failure (the partial forest is
 * freed). */
parsedTokenNode* rebuildTree(parseRecord *history) {
    if (!history)
        return NULL;

    int count = 0;
    for (parseRecord *p = history; p; p = p->prev) count++;
    if (count == 0)
        return NULL;

    parseRecord **recs = (parseRecord**)malloc(count * sizeof(parseRecord*));
    if (!recs)
        return NULL;
    int idx = count - 1;
    for (parseRecord *p = history; p; p = p->prev)
        recs[idx--] = p;

    typedef struct {
        parsedTokenNode *set;
        tokenPathSet *setType;
    } RStackEntry;
    RStackEntry *rstack = (RStackEntry*)malloc(count * sizeof(RStackEntry));
    if (!rstack) {
        free(recs);
        return NULL;
    }
    int rsp = 0;

    parsedTokenNode *root = NULL;

    parsedTokenNode *lastCompleted = NULL;

    parseRecord *p;
    for (int i = 0; i < count; i++) {
        p = recs[i];
        switch (p->action) {

            case PARSE_ACT_CONSUME: {
                parsedTokenNode *term = (parsedTokenNode*)calloc(1, sizeof(parsedTokenNode));
                if (!term) goto rebuild_fail;
                term->id = 0;
                if (p->tk) {
                    term->token = (char*)calloc(p->tk->size + 1, sizeof(char));
                    if (term->token)
                        strcpy(term->token, p->tk->value);
                    term->size = p->tk->size;
                }
                term->type = (tokenPathType*)malloc(sizeof(tokenPathType));
                if (!term->type) {
                    free(term->token);
                    free(term);
                    goto rebuild_fail;
                }
                term->type->kind = 1;
                term->type->tokenType = p->tk ? findTokenType(p->tk->tokenIdentify) : NULL;
                term->type->nestedTokenPath = NULL;
                term->type->multiple = p->multiple;

                if (rsp > 0) {
                    attachChild(rstack[rsp - 1].set, term);
                } else {
                    attachRoot(&root, term);
                }
                break;
            }

            case PARSE_ACT_ENTER: {
                parsedTokenNode *setNode = (parsedTokenNode*)calloc(1, sizeof(parsedTokenNode));
                if (!setNode) goto rebuild_fail;
                setNode->id = 0;  // will be set by caller via setParsedTokenNodeIds
                setNode->type = (tokenPathType*)malloc(sizeof(tokenPathType));
                if (!setNode->type) {
                    free(setNode);
                    goto rebuild_fail;
                }
                setNode->type->kind = 2;
                setNode->type->nestedTokenType = p->set;
                setNode->type->nestedTokenPath = NULL;
                setNode->type->multiple = p->multiple;

                if (rsp > 0) {
                    attachChild(rstack[rsp - 1].set, setNode);
                } else {
                    attachRoot(&root, setNode);
                }

                rstack[rsp].set = setNode;
                rstack[rsp].setType = p->set;
                rsp++;
                break;
            }

            case PARSE_ACT_EXIT: {
                if (rsp > 0) {
                    // Fix 1: save as lastCompleted before popping
                    if (rstack[rsp - 1].set->type) {
                        rstack[rsp - 1].set->type->nestedTokenPath = p->path;
                    }
                    lastCompleted = rstack[rsp - 1].set;
                    rsp--;
                }
                break;
            }

            case PARSE_ACT_WRAP: {
                if (!lastCompleted)
                    break;
                parsedTokenNode *inner = lastCompleted;

                parsedTokenNode *wrapper = (parsedTokenNode*)calloc(1, sizeof(parsedTokenNode));
                if (!wrapper) goto rebuild_fail;
                wrapper->id = 0;
                wrapper->type = (tokenPathType*)malloc(sizeof(tokenPathType));
                if (!wrapper->type) {
                    free(wrapper);
                    goto rebuild_fail;
                }
                wrapper->type->kind = 2;
                wrapper->type->nestedTokenType = p->set;
                wrapper->type->nestedTokenPath = NULL;
                wrapper->type->multiple = p->multiple;
                if (inner->type)
                    inner->type->multiple = p->childMultiple;

                if (inner->lastNode) {
                    inner->lastNode->nextNode = wrapper;
                    wrapper->lastNode = inner->lastNode;
                }
                if (inner->nextNode) {
                    wrapper->nextNode = inner->nextNode;
                    inner->nextNode->lastNode = wrapper;
                    inner->nextNode = NULL;
                }
                inner->lastNode = NULL;

                wrapper->nextLayer = inner;
                inner->lastLayer = wrapper;

                if (rsp > 0) {
                    parsedTokenNode *parent = rstack[rsp - 1].set;
                    if (parent->nextLayer == inner) {
                        parent->nextLayer = wrapper;
                    }
                    wrapper->lastLayer = parent;
                    wrapper->layer = parent->layer + 1;
                    inner->layer = wrapper->layer + 1;
                } else {
                    if (root == inner) root = wrapper;
                    wrapper->lastLayer = NULL;
                    wrapper->layer = 0;
                    inner->layer = 1;
                }

                rstack[rsp].set = wrapper;
                rstack[rsp].setType = p->set;
                rsp++;
                lastCompleted = wrapper;
                break;
            }

            default:
                break;
        }
    }

    free(recs);
    free(rstack);

    if (root) {
        for (parsedTokenNode *rn = root; rn; rn = rn->nextNode) {
            updateRelativeLevel(rn);
            updateRelativeDepth(rn);
            setParsedTokenItemNums(rn);
        }
        {
            int nextId = 0;
            setParsedTokenNodeIds(root, &nextId);
        }
    }
    return root;

    rebuild_fail:
    free(recs);
    free(rstack);
    freeRebuiltForest(root);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* viable-branch candidate management                                 */
/* ------------------------------------------------------------------ */

/* Allocate a blank candidate (all-zero state). */
parserCandidate* candidateCreate() {
    parserCandidate *c = (parserCandidate*)calloc(1, sizeof(parserCandidate));
    return c;
}

/* Shallow copy of `src`: the trie node and flags are copied by value,
 * while the immediate stack and history chain are shared via reference
 * counts. Returns the clone, or NULL on allocation failure. */
parserCandidate* candidateClone(parserCandidate *src) {
    if (!src) return NULL;
    parserCandidate *c = (parserCandidate*)calloc(1, sizeof(parserCandidate));
    if (!c) return NULL;
    c->node = src->node;
    c->stack = src->stack;
    c->history = src->history;
    immRetain(c->stack);
    historyRetain(c->history);
    c->terminalProcessed = src->terminalProcessed;
    c->invalid = src->invalid;
    return c;
}

/* Intrusive doubly-linked list insert of `c` directly before `before`. */
void candidateInsertBefore(parserCandidate *c, parserCandidate *before) {
    if (!c || !before) return;
    c->last = before->last;
    c->next = before;
    if (before->last) before->last->next = c;
    before->last = c;
}

/* Append `cand` at the tail of the list, updating head/tail out-params. */
static void candidateAppend(parserCandidate **head, parserCandidate **tail,
                            parserCandidate *cand) {
    if (!cand)
        return;
    cand->next = NULL;
    cand->last = *tail;
    if (*tail)
        (*tail)->next = cand;
    else
        *head = cand;
    *tail = cand;
}

/* Remove `cand` from the list and clear its links. */
static void candidateUnlink(parserCandidate **head, parserCandidate **tail,
                            parserCandidate *cand) {
    if (!cand)
        return;
    if (cand->last)
        cand->last->next = cand->next;
    else
        *head = cand->next;
    if (cand->next)
        cand->next->last = cand->last;
    else
        *tail = cand->last;
    cand->next = NULL;
    cand->last = NULL;
}

/* Drop the candidate's references to its shared history and stack, then
 * free the node itself (freeShared is unused: sharing is handled by the
 * reference counts). */
void candidateFree(parserCandidate *c, int freeShared) {
    if (!c) return;
    (void)freeShared;
    historyFree(c->history);
    immFree(c->stack);
    free(c);
}

/* Unlink and free every candidate flagged invalid. */
static void candidatePruneInvalid(parserCandidate **head,
                                  parserCandidate **tail) {
    parserCandidate *cand = *head;
    while (cand) {
        parserCandidate *next = cand->next;
        if (cand->invalid) {
            candidateUnlink(head, tail, cand);
            candidateFree(cand, 1);
        }
        cand = next;
    }
}

/* ------------------------------------------------------------------ */
/* trie construction and grammar loading                              */
/* ------------------------------------------------------------------ */

/* Find or create the child of `nodeToAdd` labelled by `nextPathNode`,
 * merging shared path prefixes into the trie: terminals match on tokenType
 * id plus multiple, nonterminals on set id plus multiple. Newly created
 * nodes take their id from *id. Returns the child trie node, or NULL on
 * allocation failure. */
tokenPathTrie* upsertEdgeToTokenPathTrie(tokenPathTrie *nodeToAdd, tokenPathType *nextPathNode, int *id){
    for(struct tokenPathTrieSonNode *p = nodeToAdd->sons; p; p = p-> next){
        if(p->destination->Node->kind == nextPathNode->kind){
            if(nextPathNode->kind == 1)
                if(p->destination->Node->tokenType->id == nextPathNode->tokenType->id &&
                   p->destination->Node->multiple == nextPathNode->multiple)
                    return p->destination;
            if(nextPathNode->kind == 2)
                if(p->destination->Node->nestedTokenType->id == nextPathNode->nestedTokenType->id &&
                   p->destination->Node->multiple == nextPathNode->multiple)
                    return p->destination;
        }
    }

    struct tokenPathTrieSonNode *node = malloc(sizeof(struct tokenPathTrieSonNode));
    if(node == NULL)
        return NULL;

    node->destination = malloc(sizeof (tokenPathTrie));
    (*id)++;
    node->destination->id = *id;
    node->destination->sons = NULL;
    node->destination->Node= nextPathNode;
    node->destination->father = nodeToAdd;
    node->destination->terminatePath = NULL;
    node->destination->dispatch = NULL;
    node->next = nodeToAdd->sons;
    nodeToAdd->sons = node;
    return node->destination;
}

/* Propagate minDepth down a set's trie: every child's minDepth adds the
 * minLength contribution of its label, and terminating nodes store that
 * depth in their terminatePath->minLength. Children whose contribution is
 * still unknown (negative) are skipped. Always returns 1; `special` is
 * unused. */
bool dfsTokenPathTrie(tokenPathTrie * node, int special){
    (void)special;
    for(struct tokenPathTrieSonNode *p = node->sons; p != NULL; p = p->next){
        tokenPathTrie *child = p->destination;
        int contrib;
        if(child->Node->kind == 1){
            if(child->Node->tokenType->minLength < 0)
                continue;
            contrib = child->Node->tokenType->minLength;
        }
        else{
            if(child->Node->nestedTokenType->minLength < 0)
                continue;
            contrib = child->Node->nestedTokenType->minLength;
        }
        child->minDepth = node->minDepth + contrib;
        if(child->terminatePath != NULL)
            child->terminatePath->minLength = child->minDepth;
        dfsTokenPathTrie(child, special);
    }
    return 1;
}

/* Load the grammar file at `location` and build the global tokenPathSetArr.
 * The file lists numbered token-path sets (nonterminals), each with its
 * alternative token paths; every set's paths are merged into its
 * tokenPathTrie, sharing common prefixes. Path elements resolve to a
 * terminal tokenType (kind 1) or another set (kind 2); a trailing '+' on
 * the identifier marks a repeatable element (multiple = 1), and adjacent
 * duplicate elements are rejected via errorFunc. Minimum lengths of paths
 * and sets are then solved by iterating to a fixed point (handles mutual
 * recursion); sets that stay unsolvable indicate infinite nesting and
 * abort with an error. Finally the first-path cache and the parent index
 * are initialized. Returns 1 on success, -1 on failure. */
int readTokenSet(const char *location, void (*errorFunc)(char *, bool)){
    FILE *fin = fopen(location, "r");
    if(fin == NULL){
        if(errorFunc != NULL)
            errorFunc("Input Open Error!", 1);
        return -1;
    }

    int solvedPathSetsNum = 0;
    Queue *solveQueue = createQueue(sizeof (int));
    fscanf(fin, "%d", &tokenPathSetsNum);
    tokenPathSetArr = calloc(tokenPathSetsNum, sizeof (tokenPathSet));
    tokenPathSetSolverArr = calloc(tokenPathSetsNum, sizeof(struct tokenPathSetSolver));

    for(int i = 0; i < tokenPathSetsNum; i++)
        fscanf(fin, "%d%d%s", &tokenPathSetArr[i].id, &tokenPathSetArr[i].isFirstLayer, tokenPathSetArr[i].identify);

    for(int i = 0; i < tokenPathSetsNum; i++){
        fscanf(fin, "%d", &tokenPathSetArr[i].tokenPathsNum);
        tokenPathSetSolverArr[i].id = tokenPathSetArr[i].id;
        tokenPathSetSolverArr[i].tokenPathPreNum = 0;
        tokenPathSetSolverArr[i].includeItSelf = 0;

        rbTree_Create(&tokenPathSetSolverArr[i].tokenPathPre, sizeof(int), compare_int, free);
        tokenPathSetArr[i].minLength = -1;
        tokenPathSetArr[i].tokenPathArr = calloc(tokenPathSetArr[i].tokenPathsNum, sizeof(tokenPath));
        tokenPathSetArr[i].trie = malloc(sizeof (tokenPathTrie));
        tokenPathSetArr[i].trie->father = NULL;
        tokenPathSetArr[i].trie->Node = NULL;
        tokenPathSetArr[i].trie->terminatePath = NULL;
        tokenPathSetArr[i].trie->sons = NULL;
        tokenPathSetArr[i].trie->minDepth = 0;
        tokenPathSetArr[i].trie->id = 1;
        tokenPathSetArr[i].trie->dispatch = NULL;

        int countMinLength = 0, trie_id = 1;
        for(int j = 0; j < tokenPathSetArr[i].tokenPathsNum; j++){
            countMinLength = 0;
            tokenPathSetArr[i].tokenPathArr[j].tokenPathIndex = j;
            tokenPathTrie *currentNode = tokenPathSetArr[i].trie;
            tokenPathSetArr[i].tokenPathArr[j].father = tokenPathSetArr + i;
            fscanf(fin,"%d", &tokenPathSetArr[i].tokenPathArr[j].num);
            tokenPathSetArr[i].tokenPathArr[j].tokenArr = calloc(tokenPathSetArr[i].tokenPathArr[j].num, sizeof (tokenPathType));
            for(int k = 0; k < tokenPathSetArr[i].tokenPathArr[j].num; k++){
                char identify[TOKEN_IDENTIFY_LENGTH];
                fscanf(fin, "%s", identify);
                tokenTypeNode *type = findTokenType(identify);
                if(type != NULL){
                    tokenPathSetArr[i].tokenPathArr[j].tokenArr[k].kind = 1;
                    tokenPathSetArr[i].tokenPathArr[j].tokenArr[k].tokenType = type;
                    tokenPathSetArr[i].tokenPathArr[j].tokenArr[k].multiple = 0;
                    if(countMinLength != -1)
                        countMinLength += tokenPathSetArr[i].tokenPathArr[j].tokenArr[k].tokenType->minLength;
                }
                else{
                    tokenPathSetArr[i].tokenPathArr[j].tokenArr[k].nestedTokenType = NULL;
                    for(int l = 0; l < tokenPathSetsNum; l++)
                        if(strcmp(tokenPathSetArr[l].identify, identify) == 0){
                            tokenPathSetArr[i].tokenPathArr[j].tokenArr[k].kind = 2;
                            tokenPathSetArr[i].tokenPathArr[j].tokenArr[k].nestedTokenType = tokenPathSetArr + l;
                            tokenPathSetArr[i].tokenPathArr[j].tokenArr[k].multiple = 0;
                            if(rbTree_Search(tokenPathSetSolverArr[i].tokenPathPre, &tokenPathSetArr[l].id) == NULL){
                                int *pLen = malloc(sizeof(int));
                                *pLen = countMinLength;
                                rbTree_AddNode(tokenPathSetSolverArr[i].tokenPathPre, &tokenPathSetArr[l].id, pLen);
                                tokenPathSetSolverArr[i].tokenPathPreNum++;
                                if(i == l)
                                    tokenPathSetSolverArr[i].includeItSelf = 1;
                            }
                            countMinLength = -1;
                            break;
                        }
                }
                if(tokenPathSetArr[i].tokenPathArr[j].tokenArr[k].nestedTokenType == NULL && type == NULL){
                    if(identify[strlen(identify) - 1] == '+'){
                        identify[strlen(identify) - 1] = '\0';
                        type = findTokenType(identify);
                        if(type != NULL){
                            tokenPathSetArr[i].tokenPathArr[j].tokenArr[k].kind = 1;
                            tokenPathSetArr[i].tokenPathArr[j].tokenArr[k].tokenType = type;
                            tokenPathSetArr[i].tokenPathArr[j].tokenArr[k].multiple = 1;
                            if(countMinLength != -1)
                                countMinLength += tokenPathSetArr[i].tokenPathArr[j].tokenArr[k].tokenType->minLength;
                        }
                        else{
                            for(int l = 0; l < tokenPathSetsNum; l++)
                                if(strcmp(tokenPathSetArr[l].identify, identify) == 0){
                                    tokenPathSetArr[i].tokenPathArr[j].tokenArr[k].kind = 2;
                                    tokenPathSetArr[i].tokenPathArr[j].tokenArr[k].nestedTokenType = tokenPathSetArr + l;
                                    tokenPathSetArr[i].tokenPathArr[j].tokenArr[k].multiple = 1;
                                    if(rbTree_Search(tokenPathSetSolverArr[i].tokenPathPre, &tokenPathSetArr[l].id) == NULL){
                                        int *pLen = malloc(sizeof(int));
                                        *pLen = countMinLength;
                                        rbTree_AddNode(tokenPathSetSolverArr[i].tokenPathPre, &tokenPathSetArr[l].id, pLen);
                                        tokenPathSetSolverArr[i].tokenPathPreNum++;
                                        if(i == l)
                                            tokenPathSetSolverArr[i].includeItSelf = 1;
                                    }
                                    countMinLength = -1;
                                    break;
                                }
                        }
                    }
                    if(tokenPathSetArr[i].tokenPathArr[j].tokenArr[k].nestedTokenType == NULL && type == NULL){
                        char err[1000];
                        sprintf(err, "Type Identification  \"%s\" Not Found", identify);
                        errorFunc(err, 1);
                    }
                }

                if(k > 0){
                    if(tokenPathSetArr[i].tokenPathArr[j].tokenArr[k].kind == tokenPathSetArr[i].tokenPathArr[j].tokenArr[k-1].kind){
                        if (tokenPathSetArr[i].tokenPathArr[j].tokenArr[k].kind == 1){
                            if (tokenPathSetArr[i].tokenPathArr[j].tokenArr[k].tokenType->id ==
                                tokenPathSetArr[i].tokenPathArr[j].tokenArr[k - 1].tokenType->id) {
                                char err[1000];
                                sprintf(err, "Two same token type \"%s\" are at \"%s\" neighborhood.",
                                        tokenPathSetArr[i].tokenPathArr[j].tokenArr[k].nestedTokenType->identify,
                                        tokenPathSetArr[i].identify);
                                if(errorFunc != NULL)
                                    errorFunc(err, 1);
                            }
                        }
                        else if (tokenPathSetArr[i].tokenPathArr[j].tokenArr[k].kind == 2){
                            if(tokenPathSetArr[i].tokenPathArr[j].tokenArr[k].nestedTokenType->id ==
                               tokenPathSetArr[i].tokenPathArr[j].tokenArr[k - 1].nestedTokenType->id){
                                char err[1000];
                                sprintf(err, "Two same token type \"%s\" are at \"%s\" neighborhood.", tokenPathSetArr[i].tokenPathArr[j].tokenArr[k].tokenType->identify, tokenPathSetArr[i].identify);
                                errorFunc(err, 1);
                            }
                        }
                    }
                }

                currentNode = upsertEdgeToTokenPathTrie(currentNode, &tokenPathSetArr[i].tokenPathArr[j].tokenArr[k], &trie_id);
                currentNode->minDepth = countMinLength;
                currentNode->terminatePath = k == tokenPathSetArr[i].tokenPathArr[j].num - 1 ? & tokenPathSetArr[i].tokenPathArr[j] : currentNode->terminatePath;
            }

            if(countMinLength != -1) {
                if(tokenPathSetArr[i].minLength == -1){
                    tokenPathSetArr[i].minLength = countMinLength;
                    tokenPathSetArr[i].minPathIndex = j;
                }
                else if(tokenPathSetArr[i].minLength > countMinLength){
                    tokenPathSetArr[i].minLength = countMinLength;
                    tokenPathSetArr[i].minPathIndex = j;
                }
            }
            tokenPathSetArr[i].tokenPathArr[j].minLength = countMinLength;
        }
    }

    /* Reset the provisional minimum lengths, then re-solve them to a fixed
     * point over the set-recursion graph. */
    for(int i = 0; i < tokenPathSetsNum; i++){
        tokenPathSetArr[i].minLength = -1;
        tokenPathSetArr[i].minPathIndex = -1;
        for(int j = 0; j < tokenPathSetArr[i].tokenPathsNum; j++)
            tokenPathSetArr[i].tokenPathArr[j].minLength = -1;
    }

    bool changed = 1;
    while(changed){
        changed = 0;
        for(int i = 0; i < tokenPathSetsNum; i++){
            for(int j = 0; j < tokenPathSetArr[i].tokenPathsNum; j++){
                int pathLen = 0;
                bool solvable = 1;
                for(int k = 0; k < tokenPathSetArr[i].tokenPathArr[j].num; k++){
                    tokenPathType *t = &tokenPathSetArr[i].tokenPathArr[j].tokenArr[k];
                    int contrib;
                    if(t->kind == 1){
                        if(t->tokenType->minLength < 0){
                            solvable = 0;
                            break;
                        }
                        contrib = t->tokenType->minLength;
                    }
                    else{
                        if(t->nestedTokenType->minLength < 0){
                            solvable = 0;
                            break;
                        }
                        contrib = t->nestedTokenType->minLength;
                    }
                    pathLen += contrib;
                }
                if(!solvable)
                    continue;
                tokenPathSetArr[i].tokenPathArr[j].minLength = pathLen;
                if(tokenPathSetArr[i].minLength < 0 || pathLen < tokenPathSetArr[i].minLength){
                    tokenPathSetArr[i].minLength = pathLen;
                    tokenPathSetArr[i].minPathIndex = j;
                    changed = 1;
                }
            }
        }
    }

    /* Sets whose minimum length is known get their trie depths solved;
     * the rest are collected for the infinite-nesting error below. */
    solvedPathSetsNum = 0;
    for(int i = 0; i < tokenPathSetsNum; i++){
        if(tokenPathSetArr[i].minLength >= 0){
            solvedPathSetsNum++;
            dfsTokenPathTrie(tokenPathSetArr[i].trie, 0);
        }
    }

    char unsolvedList[500] = "";
    for(int i = 0; i < tokenPathSetsNum; i++){
        if(tokenPathSetArr[i].minLength < 0){
            if(unsolvedList[0])
                strcat(unsolvedList, ",");
            strcat(unsolvedList, tokenPathSetArr[i].identify);
        }
    }


    for(int i=0; i<tokenPathSetsNum; i++)
        rbTree_Free(&tokenPathSetSolverArr[i].tokenPathPre);
    free(tokenPathSetSolverArr);
    destroyQueue(solveQueue);

    if(solvedPathSetsNum != tokenPathSetsNum){
        char err[1000];
        snprintf(err, 1000, "Find Parser Path Infinite Nested Loop at %s!", unsolvedList);
        errorFunc(err, 1);
        return -1;
    }
    initFirstPathCache();
    initParentIndex();
    fclose(fin);
    return 1;
}

/* ------------------------------------------------------------------ */
/* first-path cache and parent index                                  */
/* ------------------------------------------------------------------ */

/* Allocate the per-set first-match descriptor caches; entries are filled
 * lazily by lookupFirstPaths(). */
void initFirstPathCache() {
    if (tokenPathSetsNum > 0)
        g_firstPathCache = (FirstPathSetCache*)calloc(tokenPathSetsNum, sizeof(FirstPathSetCache));
}

/* Return every first-match descriptor of `set` for terminal type
 * `tokenTypeId`: one descriptor per chain of trie edges whose expansion
 * starts with that terminal. Each set's results are cached in an array
 * sorted by tokenId and found by binary search; on a miss,
 * collectFirstMatches() fills it and the entry is inserted in sorted
 * position. *outDescs receives the descriptor array (cache-owned).
 * Returns the descriptor count, or 0 on no match / allocation failure. */
int lookupFirstPaths(tokenPathSet *set, int tokenTypeId, struct firstMatchDescriptor **outDescs) {
    int setIdx = (int)(set - tokenPathSetArr);
    if (setIdx < 0 || setIdx >= tokenPathSetsNum) return 0;
    if (!g_firstPathCache) return 0;
    FirstPathSetCache *cache = &g_firstPathCache[setIdx];

    int lo = 0, hi = cache->numEntries - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (cache->entries[mid].tokenId == tokenTypeId) {
            *outDescs = cache->entries[mid].descs;
            return cache->entries[mid].numDescs;
        }
        if (cache->entries[mid].tokenId < tokenTypeId)
            lo = mid + 1;
        else
            hi = mid - 1;
    }

    token dummy;
    dummy.token_id = tokenTypeId;
    dummy.tokenIdentify = (char*)"";

    int *visited = (int*)calloc(tokenPathSetsNum, sizeof(int));
    struct tokenPathTrieSonNode **path = (struct tokenPathTrieSonNode**)malloc(sizeof(struct tokenPathTrieSonNode*) * (tokenPathSetsNum + 1));
    struct firstMatchDescriptor *descs = NULL;
    int descN = 0, descCap = 0;

    if (visited && path)
        collectFirstMatches(set, &dummy, visited, path, 0, &descs, &descN, &descCap);
    free(visited);
    free(path);

    if (cache->numEntries >= cache->capEntries) {
        int newCap = cache->capEntries ? cache->capEntries * 2 : 8;
        FirstPathCacheEntry *newEntries = (FirstPathCacheEntry*)realloc(
                cache->entries, newCap * sizeof(FirstPathCacheEntry));
        if (!newEntries) {
            for (int d = 0; d < descN; d++)
                free(descs[d].edges);
            free(descs);
            *outDescs = NULL;
            return 0;
        }
        cache->entries = newEntries;
        cache->capEntries = newCap;
    }

    int insertPos = lo;
    if (insertPos < cache->numEntries) {
        memmove(&cache->entries[insertPos + 1], &cache->entries[insertPos],
                (cache->numEntries - insertPos) * sizeof(FirstPathCacheEntry));
    }

    cache->entries[insertPos].tokenId = tokenTypeId;
    cache->entries[insertPos].numDescs = descN;
    cache->entries[insertPos].descs = descs;
    cache->numEntries++;

    *outDescs = descs;
    return descN;
}

/* Record in g_parentIndex every nonterminal edge hanging directly off
 * `ownerSet`'s trie root: the referenced child set gains one (parentSet,
 * trieEdge) entry stating that ownerSet can start with it via this edge. */
void scanTrieRootForNested(tokenPathTrie *root, tokenPathSet *ownerSet) {
    for (struct tokenPathTrieSonNode *p = root->sons; p; p = p->next) {
        if (p->destination->Node->kind == 2) {
            tokenPathSet *childSet = p->destination->Node->nestedTokenType;
            int childIdx = (int)(childSet - tokenPathSetArr);
            if (childIdx >= 0 && childIdx < tokenPathSetsNum) {
                ParentSetIndex *idx = &g_parentIndex[childIdx];
                int found = 0;
                for (int j = 0; j < idx->numParents; j++) {
                    if (idx->parents[j].parentSet == ownerSet && idx->parents[j].trieEdge == p->destination) {
                        found = 1;
                        break;
                    }
                }
                if (!found) {
                    if (idx->numParents >= idx->capParents) {
                        int newCap = idx->capParents ? idx->capParents * 2 : 4;
                        ParentEdge *newP = (ParentEdge*)realloc(idx->parents, newCap * sizeof(ParentEdge));
                        if (!newP)
                            continue;
                        idx->parents = newP;
                        idx->capParents = newCap;
                    }
                    idx->parents[idx->numParents].parentSet = ownerSet;
                    idx->parents[idx->numParents].trieEdge = p->destination;
                    idx->numParents++;
                }
            }
        }
    }
}

/* Build g_parentIndex by scanning the trie roots of all loaded sets. */
void initParentIndex() {
    if (tokenPathSetsNum <= 0)
        return;
    g_parentIndex = (ParentSetIndex*)calloc(tokenPathSetsNum, sizeof(ParentSetIndex));
    for (int i = 0; i < tokenPathSetsNum; i++) {
        scanTrieRootForNested(tokenPathSetArr[i].trie, &tokenPathSetArr[i]);
    }
}

/* DFS collecting the edge chains that start with a terminal equal to
 * tk->token_id: terminal edges are matched directly, nonterminal edges
 * recurse into the referenced set's trie with `visited` guarding cyclic
 * set recursion. Each hit appends one firstMatchDescriptor holding a copy
 * of the current `path` prefix and its depth; the output array grows via
 * *out/*outN/*outCap. */
void collectFirstMatches(tokenPathSet *set, token *tk, int *visited, struct tokenPathTrieSonNode **path, int pathLen, struct firstMatchDescriptor **out, int *outN, int *outCap){
    int idx = (int)(set - tokenPathSetArr);
    if(idx < 0 || idx >= tokenPathSetsNum)
        return;
    if(visited[idx])
        return;
    visited[idx] = 1;
    for(struct tokenPathTrieSonNode *q = set->trie->sons; q != NULL; q = q->next){
        path[pathLen] = q;
        if(q->destination->Node->kind == 1){
            if(q->destination->Node->tokenType->id == tk->token_id){
                if(*outN >= *outCap){
                    int nc = (*outCap > 0) ? (*outCap * 2) : 8;
                    struct firstMatchDescriptor *na = (struct firstMatchDescriptor*)realloc(*out, sizeof(struct firstMatchDescriptor) * nc);
                    if(na == NULL){
                        visited[idx] = 0;
                        return;
                    }
                    *out = na;
                    *outCap = nc;
                }
                firstMatchDescriptor *d = &(*out)[*outN];
                d->depth = pathLen + 1;
                d->edges = (struct tokenPathTrieSonNode**)malloc(sizeof(struct tokenPathTrieSonNode*) * d->depth);
                if(d->edges == NULL){
                    visited[idx] = 0;
                    return;
                }
                for(int e = 0; e < d->depth; e++)
                    d->edges[e] = path[e];
                (*outN)++;
            }
        }
        else{
            collectFirstMatches(q->destination->Node->nestedTokenType, tk, visited, path, pathLen + 1, out, outN, outCap);
        }
    }
    visited[idx] = 0;
}

/* ------------------------------------------------------------------ */
/* viable-candidate parse engine                                      */
/* ------------------------------------------------------------------ */

/* Lookahead viability test: could `cand` eventually consume a token of
 * type `tokenTypeId`? Checks the current trie node when its label is
 * repeatable (multiple) and every son edge; nonterminal references are
 * answered through lookupFirstPaths(). Returns 1 when viable, else 0. */
int parserStateCanConsume(parserCandidate *cand, int tokenTypeId) {
    if (!cand || cand->invalid || !cand->node || tokenTypeId < 0)
        return 0;

    tokenPathTrie *node = cand->node;

    if (node->Node && node->Node->multiple) {
        if (node->Node->kind == 1) {
            if (node->Node->tokenType &&
                node->Node->tokenType->id == tokenTypeId)
                return 1;
        }
        else if (cand->terminalProcessed &&
                 node->Node->nestedTokenType) {
            struct firstMatchDescriptor *descs = NULL;
            if (lookupFirstPaths(node->Node->nestedTokenType,
                                 tokenTypeId, &descs) > 0)
                return 1;
        }
    }

    for (struct tokenPathTrieSonNode *p = node->sons;
         p != NULL; p = p->next) {
        tokenPathTrie *dst = p->destination;
        if (!dst || !dst->Node)
            continue;

        if (dst->Node->kind == 1) {
            if (dst->Node->tokenType &&
                dst->Node->tokenType->id == tokenTypeId)
                return 1;
        }
        else if (dst->Node->nestedTokenType) {
            struct firstMatchDescriptor *descs = NULL;
            if (lookupFirstPaths(dst->Node->nestedTokenType,
                                 tokenTypeId, &descs) > 0)
                return 1;
        }
    }

    return 0;
}

/* Post-consume step for a candidate sitting on a trie node that
 * terminates a token path. When the terminating element is repeatable and
 * the lookahead can extend it, a "wait" clone is forked to keep repeating.
 * The completed set instance is popped off the immediate stack (appending
 * an EXIT history record). When that completion surfaces to the top of
 * the stack, the parent index spawns WRAP continuations for every parent
 * context able to follow (terminations that chain are handled
 * recursively); candidates that cannot survive the lookahead or the end
 * of input are flagged invalid. Internal to the parse engine. */
static void parserTerminalProcessNew(parserCandidate *cand,
                                     parserCandidate **candSet,
                                     int lookaheadTokenId, int atEnd) {
    if (!cand || cand->invalid || !cand->node ||
        !cand->node->terminatePath)
        return;

    if (!atEnd) {
        int savedTerminalProcessed = cand->terminalProcessed;
        cand->terminalProcessed = 1;
        int canWait = parserStateCanConsume(cand, lookaheadTokenId);
        cand->terminalProcessed = savedTerminalProcessed;

        if (canWait) {
            int wasHead = (cand->last == NULL);
            parserCandidate *waitCand = candidateClone(cand);
            if (waitCand) {
                candidateInsertBefore(waitCand, cand);
                if (wasHead)
                    *candSet = waitCand;
                waitCand->terminalProcessed = 1;
            }
        }
    }

    immStackFrame *stackBeforePop = cand->stack;
    if (!stackBeforePop) {
        cand->terminalProcessed = 1;
        if (!atEnd)
            cand->invalid = 1;
        return;
    }

    immStackFrame stackFrame;
    tokenPath *completedPath = cand->node->terminatePath;
    cand->stack = immPop(cand->stack, &stackFrame);
    if (cand->stack && cand->stack == stackBeforePop) {
        fprintf(stderr, "[!] BUG: parserTerminalProcessNew stack self-loop (ptr=%p). Candidate invalidated.\n", (void*)cand->stack);
        cand->stack = NULL;
        cand->node = NULL;
        cand->invalid = 1;
        return;
    }

    cand->history = historyAppend(cand->history, PARSE_ACT_EXIT);
    if (cand->history)
        cand->history->path = completedPath;

    cand->node = stackFrame.currentTrieNode;
    cand->terminalProcessed = 1;

    if (immIsEmpty(cand->stack)) {
        tokenPathSet *completedSet = stackFrame.completedSet;
        if (completedSet && g_parentIndex) {
            int setIdx = (int)(completedSet - tokenPathSetArr);
            if (setIdx >= 0 && setIdx < tokenPathSetsNum) {
                ParentSetIndex *plist = &g_parentIndex[setIdx];
                for (int j = 0; j < plist->numParents; j++) {
                    tokenPathSet *parentSet = plist->parents[j].parentSet;
                    tokenPathTrie *edge = plist->parents[j].trieEdge;
                    parserCandidate *proc = candidateClone(cand);
                    if (!proc)
                        continue;

                    candidateInsertBefore(proc, cand);
                    if (cand == *candSet)
                        *candSet = proc;

                    proc->node = edge;
                    proc->terminalProcessed = 1;

                    proc->history = historyAppend(proc->history, PARSE_ACT_WRAP);
                    if (proc->history) {
                        proc->history->set = parentSet;
                        proc->history->retNode = edge;
                        proc->history->multiple = stackFrame.multiple;
                        proc->history->childMultiple =
                                edge->Node->multiple;
                    }

                    int nl = (parentSet->id == completedSet->id) ?
                             stackFrame.nestedLevel + 1 : 0;
                    proc->stack = immPushSet(proc->stack, nl,
                                             parentSet->trie, parentSet,
                                             stackFrame.multiple);

                    if (!proc->stack) {
                        proc->invalid = 1;
                    }
                    else if (edge->terminatePath) {
                        parserTerminalProcessNew(proc, candSet,
                                                 lookaheadTokenId, atEnd);
                    }
                    else if (atEnd ||
                             !parserStateCanConsume(proc,
                                                    lookaheadTokenId)) {
                        proc->invalid = 1;
                    }
                }
            }
        }
    }
    else {
        immStackFrame *top = immPeek(cand->stack);
        if (top && top->nestedLevel == 0) {
            tokenPathSet *completedSet = stackFrame.completedSet;
            if (completedSet && g_parentIndex) {
                int setIdx = (int)(completedSet - tokenPathSetArr);
                if (setIdx >= 0 && setIdx < tokenPathSetsNum) {
                    ParentSetIndex *plist = &g_parentIndex[setIdx];
                    for (int j = 0; j < plist->numParents; j++) {
                        if (plist->parents[j].parentSet != completedSet)
                            continue;

                        tokenPathTrie *edge =
                                plist->parents[j].trieEdge;
                        parserCandidate *proc = candidateClone(cand);
                        if (!proc)
                            continue;

                        candidateInsertBefore(proc, cand);
                        if (cand == *candSet)
                            *candSet = proc;

                        tokenPathTrie *p_t = proc->node;
                        proc->node = edge;
                        proc->terminalProcessed = 1;

                        proc->history = historyAppend(proc->history,
                                                      PARSE_ACT_WRAP);
                        if (proc->history) {
                            proc->history->set = completedSet;
                            proc->history->retNode = p_t;
                            proc->history->multiple =
                                    stackFrame.multiple;
                            proc->history->childMultiple =
                                    edge->Node->multiple;
                        }

                        proc->stack = immPushSet(
                                proc->stack,
                                stackFrame.nestedLevel + 1,
                                p_t, completedSet,
                                stackFrame.multiple);

                        if (!proc->stack) {
                            proc->invalid = 1;
                        }
                        else if (edge->terminatePath) {
                            parserTerminalProcessNew(
                                    proc, candSet,
                                    lookaheadTokenId, atEnd);
                        }
                        else if (atEnd ||
                                 !parserStateCanConsume(
                                         proc,
                                         lookaheadTokenId)) {
                            proc->invalid = 1;
                        }
                    }
                }
            }
        }
    }

    if (!immIsEmpty(cand->stack)) {
        if (cand->node && cand->node->terminatePath) {
            parserTerminalProcessNew(cand, candSet,
                                     lookaheadTokenId, atEnd);
        }
        else if (atEnd ||
                 !parserStateCanConsume(cand, lookaheadTokenId)) {
            cand->invalid = 1;
        }
    }
    else if (!atEnd) {
        cand->invalid = 1;
    }
}

/* Enter nonterminal `set` to consume token `tk`. All first-match edge
 * chains are enumerated via lookupFirstPaths(); each match yields a
 * candidate that records ENTER for the chain of nested sets, CONSUME for
 * the terminal, lands on the terminal's trie node and pushes the matching
 * immediate-stack frames before running parserTerminalProcessNew(). The
 * first overall match reuses `cand` in place (and sets *Matched); extra
 * chains are cloned from the pre-entry state and inserted into *candSet
 * ahead of `cand`. */
void enterSetDeepNew(parserCandidate *cand, tokenPathSet *set,
                     tokenPathTrie *returnNode, int wrapperMultiple,
                     token *tk, int *Matched,
                     parserCandidate **candSet,
                     int lookaheadTokenId, int atEnd) {
    struct firstMatchDescriptor *descs = NULL;
    int descN = lookupFirstPaths(set, tk->token_id, &descs);

    if (descN > 0) {
        int firstOverall = !(*Matched);
        parserCandidate *snap = NULL;
        if (descN >= 2)
            snap = candidateClone(cand);

        for (int d = 0; d < descN; d++) {
            parserCandidate *proc;
            if (d == 0 && firstOverall) {
                proc = cand;
                *Matched = 1;
            } else {
                proc = candidateClone(snap ? snap : cand);
                if (proc) {
                    candidateInsertBefore(proc, cand);
                    if (cand == *candSet)
                        *candSet = proc;
                }
            }

            if (proc) {
                int m = descs[d].depth;
                struct tokenPathTrieSonNode *termEdge = descs[d].edges[m - 1];

                proc->history = historyAppend(proc->history, PARSE_ACT_ENTER);
                if (proc->history) {
                    proc->history->set = set;
                    proc->history->retNode = returnNode;
                    proc->history->multiple = wrapperMultiple;
                }
                proc->stack = immPushSet(proc->stack, 0, returnNode, set, wrapperMultiple);

                for (int j = 0; j < m - 1; j++) {
                    struct tokenPathTrieSonNode *edge = descs[d].edges[j];
                    tokenPathSet *subSet = edge->destination->Node->nestedTokenType;

                    proc->history = historyAppend(proc->history, PARSE_ACT_ENTER);
                    if (proc->history) {
                        proc->history->set = subSet;
                        proc->history->retNode = edge->destination;
                        proc->history->multiple = edge->destination->Node->multiple;
                    }
                    proc->stack = immPushSet(proc->stack, 0, edge->destination, subSet, edge->destination->Node->multiple);
                }

                proc->history = historyAppend(proc->history, PARSE_ACT_CONSUME);
                if (proc->history) {
                    proc->history->tk = tk;
                    proc->history->multiple = termEdge->destination->Node->multiple;
                }

                proc->node = termEdge->destination;
                proc->terminalProcessed = 0;
                parserTerminalProcessNew(proc, candSet,
                                         lookaheadTokenId, atEnd);
            }
        }

        if (snap)
            candidateFree(snap, 0);
    }
}

/* ------------------------------------------------------------------ */
/* parser entry point                                                 */
/* ------------------------------------------------------------------ */

/* Parse the scanner's token array (token_arr[0..token_num)) into a
 * parsedTokenNode forest, or return NULL when the stream is rejected. A
 * frontier of viable candidates is carried token by token: each candidate
 * either starts a top-level tree through a first-layer set (legal only
 * while it has no history), consumes a terminal edge of its current trie
 * node (including self-repeating multiple nodes), or descends into a
 * nonterminal via enterSetDeepNew(); the next token serves as one-token
 * lookahead for viability pruning. After the last token, the first
 * surviving candidate with an empty immediate stack has its history
 * replayed by rebuildTree(). */
parsedTokenNode* parser(token *token_arr, int token_num) {
    parserCandidate *currentFrontier = candidateCreate();
    if (!currentFrontier)
        return NULL;
    currentFrontier->terminalProcessed = 0;

    for (int i = 0; i < token_num; i++) {
        int atEnd = (i + 1 >= token_num);
        int lookaheadTokenId =
                atEnd ? -1 : token_arr[i + 1].token_id;

        if (!currentFrontier)
            return NULL;

        parserCandidate *nextFrontier = NULL;
        parserCandidate *nextTail = NULL;

        while (currentFrontier) {
            parserCandidate *cand = currentFrontier;
            currentFrontier = currentFrontier->next;
            if (currentFrontier)
                currentFrontier->last = NULL;

            cand->next = NULL;
            cand->last = NULL;

            candidateAppend(&nextFrontier, &nextTail, cand);

            int Matched = 0;

            if (cand->invalid) {
                Matched = 0;
            }
            else if (immIsEmpty(cand->stack) &&
                     cand->history == NULL) {
                /*
                 * FirstLayer entry is legal only for the initial candidate.
                 * A candidate with parse history has already completed its
                 * single top-level tree and must never restart here.
                 */
                parserCandidate *startSnap = candidateClone(cand);
                int j;
                for (j = 0; j < tokenPathSetsNum; j++) {
                    if (tokenPathSetArr[j].isFirstLayer == 0)
                        continue;

                    if (!Matched) {
                        enterSetDeepNew(cand, &tokenPathSetArr[j],
                                        tokenPathSetArr[j].trie, 0,
                                        &token_arr[i], &Matched,
                                        &nextFrontier,
                                        lookaheadTokenId, atEnd);
                    }
                    else {
                        int rootMatched = 0;
                        parserCandidate *rootCand =
                                candidateClone(startSnap ? startSnap : cand);
                        if (rootCand) {
                            candidateInsertBefore(rootCand, cand);
                            if (cand == nextFrontier)
                                nextFrontier = rootCand;
                            enterSetDeepNew(rootCand, &tokenPathSetArr[j],
                                            tokenPathSetArr[j].trie, 0,
                                            &token_arr[i], &rootMatched,
                                            &nextFrontier,
                                            lookaheadTokenId, atEnd);
                            if (!rootMatched) {
                                candidateUnlink(&nextFrontier, &nextTail,
                                                rootCand);
                                candidateFree(rootCand, 1);
                            }
                        }
                    }
                }
                if (startSnap)
                    candidateFree(startSnap, 1);
            }
            else {
                parserCandidate *snapMain = NULL;
                if (!immIsEmpty(cand->stack)) {
                    snapMain = (cand->node->Node && cand->node->Node->multiple) ||
                               (cand->node->sons != NULL) ? candidateClone(cand) : NULL;

                    tokenPathTrie *origNode = cand->node;
                    int origTerminalProcessed = cand->terminalProcessed;

                    if (origNode->Node && origNode->Node->multiple) {
                        if (origNode->Node->kind == 1) {
                            if (cand->node->Node->tokenType->id == token_arr[i].token_id) {
                                parserCandidate *proc = cand;
                                Matched = 1;
                                proc->history = historyAppend(proc->history, PARSE_ACT_CONSUME);
                                if (proc->history) {
                                    proc->history->tk = &token_arr[i];
                                    proc->history->multiple = 1;
                                }
                                proc->terminalProcessed = 0;
                                parserTerminalProcessNew(
                                        proc, &nextFrontier,
                                        lookaheadTokenId, atEnd);
                            }
                        }
                        if (origNode->Node->kind == 2 && origTerminalProcessed == 1) {
                            enterSetDeepNew(cand,
                                            origNode->Node->nestedTokenType,
                                            origNode, 1,
                                            &token_arr[i], &Matched,
                                            &nextFrontier,
                                            lookaheadTokenId, atEnd);
                        }
                    }

                    for (struct tokenPathTrieSonNode *p = origNode->sons; p; p = p->next) {
                        if (p->destination->Node->kind == 1) {
                            if (p->destination->Node->tokenType->id == token_arr[i].token_id) {
                                parserCandidate *proc;
                                if (!Matched) {
                                    proc = cand;
                                    Matched = 1;
                                }
                                else {
                                    proc = candidateClone(snapMain ? snapMain : cand);
                                    if (proc) {
                                        candidateInsertBefore(proc, cand);
                                        if (cand == nextFrontier)
                                            nextFrontier = proc;
                                    }
                                }
                                if (proc) {
                                    proc->history = historyAppend(proc->history, PARSE_ACT_CONSUME);
                                    if (proc->history) {
                                        proc->history->tk = &token_arr[i];
                                        proc->history->multiple = p->destination->Node->multiple;
                                    }
                                    proc->node = p->destination;
                                    proc->terminalProcessed = 0;
                                    parserTerminalProcessNew(
                                            proc, &nextFrontier,
                                            lookaheadTokenId, atEnd);
                                }
                            }
                        } else {
                            if (!Matched) {
                                enterSetDeepNew(
                                        cand,
                                        p->destination->Node->nestedTokenType,
                                        p->destination,
                                        p->destination->Node->multiple,
                                        &token_arr[i], &Matched,
                                        &nextFrontier,
                                        lookaheadTokenId, atEnd);
                            } else {
                                int nestMatched = 0;
                                parserCandidate *procNest = candidateClone(snapMain ? snapMain : cand);
                                if (procNest) {
                                    candidateInsertBefore(procNest, cand);
                                    if (cand == nextFrontier)
                                        nextFrontier = procNest;
                                    enterSetDeepNew(procNest,
                                                    p->destination->Node->nestedTokenType,
                                                    p->destination,
                                                    p->destination->Node->multiple,
                                                    &token_arr[i],
                                                    &nestMatched,
                                                    &nextFrontier,
                                                    lookaheadTokenId, atEnd);
                                    if (!nestMatched) {
                                        candidateUnlink(&nextFrontier,
                                                        &nextTail,
                                                        procNest);
                                        candidateFree(procNest, 1);
                                    } else {
                                        Matched = 1;
                                    }
                                }
                            }
                        }
                    }
                }

                if (snapMain) {
                    candidateFree(snapMain, 1);
                    snapMain = NULL;
                }
            }

            if (!Matched) {
                candidateUnlink(&nextFrontier, &nextTail, cand);
                candidateFree(cand, 1);
            }
        }

        candidatePruneInvalid(&nextFrontier, &nextTail);

        if (!nextFrontier)
            return NULL;

        currentFrontier = nextFrontier;
    }

    parsedTokenNode *parsedTokens = NULL;
    parserCandidate *cand = currentFrontier;
    while (cand) {
        parserCandidate *candNext = cand->next;
        if (!cand->invalid && immIsEmpty(cand->stack) &&
            parsedTokens == NULL) {
            parsedTokens = rebuildTree(cand->history);
        }
        candidateFree(cand, 1);
        cand = candNext;
    }
    currentFrontier = NULL;

    if (parsedTokens == NULL)
        return NULL;
    return parsedTokens;
}

/* ------------------------------------------------------------------ */
/* tree copying and self-nesting flattening                           */
/* ------------------------------------------------------------------ */

/* Copy the scalar payload of `src` into `dst`: geometry and id fields, a
 * fresh tokenPathType copy, and the terminal text (kind-1 nodes only).
 * All child/sibling links of dst are cleared. */
void copyParsedTokenNodeData(parsedTokenNode* dst, parsedTokenNode* src){
    if(dst == NULL || src == NULL)
        return;
    dst->layer = src->layer;
    dst->size = src->size;
    dst->depth = src->depth;
    if(src->type != NULL){
        dst->type = malloc(sizeof (tokenPathType));
        dst->type->kind = src->type->kind;
        dst->type->tokenType = src->type->tokenType;
        dst->type->nestedTokenType = src->type->nestedTokenType;
        dst->type->nestedTokenPath = src->type->nestedTokenPath;
        dst->type->multiple = src->type->multiple;
    }
    else
        dst->type = NULL;
    dst->id = src->id;
    dst->itemsNum = src->itemsNum;
    if(src->token != NULL && src->type != NULL && src->type->kind == 1){
        size_t token_len = strlen(src->token) + 1;
        dst->token = calloc(token_len, sizeof (char));
        dst->token = strcpy(dst->token, src->token);
    }
    else {
        dst->token = NULL;
    }
    dst->nextLayer = NULL;
    dst->lastLayer = NULL;
    dst->nextNode = NULL;
    dst->lastNode = NULL;
}

/* Deep-copy a whole subtree (first the child chain, then the sibling
 * chain), rewiring the lastLayer/lastNode back-links to the new nodes.
 * Returns the copy, or NULL on allocation failure. */
parsedTokenNode* copyParsedTokenTree(parsedTokenNode* src){
    if(src == NULL)
        return NULL;
    parsedTokenNode* dst = malloc(sizeof(parsedTokenNode));
    if(dst == NULL)
        return NULL;
    copyParsedTokenNodeData(dst, src);
    if(src->nextLayer != NULL){
        dst->nextLayer = copyParsedTokenTree(src->nextLayer);
        if(dst->nextLayer != NULL)
            dst->nextLayer->lastLayer = dst;
    }
    if(src->nextNode != NULL){
        dst->nextNode = copyParsedTokenTree(src->nextNode);
        if(dst->nextNode != NULL){
            dst->nextNode->lastNode = dst;
            dst->nextNode->lastLayer = dst->lastLayer;
        }
    }
    return dst;
}

/* Post-copy fixup: within every sibling chain, each node's lastLayer must
 * point at the shared parent rather than at the previous sibling. */
void copyParsedTokenTreeLevelProcess(parsedTokenNode *node){
    if(node == NULL)
        return;
    for(parsedTokenNode *p = node; p != NULL; p = p->nextNode){
        if(p->nextLayer != NULL)
            copyParsedTokenTreeLevelProcess(p->nextLayer);
        if(p->nextNode != NULL)
            p->nextNode->lastLayer = p->lastLayer;
    }
}

/* Flatten redundant self-nesting left by repeated set instances: a child
 * of `root` instantiating the same set on the same token path as `root`
 * is spliced out so its children become direct children of `root` (one
 * parallel repetition level). Terminal children are skipped; the walk
 * recurses into the remaining children. */
void parallelSelfNesting(parsedTokenNode *root){
    if(root == NULL)
        return;
    if(root->type->kind == 1)
        return;
    int tokenTypeId, tokenPathId;
    tokenTypeId = root->type->nestedTokenType->id;
    tokenPathId = root->type->nestedTokenPath->tokenPathIndex;
    parsedTokenNode *parallelP = NULL;
    for(parsedTokenNode *p = root->nextLayer; p != NULL; p = p->nextNode){
        if(parallelP != NULL){
            p = parallelP;
            parallelP = NULL;
        }
        if(p->type->kind == 1)
            continue;
        if(p->type->nestedTokenType->id == tokenTypeId && p->type->nestedTokenPath->tokenPathIndex == tokenPathId){
            parallelP = p->nextLayer;
            if(p->lastNode)
                p->lastNode->nextNode = parallelP;
            else
                root->nextLayer = parallelP;
            for(parsedTokenNode *q = parallelP; q != NULL; q = q->nextNode){
                q->lastLayer = root;
                if(q->nextNode == NULL){
                    q->nextNode = p->nextNode;
                    if(q->nextNode)
                        q->nextNode->lastNode = q;
                    break;
                }
            }
            if(p->type->kind == 1)
                free(p->token);
            free(p->type);
            free(p);
            p = parallelP;
        }
        else
            parallelSelfNesting(p);
    }
}


/* ------------------------------------------------------------------ */
/* error reporting                                                    */
/* ------------------------------------------------------------------ */

/* Default grammar/parser error callback: report on stderr and terminate
 * the process when `end` is set. */
void parserErrorProcess(char *str, bool end){
    fprintf(stderr, "[!] %s\n", str);
    if(end == 1){
        fprintf(stderr, "Parser Terminated...\n");
        exit(-1);
    }
}
