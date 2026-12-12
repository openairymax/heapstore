// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file heapstore_log.c
 * @brief AgentRT data partition logging implementation.
 */

// @owner: team-B
#include "heapstore_log.h"

/* d6 cleanup: moved to logger.h (authoritative source of AIRY_LOG_* macros and airy_log_* decls).
  * logging_compat.h (IRON-8 shim) is gone; airy_log_* now lives in observability/src/logger.c. */
#include "logger.h"
#include "platform.h"
#include "private.h"
#include "utils.h"

#include "airy_memory.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
/* airy_dirent.h 内置 Windows DIR/opendir/readdir shim（FindFirstFileA），
 * 必须全平台包含：此前 #ifndef _WIN32 守卫把 shim 排除在 MSVC 之外，
 * 导致 opendir/readdir 未声明（C2065，heapstore_log.c L454/L627）。 */
#include "airy_dirent.h"

#ifdef _WIN32
#include <sys/stat.h>
#else
#include "platform.h"

#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#define heapstore_LOG_MAX_LINE_LEN 4096
#define heapstore_LOG_BUFFER_SIZE 8192
#define heapstore_LOG_MAX_SERVICE_LEN 64
#define heapstore_LOG_MAX_SERVICES 32
#define heapstore_LOG_MAX_PATH 512

static heapstore_log_level_t s_log_level = HEAPSTORE_LOG_INFO;
static airy_mtx_t s_log_lock = {0};
static FILE *s_main_log_file = NULL;
static char s_log_root_path[heapstore_LOG_MAX_PATH] = {0};
static bool s_initialized = false;
static char s_current_date[16] = {0};

typedef struct {
    char service_name[heapstore_LOG_MAX_SERVICE_LEN];
    FILE *file;
    airy_mtx_t lock;
} service_log_t;

static service_log_t s_service_logs[heapstore_LOG_MAX_SERVICES];
static size_t s_service_log_count = 0;

static airy_mtx_t s_service_lock = {0};

static const char *level_to_string(heapstore_log_level_t level)
{
    switch (level) {
    case HEAPSTORE_LOG_ERROR:
        return "ERROR";
    case HEAPSTORE_LOG_WARN:
        return "WARN";
    case HEAPSTORE_LOG_INFO:
        return "INFO";
    case HEAPSTORE_LOG_DEBUG:
        return "DEBUG";
    default:
        return "UNKNOWN";
    }
}

static const char *get_log_base_path(void)
{
    /* Matches heapstore_core's root resolution: AIRY_HEAPSTORE_ROOT ->
     * $AIRY_HOME/data/agentrt/heapstore (platform path system). The old
     * code used $TMPDIR/agentrt/heapstore/logs (outside AIRY_HOME), so
     * runtime logs escaped the consolidated runtime root. */
    static char base_path[512];
    const char *env = getenv("AIRY_HEAPSTORE_ROOT");
    if (env && env[0]) {
        snprintf(base_path, sizeof(base_path), "%s/logs", env);
    } else {
        snprintf(base_path, sizeof(base_path), "%s/agentrt/heapstore/logs",
                 airy_data_dir());
    }
    return base_path;
}

static void update_current_date(void)
{
    time_t now = time(NULL);
    struct tm tm_buf;
    localtime_r(&now, &tm_buf);
    strftime(s_current_date, sizeof(s_current_date), "%Y-%m-%d", &tm_buf);
}

static FILE *get_main_log_file(void)
{
    if (!s_initialized) {
        return NULL;
    }

    update_current_date();

    if (s_main_log_file) {
        return s_main_log_file;
    }

    const char *base = get_log_base_path();
    AIRY_STRNCPY_TERM(s_log_root_path, base, sizeof(s_log_root_path));

    char kernel_path[heapstore_LOG_MAX_PATH];
    snprintf(kernel_path, sizeof(kernel_path), "%s/kernel", base);
    heapstore_dir_ensure(kernel_path);

    char filepath[heapstore_LOG_MAX_PATH];
    snprintf(filepath, sizeof(filepath), "%s/kernel/agentrt.log", base);

    s_main_log_file = hs_open_append(filepath);
    if (!s_main_log_file) {
        return NULL;
    }
    return s_main_log_file;
}

static FILE *get_service_log_file(const char *service)
{
    if (!service || !service[0]) {
        return get_main_log_file();
    }

    char safe_service[heapstore_LOG_MAX_SERVICE_LEN];
    if (heapstore_path_clean(safe_service, service, sizeof(safe_service)) != 0) {
        AIRY_LOG_WARN("heapstore_log: rejected unsafe service name: %s", service);
        return NULL;
    }

    airy_mtx_lock(&s_service_lock);

    for (size_t i = 0; i < s_service_log_count; i++) {
        if (strcmp(s_service_logs[i].service_name, safe_service) == 0) {
            FILE *fp = s_service_logs[i].file;
            if (!fp) {
                /* cleanup 会关闭活动文件句柄以避开“删除后仍写入”的悬挂
                 * inode，这里按需惰性重开。 */
                char reopen_path[heapstore_LOG_MAX_PATH];
                snprintf(reopen_path, sizeof(reopen_path), "%s/services/%s.log",
                         get_log_base_path(), safe_service);
                fp = hs_open_append(reopen_path);
                s_service_logs[i].file = fp;
            }
            airy_mtx_unlock(&s_service_lock);
            return fp;
        }
    }

    if (s_service_log_count < heapstore_LOG_MAX_SERVICES) {
        const char *base = get_log_base_path();
        char service_path[heapstore_LOG_MAX_PATH];
        snprintf(service_path, sizeof(service_path), "%s/services", base);
        heapstore_dir_ensure(service_path);

        char filepath[heapstore_LOG_MAX_PATH];
        snprintf(filepath, sizeof(filepath), "%s/services/%s.log", base, safe_service);

        FILE *fp = hs_open_append(filepath);
        if (fp) {
            /* Fix sizeof(macro) misuse: the old code took the int size of
              * heapstore_LOG_MAX_SERVICE_LEN (4/8 bytes), truncating service names so
              * log files mismatched real service names. Use the target array size instead. */
            AIRY_STRNCPY_TERM(s_service_logs[s_service_log_count].service_name, safe_service,
                              sizeof(s_service_logs[s_service_log_count].service_name));
            s_service_logs[s_service_log_count]
                .service_name[sizeof(s_service_logs[s_service_log_count].service_name) - 1] = '\0';
            s_service_logs[s_service_log_count].file = fp;
            airy_mtx_init(&s_service_logs[s_service_log_count].lock);
            s_service_log_count++;
        }

        airy_mtx_unlock(&s_service_lock);
        return fp;
    }

    airy_mtx_unlock(&s_service_lock);
    return get_main_log_file();
}

heapstore_error_t heapstore_log_init(void)
{
    if (s_initialized) {
        return heapstore_ERR_ALREADY_INITIALIZED;
    }

    /* Cross-platform mutex init (Windows CRITICAL_SECTION must be explicitly initialized;
      * Linux overrides the static zero value and upgrades to a recursive lock) */
    airy_mtx_init(&s_log_lock);
    airy_mtx_init(&s_service_lock);

    const char *base = get_log_base_path();
    AIRY_STRNCPY_TERM(s_log_root_path, base, sizeof(s_log_root_path));

    char kernel_dir[heapstore_LOG_MAX_PATH];
    char services_dir[heapstore_LOG_MAX_PATH];
    char apps_dir[heapstore_LOG_MAX_PATH];
    char main_log_path[heapstore_LOG_MAX_PATH];
    snprintf(kernel_dir, sizeof(kernel_dir), "%s/kernel", base);
    snprintf(services_dir, sizeof(services_dir), "%s/services", base);
    snprintf(apps_dir, sizeof(apps_dir), "%s/apps", base);
    snprintf(main_log_path, sizeof(main_log_path), "%s/kernel/agentrt.log", base);

    heapstore_dir_ensure(base);
    heapstore_dir_ensure(kernel_dir);
    heapstore_dir_ensure(services_dir);
    heapstore_dir_ensure(apps_dir);

    update_current_date();
    s_main_log_file = hs_open_append(main_log_path);
    if (!s_main_log_file) {
        return heapstore_ERR_FILE_OPEN_FAILED;
    }

    s_initialized = true;
    s_log_level = HEAPSTORE_LOG_INFO;

    return heapstore_SUCCESS;
}

void heapstore_log_shutdown(void)
{
    if (!s_initialized) {
        AIRY_LOG_WARN("heapstore_log: shutdown called but not initialized");
        return;
    }

    airy_mtx_lock(&s_log_lock);

    if (s_main_log_file) {
        fflush(s_main_log_file);
        fclose(s_main_log_file);
        AIRY_LOG_INFO("heapstore_log: main log file closed");
        s_main_log_file = NULL;
    }

    airy_mtx_lock(&s_service_lock);
    for (size_t i = 0; i < s_service_log_count; i++) {
        if (s_service_logs[i].file) {
            fflush(s_service_logs[i].file);
            fclose(s_service_logs[i].file);
            s_service_logs[i].file = NULL;
        }
        airy_mtx_destroy(&s_service_logs[i].lock);
    }
    AIRY_LOG_INFO("heapstore_log: closed %zu service log files", s_service_log_count);
    s_service_log_count = 0;
    airy_mtx_unlock(&s_service_lock);

    s_initialized = false;
    AIRY_LOG_INFO("heapstore_log: logging system shutdown complete");

    airy_mtx_unlock(&s_log_lock);
}

heapstore_error_t heapstore_log_write(heapstore_log_level_t level, const char *service,
                                      const char *trace_id, const char *file, int line,
                                      const char *format, ...)
{
    if (!s_initialized) {
        return heapstore_ERR_NOT_INITIALIZED;
    }

    if (level > s_log_level) {
        return heapstore_SUCCESS;
    }

    update_current_date();

    airy_mtx_lock(&s_log_lock);

    FILE *fp = service ? get_service_log_file(service) : get_main_log_file();
    if (!fp) {
        airy_mtx_unlock(&s_log_lock);
        return heapstore_ERR_FILE_OPEN_FAILED;
    }

    time_t now = time(NULL);
    struct tm tm_buf2;
    struct tm *tm_info = localtime_r(&now, &tm_buf2);
    char timestamp[32];
    strftime(timestamp, sizeof(timestamp), "%H:%M:%S", tm_info);

    const char *level_str = level_to_string(level);

    va_list args;
    va_start(args, format);

    char _buf3[512];
    snprintf(_buf3, sizeof(_buf3), "[%s] [%s] [%s] [%s:%d] ", s_current_date, timestamp, level_str,
             file, line);
    fputs(_buf3, fp);

    if (trace_id) {
        snprintf(_buf3, sizeof(_buf3), "[trace:%s] ", trace_id);
        fputs(_buf3, fp);
    }

    /* BAN-70 EXEMPT: heapstore logging - direct FILE* output is the implementation
     * mechanism */
    vfprintf(fp, format, args);
    fputs("\n", fp);

    va_end(args);

    heapstore_error_t result = heapstore_SUCCESS;
    if (fflush(fp) != 0 || ferror(fp)) {
        clearerr(fp);
        result = heapstore_ERR_FILE_OPERATION_FAILED;
    }

    airy_mtx_unlock(&s_log_lock);
    return result;
}

heapstore_log_level_t heapstore_log_get_level(void)
{
    return s_log_level;
}

void heapstore_log_set_level(heapstore_log_level_t level)
{
    s_log_level = level;
}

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

heapstore_error_t heapstore_log_rotate(void)
{
    if (!s_initialized) {
        AIRY_LOG_ERROR("heapstore_log: log rotate called but not initialized");
        return heapstore_ERR_NOT_INITIALIZED;
    }

    airy_mtx_lock(&s_log_lock);

    if (s_main_log_file) {
        fflush(s_main_log_file);
        fclose(s_main_log_file);
        s_main_log_file = NULL;
    }

    time_t now = time(NULL);
    struct tm tm_buf4;
    struct tm *tm_info = localtime_r(&now, &tm_buf4);
    char timestamp[64];
    strftime(timestamp, sizeof(timestamp), "%Y%m%d_%H%M%S", tm_info);

    char old_path[heapstore_LOG_MAX_PATH];
    snprintf(old_path, sizeof(old_path), "%s/kernel/agentrt.log", get_log_base_path());

    char new_path[heapstore_LOG_MAX_PATH];
    snprintf(new_path, sizeof(new_path), "%s/kernel/airy_%s.log", get_log_base_path(), timestamp);

    if (heapstore_atomic_replace(old_path, new_path) != 0) {
        /* 同 HOME 的兄弟进程可能已先完成轮换：此时源文件不存在（ENOENT），
         * 轮换目标已达成，重建活动文件即可，不判失败。其余错误码按原样
         * 上抛并把 errno 落日志——EACCES/EBUSY 指向真实句柄争用，缺了它
         * 只剩“轮换失败”一句话，无法区分根因。 */
        if (errno != ENOENT) {
            AIRY_LOG_ERROR("heapstore_log: failed to rotate log file: %s -> %s (errno=%d: %s)",
                           old_path, new_path, errno, strerror(errno));
            airy_mtx_unlock(&s_log_lock);
            return heapstore_ERR_FILE_OPERATION_FAILED;
        }
        AIRY_LOG_INFO("heapstore_log: log already rotated by peer: %s", old_path);
    } else {
        AIRY_LOG_INFO("heapstore_log: log rotated: %s -> %s", old_path, new_path);
    }

    s_main_log_file = hs_open_append(old_path);
    if (!s_main_log_file) {
        AIRY_LOG_ERROR("heapstore_log: failed to create new log file after rotation: %s", old_path);
        airy_mtx_unlock(&s_log_lock);
        return heapstore_ERR_FILE_OPEN_FAILED;
    }

    airy_mtx_unlock(&s_log_lock);

    return heapstore_SUCCESS;
}

heapstore_error_t heapstore_log_cleanup(int days_to_keep, uint64_t *freed_bytes, bool dry_run)
{
    time_t cutoff_time;
    heapstore_error_t st;
    if (!heapstore_pre_clean(s_initialized, days_to_keep, freed_bytes, &cutoff_time, &st)) {
        return st;
    }

    /* 清理前先关闭活动句柄：直接 unlink 仍在写入的日志会让后续 fputs 落到
     * 已删除的 inode，日志在路径上永久丢失。关闭后写入路径按需惰性重开。
     * 锁次序与 heapstore_log_write 一致（s_log_lock → s_service_lock）。 */
    airy_mtx_lock(&s_log_lock);
    if (s_main_log_file) {
        fflush(s_main_log_file);
        fclose(s_main_log_file);
        s_main_log_file = NULL;
    }
    airy_mtx_lock(&s_service_lock);
    for (size_t i = 0; i < s_service_log_count; i++) {
        if (s_service_logs[i].file) {
            fflush(s_service_logs[i].file);
            fclose(s_service_logs[i].file);
            s_service_logs[i].file = NULL;
        }
    }
    airy_mtx_unlock(&s_service_lock);

    heapstore_dir_clean(get_log_base_path(), cutoff_time, freed_bytes, dry_run);
    const char *subdirs[] = {"kernel", "services", "apps"};
    for (size_t i = 0; i < sizeof(subdirs) / sizeof(subdirs[0]); i++) {
        char sub[heapstore_LOG_MAX_PATH];
        snprintf(sub, sizeof(sub), "%s/%s", get_log_base_path(), subdirs[i]);
        heapstore_dir_clean(sub, cutoff_time, freed_bytes, dry_run);
    }
    airy_mtx_unlock(&s_log_lock);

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

bool heapstore_log_is_healthy(void)
{
    return s_initialized && s_main_log_file != NULL;
}
