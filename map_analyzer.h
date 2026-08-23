#ifndef MAP_ANALYZER_H
#define MAP_ANALYZER_H

#include "constant.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>

typedef struct EdgeInfo {
    uint32_t edge_id;
    uint32_t hit_count;
    struct EdgeInfo *next;
} EdgeInfo;

typedef struct {
    EdgeInfo **table;
    size_t table_size;
    size_t edge_count;
    uint32_t total_hits;
    uint32_t max_hit;
    uint32_t unique_edges;
} MapCoverage;

typedef struct {
    double edge_coverage_ratio;
    size_t unique_edges;
    size_t new_edges_vs_baseline;
    size_t rare_edges;
    double avg_hit_count;
    double hit_distribution_entropy;
    double coverage_score;
    bool   is_interesting;
} CoverageQuality;

typedef struct {
    size_t new_edges;
    double rare_contribution;
} CoveragePotential;

MapCoverage* map_coverage_create(size_t initial_size);
bool map_coverage_load_from_file(MapCoverage *coverage, const char *filename);
bool map_coverage_load_from_string(MapCoverage *coverage, const char *str);
void map_coverage_add_edge(MapCoverage *coverage, uint32_t edge_id, uint32_t hit_count);
bool map_coverage_has_edge(MapCoverage *coverage, uint32_t edge_id);
uint32_t map_coverage_get_hit_count(MapCoverage *coverage, uint32_t edge_id);
void map_coverage_print_summary(MapCoverage *coverage);
void map_coverage_free(MapCoverage *coverage);
MapCoverage* map_coverage_copy(const MapCoverage *src);

void map_coverage_increment_edge(MapCoverage *globalEdges, uint32_t edge_id);
int  map_coverage_decrement_edge(MapCoverage *globalEdges, uint32_t edge_id);

size_t map_coverage_count_new_edges(MapCoverage *seedCov, MapCoverage *globalEdges);

double map_coverage_rare_edge_contribution(MapCoverage *seedCov, MapCoverage *globalEdges);

CoverageQuality* evaluate_seed_coverage(MapCoverage *seedCov, MapCoverage *baselineCov);
void coverage_quality_print(CoverageQuality *q);
void coverage_quality_free(CoverageQuality *q);

int coverage_potential_cmp(const CoveragePotential *a, const CoveragePotential *b);

#endif // MAP_ANALYZER_H