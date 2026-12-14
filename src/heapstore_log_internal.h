/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file heapstore_log_internal.h
 * @brief heapstore 日志模块内部共享契约：容量常量与根日志路径解析入口。
 *        heapstore_log.c 拆出查询域后，写路径与查询路径共用本头。
 */

/* @owner: team-B */
#ifndef AIRY_HEAPSTORE_LOG_INTERNAL_H
#define AIRY_HEAPSTORE_LOG_INTERNAL_H

#define heapstore_LOG_MAX_LINE_LEN 4096
#define heapstore_LOG_BUFFER_SIZE 8192
#define heapstore_LOG_MAX_SERVICE_LEN 64
#define heapstore_LOG_MAX_SERVICES 32
#define heapstore_LOG_MAX_PATH 512

/* 解析并返回日志根目录（heapstore_log.c 持有实现，静态缓冲区由本模块独占）。 */
const char *get_log_base_path(void);

#endif /* AIRY_HEAPSTORE_LOG_INTERNAL_H */
