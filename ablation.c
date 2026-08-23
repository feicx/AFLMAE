/*
 * ablation.c — see ablation.h for documentation.
 *
 * Pure runtime-parameter loader. Reads AFLMAE_* env vars into process-global
 * configuration; constant.h forwards ALPHA/BETA/... to these getters so the
 * rest of the source is unchanged.
 */

#include "ablation.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    double alpha;
    double beta;
    int    gamma;
    int    mu_cool;
    int    p;
    int    ncycle;
    int    duration;
    int    gen_token_min;
    int    gen_token_max;
    int    kpop;
    unsigned long rand_seed;
    const char *target;
    const char *grammar_name;
    const char *run_tag;
    const char *results_dir;
    const char *seed_dir;
} Config;

static Config g_cfg;
static int g_loaded = 0;
static char g_grammar_dir[256];
static char g_run_results_dir[512];
static char g_fsm_rule[300];
static char g_tokentype_rule[300];
static char g_tokenset_rule[300];

/* Lazy-load defaults if a caller never called ablationLoadEnv. */
static void ensureLoaded(void){
    if (!g_loaded)
        ablationLoadEnv();
}

static const char *env_or(const char *key, const char *fallback){
    const char *v = getenv(key);
    return (v && *v) ? v : fallback;
}

static double env_double(const char *key, double fallback){
    const char *v = getenv(key);
    if (!v || !*v) return fallback;
    char *end = NULL;
    double d = strtod(v, &end);
    if (end == v) return fallback;
    return d;
}

static int env_int(const char *key, int fallback){
    const char *v = getenv(key);
    if (!v || !*v) return fallback;
    char *end = NULL;
    long n = strtol(v, &end, 10);
    if (end == v) return fallback;
    return (int)n;
}

static unsigned long env_ulong(const char *key, unsigned long fallback){
    const char *v = getenv(key);
    if (!v || !*v) return fallback;
    char *end = NULL;
    unsigned long n = strtoul(v, &end, 10);
    if (end == v) return fallback;
    return n;
}

void ablationLoadEnv(void){
    g_cfg.alpha       = env_double("AFLMAE_ALPHA", 0.4);
    g_cfg.beta        = env_double("AFLMAE_BETA", 0.6);
    g_cfg.gamma       = env_int("AFLMAE_GAMMA", 5);
    /* AFLMAE_MU is the G-MAE name.  Keep AFLMAE_MU_COOL as a source- and
     * experiment-compatible alias while old scripts are migrated. */
    if (getenv("AFLMAE_MU") && *getenv("AFLMAE_MU"))
        g_cfg.mu_cool = env_int("AFLMAE_MU", 10);
    else
        g_cfg.mu_cool = env_int("AFLMAE_MU_COOL", 10);
    g_cfg.p           = env_int("AFLMAE_P", 3);
    g_cfg.ncycle      = env_int("AFLMAE_NCYCLE", 10);
    g_cfg.duration    = env_int("AFLMAE_DURATION", 30);
    g_cfg.gen_token_min = env_int("AFLMAE_GEN_TOKEN_MIN", 1);
    g_cfg.gen_token_max = env_int("AFLMAE_GEN_TOKEN_MAX", 500);
    g_cfg.kpop          = env_int("AFLMAE_KPOP", 8);
    g_cfg.rand_seed     = env_ulong("AFLMAE_SEED", 0);
    g_cfg.target      = env_or("AFLMAE_TARGET", "./target");
    g_cfg.grammar_name= env_or("AFLMAE_GRAMMAR", "Graphviz_DOT");
    g_cfg.run_tag     = env_or("AFLMAE_RUN_TAG", "run");
    g_cfg.results_dir = env_or("AFLMAE_RESULTS_DIR", "results_run");
    g_cfg.seed_dir    = env_or("AFLMAE_SEED_DIR", "corpus_input");

    /* sanity: enforce 0 < alpha < beta < 1, gamma >= 1 */
    if (g_cfg.alpha <= 0.0) g_cfg.alpha = 0.001;
    if (g_cfg.beta  >= 1.0) g_cfg.beta  = 0.999;
    if (g_cfg.beta  <= g_cfg.alpha) g_cfg.beta = (g_cfg.alpha + 0.999) / 2.0;
    if (g_cfg.gamma < 1) g_cfg.gamma = 1;
    if (g_cfg.mu_cool < 0) g_cfg.mu_cool = 0;
    if (g_cfg.ncycle < 1) g_cfg.ncycle = 1;
    if (g_cfg.kpop < 1) g_cfg.kpop = 1;

    /* pre-compute derived paths */
    snprintf(g_grammar_dir, sizeof(g_grammar_dir), "grammars/%s",
             g_cfg.grammar_name);
    snprintf(g_run_results_dir, sizeof(g_run_results_dir), "%s/%s",
             g_cfg.results_dir, g_cfg.run_tag);
    snprintf(g_fsm_rule, sizeof(g_fsm_rule), "%s/FSM.rule", g_grammar_dir);
    snprintf(g_tokentype_rule, sizeof(g_tokentype_rule), "%s/TokenType.rule", g_grammar_dir);
    snprintf(g_tokenset_rule, sizeof(g_tokenset_rule), "%s/TokenSet.rule", g_grammar_dir);
    g_loaded = 1;
}

void ablationPrintConfig(FILE *fp){
    if (!fp) fp = stdout;
    fprintf(fp, "=== AFLMAE Run Configuration ===\n");
    fprintf(fp, "alpha       : %.4f\n", g_cfg.alpha);
    fprintf(fp, "beta        : %.4f\n", g_cfg.beta);
    fprintf(fp, "gamma       : %d\n", g_cfg.gamma);
    fprintf(fp, "mu           : %d completed pairs\n", g_cfg.mu_cool);
    fprintf(fp, "P            : %d population-pair rounds\n", g_cfg.p);
    fprintf(fp, "k_pop       : %d\n", g_cfg.kpop);
    fprintf(fp, "rng_seed    : %lu\n", g_cfg.rand_seed);
    fprintf(fp, "duration_s  : %d\n", g_cfg.duration);
    fprintf(fp, "gen_tokens  : %d-%d\n", g_cfg.gen_token_min, g_cfg.gen_token_max);
    fprintf(fp, "target      : %s\n", g_cfg.target);
    fprintf(fp, "grammar_dir : %s\n", g_grammar_dir);
    fprintf(fp, "results_dir : %s\n", g_run_results_dir);
    fprintf(fp, "seed_dir    : %s\n", g_cfg.seed_dir);
    fprintf(fp, "run_tag     : %s\n", g_cfg.run_tag);
    fprintf(fp, "================================\n");
}

double ablationAlpha(void)        { return g_cfg.alpha; }
double ablationBeta(void)         { return g_cfg.beta; }
int    ablationGamma(void)        { return g_cfg.gamma; }
int    ablationMuCool(void)       { return g_cfg.mu_cool; }
int    ablationP(void)            { return g_cfg.p; }
int    ablationDuration(void)     { return g_cfg.duration; }
int    ablationGenTokenMin(void)  { return g_cfg.gen_token_min; }
int    ablationGenTokenMax(void)  { return g_cfg.gen_token_max; }
int    ablationNCycle(void)       { return g_cfg.ncycle; }
int    ablationKPop(void)        { return g_cfg.kpop; }
unsigned long ablationRandSeed(void){ return g_cfg.rand_seed; }
const char *ablationTarget(void)  { return g_cfg.target; }
const char *ablationGrammarName(void){ return g_cfg.grammar_name; }
const char *ablationRunTag(void)  { return g_cfg.run_tag; }
const char *ablationResultsDir(void){ return g_cfg.results_dir; }
const char *ablationSeedDir(void){ return g_cfg.seed_dir; }

const char *ablationGrammarDir(void){
    ensureLoaded();
    return g_grammar_dir;
}

const char *ablationGrammarFsmRule(void){ ensureLoaded(); return g_fsm_rule; }
const char *ablationGrammarTokenTypeRule(void){ ensureLoaded(); return g_tokentype_rule; }
const char *ablationGrammarTokenSetRule(void){ ensureLoaded(); return g_tokenset_rule; }

const char *ablationRunResultsDir(void){
    return g_run_results_dir;
}
