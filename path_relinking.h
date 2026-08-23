#ifndef AFLMAE_PATH_RELINKING_H
#define AFLMAE_PATH_RELINKING_H

/* Public PR/corpus API.  mutator.h remains source-compatible with existing
 * callers; this focused header is provided for new integrations. */

#include "sfd_selector.h"

PRResult pathRelinking(seed *initialSeed, seed *guideSeed,
                       SeedCorpus *corpus, int (*checkTime)(void));
void prSetStateHook(PrStateHook hook, void *ctx);

MapCoverage *evaluateTreeCoverage(parsedTokenNode *tokens);

seed *createSeed(parsedTokenNode *tokens, MapCoverage *coverage, int nodeNums);
seed *cloneSeed(seed *src);
void freeSeed(seed *s);
void freeIndividual(seed *s);

SeedCorpus *corpusCreate(void);
void corpusFree(SeedCorpus *c);
seed *corpusAdmit(SeedCorpus *c, parsedTokenNode *tokens,
                  MapCoverage *coverage, int nodeNums);
void corpusRemove(SeedCorpus *c, seed *s);
void corpusRemoveKeep(SeedCorpus *c, seed *s);
size_t corpusNewEdgeCount(SeedCorpus *c, MapCoverage *coverage);
double corpusRareContribution(SeedCorpus *c, MapCoverage *coverage);
int exportCorpus(SeedCorpus *corpus, const char *dir);

void lineageBegin(void);
unsigned long lineageBeginFamily(unsigned long familyKey);
void lineageFinish(SeedCorpus *corpus);
unsigned long lineageCurrent(void);
unsigned long lineageOf(seed *member);
int lineageAssign(seed *member, unsigned long lineageId);
unsigned long lineageFamilyKey(unsigned long lineageId);

/* Process-wide SFD model used by the compatibility pathRelinking() entry
 * point.  Reset is useful between independent experiments in one process. */
void prSfdResetModel(void);
void prSfdGetStats(SFDStats *out);
void prSfdPrintStats(FILE *out);

#endif /* AFLMAE_PATH_RELINKING_H */
