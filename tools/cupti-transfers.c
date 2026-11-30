#include <cupti.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct CopyStats {
    _Atomic unsigned long long count;
    _Atomic unsigned long long bytes;
} CopyStats;

static CopyStats copies[256];
static _Atomic unsigned long long kernels, memsets, dropped;
static _Atomic unsigned errors;
static uint64_t startNs;

static void CUPTIAPI allocate(uint8_t **buffer, size_t *size, size_t *max_records)
{
    *size = 1 << 20;
    *buffer = malloc(*size);
    if (!*buffer) *size = 0;
    *max_records = 0;
}

static void CUPTIAPI complete(CUcontext context, uint32_t stream, uint8_t *buffer, size_t size, size_t used)
{
    (void)size;
    CUpti_Activity *record = NULL;
    CUptiResult rc = CUPTI_SUCCESS;
    if (used) {
        while ((rc = cuptiActivityGetNextRecord(buffer, used, &record)) == CUPTI_SUCCESS) {
            if (record->kind == CUPTI_ACTIVITY_KIND_MEMCPY) {
                const CUpti_ActivityMemcpy7 *copy = (const CUpti_ActivityMemcpy7 *)record;
                fprintf(stderr, "CUPTI copy detail: kind=%u bytes=%llu startMs=%.3f ctx=%u correlation=%u\n",
                        copy->copyKind, (unsigned long long)copy->bytes, (copy->start - startNs) / 1e6,
                        copy->contextId, copy->correlationId);
                ++copies[copy->copyKind].count;
                copies[copy->copyKind].bytes += copy->bytes;
            } else if (record->kind == CUPTI_ACTIVITY_KIND_DRIVER) {
                const CUpti_ActivityAPI *api = (const CUpti_ActivityAPI *)record;
                const char *name = NULL;
                cuptiGetCallbackName(CUPTI_CB_DOMAIN_DRIVER_API, api->cbid, &name);
                if (name && strstr(name, "Memcpy"))
                    fprintf(stderr, "CUPTI driver copy: %s startMs=%.3f correlation=%u\n",
                            name, (api->start - startNs) / 1e6, api->correlationId);
            } else if (record->kind == CUPTI_ACTIVITY_KIND_CONCURRENT_KERNEL) {
                ++kernels;
            } else if (record->kind == CUPTI_ACTIVITY_KIND_MEMSET) {
                ++memsets;
            }
        }
        if (rc != CUPTI_ERROR_MAX_LIMIT_REACHED) ++errors;
    }
    size_t lost = 0;
    if (cuptiActivityGetNumDroppedRecords(context, stream, &lost) == CUPTI_SUCCESS) dropped += lost;
    else ++errors;
    free(buffer);
}

static void finish(void)
{
    CUptiResult rc = cuptiActivityFlushAll(CUPTI_ACTIVITY_FLAG_FLUSH_FORCED);
    for (unsigned i = 0; i < 256; ++i) {
        if (copies[i].count) {
            fprintf(stderr, "CUPTI memcpy kind=%u count=%llu bytes=%llu\n",
                    i, copies[i].count, copies[i].bytes);
        }
    }
    fprintf(stderr, "CUPTI totals: kernels=%llu memsets=%llu dropped=%llu errors=%u flush=%d\n",
            kernels, memsets, dropped, errors, rc);
}

__attribute__((constructor)) static void start(void)
{
    CUptiResult rc = cuptiGetTimestamp(&startNs);
    if (!rc) rc = cuptiActivityRegisterCallbacks(allocate, complete);
    if (!rc) rc = cuptiActivityEnable(CUPTI_ACTIVITY_KIND_MEMCPY);
    if (!rc) rc = cuptiActivityEnable(CUPTI_ACTIVITY_KIND_CONCURRENT_KERNEL);
    if (!rc) rc = cuptiActivityEnable(CUPTI_ACTIVITY_KIND_MEMSET);
    if (!rc) rc = cuptiActivityEnable(CUPTI_ACTIVITY_KIND_DRIVER);
    if (!rc) atexit(finish);
    fprintf(stderr, "CUPTI init=%d\n", rc);
}
