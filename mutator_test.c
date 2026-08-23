/*
 * mutator_test.c — validation harness for the sensitivity pre-filter.
 *
 * validateSensitivity() cross-checks mutator_sensitivity's per-token
 * beneficial-edit bitmaps against the ground-truth GSD: for each single
 * edit produced by the scanner's getTokenNeighborhood() it records whether
 * the bitmap accepts the edit and whether the full parsedTokenDistance
 * actually improves, then reports mismatches, bound violations, and
 * acceptance counters on stderr.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "scanner.h"
#include "parser.h"
#include "mutator.h"
#include "queue.h"

#define OP_DELETE  0
#define OP_INSERT  1
#define OP_REPLACE 2

#ifndef SENS_VALIDATION_MAX_TOKENS
    #define SENS_VALIDATION_MAX_TOKENS 8
#endif

#ifndef SENS_VALIDATION_MAX_CANDIDATES_PER_TOKEN
    #define SENS_VALIDATION_MAX_CANDIDATES_PER_TOKEN 64
#endif

parsedTokenNode *valNode;
parsedTokenNode *valInitTokens;
parsedTokenNode *valGuideTokens;
int valD0;
int valTkLen;
unsigned char *valDelBen;
unsigned char *valRepBen;
unsigned char *valInsBen;
bool valStructural;
long valTotal, valSensAccept, valGsdAccept, valMismatch, valBoundViolation;
int valTokenCandidates, valValidatedTokens;
bool valCandidateLimitHit, valTokenLimitHit;

void valCallback(char *str, int opKind, int opPos, int opByte){
    if(SENS_VALIDATION_MAX_CANDIDATES_PER_TOKEN > 0 &&
       valTokenCandidates >= SENS_VALIDATION_MAX_CANDIDATES_PER_TOKEN){
        valCandidateLimitHit = 1;
        free(str);
        stopTokenNeighborhood();
        return;
    }
    valTokenCandidates++;
    valTotal++;
    bool sensAccept = 0;
    if(opKind == OP_DELETE){
        if(valStructural || (opPos >= 0 && opPos < valTkLen && valDelBen[opPos]))
            sensAccept = 1;
    } else if(opKind == OP_INSERT){
        if(opByte >= 0 && opByte < 256 &&
           opPos >= 0 && opPos <= valTkLen &&
           valInsBen[(size_t)opPos * 256 + opByte])
            sensAccept = 1;
    } else if(opKind == OP_REPLACE){
        if(opByte >= 0 && opByte < 256 &&
           opPos >= 0 && opPos < valTkLen &&
           valRepBen[(size_t)opPos * 256 + opByte])
            sensAccept = 1;
    }
    if(sensAccept)
        valSensAccept++;

    char *originToken = valNode->token;
    int originSize = valNode->size;
    valNode->token = str;
    int strSize = (int)strlen(str);
    updateUpperSize(valNode, strSize - originSize);
    int dist = parsedTokenDistance(valInitTokens, valGuideTokens, NULL, NULL);
    valNode->token = originToken;
    updateUpperSize(valNode, originSize - strSize);

    bool gsdAccept = (dist == valD0 - 1);
    if(gsdAccept) valGsdAccept++;

    int diff = dist - valD0;
    if(diff < 0)
        diff = -diff;
    if(diff > 1)
        valBoundViolation++;

    if(sensAccept != gsdAccept){
        valMismatch++;
        if(valMismatch <= 20){
            fprintf(stderr, "[VAL MISMATCH] kind=%d pos=%d byte=%d sens=%d gsd=%d dist=%d D0=%d tklen=%d",
                    opKind, opPos, opByte, sensAccept, gsdAccept, dist, valD0, valTkLen);
            if(valNode->token) fprintf(stderr, " tok='%s'", valNode->token);
            fprintf(stderr, "\n");
            mutatorSensitivityDebugLeaf(valNode->id);
        }
    }
    free(str);
}

void validateSensitivity(parsedTokenNode *initParsedTokens, parsedTokenNode *guideParsedTokens){
    valInitTokens = initParsedTokens;
    valGuideTokens = guideParsedTokens;
    int D0 = parsedTokenDistance(initParsedTokens, guideParsedTokens, NULL, NULL);
    mutatorSensitivityBuild(initParsedTokens, guideParsedTokens, 1);

    valTotal = valSensAccept = valGsdAccept = valMismatch = valBoundViolation = 0;
    valTokenCandidates = valValidatedTokens = 0;
    valCandidateLimitHit = valTokenLimitHit = 0;

    MutatorSensitivityStats stats;
    mutatorSensitivityGetStats(&stats);
    if(!mutatorSensitivityContextValid(D0)){
        fprintf(stderr,
                "[VAL] Context invalid: built=%d valid=%d D0=%d expected=%d\n",
                (int)stats.built, (int)stats.valid, stats.distance, D0);
        mutatorSensitivityFree();
        return;
    }
    valD0 = D0;
    fprintf(stderr,
            "[VAL CTX] leaves=%d withPartners=%d structural=%d maxId=%d\n",
            stats.leafCount, stats.withPartners,
            stats.structural, stats.maxId);
    Queue *queue = createQueue(sizeof(parsedTokenNode*));
    enqueue(queue, &initParsedTokens);
    while(!isQueueEmpty(queue)){
        parsedTokenNode *node;
        dequeue(queue, &node);
        if(node->nextLayer) enqueue(queue, &node->nextLayer);
        if(node->nextNode) enqueue(queue, &node->nextNode);
        if(node->type && node->type->kind == 1 && node->type->tokenType &&
           node->type->tokenType->effective == 1 && node->token){
            if(SENS_VALIDATION_MAX_TOKENS > 0 &&
               valValidatedTokens >= SENS_VALIDATION_MAX_TOKENS){
                valTokenLimitHit = 1;
                break;
            }
            int tkLen = (int)strlen(node->token);
            if(tkLen == 0) continue;
            valValidatedTokens++;
            valTokenCandidates = 0;
            valNode = node;
            valTkLen = tkLen;
            valDelBen = (unsigned char*)calloc((size_t)tkLen, 1);
            valRepBen = (unsigned char*)calloc((size_t)tkLen * 256, 1);
            valInsBen = (unsigned char*)calloc(((size_t)tkLen + 1) * 256, 1);
            if(valDelBen == NULL || valRepBen == NULL || valInsBen == NULL){
                free(valDelBen); free(valRepBen); free(valInsBen);
                valDelBen = valRepBen = valInsBen = NULL;
                fprintf(stderr, "[VAL] TOKEN bitmap allocation failed\n");
                break;
            }
            valStructural = 0;
            bool outStruct = 0;
            bool computed = mutatorSensitivityComputeBeneficial(node->id, valDelBen, valRepBen, valInsBen, tkLen, &outStruct);
            if(!computed){
                free(valDelBen); free(valRepBen); free(valInsBen);
                valDelBen = valRepBen = valInsBen = NULL;
                fprintf(stderr, "[VAL] TOKEN sensitivity allocation failed\n");
                break;
            }
            valStructural = outStruct;
            getTokenNeighborhood(node->token, valCallback);
            free(valDelBen);
            free(valRepBen);
            free(valInsBen);
        }
    }
    destroyQueue(queue);

    fprintf(stderr,
            "[VAL] D0=%d sampledTokens=%d total=%ld sensAccept=%ld "
            "gsdAccept=%ld mismatch=%ld boundViolation=%ld "
            "tokenLimit=%d candidateLimit=%d\n",
            D0, valValidatedTokens, valTotal, valSensAccept, valGsdAccept,
            valMismatch, valBoundViolation,
            (int)valTokenLimitHit, (int)valCandidateLimitHit);
    mutatorSensitivityFree();
}