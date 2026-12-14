/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file heapstore_metrics.h
 * @brief Observability contract of the data partition: metrics and circuit state.
 *
 * 与 heapstore.h 的核心契约（初始化、路径、事务、备份）分开：采样与熔断是
 * 运维面，消费者（监控导出、健康检查、运维 CLI）只需要这几个原语，不应把
 * 生命周期与事务契约一起拉进编译单元。核心头在此反向包含，故任一入口
 * 单独包含都自洽。
 */

/* @owner: team-B */
#ifndef AIRY_heapstore_METRICS_H
#define AIRY_heapstore_METRICS_H

#include "heapstore.h"

/**
  * @brief Performance metrics structure
 */
typedef struct heapstore_metrics {
    uint64_t total_operations;
    uint64_t failed_operations;
    uint64_t fast_path_operations;
    uint64_t slow_path_operations;
    uint64_t circuit_breaker_trips;
    double avg_operation_time_ns;
    uint64_t peak_concurrent_ops;
} heapstore_metrics_t;

/**
  * @brief Circuit breaker status information
 */
typedef struct heapstore_circuit_info {
    heapstore_circuit_state_t state;
    uint32_t failure_count;
    uint64_t last_failure_time;
    uint32_t threshold;
    uint32_t timeout_sec;
} heapstore_circuit_info_t;

/**
  * @brief Get performance metrics
 *
  * @param metrics [out] Output metrics structure
  * @return heapstore_error_t Error code
 *
 * @ownership metrics: BORROW (caller-owned buffer, function writes to it)
 * @threadsafe yes
 * @reentrant yes

 * @since v1.0.0*/
heapstore_error_t heapstore_get_metrics(heapstore_metrics_t *metrics);

/**
  * @brief Reset performance metrics
  *
  * @return heapstore_error_t Error code
 *
 * @threadsafe yes
 * @reentrant no

 * @since v1.0.0*/
heapstore_error_t heapstore_reset_metrics(void);

/**
  * @brief Get the circuit breaker status
 *
  * @param info [out] Output circuit breaker status
  * @return heapstore_error_t Error code
 *
 * @ownership info: BORROW (caller-owned buffer, function writes to it)
 * @threadsafe yes
 * @reentrant yes

 * @since v1.0.0*/
heapstore_error_t heapstore_get_circuit_state(heapstore_circuit_info_t *info);

/**
  * @brief Manually reset the circuit breaker
  *
  * @return heapstore_error_t Error code
 *
 * @threadsafe yes
 * @reentrant no
 *
  * @note Usually called manually after a problem is fixed
 */
heapstore_error_t heapstore_reset_circuit(void);

#endif /* AIRY_heapstore_METRICS_H */
