#pragma once
#include <stddef.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"

typedef void *StreamBufferHandle_t;
typedef struct { int dummy; } StaticStreamBuffer_t;

static inline StreamBufferHandle_t xStreamBufferCreate(size_t sz, size_t trig) { (void)sz;(void)trig; return (void*)1; }
static inline StreamBufferHandle_t xStreamBufferCreateWithCaps(size_t sz, size_t trig, uint32_t c) { (void)sz;(void)trig;(void)c; return (void*)1; }
static inline StreamBufferHandle_t xStreamBufferCreateStatic(size_t sz, size_t trig, uint8_t *buf, StaticStreamBuffer_t *ctl) { (void)sz;(void)trig;(void)buf;(void)ctl; return (void*)1; }
static inline void vStreamBufferDelete(StreamBufferHandle_t sb) { (void)sb; }
static inline void vStreamBufferDeleteWithCaps(StreamBufferHandle_t sb) { (void)sb; }
static inline size_t xStreamBufferSend(StreamBufferHandle_t sb, const void *data, size_t len, TickType_t t) { (void)sb;(void)data;(void)len;(void)t; return 0; }
static inline size_t xStreamBufferReceive(StreamBufferHandle_t sb, void *data, size_t len, TickType_t t) { (void)sb;(void)data;(void)len;(void)t; return 0; }
static inline BaseType_t xStreamBufferReset(StreamBufferHandle_t sb) { (void)sb; return pdPASS; }
static inline BaseType_t xStreamBufferIsEmpty(StreamBufferHandle_t sb) { (void)sb; return pdTRUE; }
static inline size_t xStreamBufferBytesAvailable(StreamBufferHandle_t sb) { (void)sb; return 0; }
static inline size_t xStreamBufferSpacesAvailable(StreamBufferHandle_t sb) { (void)sb; return 0; }
