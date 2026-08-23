/*
 * distance.c — Grammar-Structural Distance (GSD).
 *
 * GSD is the hierarchical, order-preserving tree-edit distance between two
 * parsed token forests. Sibling chains are aligned with a banded DP that
 * only considers order-preserving matchings; aligned node pairs of the same
 * grammar type recurse into their child lists (kind==2) or compare terminal
 * text with Levenshtein (kind==1), while type-mismatched pairs are charged
 * the combined size/item weight of both nodes. The final score adds the
 * total weight of the guide side, so 0 means "identical content".
 *
 * GSD provides the direction of movement for path relinking and the pairing
 * reachability test in the scheduler; it is separate from runtime coverage.
 * Failure paths return INT_INF (INT_MAX/4), which callers must treat as
 * "infeasible", never as a large finite distance.
 */
#include<stdio.h>
#include<string.h>
#include<stdlib.h>
#include<limits.h>

#include "scanner.h"
#include "parser.h"

#ifndef INT_INF
#define INT_INF (INT_MAX / 4)
#endif

/* Minimum of three ints (Levenshtein cell update helper). */
int min(int a, int b, int c){
    int m = a;
    if (b < m)
        m = b;
    if (c < m)
        m = c;
    return m;
}

/* Levenshtein distance between two NUL-terminated token texts, computed
 * with two rolling rows (O(min(len) ) space). Returns INT_INF on NULL or
 * allocation failure. */
int editDistance(char* word1, char* word2){
    if (word1 == NULL || word2 == NULL)
        return INT_INF;

    int len1 = strlen(word1);
    int len2 = strlen(word2);

    if (len1 < len2){
        char *tmpWord = word1;
        int tmpLen = len1;
        word1 = word2;
        len1 = len2;
        word2 = tmpWord;
        len2 = tmpLen;
    }

    int *prevDp = (int*)malloc((len2 + 1) * sizeof(int));
    int *currDp = (int*)malloc((len2 + 1) * sizeof(int));
    if (prevDp == NULL || currDp == NULL){
        free(prevDp);
        free(currDp);
        return INT_INF;
    }

    for (int j = 0; j <= len2; j++)
        prevDp[j] = j;

    for (int i = 1; i <= len1; i++){
        currDp[0] = i;
        for (int j = 1; j <= len2; j++){
            int cost = (word1[i - 1] == word2[j - 1]) ? 0 : 1;
            currDp[j] = min(
                    prevDp[j] + 1,
                    currDp[j - 1] + 1,
                    prevDp[j - 1] + cost
            );
        }

        int *tmpDp = prevDp;
        prevDp = currDp;
        currDp = tmpDp;
    }

    int result = prevDp[len2];
    free(prevDp);
    free(currDp);
    return result;
}

/*
 * Distance owns copied sibling lists.  Detach and release every top-level
 * sibling explicitly because freeParsedTokenNode() is only guaranteed to
 * release one node and its descendants.
 */
static void freeDistanceTreeList(parsedTokenNode *head){
    while(head != NULL){
        parsedTokenNode *next = head->nextNode;
        head->nextNode = NULL;
        freeParsedTokenNode(head);
        head = next;
    }
}

/*
 * GSD between the forests n1 and n2 (NULL args -> INT_INF).
 *
 * Both forests are deep-copied and renormalized (self-nesting flattening,
 * level/depth/item counters) so the measurement never mutates the inputs.
 * The shorter sibling list is aligned against the longer one with a banded
 * DP: cell cost f(i,j) is the sub-distance of matching a-node i to b-node j
 * (recursion for same-type nodes, Levenshtein for terminals, combined
 * size+itemsNum penalty for type mismatches), minus the b-side weight that
 * the final summation adds back. The result is min over valid alignments
 * plus the total weight of the b side, i.e. the guide-side-inclusive edit
 * cost; identical trees score 0.
 *
 * getStoredDistance/storeDistance are optional (id-keyed) memoization hooks
 * for repeated cross-layer node pairs; every in-tree caller passes NULL.
 */
int parsedTokenDistance(parsedTokenNode *n1, parsedTokenNode *n2,
                        int (*getStoredDistance)(int, int),
                        void (*storeDistance)(int, int, int)){
    if(n1 == NULL || n2 == NULL){
        return INT_INF;
    }

    int size_a = 0, size_b = 0, sumB = 0;
    parsedTokenNode *a = copyParsedTokenTree(n1), *b = copyParsedTokenTree(n2);
    if(a == NULL || b == NULL){
        if(a != NULL)
            freeDistanceTreeList(a);
        if(b != NULL)
            freeDistanceTreeList(b);
        return INT_INF;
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


    for(parsedTokenNode *p = a; p != NULL; p = p->nextNode){
        size_a++;
    }
    for(parsedTokenNode *p = b; p != NULL; p = p->nextNode){
        size_b++;
    }

    if(size_a > size_b){
        parsedTokenNode *tmp = a;
        int tmp_int = size_a;
        a = b;
        size_a = size_b;
        b = tmp;
        size_b = tmp_int;
    }

    int *prevDp = (int*)malloc(size_b * sizeof(int));
    int *currDp = (int*)malloc(size_b * sizeof(int));
    /* Cache the active part of the current f row without restoring f[][] */
    int *fRow = (int*)malloc(size_b * sizeof(int));
    parsedTokenNode **bNodes =
            (parsedTokenNode**)malloc(size_b * sizeof(parsedTokenNode*));
    if(prevDp == NULL || currDp == NULL || fRow == NULL || bNodes == NULL){
        free(prevDp);
        free(currDp);
        free(fRow);
        free(bNodes);
        freeDistanceTreeList(a);
        freeDistanceTreeList(b);
        return INT_INF;
    }

    int bIndex = 0;
    for(parsedTokenNode *p = b; p != NULL; p = p->nextNode){
        bNodes[bIndex++] = p;
        sumB += p->size + p->itemsNum;
    }

    for(int j = 0; j < size_b; j++){
        prevDp[j] = INT_INF;
        currDp[j] = INT_INF;
    }

    int i = 0;
    for(parsedTokenNode *p = a; p != NULL; p = p->nextNode, i++){
        for(int k = 0; k < size_b; k++)
            currDp[k] = INT_INF;

        /* Outside this interval there are not enough positions left
           to complete a valid order-preserving alignment. */
        int firstJ = i;
        int lastJ = size_b - size_a + i;

        for(int j = firstJ; j <= lastJ; j++){
            parsedTokenNode *q = bNodes[j];
            if(!isParsedTokenSameType(p, q)){
                fRow[j] = p->size + q->size + p->itemsNum + q->itemsNum;
            } else {
                int distance = -1;
                if(getStoredDistance != NULL){
                    distance = getStoredDistance(p->id, q->id);
                }

                if(distance == -1){
                    if(p->type->kind == 1){
                        distance = editDistance(p->token, q->token);
                    } else if(p->type->kind == 2){
                        distance = parsedTokenDistance(p->nextLayer, q->nextLayer,
                                                       getStoredDistance, storeDistance);
                    }

                    if(storeDistance != NULL){
                        storeDistance(p->id, q->id, distance);
                    }
                }

                if(distance < 0 || distance >= INT_INF){
                    free(prevDp);
                    free(currDp);
                    free(fRow);
                    free(bNodes);
                    freeDistanceTreeList(a);
                    freeDistanceTreeList(b);
                    return INT_INF;
                }

                fRow[j] = distance - q->size - q->itemsNum;
            }
        }

        int minPrev = INT_INF;
        for(int j = firstJ; j <= lastJ; j++){
            if(i == 0){
                currDp[j] = fRow[j];
                continue;
            }

            if(prevDp[j - 1] < minPrev)
                minPrev = prevDp[j - 1];

            if(minPrev < INT_INF)
                currDp[j] = minPrev + fRow[j];
        }

        int *tmpDp = prevDp;
        prevDp = currDp;
        currDp = tmpDp;
    }

    int minDp = INT_INF;
    for(int j = size_a - 1; j < size_b; j++){
        if(prevDp[j] < minDp)
            minDp = prevDp[j];
    }

    free(prevDp);
    free(currDp);
    free(fRow);
    free(bNodes);
    freeDistanceTreeList(a);
    freeDistanceTreeList(b);

    long long result = (long long)minDp + (long long)sumB;
    if(minDp >= INT_INF || result >= INT_INF){
        return INT_INF;
    }

    return (int)result;
}
