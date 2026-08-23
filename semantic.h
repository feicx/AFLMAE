#ifndef SRC_SEMANTIC_H
#define SRC_SEMANTIC_H

/*
 * semantic.h -- optional, static local-semantic constraints.
 *
 * The grammar remains authoritative for syntax.  This module resolves a
 * seed-library Semantic.rule against the already loaded parser tables and
 * restricts selected terminal slots and nested token paths.  All objects
 * returned by query functions are package-owned and immutable for the
 * duration of a run.
 */

#include <stddef.h>
#include <stdio.h>

#include "parser.h"
#include "scanner.h"

typedef struct SemanticPathSpec SemanticPathSpec;
typedef struct SemanticSlotConstraint SemanticSlotConstraint;
typedef struct SemanticBindingTable SemanticBindingTable;

typedef enum {
    SEM_SLOT_EXACT_STRING = 1,
    SEM_SLOT_TYPE = 2,
    SEM_SLOT_NESTED_PATH = 3
} SemanticSlotKind;

struct SemanticSlotConstraint {
    int slotIndex;
    SemanticSlotKind kind;
    int semanticTypeId;              /* SEM_SLOT_TYPE */
    char *exactString;                /* SEM_SLOT_EXACT_STRING */
    SemanticPathSpec *nestedPath;     /* SEM_SLOT_NESTED_PATH */
    int semanticMinLength;
};

struct SemanticPathSpec {
    int ruleId;
    int semanticTypeId;              /* -1 is allowed only for nested P */
    int isRoot;

    tokenPathSet *tokenPathSet;
    tokenPath *tokenPath;

    int constraintsNum;
    SemanticSlotConstraint *constraints;

    /* Separate from parser minLength: this is constrained byte length in
     * parsedTokenNode::size units. */
    int semanticMinLength;
    int semanticMinTokenCount;
};

typedef enum {
    SEM_BIND_NONE = 0,
    SEM_BIND_EXACT_STRING,
    SEM_BIND_TYPE_TERMINAL,
    SEM_BIND_ROOT_PATH,
    SEM_BIND_EXACT_PATH,
    SEM_BIND_TYPE_PATH
} SemanticBindKind;

typedef struct {
    SemanticBindKind kind;
    const SemanticPathSpec *pathSpec;
    const SemanticSlotConstraint *slotConstraint;
    tokenPathType *grammarSlot;
    int requiredTypeId;
    int outerBoundaryId;
    int protectedBoundaryCount;
    int isBoundary;
} SemanticNodeBinding;

struct SemanticBindingTable {
    SemanticNodeBinding *byNodeId;
    int capacity;
};

/* Package lifecycle.  Missing files are not errors; malformed present files
 * are.  The semantic/ directory is resolved below seedDir. */
int  semanticLoadForSeedDir(const char *seedDir);
void semanticFree(void);
int  semanticRulesEnabled(void);
int  semanticWrapperEnabled(void);

/* Execution-only outer template. */
int semanticWritePrefix(FILE *out);
int semanticWriteSuffix(FILE *out);

/* Parsed-tree binding and validation. */
SemanticBindingTable *semanticBuildBindings(parsedTokenNode *tree,
                                            int *valid,
                                            char *error,
                                            size_t errorSize);
int semanticValidateTree(parsedTokenNode *tree,
                         char *error,
                         size_t errorSize);
void semanticFreeBindings(SemanticBindingTable *table);
const SemanticNodeBinding *semanticBindingFor(
        const SemanticBindingTable *table,
        const parsedTokenNode *node);
int semanticProtectedBoundaryCount(const SemanticBindingTable *table,
                                   const parsedTokenNode *node);

/* Rule and domain queries used by Mutator. */
const SemanticPathSpec *semanticFindRootRule(tokenPathSet *set,
                                             int tokenPathIndex);
const SemanticSlotConstraint *semanticFindSlotConstraint(
        const SemanticPathSpec *path,
        int slotIndex);
const SemanticPathSpec *semanticMinPathForType(int semanticTypeId,
                                               tokenPathSet *set);
int semanticEffectiveMinPath(tokenPathSet *set,
                             const SemanticPathSpec **semanticPath);

int semanticCompatibleKeywordCount(int semanticTypeId,
                                   tokenTypeNode *tokenType);
const char *semanticCompatibleKeywordAt(int semanticTypeId,
                                        tokenTypeNode *tokenType,
                                        int compatibleIndex);
const char *semanticMinKeyword(int semanticTypeId,
                               tokenTypeNode *tokenType);

int semanticPathCandidateCount(const SemanticNodeBinding *binding,
                               tokenPathSet *requiredSet);
const SemanticPathSpec *semanticPathCandidateAt(
        const SemanticNodeBinding *binding,
        tokenPathSet *requiredSet,
        int candidateIndex);
int semanticConstraintAllowsPath(const SemanticSlotConstraint *constraint,
                                 const SemanticPathSpec *path);
int semanticNodeSatisfiesConstraint(
        parsedTokenNode *node,
        tokenPathType *grammarSlot,
        const SemanticSlotConstraint *constraint);
int semanticPathMatchesNode(const SemanticPathSpec *path,
                            parsedTokenNode *node);

/* Semantic-aware Generator entry.  The returned token array and every value
 * are caller-owned, matching generateWithRandomWalk(). */
token *semanticGenerateTokenStream(int *outCount,
                                   int minTokens,
                                   int maxTokens);

#endif /* SRC_SEMANTIC_H */
