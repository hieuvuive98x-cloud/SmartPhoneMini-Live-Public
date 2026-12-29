#pragma once
#include <stddef.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"

typedef void *RingbufHandle_t;
typedef enum { RINGBUF_TYPE_NOSPLIT = 0, RINGBUF_TYPE_ALLOWSPLIT, RINGBUF_TYPE_BYTEBUF } RingbufferType_t;
typedef struct { int dummy; } StaticRingbuffer_t;

static inline RingbufHandle_t xRingbufferCreate(size_t sz, RingbufferType_t t) { (void)sz;(void)t; return (void*)1; }
static inline RingbufHandle_t xRingbufferCreateWithCaps(size_t sz, RingbufferType_t t, uint32_t c) { (void)sz;(void)t;(void)c; return (void*)1; }
static inline RingbufHandle_t xRingbufferCreateStatic(size_t sz, RingbufferType_t t, uint8_t *buf, StaticRingbuffer_t *ctl) { (void)sz;(void)t;(void)buf;(void)ctl; return (void*)1; }
static inline void vRingbufferDelete(RingbufHandle_t r) { (void)r; }
static inline void vRingbufferDeleteWithCaps(RingbufHandle_t r) { (void)r; }
static inline BaseType_t xRingbufferSend(RingbufHandle_t r, const void *item, size_t sz, TickType_t t) { (void)r;(void)item;(void)sz;(void)t; return pdFALSE; }
static inline BaseType_t xRingbufferSendAcquire(RingbufHandle_t r, void **item, size_t sz, TickType_t t) { (void)r;(void)sz;(void)t; if(item)*item=NULL; return pdFALSE; }
static inline BaseType_t xRingbufferSendComplete(RingbufHandle_t r, void *item) { (void)r;(void)item; return pdFALSE; }
static inline void *xRingbufferReceive(RingbufHandle_t r, size_t *sz, TickType_t t) { (void)r;(void)t; if(sz)*sz=0; return NULL; }
static inline void *xRingbufferReceiveUpTo(RingbufHandle_t r, size_t *sz, TickType_t t, size_t max) { (void)r;(void)t;(void)max; if(sz)*sz=0; return NULL; }
static inline void vRingbufferReturnItem(RingbufHandle_t r, void *item) { (void)r;(void)item; }
static inline size_t xRingbufferGetCurFreeSize(RingbufHandle_t r) { (void)r; return 0; }
static inline size_t xRingbufferGetMaxItemSize(RingbufHandle_t r) { (void)r; return 0; }
