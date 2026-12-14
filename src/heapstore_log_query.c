/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file heapstore_log_query.c
 * @brief AgentRT data partition logging query domain: service path
 *        resolution, log file metadata and aggregate statistics.
 *        Split out of heapstore_log.c to keep each source file under the
 *        single-file length ceiling.
 */

/* @owner: team-B */
#include "heapstore_log.h"
#include "heapstore_log_internal.h"

#include "logger.h"
#include "platform.h"
#include "utils.h"

#include "airy_memory.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
/* airy_dirent.h 内置 Windows DIR/opendir/readdir shim（FindFirstFileA），
 * 必须全平台包含，否则 MSVC 下 opendir/readdir 未声明。 */
#include "airy_dirent.h"

#ifdef _WIN32
#include <sys/stat.h>
#else
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

heapstore_error_t heapstore_log_get_service_path(const char *service, char *buffer,
                                                 size_t buffer_size)
{
    if (!buffer || buffer_size == 0) {
        AIRY_LOG_ERROR("heapstore_log: invalid buffer parameter");
        return heapstore_ERR_INVALID_PARAM;
    }

    const char *base = get_log_base_path();
    if (service && service[0]) {
        char safe_service[heapstore_LOG_MAX_SERVICE_LEN];
        if (heapstore_path_clean(safe_service, service, sizeof(safe_service)) != 0) {
            AIRY_LOG_WARN("heapstore_log: rejected unsafe service name: %s", service);
            return heapstore_ERR_INVALID_PARAM;
        }
        snprintf(buffer, buffer_size, "%s/services/%s.log", base, safe_service);
    } else {
        snprintf(buffer, buffer_size, "%s/kernel/agentrt.log", base);
    }

    return heapstore_SUCCESS;
}

heapstore_error_t heapstore_log_get_file_info(const char *service, heapstore_log_file_info_t *info)
{
    if (!info) {
        AIRY_LOG_ERROR("heapstore_log: invalid info parameter (NULL)");
        return heapstore_ERR_INVALID_PARAM;
    }

    __builtin_memset(info, 0, sizeof(*info));

    char filepath[heapstore_LOG_MAX_PATH];
    const char *base = get_log_base_path();

    if (service && service[0]) {
        char safe_service[heapstore_LOG_MAX_SERVICE_LEN];
        if (heapstore_path_clean(safe_service, service, sizeof(safe_service)) != 0) {
            AIRY_LOG_WARN("heapstore_log: rejected unsafe service name: %s", service);
            return heapstore_ERR_INVALID_PARAM;
        }
        snprintf(filepath, sizeof(filepath), "%s/services/%s.log", base, safe_service);
    } else {
        snprintf(filepath, sizeof(filepath), "%s/kernel/agentrt.log", base);
    }

    AIRY_STRNCPY_TERM(info->path, filepath, sizeof(info->path));

#ifdef _WIN32
    struct _stat st;
    if (_stat(filepath, &st) == 0) {
#else
    struct stat st;
    if (stat(filepath, &st) == 0) {
#endif
        info->size_bytes = (uint64_t)st.st_size;
        info->created_at = st.st_ctime;
        info->modified_at = st.st_mtime;
    } else {
        AIRY_LOG_WARN("heapstore_log: failed to get file info: %s", filepath);
        return heapstore_ERR_FILE_NOT_FOUND;
    }

    return heapstore_SUCCESS;
}

heapstore_error_t heapstore_log_get_stats(uint32_t *total_files, uint64_t *total_size_bytes,
                                          time_t *oldest_timestamp)
{
    if (!total_files || !total_size_bytes) {
        return heapstore_ERR_INVALID_PARAM;
    }

    *total_files = 0;
    *total_size_bytes = 0;
    if (oldest_timestamp)
        *oldest_timestamp = 0;

    DIR *dir = opendir(get_log_base_path());
    if (!dir) {
        return heapstore_SUCCESS;
    }

    time_t oldest = (oldest_timestamp) ? time(NULL) : 0;

    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
#if defined(_WIN32)
        /* airy_dirent.h 的 Windows shim dirent 无 d_type：仅跳过
         * "." / ".."（日志目录下均为普通文件）。 */
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
#else
        if (entry->d_type != DT_REG) {
            continue;
        }
#endif

        char filepath[heapstore_LOG_MAX_PATH];
        snprintf(filepath, sizeof(filepath), "%s/%s", get_log_base_path(), entry->d_name);

        struct stat st;
        if (stat(filepath, &st) == 0) {
            (*total_files)++;
            *total_size_bytes += (uint64_t)st.st_size;
            if (oldest_timestamp && st.st_mtime < oldest) {
                oldest = st.st_mtime;
            }
        }
    }

    closedir(dir);

    if (oldest_timestamp && *total_files > 0) {
        *oldest_timestamp = oldest;
    }

    return heapstore_SUCCESS;
}
