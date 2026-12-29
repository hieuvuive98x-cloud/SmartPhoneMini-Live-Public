#pragma once
#include "freertos/FreeRTOS.h"

typedef void *QueueHandle_t;
QueueHandle_t xQueueCreate(UBaseType_t len, UBaseType_t item_sz);
QueueHandle_t xQueueCreateWithCaps(UBaseType_t len, UBaseType_t item_sz, uint32_t caps);
void vQueueDelete(QueueHandle_t q);
void vQueueDeleteWithCaps(QueueHandle_t q);
BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t ticks);
BaseType_t xQueueSendToBack(QueueHandle_t q, const void *item, TickType_t ticks);
BaseType_t xQueueSendToFront(QueueHandle_t q, const void *item, TickType_t ticks);
BaseType_t xQueueReset(QueueHandle_t q);
BaseType_t xQueueOverwrite(QueueHandle_t q, const void *item);
BaseType_t xQueueReceive(QueueHandle_t q, void *buf, TickType_t ticks);
UBaseType_t uxQueueMessagesWaiting(QueueHandle_t q);
