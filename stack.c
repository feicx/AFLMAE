/*
 * stack.c — generic LIFO stack of fixed-size values.
 *
 * Elements are memcpy'd by elemSize (no pointer semantics). copyStack()
 * preserves order by pouring through a temporary stack. All operations
 * tolerate a NULL stack as a no-op.
 */
// ---------- stack.c ----------
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "stack.h"

/* Deep copy with the same element order (two-pour technique). */
Stack* copyStack(Stack* s) {
    if (!s) return NULL;

    Stack* newStack = createStack(s->elemSize);
    if (!newStack) return NULL;

    if (isStackEmpty(s)) {
        return newStack;
    }

    Stack* tempStack = createStack(s->elemSize);
    if (!tempStack) {
        destroyStack(newStack);
        return NULL;
    }

    stackNode* current = s->top;
    while (current != NULL) {
        push(tempStack, current->data);
        current = current->next;
    }

    void* tempData = malloc(s->elemSize);
    if (!tempData) {
        destroyStack(newStack);
        destroyStack(tempStack);
        return NULL;
    }

    while (!isStackEmpty(tempStack)) {
        pop(tempStack, tempData);
        push(newStack, tempData);
    }

    free(tempData);
    destroyStack(tempStack);

    return newStack;
}

/* Create an empty stack whose elements occupy elemSize bytes each. */
Stack* createStack(size_t elemSize) {
    Stack* s = (Stack*)malloc(sizeof(Stack));
    if (s) {
        s->top = NULL;
        s->size = 0;
        s->elemSize = elemSize;
    }
    return s;
}

/* Copy `value` (elemSize bytes) onto the top of the stack. */
void push(Stack* s, void* value) {
    if (!s || !value) return;

    stackNode* newNode = (stackNode*)malloc(sizeof(stackNode));
    if (!newNode) {
        printf("Memory allocation failed\n");
        return;
    }

    newNode->data = malloc(s->elemSize);
    if (!newNode->data) {
        free(newNode);
        printf("Memory allocation for data failed\n");
        return;
    }

    memcpy(newNode->data, value, s->elemSize);
    newNode->next = s->top;
    s->top = newNode;
    s->size++;
}

/* Remove the top element and copy it into `result` (may be NULL to drop);
 * no-op when empty. */
void pop(Stack* s, void* result) {
    if (!s || !result || isStackEmpty(s)) {
        return;
    }

    stackNode* temp = s->top;
    if(result != NULL)
        memcpy(result, temp->data, s->elemSize);

    s->top = s->top->next;
    free(temp->data);
    free(temp);
    s->size--;
}

/* Borrowed pointer to the top element's data (NULL when empty); valid
 * until the next push/pop on this stack. */
void* peek(Stack* s) {
    if (!s || isStackEmpty(s)) {
        return NULL;
    }
    return s->top->data;
}

/* Release the stack and every buffered element. */
void destroyStack(Stack* s) {
    if (!s) return;

    while (s->top != NULL) {
        stackNode* temp = s->top;
        s->top = s->top->next;
        free(temp->data);
        free(temp);
    }
    free(s);
}

/* 1 when the stack holds no elements (a NULL stack counts as empty). */
int isStackEmpty(Stack* s) {
    if (!s) {
        printf("Stack pointer is NULL\n");
        return 1;
    }
    return (s->top == NULL);
}

/* Current number of elements (-1 for a NULL stack). */
int stackSize(Stack* s) {
    if (!s) {
        printf("Stack pointer is NULL\n");
        return -1;
    }
    return s->size;
}