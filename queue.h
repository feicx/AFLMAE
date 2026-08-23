#ifndef SRC_QUEUE_H
#define SRC_QUEUE_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct queueNode {
    void* data;
    struct queueNode* next;
} queueNode;

typedef struct Queue {
    queueNode* front;
    queueNode* rear;
    int size;
    size_t elemSize;
} Queue;

Queue* createQueue(size_t elemSize);
void enqueue(Queue* q, void* value);
void dequeue(Queue* q, void* result);
void destroyQueue(Queue* q);
int isQueueEmpty(Queue* q);

#endif // SRC_QUEUE_H