/*
 * parser_util.c — parsed-token tree plumbing shared by every layer.
 *
 * Helpers for identity tests (same grammar type), per-tree counters (node
 * ids, subtree item counts, relative depth/level) and structural edits
 * (node insertion after a reference, wrapping a sibling chain into a new
 * parent). All links follow the two-axis convention used across AFLMAE:
 * nextNode/lastNode chain siblings, nextLayer/lastLayer link parent to
 * first child.
 */
#include<stdlib.h>
#include<string.h>
#include <stdio.h>

#include "scanner.h"
#include "parser.h"

/* Same grammar identity: both kind==1 terminals with the same token type
 * id, or both kind==2 nonterminals of the same token path set. */
bool isParsedTokenSameType(parsedTokenNode *a, parsedTokenNode *b){
    if(a == NULL || b == NULL)
        return 0;
    if(a->type->kind != b->type->kind)
        return 0;
    if(a->type->kind == 1)
        return a->type->tokenType->id == b->type->tokenType->id;
    return a->type->nestedTokenType->id == b->type->nestedTokenType->id;
}

/* Same grammar identity on raw tokenPathType records (see
 * isParsedTokenSameType for the node-level variant). */
bool isTypeEqual(tokenPathType *a, tokenPathType *b){
    if(a == NULL || b == NULL)
        return 0;
    if(a->kind != b->kind)
        return 0;
    if(a->kind == 1)
        return a->tokenType->id == b->tokenType->id;
    return a->nestedTokenType->id == b->nestedTokenType->id;
}

/* Assign sequential per-tree node ids (pre-order) starting at *nextId;
 * ids are instance numbering only, never cross-seed identities. */
void setParsedTokenNodeIds(parsedTokenNode *node, int *nextId){
    if (node == NULL || nextId == NULL)
        return;
    node->id = (*nextId)++;
    if (node->nextLayer != NULL)
        setParsedTokenNodeIds(node->nextLayer, nextId);
    if (node->nextNode != NULL)
        setParsedTokenNodeIds(node->nextNode, nextId);
}

/* Recompute subtree node counts (itemsNum = 1 + children totals);
 * terminals count as 1. Returns the node's own itemsNum. */
int setParsedTokenItemNums(parsedTokenNode *node){
    node->itemsNum = 1;
    if(node->type->kind == 1)
        return 1;
    for(parsedTokenNode *p = node->nextLayer; p != NULL; p = p->nextNode)
        node->itemsNum += setParsedTokenItemNums(p);
    return node->itemsNum;
}

/* Recompute relative byte offsets (depth) and subtree sizes (size) from
 * the sibling/parent links; a node's depth follows its previous sibling's
 * depth+size or its parent's depth. Returns the subtree size. */
int updateRelativeDepth(parsedTokenNode *ref){
    int size = 0;
    ref->depth = 0;
    if(ref->lastNode != NULL)
        ref->depth = ref->lastNode->depth + ref->lastNode->size;
    else if(ref->lastLayer != NULL)
        ref->depth = ref->lastLayer->depth;
    if(ref->nextLayer == NULL)
        return ref->size;
    for(parsedTokenNode *p = ref->nextLayer; p != NULL; p = p->nextNode){
        updateRelativeDepth(p);
        size += p->size;
    }
    ref->size = size;
    return size;
}

/* Recompute nesting levels (layer): 0 at the forest roots, parent+1 below. */
void updateRelativeLevel(parsedTokenNode *ref){
    if(ref->lastLayer == NULL)
        ref->layer = 0;
    else
        ref->layer = ref->lastLayer->layer + 1;
    if(ref->nextLayer != NULL)
        for(parsedTokenNode *p = ref->nextLayer; p != NULL; p = p->nextNode)
            updateRelativeLevel(p);
}

/* Free one node with its whole descendant subtree (children via nextLayer
 * chains). Siblings of `ref` are NOT touched; the caller detaches them. */
void freeParsedTokenNode(parsedTokenNode *ref){
    if(ref == NULL)
        return;
    parsedTokenNode *child = ref->nextLayer;
    while(child != NULL) {
        parsedTokenNode *nextChild = child->nextNode;
        freeParsedTokenNode(child);
        child = nextChild;
    }
    if(ref->type->kind == 1) {
        free(ref->token);
    }
    free(ref->type);
    free(ref);
}

/* Insert an empty nonterminal node of `tokenSet` type behind `ref`
 * (or as a lone root when ref == NULL) and refresh depth bookkeeping. */
parsedTokenNode* addParsedTokenNodeByTokenSet(parsedTokenNode *ref, tokenPathSet *tokenSet){
    parsedTokenNode *node = malloc(sizeof (parsedTokenNode));
    node->type = malloc(sizeof (tokenPathType));
    node->type->kind = 2;
    node->type->nestedTokenType = tokenSet;
    node->type->nestedTokenPath = NULL;
    node->size = 0;
    node->nextLayer = NULL;
    if(ref == NULL){
        node->nextNode = node->lastNode = node->nextLayer = node->lastLayer = NULL;
        node->layer = 0;
        node->depth = 0;
        return node;
    }
    node->depth = ref->depth;
    node->layer = ref->layer;
    node->nextNode = ref->nextNode;
    node->lastLayer = ref->lastLayer;
    node->lastNode = ref;
    if(ref->nextNode != NULL)
        ref->nextNode->lastNode = node;
    ref->nextNode = node;
    updateRelativeDepth(node);
    return node;
}

/* Insert a terminal node carrying a copy of `token`'s text behind `ref`
 * (or as a lone root when ref == NULL); the type comes from the scanner's
 * token-type registry via tokenIdentify. */
parsedTokenNode* addParsedTokenNodeByToken(parsedTokenNode *ref, token *token){
    parsedTokenNode *node = malloc(sizeof (parsedTokenNode));
    if(node == NULL)
        return NULL;
    node->token = calloc(token->size + 1, sizeof (char));
    node->token = strcpy(node->token, token->value);
    node->type = malloc(sizeof (tokenPathType));
    node->type->kind = 1;
    node->type->tokenType = findTokenType(token->tokenIdentify);
    node->type->nestedTokenPath = NULL;
    node->size = token->size;
    node->nextLayer = NULL;
    if(ref == NULL){
        node->nextNode = node->lastNode = node->nextLayer = node->lastLayer = NULL;
        node->layer = 0;
        return node;
    }
    node->layer = ref->layer;
    node->nextNode = ref->nextNode;
    node->lastLayer = ref->lastLayer;
    node->lastNode = ref;
    if(ref->nextNode != NULL)
        ref->nextNode->lastNode = node;
    ref->nextNode = node;
    updateRelativeDepth(node);
    return node;
}

/* Splice an already-built node behind `ref` (takes ownership of the node,
 * keeps it within the same layer) and refresh depth/level bookkeeping. */
void addParsedTokenNodeByNode(parsedTokenNode *ref, parsedTokenNode *tokenNode){
    if(ref == NULL || tokenNode == NULL)
        return;
    tokenNode->nextNode = ref->nextNode;
    tokenNode->lastNode = ref;
    if(ref->nextNode->lastNode != NULL)
        ref->nextNode->lastNode = tokenNode;
    ref->nextNode = tokenNode;
    tokenNode->lastLayer = ref->lastLayer;
    updateRelativeDepth(tokenNode);
    updateRelativeLevel(tokenNode);
}

/* Wrap the sibling chain starting at `ref` into a new nonterminal parent
 * of `tokenPathSetType` (the chain becomes the parent's child list) and
 * return the new parent. Used when a mutation promotes a sibling run to a
 * nested structure. */
parsedTokenNode* combineParsedTokenNodes(parsedTokenNode *ref, tokenPathSet *tokenPathSetType){
    if(ref == NULL || tokenPathSetType == NULL)
        return NULL;
    parsedTokenNode *node = malloc(sizeof (parsedTokenNode));
    node->type = malloc(sizeof (tokenPathType));
    node->type->kind = 2;
    node->type->nestedTokenType = tokenPathSetType;
    node->type->nestedTokenPath = NULL;
    node->nextLayer = ref;
    node->lastNode = ref->lastNode;
    if(node->lastNode != NULL)
        node->lastNode->nextNode = node;
    ref->lastNode = NULL;
    for(parsedTokenNode *p = ref->nextNode; p != NULL; p = p->nextNode){
        p->lastNode = node;
        node->size = p->depth;
    }
    node->lastLayer = node->lastNode = node->nextNode = NULL;
    node->token = NULL;
    updateRelativeLevel(node);
    return node;
}