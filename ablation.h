#ifndef AFLMAE_ABLATION_H
#define AFLMAE_ABLATION_H

#include <stdio.h>

/*
 * ablation.h / ablation.c
 *
 * Runtime configuration for AFLMAE.
 *
 * The framework's tunables (alpha, beta, gamma, P, mu, run time, target
 * binary, grammar location) are resolved at runtime from AFLMAE_* environment
 * variables instead of being hard-coded in constant.h. This lets you change
 * parameters and switch targets without recompiling.
 *
 * Environment variables
 * ---------------------
 *   AFLMAE_ALPHA         double  PR termination ratio        (default 0.4)
 *   AFLMAE_BETA          double  fusion-region threshold      (default 0.6)
 *   AFLMAE_GAMMA         int     elite randomized range       (default 5)
 *   AFLMAE_MU            int     apprentice tabu in completed PR pairs
 *                                                            (default 10)
 *   AFLMAE_MU_COOL       int     deprecated alias of AFLMAE_MU
 *   AFLMAE_P             int     complete population-pair rounds per
 *                               generation (recommended 1-5, default 3;
 *                               the value is not clamped)
 *   AFLMAE_KPOP          int     group/bridge capacity K_pop  (default 8)
 *   AFLMAE_SEED          int     fixed RNG seed, 0 = clock    (default 0)
 *   AFLMAE_DURATION      int     total run seconds            (default 30)
 *   AFLMAE_GEN_TOKEN_MIN int     generator min token count    (default 1)
 *   AFLMAE_GEN_TOKEN_MAX int     generator max token count    (default 500)
 *   AFLMAE_TARGET        string  target binary path           (default ./target)
 *   AFLMAE_GRAMMAR       string  grammar dir name under grammars/ (default Graphviz_DOT)
 *   AFLMAE_RUN_TAG       string  result subdirectory tag      (default run)
 *   AFLMAE_RESULTS_DIR   string  root results directory       (default results_run)
 *   AFLMAE_SEED_DIR      string  initial seed directory       (default corpus_input)
 */

/* Load configuration from the environment. Call once at program start. */
void ablationLoadEnv(void);

/* Print the active configuration to fp (for the run log). */
void ablationPrintConfig(FILE *fp);

/* Effective parameters. */
double ablationAlpha(void);
double ablationBeta(void);
int    ablationGamma(void);
int    ablationMuCool(void);
int    ablationP(void);
int    ablationNCycle(void);
int    ablationKPop(void);
unsigned long ablationRandSeed(void);
int    ablationDuration(void);
int    ablationGenTokenMin(void);
int    ablationGenTokenMax(void);
const char *ablationTarget(void);
const char *ablationGrammarName(void);
const char *ablationRunTag(void);
const char *ablationResultsDir(void);
const char *ablationSeedDir(void);

/* Full grammar directory path, e.g. "grammars/json-c". Static buffer. */
const char *ablationGrammarDir(void);

/* Full paths to the three rule files inside the grammar dir. Static buffers. */
const char *ablationGrammarFsmRule(void);
const char *ablationGrammarTokenTypeRule(void);
const char *ablationGrammarTokenSetRule(void);

/* Full results path = resultsDir/runTag. Static buffer. */
const char *ablationRunResultsDir(void);

#endif /* AFLMAE_ABLATION_H */
