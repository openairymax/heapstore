/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file utils.h
 * @brief AgentRT heapstore common utility functions interface.
 */

/* @owner: team-B */
#ifndef heapstore_UTILS_H
#define heapstore_UTILS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

#include "heapstore.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
  * @brief Ensure the directory exists, creating nested dirs if needed
 *
 * @param path [in] directory path
 * @return bool true on success, false on failure
 *
 * @ownership caller owns the lifetime of path
 * @threadsafe yes
 * @reentrant yes
 *
  * @note Supports creating multi-level nested directories
 */
bool heapstore_dir_ensure(const char *path);

/**
  * @brief Compute total size and file count of a directory
 *
 * @param path [in] directory path
  * @param out_size [out] Output total size (bytes)
 * @param out_count [out] output file count
 * @return bool true on success, false on failure
 *
 * @ownership caller owns the lifetime of path
 * @threadsafe yes
 * @reentrant yes
 *
  * @note Recursively account for subdirectory sizes
 * @since v1.0.0
 */
bool heapstore_dir_size(const char *path, uint64_t *out_size, uint32_t *out_count);

/**
 * @brief Delete regular files in a directory older than the cutoff (non-recursive)
 *
 * @param dir [in] directory path
 * @param cutoff [in] files modified before this time are removed
 * @param freed [out] optional accumulator of freed bytes
 * @return uint64_t bytes freed within this directory
 *
 * @ownership caller owns the lifetime of dir and freed
 * @threadsafe yes
 * @reentrant yes
 *
 * @note Missing or unreadable directories yield 0 without error;
 *       accumulates into freed only for files actually deleted, or for
 *       files that would be deleted when dry_run is true
 * @since v0.1.19
 */
uint64_t heapstore_dir_clean(const char *dir, time_t cutoff, uint64_t *freed, bool dry_run);

/**
 * @brief Shared prologue for partition cleanup entry points
 *
 * Validates initialization, resets the freed-bytes accumulator, applies the
 * retention-day early-exit policy and derives the cleanup cutoff timestamp.
 *
 * @param initialized [in] partition initialized flag
 * @param days_to_keep [in] retention window in days, <= 0 disables cleanup
 * @param freed_bytes [out] optional accumulator, reset to 0 on entry
 * @param cutoff [out] derived cutoff timestamp (now - days * 86400)
 * @param st [out] return code when the caller must terminate early
 * @return bool true to continue cleanup, false to return *st immediately
 *
 * @ownership caller owns the lifetime of all pointer arguments
 * @threadsafe yes
 * @reentrant yes
 *
 * @note Centralizes the cleanup preamble contract so trace and log
 *       partitions cannot drift apart on edge-case semantics
 * @since v0.1.19
 */
bool heapstore_pre_clean(bool initialized, int days_to_keep, uint64_t *freed_bytes,
                         time_t *cutoff, heapstore_error_t *st);

/**
  * @brief Sanitize a path component against traversal and injection attacks
 *
  * Sanitizes user-supplied identifiers such as service names and channel IDs，
  * Prevents path traversal (e.g. "../../../etc/passwd") and injection。
 *
  * @param output [out] Output buffer for the sanitized string
  * @param input [in] Input string to sanitize
  * @param size [in] Output buffer size (bytes)
  * @return int 0 on success, -1 on invalid input
 *
  * @ownership Caller owns the lifetime of output and input
 * @threadsafe yes
 * @reentrant yes
 *
 * @note
  * - Rejects input containing ".." (path traversal)
  * - Rejects input containing "/" or "\\" (path separators)
  * - Rejects input containing NUL bytes (NUL injection)
  * - Only safe chars allowed: alphanumeric, underscore, hyphen, dot
  * - Dangerous characters are replaced with underscore
  * - Input length must not exceed size-1
 *
  * @warning Call before constructing any file path
 *
 * @see heapstore_dir_ensure()
 *
 * @since v0.1.0
 *
 * @example
 * @code
 * char safe_name[256];
 * if (heapstore_path_clean(safe_name, "../../../etc/passwd", sizeof(safe_name)) != 0)
 * {
 *
 *     return ERROR_INVALID_PARAM;
 * }
 *
 * @endcode
 */
int heapstore_path_clean(char *output, const char *input, size_t size);

/**
  * @brief Verify an identifier is safe (no path traversal or dangerous patterns)
 *
  * Lightweight variant of heapstore_path_clean，
  * Only checks safety; does not sanitize。
 *
  * @param input [in] Input string to validate
  * @return bool true if safe, false if dangerous patterns found
 *
 * @ownership caller owns the lifetime of input
 * @threadsafe yes
 * @reentrant yes
 *
 * @note
  * - Checks for ".." path traversal patterns
  * - Checks for "/" and "\\" path separators
  * - Checks for NUL-byte injection
  * - Checks that only safe characters are present
 *
 * @see heapstore_path_clean()
 *
 * @since v0.1.0
 */
bool heapstore_ident_safe(const char *input);

/**
 * @brief 追加方式打开文件，Windows 下带 delete-share 语义
 *
 * 盘子分区内日志、轨迹等 append-only 文件会被同 HOME 下的兄弟进程同时
 * 持有。MSVC fopen 不共享 DELETE，导致轮换改名在 Windows 上必败（POSIX
 * rename 对已打开文件无此限制）。本函数统一三端的“可轮换的追加打开”。
 *
 * @param path [in] 文件路径
 * @return FILE* 成功返回句柄（调用方 fclose 回收），失败返回 NULL
 *
 * @ownership caller owns the returned FILE handle
 * @threadsafe yes
 * @reentrant yes
 */
FILE *hs_open_append(const char *path);

#ifdef __cplusplus
}
#endif

#endif /* heapstore_UTILS_H */
