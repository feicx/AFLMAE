#ifndef SRC_GENERATOR_H
#define SRC_GENERATOR_H

#include "parser.h"

/* Report these values with the generator configuration in experiments. */
#ifndef GENERATOR_DEFAULT_MIN_TOKENS
#define GENERATOR_DEFAULT_MIN_TOKENS 1
#endif

#ifndef GENERATOR_DEFAULT_MAX_TOKENS
#define GENERATOR_DEFAULT_MAX_TOKENS 10000
#endif

#ifndef GENERATOR_MAX_ATTEMPTS
#define GENERATOR_MAX_ATTEMPTS 256
#endif

/*
 * Generates one complete accepting automaton walk whose lexical-token count
 * is in the inclusive interval [minTokens, maxTokens].  Returns NULL when the
 * interval is invalid or no valid seed is found within the attempt budget.
 */
parsedTokenNode *generateSeed(void);
parsedTokenNode *generateSeedWithLimits(int minTokens,
                                        int maxTokens,
                                        int startId);

/*
 * Low-level form used by the parser pipeline.  On failure it returns NULL and
 * stores zero in outCount.  The returned token values belong to the caller.
 */
token *generateWithRandomWalk(tokenPathSet *startSet,
                              int *outCount,
                              int minTokens,
                              int maxTokens);

#endif /* SRC_GENERATOR_H */
