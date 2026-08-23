/*
 * mutator.c — grammar-aware neighborhood construction for path relinking.
 *
 * mutate() walks the current (initial) parse tree and emits a linked list
 * of candidate `mutator` steps, each strictly reducing the tree distance
 * (GSD, parsedTokenDistance) toward the guide tree. Three families:
 *   1. terminal-token mutation on kind==1 leaves (single delete/insert/
 *      replace of the token text), guided by mutator_sensitivity.c's
 *      per-token analysis with a scanner-neighborhood fallback;
 *   2. sibling-sequence insertion/deletion for token sets allowing
 *      repetition (type->multiple);
 *   3. composite structural replacement for kind==2 nodes: substitute an
 *      alternate token path, self-nest, or collapse to a same-type child /
 *      minimal slot node (generateMinParsedNode / generateMinimalSlotNode).
 * Per-node structural winners are ranked by mutator_local.c's cheap local
 * distance (mutatorLocalScoreNonLeaf) and only fall back to the full GSD
 * (evaluateStructuralReplacement); applyMutate() applies one chosen step in
 * place. The candidate list is consumed by pathRelinking() in
 * path_relinking.c.
 */

#include<stdio.h>
#include<stdlib.h>
#include<string.h>
#include<limits.h>
#include<stdint.h>

#include "scanner.h"
#include "parser.h"
#include "mutator.h"
#include "queue.h"
#include "stats.h"
#include "ablation.h"
#include "semantic.h"

/* ------------------------------------------------------------------ */
/* mutator state (file scope)                                          */
/* ------------------------------------------------------------------ */

/* Neighborhood under construction and the shared evaluation context:
 *  - mutatorSet:            head of the candidate list built by mutate();
 *  - currentMutator:        leaf candidate currently being refined by
 *                           mutatorReceiver();
 *  - currentMutateNode:     the leaf whose token is being varied;
 *  - init/guideMutatorParsedTokens: tree roots used for trial splicing and
 *                           GSD measurement inside the evaluate* helpers;
 *  - originMutateDistance:  D0 = GSD(init, guide); every admitted candidate
 *                           must yield a distance strictly below this. */
mutator *mutatorSet, *currentMutator;
parsedTokenNode *currentMutateNode;
parsedTokenNode *initMutatorParsedTokens;
parsedTokenNode *guideMutatorParsedTokens;
int originMutateDistance;
static SemanticBindingTable *currentSemanticBindings;

/* Deferred structural candidate: a locally pre-filtered (mutator_local.c)
 * replacement whose full-GSD verification is postponed until the tree walk
 * finishes, so the expensive measurement is only paid for the per-node
 * winner. Owned by the pending list until evaluatePendingLocalMutators(). */
typedef struct pendingLocalMutator {
    parsedTokenNode *targetNode;
    parsedTokenNode *replacementNode;
    int localDistance;
    struct pendingLocalMutator *next;
} pendingLocalMutator;

/* ------------------------------------------------------------------ */
/* tree copy and size bookkeeping helpers                              */
/* ------------------------------------------------------------------ */

/* Copy one node's scalar fields, clone its type descriptor (and duplicate
 * the token text for kind==1 terminals); every link pointer in dst is reset
 * to NULL — wiring siblings/children is left to the caller. */
void copyNodeData(parsedTokenNode *dst, parsedTokenNode *src){
    dst->layer    = src->layer;
    dst->size     = src->size;
    dst->depth    = src->depth;
    dst->id       = src->id;
    dst->itemsNum = src->itemsNum;

    if (src->type){
        dst->type = malloc(sizeof(tokenPathType));
        dst->type->kind            = src->type->kind;
        dst->type->tokenType       = src->type->tokenType;
        dst->type->nestedTokenType = src->type->nestedTokenType;
        dst->type->nestedTokenPath = src->type->nestedTokenPath;
        dst->type->multiple        = src->type->multiple;
    } else {
        dst->type = NULL;
    }

    if (src->token && src->type && src->type->kind == 1){
        dst->token = strdup(src->token);
    } else {
        dst->token = NULL;
    }

    dst->nextLayer = NULL;
    dst->lastLayer = NULL;
    dst->nextNode  = NULL;
    dst->lastNode  = NULL;
}

/* Deep-copy src, its whole following-sibling chain (nextNode), and all
 * descendants; back-links (lastLayer/lastNode) are rewired inside the copy.
 * Returns the copy of src, or NULL if src is NULL / allocation fails. */
parsedTokenNode* copyTreeWithSiblings(parsedTokenNode *src){
    if (!src)
        return NULL;

    parsedTokenNode *dst = malloc(sizeof(parsedTokenNode));
    if (!dst)
        return NULL;
    memset(dst, 0, sizeof(parsedTokenNode));
    copyNodeData(dst, src);

    if (src->nextLayer){
        dst->nextLayer = copyTreeWithSiblings(src->nextLayer);
        if (dst->nextLayer)
            dst->nextLayer->lastLayer = dst;
    }

    if (src->nextNode){
        dst->nextNode = copyTreeWithSiblings(src->nextNode);
        if (dst->nextNode){
            dst->nextNode->lastNode = dst;
            dst->nextNode->lastLayer = dst->lastLayer;
        }
    }

    return dst;
}


/* Deep-copy src and its descendants only (following siblings are not
 * copied); the copied children are re-parented to the new root. Returns
 * the copy, or NULL if src is NULL / allocation fails. */
parsedTokenNode* copySubtree(parsedTokenNode *src){
    if (!src)
        return NULL;

    parsedTokenNode *node = malloc(sizeof(parsedTokenNode));
    if (!node)
        return NULL;
    memset(node, 0, sizeof(parsedTokenNode));
    copyNodeData(node, src);

    if (src->nextLayer){
        node->nextLayer = copyTreeWithSiblings(src->nextLayer);
        if (node->nextLayer){
            for (parsedTokenNode *p = node->nextLayer; p; p = p->nextNode){
                p->lastLayer = node;
            }
        }
    }
    return node;
}

/* Add value to node->size and propagate the delta up the lastLayer
 * (parent) chain, keeping ancestor sizes consistent after an in-place
 * trial edit. */
void updateUpperSize(parsedTokenNode *node, int value){
    node->size = node->size + value;
    if(node->lastLayer != NULL)
        updateUpperSize(node->lastLayer, value);
}

/* Same as updateUpperSize(), but for the node->itemsNum (item count)
 * aggregates propagated to ancestors. */
void updateUpperItemNums(parsedTokenNode *node, int value){
    node->itemsNum = node->itemsNum + value;
    if(node->lastLayer != NULL)
        updateUpperItemNums(node->lastLayer, value);
}

/* Free a synthesized replacement subtree that was never spliced into a
 * live tree: sibling/parent pointers are cleared first so the recursive
 * free stops at this node instead of walking into the surrounding tree. */
void freeDetachedReplacement(parsedTokenNode *node){
    if(node == NULL)
        return;
    node->nextNode = NULL;
    node->lastNode = NULL;
    node->lastLayer = NULL;
    freeParsedTokenNode(node);
}

/* ------------------------------------------------------------------ */
/* structural replacement: measurement, selection, deferral            */
/* ------------------------------------------------------------------ */

/* Measure the effect of substituting replacementNode for targetNode in the
 * initial tree. The replacement is spliced in temporarily (sibling/parent
 * pointers swapped, ancestor size/itemsNum deltas applied), the full GSD
 * (parsedTokenDistance) between the modified initial tree and the guide
 * tree is taken, and the splice is undone before returning. When targetNode
 * is the root, the distance is measured directly from replacementNode
 * instead. Returns the measured distance, or -1 if either node is NULL. */
int evaluateStructuralReplacement(parsedTokenNode *targetNode,
                                         parsedTokenNode *replacementNode){
    if(targetNode == NULL || replacementNode == NULL)
        return -1;

    int diffSize = replacementNode->size - targetNode->size;
    int diffItems = replacementNode->itemsNum - targetNode->itemsNum;
    int distance;

    if(targetNode->lastNode != NULL){
        parsedTokenNode *previous = targetNode->lastNode;
        parsedTokenNode *next = targetNode->nextNode;

        updateUpperSize(targetNode, diffSize);
        updateUpperItemNums(targetNode, diffItems);
        previous->nextNode = replacementNode;
        if(next != NULL)
            next->lastNode = replacementNode;

        distance = parsedTokenDistance(
                initMutatorParsedTokens,
                guideMutatorParsedTokens,
                NULL,
                NULL);

        previous->nextNode = targetNode;
        if(next != NULL)
            next->lastNode = targetNode;
        updateUpperSize(targetNode, -diffSize);
        updateUpperItemNums(targetNode, -diffItems);
    }
    else if(targetNode->lastLayer != NULL){
        parsedTokenNode *parent = targetNode->lastLayer;
        parsedTokenNode *next = targetNode->nextNode;

        updateUpperSize(targetNode, diffSize);
        updateUpperItemNums(targetNode, diffItems);
        parent->nextLayer = replacementNode;
        if(next != NULL)
            next->lastNode = replacementNode;

        distance = parsedTokenDistance(
                initMutatorParsedTokens,
                guideMutatorParsedTokens,
                NULL,
                NULL);

        parent->nextLayer = targetNode;
        if(next != NULL)
            next->lastNode = targetNode;
        updateUpperSize(targetNode, -diffSize);
        updateUpperItemNums(targetNode, -diffItems);
    }
    else{
        distance = parsedTokenDistance(
                replacementNode,
                guideMutatorParsedTokens,
                NULL,
                NULL);
    }
    return distance;
}

/* Offer candidateNode as a structural replacement for targetNode and keep
 * the better of it and the current best (*bestNode). Candidates are first
 * scored with the cheap local pre-filter (mutatorLocalScoreNonLeaf) when
 * the sensitivity context is valid; otherwise the full GSD runs here and
 * candidates that fail to strictly improve on originMutateDistance are
 * rejected. When the candidate wins, the previous best is freed and the
 * out-parameters (*bestNode, *bestLocalScore, *bestDistance, *bestWasLocal)
 * are updated. Takes ownership of candidateNode in all cases. Returns 1 if
 * the candidate was kept, 0 if it was rejected (and freed). */
static bool selectStructuralCandidate(
        parsedTokenNode *targetNode,
        parsedTokenNode *candidateNode,
        parsedTokenNode **bestNode,
        MutatorLocalScore *bestLocalScore,
        int *bestDistance,
        bool *bestWasLocal){
    MutatorLocalScore localScore;
    bool scoredLocally =
            mutatorSensitivityContextValid(originMutateDistance) &&
            mutatorLocalScoreNonLeaf(
                    targetNode, candidateNode, &localScore);
    if (scoredLocally)
        STATS_INC_DL_CALL();
    int candidateDistance = -1;

    if(!scoredLocally){
        STATS_INC_GSD_CALL();
        candidateDistance = evaluateStructuralReplacement(
                targetNode, candidateNode);
        if(candidateDistance < 0 ||
           candidateDistance >= originMutateDistance){
            freeDetachedReplacement(candidateNode);
            return 0;
        }
    }

    bool better;
    if(*bestNode == NULL){
        better = 1;
    }
    else if(scoredLocally && *bestWasLocal){
        better = mutatorLocalScoreBetter(
                &localScore, bestLocalScore);
    }
    else if(!scoredLocally && !*bestWasLocal){
        better = candidateDistance < *bestDistance;
    }
    else if(scoredLocally){
        better = localScore.estimatedDistance < *bestDistance;
    }
    else{
        better = candidateDistance <
                 bestLocalScore->estimatedDistance;
    }

    if(!better){
        freeDetachedReplacement(candidateNode);
        return 0;
    }

    freeDetachedReplacement(*bestNode);
    *bestNode = candidateNode;
    *bestWasLocal = scoredLocally;
    if(scoredLocally){
        *bestLocalScore = localScore;
        *bestDistance = localScore.estimatedDistance;
    }
    else{
        memset(bestLocalScore, 0, sizeof(*bestLocalScore));
        *bestDistance = candidateDistance;
    }
    return 1;
}

/* Prepend a (target, replacement, localDistance) entry to the pending
 * list, deferring full-GSD verification of a locally pre-filtered winner
 * until the tree walk completes. Returns 1 on success, 0 on allocation
 * failure (the caller must then evaluate or free the replacement itself). */
bool addPendingLocalMutator(pendingLocalMutator **pendingSet, parsedTokenNode *targetNode, parsedTokenNode *replacementNode, int localDistance){
    pendingLocalMutator *pending =
            (pendingLocalMutator*)malloc(sizeof(pendingLocalMutator));
    if(pending == NULL)
        return 0;
    pending->targetNode = targetNode;
    pending->replacementNode = replacementNode;
    pending->localDistance = localDistance;
    pending->next = *pendingSet;
    *pendingSet = pending;
    return 1;
}

/* Drain the pending list after the tree walk: run the full GSD
 * (evaluateStructuralReplacement) for every deferred replacement, admit
 * those that strictly improve on originMutateDistance as mutateMethod==0
 * (replace) mutators in mutatorSet, and free the replacements and list
 * entries either way. */
static void evaluatePendingLocalMutators(
        pendingLocalMutator *pendingSet,
        parsedTokenNode *initParsedTokens,
        parsedTokenNode *guideParsedTokens){
    while(pendingSet != NULL){
        pendingLocalMutator *next = pendingSet->next;
        int distance = evaluateStructuralReplacement(
                pendingSet->targetNode,
                pendingSet->replacementNode);

        if(distance >= 0 && distance < originMutateDistance){
            mutator *m = (mutator*)malloc(sizeof(mutator));
            if(m != NULL){
                m->distance = distance;
                m->initTokens = initParsedTokens;
                m->guideTokens = guideParsedTokens;
                m->mutateMethod = 0;
                m->mutatorNode = pendingSet->replacementNode;
                m->location = pendingSet->targetNode->id;
                m->next = mutatorSet;
                mutatorSet = m;
                pendingSet->replacementNode = NULL;
            }
        }

        freeDetachedReplacement(pendingSet->replacementNode);
        free(pendingSet);
        pendingSet = next;
    }
}

/* ------------------------------------------------------------------ */
/* terminal-token mutation callback                                    */
/* ------------------------------------------------------------------ */

/* Callback handed to the scanner's getTokenNeighborhood(): str is one
 * single-operation variant (delete/insert/replace of one character) of the
 * token held by currentMutateNode; opKind/opPos/opByte describe the edit
 * but are unused here. The variant is applied in place (ancestor sizes
 * updated), the GSD to the guide is measured, and the original token is
 * restored. When the result both improves on originMutateDistance and
 * beats any variant kept so far, str is stored in currentMutator
 * (ownership moves to the mutator); otherwise str is freed here. */
void mutatorReceiver(char *str, int opKind, int opPos, int opByte){
    if (str == NULL || currentMutateNode == NULL ||
        currentMutateNode->type == NULL ||
        currentMutateNode->type->tokenType == NULL ||
        resolveSingleTokenType(str) !=
            currentMutateNode->type->tokenType){
        free(str);
        return;
    }
    char *originToken = currentMutateNode->token;
    int originTokenSize = currentMutateNode->size;
    currentMutateNode->token = str;
    int strSize = strlen(str);
    updateUpperSize(currentMutateNode, strSize - originTokenSize);
    int distance = parsedTokenDistance(initMutatorParsedTokens, guideMutatorParsedTokens, NULL, NULL);
    bool freeStr = 1;
    if(distance < originMutateDistance){
        if(currentMutator->distance == -1 || distance < currentMutator->distance){
            currentMutator->distance = distance;
            if (currentMutator->mutatorNode->token)
                free(currentMutator->mutatorNode->token);
            currentMutator->mutatorNode->token = str;
            currentMutator->mutatorNode->size = strSize;
            freeStr = 0;
        }
    }
    if(freeStr)
        free(str);
    currentMutateNode->token = originToken;
    updateUpperSize(currentMutateNode, originTokenSize - strSize);

}

/* ------------------------------------------------------------------ */
/* minimal node synthesis                                              */
/* ------------------------------------------------------------------ */

static parsedTokenNode *generatePathInstance(
        tokenPathSet *set,
        tokenPath *path,
        const SemanticPathSpec *semanticPath,
        int multiple,
        int *id);

/* Smallest legal instance of one slot.  Semantic S/T terminals are discrete
 * values: S emits its one literal, T emits the shortest compatible keyword.
 * P/T nonterminals recurse through semantic paths rather than grammar-wide
 * minima. */
static parsedTokenNode *generateMinimalSemanticSlot(
        tokenPathType *slot,
        const SemanticSlotConstraint *constraint,
        int *id){
    if (!slot || !id)
        return NULL;
    if (slot->kind == 1){
        const char *value = slot->tokenType ? slot->tokenType->minToken : NULL;
        if (constraint && constraint->kind == SEM_SLOT_EXACT_STRING)
            value = constraint->exactString;
        else if (constraint && constraint->kind == SEM_SLOT_TYPE)
            value = semanticMinKeyword(constraint->semanticTypeId,
                                       slot->tokenType);
        if (!slot->tokenType || !value)
            return NULL;
        parsedTokenNode *node = (parsedTokenNode*)calloc(1, sizeof(*node));
        if (!node)
            return NULL;
        node->type = (tokenPathType*)calloc(1, sizeof(*node->type));
        if (!node->type){
            free(node);
            return NULL;
        }
        node->type->kind = 1;
        node->type->tokenType = slot->tokenType;
        node->type->multiple = slot->multiple;
        node->token = strdup(value);
        if (!node->token){
            free(node->type);
            free(node);
            return NULL;
        }
        node->size = (int)strlen(value);
        node->itemsNum = 1;
        node->id = (*id)++;
        return node;
    }

    if (slot->kind != 2 || !slot->nestedTokenType)
        return NULL;
    const SemanticPathSpec *spec = NULL;
    int index = -1;
    if (constraint && constraint->kind == SEM_SLOT_NESTED_PATH){
        spec = constraint->nestedPath;
        index = spec ? spec->tokenPath->tokenPathIndex : -1;
    }
    else if (constraint && constraint->kind == SEM_SLOT_TYPE){
        spec = semanticMinPathForType(constraint->semanticTypeId,
                                      slot->nestedTokenType);
        index = spec ? spec->tokenPath->tokenPathIndex : -1;
    }
    else{
        index = semanticEffectiveMinPath(slot->nestedTokenType, &spec);
    }
    if (index < 0 || index >= slot->nestedTokenType->tokenPathsNum)
        return NULL;
    return generatePathInstance(slot->nestedTokenType,
                                &slot->nestedTokenType->tokenPathArr[index],
                                spec, slot->multiple, id);
}

static parsedTokenNode *generatePathInstance(
        tokenPathSet *set,
        tokenPath *path,
        const SemanticPathSpec *semanticPath,
        int multiple,
        int *id){
    if (!set || !path || !id || path->father != set)
        return NULL;
    parsedTokenNode *node = (parsedTokenNode*)calloc(1, sizeof(*node));
    if (!node)
        return NULL;
    node->type = (tokenPathType*)calloc(1, sizeof(*node->type));
    if (!node->type){
        free(node);
        return NULL;
    }
    node->type->kind = 2;
    node->type->multiple = multiple;
    node->type->nestedTokenType = set;
    node->type->nestedTokenPath = path;
    node->id = (*id)++;

    parsedTokenNode *tail = NULL;
    for (int i = 0; i < path->num; i++){
        parsedTokenNode *child = generateMinimalSemanticSlot(
                &path->tokenArr[i],
                semanticFindSlotConstraint(semanticPath, i), id);
        if (!child){
            freeParsedTokenNode(node);
            return NULL;
        }
        child->lastLayer = node;
        child->lastNode = tail;
        if (tail)
            tail->nextNode = child;
        else
            node->nextLayer = child;
        tail = child;
        node->size += child->size;
        node->itemsNum += child->itemsNum;
    }
    node->itemsNum++;
    return node;
}

/* Existing grammar-minimum API, now semantic-aware when the selected path is
 * a semantic root.  A negative index uses the effective constrained minimum
 * but never overwrites Parser's own minLength/minPathIndex fields. */
parsedTokenNode* generateMinParsedNode(tokenPathSet *type, int *id,
                                       int index, int is_multiple){
    if (!type || !id)
        return NULL;
    const SemanticPathSpec *spec = NULL;
    if (index < 0)
        index = semanticEffectiveMinPath(type, &spec);
    else
        spec = semanticFindRootRule(type, index);
    if (index < 0 || index >= type->tokenPathsNum)
        return NULL;
    return generatePathInstance(type, &type->tokenPathArr[index], spec,
                                is_multiple, id);
}

parsedTokenNode* generateMinimalSlotNode(int kind, tokenTypeNode *term,
                                         tokenPathSet *nonterm, int multiple,
                                         int *id){
    tokenPathType slot;
    memset(&slot, 0, sizeof(slot));
    slot.kind = kind;
    slot.tokenType = term;
    slot.nestedTokenType = nonterm;
    slot.multiple = multiple;
    return generateMinimalSemanticSlot(&slot, NULL, id);
}

/* ------------------------------------------------------------------ */
/* child removability and parent-pointer repair                        */
/* ------------------------------------------------------------------ */

/* True when dropping `child` is structurally safe: nonterminals (kind==2)
 * must sit at their path's minimal length, terminals at their tokenType's
 * minLength (any token text is acceptable when effective == 2). Used to
 * decide whether an alternative token path may leave this child
 * unmatched. */
bool childCanBeRemoved(parsedTokenNode *child){
    if (child->type->kind == 2){
        return child->size == child->type->nestedTokenPath->minLength;
    } else {
        if (child->type->tokenType->effective == 2)
            return 1;
        else
            return child->size == child->type->tokenType->minLength;
    }
}

static bool semanticChildCanBeRemoved(parsedTokenNode *child){
    const SemanticNodeBinding *binding = semanticBindingFor(
            currentSemanticBindings, child);
    if (semanticProtectedBoundaryCount(currentSemanticBindings, child) > 0)
        return 0;
    if (!binding)
        return childCanBeRemoved(child);
    if (binding->kind == SEM_BIND_EXACT_STRING ||
        binding->kind == SEM_BIND_TYPE_TERMINAL)
        return 1;
    if ((binding->kind == SEM_BIND_ROOT_PATH ||
         binding->kind == SEM_BIND_EXACT_PATH ||
         binding->kind == SEM_BIND_TYPE_PATH) && binding->pathSpec)
        return child->size == binding->pathSpec->semanticMinLength;
    return childCanBeRemoved(child);
}

/* Family 2 works on one occurrence of a `multiple` grammar slot.  A newly
 * inserted occurrence must inhabit exactly the same semantic slot domain as
 * the occurrence that supplied its binding. */
static bool semanticSequenceInsertionSatisfiesBinding(
        parsedTokenNode *inserted,
        const SemanticNodeBinding *binding){
    if (!inserted)
        return 0;
    if (!binding || binding->kind == SEM_BIND_NONE)
        return 1;
    if (binding->kind == SEM_BIND_ROOT_PATH)
        return binding->pathSpec &&
               semanticPathMatchesNode(binding->pathSpec, inserted);
    if (binding->kind == SEM_BIND_EXACT_STRING ||
        binding->kind == SEM_BIND_TYPE_TERMINAL ||
        binding->kind == SEM_BIND_EXACT_PATH ||
        binding->kind == SEM_BIND_TYPE_PATH)
        return binding->grammarSlot &&
               semanticNodeSatisfiesConstraint(
                       inserted,
                       binding->grammarSlot,
                       binding->slotConstraint);
    return 1;
}

/* Deleting one Sequence occurrence is permitted only at the same minimum
 * used by its semantic binding. A root semantic occurrence protects its
 * descendants, but its own boundary is the object explicitly being deleted
 * and therefore is not an additional blocker here. Independent semantic
 * boundaries nested below it remain protected. */
static bool semanticSequenceNodeCanBeDeleted(
        parsedTokenNode *node,
        const SemanticNodeBinding *binding){
    if (!node || !node->type)
        return 0;

    bool atMinimum;
    if (binding &&
        (binding->kind == SEM_BIND_EXACT_STRING ||
         binding->kind == SEM_BIND_TYPE_TERMINAL)){
        atMinimum = 1;
    }
    else if (binding && binding->pathSpec){
        atMinimum = node->size == binding->pathSpec->semanticMinLength;
    }
    else if (node->type->kind == 1){
        atMinimum = node->type->tokenType->effective == 2 ||
                    node->size == node->type->tokenType->minLength;
    }
    else{
        atMinimum = node->size == node->type->nestedTokenType->minLength;
    }
    if (!atMinimum)
        return 0;

    int protectedCount = semanticProtectedBoundaryCount(
            currentSemanticBindings, node);
    if (binding && binding->isBoundary && protectedCount > 0)
        protectedCount--;
    return protectedCount == 0;
}

/* The adjacent occurrence proves that deleting the current one does not
 * violate `+`'s at-least-one rule. For a constrained slot, explicitly
 * verify that this remaining occurrence belongs to the same S/T/P domain. */
static bool semanticSequenceNeighborCanRemain(
        parsedTokenNode *neighbor,
        parsedTokenNode *current,
        const SemanticNodeBinding *binding){
    if (!neighbor || !current ||
        !isParsedTokenSameType(current, neighbor))
        return 0;
    if (!binding || !binding->slotConstraint)
        return 1;
    return binding->grammarSlot &&
           semanticNodeSatisfiesConstraint(
                   neighbor,
                   binding->grammarSlot,
                   binding->slotConstraint);
}

/* A semantic collapse keeps Family 3c's original operation: one existing
 * same-grammar-type child replaces its parent, while every other child must
 * already be removable/minimal.  The selected child is additionally legal
 * only when it still satisfies the semantic constraint of its source slot
 * and denotes the same semantic path type as the node being collapsed.
 *
 * A root semantic boundary also needs a root rule for the selected path;
 * otherwise the copied child would lose its semantic type when bindings are
 * rebuilt after the mutation. */
static bool semanticCollapseCandidateAllowed(
        const SemanticNodeBinding *currentBinding,
        parsedTokenNode *candidate){
    if (!currentBinding || !currentBinding->pathSpec || !candidate ||
        !candidate->type || candidate->type->kind != 2)
        return 0;

    const SemanticNodeBinding *candidateBinding = semanticBindingFor(
            currentSemanticBindings, candidate);
    if (!candidateBinding || !candidateBinding->pathSpec)
        return 0;

    int currentType = currentBinding->pathSpec->semanticTypeId;
    int candidateType = candidateBinding->pathSpec->semanticTypeId;
    if (currentType < 0 || candidateType != currentType)
        return 0;

    if (candidateBinding->slotConstraint &&
        (!candidateBinding->grammarSlot ||
         !semanticNodeSatisfiesConstraint(
                 candidate,
                 candidateBinding->grammarSlot,
                 candidateBinding->slotConstraint)))
        return 0;

    /* When the current node itself occupies a constrained parent slot, the
     * selected child must also be admissible in that destination slot. */
    if (currentBinding->slotConstraint &&
        !semanticConstraintAllowsPath(
                currentBinding->slotConstraint,
                candidateBinding->pathSpec))
        return 0;

    if (currentBinding->kind == SEM_BIND_ROOT_PATH){
        const SemanticPathSpec *root = semanticFindRootRule(
                candidate->type->nestedTokenType,
                candidate->type->nestedTokenPath->tokenPathIndex);
        if (!root || root->semanticTypeId != currentType ||
            !semanticPathMatchesNode(root, candidate))
            return 0;
    }
    return 1;
}

static parsedTokenNode *generateMinimalForBinding(
        parsedTokenNode *node,
        const SemanticNodeBinding *binding,
        int *id){
    if (!node || !node->type)
        return NULL;
    if (!binding || binding->kind == SEM_BIND_NONE)
        return generateMinimalSlotNode(
                node->type->kind,
                node->type->kind == 1 ? node->type->tokenType : NULL,
                node->type->kind == 2 ? node->type->nestedTokenType : NULL,
                node->type->multiple, id);
    if (binding->kind == SEM_BIND_EXACT_STRING ||
        binding->kind == SEM_BIND_TYPE_TERMINAL){
        tokenPathType *slot = binding->grammarSlot
            ? binding->grammarSlot : node->type;
        return generateMinimalSemanticSlot(slot,
                                           binding->slotConstraint, id);
    }
    if (binding->pathSpec){
        const SemanticPathSpec *spec = binding->pathSpec;
        if (binding->kind == SEM_BIND_TYPE_PATH){
            const SemanticPathSpec *minimum = semanticMinPathForType(
                    binding->requiredTypeId, node->type->nestedTokenType);
            if (minimum)
                spec = minimum;
        }
        return generatePathInstance(node->type->nestedTokenType,
                                    spec->tokenPath, spec,
                                    node->type->multiple, id);
    }
    return NULL;
}

/* Build one semantic Family-3a replacement. Existing children may be reused
 * only when they satisfy both the grammar slot and its semantic constraint;
 * every other slot is instantiated at the semantic minimum. */
static parsedTokenNode *buildSemanticPathReplacement(
        parsedTokenNode *current,
        const SemanticPathSpec *candidate,
        parsedTokenNode **oldChildren,
        const bool *deletable,
        int oldCount,
        int *nextId){
    if (!current || !candidate || !nextId)
        return NULL;
    tokenPath *path = candidate->tokenPath;
    int slotCount = path->num;
    parsedTokenNode **children = (parsedTokenNode**)calloc(
            (size_t)slotCount + 1, sizeof(*children));
    bool *used = (bool*)calloc((size_t)oldCount + 1, sizeof(*used));
    if (!children || !used){
        free(children);
        free(used);
        return NULL;
    }

    int cursor = 0;
    bool illegal = 0;
    for (int s = 0; s < slotCount; s++){
        tokenPathType *slot = &path->tokenArr[s];
        const SemanticSlotConstraint *constraint =
            semanticFindSlotConstraint(candidate, s);
        while (cursor < oldCount){
            parsedTokenNode *child = oldChildren[cursor];
            if (!used[cursor] && isTypeEqual(child->type, slot) &&
                semanticNodeSatisfiesConstraint(child, slot, constraint)){
                children[s] = copySubtree(child);
                if (children[s] && children[s]->type)
                    children[s]->type->multiple = slot->multiple;
                used[cursor] = children[s] != NULL;
                cursor++;
                break;
            }
            cursor++;
        }
        if (!children[s])
            children[s] = generateMinimalSemanticSlot(slot, constraint,
                                                       nextId);
        if (!children[s]){
            illegal = 1;
            break;
        }
    }
    for (int c = 0; !illegal && c < oldCount; c++)
        if (!used[c] && !deletable[c])
            illegal = 1;

    if (illegal){
        for (int s = 0; s < slotCount; s++)
            freeDetachedReplacement(children[s]);
        free(children);
        free(used);
        return NULL;
    }
    for (int s = 0; s < slotCount; s++){
        children[s]->nextNode = s + 1 < slotCount ? children[s + 1] : NULL;
        children[s]->lastNode = s > 0 ? children[s - 1] : NULL;
    }

    parsedTokenNode *replacement = (parsedTokenNode*)calloc(
            1, sizeof(*replacement));
    if (replacement)
        replacement->type = (tokenPathType*)calloc(1,
                                                   sizeof(*replacement->type));
    if (!replacement || !replacement->type){
        if (replacement) free(replacement);
        if (slotCount > 0)
            freeParsedTokenNode(children[0]);
        free(children);
        free(used);
        return NULL;
    }
    replacement->type->kind = 2;
    replacement->type->nestedTokenType = candidate->tokenPathSet;
    replacement->type->nestedTokenPath = candidate->tokenPath;
    replacement->type->multiple = current->type->multiple;
    replacement->nextLayer = slotCount > 0 ? children[0] : NULL;
    replacement->lastNode = current->lastNode;
    replacement->nextNode = current->nextNode;
    replacement->lastLayer = current->lastLayer;
    replacement->layer = current->layer;
    replacement->depth = current->depth;
    for (parsedTokenNode *p = replacement->nextLayer; p; p = p->nextNode)
        p->lastLayer = replacement;
    replacement->nextNode = NULL;
    setParsedTokenNodeIds(replacement, nextId);
    replacement->id = current->id;
    replacement->nextNode = current->nextNode;
    setParsedTokenItemNums(replacement);
    updateRelativeDepth(replacement);

    free(children);
    free(used);
    return replacement;
}

/* Semantic Family-3b: wrap a copy of current in a compatible self slot of a
 * semantic candidate path. Other slots use constrained minima. */
static parsedTokenNode *buildSemanticSelfNesting(
        parsedTokenNode *current,
        const SemanticPathSpec *currentSpec,
        const SemanticPathSpec *wrapperSpec,
        int selfSlot,
        int *nextId){
    if (!current || !currentSpec || !wrapperSpec || !nextId ||
        selfSlot < 0 || selfSlot >= wrapperSpec->tokenPath->num)
        return NULL;
    tokenPath *path = wrapperSpec->tokenPath;
    int slotCount = path->num;
    parsedTokenNode **children = (parsedTokenNode**)calloc(
            (size_t)slotCount + 1, sizeof(*children));
    if (!children)
        return NULL;
    bool failed = 0;
    for (int s = 0; s < slotCount; s++){
        if (s == selfSlot){
            children[s] = copySubtree(current);
            if (children[s] && children[s]->type)
                children[s]->type->multiple =
                    path->tokenArr[s].multiple;
        }
        else
            children[s] = generateMinimalSemanticSlot(
                    &path->tokenArr[s],
                    semanticFindSlotConstraint(wrapperSpec, s), nextId);
        if (!children[s]){
            failed = 1;
            break;
        }
    }
    if (failed){
        for (int s = 0; s < slotCount; s++)
            freeDetachedReplacement(children[s]);
        free(children);
        return NULL;
    }
    for (int s = 0; s < slotCount; s++){
        children[s]->nextNode = s + 1 < slotCount ? children[s + 1] : NULL;
        children[s]->lastNode = s > 0 ? children[s - 1] : NULL;
    }

    parsedTokenNode *replacement = (parsedTokenNode*)calloc(
            1, sizeof(*replacement));
    if (replacement)
        replacement->type = (tokenPathType*)calloc(1,
                                                   sizeof(*replacement->type));
    if (!replacement || !replacement->type){
        if (replacement) free(replacement);
        if (slotCount > 0)
            freeParsedTokenNode(children[0]);
        free(children);
        return NULL;
    }
    replacement->type->kind = 2;
    replacement->type->nestedTokenType = wrapperSpec->tokenPathSet;
    replacement->type->nestedTokenPath = wrapperSpec->tokenPath;
    replacement->type->multiple = current->type->multiple;
    replacement->nextLayer = slotCount > 0 ? children[0] : NULL;
    replacement->lastNode = current->lastNode;
    replacement->nextNode = current->nextNode;
    replacement->lastLayer = current->lastLayer;
    replacement->layer = current->layer;
    replacement->depth = current->depth;
    for (parsedTokenNode *p = replacement->nextLayer; p; p = p->nextNode)
        p->lastLayer = replacement;
    replacement->nextNode = NULL;
    setParsedTokenNodeIds(replacement, nextId);
    replacement->id = current->id;
    replacement->nextNode = current->nextNode;
    setParsedTokenItemNums(replacement);
    updateRelativeDepth(replacement);
    free(children);
    (void)currentSpec;
    return replacement;
}

/* Rebuild the lastLayer (parent) and lastNode (previous-sibling) pointers
 * of `node`, its sibling chain, and every descendant chain, rooting them
 * at `parent`; pass NULL to re-root a whole tree. */
void repairLastLayer(parsedTokenNode *node, parsedTokenNode *parent) {
    parsedTokenNode *previous = NULL;

    for (parsedTokenNode *p = node; p != NULL; p = p->nextNode) {
        p->lastLayer = parent;
        p->lastNode = previous;

        repairLastLayer(p->nextLayer, p);
        previous = p;
    }
}

/* ------------------------------------------------------------------ */
/* mutation application                                                */
/* ------------------------------------------------------------------ */

/* Apply one mutation to mutator->initTokens in place. The target is the
 * node whose id equals mutator->location; mutator->mutateMethod selects
 * the edit:
 *   0 = replace the node with mutator->mutatorNode (old node freed),
 *   1 = insert mutator->mutatorNode before it,
 *   2 = insert mutator->mutatorNode after it,
 *   3 = delete it (mutator->mutatorNode must be NULL).
 * Replacing the root rewrites mutator->initTokens itself. Afterwards the
 * whole tree is re-conditioned: parent pointers (repairLastLayer),
 * relative levels/depths, item counts, and node ids are recomputed.
 * Called by pathRelinking() in path_relinking.c. */
void applyMutate(mutator *mutator) {
    if (mutator == NULL)
        return;
    Queue *queue = createQueue(sizeof(parsedTokenNode *));
    enqueue(queue, &mutator->initTokens);
    parsedTokenNode *currentNode;

    while (!isQueueEmpty(queue)) {
        dequeue(queue, &currentNode);
        if (currentNode->id == mutator->location) {
            parsedTokenNode *newNode = mutator->mutatorNode;
            int method = mutator->mutateMethod;

            if(method == 0 || method == 1) {
                if(currentNode->lastNode == NULL) {
                    if(currentNode->lastLayer == NULL) {
                        mutator->initTokens = newNode;
                    }
                    else{
                        currentNode->lastLayer->nextLayer = newNode;
                    }
                    newNode->lastNode = NULL;
                }
                else{
                    currentNode->lastNode->nextNode = newNode;
                    newNode->lastNode = currentNode->lastNode;
                }
                newNode->lastLayer = currentNode->lastLayer;
                newNode->nextNode = (method == 0) ? currentNode->nextNode : currentNode;
                if(newNode->nextNode)
                    newNode->nextNode->lastNode = newNode;

                if(method == 1) {
                    currentNode->lastNode = newNode;
                    if(newNode->lastNode == NULL)
                        newNode->lastLayer->nextLayer = newNode;
                }

                if (method == 0) {
                    if (currentNode->type->kind == 1){
                        free(currentNode->token);
                        free(currentNode->type);
                        free(currentNode);
                    }else{
                        currentNode->lastLayer = currentNode->nextNode = currentNode->lastNode = NULL;
                        freeParsedTokenNode(currentNode);
                    }
                }
            }
            else if (method == 2) {
                newNode->lastLayer = currentNode->lastLayer;
                newNode->lastNode = currentNode;
                newNode->nextNode = currentNode->nextNode;
                if (currentNode->nextNode)
                    currentNode->nextNode->lastNode = newNode;
                currentNode->nextNode = newNode;
            }
            else if (method == 3) {
                if (currentNode->nextNode)
                    currentNode->nextNode->lastNode = currentNode->lastNode;
                if (currentNode->lastNode)
                    currentNode->lastNode->nextNode = currentNode->nextNode;
                else {
                    if (currentNode->lastLayer)
                        currentNode->lastLayer->nextLayer = currentNode->nextNode;
                    else
                        mutator->initTokens = currentNode->nextNode;
                }
                currentNode->nextNode = NULL;
                freeParsedTokenNode(currentNode);
            }
            break;
        }

        if (currentNode->nextNode != NULL)
            enqueue(queue, &currentNode->nextNode);
        if (currentNode->nextLayer != NULL)
            enqueue(queue, &currentNode->nextLayer);
    }

    repairLastLayer(mutator->initTokens, NULL);
    for (parsedTokenNode *p = mutator->initTokens; p != NULL; p = p->nextNode) {
        updateRelativeLevel(p);
        updateRelativeDepth(p);
        setParsedTokenItemNums(p);
    }
    int id = 1;
    setParsedTokenNodeIds(mutator->initTokens, &id);
    destroyQueue(queue);
}

/* ------------------------------------------------------------------ */
/* neighborhood construction                                           */
/* ------------------------------------------------------------------ */

/* Build the path-relinking neighborhood between initParsedTokens (current
 * tree) and guideParsedTokens (target tree). The initial tree is walked in
 * BFS order; each visited node contributes candidates from up to three
 * families (see the file header): terminal-token mutation on kind==1
 * leaves, sibling insert/delete for repetition-allowed (type->multiple)
 * tokens, and at most one structural replacement per kind==2 node
 * (alternate token path, self-nesting, or collapse), ranked by the
 * local-distance pre-filter with a full-GSD fallback. initParsedTokenSize
 * seeds the id allocator used for synthesized subtrees; guideParsedTokenSize
 * is currently unused. Only candidates strictly reducing the baseline GSD
 * (originMutateDistance) are kept. Returns the head of the candidate list
 * (mutatorSet) for pathRelinking() to consume, or NULL on invalid input
 * or allocation failure. */
mutator* mutate(parsedTokenNode *initParsedTokens, parsedTokenNode *guideParsedTokens, int initParsedTokenSize, int guideParsedTokenSize){
    if(initParsedTokens == NULL || guideParsedTokens == NULL)
        return NULL;
    statsPhaseBegin(STATS_PHASE_PR_CANDIDATE);
    initMutatorParsedTokens = initParsedTokens;
    guideMutatorParsedTokens = guideParsedTokens;
    statsAddGSDCall(1);
    statsPhaseBegin(STATS_PHASE_GSD);
    originMutateDistance = parsedTokenDistance(initParsedTokens, guideParsedTokens, NULL, NULL);
    statsPhaseEnd(STATS_PHASE_GSD);
    mutatorSensitivityBuild(initParsedTokens, guideParsedTokens, 0);

    int semanticValid = 1;
    char semanticError[256];
    currentSemanticBindings = semanticBuildBindings(
            initParsedTokens, &semanticValid,
            semanticError, sizeof(semanticError));
    if (!semanticValid){
        fprintf(stderr, "[semantic] Mutator rejected invalid input: %s\n",
                semanticError[0] ? semanticError : "unknown error");
        mutatorSensitivityFree();
        statsPhaseEnd(STATS_PHASE_PR_CANDIDATE);
        return NULL;
    }

    currentMutator = NULL;
    Queue *queue = createQueue(sizeof (parsedTokenNode*));
    mutatorSet = NULL;
    pendingLocalMutator *pendingSet = NULL;
    enqueue(queue, &initParsedTokens);

    while(!isQueueEmpty(queue)){
        currentMutator = NULL;
        dequeue(queue, &currentMutateNode);
        const SemanticNodeBinding *semanticBinding = semanticBindingFor(
                currentSemanticBindings, currentMutateNode);
        if(currentMutateNode->nextLayer != NULL)
            enqueue(queue, &currentMutateNode->nextLayer);
        if(currentMutateNode->nextNode != NULL)
            enqueue(queue, &currentMutateNode->nextNode);
        /* Root only (only the root has no parent): when the root nonterminal
         * already sits at its minimal size, try splicing it out, measure the
         * GSD without it, and record a method-3 (delete) mutator if the
         * distance strictly improves. */
        if(currentMutateNode->lastLayer == NULL){
            if(currentMutateNode->type->kind == 2 &&
               semanticProtectedBoundaryCount(currentSemanticBindings,
                                                currentMutateNode) == 0 &&
               currentMutateNode->size ==
                   currentMutateNode->type->nestedTokenPath->minLength){
                int distance;
                if(currentMutateNode->lastNode){
                    currentMutateNode->lastNode->nextNode = currentMutateNode->nextNode;
                    if (currentMutateNode->nextNode)
                        currentMutateNode->nextNode->lastNode = currentMutateNode->lastNode;
                    distance = parsedTokenDistance(initParsedTokens, guideParsedTokens, NULL, NULL);
                    currentMutateNode->lastNode->nextNode = currentMutateNode;
                    if (currentMutateNode->nextNode)
                        currentMutateNode->nextNode->lastNode = currentMutateNode;
                }
                else{
                    distance = parsedTokenDistance(currentMutateNode->nextNode, guideParsedTokens, NULL, NULL);
                }
                if(distance != -1 && distance < originMutateDistance){
                    mutator *newMutator = malloc(sizeof (mutator));
                    newMutator->distance = distance;
                    newMutator->initTokens = initParsedTokens;
                    newMutator->guideTokens = guideParsedTokens;
                    newMutator->mutateMethod = 3;
                    newMutator->mutatorNode = NULL;
                    newMutator->location = currentMutateNode->id;
                    newMutator->next = mutatorSet;
                    mutatorSet = newMutator;
                }
            }
        }

        /* Family 2 — repetition (type->multiple): offer an extra sibling
         * holding the node's minimal instantiation. It is tried after the
         * current node (method 2) and, when the previous sibling is not of
         * the same type, also before it (method 1); in addition, a
         * minimal-size node that has an adjacent same-type sibling can be
         * deleted (method 3). Each variant is trial-spliced and measured
         * with the full GSD, and only the best-scoring survivor is kept
        * (storeM). */
        if(currentMutateNode->type->multiple){
            int id = initParsedTokenSize + 1;
            parsedTokenNode *newNode = generateMinimalForBinding(
                    currentMutateNode, semanticBinding, &id);
            mutator *storeM = NULL;
            if (!semanticSequenceInsertionSatisfiesBinding(
                        newNode, semanticBinding)){
                freeDetachedReplacement(newNode);
                goto family2_done;
            }
            newNode->nextNode = currentMutateNode->nextNode;
            newNode->lastLayer = currentMutateNode->lastLayer;
            newNode->lastNode = currentMutateNode;
            currentMutateNode->nextNode = newNode;
            int distance = parsedTokenDistance(initParsedTokens, guideParsedTokens, NULL, NULL);
            currentMutateNode->nextNode = newNode->nextNode;
            if (distance < originMutateDistance){
                mutator *m = malloc(sizeof(mutator));
                m->distance = distance;
                m->initTokens = initParsedTokens;
                m->guideTokens = guideParsedTokens;
                m->mutateMethod = 2;
                m->mutatorNode = newNode;
                m->location = currentMutateNode->id;
                storeM = m;
            }
            else {
                newNode->nextNode = NULL;
                freeParsedTokenNode(newNode);
            }
            if(currentMutateNode->lastNode == NULL || !isParsedTokenSameType(currentMutateNode, currentMutateNode->lastNode)){
                parsedTokenNode *newNodeFront = generateMinimalForBinding(
                        currentMutateNode, semanticBinding, &id);
                if (!semanticSequenceInsertionSatisfiesBinding(
                            newNodeFront, semanticBinding)){
                    freeDetachedReplacement(newNodeFront);
                    goto family2_after_front;
                }
                newNodeFront->nextNode = currentMutateNode;
                newNodeFront->lastLayer = currentMutateNode->lastLayer;
                newNodeFront->lastNode = currentMutateNode->lastNode;
                if(newNodeFront->lastNode)
                    currentMutateNode->lastNode->nextNode = newNodeFront;
                else if(currentMutateNode->lastLayer)
                    currentMutateNode->lastLayer->nextLayer = newNodeFront;
                parsedTokenNode *trialTree = currentMutateNode->lastLayer ||
                                             currentMutateNode->lastNode
                    ? initParsedTokens : newNodeFront;
                distance = parsedTokenDistance(trialTree, guideParsedTokens,
                                               NULL, NULL);
                if(newNodeFront->lastNode)
                    newNodeFront->lastNode->nextNode = currentMutateNode;
                else if(newNodeFront->lastLayer){
                    newNodeFront->lastLayer->nextLayer = currentMutateNode;
                }
                if (distance < originMutateDistance){
                    mutator *m = malloc(sizeof(mutator));
                    m->distance = distance;
                    m->initTokens = initParsedTokens;
                    m->guideTokens = guideParsedTokens;
                    m->mutateMethod = 1;
                    m->mutatorNode = newNodeFront;
                    m->location = currentMutateNode->id;
                    if (!storeM){
                        storeM = m;
                    }
                    else if(m->distance < storeM->distance){
                        storeM->mutatorNode->nextNode = NULL;
                        freeParsedTokenNode(storeM->mutatorNode);
                        free(storeM);
                        storeM = m;
                    }
                    else{
                        m->mutatorNode->nextNode = NULL;
                        freeParsedTokenNode(m->mutatorNode);
                        free(m);
                    }
                }
                else {
                    newNodeFront->nextNode = NULL;
                    freeParsedTokenNode(newNodeFront);
                }
            }
family2_after_front:

            if (semanticSequenceNodeCanBeDeleted(
                        currentMutateNode, semanticBinding)){
                if (semanticSequenceNeighborCanRemain(
                            currentMutateNode->nextNode,
                            currentMutateNode,
                            semanticBinding) ||
                    semanticSequenceNeighborCanRemain(
                            currentMutateNode->lastNode,
                            currentMutateNode,
                            semanticBinding)){
                    int delDist;
                    if (currentMutateNode->lastNode){
                        currentMutateNode->lastNode->nextNode = currentMutateNode->nextNode;
                        delDist = parsedTokenDistance(initParsedTokens, guideParsedTokens, NULL, NULL);
                        currentMutateNode->lastNode->nextNode = currentMutateNode;
                    } else if (currentMutateNode->lastLayer){
                        currentMutateNode->lastLayer->nextLayer = currentMutateNode->nextNode;
                        delDist = parsedTokenDistance(initParsedTokens, guideParsedTokens, NULL, NULL);
                        currentMutateNode->lastLayer->nextLayer = currentMutateNode;
                    } else {
                        delDist = parsedTokenDistance(currentMutateNode->nextNode, guideParsedTokens, NULL, NULL);
                    }

                    if (delDist < originMutateDistance){
                        mutator *m = malloc(sizeof(mutator));
                        m->distance = delDist;
                        m->initTokens = initParsedTokens;
                        m->guideTokens = guideParsedTokens;
                        m->mutateMethod = 3;
                        m->mutatorNode = NULL;
                        m->location = currentMutateNode->id;
                        if (!storeM){
                            storeM = m;
                        }
                        else if(m->distance < storeM->distance){
                            storeM->mutatorNode->nextNode = NULL;
                            freeParsedTokenNode(storeM->mutatorNode);
                            free(storeM);
                            storeM = m;
                        }
                        else
                            free(m);
                    }
                }
            }
            if(storeM){
                storeM->next = mutatorSet;
                mutatorSet = storeM;
            }
family2_done:
            ;
        }

        /* Family 3 — structural replacement for nonterminal (kind==2)
         * nodes: exactly one winning replacement per node is emitted. */
        if (currentMutateNode->type->kind == 2){
            /* Snapshot the node's children and mark which of them may be
             * dropped (childCanBeRemoved) when re-matching them against
             * alternative token paths below. */
            int oldCount = 0;
            for (parsedTokenNode *ch = currentMutateNode->nextLayer; ch; ch = ch->nextNode)
                oldCount++;

            parsedTokenNode **oldChildren = (parsedTokenNode**)calloc(oldCount + 5, sizeof(parsedTokenNode*));
            bool *deletable = (bool*)calloc(oldCount + 5, sizeof(bool));
            if (!oldChildren || !deletable) {
                free(oldChildren); free(deletable);
                continue;
            }

            int idx = 0;
            for (parsedTokenNode *ch = currentMutateNode->nextLayer; ch; ch = ch->nextNode)
                oldChildren[idx++] = ch;

            for (int c = 0; c < oldCount; c++)
                deletable[c] = semanticChildCanBeRemoved(oldChildren[c]);

            int pathNums = currentMutateNode->type->nestedTokenType->tokenPathsNum;
            int curPathIdx = currentMutateNode->type->nestedTokenPath->tokenPathIndex;
            int nextNewId = initParsedTokenSize + 1;

            /* The per-node winner is tracked here; candidates are fed
             * through selectStructuralCandidate(), which prefers the cheap
             * local-distance pre-filter and only falls back to the full
             * GSD when the pre-filter is unavailable. */
            parsedTokenNode *bestNewNode = NULL;
            int bestDist = -1;
            bool bestWasLocal = 0;
            MutatorLocalScore bestLocalScore;
            memset(&bestLocalScore, 0, sizeof(bestLocalScore));
            bool semanticPathBound = semanticBinding &&
                semanticBinding->pathSpec &&
                (semanticBinding->kind == SEM_BIND_ROOT_PATH ||
                 semanticBinding->kind == SEM_BIND_EXACT_PATH ||
                 semanticBinding->kind == SEM_BIND_TYPE_PATH);

            /* Family 3a — alternate token paths: for every production of
             * this nonterminal other than the current one, greedily match
             * existing children (in order, by type equality) onto the new
             * path's slots, fill the remaining slots with minimal nodes
             * (generateMinimalSlotNode), and skip paths whose unmatched
             * children cannot be removed. */
            if (!semanticPathBound)
            for (int i = 0; i < pathNums; i++){
                if (i == curPathIdx) continue;

                tokenPath *newPath = &currentMutateNode->type->nestedTokenType->tokenPathArr[i];
                const SemanticPathSpec *activatedRoot = semanticFindRootRule(
                        currentMutateNode->type->nestedTokenType, i);
                if (activatedRoot){
                    parsedTokenNode *semanticNode =
                        buildSemanticPathReplacement(
                                currentMutateNode, activatedRoot,
                                oldChildren, deletable, oldCount,
                                &nextNewId);
                    if (semanticNode)
                        selectStructuralCandidate(
                                currentMutateNode, semanticNode,
                                &bestNewNode, &bestLocalScore,
                                &bestDist, &bestWasLocal);
                    continue;
                }
                int slotCount = newPath->num;

                parsedTokenNode **matched = (parsedTokenNode**)calloc(slotCount + 5, sizeof(parsedTokenNode*));
                bool *childUsed = (bool*)calloc(oldCount + 5, sizeof(bool));
                if (!matched || !childUsed) {
                    free(matched); free(childUsed);
                    continue;
                }
                int childIdx = 0;
                bool illegal = 0;

                for (int s = 0; s < slotCount; s++){

                    tokenPathType *slot = &newPath->tokenArr[s];
                    bool found = 0;

                    while (childIdx < oldCount && !found){
                        if (childUsed[childIdx]){
                            childIdx++;
                            continue;
                        }
                        parsedTokenNode *ch = oldChildren[childIdx];
                        bool compatible = isTypeEqual(ch->type, slot);
                        if (compatible){
                            matched[s] = copySubtree(ch);
                            if (matched[s] && matched[s]->type)
                                matched[s]->type->multiple = slot->multiple;
                            childUsed[childIdx] = 1;
                            found = 1;
                            childIdx++;
                        } else {
                            childIdx++;
                        }
                    }

                    if (!found){
                        matched[s] = generateMinimalSlotNode(slot->kind, slot->kind == 1 ? slot->tokenType : NULL, slot->kind == 2 ? slot->nestedTokenType : NULL, slot->multiple, &nextNewId);
                    }
                }

                for (int c = 0; c < oldCount; c++){
                    if (!childUsed[c] && !deletable[c]){
                        illegal = 1;
                        break;
                    }
                }
                if (illegal){
                    for (int s = 0; s < slotCount; s++)
                        if (matched[s])
                            freeParsedTokenNode(matched[s]);
                    free(matched);
                    free(childUsed);
                    continue;
                }

                for (int s = 0; s < slotCount; s++){
                    matched[s]->nextNode = (s+1 < slotCount) ? matched[s+1] : NULL;
                    matched[s]->lastNode = (s > 0) ? matched[s-1] : NULL;
                }

                parsedTokenNode *newNode = malloc(sizeof(parsedTokenNode));
                newNode->type = malloc(sizeof(tokenPathType));
                newNode->type->kind = 2;
                newNode->type->nestedTokenType = currentMutateNode->type->nestedTokenType;
                newNode->type->nestedTokenPath = newPath;
                newNode->type->multiple = currentMutateNode->type->multiple;
                newNode->token = NULL;
                newNode->nextNode = NULL;
                newNode->nextLayer = matched[0];
                int allocate_id = initParsedTokens->itemsNum + 1;
                setParsedTokenNodeIds(newNode, &allocate_id);
                setParsedTokenItemNums(newNode);
                newNode->nextNode = currentMutateNode->nextNode;
                newNode->lastNode = currentMutateNode->lastNode;
                newNode->lastLayer = currentMutateNode->lastLayer;
                updateRelativeDepth(newNode);
                newNode->layer = currentMutateNode->layer;
                newNode->depth = currentMutateNode->depth;
                newNode->id = currentMutateNode->id;

                for (parsedTokenNode *p = matched[0]; p; p = p->nextNode)
                    p->lastLayer = newNode;
                selectStructuralCandidate(
                        currentMutateNode,
                        newNode,
                        &bestNewNode,
                        &bestLocalScore,
                        &bestDist,
                        &bestWasLocal);
                free(matched);
                free(childUsed);
            }

            /* A bound semantic node replaces paths only inside its semantic
             * domain. Grammar-wide path substitution is deliberately absent. */
            if (semanticPathBound){
                int candidates = semanticPathCandidateCount(
                        semanticBinding,
                        currentMutateNode->type->nestedTokenType);
                for (int i = 0; i < candidates; i++){
                    const SemanticPathSpec *candidate =
                        semanticPathCandidateAt(
                                semanticBinding,
                                currentMutateNode->type->nestedTokenType, i);
                    if (!candidate || candidate == semanticBinding->pathSpec)
                        continue;
                    parsedTokenNode *semanticNode =
                        buildSemanticPathReplacement(
                                currentMutateNode, candidate,
                                oldChildren, deletable, oldCount,
                                &nextNewId);
                    if (semanticNode)
                        selectStructuralCandidate(
                                currentMutateNode, semanticNode,
                                &bestNewNode, &bestLocalScore,
                                &bestDist, &bestWasLocal);
                }
            }

            /* Family 3b — self-nesting: a path of the same nonterminal
             * that contains a slot of this node's own type yields a
             * wrapper node embedding a copy of the node itself in that
             * slot, with minimal siblings filling the others. */
            if (!semanticPathBound)
            for (int i = 0; i < pathNums; i++){
                tokenPath *nestPath = &currentMutateNode->type->nestedTokenType->tokenPathArr[i];
                if (semanticFindRootRule(
                        currentMutateNode->type->nestedTokenType, i))
                    continue;
                for (int s = 0; s < nestPath->num; s++){
                    tokenPathType *slot = &nestPath->tokenArr[s];
                    if (isTypeEqual(currentMutateNode->type, slot)){

                        parsedTokenNode *selfCopy = copySubtree(currentMutateNode);
                        if (!selfCopy)
                            continue;
                        if (selfCopy->type)
                            selfCopy->type->multiple = slot->multiple;

                        int slotCnt = nestPath->num;
                        parsedTokenNode **children = (parsedTokenNode**)calloc(slotCnt + 5, sizeof(parsedTokenNode*));
                        if (!children) continue;

                        for (int slotIdx = 0; slotIdx < slotCnt; slotIdx++){
                            if (slotIdx == s){
                                children[slotIdx] = selfCopy;
                            } else {
                                tokenPathType *sl = &nestPath->tokenArr[slotIdx];
                                children[slotIdx] = generateMinimalSlotNode(
                                        sl->kind,
                                        sl->kind == 1 ? sl->tokenType : NULL,
                                        sl->kind == 2 ? sl->nestedTokenType : NULL,
                                        sl->multiple,
                                        &nextNewId);
                            }
                        }
                        for (int j = 0; j < slotCnt; j++){
                            children[j]->nextNode = (j + 1 < slotCnt) ? children[j + 1] : NULL;
                            children[j]->lastNode = (j > 0) ? children[j - 1] : NULL;
                        }

                        parsedTokenNode *nestNode = calloc(1, sizeof(parsedTokenNode));
                        nestNode->type = calloc(1, sizeof(tokenPathType));
                        nestNode->type->kind = 2;
                        nestNode->type->nestedTokenType = currentMutateNode->type->nestedTokenType;
                        nestNode->type->nestedTokenPath  = nestPath;
                        nestNode->type->multiple = currentMutateNode->type->multiple;
                        nestNode->type->tokenType = NULL;
                        nestNode->nextLayer = children[0];
                        nestNode->nextNode = NULL;
                        int allocate_id = initParsedTokens->itemsNum + 1;
                        setParsedTokenNodeIds(nestNode, &allocate_id);
                        setParsedTokenItemNums(nestNode);
                        nestNode->lastNode = currentMutateNode->lastNode;
                        nestNode->nextNode = currentMutateNode->nextNode;
                        nestNode->lastLayer = currentMutateNode->lastLayer;
                        for (parsedTokenNode *p = children[0]; p; p = p->nextNode)
                            p->lastLayer = nestNode;
                        nestNode->id = currentMutateNode->id;

                        setParsedTokenItemNums(nestNode);
                        updateRelativeDepth(nestNode);
                        selectStructuralCandidate(
                                currentMutateNode,
                                nestNode,
                                &bestNewNode,
                                &bestLocalScore,
                                &bestDist,
                                &bestWasLocal);
                        free(children);
                    }
                }
            }

            if (semanticPathBound){
                int candidates = semanticPathCandidateCount(
                        semanticBinding,
                        currentMutateNode->type->nestedTokenType);
                for (int i = 0; i < candidates; i++){
                    const SemanticPathSpec *wrapper =
                        semanticPathCandidateAt(
                                semanticBinding,
                                currentMutateNode->type->nestedTokenType, i);
                    if (!wrapper)
                        continue;
                    for (int s = 0; s < wrapper->tokenPath->num; s++){
                        tokenPathType *slot = &wrapper->tokenPath->tokenArr[s];
                        const SemanticSlotConstraint *constraint =
                            semanticFindSlotConstraint(wrapper, s);
                        if (!isTypeEqual(currentMutateNode->type, slot) ||
                            !semanticConstraintAllowsPath(
                                    constraint, semanticBinding->pathSpec))
                            continue;
                        parsedTokenNode *nested = buildSemanticSelfNesting(
                                currentMutateNode,
                                semanticBinding->pathSpec,
                                wrapper, s, &nextNewId);
                        if (nested)
                            selectStructuralCandidate(
                                    currentMutateNode, nested,
                                    &bestNewNode, &bestLocalScore,
                                    &bestDist, &bestWasLocal);
                    }
                }
            }

            /* Family 3c — collapse: when exactly one non-removable child
             * is of this node's type (or every child is removable and a
             * same-type child exists), the node can be replaced by that
             * child directly. */
            int nonDel = 0;
            parsedTokenNode *nonDelChild = NULL;
            parsedTokenNode *sameTypeChild = NULL;
            for (int c = 0; c < oldCount; c++){
                if (!deletable[c]){
                    nonDel++;
                    nonDelChild = oldChildren[c];
                }
                if (!sameTypeChild && isTypeEqual(oldChildren[c]->type, currentMutateNode->type)){
                    sameTypeChild = oldChildren[c];
                }
            }
            parsedTokenNode *collapseCandidate = NULL;
            if (nonDel == 1){
                if (isTypeEqual(nonDelChild->type, currentMutateNode->type)){
                    collapseCandidate = nonDelChild;
                }
            } else if (nonDel == 0 && sameTypeChild){
                collapseCandidate = sameTypeChild;
            }

            /* Keep the ordinary collapse operation. For a bound semantic
             * path, only the selected existing slot gains an extra type /
             * constraint check; all other slots have already passed the
             * same minimum-state test through deletable[]. */
            bool collapseAllowed = collapseCandidate &&
                (!semanticPathBound || semanticCollapseCandidateAllowed(
                        semanticBinding, collapseCandidate));
            if (collapseAllowed){
                parsedTokenNode *collapseNode = copySubtree(collapseCandidate);
                if (collapseNode){
                    if (collapseNode->type)
                        collapseNode->type->multiple =
                            currentMutateNode->type->multiple;
                    collapseNode->id = currentMutateNode->id;
                    collapseNode->lastNode = currentMutateNode->lastNode;
                    collapseNode->nextNode = currentMutateNode->nextNode;
                    collapseNode->lastLayer = currentMutateNode->lastLayer;

                    setParsedTokenItemNums(collapseNode);
                    updateRelativeDepth(collapseNode);
                    selectStructuralCandidate(
                            currentMutateNode,
                            collapseNode,
                            &bestNewNode,
                            &bestLocalScore,
                            &bestDist,
                            &bestWasLocal);
                }
            }

            /* Admit the winning structural candidate. A locally
             * pre-filtered winner is deferred through
             * addPendingLocalMutator() for later full-GSD verification
             * (with an immediate fallback evaluation if deferral fails);
             * an already fully-scored winner enters mutatorSet directly as
             * a method-0 (replace) mutator. */
            if (bestNewNode){
                if(bestWasLocal){
                    if(!addPendingLocalMutator(
                            &pendingSet,
                            currentMutateNode,
                            bestNewNode,
                            bestDist)){
                        int distance = evaluateStructuralReplacement(
                                currentMutateNode, bestNewNode);
                        if(distance >= 0 &&
                           distance < originMutateDistance){
                            mutator *m = malloc(sizeof(mutator));
                            if(m != NULL){
                                m->distance = distance;
                                m->initTokens = initParsedTokens;
                                m->guideTokens = guideParsedTokens;
                                m->mutateMethod = 0;
                                m->mutatorNode = bestNewNode;
                                m->location = currentMutateNode->id;
                                m->next = mutatorSet;
                                mutatorSet = m;
                                bestNewNode = NULL;
                            }
                        }
                        freeDetachedReplacement(bestNewNode);
                    }
                }
                else{
                    mutator *m = malloc(sizeof(mutator));
                    if(m != NULL){
                        m->distance = bestDist;
                        m->initTokens = initParsedTokens;
                        m->guideTokens = guideParsedTokens;
                        m->mutateMethod = 0;
                        m->mutatorNode = bestNewNode;
                        m->location = currentMutateNode->id;
                        m->next = mutatorSet;
                        mutatorSet = m;
                    }
                    else{
                        freeDetachedReplacement(bestNewNode);
                    }
                }
            }
            free(oldChildren);
            free(deletable);
        }

        /* Family 1 — terminal mutation on kind==1 leaves. A candidate with
         * the node's shape but no token text is prepared first; effective==1
         * tokens ask the sensitivity analysis
         * (mutatorSensitivityFindTokenOperation) for a distance-improving
         * variant and fall back to enumerating the scanner's single-edit
         * neighborhood via mutatorReceiver(), while keyword tokens try
         * every alternative keyword of their type. The candidate joins
         * mutatorSet only if a strictly improving variant was found. */
        if(currentMutateNode->type->kind == 1 &&
           (!semanticBinding ||
            semanticBinding->kind != SEM_BIND_EXACT_STRING)){
            currentMutator = malloc(sizeof (mutator));
            currentMutator->mutateMethod = 0;
            currentMutator->initTokens = initParsedTokens;
            currentMutator->guideTokens = guideParsedTokens;
            currentMutator->mutatorNode = malloc(sizeof (parsedTokenNode));
            memset(currentMutator->mutatorNode, 0, sizeof(parsedTokenNode));
            currentMutator->location = currentMutator->mutatorNode->id = currentMutateNode->id;
            currentMutator->mutatorNode->token = NULL;
            currentMutator->mutatorNode->size = currentMutateNode->size;
            currentMutator->mutatorNode->itemsNum = currentMutateNode->itemsNum;
            currentMutator->mutatorNode->depth = currentMutateNode->depth;
            currentMutator->mutatorNode->nextNode = currentMutateNode->nextNode;
            currentMutator->mutatorNode->lastNode = currentMutateNode->lastNode;
            currentMutator->mutatorNode->lastLayer = currentMutateNode->lastLayer;
            currentMutator->mutatorNode->layer = currentMutateNode->layer;
            currentMutator->mutatorNode->type = malloc(sizeof(tokenPathType));
            currentMutator->mutatorNode->type->kind = currentMutateNode->type->kind;
            currentMutator->mutatorNode->type->tokenType = currentMutateNode->type->tokenType;
            currentMutator->mutatorNode->type->nestedTokenType = currentMutateNode->type->nestedTokenType;
            currentMutator->mutatorNode->type->nestedTokenPath = currentMutateNode->type->nestedTokenPath;
            currentMutator->mutatorNode->type->multiple = currentMutateNode->type->multiple;
            currentMutator->mutatorNode->nextLayer = NULL;
            currentMutator->distance = -1;
            if (semanticBinding &&
                semanticBinding->kind == SEM_BIND_TYPE_TERMINAL){
                int keywordsNum = semanticCompatibleKeywordCount(
                        semanticBinding->requiredTypeId,
                        currentMutateNode->type->tokenType);
                for (int i = 0; i < keywordsNum; i++){
                    const char *word = semanticCompatibleKeywordAt(
                            semanticBinding->requiredTypeId,
                            currentMutateNode->type->tokenType, i);
                    if (!word || strcmp(word, currentMutateNode->token) == 0)
                        continue;
                    mutatorReceiver(strdup(word), 0, 0, 0);
                }
            }
            else if(currentMutateNode->type->tokenType->effective == 1){
                MutatorSensitivityOperation operation;
                char *newToken = NULL;
                MutatorSensitivityOperationResult result =
                        mutatorSensitivityFindTokenOperation(
                                currentMutateNode,
                                originMutateDistance,
                                &operation,
                                &newToken);
                if(result == MUTATOR_SENSITIVITY_OPERATION_FOUND){
                    currentMutator->distance = originMutateDistance - 1;
                    currentMutator->mutatorNode->token = newToken;
                    currentMutator->mutatorNode->size =
                            (int)strlen(newToken);
                }
                else if(result == MUTATOR_SENSITIVITY_UNAVAILABLE){
                    getTokenNeighborhood(currentMutateNode->token, mutatorReceiver);
                }
            }
            else{
                int keywordsNum = currentMutateNode->type->tokenType->keywordsCount;
                for(int i = 0; i < keywordsNum; i++){
                    if(strcmp(currentMutateNode->type->tokenType->keywords[i], currentMutateNode->token) == 0)
                        continue;
                    int len = strlen(currentMutateNode->type->tokenType->keywords[i]);
                    char *str = calloc(len + 2, sizeof (char));
                    strcpy(str, currentMutateNode->type->tokenType->keywords[i]);
                    mutatorReceiver(str, 0, 0, 0);
                }
            }
            if(currentMutator->distance != -1){
                currentMutator->next = mutatorSet;
                mutatorSet = currentMutator;
            }
            else{
                currentMutator->mutatorNode->lastNode = NULL;
                currentMutator->mutatorNode->nextNode = NULL;
                free(currentMutator->mutatorNode->token);
                free(currentMutator->mutatorNode->type);
                free(currentMutator->mutatorNode);
                free(currentMutator);
            }
            currentMutator = NULL;
        }
    }

    /* Deferred structural candidates are verified and admitted only now,
     * after the tree walk has finished. */
    evaluatePendingLocalMutators(pendingSet, initParsedTokens, guideParsedTokens);
    mutatorSensitivityFree();
    semanticFreeBindings(currentSemanticBindings);
    currentSemanticBindings = NULL;
    destroyQueue(queue);
    statsPhaseEnd(STATS_PHASE_PR_CANDIDATE);
    return mutatorSet;
}
