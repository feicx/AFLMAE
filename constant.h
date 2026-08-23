#ifndef SRC_CONSTANT_H
#define SRC_CONSTANT_H

/*
 * NOTE: AFLMAE tunables (alpha, beta, gamma, mu_cool, run time, target binary,
 * grammar location) are now resolved at runtime through the ablation module
 * (ablation.h) instead of being hard-coded. They are kept here as MACROS that
 * forward to the getters so the rest of the source keeps using ALPHA, BETA, ...
 * unchanged. The old #define values (alpha=0.4, beta=0.6, gamma=5, mu_cool=10,
 * P=3, ncycle=10, duration=30s, target=./target, grammar=Graphviz_DOT) are the defaults
 * returned by the getters when no AFLMAE_* environment variable is set.
 *
 * The grammar path uses forward slashes and is built from the grammar name.
 */
#include "ablation.h"

#define EXCEPTION_PREFIX "crash_"
#define SEED_SUFFIX ".txt"
#define EXCEPTION_DIR "exception"
#define CORPUS_INPUT_DIR "corpus_input"
#define CORPUS_OUTPUT_DIR "corpus_output"

#define TOKEN_IDENTIFY_LENGTH 30
#define TOKEN_KEYWORD_LENGTH 40

/* Grammar rule locations are resolved at runtime: grammars/<name>/<File>.rule.
   The legacy FSM_LIBRARY_LOCATION / TOKEN_LIBRARY_LOCATION /
   PARSER_LIBRARY_LOCATION macros below are kept for any remaining direct
   references; main.c now builds these paths via ablationGrammarDir(). */
#define GRAMMAR_DIR()       (ablationGrammarDir())
#define FSM_LIBRARY_LOCATION     ablationGrammarFsmRule()
#define TOKEN_LIBRARY_LOCATION   ablationGrammarTokenTypeRule()
#define PARSER_LIBRARY_LOCATION  ablationGrammarTokenSetRule()

/* Runtime parameters forwarded to ablation getters. */
#define NCYCLE           (ablationNCycle())
#define ALPHA            (ablationAlpha())
#define BETA             (ablationBeta())
#define GAMMA            (ablationGamma())
#define MU_COOL          (ablationMuCool())
#define MU               (ablationMuCool())
#define P                (ablationP())
#define K_POP            (ablationKPop())

#define MAX_ATTEMPTS 100
#define MAX_TOKEN_LEN 1024

#define INIT_CAP 256
#define MAX_NEST_DEPTH 1024
#define GEN_REACH_CAP 2048

#define GENERATOR_SEED_TOKEN_MINIMUM (ablationGenTokenMin())
#define GENERATOR_SEED_TOKEN_MAXIMUM (ablationGenTokenMax())

#define EXECUTE_TARGET_COMMAND (ablationTarget())
#define EXECUTE_MAXIMUM_TIME_MS 1000

#define DEFAULT_TABLE_SIZE 1024
#define TOTAL_FRAMEWORK_SECONDS (ablationDuration())
#define RARE_HIT_THRESHOLD  5
#define ENTROPY_BUCKETS  8

#define bool short

#endif
