/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file heapstore_trace_internal.h
 * @brief heapstore 追踪模块内部共享契约：span 缓冲与查询域共用的运行态。
 *        heapstore_trace.c 拆出查询域后，写路径与查询路径共用本头。
 */

/* @owner: team-B */
#ifndef AIRY_HEAPSTORE_TRACE_INTERNAL_H
#define AIRY_HEAPSTORE_TRACE_INTERNAL_H

#include "heapstore_trace.h"
#include "platform.h"

#include <stdbool.h>
#include <stddef.h>

/* 运行态归 heapstore_trace.c 独占持有与生命周期管理；查询域在持锁窗口内
 * 只读缓冲指针与计数，不得改写。 */
extern bool g_trace_ready;
extern airy_mtx_t g_trace_lock;
extern heapstore_span_t *g_trace_spans;
extern size_t g_trace_count;

#endif /* AIRY_HEAPSTORE_TRACE_INTERNAL_H */
