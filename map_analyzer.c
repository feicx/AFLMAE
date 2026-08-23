/*
 * map_analyzer.c — AFL edge-coverage sets and derived metrics.
 *
 * A MapCoverage is a chained hash table keyed by edge id; each entry stores
 * the edge's hit count. Two usage modes exist:
 *   - per-seed coverage sets loaded from afl-showmap output, where
 *     map_coverage_add_edge has SET semantics (an existing edge's hit count
 *     is overwritten, never summed);
 *   - the corpus-wide globalEdges table, where increment/decrement maintain
 *     per-edge frequencies (hit_count = number of corpus seeds covering the
 *     edge; the entry disappears when the count reaches zero).
 *
 * On top of the table this file computes the coverage metrics used by the
 * ranking layers: new-edge counts (set difference), rare-edge contribution
 * (sum of 1/(1+frequency)), lexicographic coverage-potential comparison,
 * and the composite CoverageQuality score.
 */
#include "constant.h"
#include "map_analyzer.h"

/* Bucket index for an edge id (modulo the current table size). */
static uint32_t hash_edge_id(uint32_t edge_id, size_t table_size){
    return edge_id % table_size;
}

/* Chain lookup returning the stored hit count (0 when absent). */
static inline uint32_t get_hit_count_fast(MapCoverage *coverage, uint32_t edge_id){
    if (!coverage)
        return 0;

    uint32_t index = hash_edge_id(edge_id, coverage->table_size);
    EdgeInfo *current = coverage->table[index];

    while (current){
        if (current->edge_id == edge_id){
            return current->hit_count;
        }
        current = current->next;
    }

    return 0;
}

/* Create an empty coverage table (chains, doubling rehash at 0.75 load). */
MapCoverage* map_coverage_create(size_t initial_size){
    MapCoverage *coverage = (MapCoverage*)malloc(sizeof(MapCoverage));
    if (!coverage)
        return NULL;

    size_t size = (initial_size > 0) ? initial_size : DEFAULT_TABLE_SIZE;
    coverage->table = (EdgeInfo**)calloc(size, sizeof(EdgeInfo*));
    if (!coverage->table){
        free(coverage);
        return NULL;
    }

    coverage->table_size = size;
    coverage->edge_count = 0;
    coverage->total_hits = 0;
    coverage->max_hit = 0;
    coverage->unique_edges = 0;

    return coverage;
}

/* Load an afl-showmap result file ("edge_id:hit_count" per line, '#'
 * comments allowed; zero-padded ids also accepted). */
bool map_coverage_load_from_file(MapCoverage *coverage, const char *filename){
    FILE *file = fopen(filename, "r");
    if (!file){
        fprintf(stderr, "Error: Cannot open file %s\n", filename);
        return 0;
    }

    char line[256];
    uint32_t line_num = 0;
    size_t total_loaded = 0;

    while (fgets(line, sizeof(line), file)){
        line_num++;

        size_t len = strlen(line);
        if (len > 0 && line[len-1] == '\n'){
            line[len-1] = '\0';
            len--;
        }

        if (len == 0 || line[0] == '#') continue;

        uint32_t edge_id, hit_count;
        if (sscanf(line, "%06u:%u", &edge_id, &hit_count) == 2){
            map_coverage_add_edge(coverage, edge_id, hit_count);
            total_loaded++;
        } else if (sscanf(line, "%u:%u", &edge_id, &hit_count) == 2){
            map_coverage_add_edge(coverage, edge_id, hit_count);
            total_loaded++;
        } else {
            fprintf(stderr, "Warning: Invalid format at line %u: %s\n", line_num, line);
        }
    }

    fclose(file);

    if (total_loaded == 0){
        fprintf(stderr, "Warning: No valid data loaded from %s\n", filename);
    }

    return 1;
}

/* Same line format as map_coverage_load_from_file, but from a string. */
bool map_coverage_load_from_string(MapCoverage *coverage, const char *str){
    if (!str || !*str)
        return 0;

    char *str_copy = strdup(str);
    if (!str_copy)
        return 0;

    char *line = strtok(str_copy, "\n");
    size_t total_loaded = 0;

    while (line){
        uint32_t edge_id, hit_count;
        if (sscanf(line, "%06u:%u", &edge_id, &hit_count) == 2 ||
            sscanf(line, "%u:%u", &edge_id, &hit_count) == 2){
            map_coverage_add_edge(coverage, edge_id, hit_count);
            total_loaded++;
        }
        line = strtok(NULL, "\n");
    }

    free(str_copy);
    return total_loaded > 0;
}

/* Insert an edge or overwrite its hit count (SET semantics — no summing;
 * use increment/decrement for frequency bookkeeping). Rehashes at 0.75
 * load. Keeps the total_hits / max_hit / unique_edges aggregates current. */
void map_coverage_add_edge(MapCoverage *coverage, uint32_t edge_id, uint32_t hit_count){
    if (!coverage) return;

    if (coverage->edge_count >= coverage->table_size * 0.75){
        size_t new_size = coverage->table_size * 2;
        EdgeInfo **new_table = (EdgeInfo**)calloc(new_size, sizeof(EdgeInfo*));
        if (!new_table) return;

        for (size_t i = 0; i < coverage->table_size; i++){
            EdgeInfo *current = coverage->table[i];
            while (current){
                EdgeInfo *next = current->next;
                uint32_t new_index = hash_edge_id(current->edge_id, new_size);
                current->next = new_table[new_index];
                new_table[new_index] = current;
                current = next;
            }
        }

        free(coverage->table);
        coverage->table = new_table;
        coverage->table_size = new_size;
    }

    uint32_t index = hash_edge_id(edge_id, coverage->table_size);

    EdgeInfo *current = coverage->table[index];
    while (current){
        if (current->edge_id == edge_id){
            coverage->total_hits += hit_count - current->hit_count;
            current->hit_count = hit_count;

            if (hit_count > coverage->max_hit){
                coverage->max_hit = hit_count;
            }
            return;
        }
        current = current->next;
    }

    EdgeInfo *new_edge = (EdgeInfo*)malloc(sizeof(EdgeInfo));
    if (!new_edge)
        return;

    new_edge->edge_id = edge_id;
    new_edge->hit_count = hit_count;
    new_edge->next = coverage->table[index];
    coverage->table[index] = new_edge;

    coverage->edge_count++;
    coverage->unique_edges++;
    coverage->total_hits += hit_count;

    if (hit_count > coverage->max_hit){
        coverage->max_hit = hit_count;
    }
}

/* Membership test (hit_count > 0). */
bool map_coverage_has_edge(MapCoverage *coverage, uint32_t edge_id){
    return get_hit_count_fast(coverage, edge_id) > 0;
}

/* Stored hit count of an edge (0 when absent). In the corpus globalEdges
 * table this is the number of seeds currently covering the edge. */
uint32_t map_coverage_get_hit_count(MapCoverage *coverage, uint32_t edge_id){
    return get_hit_count_fast(coverage, edge_id);
}



/* Deep copy (fresh table, same edge set and hit counts). */
MapCoverage* map_coverage_copy(const MapCoverage *src){
    if (!src) return NULL;
    MapCoverage *dst = map_coverage_create(src->table_size);
    if (!dst) return NULL;
    for (size_t i = 0; i < src->table_size; i++){
        EdgeInfo *current = src->table[i];
        while (current){
            map_coverage_add_edge(dst, current->edge_id, current->hit_count);
            current = current->next;
        }
    }
    return dst;
}

/* Frequency bookkeeping for the corpus globalEdges table: +1 per covering
 * seed (corpusAdmit). */
void map_coverage_increment_edge(MapCoverage *globalEdges, uint32_t edge_id){
    if (!globalEdges) return;
    if (!map_coverage_has_edge(globalEdges, edge_id)){
        map_coverage_add_edge(globalEdges, edge_id, 1);
        return;
    }
    uint32_t index = hash_edge_id(edge_id, globalEdges->table_size);
    EdgeInfo *current = globalEdges->table[index];
    while (current){
        if (current->edge_id == edge_id){
            current->hit_count += 1;
            globalEdges->total_hits += 1;
            if (current->hit_count > globalEdges->max_hit)
                globalEdges->max_hit = current->hit_count;
            return;
        }
        current = current->next;
    }
}

/* Frequency bookkeeping: -1 per leaving seed (corpusRemove); returns 1
 * when the edge's entry was deleted (count reached zero). */
int map_coverage_decrement_edge(MapCoverage *globalEdges, uint32_t edge_id){
    if (!globalEdges) return 0;
    uint32_t index = hash_edge_id(edge_id, globalEdges->table_size);
    EdgeInfo *prev = NULL;
    EdgeInfo *current = globalEdges->table[index];
    while (current){
        if (current->edge_id == edge_id){
            if (current->hit_count > 0){
                current->hit_count -= 1;
                if (globalEdges->total_hits > 0)
                    globalEdges->total_hits -= 1;
            }
            if (current->hit_count == 0){
                if (prev) prev->next = current->next;
                else globalEdges->table[index] = current->next;
                free(current);
                if (globalEdges->edge_count > 0) globalEdges->edge_count--;
                if (globalEdges->unique_edges > 0) globalEdges->unique_edges--;
                return 1;
            }
            return 0;
        }
        prev = current;
        current = current->next;
    }
    return 0;
}

/* |seedCov \ globalEdges| — how many of the seed's edges are new. */
size_t map_coverage_count_new_edges(MapCoverage *seedCov, MapCoverage *globalEdges){
    if (!seedCov) return 0;
    size_t count = 0;
    for (size_t i = 0; i < seedCov->table_size; i++){
        EdgeInfo *e = seedCov->table[i];
        while (e){
            if (!globalEdges || !map_coverage_has_edge(globalEdges, e->edge_id))
                count++;
            e = e->next;
        }
    }
    return count;
}

/* R_Q(seed) = sum over the seed's edges of 1/(1 + corpus frequency):
 * rare-edge contribution, the base ranking value of teachers, apprentices
 * and Bridge members. */
double map_coverage_rare_edge_contribution(MapCoverage *seedCov, MapCoverage *globalEdges){
    if (!seedCov) return 0.0;
    double sum = 0.0;
    for (size_t i = 0; i < seedCov->table_size; i++){
        EdgeInfo *e = seedCov->table[i];
        while (e){
            uint32_t freq = (globalEdges) ? map_coverage_get_hit_count(globalEdges, e->edge_id) : 0;
            sum += 1.0 / (1.0 + (double)freq);
            e = e->next;
        }
    }
    return sum;
}

/* Lexicographic comparison of candidate coverage potential:
 * more new edges first, then higher rare contribution. Negative when `a`
 * ranks better. */
int coverage_potential_cmp(const CoveragePotential *a, const CoveragePotential *b){
    if (!a && !b) return 0;
    if (!a) return 1;
    if (!b) return -1;
    if (a->new_edges != b->new_edges)
        return (a->new_edges > b->new_edges) ? -1 : 1;
    if (a->rare_contribution < b->rare_contribution) return 1;
    if (a->rare_contribution > b->rare_contribution) return -1;
    return 0;
}
/* Human-readable summary: totals plus a hit-count histogram. */
void map_coverage_print_summary(MapCoverage *coverage){
    if (!coverage){
        printf("Error: Invalid coverage data\n");
        return;
    }

    printf("=== Map Coverage Summary ===\n");
    printf("Total unique edges: %zu\n", coverage->unique_edges);
    printf("Total hit count: %u\n", coverage->total_hits);
    printf("Max hit count: %u\n", coverage->max_hit);

    if (coverage->unique_edges > 0){
        printf("Average hits per edge: %.2f\n",
               (double)coverage->total_hits / coverage->unique_edges);
    } else {
        printf("Average hits per edge: 0.00\n");
    }

    uint32_t hit_ranges[5] = {0}; // [1], [2-5], [6-10], [11-50], [50+]

    for (size_t i = 0; i < coverage->table_size; i++){
        EdgeInfo *current = coverage->table[i];
        while (current){
            uint32_t hit = current->hit_count;
            if (hit == 1) hit_ranges[0]++;
            else if (hit <= 5) hit_ranges[1]++;
            else if (hit <= 10) hit_ranges[2]++;
            else if (hit <= 50) hit_ranges[3]++;
            else hit_ranges[4]++;
            current = current->next;
        }
    }

    printf("\nHit count distribution:\n");
    printf("  1 hit: %u edges\n", hit_ranges[0]);
    printf("  2-5 hits: %u edges\n", hit_ranges[1]);
    printf("  6-10 hits: %u edges\n", hit_ranges[2]);
    printf("  11-50 hits: %u edges\n", hit_ranges[3]);
    printf("  50+ hits: %u edges\n", hit_ranges[4]);
    printf("============================\n");
}

/* Release the table and all edge entries. */
void map_coverage_free(MapCoverage *coverage){
    if (!coverage)
        return;

    for (size_t i = 0; i < coverage->table_size; i++){
        EdgeInfo *current = coverage->table[i];
        while (current){
            EdgeInfo *next = current->next;
            free(current);
            current = next;
        }
    }

    free(coverage->table);
    free(coverage);
}



/* Composite quality report of one seed's coverage against an optional
 * baseline: edge counts, baseline novelty, rare-edge share, hit-count
 * entropy buckets, and a weighted score (0.4 novelty + 0.3 rare ratio +
 * 0.3 normalized entropy). Caller owns the returned struct. */
CoverageQuality* evaluate_seed_coverage(MapCoverage *seedCov, MapCoverage *baselineCov) {
    if (!seedCov) return NULL;
    CoverageQuality *q = (CoverageQuality*)calloc(1, sizeof(CoverageQuality));
    if (!q) return NULL;
    size_t total_baseline_edges = 0;
    if (baselineCov) {
        total_baseline_edges = baselineCov->unique_edges;
    }
    q->unique_edges = seedCov->unique_edges;
    if (baselineCov && total_baseline_edges > 0) {
        size_t covered_in_baseline = 0;
        for (size_t i = 0; i < seedCov->table_size; i++) {
            EdgeInfo *e = seedCov->table[i];
            while (e) {
                if (map_coverage_has_edge(baselineCov, e->edge_id))
                    covered_in_baseline++;
                e = e->next;
            }
        }
        q->edge_coverage_ratio = (double)covered_in_baseline / total_baseline_edges;
    } else {
        q->edge_coverage_ratio = -1.0;
    }
    if (baselineCov) {
        for (size_t i = 0; i < seedCov->table_size; i++) {
            EdgeInfo *e = seedCov->table[i];
            while (e) {
                if (!map_coverage_has_edge(baselineCov, e->edge_id))
                    q->new_edges_vs_baseline++;
                e = e->next;
            }
        }
    }
    uint32_t bucket[ENTROPY_BUCKETS] = {0};
    uint32_t thresholds[ENTROPY_BUCKETS] = {1, 3, 7, 15, 31, 63, 127, UINT32_MAX};
    double total_hits = 0.0;
    for (size_t i = 0; i < seedCov->table_size; i++) {
        EdgeInfo *e = seedCov->table[i];
        while (e) {
            uint32_t h = e->hit_count;
            total_hits += h;
            if (h <= RARE_HIT_THRESHOLD)
                q->rare_edges++;
            for (int b = 0; b < ENTROPY_BUCKETS; b++) {
                if (h <= thresholds[b]) {
                    bucket[b]++;
                    break;
                }
            }
            e = e->next;
        }
    }
    if (q->unique_edges > 0) {
        q->avg_hit_count = total_hits / q->unique_edges;
    }
    q->hit_distribution_entropy = 0.0;
    for (int b = 0; b < ENTROPY_BUCKETS; b++) {
        if (bucket[b] > 0) {
            double p = (double)bucket[b] / q->unique_edges;
            q->hit_distribution_entropy -= p * log2(p);
        }
    }
    double score = 0.0;
    if (baselineCov && total_baseline_edges > 0) {
        double novelty = (double)q->new_edges_vs_baseline /
                         (total_baseline_edges + 1);
        score += 0.4 * fmin(novelty, 1.0);
    }
    if (q->unique_edges > 0) {
        double rare_ratio = (double)q->rare_edges / q->unique_edges;
        score += 0.3 * rare_ratio;
    }
    double max_entropy = log2((double)ENTROPY_BUCKETS);
    if (max_entropy > 0) {
        score += 0.3 * (q->hit_distribution_entropy / max_entropy);
    }
    q->coverage_score = score;
    q->is_interesting = (q->new_edges_vs_baseline > 0) ||
                        (q->rare_edges > q->unique_edges * 0.3);
    return q;
}

/* Print a CoverageQuality report produced by evaluate_seed_coverage. */
void coverage_quality_print(CoverageQuality *q) {
    if (!q) {
        printf("Error: Invalid coverage quality data\n");
        return;
    }
    printf("=== MAE Seed Coverage Quality ===\n");
    printf("Coverage Score:      %.4f\n", q->coverage_score);
    printf("Edge Coverage Ratio: %.4f", q->edge_coverage_ratio);
    if (q->edge_coverage_ratio < 0) printf(" (no baseline)");
    printf("\n");
    printf("Unique Edges:        %zu\n", q->unique_edges);
    printf("New Edges (vs baseline): %zu\n", q->new_edges_vs_baseline);
    printf("Rare Edges (hit<=%d): %zu\n", RARE_HIT_THRESHOLD, q->rare_edges);
    printf("Avg Hit Count:       %.2f\n", q->avg_hit_count);
    printf("Hit Entropy:         %.4f\n", q->hit_distribution_entropy);
    printf("Interesting:         %s\n", q->is_interesting ? "YES" : "NO");
    printf("==================================\n");
}

/* Release a CoverageQuality report. */
void coverage_quality_free(CoverageQuality *q) {
    if (q) 
		free(q);
}