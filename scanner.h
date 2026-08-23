#ifndef SRC_SCANNER_H
#define SRC_SCANNER_H

#include "constant.h"

typedef struct tokenNode{
    char *value, *tokenIdentify;
    int line, column, size, token_id, token_type;
} token;

typedef struct tokenTypeNode{
    int id;
    int effective;
    char identify[TOKEN_IDENTIFY_LENGTH];
    struct tokenTypeNode *next;
    int minLength;
    char *minToken;
    char **keywords;
    int keywordsCount;
} tokenTypeNode;

tokenTypeNode* findTokenType(char *identify);
void readToken(const char *location, void (*errorFunc)(char *, bool));
void readFSM(const char *location, void (*errorFunc)(char *, bool));
int scanner(char *location, token **tokenArr, void (*errorFunc)(char *, bool));
void getTokenNeighborhood(char *token, void(*callFunc)(char *, int, int, int));
/* Operation kinds passed to callback: 0=delete, 1=insert, 2=replace */
void stopTokenNeighborhood();
char* generateRandomToken(tokenTypeNode *type);
/* Resolve a safe lexer boundary. On success returns 1 and stores either a
 * malloc-ed discarded separator or NULL when the tokens may be adjacent.
 * Returns 0 when the boundary cannot preserve two distinct tokens. */
int resolveDiscardedTokenSeparator(const char *token1, const char *token2,
                                   char **separator);
char *findDiscardedTokenSeparator(const char *token1, const char *token2);

void fsmErrorProcess(char *str, bool end);
int isSingleToken(char *str);
/* Resolve one complete token text to its exact Scanner token class. */
tokenTypeNode *resolveSingleTokenType(const char *str);
extern tokenTypeNode *tokenTypes;

#endif //SRC_SCANNER_H
