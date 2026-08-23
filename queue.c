/*
 * queue.c — generic FIFO queue of fixed-size values.
 *
 * Elements are memcpy'd by elemSize (no pointer semantics), which suits the
 * BFS node lists used by the scanner's FSM construction and the parser's
 * trie walks. All operations tolerate a NULL queue as a no-op.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "queue.h"

/* Create an empty queue whose elements occupy elemSize bytes each. */
Queue* createQueue(size_t elemSize) {
    Queue* q = (Queue*)malloc(sizeof(Queue));
    if(q) {
        q->front = q->rear = NULL;
        q->size = 0;
        q->elemSize = elemSize;
    }
    return q;
}

/* Copy `value` (elemSize bytes) onto the tail of the queue. */
void enqueue(Queue* q, void* value) {
    if (!q || !value) return;

    queueNode* newNode = (queueNode*)malloc(sizeof(queueNode));
    if (!newNode) {
        printf("Memory allocation failed\n");
        return;
    }

    newNode->data = malloc(q->elemSize);
    if (!newNode->data) {
        free(newNode);
        printf("Memory allocation for data failed\n");
        return;
    }

    memcpy(newNode->data, value, q->elemSize);
    newNode->next = NULL;

    if (q->rear == NULL) {
        q->front = q->rear = newNode;
    } else {
        q->rear->next = newNode;
        q->rear = newNode;
    }
    q->size++;
}

/* Remove the head element and copy it into `result`; no-op when empty. */
void dequeue(Queue* q, void* result) {
    if (!q || !result || isQueueEmpty(q)) {
        return;
    }

    queueNode* temp = q->front;

    memcpy(result, temp->data, q->elemSize);

    q->front = q->front->next;
    if (q->front == NULL) {
        q->rear = NULL;
    }

    free(temp->data);
    free(temp);
    q->size--;
}

/* Release the queue and every buffered element. */
void destroyQueue(Queue* q) {
    if (!q) return;

    while (q->front != NULL) {
        queueNode *temp = q->front;
        q->front = q->front->next;
        free(temp->data);
        free(temp);
    }
    free(q);
}

/* 1 when the queue holds no elements (a NULL queue counts as empty). */
int isQueueEmpty(Queue* q) {
    if (!q) {
        printf("Queue pointer is NULL\n");
        return 1;
    }
    return (q->front == NULL);
}