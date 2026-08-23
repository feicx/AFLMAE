#ifndef AFLMAE_SFD_SELECTOR_H
#define AFLMAE_SFD_SELECTOR_H

/*
 * sfd_selector.h -- structure/feedback descent (SFD) selector.
 *
 * A caller supplies one completely executed, strictly GSD-descending
 * neighbourhood.  The selector derives a fine-grained behaviour delta for
 * every valid candidate, keeps at most gamma best candidates, and samples
 * one uniformly from that elite set.  The online model learns continuation
 * value; it never predicts candidate execution and never suppresses target
 * executions.
 */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "mutator.h"

#define SFD_HORIZON 3

typedef enum {
    SFD_TOKEN_INSERT = 0,
    SFD_TOKEN_DELETE,
    SFD_TOKEN_REPLACE,
    SFD_REPEAT_INSERT,
    SFD_REPEAT_DELETE,
    SFD_COMPOSITE_EXPAND,
    SFD_COMPOSITE_SHRINK,
    SFD_COMPOSITE_REPATH,
    SFD_TOPLEVEL_DELETE,
    SFD_MUTATION_FAMILY_COUNT
} SFDMutationFamily;

typedef enum {
    SFD_EFFECT_REGRESSIVE = 0,
    SFD_EFFECT_NEUTRAL,
    SFD_EFFECT_MICRO,
    SFD_EFFECT_FUSION,
    SFD_EFFECT_COUNT
} SFDEffectClass;

/* level is internal hierarchy information: 0=full, 1=context backoff,
 * 2=family backoff.  All other fields describe the local grammar edit. */
typedef struct {
    int32_t subject_type_id;
    int32_t parent_type_id;
    int32_t from_path_index;
    int32_t to_path_index;
    uint8_t family;
    uint8_t slot_class;
    uint8_t depth_bucket;
    uint8_t pr_phase;
    uint8_t level;
} SFDContextKey;

typedef struct {
    uint32_t guide_edge_gain;
    uint32_t outside_edge_gain;
    uint32_t source_edge_loss;
    uint32_t edge_added;
    uint32_t edge_removed;
    uint32_t hit_toward_guide;
    uint32_t hit_away_guide;
    uint32_t hit_bucket_changed;
    uint32_t equivalence_class_size;
} SFDBehaviorDelta;

typedef struct SFDModel SFDModel;

typedef struct {
    SFDContextKey context;
    uint8_t effect;
    uint8_t age;
} SFDPending;

typedef struct {
    uint64_t trajectory_id;
    uint32_t step;
    uint8_t pending_count;
    SFDPending pending[SFD_HORIZON];
} SFDTrace;

typedef struct {
    const seed *current;
    const seed *guide;
    subSeed *candidates;
    const int *valid_indices;
    int valid_count;
    int current_distance;
    int original_distance;
    int gamma;
} SFDNeighborhood;

typedef struct {
    int selected_index;  /* index in SFDNeighborhood.candidates */
    int elite_count;
    int *elite_indices;  /* caller-owned output buffer */
    int elite_capacity;
} SFDChoice;

typedef struct {
    uint64_t neighborhoods;
    uint64_t candidates;
    uint64_t selected_effect[SFD_EFFECT_COUNT];
    uint64_t delayed_resolved;
    uint64_t delayed_success;
    uint64_t delayed_new_edge;
    uint64_t fallbacks;
    uint64_t select_nanoseconds;
} SFDStats;

SFDModel *sfdModelCreate(size_t initial_capacity);
void sfdModelFree(SFDModel *model);
void sfdModelReset(SFDModel *model);
void sfdModelGetStats(const SFDModel *model, SFDStats *out);
void sfdModelPrintStats(const SFDModel *model, FILE *out);
void sfdModelRecordFallback(SFDModel *model);

void sfdTraceInit(SFDModel *model, SFDTrace *trace);
void sfdTraceFinish(SFDModel *model, SFDTrace *trace, int censored);

/* O(sum(candidate coverage edges) + valid_count * log(gamma)). */
int sfdSelectDescent(SFDModel *model, SFDTrace *trace,
                     const SFDNeighborhood *neighborhood, SFDChoice *choice);

/* Optimized equivalent of the former distance-rank + coverage-rank policy.
 * Used by AFLMAE_SFD=0 and as a safe allocation-failure fallback.
 * Complexity is O(valid_count * log(valid_count)), not O(N^2). */
int sfdSelectLegacyDescent(const SFDNeighborhood *neighborhood,
                           SFDChoice *choice);

const char *sfdMutationFamilyName(SFDMutationFamily family);
const char *sfdEffectClassName(SFDEffectClass effect);

#endif /* AFLMAE_SFD_SELECTOR_H */
