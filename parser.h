#ifndef SRC_PARSER_H
#define SRC_PARSER_H

#include "rb_tree.h"
#include "constant.h"

typedef struct parsedTokenNode parsedTokenNode;
typedef struct tokenPathType tokenPathType;
typedef struct tokenPathSet tokenPathSet;
typedef struct tokenPath tokenPath;
typedef struct tokenPathTrie tokenPathTrie;
typedef struct tokenTypeNode tokenTypeNode;
typedef struct tokenNode token;

struct tokenPathType{
    int kind, multiple;
    tokenTypeNode *tokenType;
    tokenPathSet *nestedTokenType;
    tokenPath *nestedTokenPath;
};

struct parsedTokenNode{
    char *token;
    int layer, size, depth, id, itemsNum;
    parsedTokenNode *nextLayer, *lastLayer;
    parsedTokenNode *nextNode, *lastNode;
    tokenPathType *type;
};

struct tokenPathSet{
    int id, isFirstLayer, tokenPathsNum, minLength, minPathIndex;
    char identify[TOKEN_IDENTIFY_LENGTH];
    tokenPath *tokenPathArr;
    tokenPathTrie *trie;
};

struct tokenPathTrieSonNode{
    tokenPathTrie *destination;
    struct tokenPathTrieSonNode *next;
};

struct tokenPathTrie{
    int id, minDepth;
    tokenPath *terminatePath;
    tokenPathType *Node;
    tokenPathTrie *father;
    struct tokenPathTrieSonNode *sons;
    void *dispatch;  // Step 4: trie dispatch index (internal)
};

struct tokenPath{
    tokenPathSet *father;
    int tokenPathIndex;
    int minLength, num;
    tokenPathType *tokenArr;
};

struct tokenPathSetSolver{
    int id;
    rbTreeManager_t *tokenPathPre;
    int tokenPathPreNum, includeItSelf;
    int solved;
};

int updateRelativeDepth(parsedTokenNode *ref);
void updateRelativeLevel(parsedTokenNode *ref);
void freeParsedTokenNode(parsedTokenNode *ref);
parsedTokenNode* addParsedTokenNodeByToken(parsedTokenNode *ref, token *token);
void addParsedTokenNodeByNode(parsedTokenNode *ref, parsedTokenNode *tokenSet);
parsedTokenNode* combineParsedTokenNodes(parsedTokenNode *head, tokenPathSet *tokenPathSetType);
parsedTokenNode* addParsedTokenNodeByTokenSet(parsedTokenNode *ref, tokenPathSet *tokenSet);
void setParsedTokenNodeIds(parsedTokenNode *node, int *nextId);
bool isParsedTokenSameType(parsedTokenNode *a, parsedTokenNode *b);
parsedTokenNode* copyParsedTokenTree(parsedTokenNode *src);
void copyParsedTokenTreeLevelProcess(parsedTokenNode *node);
parsedTokenNode* parser(token *token_arr, int token_num);
int setParsedTokenItemNums(parsedTokenNode *node);
bool isTypeEqual(tokenPathType *a, tokenPathType *b);

int parsedTokenDistance(parsedTokenNode *n1, parsedTokenNode *n2, int (*getStoredDistance)(int, int), void (*storeDistance)(int, int, int));
int editDistance(char* word1, char* word2);

void parallelSelfNesting(parsedTokenNode *root);
void printParsedTokenTree(parsedTokenNode *root);
void printParsedTokenNode(parsedTokenNode *node);
void printTokenPathSetTrie(tokenPathSet *set, int setIndex);
void printTokenPathTrieRecursive(tokenPathTrie *node, int depth, int pathIndex);
void printParsedTokenTreeToSeedFile(parsedTokenNode *root, char *filePath);

int readTokenSet(const char *location, void (*errorFunc)(char *, bool));
void parserErrorProcess(char *str, bool end);

void printAllTokenPathSetTrie();


extern tokenPathSet *tokenPathSetArr;
extern int tokenPathSetsNum;
#endif //SRC_PARSER_H
