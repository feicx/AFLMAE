// ---------- stack.h ----------
#ifndef SRC_STACK_H
#define SRC_STACK_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct stackNode {
    void* data;
    struct stackNode* next;
} stackNode;

typedef struct Stack {
    stackNode* top;
    int size;
    size_t elemSize;
} Stack;

Stack* createStack(size_t elemSize);
void push(Stack* s, void* value);
void pop(Stack* s, void* result);
void destroyStack(Stack* s);
int isStackEmpty(Stack* s);
Stack* copyStack(Stack* s);
void* peek(Stack* s);
int stackSize(Stack* s);

#endif // SRC_STACK_H