// Test-only x86-64 glibc fixture: corrupt one dequeued descriptor and restore it before returning it.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <pipewire/pipewire.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static struct pw_buffer *(*dequeue)(struct pw_stream *);
static int (*queue)(struct pw_stream *, struct pw_buffer *);
static struct spa_data *injected;
static struct spa_data original;
static int stall;

static struct pw_buffer *fault_dequeue(struct pw_stream *stream)
{
    static unsigned frames;
    struct pw_buffer *b = dequeue(stream);
    if (stall && b) {
        queue(stream, b);
        return NULL;
    }
    if (!b || !b->buffer || !b->buffer->n_datas) return b;
    struct spa_data *data = b->buffer->datas;
    if ((data->type == SPA_DATA_MemPtr || data->type == SPA_DATA_MemFd) && data->chunk &&
        data->chunk->size && ++frames == 16) {
        original = *data;
        injected = data;
        data->type = SPA_DATA_DmaBuf;
        data->fd = -1;
        fprintf(stderr, "injected invalid DMA-BUF descriptor\n");
    }
    return b;
}

static int fault_queue(struct pw_stream *stream, struct pw_buffer *buffer)
{
    if (injected && buffer->buffer && buffer->buffer->datas == injected) {
        *injected = original;
        injected = NULL;
        stall = getenv("VV_TEST_PIPEWIRE_STALL") != NULL;
        fprintf(stderr, "returned original buffer before renegotiation\n");
    }
    return queue(stream, buffer);
}

void *dlsym(void *handle, const char *symbol)
{
    void *(*real_dlsym)(void *, const char *) = dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.2.5");
    void *result = real_dlsym(handle, symbol);
    if (result && strcmp(symbol, "pw_stream_dequeue_buffer") == 0) {
        dequeue = result;
        return fault_dequeue;
    }
    if (result && strcmp(symbol, "pw_stream_queue_buffer") == 0) {
        queue = result;
        return fault_queue;
    }
    return result;
}
