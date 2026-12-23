// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file heapstore_trace.c
 * @brief AgentRT data partition trace storage implementation.
 *        查询域（谓词匹配、按 trace_id/时间范围收集与结果释放）在
 *        heapstore_trace_query.c；共享运行态契约见 heapstore_trace_internal.h。
 */

// @owner: team-B
#include "heapstore_trace.h"
#include "heapstore_trace_internal.h"

#include "platform.h"
#include "private.h"
#include "utils.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef _WIN32
#include <unistd.h>
#else
#include <io.h>
#endif

#include "airy_memory.h"

#define heapstore_TRACE_MAX_PATH 512
#define heapstore_TRACE_MAX_SPANS 10000
#define heapstore_TRACE_BATCH_SIZE 100

bool g_trace_ready = false;
static char s_trace_path[heapstore_TRACE_MAX_PATH] = {0};
airy_mtx_t g_trace_lock = {0};
static airy_mtx_t s_flush_lock = {0};
heapstore_span_t *g_trace_spans = NULL;
size_t g_trace_count = 0;
static heapstore_trace_exporter_config_t s_exporter_config = {0};

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-truncation"
heapstore_error_t heapstore_trace_init(void)
{
    if (g_trace_ready) {
        return heapstore_SUCCESS;
    }

    airy_mtx_init(&g_trace_lock);
    airy_mtx_init(&s_flush_lock);

    char base_path[heapstore_TRACE_MAX_PATH];
    snprintf(base_path, sizeof(base_path), "%s/traces", heapstore_get_root());
    AIRY_STRNCPY_TERM(s_trace_path, base_path, sizeof(s_trace_path));

    heapstore_dir_ensure(s_trace_path);

    char spans_path[heapstore_TRACE_MAX_PATH];
    snprintf(spans_path, sizeof(spans_path), "%s/spans", s_trace_path);
    heapstore_dir_ensure(spans_path);

    g_trace_spans =
        (heapstore_span_t *)AIRY_CALLOC(heapstore_TRACE_MAX_SPANS, sizeof(heapstore_span_t));
    if (!g_trace_spans) {
        return heapstore_ERR_OUT_OF_MEMORY;
    }
    g_trace_count = 0;

    __builtin_memset(&s_exporter_config, 0, sizeof(s_exporter_config));
    s_exporter_config.enabled = false;
    s_exporter_config.batch_size = heapstore_TRACE_BATCH_SIZE;
    s_exporter_config.export_interval_sec = 30;
    AIRY_STRNCPY_TERM(s_exporter_config.export_format, "json",
                      sizeof(s_exporter_config.export_format));

    g_trace_ready = true;

    return heapstore_SUCCESS;
}
#pragma GCC diagnostic pop

void heapstore_trace_shutdown(void)
{
    if (!g_trace_ready) {
        return;
    }

    airy_mtx_lock(&g_trace_lock);

    if (g_trace_spans) {
        for (size_t i = 0; i < g_trace_count; i++) {
            AIRY_FREE(g_trace_spans[i].attributes);
            g_trace_spans[i].attributes = NULL;
        }
        AIRY_FREE(g_trace_spans);
        g_trace_spans = NULL;
    }
    g_trace_count = 0;

    g_trace_ready = false;
    airy_mtx_unlock(&g_trace_lock);
}

heapstore_error_t heapstore_trace_write_span(const heapstore_span_t *span)
{
    if (!g_trace_ready) {
        return heapstore_ERR_NOT_INITIALIZED;
    }

    if (!span) {
        return heapstore_ERR_INVALID_PARAM;
    }

    if (span->span_id[0] == '\0' || span->trace_id[0] == '\0') {
        return heapstore_ERR_INVALID_PARAM;
    }

    airy_mtx_lock(&g_trace_lock);

    if (g_trace_count >= heapstore_TRACE_MAX_SPANS) {
        airy_mtx_unlock(&g_trace_lock);
        return heapstore_ERR_OUT_OF_MEMORY;
    }

    __builtin_memcpy(&g_trace_spans[g_trace_count], span, sizeof(heapstore_span_t));
    /* 深拷贝 attributes，避免调用方在 write 返回后释放其自有副本造成 UAF
     * （batch 提交路径在 heapstore_trace_write_span 之后 AIRY_FREE 临时副本）。 */
    if (span->attributes) {
        g_trace_spans[g_trace_count].attributes = AIRY_STRDUP((const char *)span->attributes);
        if (!g_trace_spans[g_trace_count].attributes) {
            g_trace_spans[g_trace_count].attributes = NULL;
            airy_mtx_unlock(&g_trace_lock);
            return heapstore_ERR_OUT_OF_MEMORY;
        }
    }
    g_trace_count++;

    airy_mtx_unlock(&g_trace_lock);

    return heapstore_SUCCESS;
}

heapstore_error_t heapstore_trace_write_spans_batch(const heapstore_span_t *spans, size_t count)
{
    if (!g_trace_ready) {
        return heapstore_ERR_NOT_INITIALIZED;
    }

    if (!spans || count == 0) {
        return heapstore_ERR_INVALID_PARAM;
    }

    airy_mtx_lock(&g_trace_lock);

    if (g_trace_count + count > heapstore_TRACE_MAX_SPANS) {
        airy_mtx_unlock(&g_trace_lock);
        return heapstore_ERR_OUT_OF_MEMORY;
    }

    __builtin_memcpy(&g_trace_spans[g_trace_count], spans, count * sizeof(heapstore_span_t));

    /* 与 write_span 对称：深拷贝 attributes，避免调用方释放自有副本后残留悬垂指针；
     * 任一条分配失败即回滚已深拷贝的前缀槽位，保持批量提交的原子性。 */
    size_t base = g_trace_count;
    for (size_t i = 0; i < count; i++) {
        if (!spans[i].attributes) {
            g_trace_spans[base + i].attributes = NULL;
            continue;
        }
        g_trace_spans[base + i].attributes = AIRY_STRDUP((const char *)spans[i].attributes);
        if (!g_trace_spans[base + i].attributes) {
            for (size_t j = 0; j < i; j++) {
                AIRY_FREE(g_trace_spans[base + j].attributes);
                g_trace_spans[base + j].attributes = NULL;
            }
            airy_mtx_unlock(&g_trace_lock);
            return heapstore_ERR_OUT_OF_MEMORY;
        }
    }

    g_trace_count += count;

    airy_mtx_unlock(&g_trace_lock);

    return heapstore_SUCCESS;
}

heapstore_error_t heapstore_trace_config_exporter(const heapstore_trace_exporter_config_t *manager)
{
    if (!g_trace_ready) {
        return heapstore_ERR_NOT_INITIALIZED;
    }

    if (!manager) {
        return heapstore_ERR_INVALID_PARAM;
    }

    airy_mtx_lock(&g_trace_lock);
    __builtin_memcpy(&s_exporter_config, manager, sizeof(s_exporter_config));
    airy_mtx_unlock(&g_trace_lock);

    return heapstore_SUCCESS;
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-truncation"
/* 锁内组包：调用方须持 g_trace_lock，把前 count 条 span 序列化为内存 JSON，
 * 不触碰文件系统，避免慢盘把持锁时间放大成写 span 的全局停顿。 */
static heapstore_error_t trace_pack_spans(size_t count, char **out_buf, size_t *out_len)
{
    /* 单条上限：trace_id 64 + span_id 32 + name 128 + 两个 64 位整数各 20 位
     * + 固定标点约 130 字节，512 足够，另留 64 字节头部余量。 */
    size_t cap = count * 512 + 64;
    char *buf = (char *)AIRY_MALLOC(cap);
    if (!buf) {
        return heapstore_ERR_OUT_OF_MEMORY;
    }

    size_t pos = 0;
    int n = snprintf(buf, cap, "{\n  \"spans\": [\n");
    pos = (n > 0) ? (size_t)n : 0;
    for (size_t i = 0; i < count; i++) {
        n = snprintf(buf + pos, cap - pos,
                     "    {\n"
                     "      \"trace_id\": \"%s\",\n"
                     "      \"span_id\": \"%s\",\n"
                     "      \"name\": \"%s\",\n"
                     "      \"start_time_ns\": %llu,\n"
                     "      \"end_time_ns\": %llu\n"
                     "    }%s\n",
                     g_trace_spans[i].trace_id, g_trace_spans[i].span_id,
                     g_trace_spans[i].name,
                     (unsigned long long)g_trace_spans[i].start_time_ns,
                     (unsigned long long)g_trace_spans[i].end_time_ns,
                     (i + 1 < count) ? "," : "");
        if (n < 0 || (size_t)n >= cap - pos) {
            AIRY_FREE(buf);
            return heapstore_ERR_NO_SPACE;
        }
        pos += (size_t)n;
    }
    n = snprintf(buf + pos, cap - pos, "  ]\n}\n");
    if (n < 0 || (size_t)n >= cap - pos) {
        AIRY_FREE(buf);
        return heapstore_ERR_NO_SPACE;
    }
    pos += (size_t)n;

    *out_buf = buf;
    *out_len = pos;
    return heapstore_SUCCESS;
}

static heapstore_error_t trace_write_spans_file(const char *filepath, const char *payload,
                                                size_t payload_len)
{
    FILE *fp = fopen(filepath, "w");
    if (!fp)
        return heapstore_ERR_FILE_OPEN_FAILED;
    size_t written = fwrite(payload, 1, payload_len, fp);
    int sync_rc = 0;
#ifndef _WIN32
    if (fflush(fp) != 0 || fsync(fileno(fp)) != 0)
        sync_rc = -1;
#else
    if (fflush(fp) != 0 || _commit(_fileno(fp)) != 0)
        sync_rc = -1;
#endif
    if (fclose(fp) != 0)
        sync_rc = -1;
    if (written != payload_len)
        sync_rc = -1;
    return sync_rc == 0 ? heapstore_SUCCESS : heapstore_ERR_FILE_OPERATION_FAILED;
}

heapstore_error_t heapstore_trace_flush(void)
{
    if (!g_trace_ready) {
        return heapstore_ERR_NOT_INITIALIZED;
    }

    /* flush 之间串行化，但不占用数据锁：并发 flush 会争同一秒级文件名，
     * 后写者覆盖先写者后双方各清一次前缀，导致 span 只落一份到磁盘。 */
    airy_mtx_lock(&s_flush_lock);

    airy_mtx_lock(&g_trace_lock);
    size_t batch = g_trace_count;
    char *payload = NULL;
    size_t payload_len = 0;
    heapstore_error_t st = heapstore_SUCCESS;
    if (batch > 0) {
        st = trace_pack_spans(batch, &payload, &payload_len);
    }
    airy_mtx_unlock(&g_trace_lock);

    if (st != heapstore_SUCCESS || batch == 0) {
        AIRY_FREE(payload);
        airy_mtx_unlock(&s_flush_lock);
        return st;
    }

    char filename[256];
    time_t now = time(NULL);
    struct tm tm_buf;
    localtime_r(&now, &tm_buf);
    strftime(filename, sizeof(filename), "spans_%Y%m%d_%H%M%S.json", &tm_buf);

    char filepath[heapstore_TRACE_MAX_PATH];
    snprintf(filepath, sizeof(filepath), "%s/spans/%s", s_trace_path, filename);

    /* 落盘失败时不丢 span：先确认写全，再回收已落盘的前缀。 */
    st = trace_write_spans_file(filepath, payload, payload_len);
    AIRY_FREE(payload);

    if (st == heapstore_SUCCESS) {
        airy_mtx_lock(&g_trace_lock);
        /* 只回收本次组包的前 batch 条；期间追加的 span 原样保留。
         * 落盘窗口内 shutdown 可能已释放缓冲，此时无需回收。 */
        size_t drop = (batch < g_trace_count) ? batch : g_trace_count;
        if (g_trace_spans) {
            for (size_t i = 0; i < drop; i++) {
                AIRY_FREE(g_trace_spans[i].attributes);
            }
            if (drop < g_trace_count) {
                __builtin_memmove(&g_trace_spans[0], &g_trace_spans[drop],
                                  (g_trace_count - drop) * sizeof(heapstore_span_t));
            }
            __builtin_memset(&g_trace_spans[g_trace_count - drop], 0,
                             drop * sizeof(heapstore_span_t));
            g_trace_count -= drop;
        }
        airy_mtx_unlock(&g_trace_lock);
    }

    airy_mtx_unlock(&s_flush_lock);

    return st;
}
#pragma GCC diagnostic pop

heapstore_error_t heapstore_trace_get_stats(uint64_t *total_spans, uint64_t *pending_spans,
                                            uint64_t *total_size_bytes)
{
    if (!g_trace_ready) {
        return heapstore_ERR_NOT_INITIALIZED;
    }

    airy_mtx_lock(&g_trace_lock);

    if (total_spans) {
        *total_spans = g_trace_count;
    }
    if (pending_spans) {
        *pending_spans = g_trace_count;
    }
    if (total_size_bytes) {
        *total_size_bytes = g_trace_count * sizeof(heapstore_span_t);
    }

    airy_mtx_unlock(&g_trace_lock);

    return heapstore_SUCCESS;
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-truncation"
heapstore_error_t heapstore_trace_cleanup(int days_to_keep, uint64_t *freed_bytes, bool dry_run)
{
    time_t cutoff_time;
    heapstore_error_t st;
    if (!heapstore_pre_clean(g_trace_ready, days_to_keep, freed_bytes, &cutoff_time, &st)) {
        return st;
    }

    airy_mtx_lock(&g_trace_lock);

    char spans_path[heapstore_TRACE_MAX_PATH];
    snprintf(spans_path, sizeof(spans_path), "%s/spans", s_trace_path);

    heapstore_dir_clean(spans_path, cutoff_time, freed_bytes, dry_run);

    airy_mtx_unlock(&g_trace_lock);

    return heapstore_SUCCESS;
}
#pragma GCC diagnostic pop

bool heapstore_trace_is_healthy(void)
{
    return g_trace_ready && g_trace_spans != NULL;
}

/**
  * @brief Export all trace data as a JSON string
 *
  * Generates an OpenTelemetry-compatible JSON array
 */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-truncation"
heapstore_error_t heapstore_trace_export_to_json(char **out_json, bool include_events)
{
    if (!g_trace_ready) {
        return heapstore_ERR_NOT_INITIALIZED;
    }

    if (!out_json) {
        return heapstore_ERR_INVALID_PARAM;
    }

    airy_mtx_lock(&g_trace_lock);

    if (g_trace_count == 0) {
        *out_json = AIRY_STRDUP(include_events ? "[]" : "[]");
        airy_mtx_unlock(&g_trace_lock);
        return (*out_json != NULL) ? heapstore_SUCCESS : heapstore_ERR_OUT_OF_MEMORY;
    }

    /* 每个 span 的固定字段上限约 700 字节（含转义后的 name[256]），512 不足
     * 以保证不发生截断；按 1024 预留，避免 pos 越过容量后 estimated_size -
     * pos 下溢。 */
    size_t estimated_size = g_trace_count * 1024 + 64;
    if (include_events)
        estimated_size += g_trace_count * 256;
    char *json_buffer = (char *)AIRY_MALLOC(estimated_size);
    if (!json_buffer) {
        airy_mtx_unlock(&g_trace_lock);
        return heapstore_ERR_OUT_OF_MEMORY;
    }

    size_t pos = 0;
    pos += snprintf(json_buffer + pos, estimated_size - pos, "[\n");

    for (size_t i = 0; i < g_trace_count; i++) {
        const heapstore_span_t *span = &g_trace_spans[i];

        char escaped_name[256];
        size_t name_idx = 0;
        for (size_t j = 0;
             span->name[j] && j < sizeof(span->name) - 1 &&
             name_idx + 2 < sizeof(escaped_name);
             j++) {
            if (span->name[j] == '"' || span->name[j] == '\\') {
                escaped_name[name_idx++] = '\\';
            }
            escaped_name[name_idx++] = span->name[j];
        }
        escaped_name[name_idx] = '\0';

        pos += snprintf(json_buffer + pos, estimated_size - pos,
                        "  {\n"
                        "    \"traceId\": \"%s\",\n"
                        "    \"spanId\": \"%s\",\n"
                        "    \"parentSpanId\": \"%s\",\n"
                        "    \"name\": \"%s\",\n"
                        "    \"startTimeNs\": %llu,\n"
                        "    \"endTimeNs\": %llu,\n"
                        "    \"status\": \"%s\",\n"
                        "    \"attributeCount\": %zu%s\n"
                        "  }%s\n",
                        span->trace_id, span->span_id,
                        span->parent_span_id[0] ? span->parent_span_id : "", escaped_name,
                        (unsigned long long)span->start_time_ns,
                        (unsigned long long)span->end_time_ns, span->status, span->attribute_count,
                        include_events ? ",\n    \"events\": []" : "",
                        (i < g_trace_count - 1) ? "," : "");

        /* 防御性钳位：即使未来字段上限变化导致截断，也不让 pos 越过缓冲区
         * 而使后续 estimated_size - pos 下溢。 */
        if (pos >= estimated_size)
            pos = estimated_size - 1;

        if (pos >= estimated_size - 512) {
            estimated_size *= 2;
            char *new_buffer = (char *)AIRY_REALLOC(json_buffer, estimated_size);
            if (!new_buffer) {
                AIRY_FREE(json_buffer);
                airy_mtx_unlock(&g_trace_lock);
                return heapstore_ERR_OUT_OF_MEMORY;
            }
            json_buffer = new_buffer;
        }
    }

    pos += snprintf(json_buffer + pos, estimated_size - pos, "]");

    airy_mtx_unlock(&g_trace_lock);

    *out_json = json_buffer;

    return heapstore_SUCCESS;
}
#pragma GCC diagnostic pop
