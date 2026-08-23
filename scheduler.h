#ifndef SRC_SCHEDULER_H
#define SRC_SCHEDULER_H

/*
 * scheduler.h / scheduler.c
 *
 * Generation-based Master-Apprentice Evolution scheduler.
 *
 *   - one Pair executes exactly PR(A,M), never the reverse direction;
 *   - only PathSet's final R_Q can enter the next teacher candidate set;
 *   - M/A remain fixed for P complete population-pair rounds;
 *   - Q admits live new-edge candidates immediately and applies apprentice
 *     tabu in completed Pair-PR units (MU);
 *   - Bridge stores bounded, non-selected final R_Q seeds only;
 *   - Generator directly aligns missing apprentices and is not a seed pool.
 *
 * Grammar/semantic structure is a directional Link(A <- M) feasibility and
 * PR-cost signal.  Coverage rarity and DiPri-style behavior isolation drive
 * teacher/apprentice potential and Pareto matching.
 */

#include <stdio.h>
#include "mutator.h"

typedef struct Scheduler Scheduler;

/* Create a scheduler over an initialized corpus. Registers all existing
 * corpus seeds. Returns NULL on allocation failure. */
Scheduler *schedCreate(SeedCorpus *corpus);

/* Release scheduler-owned objects (Bridge, generator temp set, tables).
 * Corpus seeds stay owned by the corpus. Safe to call twice. */
void schedFree(Scheduler *s);

/* Cooperative timeout flag (set by the main time callback). */
int  schedTimeUp(void);
void schedNotifyTimeUp(void);

/* Wall-clock callback invoked by Path Relinking; returns non-zero to stop. */
void schedSetTimeCheck(Scheduler *s, int (*checkTime)(void));

/* Execute one complete population Pair round, rebuilding groups only after
 * P such rounds. Returns the number of completed Pair PRs. */
int  schedRunRound(Scheduler *s);

/* Total completed directed Pair PRs (also the MU tabu clock). */
long schedQuantumCount(Scheduler *s);

#endif /* SRC_SCHEDULER_H */
