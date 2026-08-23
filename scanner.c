/*
 * scanner.c — FSM-based lexer with a parallel keyword Trie.
 *
 * Lexical layer of the AFLMAE grammar-aware fuzzing framework.  Loads the
 * token classes from TokenType.rule (effective = 0 discarded separator
 * material, 1 recognized by the FSM, 2 fixed keyword list) and the
 * byte-level automaton from FSM.rule via readToken()/readFSM().  Lexical
 * recognition runs two parallel recognizers over the same bytes: the
 * general-token FSM and a keyword Trie built from the effective = 2
 * literals; at a token boundary an exact complete keyword match wins over
 * the FSM accepting-state type.  scanner() flattens a seed file into a
 * token array (dropping effective = 0 types), findDiscardedTokenSeparator()
 * recovers discarded separators between kept tokens, getTokenNeighborhood()
 * feeds the PR mutator, and generateRandomToken() feeds the Generator.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "constant.h"
#include "scanner.h"
#include "queue.h"
#include "rb_tree.h"

/* ------------------------------------------------------------------ */
/* internal data structures and global lexer state                     */
/* ------------------------------------------------------------------ */

typedef struct stateNodeList stateNodeList;
typedef struct tokenNodeList tokenNodeList;
typedef struct sourceCodeNode sourceCodeNode;
typedef struct stateNode stateNode;
typedef struct trieNode trieNode;
typedef struct separatorSearchNode separatorSearchNode;

/* One byte of a token's text, chained as a singly linked list. */
struct sourceCodeNode{
    char val;
    struct sourceCodeNode *next;
};

/* One FSM state: accepting token class (NULL = non-accepting), byte
 * transitions, owning stateNodeList entry (gives the rule id), per-byte
 * new-token flags (newState != 0 opens a new token) and BFS distance
 * from the start state (cnt, filled by getMinTokenLength()). */
struct stateNode{
    tokenTypeNode *token;
    stateNode *trans_next[256];
    stateNodeList *father;
    bool newState[256];
    int cnt;
};

/* Id-addressable list of every FSM state loaded from FSM.rule. */
struct stateNodeList{
    int id;
    stateNode *node;
    stateNodeList *next;
};

/* Token under construction: char list, resolved type, byte size and
 * source position (line / column). */
struct tokenNodeList{
    sourceCodeNode *value;
    tokenTypeNode *type;
    int size, line, column;
    struct tokenNodeList *next;
};

/* Keyword Trie node; token != NULL marks the end of a complete keyword. */
struct trieNode{
    tokenTypeNode *token;
    trieNode* son[256];
};

/* BFS work item for getMinTokenLength(): an FSM state plus the bytes
 * of the shortest path that reached it. */
struct queueFSMNode{
    char *str;
    stateNode *stateNode;
};

/* BFS node for findDiscardedTokenSeparator(): a combined (FSM state,
 * keyword Trie node) position plus parent index, depth and the byte
 * that entered it, so the separator can be reconstructed. */
struct separatorSearchNode {
    stateNode *fsm;
    trieNode *keyword;
    int parent;
    int depth;
    unsigned char byte;
};


/* Global lexer state: FSM entry state, state list, token-class list,
 * token list under construction, keyword Trie root, token counter. */
stateNode *startFsm = NULL;
stateNodeList *stateNodes = NULL;
tokenTypeNode *tokenTypes = NULL;
tokenNodeList *tokens = NULL;
trieNode *keywordRoot = NULL;

int tokenNum = 0;

/* ------------------------------------------------------------------ */
/* token classes and keyword Trie (TokenType.rule)                     */
/* ------------------------------------------------------------------ */

/* Insert one keyword into the keyword Trie, storing the owning token
 * class at the terminal node so an exact complete match can win over
 * the FSM accepting state at a token boundary. */
void addKeyword(char * str, tokenTypeNode * token){
    trieNode *p = keywordRoot;
    for(char *ch = str; *ch != '\0'; ch++){
        unsigned char byte = (unsigned char)*ch;
        if(p->son[byte] == NULL){
            p->son[byte] = (trieNode*) malloc(sizeof(trieNode));
            if(p->son[byte] == NULL)
                return;
            memset(p->son[byte]->son, 0, sizeof(p->son[byte]->son));
            p->son[byte]->token = NULL;
        }
        p = p->son[byte];
    }
    p->token = token;
}

/*
 * Load the token classes from the TokenType.rule file at `location`.
 * Each entry carries an id, an `effective` flag (0 = discarded separator
 * material, 1 = recognized by the FSM, 2 = fixed keyword list) and an
 * identify name.  For effective == 2 classes every literal is copied
 * and inserted into the keyword Trie (addKeyword), and the shortest
 * literal is recorded in minLength / minToken.  `errorFunc` is invoked
 * as a fatal error when the file cannot be opened.
 */
void readToken(const char *location, void (*errorFunc)(char *, bool)){
    FILE *fin = fopen(location, "r");
    if(fin == NULL){
        if(errorFunc != NULL)
            errorFunc("Token Read Error!", 1);
        return;
    }
    keywordRoot = (trieNode*) malloc(sizeof(trieNode));
    memset(keywordRoot->son, 0, sizeof(keywordRoot->son));
    keywordRoot->token = NULL;
    int T = 0;
    fscanf(fin, "%d", &T);
    while(T--){
        tokenTypeNode *p = (tokenTypeNode*) malloc(sizeof(tokenTypeNode));
        p->minLength = -1;
        p->minToken = NULL;
        fscanf(fin, "%d", &p->id);
        fscanf(fin, "%d", &p->effective);
        fscanf(fin, "%s", p->identify);
        if(p->effective == 2){
            int t;
            fscanf(fin, "%d", &t);
            p->keywords = calloc(t, sizeof(char*));
            p->keywordsCount = t;
            for(int i = 0; i < t; i++){
                char str[TOKEN_KEYWORD_LENGTH];
                fscanf(fin, "%s", str);
                int len = strlen(str);
                p->keywords[i] = calloc(len + 1, sizeof (char));
                strcpy(p->keywords[i], str);
                if(p->minLength == -1 || len < p->minLength) {
                    p->minLength = len;
                    if(p->minToken != NULL)
                        p->minToken = NULL;
                    p->minToken = p->keywords[i];
                }
                addKeyword(str, p);
            }
        }
        else
            p->keywords = NULL;
        p->next = tokenTypes;
        tokenTypes = p;
    }
    fclose(fin);
}

/* ------------------------------------------------------------------ */
/* lookup helpers                                                      */
/* ------------------------------------------------------------------ */

/* Return the FSM state carrying the given rule id, or NULL if absent. */
stateNode* findState(int id){
    for(stateNodeList *p = stateNodes; p != NULL; p = p->next)
        if(p->id == id)
            return p->node;
    return NULL;
}

/* Return the token class whose identify equals `identify`, or NULL. */
tokenTypeNode* findTokenType(char *identify){
    for(tokenTypeNode *p = tokenTypes; p != NULL; p = p->next)
        if(strcmp(p->identify, identify) == 0)
            return p;
    return NULL;
}

/* ------------------------------------------------------------------ */
/* discarded-token separator search                                    */
/* ------------------------------------------------------------------ */

/* Advance one byte in the keyword Trie; NULL-safe so a lost Trie
 * branch stays lost, mirroring a dead FSM transition. */
trieNode *separatorTrieNext(trieNode *node,
                                   unsigned char byte) {
    return node ? node->son[byte] : NULL;
}

/*
 * Resolve the token type for a completed walk over `text`: an exact,
 * complete keyword Trie match takes precedence over the accepting FSM
 * state's own type, mirroring the recognizer arbitration in scanner().
 * Returns NULL when neither recognizer claims the text.
 */
tokenTypeNode *separatorResolvedType(const char *text,
                                            stateNode *endState) {
    trieNode *keyword = keywordRoot;

    for (size_t i = 0;
         text[i] != '\0' && keyword != NULL;
         i++) {
        keyword = keyword->son[(unsigned char)text[i]];
    }

    if (keyword != NULL && keyword->token != NULL)
        return keyword->token;

    return endState ? endState->token : NULL;
}

/*
 * Check that `text` is consumed as exactly one token (a new-token edge
 * is only legal on the first byte) and that some type resolves for it;
 * on success store the accepting FSM state in *endState.  Returns 1 on
 * success, 0 otherwise.
 */
bool separatorWalkSingleToken(const char *text, stateNode **endState) {
    if (text == NULL || text[0] == '\0' || startFsm == NULL)
        return 0;

    stateNode *state = startFsm;

    for (size_t i = 0; text[i] != '\0'; i++) {
        unsigned char byte = (unsigned char)text[i];

        if (state->trans_next[byte] == NULL)
            return 0;

        if (i != 0 && state->newState[byte] != 0)
            return 0;

        state = state->trans_next[byte];
    }

    if (separatorResolvedType(text, state) == NULL)
        return 0;

    if (endState != NULL)
        *endState = state;

    return 1;
}

/*
 * Check whether `text` can begin a fresh token once the previous token
 * ended in `state`: the first byte must cross a new-token edge, no
 * later byte may, and a type must resolve at the final state.
 */
bool separatorCanStartToken(stateNode *state, const char *text) {
    if (state == NULL || text == NULL || text[0] == '\0')
        return 0;

    unsigned char first = (unsigned char)text[0];

    if (state->trans_next[first] == NULL ||
        state->newState[first] == 0) {
        return 0;
    }

    state = state->trans_next[first];

    for (size_t i = 1; text[i] != '\0'; i++) {
        unsigned char byte = (unsigned char)text[i];

        if (state->trans_next[byte] == NULL ||
            state->newState[byte] != 0) {
            return 0;
        }

        state = state->trans_next[byte];
    }

    return separatorResolvedType(text, state) != NULL;
}


/* Has the (FSM state, Trie node) pair already been queued by the
 * separator BFS?  Used to keep the search finite. */
bool separatorPairSeen(const separatorSearchNode *nodes, size_t count, stateNode *fsm, trieNode *keyword) {
    for (size_t i = 0; i < count; i++) {
        if (nodes[i].fsm == fsm &&
            nodes[i].keyword == keyword) {
            return 1;
        }
    }
    return 0;
}

/*
 * Resolve the boundary between two complete tokens.  On success,
 * *separator receives either NULL (the tokens can be adjacent) or the
 * shortest malloc-ed discarded token that makes token2 start afresh.
 * Returning 0 is deliberately distinct from the adjacent case: it means
 * at least one input is invalid, allocation failed, or the lexer has no
 * discarded separator capable of preserving the boundary.
 */
int resolveDiscardedTokenSeparator(const char *token1, const char *token2,
                                   char **separator) {
    stateNode *afterToken1 = NULL;

    if (separator == NULL)
        return 0;
    *separator = NULL;

    if (!separatorWalkSingleToken(token1, &afterToken1) ||
        token2 == NULL || token2[0] == '\0') {
        return 0;
    }

    if (separatorCanStartToken(afterToken1, token2))
        return 1;

    size_t capacity = 64;
    size_t count = 0;
    size_t head = 0;

    separatorSearchNode *nodes =
            (separatorSearchNode *)malloc(
                    capacity * sizeof(separatorSearchNode));

    if (nodes == NULL)
        return 0;

    for (int value = 1; value < 256; value++) {
        unsigned char byte = (unsigned char)value;

        if (afterToken1->trans_next[byte] == NULL ||
            afterToken1->newState[byte] == 0) {
            continue;
        }

        stateNode *nextFsm =
                afterToken1->trans_next[byte];

        trieNode *nextKeyword =
                separatorTrieNext(keywordRoot, byte);

        if (separatorPairSeen(
                nodes, count, nextFsm, nextKeyword)) {
            continue;
        }

        if (count == capacity) {
            capacity *= 2;

            separatorSearchNode *larger =
                    (separatorSearchNode *)realloc(
                            nodes,
                            capacity *
                            sizeof(separatorSearchNode));

            if (larger == NULL) {
                free(nodes);
                return 0;
            }

            nodes = larger;
        }

        nodes[count++] = (separatorSearchNode){
                .fsm = nextFsm,
                .keyword = nextKeyword,
                .parent = -1,
                .depth = 1,
                .byte = byte
        };
    }

    while (head < count) {
        separatorSearchNode current = nodes[head];

        tokenTypeNode *type =
                (current.keyword != NULL &&
                 current.keyword->token != NULL)
                ? current.keyword->token
                : current.fsm->token;

        if (type != NULL &&
            type->effective == 0 &&
            separatorCanStartToken(current.fsm, token2)) {

            char *result =
                    (char *)malloc(
                            (size_t)current.depth + 1);

            if (result == NULL) {
                free(nodes);
                return 0;
            }

            result[current.depth] = '\0';

            int index = (int)head;

            for (int position = current.depth - 1;
                 position >= 0;
                 position--) {
                result[position] =
                        (char)nodes[index].byte;

                index = nodes[index].parent;
            }

            free(nodes);
            *separator = result;
            return 1;
        }

        for (int value = 1; value < 256; value++) {
            unsigned char byte = (unsigned char)value;

            if (current.fsm->trans_next[byte] == NULL ||
                current.fsm->newState[byte] != 0) {
                continue;
            }

            stateNode *nextFsm =
                    current.fsm->trans_next[byte];

            trieNode *nextKeyword =
                    separatorTrieNext(
                            current.keyword, byte);

            if (separatorPairSeen(
                    nodes, count,
                    nextFsm, nextKeyword)) {
                continue;
            }

            if (count == capacity) {
                capacity *= 2;

                separatorSearchNode *larger =
                        (separatorSearchNode *)realloc(
                                nodes,
                                capacity *
                                sizeof(separatorSearchNode));

                if (larger == NULL) {
                    free(nodes);
                    return 0;
                }

                nodes = larger;
            }

            nodes[count++] = (separatorSearchNode){
                    .fsm = nextFsm,
                    .keyword = nextKeyword,
                    .parent = (int)head,
                    .depth = current.depth + 1,
                    .byte = byte
            };
        }

        head++;
    }

    free(nodes);
    return 0;
}

/* Compatibility wrapper for callers that only care about a non-empty
 * separator.  New serialization code must use the status-returning API so
 * it does not confuse an impossible boundary with a directly valid one. */
char *findDiscardedTokenSeparator(const char *token1, const char *token2) {
    char *separator = NULL;
    if (!resolveDiscardedTokenSeparator(token1, token2, &separator))
        return NULL;
    return separator;
}

/* ------------------------------------------------------------------ */
/* FSM construction (FSM.rule)                                         */
/* ------------------------------------------------------------------ */

/*
 * BFS from the start state over the loaded FSM, recording for every
 * effective == 1 token class the shortest accepting string in
 * minLength / minToken (later used by generateRandomToken and by the
 * separator search prerequisites).  Each state's BFS distance is kept
 * in stateNode.cnt; states are visited once via an rb-tree set.
 */
void getMinTokenLength(){
    if(startFsm == NULL)
        return;
    Queue *queue = createQueue(sizeof (struct queueFSMNode*));
    if(queue == NULL)
        return;
    struct queueFSMNode *front = malloc(sizeof (struct queueFSMNode));
    if(front == NULL){
        destroyQueue(queue);
        return;
    }
    front->str = NULL;
    front->stateNode = startFsm;
    enqueue(queue, &front);
    int used = 1;
    rbTreeManager_t *visitor = NULL;
    rbTree_Create(&visitor, sizeof(stateNode*), compare_int, NULL);
    rbTree_AddNode(visitor, &startFsm, &used);
    startFsm->cnt = 0;
    while(!isQueueEmpty(queue)){
        struct queueFSMNode *state;
        dequeue(queue, &state);
        bool existNewState = 0;
        int currentCnt = state->stateNode->cnt;
        for(int i = 0; i < 256; i++){
            if(state->stateNode->trans_next[i] != NULL){
                int *visited = rbTree_Search(visitor, &state->stateNode->trans_next[i]);
                if(visited == NULL){
                    struct queueFSMNode *newState =
                            malloc(sizeof (struct queueFSMNode));
                    if(newState == NULL)
                        continue;
                    newState->stateNode = state->stateNode->trans_next[i];
                    newState->str = calloc(currentCnt + 2, sizeof (char));
                    if(newState->str == NULL){
                        free(newState);
                        continue;
                    }
                    if(state->str != NULL)
                        strcpy(newState->str, state->str);
                    newState->str[currentCnt] = i;
                    newState->str[currentCnt + 1] = '\0';
                    enqueue(queue, &newState);
                    rbTree_AddNode(visitor, &state->stateNode->trans_next[i], &used);
                    state->stateNode->trans_next[i]->cnt = currentCnt + 1;
                }
                if(state->stateNode->trans_next[i])
                    existNewState = 1;
            }
        }
        if(existNewState && state->stateNode->token){
            if(state->stateNode->token->effective == 1){
                if(state->stateNode->token->minLength <= 0){
                    state->stateNode->token->minLength = currentCnt;
                    state->stateNode->token->minToken = state->str;
                }
                else
                    if(state->stateNode->token->minLength > currentCnt){
                        state->stateNode->token->minLength = currentCnt;
                        free(state->stateNode->token->minToken);
                        state->stateNode->token->minToken = state->str;
                    }
            }
            else
                free(state->str);
        }
        free(state);
    }
}

/*
 * Load the byte-level automaton from the FSM.rule file at `location`:
 * first every state (identify '-' marks a non-accepting state) and the
 * start state id, then repeated transition blocks until a negative
 * count terminator.  Each transition stores its `con` flag in
 * newState[] (non-zero = the byte opens a new token).  Kinds: 1 = byte
 * range [w, w_t] from state uu to vv, 2 = copy all 256 edges of vv
 * into uu, 3/4 = byte vv from every accepting / non-accepting state to
 * uu, default = single byte w.  Finishes with getMinTokenLength().
 * `errorFunc` is invoked as a fatal error when the file cannot be read.
 */
void readFSM(const char *location, void (*errorFunc)(char *, bool)){
    FILE *fin = fopen(location, "r");
    if(fin == NULL){
        if(errorFunc != NULL)
            errorFunc("FSM Read Error!", 1);
        return;
    }
    int T = 0;
    fscanf(fin, "%d", &T);
    while(T--){
        stateNodeList *p = (stateNodeList*) malloc(sizeof(stateNodeList));
        fscanf(fin, "%d", &p->id);
        p->node = (stateNode*) malloc(sizeof(stateNode));
        p->next = stateNodes;
        memset(p->node->trans_next, 0, sizeof(p->node->trans_next));
        memset(p->node->newState, 0, sizeof(p->node->newState));
        char s[TOKEN_IDENTIFY_LENGTH];
        fscanf(fin, "%s", s);
        p->node->token = NULL;
        if(s[0] != '-')
            p->node->token = findTokenType(s);
        p->node->father = p;
        stateNodes = p;
    }
    fscanf(fin, "%d", &T);
    startFsm = findState(T);
    input:
    T = 0;
    fscanf(fin, "%d", &T);
    if(T < 0){
        fclose(fin);
        getMinTokenLength();
        return;
    }
    while(T--){
        int uu, kind, vv, w, w_t, con;
        fscanf(fin, "%d%d%d%d", &uu, &vv, &con, &kind);
        stateNode *u = findState(uu) , *v = findState(vv);
        if(kind == 1){
            fscanf(fin, "%d%d", &w, &w_t);
            for(int i=w; i<=w_t; i++){
                u->trans_next[i] = v;
                u->newState[i] = con;
            }
        }
        else if(kind == 2){
            for(int i=0; i<256; i++){
                u->newState[i] = con;
                u->trans_next[i] = v->trans_next[i];
            }
        }
        else if(kind == 3){
            int v_ = uu, w_ = vv;
            for(stateNodeList *p = stateNodes; p != NULL; p = p->next)
                if(p->node->token != NULL){
                    p->node->trans_next[w_] = findState(v_);
                    p->node->newState[w_] = con;
                }
        }
        else if(kind == 4){
            int v_ = uu, w_ = vv;
            for(stateNodeList *p = stateNodes; p != NULL; p = p->next)
                if(p->node->token == NULL){
                    p->node->trans_next[w_] = findState(v_);
                    p->node->newState[w_] = con;
                }
        }
        else{
            fscanf(fin, "%d", &w);
            u->trans_next[w] = v;
            u->newState[w] = con;
        }
    }
    goto input;
}

/*
 * Check that `str` is accepted by the FSM as exactly one complete
 * token: a new-token edge is legal only on the first byte (and a
 * new-token edge on the last byte must land in an accepting state).
 * Returns 1 for a valid single token, 0 otherwise.
 */
int isSingleToken(char *str) {
    stateNode *current = startFsm;
    int len = strlen(str);
    for (int i = 0; i < len; i++) {
        unsigned char c = str[i];
        if (current->trans_next[c] == NULL)
            return 0;
        if (current->newState[c] != 0){
            if (i == len - 1) {
                stateNode *next = current->trans_next[c];
                if (next->token == NULL)
                    return 0;
            }
            if(i != 0)
                return 0;
        }
        current = current->trans_next[c];
    }
    if (current->token == NULL)
        return 0;
    return 1;
}

/* Public type-aware companion to isSingleToken().  Keyword recognition has
 * the same precedence as scanner(), so semantic literals cannot be accepted
 * merely because they fit a broader identifier FSM class. */
tokenTypeNode *resolveSingleTokenType(const char *str) {
    stateNode *endState = NULL;
    if (!separatorWalkSingleToken(str, &endState))
        return NULL;
    return separatorResolvedType(str, endState);
}


/* ------------------------------------------------------------------ */
/* token neighborhood enumeration (PR mutator support)                 */
/* ------------------------------------------------------------------ */

/* Set by stopTokenNeighborhood() and checked after every callback so
 * an accepted candidate can end the enumeration early. */
static bool tokenNeighborhoodStopRequested = 0;

/* Ask the running getTokenNeighborhood() enumeration to abort before
 * its next callback invocation. */
void stopTokenNeighborhood(void){
    tokenNeighborhoodStopRequested = 1;
}

/*
 * Enumerate every single-edit neighbour of `token` that is itself a
 * single token, reporting each candidate to
 * callFunc(candidate, opKind, pos, byte) with opKind 0 = delete the
 * byte at pos, 1 = insert byte before pos, 2 = replace byte at pos.
 * Edits are limited to bytes whose transitions keep the walk inside
 * the same state family, and every candidate is validated with
 * isSingleToken() first; the callback owns the candidate string.
 * Insertion after the final byte is covered by the trailing loop.
 * Used by the PR mutator for terminal-token candidates;
 * stopTokenNeighborhood() aborts the enumeration.
 */
void getTokenNeighborhood(char *token, void(*callFunc)(char *, int, int, int)){
    if(token == NULL || callFunc == NULL || startFsm == NULL)
        return;

    tokenNeighborhoodStopRequested = 0;
    int index;
    stateNode *currentFsm = startFsm;
    for(index = 0; token[index] != '\0'; index++){
        unsigned char currentByte = (unsigned char)token[index];
        unsigned char nextByte = (unsigned char)token[index + 1];
        if(currentFsm->trans_next[currentByte] == NULL)
            return;
        int nextStateId = currentFsm->trans_next[currentByte]->father->id;
        if(token[index+1] == '\0'){
            if(nextStateId == currentFsm->father->id){
                char *tokenNeighborhood = calloc(sizeof(char), strlen(token));
                if(tokenNeighborhood == NULL)
                    return;
                int cnt = 0;
                for(int i=0; i<index; i++)
                    tokenNeighborhood[cnt++] = token[i];
                for(int i=index+1; token[i] != '\0'; i++)
                    tokenNeighborhood[cnt++] = token[i];
                tokenNeighborhood[cnt] = '\0';
                if(isSingleToken(tokenNeighborhood)){
                    callFunc(tokenNeighborhood, 0, index, 0);
                    if(tokenNeighborhoodStopRequested)
                        return;
                } else
                    free(tokenNeighborhood);
            }
        }
        else if(currentFsm->trans_next[nextByte] != NULL && currentFsm->trans_next[nextByte]->father->id == nextStateId){
            char *tokenNeighborhood = calloc(sizeof(char), strlen(token));
            if(tokenNeighborhood == NULL)
                return;
            int cnt = 0;
            for(int i=0; i<index; i++)
                tokenNeighborhood[cnt++] = token[i];
            for(int i=index+1; token[i] != '\0'; i++)
                tokenNeighborhood[cnt++] = token[i];
            tokenNeighborhood[cnt] = '\0';
            if(isSingleToken(tokenNeighborhood)){
                callFunc(tokenNeighborhood, 0, index, 0);
                if(tokenNeighborhoodStopRequested)
                    return;
            } else
                free(tokenNeighborhood);
        }
        for(int i=0; i<256; i++){
            if(i == 0)
                continue;
            if(currentFsm->trans_next[i] == NULL)
                continue;
            if(currentFsm->trans_next[i]->trans_next[currentByte] != NULL && !currentFsm->trans_next[i]->newState[currentByte])
                if(currentFsm->trans_next[i]->trans_next[currentByte]->father->id == nextStateId){
                    char *tokenNeighborhood = calloc(sizeof(char), strlen(token) + 2);
                    if(tokenNeighborhood == NULL)
                        return;
                    int cnt = 0;
                    for(int j=0; j<index; j++)
                        tokenNeighborhood[cnt++] = token[j];
                    tokenNeighborhood[cnt++] = i;
                    for(int j=index; token[j] != '\0'; j++){
                        tokenNeighborhood[cnt++] = token[j];
                    }
                    tokenNeighborhood[cnt] = '\0';
                    if(isSingleToken(tokenNeighborhood)){
                        //printf("insert %c:", index);
                        callFunc(tokenNeighborhood, 1, index, i);
                        if(tokenNeighborhoodStopRequested)
                            return;
                    }
                    else
                        free(tokenNeighborhood);
                }
            if(currentFsm->trans_next[i]->father->id == nextStateId){
                if(i == currentByte)
                    continue;
                char *tokenNeighborhood = calloc(sizeof(char), strlen(token) + 1);
                if(tokenNeighborhood == NULL)
                    return;
                strcpy(tokenNeighborhood, token);
                tokenNeighborhood[index] = i;
                if(isSingleToken(tokenNeighborhood)){
                    //printf("replace %c:", index);
                    callFunc(tokenNeighborhood, 2, index, i);
                    if(tokenNeighborhoodStopRequested)
                        return;
                }
                else
                    free(tokenNeighborhood);
            }
        }
        currentFsm = currentFsm->trans_next[currentByte];
    }
    for(int i=0; i<256; i++){
        if(i == 0)
            continue;
        if(currentFsm->trans_next[i] == NULL)
            continue;
        if(currentFsm->trans_next[i]->father->id == currentFsm->father->id){
            char *tokenNeighborhood = calloc(sizeof(char), strlen(token) + 2);
            if(tokenNeighborhood == NULL)
                return;
            strcpy(tokenNeighborhood, token);
            tokenNeighborhood[strlen(token)] = i;
            tokenNeighborhood[strlen(token) + 1] = '\0';
            if(isSingleToken(tokenNeighborhood)){
                callFunc(tokenNeighborhood, 1, (int)strlen(token), i);
                if(tokenNeighborhoodStopRequested)
                    return;
            } else
                free(tokenNeighborhood);
        }
    }
}

/*
 * Validate and materialize one requested operation using exactly the same
 * local FSM-state-family conditions as getTokenNeighborhood().  This lets a
 * caller that already knows the desired position and byte avoid enumerating
 * the complete neighborhood without broadening the accepted candidate set.
 */
static char *getTokenNeighborByOperation(const char *token,
                                  int opKind,
                                  int opPos,
                                  int opByte){
    if(token == NULL || startFsm == NULL)
        return NULL;

    int tokenLen = (int)strlen(token);
    if(opKind == 0){
        if(opPos < 0 || opPos >= tokenLen)
            return NULL;
    }
    else if(opKind == 1){
        if(opPos < 0 || opPos > tokenLen ||
           opByte <= 0 || opByte >= 256)
            return NULL;
    }
    else if(opKind == 2){
        if(opPos < 0 || opPos >= tokenLen ||
           opByte <= 0 || opByte >= 256 ||
           (unsigned char)token[opPos] == (unsigned char)opByte)
            return NULL;
    }
    else
        return NULL;

    stateNode *currentFsm = startFsm;
    for(int index = 0; index < opPos; index++){
        unsigned char currentByte = (unsigned char)token[index];
        if(currentFsm->trans_next[currentByte] == NULL)
            return NULL;
        currentFsm = currentFsm->trans_next[currentByte];
    }

    char *candidate = NULL;
    if(opPos == tokenLen){
        /* Only insertion is valid after the final byte. */
        stateNode *insertState =
                currentFsm->trans_next[(unsigned char)opByte];
        if(opKind != 1 || insertState == NULL ||
           insertState->father->id != currentFsm->father->id)
            return NULL;

        candidate = (char*)calloc(sizeof(char), (size_t)tokenLen + 2);
        if(candidate == NULL)
            return NULL;
        memcpy(candidate, token, (size_t)tokenLen);
        candidate[tokenLen] = (char)(unsigned char)opByte;
        candidate[tokenLen + 1] = '\0';
    }
    else{
        unsigned char currentByte = (unsigned char)token[opPos];
        unsigned char nextByte = (unsigned char)token[opPos + 1];
        stateNode *originalNext = currentFsm->trans_next[currentByte];
        if(originalNext == NULL)
            return NULL;
        int nextStateId = originalNext->father->id;

        if(opKind == 0){
            bool allowed;
            if(opPos + 1 == tokenLen)
                allowed = nextStateId == currentFsm->father->id;
            else
                allowed = currentFsm->trans_next[nextByte] != NULL &&
                          currentFsm->trans_next[nextByte]->father->id ==
                                  nextStateId;
            if(!allowed)
                return NULL;

            candidate = (char*)calloc(sizeof(char), (size_t)tokenLen);
            if(candidate == NULL)
                return NULL;
            if(opPos > 0)
                memcpy(candidate, token, (size_t)opPos);
            if(opPos + 1 < tokenLen)
                memcpy(candidate + opPos, token + opPos + 1,
                       (size_t)(tokenLen - opPos - 1));
            candidate[tokenLen - 1] = '\0';
        }
        else if(opKind == 1){
            stateNode *insertState =
                    currentFsm->trans_next[(unsigned char)opByte];
            if(insertState == NULL ||
               insertState->trans_next[currentByte] == NULL ||
               insertState->newState[currentByte] ||
               insertState->trans_next[currentByte]->father->id !=
                       nextStateId)
                return NULL;

            candidate = (char*)calloc(
                    sizeof(char), (size_t)tokenLen + 2);
            if(candidate == NULL)
                return NULL;
            if(opPos > 0)
                memcpy(candidate, token, (size_t)opPos);
            candidate[opPos] = (char)(unsigned char)opByte;
            memcpy(candidate + opPos + 1, token + opPos,
                   (size_t)(tokenLen - opPos));
            candidate[tokenLen + 1] = '\0';
        }
        else{
            stateNode *replacement =
                    currentFsm->trans_next[(unsigned char)opByte];
            if(replacement == NULL ||
               replacement->father->id != nextStateId)
                return NULL;

            candidate = (char*)calloc(
                    sizeof(char), (size_t)tokenLen + 1);
            if(candidate == NULL)
                return NULL;
            memcpy(candidate, token, (size_t)tokenLen + 1);
            candidate[opPos] = (char)(unsigned char)opByte;
        }
    }

    if(!isSingleToken(candidate)){
        free(candidate);
        return NULL;
    }
    return candidate;
}

/* ------------------------------------------------------------------ */
/* token list construction                                             */
/* ------------------------------------------------------------------ */

/*
 * Append a fresh empty token node after *current in the global `tokens`
 * list (the first node also anchors the list head) and aim
 * *currentCodeNode at its first character slot, starting a new token at
 * the given line / column.
 */
void addTokenNode(tokenNodeList **current, sourceCodeNode **currentCodeNode, int line, int column){
    tokenNum++;
    if(*current == NULL){
        tokens = (tokenNodeList*) malloc(sizeof(tokenNodeList));
        tokens->type = NULL;
        tokens->next = NULL;
        tokens->size = 0;
        tokens->line = line;
        tokens->column = column;
        tokens->value = (sourceCodeNode*) malloc(sizeof(sourceCodeNode));
        tokens->value->next = NULL;
        *current = tokens;
    }
    else{
        (*current)->next = (tokenNodeList*) malloc(sizeof(tokenNodeList));
        (*current) = (*current)->next;
        (*current)->next = NULL;
        (*current)->type = NULL;
        (*current)->size = 0;
        (*current)->line = line;
        (*current)->column = column;
        (*current)->value = (sourceCodeNode*) malloc(sizeof(sourceCodeNode));
        (*current)->value->next = NULL;
    }
    (*currentCodeNode) = (*current)->value;
}

/* Append one input byte to the character list of the token currently
 * under construction. */
void addSourceCodeUnit(sourceCodeNode **current, char value){
    (*current)->val = value;
    (*current)->next = malloc(sizeof(sourceCodeNode));
    (*current) = (*current)->next;
    (*current)->next = NULL;
}

/* ------------------------------------------------------------------ */
/* seed tokenization (scanner)                                         */
/* ------------------------------------------------------------------ */

/*
 * Tokenize the seed file at `location` into *tokenArr by running the
 * two parallel recognizers byte by byte: the FSM advances while a Trie
 * pointer tracks the longest keyword prefix; at a new-token edge the
 * type comes from the FSM accepting state unless the Trie sits exactly
 * on a complete keyword, which then wins.  Bytes with no transition
 * accumulate into an unrecognizable token reported through errorFunc;
 * any lexical error returns -1.  On success nodes whose type is
 * effective == 0 (discarded separators) are dropped and the rest are
 * flattened into a malloc-ed token array (identify, value bytes,
 * position, size, class id, effective kind); returns the kept token
 * count and consumes the internal token list.
 */
int scanner(char *location, token **tokenArr, void (*errorFunc)(char *, bool)){
    tokenNum = 0;
    FILE *fin = fopen(location, "r");
    if(fin == NULL){
        if(errorFunc != NULL)
            errorFunc("Input Open Error!", 1);
        return -1;
    }
    stateNode *currentFsm = startFsm;
    tokenNodeList *currentToken = tokens;
    sourceCodeNode *currentCodeNode = NULL;
    short ch = fgetc(fin);
    int line = 1, column = 0, errorToken = 0, errorTokenNum = 0;
    void callError(){
        if(errorFunc != NULL){
            currentToken->size++;
            char *errinf = calloc(currentToken->size + 100, sizeof(char));
            sprintf(errinf, "'");
            for(sourceCodeNode *r = currentToken->value; r->next != NULL; r=r->next)
                sprintf(errinf + strlen(errinf), "%c", r->val);
            sprintf(errinf + strlen(errinf), "' is unrecognizable in line %d, column %d.", currentToken->line, currentToken->column);
            errorFunc(errinf, 0);
        }
    };
    addTokenNode(&currentToken, &currentCodeNode, line, column + 1);
    trieNode *keywordTreeP = keywordRoot;
    while(ch >= 0){
        if(ch == '\n'){
            line++;
            column = -1;
        }
        column++;
        if(currentFsm->trans_next[ch] == NULL){
            errorToken = 1;
            currentToken->size++;
            addSourceCodeUnit(&currentCodeNode, ch);
            ch = fgetc(fin);
            continue;
        }
        if(currentFsm->newState[ch] != 0){
            currentToken->type = currentFsm->token;
            if(keywordTreeP != NULL && keywordTreeP->token != NULL){
                errorToken = 0;
                currentToken->type = keywordTreeP->token;
            }
            else if(errorToken == 1 || currentFsm->newState[ch] < 0){
                errorToken = 0;
                callError();
                errorTokenNum++;
            }
            addTokenNode(&currentToken, &currentCodeNode, line, column);
            keywordTreeP = keywordRoot;
        }
        currentToken->size++;
        addSourceCodeUnit(&currentCodeNode, ch);
        currentFsm = currentFsm->trans_next[ch];
        if(keywordTreeP != NULL && keywordTreeP->son[ch] != NULL)
            keywordTreeP = keywordTreeP->son[ch];
        else
            keywordTreeP = NULL;
        ch = fgetc(fin);
    }
    currentToken->type = currentFsm->token;
    if(keywordTreeP != NULL && keywordTreeP->token != NULL){
        errorToken = 0;
        currentToken->type = keywordTreeP->token;
    }
    if(currentToken->type == NULL || errorToken == 1){
        callError();
        errorTokenNum++;
    }
    if(errorTokenNum > 0){
        char errinf[200];
        sprintf(errinf, "Lexical Errors: %d", errorTokenNum);
        errorFunc(errinf, 0);
        return -1;
    }
    fclose(fin);
    token *token = calloc(tokenNum + 1, sizeof(*token));
    int i = 0;
    for(tokenNodeList *p = tokens; p != NULL;){
        if(p->type->effective != 0){
            token[i].tokenIdentify = NULL;
            token[i].tokenIdentify = p->type->identify;
            strcpy(token[i].tokenIdentify, p->type->identify);
            token[i].value = (char*) calloc(sizeof(char), (p->size + 1));
            char *s = token[i].value;
            for(sourceCodeNode *r = p->value; r->next != NULL; r=r->next, s++)
                sprintf(s, "%c", r->val);
            s = NULL;
            token[i].line = p->line;
            token[i].column = p->column;
            token[i].size = p->size;
            token[i].token_id = p->type->id;
            token[i].token_type = p->type->effective;
            i++;
        }
        tokenNodeList *t = p->next;
        free(p);
        p = t;
    }
    *tokenArr = token;
    tokens = NULL;
    return i;
}

/* ------------------------------------------------------------------ */
/* random token generation (Generator support)                         */
/* ------------------------------------------------------------------ */

/*
 * Produce a malloc-ed random token belonging to token class `type`.
 * Keyword classes (effective == 2) return a uniformly chosen literal
 * from their list; otherwise a bounded random walk over the FSM tries
 * to reach an accepting state of `type`, backtracking to the last
 * accepting position whenever another class is hit first. Every result,
 * including minToken fallback, is accepted only when the Scanner's full
 * keyword-precedence resolution maps it back to `type`; otherwise NULL is
 * returned instead of creating a tree whose type changes after output.
 */
char* generateRandomToken(tokenTypeNode *type) {
    if (type == NULL)
        return NULL;

    if (type->keywords != NULL && type->keywordsCount > 0) {
        int start = rand() % type->keywordsCount;
        for (int offset = 0; offset < type->keywordsCount; offset++) {
            int idx = (start + offset) % type->keywordsCount;
            if (resolveSingleTokenType(type->keywords[idx]) == type)
                return strdup(type->keywords[idx]);
        }
        return NULL;
    }

    for (int attempt = 0; attempt < MAX_ATTEMPTS; attempt++) {
        char buf[MAX_TOKEN_LEN];
        int pos = 0, newState = 1;
        stateNode *cur = startFsm, *lastAcceptCur = NULL;
        int lastAcceptPos = -1, backAttempt = 0, supplyStep = 0;

        while (pos < MAX_TOKEN_LEN - 5) {
            int choices[256];
            int cnt = 0;
            for (int i = 0; i < 256; i++) {
                if (cur->trans_next[i] != NULL && (cur->newState[i] == 0 || newState)) {
                    choices[cnt++] = i;
                }
            }
            newState = 0;

            if (cnt == 0)
                break;

            int ch = choices[rand() % cnt];
            buf[pos++] = (char)ch;
            cur = cur->trans_next[ch];

            if (cur->token == type && pos >= type->minLength) {
                lastAcceptPos = pos;
                lastAcceptCur = cur;
                int range = pos - type->minLength + 2;
                if (rand() % range == 0 && supplyStep == 0) {
                    buf[pos] = '\0';
                    if (resolveSingleTokenType(buf) == type)
                        return strdup(buf);
                }
                if(supplyStep > 0)
                    supplyStep--;
            }

            if (cur->token != NULL && lastAcceptCur != NULL && cur->token != type){
                supplyStep += pos - lastAcceptPos;
                pos = lastAcceptPos;
                cur = lastAcceptCur;
                backAttempt++;
                if (backAttempt >= MAX_ATTEMPTS)
                    break;
            }
        }

        if (lastAcceptPos != -1) {
            buf[lastAcceptPos] = '\0';
            if (resolveSingleTokenType(buf) == type) {
                return strdup(buf);
            }
        }
    }

    if (type->minToken && resolveSingleTokenType(type->minToken) == type)
        return strdup(type->minToken);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* error reporting                                                     */
/* ------------------------------------------------------------------ */

/* Default error callback: print `str` to stderr; end == 1 marks a
 * fatal rule-loading failure and terminates the process. */
void fsmErrorProcess(char *str, bool end){
    fprintf(stderr, "[!] %s\n", str);
    if(end == 1){
        fprintf(stderr, "Scanner Terminated...\n");
        exit(-1);
    }
}
