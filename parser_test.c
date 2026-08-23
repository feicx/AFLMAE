/*
 * parser_test.c — unit-test helpers for the parser layer.
 *
 * Debug/dump utilities that visualize the structures built by the parser:
 * token-path tries and token path sets (verbose and ASCII tree forms), and
 * parsed token trees (printed to stdout, or flattened into a seed file with
 * the discarded separators recovered between consecutive tokens). This file
 * has no main() and is compiled into the test harness.
 */

#include<stdio.h>
#include<stdlib.h>

#include "constant.h"
#include "scanner.h"
#include "parser.h"

static void printTrieIndent(int depth){
    for(int i = 0; i < depth; i++){
        printf("  ");
    }
}

static void printTokenPathType(tokenPathType *type, int depth){
    if(!type){
        printf("NULL");
        return;
    }

    if(type->kind == 1){
        if(type->tokenType){
            printf("TOKEN: %s (id: %d, multiple: %d)", type->tokenType->identify, type->tokenType->id, type->multiple);
        } else {
            printf("TOKEN: NULL");
        }
    } else if(type->kind == 2){
        if(type->nestedTokenType){
            printf("SET: %s (id: %d, multiple: %d)", type->nestedTokenType->identify, type->nestedTokenType->id, type->multiple);
        } else {
            printf("SET: NULL");
        }
    } else {
        printf("UNKNOWN kind: %d", type->kind);
    }
}

void printTokenPathTrieRecursive(tokenPathTrie *node, int depth, int pathIndex){
    if(!node){
        printTrieIndent(depth);
        printf("NULL\n");
        return;
    }

    printTrieIndent(depth);
    printf("|- TrieNode [id: %d, depth: %d, minDepth: %d]\n",
           node->id, depth, node->minDepth);

    printTrieIndent(depth + 1);
    printf("|  Type: ");
    printTokenPathType(node->Node, 0);
    printf("\n");

    printTrieIndent(depth + 1);
    printf("|  TerminatePath: ");
    if(node->terminatePath){
        printf("Yes (pathIndex: %d, set: %s)\n",
               node->terminatePath->tokenPathIndex,
               node->terminatePath->father ? node->terminatePath->father->identify : "NULL");
    } else {
        printf("No\n");
    }

    printTrieIndent(depth + 1);
    printf("|  Father: ");
    if(node->father){
        printf("id=%d", node->father->id);
    } else {
        printf("NULL (root)");
    }
    printf("\n");

    int sonCount = 0;
    struct tokenPathTrieSonNode *son = node->sons;
    while(son){
        sonCount++;
        son = son->next;
    }

    printTrieIndent(depth + 1);
    printf("|  Sons: %d\n", sonCount);

    if(node->sons){
        son = node->sons;
        int sonIndex = 0;

        printTrieIndent(depth + 1);
        printf("|  \n");

        while(son){
            printTrieIndent(depth + 1);
            if(sonIndex == sonCount - 1){
                printf("--- ");
            } else {
                printf("|-- ");
            }
            printf("Son[%d] -> ", sonIndex);

            if(son->destination){
                printf("Node id=%d: ", son->destination->id);
                printTokenPathType(son->destination->Node, 0);
            } else {
                printf("NULL");
            }
            printf("\n");

            printTokenPathTrieRecursive(son->destination, depth + 2, pathIndex * 10 + sonIndex);

            son = son->next;
            sonIndex++;
        }
    }

    printTrieIndent(depth);
    printf("\n");
}

void printTokenPathSetTrie(tokenPathSet *set, int setIndex){
    if(!set){
        printf("TokenPathSet [%d]: NULL\n", setIndex);
        return;
    }

    printf("\n");
    printf("=================================================================\n");
    printf("TokenPathSet [%d]: %s\n", setIndex, set->identify);
    printf("ID: %d, isFirstLayer: %d, tokenPathsNum: %d, minLength: %d, minLengthPath: %d\n",
           set->id, set->isFirstLayer, set->tokenPathsNum, set->minLength, set->minPathIndex);
    printf("Trie root address: %p\n", (void*)set->trie);
    printf("=================================================================\n");

    if(set->trie){
        printf("Trie Structure:\n");
        printTokenPathTrieRecursive(set->trie, 0, 0);
    } else {
        printf("Trie is NULL\n");
    }

    // 打印所有路径
    printf("\nAll paths in this set (%d paths):\n", set->tokenPathsNum);
    for(int j = 0; j < set->tokenPathsNum; j++){
        printf("  Path[%d]: index=%d, num=%d, minLength=%d\n",
               j, set->tokenPathArr[j].tokenPathIndex,
               set->tokenPathArr[j].num,
               set->tokenPathArr[j].minLength);

        for(int k = 0; k < set->tokenPathArr[j].num; k++){
            printf("    [%d] ", k);
            printTokenPathType(&set->tokenPathArr[j].tokenArr[k], 0);
            printf("\n");
        }
    }
    printf("\n");
}

void printAllTokenPathSetTrie(){
    if(!tokenPathSetArr || tokenPathSetsNum <= 0){
        printf("No tokenPathSet data loaded\n");
        return;
    }

    printf("\n");
    printf("================================================================\n");
    printf("              ALL TOKEN PATH SET TRIE STRUCTURES                \n");
    printf("================================================================\n");
    printf("Total tokenPathSets: %d\n", tokenPathSetsNum);

    for(int i = 0; i < tokenPathSetsNum; i++){
        printTokenPathSetTrie(&tokenPathSetArr[i], i);
    }

    printf("================================================================\n");
    printf("                          END OF REPORT                          \n");
    printf("================================================================\n");
}

void printTokenPathTrieASCII(tokenPathTrie *node, int depth, int isLast){
    if(!node) return;

    for(int i = 0; i < depth - 1; i++){
        printf("|   ");
    }

    if(depth > 0){
        if(isLast){
            printf("--- ");
        } else {
            printf("|-- ");
        }
    }

    printf("[%d] ", node->id);

    if(node->Node){
        if(node->Node->kind == 1){
            printf("🔤 ");
            if(node->Node->tokenType){
                printf("%s", node->Node->tokenType->identify);
            } else {
                printf("NULL");
            }
        } else {
            printf("📁 ");
            if(node->Node->nestedTokenType){
                printf("%s", node->Node->nestedTokenType->identify);
            } else {
                printf("NULL");
            }
        }
    } else {
        printf(" ROOT");
    }

    if(node->terminatePath){
        printf(" Yes");
    }

    printf(" (md:%d)", node->minDepth);
    printf("\n");

    int sonCount = 0;
    struct tokenPathTrieSonNode *son = node->sons;
    while(son){
        sonCount++;
        son = son->next;
    }

    son = node->sons;
    int index = 0;
    while(son){
        printTokenPathTrieASCII(son->destination, depth + 1, index == sonCount - 1);
        son = son->next;
        index++;
    }
}

void printParsedTokenTree(parsedTokenNode *root){
    if (!root){
        printf("Empty tree\n");
        return;
    }

    printf("\n=== Parsed Token Tree ===\n");

    struct SimpleStack {
        parsedTokenNode *node;
        int depth;
        struct SimpleStack *next;
    } *stack = NULL;

    struct SimpleStack *newNode = malloc(sizeof(struct SimpleStack));
    newNode->node = root;
    newNode->depth = 0;
    newNode->next = stack;
    stack = newNode;

    while (stack){
        struct SimpleStack *current = stack;
        stack = stack->next;

        parsedTokenNode *node = current->node;
        int depth = current->depth;
        free(current);

        for (int i = 0; i < depth; i++){
            printf("  ");
        }

        printf("|- ");

        if (node->type){
            if (node->type->kind == 1){
                if (node->token){
                    printf("TOKEN: \"%s\"", node->token);
                } else {
                    printf("TOKEN: [NULL]");
                }

                if (node->type->tokenType){
                    printf(" (%s)", node->type->tokenType->identify);
                }

            } else if (node->type->kind == 2){
                printf("SET: ");
                if (node->type->nestedTokenType){
                    printf("%s", node->type->nestedTokenType->identify);
                } else {
                    printf("[NULL_SET]");
                }
            }
        } else {
            printf("[NO_TYPE]");
        }

        if(node->type->nestedTokenPath == NULL)
            printf(" [id: %d, layer:%d, size:%d, depth:%d, itemsNum: %d]",
                   node->id, node->layer, node->size, node->depth, node->itemsNum);
        else
            printf(" [id: %d, layer:%d, size:%d, depth:%d, itemsNum: %d, token: %s(%d), path: %d]",
                   node->id, node->layer, node->size, node->depth, node->itemsNum, node->type->nestedTokenPath->father->identify, node->type->nestedTokenPath->father->id, node->type->nestedTokenPath->tokenPathIndex);
        printf("\n");

        if (node->nextLayer){
            parsedTokenNode *children[100];
            int childCount = 0;

            parsedTokenNode *child = node->nextLayer;
            while (child && childCount < 100){
                children[childCount++] = child;
                child = child->nextNode;
            }

            for (int i = childCount - 1; i >= 0; i--){
                struct SimpleStack *newChild = malloc(sizeof(struct SimpleStack));
                newChild->node = children[i];
                newChild->depth = depth + 1;
                newChild->next = stack;
                stack = newChild;
            }
        }
    }

    printf("=== End of Tree ===\n\n");
}

void printParsedTokenTreeToSeedFile(parsedTokenNode *root, char *filePath){
    if (!root){
        printf("Empty tree\n");
        return;
    }
    FILE *fout = fopen(filePath, "w");
    if(fout == NULL)
        return;

    struct SimpleStack {
        parsedTokenNode *node;
        int depth;
        struct SimpleStack *next;
    } *stack = NULL;

    struct SimpleStack *newNode = malloc(sizeof(struct SimpleStack));
    newNode->node = root;
    newNode->depth = 0;
    newNode->next = stack;
    stack = newNode;
    char *lastToken = NULL;

    while (stack){
        struct SimpleStack *current = stack;
        stack = stack->next;

        parsedTokenNode *node = current->node;
        int depth = current->depth;
        free(current);

        /*for (int i = 0; i < depth; i++){
            printf("  ");
        }

        printf("|- ");*/

        if (node->type){
            if (node->type->kind == 1){
                if (node->token){
                    if(lastToken){
                        char *spt = findDiscardedTokenSeparator(lastToken, node->token);
                        if(spt)
                            fputs(spt, fout);
                    }
                    lastToken = node->token;
                    fputs(node->token, fout);
                    //printf("TOKEN: \"%s\"", node->token);
                } /*else {
                    //printf("TOKEN: [NULL]");
                }

                if (node->type->tokenType){
                    //printf(" (%s)", node->type->tokenType->identify);
                }

            } else if (node->type->kind == 2){
                //printf("SET: ");
                if (node->type->nestedTokenType){
                   // printf("%s", node->type->nestedTokenType->identify);
                } else {
                    //printf("[NULL_SET]");
                }*/
            }
        } else {
            //printf("[NO_TYPE]");
        }

        /*if(node->type->nestedTokenPath == NULL)
            printf(" [id: %d, layer:%d, size:%d, depth:%d, itemsNum: %d]",
                   node->id, node->layer, node->size, node->depth, node->itemsNum);
        else
            printf(" [id: %d, layer:%d, size:%d, depth:%d, itemsNum: %d, token: %s(%d), path: %d]",
                   node->id, node->layer, node->size, node->depth, node->itemsNum, node->type->nestedTokenPath->father->identify, node->type->nestedTokenPath->father->id, node->type->nestedTokenPath->tokenPathIndex);
        printf("\n");*/

        if (node->nextLayer){
            parsedTokenNode *children[100];
            int childCount = 0;

            parsedTokenNode *child = node->nextLayer;
            while (child && childCount < 100){
                children[childCount++] = child;
                child = child->nextNode;
            }

            for (int i = childCount - 1; i >= 0; i--){
                struct SimpleStack *newChild = malloc(sizeof(struct SimpleStack));
                newChild->node = children[i];
                newChild->depth = depth + 1;
                newChild->next = stack;
                stack = newChild;
            }
        }
    }
    fclose(fout);
    //printf("=== End of Tree ===\n\n");
}

void printParsedTokenNode(parsedTokenNode *node){
    if (!node){
        printf("[NULL]\n");
        return;
    }

    if (node->type){
        if (node->type->kind == 1){
            printf("TOKEN{");
            if (node->token){
                printf("\"%s\"", node->token);
            }

            if (node->type->tokenType){
                printf(" [%s]", node->type->tokenType->identify);
            }

            printf("}");
        } else if (node->type->kind == 2){
            printf("SET{");
            if (node->type->nestedTokenType){
                printf("%s", node->type->nestedTokenType->identify);
            } else {
                printf("[NULL]");
            }
            printf("}");
        }
    } else {
        printf("[NO_TYPE]");
    }

    printf("(L:%d,S:%d,D:%d)", node->layer, node->size, node->depth);
}