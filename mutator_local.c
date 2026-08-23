/*
 * mutator_local.c — local distance d_l estimator for structural replacements.
 *
 * Pre-screens structural replacement candidates without running the full
 * tree-edit GSD. While mutator_sensitivity.c extracts the alignment it calls
 * into this module to record, per current-side node:
 *   - (current node, guide node) pair alignments with their global slack and
 *     original pair distance (mutatorLocalRecordPair);
 *   - the best per-node weight slack for whole-subtree replacements
 *     (mutatorLocalRecordWeightSubtree).
 * mutatorLocalScoreNonLeaf() then estimates the post-replacement global
 * distance as originDistance + slack + candidatePairDistance -
 * originalPairDistance (or a weight-based variant through ancestors), and
 * mutatorLocalScoreBetter() orders candidates by (estimatedDistance, slack,
 * support, absoluteWeightChange, candidateItems).
 */

#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "parser.h"
#include "mutator.h"

#ifndef INT_INF
#define INT_INF (INT_MAX / 4)
#endif

#define MUTATOR_LOCAL_NEAR_PARTNERS 4

/* ------------------------------------------------------------------ */
/* types and context state                                            */
/* ------------------------------------------------------------------ */

/* One recorded (current node, guide node) alignment. */
typedef struct MutatorLocalPair {
    parsedTokenNode *guideNode;
    int slack;
    int originalDistance;
    struct MutatorLocalPair *next;
} MutatorLocalPair;

/* Per-current-node records: guide pairs plus the two weight slacks. */
typedef struct {
    MutatorLocalPair *pairs;
    int weightSlack[2];
} MutatorLocalNode;

/* Global local-distance session state owned by this file. */
typedef struct {
    MutatorLocalNode *nodes;
    int maxCurrentId;
    int originDistance;
    bool built;
    bool valid;
} MutatorLocalContext;

MutatorLocalContext localContext;

/* ------------------------------------------------------------------ */
/* small helpers                                                      */
/* ------------------------------------------------------------------ */

/* Clamps a distance into [0, INT_INF]. */
int localClampDistance(long long value) {
    if (value < 0)
        return 0;
    if (value >= INT_INF)
        return INT_INF;
    return (int)value;
}

/* Node weight used by the GSD: size + itemsNum, clamped. */
int localNodeWeight(const parsedTokenNode *node) {
    if (node == NULL)
        return 0;
    long long value = (long long)node->size + node->itemsNum;
    return localClampDistance(value);
}

/* Frees a linked list of MutatorLocalPair. */
void localFreePairs(MutatorLocalPair *pair) {
    while (pair != NULL) {
        MutatorLocalPair *next = pair->next;
        free(pair);
        pair = next;
    }
}

/* ------------------------------------------------------------------ */
/* session lifecycle                                                  */
/* ------------------------------------------------------------------ */

/* Releases the whole local-distance context. */
void mutatorLocalFree(void) {
    if (localContext.nodes != NULL) {
        for (int i = 0; i <= localContext.maxCurrentId; i++)
            localFreePairs(localContext.nodes[i].pairs);
        free(localContext.nodes);
    }
    memset(&localContext, 0, sizeof(localContext));
}

/*
 * Starts a local-distance session for current-side ids [0, maxCurrentId],
 * resetting any previous session. Returns 1 on success.
 */
bool mutatorLocalBegin(int maxCurrentId) {
    mutatorLocalFree();
    if (maxCurrentId < 0 ||
        (size_t)maxCurrentId + 1 > SIZE_MAX / sizeof(MutatorLocalNode))
        return 0;

    localContext.nodes = (MutatorLocalNode *)calloc(
            (size_t)maxCurrentId + 1, sizeof(MutatorLocalNode));
    if (localContext.nodes == NULL)
        return 0;

    localContext.maxCurrentId = maxCurrentId;
    for (int i = 0; i <= maxCurrentId; i++) {
        localContext.nodes[i].weightSlack[0] = INT_INF;
        localContext.nodes[i].weightSlack[1] = INT_INF;
    }
    localContext.built = 1;
    return 1;
}

/*
 * Closes the session opened by mutatorLocalBegin, publishing the origin
 * distance and whether the extraction was valid (the session stays unusable
 * otherwise).
 */
void mutatorLocalFinish(int originDistance, bool valid) {
    localContext.originDistance = originDistance;
    localContext.valid =
            localContext.built && valid &&
            originDistance >= 0 && originDistance < INT_INF;
}

/* ------------------------------------------------------------------ */
/* recording extraction data                                          */
/* ------------------------------------------------------------------ */

/* Number of recorded pairs with slack > 0. */
int localPositivePairCount(const MutatorLocalNode *node) {
    int count = 0;
    for (MutatorLocalPair *pair = node->pairs;
         pair != NULL;
         pair = pair->next) {
        if (pair->slack > 0)
            count++;
    }
    return count;
}

/*
 * Records that guide node guideNode was aligned with current node currentId
 * at global slack and pair distance originalPairDistance. Keeps the smallest
 * slack per guide node and caps positive-slack pairs at
 * MUTATOR_LOCAL_NEAR_PARTNERS (evicting the largest slack when full).
 */
void mutatorLocalRecordPair(int currentId, parsedTokenNode *guideNode, int globalSlack, int originalPairDistance) {
    if (!localContext.built || guideNode == NULL ||
        currentId < 0 || currentId > localContext.maxCurrentId ||
        globalSlack < 0 || globalSlack >= INT_INF ||
        originalPairDistance < 0 || originalPairDistance >= INT_INF)
        return;

    MutatorLocalNode *node = &localContext.nodes[currentId];
    for (MutatorLocalPair *pair = node->pairs;
         pair != NULL;
         pair = pair->next) {
        if (pair->guideNode == guideNode ||
            pair->guideNode->id == guideNode->id) {
            if (globalSlack < pair->slack) {
                pair->slack = globalSlack;
                pair->originalDistance = originalPairDistance;
                pair->guideNode = guideNode;
            }
            return;
        }
    }

    MutatorLocalPair *replace = NULL;
    if (globalSlack > 0 &&
        localPositivePairCount(node) >= MUTATOR_LOCAL_NEAR_PARTNERS) {
        for (MutatorLocalPair *pair = node->pairs;
             pair != NULL;
             pair = pair->next) {
            if (pair->slack > 0 &&
                (replace == NULL || pair->slack > replace->slack))
                replace = pair;
        }
        if (replace == NULL || globalSlack >= replace->slack)
            return;
    }

    if (replace != NULL) {
        replace->guideNode = guideNode;
        replace->slack = globalSlack;
        replace->originalDistance = originalPairDistance;
        return;
    }

    MutatorLocalPair *pair =
            (MutatorLocalPair *)malloc(sizeof(MutatorLocalPair));
    if (pair == NULL)
        return;
    pair->guideNode = guideNode;
    pair->slack = globalSlack;
    pair->originalDistance = originalPairDistance;
    pair->next = node->pairs;
    node->pairs = pair;
}

/* Recursively keeps the minimum weight slack per kind-2 node id. */
void localRecordWeightNode(parsedTokenNode *currentNode, int globalSlack, int weightCoefficient) {
    if (currentNode == NULL)
        return;

    if (currentNode->type != NULL && currentNode->type->kind == 2 && currentNode->id >= 0 && currentNode->id <= localContext.maxCurrentId) {
        int index = weightCoefficient - 1;
        if (globalSlack < localContext.nodes[currentNode->id].weightSlack[index]) {
            localContext.nodes[currentNode->id].weightSlack[index] = globalSlack;
        }
    }

    for (parsedTokenNode *child = currentNode->nextLayer; child != NULL; child = child->nextNode) {
        localRecordWeightNode(child, globalSlack, weightCoefficient);
    }
}

/*
 * Records the minimum global slack observed when the subtree rooted at
 * currentNode took part in a replacement position; weightCoefficient 1 or 2
 * tags on which alignment side the subtree was seen (it later scales the
 * weight change in the estimates).
 */
void mutatorLocalRecordWeightSubtree(parsedTokenNode *currentNode, int globalSlack, int weightCoefficient) {
    if (!localContext.built || currentNode == NULL ||
        globalSlack < 0 || globalSlack >= INT_INF ||
        (weightCoefficient != 1 && weightCoefficient != 2))
        return;
    localRecordWeightNode(currentNode, globalSlack, weightCoefficient);
}

/* ------------------------------------------------------------------ */
/* scoring and candidate ordering                                     */
/* ------------------------------------------------------------------ */

/*
 * Folds one distance estimate into *score: keeps the smallest
 * estimatedDistance (ties broken by smaller slack) and counts supporting
 * estimates that fall below originDistance.
 */
void localConsiderEstimate(MutatorLocalScore *score, int estimate, int slack, int originDistance) {
    if (estimate >= INT_INF)
        return;
    if (!score->available ||
        estimate < score->estimatedDistance ||
        (estimate == score->estimatedDistance &&
         slack < score->bestSlack)) {
        score->available = 1;
        score->estimatedDistance = estimate;
        score->bestSlack = slack;
    }
    if (estimate < originDistance)
        score->support++;
}

/*
 * Temporarily splices candidateNode into currentNode's sibling position and
 * measures parsedTokenDistance between the ancestor's and guideNode's child
 * lists, restoring all links afterwards. Returns INT_INF when currentNode
 * has neither a previous sibling nor a parent.
 */
int localDistanceThroughAncestor(parsedTokenNode *ancestor, parsedTokenNode *currentNode, parsedTokenNode *candidateNode, parsedTokenNode *guideNode) {
    parsedTokenNode *previous = currentNode->lastNode;
    parsedTokenNode *parent = currentNode->lastLayer;
    parsedTokenNode *next = currentNode->nextNode;
    parsedTokenNode *savedCandidatePrevious = candidateNode->lastNode;
    parsedTokenNode *savedCandidateParent = candidateNode->lastLayer;
    parsedTokenNode *savedCandidateNext = candidateNode->nextNode;

    if (previous != NULL)
        previous->nextNode = candidateNode;
    else if (parent != NULL)
        parent->nextLayer = candidateNode;
    else
        return INT_INF;

    candidateNode->lastNode = previous;
    candidateNode->lastLayer = parent;
    candidateNode->nextNode = next;
    if (next != NULL)
        next->lastNode = candidateNode;

    int distance = parsedTokenDistance(ancestor->nextLayer, guideNode->nextLayer,NULL,NULL);

    if (previous != NULL)
        previous->nextNode = currentNode;
    else
        parent->nextLayer = currentNode;
    if (next != NULL)
        next->lastNode = currentNode;
    candidateNode->lastNode = savedCandidatePrevious;
    candidateNode->lastLayer = savedCandidateParent;
    candidateNode->nextNode = savedCandidateNext;
    return distance;
}


/*
 * Ancestor-propagation fallback for nodes without their own pair data:
 * walks up to the nearest ancestor with recorded pairs and folds in, for
 * each of its guide pairs, the estimate originDistance + slack +
 * candidateDistance - originalDistance, where candidateDistance comes from
 * localDistanceThroughAncestor's link surgery.
 */
void localScoreThroughNearestAncestor(parsedTokenNode *currentNode, parsedTokenNode *candidateNode, MutatorLocalScore *outScore) {
    parsedTokenNode *ancestor = currentNode->lastLayer;
    while (ancestor != NULL) {
        if (ancestor->id >= 0 &&
            ancestor->id <= localContext.maxCurrentId &&
            localContext.nodes[ancestor->id].pairs != NULL)
            break;
        ancestor = ancestor->lastLayer;
    }
    if (ancestor == NULL)
        return;

    MutatorLocalNode *ancestorContext =
            &localContext.nodes[ancestor->id];
    for (MutatorLocalPair *pair = ancestorContext->pairs;
         pair != NULL;
         pair = pair->next) {
        int candidateDistance = localDistanceThroughAncestor(
                ancestor,
                currentNode,
                candidateNode,
                pair->guideNode);
        if (candidateDistance < 0 || candidateDistance >= INT_INF)
            continue;
        long long estimate =
                (long long)localContext.originDistance +
                pair->slack +
                candidateDistance -
                pair->originalDistance;
        localConsiderEstimate(
                outScore,
                localClampDistance(estimate),
                pair->slack,
                localContext.originDistance);
    }
}

/*
 * Ancestor-propagation fallback via the nearest ancestor with weight data:
 * folds in the estimates originDistance + slack + coefficient * weightChange
 * from the recorded weight slacks.
 */
void localScoreThroughAncestorWeight(parsedTokenNode *currentNode, long long weightChange, MutatorLocalScore *outScore) {
    for (parsedTokenNode *ancestor = currentNode->lastLayer; ancestor != NULL; ancestor = ancestor->lastLayer) {
        if (ancestor->id < 0 || ancestor->id > localContext.maxCurrentId)
            continue;

        MutatorLocalNode *ancestorContext = &localContext.nodes[ancestor->id];
        bool found = 0;
        for (int coefficient = 1;
             coefficient <= 2;
             coefficient++) {
            int slack = ancestorContext->weightSlack[coefficient - 1];
            if (slack >= INT_INF)
                continue;
            long long estimate = (long long)localContext.originDistance + slack + (long long)coefficient * weightChange;
            localConsiderEstimate(outScore, localClampDistance(estimate), slack, localContext.originDistance);
            found = 1;
        }
        if (found)
            return;
    }
}

/*
 * Estimates the global distance after replacing kind-2 node currentNode with
 * candidateNode. Combines, in order of preference: direct pair estimates
 * (originDistance + slack + candidatePairDistance - originalDistance over
 * same-type guide pairs), the node's own weight slacks, then the weight- and
 * pair-based ancestor fallbacks. Fills *outScore (estimatedDistance,
 * bestSlack, support, absoluteWeightChange, candidateItems); returns 1 when
 * any estimate was available.
 */
bool mutatorLocalScoreNonLeaf(parsedTokenNode *currentNode, parsedTokenNode *candidateNode, MutatorLocalScore *outScore) {
    if (outScore != NULL)
        memset(outScore, 0, sizeof(*outScore));
    if (!localContext.valid || outScore == NULL ||
        currentNode == NULL || candidateNode == NULL ||
        currentNode->type == NULL || candidateNode->type == NULL ||
        currentNode->type->kind != 2 ||
        candidateNode->type->kind != 2 ||
        currentNode->id < 0 ||
        currentNode->id > localContext.maxCurrentId)
        return 0;

    outScore->estimatedDistance = INT_INF;
    outScore->bestSlack = INT_INF;
    outScore->candidateItems = candidateNode->itemsNum;

    int oldWeight = localNodeWeight(currentNode);
    int newWeight = localNodeWeight(candidateNode);
    long long weightChange = (long long)newWeight - oldWeight;
    long long absoluteWeightChange =
            weightChange < 0 ? -weightChange : weightChange;
    outScore->absoluteWeightChange = absoluteWeightChange >= INT_MAX ? INT_MAX : (int)absoluteWeightChange;

    MutatorLocalNode *node = &localContext.nodes[currentNode->id];

    for (MutatorLocalPair *pair = node->pairs; pair != NULL; pair = pair->next) {
        if (!isParsedTokenSameType(candidateNode, pair->guideNode))
            continue;

        int candidateDistance = parsedTokenDistance(
                candidateNode->nextLayer,
                pair->guideNode->nextLayer,
                NULL,
                NULL);
        if (candidateDistance < 0 || candidateDistance >= INT_INF)
            continue;

        long long estimate =
                (long long)localContext.originDistance +
                pair->slack +
                candidateDistance -
                pair->originalDistance;
        localConsiderEstimate(
                outScore,
                localClampDistance(estimate),
                pair->slack,
                localContext.originDistance);
    }

    for (int coefficient = 1; coefficient <= 2; coefficient++) {
        int slack = node->weightSlack[coefficient - 1];
        if (slack >= INT_INF)
            continue;
        long long estimate =
                (long long)localContext.originDistance +
                slack +
                (long long)coefficient * weightChange;
        localConsiderEstimate(outScore, localClampDistance(estimate), slack, localContext.originDistance);
    }

    if (!outScore->available) {
        localScoreThroughAncestorWeight(
                currentNode, weightChange, outScore);
    }
    if (!outScore->available) {
        localScoreThroughNearestAncestor(
                currentNode, candidateNode, outScore);
    }

    return outScore->available;
}

/*
 * Candidate ordering: smaller estimatedDistance, then smaller bestSlack,
 * larger support, smaller absoluteWeightChange, smaller candidateItems. An
 * unavailable candidate never wins.
 */
bool mutatorLocalScoreBetter(const MutatorLocalScore *candidate, const MutatorLocalScore *best) {
    if (candidate == NULL || !candidate->available)
        return 0;
    if (best == NULL || !best->available)
        return 1;
    if (candidate->estimatedDistance != best->estimatedDistance)
        return candidate->estimatedDistance < best->estimatedDistance;
    if (candidate->bestSlack != best->bestSlack)
        return candidate->bestSlack < best->bestSlack;
    if (candidate->support != best->support)
        return candidate->support > best->support;
    if (candidate->absoluteWeightChange != best->absoluteWeightChange)
        return candidate->absoluteWeightChange < best->absoluteWeightChange;
    return candidate->candidateItems < best->candidateItems;
}