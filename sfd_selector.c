/*
 * sfd_selector.c -- execution-after-observation descent selection.
 *
 * The hot path is deliberately linear in the amount of coverage data plus
 * O(N log gamma) elite maintenance.  No pairwise candidate comparison and
 * no per-candidate tree walk is performed.
 */

#include "sfd_selector.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "parser.h"
#include "scanner.h"

#define SFD_MIN_HISTORY 4u
#define SFD_MIN_CAPACITY 64u

typedef struct {
    SFDContextKey key;
    uint64_t executed;
    uint64_t effect_count[SFD_EFFECT_COUNT];
    uint64_t selected[SFD_EFFECT_COUNT];
    uint64_t resolved[SFD_EFFECT_COUNT];
    uint64_t activated_within_h[SFD_EFFECT_COUNT];
    uint64_t new_edge_within_h[SFD_EFFECT_COUNT];
    uint8_t used;
} SFDEntry;

struct SFDModel {
    SFDEntry *table;
    size_t capacity;
    size_t count;
    uint64_t next_trajectory_id;
    SFDStats stats;
    FILE *step_log;
};

typedef struct {
    int candidate_index;
    SFDContextKey context;
    SFDBehaviorDelta behavior;
    SFDEffectClass effect;
    uint64_t behavior_hash_a;
    uint64_t behavior_hash_b;
    uint32_t behavior_edge_count;
    uint64_t history_success;
    uint64_t history_resolved;
    uint64_t reliability_active;
    uint64_t reliability_executed;
} SFDObservation;

typedef struct {
    uint64_t a;
    uint64_t b;
    uint32_t edge_count;
    uint32_t count;
    uint8_t used;
} SFDBehaviorClass;

typedef struct {
    int observation_index;
    uint64_t tie_break;
} SFDHeapItem;

typedef struct {
    int candidate_index;
    int original_pos;
    int distance;
    CoveragePotential potential;
    int distance_rank;
    int coverage_rank;
    int rank_sum;
} SFDLegacyRank;

static uint64_t sfdMix64(uint64_t x){
    x ^= x >> 30;
    x *= UINT64_C(0xbf58476d1ce4e5b9);
    x ^= x >> 27;
    x *= UINT64_C(0x94d049bb133111eb);
    return x ^ (x >> 31);
}

static uint64_t sfdRandom64(void){
    uint64_t a = (uint64_t)(unsigned int)rand();
    uint64_t b = (uint64_t)(unsigned int)rand();
    uint64_t c = (uint64_t)(unsigned int)rand();
    return (a << 42) ^ (b << 21) ^ c;
}

static size_t sfdNextPowerOfTwo(size_t value){
    size_t out = SFD_MIN_CAPACITY;
    while (out < value && out <= (SIZE_MAX >> 1))
        out <<= 1;
    return out;
}

static uint64_t sfdContextHash(const SFDContextKey *key){
    uint64_t h = UINT64_C(0x6a09e667f3bcc909);
#define SFD_HASH_FIELD(v) h = sfdMix64(h ^ (uint64_t)(uint32_t)(v))
    SFD_HASH_FIELD(key->subject_type_id);
    SFD_HASH_FIELD(key->parent_type_id);
    SFD_HASH_FIELD(key->from_path_index);
    SFD_HASH_FIELD(key->to_path_index);
    SFD_HASH_FIELD(key->family);
    SFD_HASH_FIELD(key->slot_class);
    SFD_HASH_FIELD(key->depth_bucket);
    SFD_HASH_FIELD(key->pr_phase);
    SFD_HASH_FIELD(key->level);
#undef SFD_HASH_FIELD
    return h;
}

static int sfdContextEqual(const SFDContextKey *a, const SFDContextKey *b){
    return a->subject_type_id == b->subject_type_id &&
           a->parent_type_id == b->parent_type_id &&
           a->from_path_index == b->from_path_index &&
           a->to_path_index == b->to_path_index &&
           a->family == b->family &&
           a->slot_class == b->slot_class &&
           a->depth_bucket == b->depth_bucket &&
           a->pr_phase == b->pr_phase &&
           a->level == b->level;
}

static int sfdModelRehash(SFDModel *model, size_t requested){
    size_t new_capacity = sfdNextPowerOfTwo(requested);
    SFDEntry *new_table = (SFDEntry*)calloc(new_capacity, sizeof(SFDEntry));
    if (!new_table)
        return 0;

    for (size_t i = 0; i < model->capacity; i++){
        SFDEntry *old = &model->table[i];
        if (!old->used)
            continue;
        size_t pos = (size_t)sfdContextHash(&old->key) & (new_capacity - 1);
        while (new_table[pos].used)
            pos = (pos + 1) & (new_capacity - 1);
        new_table[pos] = *old;
    }
    free(model->table);
    model->table = new_table;
    model->capacity = new_capacity;
    return 1;
}

static SFDEntry *sfdEntryGet(SFDModel *model, const SFDContextKey *key,
                             int create){
    if (!model || !key)
        return NULL;
    if (create && (model->count + 1) * 10 >= model->capacity * 7){
        if (!sfdModelRehash(model, model->capacity << 1))
            return NULL;
    }

    size_t pos = (size_t)sfdContextHash(key) & (model->capacity - 1);
    for (size_t probes = 0; probes < model->capacity; probes++){
        SFDEntry *entry = &model->table[pos];
        if (!entry->used){
            if (!create)
                return NULL;
            memset(entry, 0, sizeof(*entry));
            entry->used = 1;
            entry->key = *key;
            model->count++;
            return entry;
        }
        if (sfdContextEqual(&entry->key, key))
            return entry;
        pos = (pos + 1) & (model->capacity - 1);
    }
    return NULL;
}

static SFDContextKey sfdBackoffKey(const SFDContextKey *full, uint8_t level){
    SFDContextKey key = *full;
    key.level = level;
    if (level >= 1){
        key.parent_type_id = 0;
        key.slot_class = 0;
        key.depth_bucket = 0;
        key.pr_phase = 0;
    }
    if (level >= 2){
        key.subject_type_id = 0;
        key.from_path_index = 0;
        key.to_path_index = 0;
    }
    return key;
}

static void sfdForEachLevel(SFDModel *model, const SFDContextKey *context,
                            void (*callback)(SFDEntry*, void*), void *arg){
    for (uint8_t level = 0; level < 3; level++){
        SFDContextKey key = sfdBackoffKey(context, level);
        SFDEntry *entry = sfdEntryGet(model, &key, 1);
        if (entry)
            callback(entry, arg);
    }
}

typedef struct { SFDEffectClass effect; } SFDExecutedUpdate;
static void sfdUpdateExecutedOne(SFDEntry *entry, void *opaque){
    SFDExecutedUpdate *update = (SFDExecutedUpdate*)opaque;
    entry->executed++;
    entry->effect_count[update->effect]++;
}

typedef struct {
    SFDEffectClass effect;
    int resolved;
    int success;
    int new_edge;
} SFDSelectedUpdate;

static void sfdUpdateSelectedOne(SFDEntry *entry, void *opaque){
    SFDSelectedUpdate *update = (SFDSelectedUpdate*)opaque;
    entry->selected[update->effect]++;
    if (update->resolved){
        entry->resolved[update->effect]++;
        if (update->success)
            entry->activated_within_h[update->effect]++;
        if (update->new_edge)
            entry->new_edge_within_h[update->effect]++;
    }
}

static void sfdUpdateResolutionOne(SFDEntry *entry, void *opaque){
    SFDSelectedUpdate *update = (SFDSelectedUpdate*)opaque;
    entry->resolved[update->effect]++;
    if (update->success)
        entry->activated_within_h[update->effect]++;
    if (update->new_edge)
        entry->new_edge_within_h[update->effect]++;
}

SFDModel *sfdModelCreate(size_t initial_capacity){
    SFDModel *model = (SFDModel*)calloc(1, sizeof(SFDModel));
    if (!model)
        return NULL;
    model->capacity = sfdNextPowerOfTwo(initial_capacity);
    model->table = (SFDEntry*)calloc(model->capacity, sizeof(SFDEntry));
    if (!model->table){
        free(model);
        return NULL;
    }
    model->next_trajectory_id = 1;

    const char *log_path = getenv("AFLMAE_SFD_LOG");
    if (log_path && *log_path){
        model->step_log = fopen(log_path, "a+");
        if (model->step_log){
            setvbuf(model->step_log, NULL, _IOFBF, 64 * 1024);
            if (fseek(model->step_log, 0, SEEK_END) == 0 &&
                ftell(model->step_log) == 0){
                fputs("trajectory_id,step,candidate_count,elite_count,selected_index,"
                      "mutation_family,effect_class,guide_edge_gain,outside_edge_gain,"
                      "source_edge_loss,hit_toward,hit_away,hit_changed,"
                      "equivalence_class_size,history_success,history_resolved,"
                      "history_probability\n", model->step_log);
            }
        }
    }
    return model;
}

void sfdModelFree(SFDModel *model){
    if (!model)
        return;
    if (model->step_log)
        fclose(model->step_log);
    free(model->table);
    free(model);
}

void sfdModelReset(SFDModel *model){
    if (!model)
        return;
    memset(model->table, 0, model->capacity * sizeof(SFDEntry));
    model->count = 0;
    model->next_trajectory_id = 1;
    memset(&model->stats, 0, sizeof(model->stats));
}

void sfdModelGetStats(const SFDModel *model, SFDStats *out){
    if (!out)
        return;
    if (!model){
        memset(out, 0, sizeof(*out));
        return;
    }
    *out = model->stats;
}

void sfdModelPrintStats(const SFDModel *model, FILE *out){
    if (!out)
        out = stdout;
    SFDStats stats;
    sfdModelGetStats(model, &stats);
    fprintf(out,
            "SFD neighborhoods=%" PRIu64 " candidates=%" PRIu64
            " selected(fusion=%" PRIu64 ",micro=%" PRIu64
            ",neutral=%" PRIu64 ",regressive=%" PRIu64 ")"
            " delayed=%" PRIu64 "/%" PRIu64
            " fallbacks=%" PRIu64 " select_seconds=%.6f\n",
            stats.neighborhoods, stats.candidates,
            stats.selected_effect[SFD_EFFECT_FUSION],
            stats.selected_effect[SFD_EFFECT_MICRO],
            stats.selected_effect[SFD_EFFECT_NEUTRAL],
            stats.selected_effect[SFD_EFFECT_REGRESSIVE],
            stats.delayed_success, stats.delayed_resolved, stats.fallbacks,
            (double)stats.select_nanoseconds / 1000000000.0);
}

void sfdModelRecordFallback(SFDModel *model){
    if (model)
        model->stats.fallbacks++;
}

void sfdTraceInit(SFDModel *model, SFDTrace *trace){
    if (!trace)
        return;
    memset(trace, 0, sizeof(*trace));
    if (model)
        trace->trajectory_id = model->next_trajectory_id++;
}

static void sfdResolvePending(SFDModel *model, SFDTrace *trace,
                              int neighborhood_active, int new_edge){
    if (!model || !trace)
        return;
    uint8_t keep = 0;
    for (uint8_t i = 0; i < trace->pending_count; i++){
        SFDPending pending = trace->pending[i];
        pending.age++;
        int resolved = neighborhood_active || pending.age >= SFD_HORIZON;
        if (resolved){
            SFDSelectedUpdate update = {
                .effect = (SFDEffectClass)pending.effect,
                .resolved = 1,
                .success = neighborhood_active,
                .new_edge = neighborhood_active && new_edge
            };
            sfdForEachLevel(model, &pending.context,
                            sfdUpdateResolutionOne, &update);
            model->stats.delayed_resolved++;
            if (neighborhood_active)
                model->stats.delayed_success++;
            if (neighborhood_active && new_edge)
                model->stats.delayed_new_edge++;
        } else {
            trace->pending[keep++] = pending;
        }
    }
    trace->pending_count = keep;
}

void sfdTraceFinish(SFDModel *model, SFDTrace *trace, int censored){
    if (!trace)
        return;
    if (!censored && model){
        for (uint8_t i = 0; i < trace->pending_count; i++){
            SFDPending *pending = &trace->pending[i];
            SFDSelectedUpdate update = {
                .effect = (SFDEffectClass)pending->effect,
                .resolved = 1,
                .success = 0,
                .new_edge = 0
            };
            sfdForEachLevel(model, &pending->context,
                            sfdUpdateResolutionOne, &update);
            model->stats.delayed_resolved++;
        }
    }
    trace->pending_count = 0;
}

static uint8_t sfdHitBucket(uint32_t hit){
    if (hit == 0) return 0;
    if (hit == 1) return 1;
    if (hit == 2) return 2;
    if (hit == 3) return 3;
    if (hit <= 7) return 4;
    if (hit <= 15) return 5;
    if (hit <= 31) return 6;
    if (hit <= 127) return 7;
    return 8;
}

static uint32_t sfdU32(size_t value){
    return value > UINT32_MAX ? UINT32_MAX : (uint32_t)value;
}

static void sfdTreeMaxId(parsedTokenNode *node, int *max_id){
    for (parsedTokenNode *p = node; p; p = p->nextNode){
        if (p->id > *max_id)
            *max_id = p->id;
        if (p->nextLayer)
            sfdTreeMaxId(p->nextLayer, max_id);
    }
}

static void sfdTreeIndex(parsedTokenNode *node, parsedTokenNode **index,
                         size_t index_size){
    for (parsedTokenNode *p = node; p; p = p->nextNode){
        if (p->id >= 0 && (size_t)p->id < index_size)
            index[p->id] = p;
        if (p->nextLayer)
            sfdTreeIndex(p->nextLayer, index, index_size);
    }
}

static int32_t sfdNodeTypeId(const parsedTokenNode *node){
    if (!node || !node->type)
        return 0;
    if (node->type->kind == 1 && node->type->tokenType)
        return node->type->tokenType->id + 1;
    if (node->type->kind == 2 && node->type->nestedTokenType)
        return -(node->type->nestedTokenType->id + 1);
    return 0;
}

static int sfdHasDirectSelfChild(const parsedTokenNode *node){
    if (!node || !node->type || node->type->kind != 2 ||
        !node->type->nestedTokenType)
        return 0;
    int id = node->type->nestedTokenType->id;
    for (parsedTokenNode *p = node->nextLayer; p; p = p->nextNode){
        if (p->type && p->type->kind == 2 && p->type->nestedTokenType &&
            p->type->nestedTokenType->id == id)
            return 1;
    }
    return 0;
}

static uint8_t sfdSlotClass(const parsedTokenNode *node){
    if (!node)
        return 0;
    int first = node->lastNode == NULL;
    int last = node->nextNode == NULL;
    if (first && last) return 0;
    if (first) return 1;
    if (last) return 3;
    return 2;
}

static uint8_t sfdDepthBucket(int depth){
    if (depth <= 0) return 0;
    if (depth == 1) return 1;
    if (depth <= 3) return 2;
    if (depth <= 7) return 3;
    return 4;
}

static uint8_t sfdPrPhase(int current_distance, int original_distance){
    if (original_distance <= 0)
        return 0;
    int64_t current = current_distance;
    int64_t original = original_distance;
    if (current * 3 > original * 2) return 0;
    if (current * 3 > original) return 1;
    return 2;
}

static SFDMutationFamily sfdMutationFamily(const parsedTokenNode *target,
                                            const mutator *mutation){
    if (!target || !mutation)
        return SFD_COMPOSITE_REPATH;
    if (mutation->mutateMethod == 1 || mutation->mutateMethod == 2)
        return SFD_REPEAT_INSERT;
    if (mutation->mutateMethod == 3){
        int32_t type_id = sfdNodeTypeId(target);
        int adjacent_repeat = target->type && target->type->multiple &&
            ((target->lastNode && sfdNodeTypeId(target->lastNode) == type_id) ||
             (target->nextNode && sfdNodeTypeId(target->nextNode) == type_id));
        return adjacent_repeat ? SFD_REPEAT_DELETE : SFD_TOPLEVEL_DELETE;
    }

    if (target->type && target->type->kind == 1){
        if (!mutation->mutatorNode || !target->token ||
            !mutation->mutatorNode->token)
            return SFD_TOKEN_REPLACE;
        if (!target->type->tokenType || target->type->tokenType->effective != 1)
            return SFD_TOKEN_REPLACE;
        size_t old_len = strlen(target->token);
        size_t new_len = strlen(mutation->mutatorNode->token);
        if (new_len > old_len) return SFD_TOKEN_INSERT;
        if (new_len < old_len) return SFD_TOKEN_DELETE;
        return SFD_TOKEN_REPLACE;
    }

    const parsedTokenNode *replacement = mutation->mutatorNode;
    if (replacement && replacement->itemsNum > target->itemsNum &&
        sfdHasDirectSelfChild(replacement))
        return SFD_COMPOSITE_EXPAND;
    if (replacement && replacement->itemsNum < target->itemsNum &&
        sfdHasDirectSelfChild(target))
        return SFD_COMPOSITE_SHRINK;
    return SFD_COMPOSITE_REPATH;
}

static SFDContextKey sfdBuildContext(const SFDNeighborhood *neighborhood,
                                     const mutator *mutation,
                                     parsedTokenNode *target){
    SFDContextKey key;
    memset(&key, 0, sizeof(key));
    key.subject_type_id = sfdNodeTypeId(target);
    key.parent_type_id = sfdNodeTypeId(target ? target->lastLayer : NULL);
    key.from_path_index = -1;
    key.to_path_index = -1;
    if (target && target->type && target->type->kind == 2 &&
        target->type->nestedTokenPath)
        key.from_path_index = target->type->nestedTokenPath->tokenPathIndex;
    if (mutation && mutation->mutatorNode && mutation->mutatorNode->type &&
        mutation->mutatorNode->type->kind == 2 &&
        mutation->mutatorNode->type->nestedTokenPath)
        key.to_path_index =
            mutation->mutatorNode->type->nestedTokenPath->tokenPathIndex;
    key.family = (uint8_t)sfdMutationFamily(target, mutation);
    key.slot_class = sfdSlotClass(target);
    key.depth_bucket = sfdDepthBucket(target ? target->depth : 0);
    key.pr_phase = sfdPrPhase(neighborhood->current_distance,
                              neighborhood->original_distance);
    key.level = 0;
    return key;
}

static SFDEffectClass sfdClassifyEffect(const SFDBehaviorDelta *delta){
    if (delta->guide_edge_gain || delta->outside_edge_gain)
        return SFD_EFFECT_FUSION;
    if (delta->hit_toward_guide ||
        delta->hit_bucket_changed > delta->hit_away_guide)
        return SFD_EFFECT_MICRO;
    if (delta->source_edge_loss || delta->edge_removed ||
        delta->hit_away_guide)
        return SFD_EFFECT_REGRESSIVE;
    if (delta->hit_bucket_changed)
        return SFD_EFFECT_MICRO;
    return SFD_EFFECT_NEUTRAL;
}

static void sfdAnalyzeBehavior(const MapCoverage *current,
                               const MapCoverage *guide,
                               const MapCoverage *candidate,
                               size_t source_only_total,
                               SFDObservation *observation){
    size_t retained_current = 0;
    size_t retained_source_only = 0;
    uint64_t hash_a = UINT64_C(0x243f6a8885a308d3);
    uint64_t hash_b = UINT64_C(0x13198a2e03707344);

    if (candidate){
        for (size_t i = 0; i < candidate->table_size; i++){
            for (EdgeInfo *edge = candidate->table[i]; edge; edge = edge->next){
                uint32_t source_hit = current
                    ? map_coverage_get_hit_count((MapCoverage*)current, edge->edge_id) : 0;
                uint32_t guide_hit = guide
                    ? map_coverage_get_hit_count((MapCoverage*)guide, edge->edge_id) : 0;
                uint8_t candidate_bucket = sfdHitBucket(edge->hit_count);
                uint64_t pair = ((uint64_t)edge->edge_id << 8) | candidate_bucket;
                hash_a ^= sfdMix64(pair ^ UINT64_C(0x9e3779b97f4a7c15));
                hash_b += sfdMix64(pair ^ UINT64_C(0xd1b54a32d192ed03));

                if (source_hit){
                    retained_current++;
                    if (!guide_hit)
                        retained_source_only++;
                    if (sfdHitBucket(source_hit) != candidate_bucket)
                        observation->behavior.hit_bucket_changed++;
                } else {
                    observation->behavior.edge_added++;
                    if (guide_hit)
                        observation->behavior.guide_edge_gain++;
                    else
                        observation->behavior.outside_edge_gain++;
                }

                if (source_hit && guide_hit){
                    int source_gap = (int)sfdHitBucket(source_hit) -
                                     (int)sfdHitBucket(guide_hit);
                    int candidate_gap = (int)candidate_bucket -
                                        (int)sfdHitBucket(guide_hit);
                    if (source_gap < 0) source_gap = -source_gap;
                    if (candidate_gap < 0) candidate_gap = -candidate_gap;
                    if (candidate_gap < source_gap)
                        observation->behavior.hit_toward_guide++;
                    else if (candidate_gap > source_gap)
                        observation->behavior.hit_away_guide++;
                }
            }
        }
    }

    size_t current_edges = current ? current->edge_count : 0;
    observation->behavior.edge_removed = sfdU32(
        current_edges > retained_current ? current_edges - retained_current : 0);
    observation->behavior.source_edge_loss = sfdU32(
        source_only_total > retained_source_only
            ? source_only_total - retained_source_only : 0);
    observation->behavior_hash_a = sfdMix64(hash_a ^
        (candidate ? candidate->edge_count : 0));
    observation->behavior_hash_b = sfdMix64(hash_b ^
        ((uint64_t)(candidate ? candidate->edge_count : 0) << 32));
    observation->behavior_edge_count = sfdU32(
        candidate ? candidate->edge_count : 0);
    observation->effect = sfdClassifyEffect(&observation->behavior);
}

static SFDEntry *sfdHistoryEntry(SFDModel *model,
                                 const SFDContextKey *context,
                                 SFDEffectClass effect, int reliability){
    SFDEntry *fallback = NULL;
    for (uint8_t level = 0; level < 3; level++){
        SFDContextKey key = sfdBackoffKey(context, level);
        SFDEntry *entry = sfdEntryGet(model, &key, 0);
        if (!entry)
            continue;
        fallback = entry;
        uint64_t evidence = reliability
            ? entry->executed : entry->resolved[effect];
        if (evidence >= SFD_MIN_HISTORY)
            return entry;
    }
    return fallback;
}

static int sfdRatioCompare(uint64_t a_num, uint64_t a_den,
                           uint64_t b_num, uint64_t b_den){
#if defined(__SIZEOF_INT128__)
    __uint128_t left = (__uint128_t)a_num * b_den;
    __uint128_t right = (__uint128_t)b_num * a_den;
    return left > right ? 1 : (left < right ? -1 : 0);
#else
    long double left = (long double)a_num / (long double)a_den;
    long double right = (long double)b_num / (long double)b_den;
    return left > right ? 1 : (left < right ? -1 : 0);
#endif
}

static int sfdObservationCompare(const SFDObservation *a,
                                 const SFDObservation *b){
    int cmp = sfdRatioCompare(a->history_success + 1,
                              a->history_resolved + 2,
                              b->history_success + 1,
                              b->history_resolved + 2);
    if (cmp) return cmp;
    if (a->effect != b->effect) return a->effect > b->effect ? 1 : -1;
    if (a->behavior.guide_edge_gain != b->behavior.guide_edge_gain)
        return a->behavior.guide_edge_gain > b->behavior.guide_edge_gain ? 1 : -1;
    if (a->behavior.outside_edge_gain != b->behavior.outside_edge_gain)
        return a->behavior.outside_edge_gain > b->behavior.outside_edge_gain ? 1 : -1;

    int64_t a_hit = (int64_t)a->behavior.hit_toward_guide -
                    (int64_t)a->behavior.hit_away_guide;
    int64_t b_hit = (int64_t)b->behavior.hit_toward_guide -
                    (int64_t)b->behavior.hit_away_guide;
    if (a_hit != b_hit) return a_hit > b_hit ? 1 : -1;
    if (a->behavior.hit_toward_guide != b->behavior.hit_toward_guide)
        return a->behavior.hit_toward_guide > b->behavior.hit_toward_guide ? 1 : -1;
    if (a->behavior.source_edge_loss != b->behavior.source_edge_loss)
        return a->behavior.source_edge_loss < b->behavior.source_edge_loss ? 1 : -1;
    if (a->behavior.edge_removed != b->behavior.edge_removed)
        return a->behavior.edge_removed < b->behavior.edge_removed ? 1 : -1;

    cmp = sfdRatioCompare(a->reliability_active + 1,
                          a->reliability_executed + 2,
                          b->reliability_active + 1,
                          b->reliability_executed + 2);
    if (cmp) return cmp;
    if (a->behavior.equivalence_class_size !=
        b->behavior.equivalence_class_size)
        return a->behavior.equivalence_class_size <
               b->behavior.equivalence_class_size ? 1 : -1;
    if (a->reliability_executed != b->reliability_executed)
        return a->reliability_executed < b->reliability_executed ? 1 : -1;
    return 0;
}

static int sfdHeapItemCompare(const SFDHeapItem *a, const SFDHeapItem *b,
                              const SFDObservation *observations){
    int cmp = sfdObservationCompare(&observations[a->observation_index],
                                    &observations[b->observation_index]);
    if (cmp) return cmp;
    if (a->tie_break == b->tie_break) return 0;
    return a->tie_break > b->tie_break ? 1 : -1;
}

static void sfdHeapSiftUp(SFDHeapItem *heap, int pos,
                          const SFDObservation *observations){
    while (pos > 0){
        int parent = (pos - 1) / 2;
        if (sfdHeapItemCompare(&heap[pos], &heap[parent], observations) >= 0)
            break;
        SFDHeapItem tmp = heap[pos];
        heap[pos] = heap[parent];
        heap[parent] = tmp;
        pos = parent;
    }
}

static void sfdHeapSiftDown(SFDHeapItem *heap, int count, int pos,
                            const SFDObservation *observations){
    for (;;){
        int left = pos * 2 + 1;
        if (left >= count)
            return;
        int right = left + 1;
        int worst = left;
        if (right < count &&
            sfdHeapItemCompare(&heap[right], &heap[left], observations) < 0)
            worst = right;
        if (sfdHeapItemCompare(&heap[worst], &heap[pos], observations) >= 0)
            return;
        SFDHeapItem tmp = heap[pos];
        heap[pos] = heap[worst];
        heap[worst] = tmp;
        pos = worst;
    }
}

static int sfdBuildBehaviorClasses(SFDObservation *observations, int count){
    size_t capacity = sfdNextPowerOfTwo((size_t)count * 2 + 1);
    SFDBehaviorClass *classes =
        (SFDBehaviorClass*)calloc(capacity, sizeof(SFDBehaviorClass));
    if (!classes)
        return 0;

    for (int i = 0; i < count; i++){
        SFDObservation *observation = &observations[i];
        uint32_t edge_count = observation->behavior_edge_count;
        size_t pos = (size_t)sfdMix64(observation->behavior_hash_a ^
                                     observation->behavior_hash_b) &
                     (capacity - 1);
        while (classes[pos].used &&
               (classes[pos].a != observation->behavior_hash_a ||
                classes[pos].b != observation->behavior_hash_b ||
                classes[pos].edge_count != edge_count))
            pos = (pos + 1) & (capacity - 1);
        if (!classes[pos].used){
            classes[pos].used = 1;
            classes[pos].a = observation->behavior_hash_a;
            classes[pos].b = observation->behavior_hash_b;
            classes[pos].edge_count = edge_count;
        }
        classes[pos].count++;
    }

    for (int i = 0; i < count; i++){
        SFDObservation *observation = &observations[i];
        uint32_t edge_count = observation->behavior_edge_count;
        size_t pos = (size_t)sfdMix64(observation->behavior_hash_a ^
                                     observation->behavior_hash_b) &
                     (capacity - 1);
        while (classes[pos].used){
            if (classes[pos].a == observation->behavior_hash_a &&
                classes[pos].b == observation->behavior_hash_b &&
                classes[pos].edge_count == edge_count){
                observation->behavior.equivalence_class_size = classes[pos].count;
                break;
            }
            pos = (pos + 1) & (capacity - 1);
        }
    }
    free(classes);
    return 1;
}

static uint64_t sfdElapsedNanoseconds(const struct timespec *begin,
                                      const struct timespec *end){
    int64_t sec = (int64_t)end->tv_sec - (int64_t)begin->tv_sec;
    int64_t nsec = (int64_t)end->tv_nsec - (int64_t)begin->tv_nsec;
    int64_t total = sec * INT64_C(1000000000) + nsec;
    return total < 0 ? 0 : (uint64_t)total;
}

int sfdSelectDescent(SFDModel *model, SFDTrace *trace,
                     const SFDNeighborhood *neighborhood, SFDChoice *choice){
    struct timespec begin, end;
    clock_gettime(CLOCK_MONOTONIC, &begin);
    if (!model || !neighborhood || !choice || !choice->elite_indices ||
        neighborhood->valid_count <= 0 || neighborhood->gamma <= 0 ||
        choice->elite_capacity <= 0 || !neighborhood->current ||
        !neighborhood->candidates || !neighborhood->valid_indices)
        return 0;

    int count = neighborhood->valid_count;
    int elite_limit = neighborhood->gamma < count
        ? neighborhood->gamma : count;
    if (elite_limit > choice->elite_capacity)
        elite_limit = choice->elite_capacity;
    if (elite_limit <= 0)
        return 0;

    SFDObservation *observations =
        (SFDObservation*)calloc((size_t)count, sizeof(SFDObservation));
    SFDHeapItem *heap =
        (SFDHeapItem*)malloc((size_t)elite_limit * sizeof(SFDHeapItem));
    if (!observations || !heap){
        free(observations);
        free(heap);
        return 0;
    }

    int max_id = 0;
    sfdTreeMaxId(neighborhood->current->tokens, &max_id);
    size_t node_index_size = (size_t)(max_id < 0 ? 0 : max_id) + 1;
    parsedTokenNode **node_index = (parsedTokenNode**)calloc(
        node_index_size ? node_index_size : 1, sizeof(parsedTokenNode*));
    if (!node_index){
        free(observations);
        free(heap);
        return 0;
    }
    sfdTreeIndex(neighborhood->current->tokens, node_index, node_index_size);

    const MapCoverage *source = neighborhood->current->coverage;
    const MapCoverage *guide = neighborhood->guide
        ? neighborhood->guide->coverage : NULL;
    size_t source_only_total = 0;
    if (source){
        for (size_t i = 0; i < source->table_size; i++){
            for (EdgeInfo *edge = source->table[i]; edge; edge = edge->next){
                if (!guide || !map_coverage_has_edge((MapCoverage*)guide,
                                                      edge->edge_id))
                    source_only_total++;
            }
        }
    }

    int neighborhood_active = 0;
    int neighborhood_new_edge = 0;
    for (int i = 0; i < count; i++){
        int candidate_index = neighborhood->valid_indices[i];
        subSeed *candidate = &neighborhood->candidates[candidate_index];
        SFDObservation *observation = &observations[i];
        observation->candidate_index = candidate_index;
        parsedTokenNode *target = NULL;
        if (candidate->mutator && candidate->mutator->location >= 0 &&
            (size_t)candidate->mutator->location < node_index_size)
            target = node_index[candidate->mutator->location];
        observation->context = sfdBuildContext(neighborhood,
                                               candidate->mutator, target);
        sfdAnalyzeBehavior(source, guide, candidate->coverage,
                           source_only_total, observation);
        if (observation->effect == SFD_EFFECT_FUSION ||
            observation->effect == SFD_EFFECT_MICRO)
            neighborhood_active = 1;
        if (candidate->potential.new_edges > 0)
            neighborhood_new_edge = 1;
    }
    free(node_index);

    if (!sfdBuildBehaviorClasses(observations, count)){
        for (int i = 0; i < count; i++)
            observations[i].behavior.equivalence_class_size = 1;
    }

    /* Resolve old neutral/enabling steps before reading history for this
     * selection, then add this complete batch to the executed evidence. */
    sfdResolvePending(model, trace, neighborhood_active,
                      neighborhood_new_edge);
    for (int i = 0; i < count; i++){
        SFDExecutedUpdate update = { .effect = observations[i].effect };
        sfdForEachLevel(model, &observations[i].context,
                        sfdUpdateExecutedOne, &update);
    }

    for (int i = 0; i < count; i++){
        SFDObservation *observation = &observations[i];
        SFDEntry *history = sfdHistoryEntry(model, &observation->context,
                                            observation->effect, 0);
        SFDEntry *reliability = sfdHistoryEntry(model, &observation->context,
                                                observation->effect, 1);
        if (history){
            observation->history_success =
                history->activated_within_h[observation->effect];
            observation->history_resolved =
                history->resolved[observation->effect];
        }
        if (reliability){
            observation->reliability_active =
                reliability->effect_count[SFD_EFFECT_FUSION] +
                reliability->effect_count[SFD_EFFECT_MICRO];
            observation->reliability_executed = reliability->executed;
        }
    }

    int heap_count = 0;
    for (int i = 0; i < count; i++){
        SFDHeapItem item = {
            .observation_index = i,
            .tie_break = sfdRandom64()
        };
        if (heap_count < elite_limit){
            heap[heap_count] = item;
            sfdHeapSiftUp(heap, heap_count, observations);
            heap_count++;
        } else if (sfdHeapItemCompare(&item, &heap[0], observations) > 0){
            heap[0] = item;
            sfdHeapSiftDown(heap, heap_count, 0, observations);
        }
    }

    choice->elite_count = heap_count;
    for (int i = 0; i < heap_count; i++)
        choice->elite_indices[i] =
            observations[heap[i].observation_index].candidate_index;
    int selected_pos = rand() % heap_count;
    choice->selected_index = choice->elite_indices[selected_pos];

    SFDObservation *selected = NULL;
    for (int i = 0; i < count; i++){
        if (observations[i].candidate_index == choice->selected_index){
            selected = &observations[i];
            break;
        }
    }
    if (!selected){
        free(observations);
        free(heap);
        return 0;
    }

    int immediate = selected->effect == SFD_EFFECT_FUSION ||
                    selected->effect == SFD_EFFECT_MICRO;
    int selected_new_edge =
        neighborhood->candidates[selected->candidate_index].potential.new_edges > 0;
    SFDSelectedUpdate selected_update = {
        .effect = selected->effect,
        .resolved = immediate,
        .success = immediate,
        .new_edge = immediate && selected_new_edge
    };
    sfdForEachLevel(model, &selected->context,
                    sfdUpdateSelectedOne, &selected_update);
    if (!immediate && trace){
        if (trace->pending_count < SFD_HORIZON){
            SFDPending *pending = &trace->pending[trace->pending_count++];
            pending->context = selected->context;
            pending->effect = (uint8_t)selected->effect;
            pending->age = 0;
        }
    }

    model->stats.neighborhoods++;
    model->stats.candidates += (uint64_t)count;
    model->stats.selected_effect[selected->effect]++;

    if (model->step_log){
        double history_probability =
            (double)(selected->history_success + 1) /
            (double)(selected->history_resolved + 2);
        fprintf(model->step_log,
                "%" PRIu64 ",%u,%d,%d,%d,%s,%s,%u,%u,%u,%u,%u,%u,%u,"
                "%" PRIu64 ",%" PRIu64 ",%.6f\n",
                trace ? trace->trajectory_id : 0,
                trace ? trace->step : 0,
                count, choice->elite_count, choice->selected_index,
                sfdMutationFamilyName((SFDMutationFamily)selected->context.family),
                sfdEffectClassName(selected->effect),
                selected->behavior.guide_edge_gain,
                selected->behavior.outside_edge_gain,
                selected->behavior.source_edge_loss,
                selected->behavior.hit_toward_guide,
                selected->behavior.hit_away_guide,
                selected->behavior.hit_bucket_changed,
                selected->behavior.equivalence_class_size,
                selected->history_success, selected->history_resolved,
                history_probability);
    }
    if (trace)
        trace->step++;

    free(observations);
    free(heap);
    clock_gettime(CLOCK_MONOTONIC, &end);
    model->stats.select_nanoseconds += sfdElapsedNanoseconds(&begin, &end);
    return 1;
}

static int sfdLegacyDistanceCmp(const void *lhs, const void *rhs){
    const SFDLegacyRank *a = (const SFDLegacyRank*)lhs;
    const SFDLegacyRank *b = (const SFDLegacyRank*)rhs;
    if (a->distance != b->distance)
        return a->distance < b->distance ? -1 : 1;
    if (a->candidate_index == b->candidate_index) return 0;
    return a->candidate_index < b->candidate_index ? -1 : 1;
}

static int sfdLegacyCoverageCmp(const void *lhs, const void *rhs){
    const SFDLegacyRank *a = (const SFDLegacyRank*)lhs;
    const SFDLegacyRank *b = (const SFDLegacyRank*)rhs;
    int cmp = coverage_potential_cmp(&a->potential, &b->potential);
    if (cmp) return cmp;
    if (a->candidate_index == b->candidate_index) return 0;
    return a->candidate_index < b->candidate_index ? -1 : 1;
}

static int sfdLegacyRankCmp(const void *lhs, const void *rhs){
    const SFDLegacyRank *a = (const SFDLegacyRank*)lhs;
    const SFDLegacyRank *b = (const SFDLegacyRank*)rhs;
    if (a->rank_sum != b->rank_sum)
        return a->rank_sum < b->rank_sum ? -1 : 1;
    if (a->candidate_index == b->candidate_index) return 0;
    return a->candidate_index < b->candidate_index ? -1 : 1;
}

int sfdSelectLegacyDescent(const SFDNeighborhood *neighborhood,
                           SFDChoice *choice){
    if (!neighborhood || !choice || !choice->elite_indices ||
        !neighborhood->candidates || !neighborhood->valid_indices ||
        neighborhood->valid_count <= 0 || neighborhood->gamma <= 0 ||
        choice->elite_capacity <= 0)
        return 0;
    int count = neighborhood->valid_count;
    SFDLegacyRank *ranks =
        (SFDLegacyRank*)calloc((size_t)count, sizeof(SFDLegacyRank));
    SFDLegacyRank *work =
        (SFDLegacyRank*)malloc((size_t)count * sizeof(SFDLegacyRank));
    if (!ranks || !work){
        free(ranks);
        free(work);
        return 0;
    }
    for (int i = 0; i < count; i++){
        int index = neighborhood->valid_indices[i];
        ranks[i].candidate_index = index;
        ranks[i].original_pos = i;
        ranks[i].distance = neighborhood->candidates[index].distance;
        ranks[i].potential = neighborhood->candidates[index].potential;
    }

    memcpy(work, ranks, (size_t)count * sizeof(*work));
    qsort(work, (size_t)count, sizeof(*work), sfdLegacyDistanceCmp);
    for (int start = 0; start < count; ){
        int end = start + 1;
        while (end < count && work[end].distance == work[start].distance)
            end++;
        for (int i = start; i < end; i++)
            ranks[work[i].original_pos].distance_rank = start;
        start = end;
    }

    memcpy(work, ranks, (size_t)count * sizeof(*work));
    qsort(work, (size_t)count, sizeof(*work), sfdLegacyCoverageCmp);
    for (int start = 0; start < count; ){
        int end = start + 1;
        while (end < count &&
               coverage_potential_cmp(&work[end].potential,
                                      &work[start].potential) == 0)
            end++;
        for (int i = start; i < end; i++)
            ranks[work[i].original_pos].coverage_rank = start;
        start = end;
    }

    for (int i = 0; i < count; i++){
        ranks[i].rank_sum = ranks[i].distance_rank + ranks[i].coverage_rank;
        subSeed *candidate = &neighborhood->candidates[ranks[i].candidate_index];
        candidate->indexDis = ranks[i].distance_rank;
        candidate->indexCov = ranks[i].coverage_rank;
        candidate->rankSum = ranks[i].rank_sum;
    }
    qsort(ranks, (size_t)count, sizeof(*ranks), sfdLegacyRankCmp);

    for (int start = 0; start < count; ){
        int end = start + 1;
        while (end < count && ranks[end].rank_sum == ranks[start].rank_sum)
            end++;
        for (int i = end - 1; i > start; i--){
            int j = start + rand() % (i - start + 1);
            SFDLegacyRank tmp = ranks[i];
            ranks[i] = ranks[j];
            ranks[j] = tmp;
        }
        start = end;
    }

    int elite = neighborhood->gamma < count ? neighborhood->gamma : count;
    if (elite > choice->elite_capacity)
        elite = choice->elite_capacity;
    choice->elite_count = elite;
    for (int i = 0; i < elite; i++)
        choice->elite_indices[i] = ranks[i].candidate_index;
    choice->selected_index = choice->elite_indices[rand() % elite];
    free(ranks);
    free(work);
    return 1;
}

const char *sfdMutationFamilyName(SFDMutationFamily family){
    static const char *names[SFD_MUTATION_FAMILY_COUNT] = {
        "token_insert", "token_delete", "token_replace",
        "repeat_insert", "repeat_delete", "composite_expand",
        "composite_shrink", "composite_repath", "toplevel_delete"
    };
    return family >= 0 && family < SFD_MUTATION_FAMILY_COUNT
        ? names[family] : "unknown";
}

const char *sfdEffectClassName(SFDEffectClass effect){
    static const char *names[SFD_EFFECT_COUNT] = {
        "regressive", "neutral", "micro", "fusion"
    };
    return effect >= 0 && effect < SFD_EFFECT_COUNT
        ? names[effect] : "unknown";
}
