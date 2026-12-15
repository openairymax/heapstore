// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file heapstore_registry_backup.c
 * @brief Registry 整库在线备份域与落盘原子替换原语。
 *
 * 承接 sqlite3_backup_* 在线备份、临时库落盘 fsync、原子替换与目录项同步；
 * 无 SQLite 构建下返回不支持。注册表生命周期与事务控制仍在
 * heapstore_registry_sqlite.c。
 */

// @owner: team-B
#include "heapstore_registry_internal.h"

#ifdef heapstore_SQLITE_IMPLEMENTATION

#include <stdio.h>
#if defined(_WIN32)
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

/* 备份落盘：目标文件必须“写临时文件 → fsync → 原子替换 → fsync 目录”，
 * 否则崩溃/断电后可能留下半写文件，旧备份也已被破坏。 */
static int hs_sync_file(const char *path)
{
#if defined(_WIN32)
    /* FlushFileBuffers 要求句柄具有写权限，GENERIC_READ 下会失败。 */
    HANDLE h = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return -1;
    }
    int rc = FlushFileBuffers(h) ? 0 : -1;
    CloseHandle(h);
    return rc;
#else
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return -1;
    }
    int rc = fsync(fd);
    close(fd);
    return rc;
#endif
}

static int hs_replace_file(const char *tmp_path, const char *dst_path)
{
#if defined(_WIN32)
    return MoveFileExA(tmp_path, dst_path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) ? 0
                                                                                              : -1;
#else
    return rename(tmp_path, dst_path);
#endif
}

static void hs_sync_dir(const char *dir_path)
{
#if !defined(_WIN32)
    int fd = open(dir_path, O_RDONLY);
    if (fd >= 0) {
        (void)fsync(fd);
        close(fd);
    }
#else
    (void)dir_path;
#endif
}

/* 0.1.21 D-21：整库在线备份。sqlite3_backup_* 从活动连接读取页面，
 * 因此 WAL 中已提交的内容也会被包含。备份期间持有 registry 互斥量，
 * 阻塞本进程内的并发写，保证快照一致。 */
heapstore_error_t heapstore_backup(const char *dst_root_path)
{
    if (!dst_root_path || dst_root_path[0] == '\0') {
        return heapstore_ERR_INVALID_PARAM;
    }
    if (!s_registry.initialized || !s_registry.db) {
        return heapstore_ERR_NOT_INITIALIZED;
    }

    char dst_dir[heapstore_MAX_PATH_LEN];
    char dst_path[heapstore_MAX_PATH_LEN];
    char tmp_path[heapstore_MAX_PATH_LEN];
    int n = snprintf(dst_dir, sizeof(dst_dir), "%s/registry", dst_root_path);
    if (n < 0 || (size_t)n >= sizeof(dst_dir)) {
        return heapstore_ERR_INVALID_PARAM;
    }
    n = snprintf(dst_path, sizeof(dst_path), "%s/registry.db", dst_dir);
    if (n < 0 || (size_t)n >= sizeof(dst_path)) {
        return heapstore_ERR_INVALID_PARAM;
    }
    n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", dst_path);
    if (n < 0 || (size_t)n >= sizeof(tmp_path)) {
        return heapstore_ERR_INVALID_PARAM;
    }

    if (!heapstore_dir_ensure(dst_dir)) {
        return heapstore_ERR_DIR_CREATE_FAILED;
    }

    airy_mtx_lock(&s_registry.lock);

    /* 显式事务中的连接做在线备份会读到未提交状态或持续 BUSY：
     * 在锁内直接拒绝，要求调用方先提交/回滚。 */
    if (s_registry.txn_active) {
        airy_mtx_unlock(&s_registry.lock);
        return heapstore_ERR_INVALID_PARAM;
    }

    /* 清理上次异常遗留的临时文件，确保备份从空库开始。 */
    remove(tmp_path);

    sqlite3 *dst_db = NULL;
    if (sqlite3_open(tmp_path, &dst_db) != SQLITE_OK) {
        if (dst_db) {
            sqlite3_close(dst_db);
        }
        airy_mtx_unlock(&s_registry.lock);
        remove(tmp_path);
        return heapstore_ERR_DB_INIT_FAILED;
    }

    heapstore_error_t result = heapstore_SUCCESS;
    sqlite3_backup *backup = sqlite3_backup_init(dst_db, "main", s_registry.db, "main");
    if (!backup) {
        result = heapstore_ERR_DB_QUERY_FAILED;
    } else {
        int rc;
        int retries = 0;
        do {
            rc = sqlite3_backup_step(backup, -1);
            if ((rc == SQLITE_BUSY || rc == SQLITE_LOCKED) && ++retries < 100) {
                sqlite3_sleep(10);
            } else {
                break;
            }
        } while (1);

        int finish_rc = sqlite3_backup_finish(backup);
        if (rc != SQLITE_DONE || finish_rc != SQLITE_OK) {
            result = heapstore_ERR_DB_QUERY_FAILED;
        }
    }

    if (sqlite3_close(dst_db) != SQLITE_OK && result == heapstore_SUCCESS) {
        result = heapstore_ERR_DB_QUERY_FAILED;
    }

    if (result == heapstore_SUCCESS) {
        /* 先确保临时库内容落盘，再原子替换，最后同步目录项。
         * 同步与替换仍持锁：并发备份共用同一 tmp 路径，锁外替换会互相覆盖。 */
        if (hs_sync_file(tmp_path) != 0 || hs_replace_file(tmp_path, dst_path) != 0) {
            result = heapstore_ERR_DB_QUERY_FAILED;
        } else {
            hs_sync_dir(dst_dir);
            /* 旧备份可能是 WAL 模式，残留的 -wal/-shm 会被误重放到新文件上。 */
            char side[heapstore_MAX_PATH_LEN];
            if (snprintf(side, sizeof(side), "%s-wal", dst_path) < (int)sizeof(side))
                remove(side);
            if (snprintf(side, sizeof(side), "%s-shm", dst_path) < (int)sizeof(side))
                remove(side);
        }
    }

    if (result != heapstore_SUCCESS) {
        /* 只清理临时文件：目标路径可能仍是上一份有效备份，不能误删。 */
        remove(tmp_path);
    }

    airy_mtx_unlock(&s_registry.lock);
    return result;
}

#else /* !heapstore_SQLITE_IMPLEMENTATION */

/* 无 SQLite 构建：在线备份无可操作对象。 */
heapstore_error_t heapstore_backup(const char *dst_root_path)
{
    (void)dst_root_path;
    return heapstore_ERR_NOT_SUPPORTED;
}

#endif /* heapstore_SQLITE_IMPLEMENTATION */
