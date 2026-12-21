// tests/stubs/freertos/queue.h — 桩：最小环形缓冲队列（供 ec11 宿主机测试使用）
#pragma once
#include "FreeRTOS.h"
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

typedef struct stub_queue {
    uint8_t *buf;
    size_t   cap;
    size_t   item_size;
    size_t   head;
    size_t   tail;
    size_t   count;
} *QueueHandle_t;

static inline QueueHandle_t xQueueCreate(size_t uxQueueLength, size_t uxItemSize)
{
    if (uxQueueLength == 0 || uxItemSize == 0) return NULL;
    QueueHandle_t q = (QueueHandle_t)calloc(1, sizeof(*q));
    if (!q) return NULL;
    q->buf = (uint8_t *)calloc(uxQueueLength, uxItemSize);
    if (!q->buf) {
        free(q);
        return NULL;
    }
    q->cap = uxQueueLength;
    q->item_size = uxItemSize;
    return q;
}

static inline void vQueueDelete(QueueHandle_t q)
{
    if (!q) return;
    free(q->buf);
    free(q);
}

static inline BaseType_t xQueueSend(QueueHandle_t q, const void *pvItemToQueue, TickType_t xTicksToWait)
{
    (void)xTicksToWait;
    if (!q || !pvItemToQueue || q->count >= q->cap) return pdFALSE;
    memcpy(q->buf + q->tail * q->item_size, pvItemToQueue, q->item_size);
    q->tail = (q->tail + 1) % q->cap;
    q->count++;
    return pdTRUE;
}

static inline BaseType_t xQueueReceive(QueueHandle_t q, void *pvBuffer, TickType_t xTicksToWait)
{
    (void)xTicksToWait;
    if (!q || !pvBuffer || q->count == 0) return pdFALSE;
    memcpy(pvBuffer, q->buf + q->head * q->item_size, q->item_size);
    q->head = (q->head + 1) % q->cap;
    q->count--;
    return pdTRUE;
}
