/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file heapstore_trace_query.c
 * @brief AgentRT 数据分区追踪查询域：谓词匹配、按 trace_id/时间范围收集
 *        与结果释放。自 heapstore_trace.c 拆出，保持单文件行数上限内。
 */

/* @owner: team-B */
#include "heapstore_trace.h"
#include "heapstore_trace_internal.h"

#include "platform.h"

#include "airy_memory.h"

#include <string.h>

/* 查询谓词与收集仪式的机制层：谓词为策略，收集为机制（锁由调用方管理）。 */
typedef bool (*span_pred_fn)(const heapstore_span_t *span, const void *ctx);

typedef struct span_time_ctx {
    uint64_t start_ns;
    uint64_t end_ns;
} span_time_ctx_t;

static bool span_match_trace(const heapstore_span_t *span, const void *ctx)
{
    return strcmp(span->trace_id, (const char *)ctx) == 0;
}

static bool span_match_time(const heapstore_span_t *span, const void *ctxp)
{
    const span_time_ctx_t *ctx = (const span_time_ctx_t *)ctxp;
    return span->start_time_ns >= ctx->start_ns && span->end_time_ns <= ctx->end_ns;
}

static heapstore_error_t spans_collect(span_pred_fn match, const void *ctx,
                                       heapstore_span_t **spans, size_t *count)
{
    size_t match_count = 0;
    for (size_t i = 0; i < g_trace_count; i++) {
        if (match(&g_trace_spans[i], ctx))
            match_count++;
    }

    if (match_count == 0) {
        *spans = NULL;
        *count = 0;
        return heapstore_ERR_NOT_FOUND;
    }

    heapstore_span_t *result = airy_malloc_array(match_count, sizeof(heapstore_span_t));
    if (!result) {
        *spans = NULL;
        *count = 0;
        return heapstore_ERR_OUT_OF_MEMORY;
    }

    size_t idx = 0;
    for (size_t i = 0; i < g_trace_count; i++) {
        if (!match(&g_trace_spans[i], ctx))
            continue;
        __builtin_memcpy(&result[idx], &g_trace_spans[i], sizeof(heapstore_span_t));
        /* 深拷贝 attributes：结果归调用方所有，free_spans 对称释放。 */
        result[idx].attributes = NULL;
        if (g_trace_spans[i].attributes) {
            result[idx].attributes = AIRY_STRDUP((const char *)g_trace_spans[i].attributes);
            if (!result[idx].attributes) {
                for (size_t j = 0; j < idx; j++)
                    AIRY_FREE(result[j].attributes);
                AIRY_FREE(result);
                *spans = NULL;
                *count = 0;
                return heapstore_ERR_OUT_OF_MEMORY;
            }
        }
        idx++;
    }

    *spans = result;
    *count = match_count;
    return heapstore_SUCCESS;
}

heapstore_error_t heapstore_trace_query_by_trace(const char *trace_id, heapstore_span_t **spans,
                                                 size_t *count)
{
    if (!g_trace_ready) {
        return heapstore_ERR_NOT_INITIALIZED;
    }

    if (!trace_id || !spans || !count) {
        return heapstore_ERR_INVALID_PARAM;
    }

    airy_mtx_lock(&g_trace_lock);
    heapstore_error_t st = spans_collect(span_match_trace, trace_id, spans, count);
    airy_mtx_unlock(&g_trace_lock);

    return st;
}

heapstore_error_t heapstore_trace_query_by_time_range(uint64_t start_time, uint64_t end_time,
                                                      heapstore_span_t **spans, size_t *count)
{
    if (!g_trace_ready) {
        return heapstore_ERR_NOT_INITIALIZED;
    }

    if (!spans || !count) {
        return heapstore_ERR_INVALID_PARAM;
    }

    const span_time_ctx_t ctx = { start_time, end_time };

    airy_mtx_lock(&g_trace_lock);
    heapstore_error_t st = spans_collect(span_match_time, &ctx, spans, count);
    airy_mtx_unlock(&g_trace_lock);

    return st;
}

void heapstore_trace_free_spans(heapstore_span_t *spans, size_t count)
{
    if (spans) {
        for (size_t i = 0; i < count; i++) {
            AIRY_FREE(spans[i].attributes);
            spans[i].attributes = NULL;
        }
        AIRY_FREE(spans);
    }
}
