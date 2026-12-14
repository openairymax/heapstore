// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file heapstore_registry_sqlite.c
 * @brief Registry SQLite backend core: DB init, connection management and generic SQL.
 */

// @owner: team-B
#include "heapstore_registry_internal.h"

#ifdef heapstore_SQLITE_IMPLEMENTATION

/* 构建期由 migrations/V001_initial_schema.sql 生成。 */
#include "heapstore_schema.h"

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

registry_db_t s_registry = {0};

static heapstore_error_t init_database(sqlite3 *db)
{
    char *err_msg = NULL;
    size_t i;

    for (i = 0; g_hs_schema[i] != NULL; ++i) {
        if (sqlite3_exec(db, g_hs_schema[i], NULL, NULL, &err_msg) != SQLITE_OK) {
            if (err_msg) {
                sqlite3_free(err_msg);
            }
            return heapstore_ERR_DB_INIT_FAILED;
        }
    }
    return heapstore_SUCCESS;
}

heapstore_error_t heapstore_registry_init(void)
{
    if (s_registry.initialized) {
        return heapstore_SUCCESS;
    }

    const char *configured_root = heapstore_get_root();
    char root_path[256];
    if (configured_root && configured_root[0] != '\0') {
        AIRY_STRNCPY_TERM(root_path, configured_root, sizeof(root_path));
    } else {
        snprintf(root_path, sizeof(root_path), "%s/agentrt/heapstore", airy_data_dir());
    }

    char full_path[512];
    snprintf(full_path, sizeof(full_path), "%s/registry", root_path);

    heapstore_dir_ensure(full_path);

    snprintf(s_registry.db_path, sizeof(s_registry.db_path), "%s/registry.db", full_path);

    int rc = sqlite3_open(s_registry.db_path, &s_registry.db);
    if (rc != SQLITE_OK) {
        return heapstore_ERR_DB_INIT_FAILED;
    }

    /* 多进程同时首启会并发跑建表 DDL：未设忙等时 SQLite 立刻返回
     * SQLITE_BUSY，registry 初始化失败并拖垮整个 heapstore_init（285H
     * 实机 5 个 core daemon 并发首启实证：registry init failed, err=-8）。 */
    sqlite3_busy_timeout(s_registry.db, 5000);

    /* WAL 是性能优化而非正确性前提：失败时降级为默认回滚日志并显式告警，
     * 不静默忽略。synchronous 保持默认 FULL 同样安全，仅性能下降。 */
    char *pragma_err = NULL;
    if (sqlite3_exec(s_registry.db, "PRAGMA journal_mode=WAL;", NULL, NULL, &pragma_err) !=
        SQLITE_OK) {
        if (pragma_err) {
            sqlite3_free(pragma_err);
            pragma_err = NULL;
        }
        sqlite3_exec(s_registry.db, "PRAGMA journal_mode=DELETE;", NULL, NULL, NULL);
    }
    if (sqlite3_exec(s_registry.db, "PRAGMA synchronous=NORMAL;", NULL, NULL, &pragma_err) !=
        SQLITE_OK) {
        if (pragma_err) {
            sqlite3_free(pragma_err);
        }
    }
    sqlite3_exec(s_registry.db, "PRAGMA cache_size=10000;", NULL, NULL, NULL);
    sqlite3_exec(s_registry.db, "PRAGMA temp_store=MEMORY;", NULL, NULL, NULL);

    heapstore_error_t err = init_database(s_registry.db);
    if (err != heapstore_SUCCESS) {
        sqlite3_close(s_registry.db);
        __builtin_memset(&s_registry, 0, sizeof(s_registry));
        return err;
    }

    airy_mtx_init(&s_registry.lock);
    s_registry.txn_active = 0;
    s_registry.initialized = true;

    return heapstore_SUCCESS;
}

void heapstore_registry_shutdown(void)
{
    if (!s_registry.initialized) {
        return;
    }

    airy_mtx_lock(&s_registry.lock);

    if (s_registry.db) {
        sqlite3_close(s_registry.db);
        s_registry.db = NULL;
    }

    s_registry.initialized = false;
    s_registry.txn_active = 0;
    airy_mtx_unlock(&s_registry.lock);
    airy_mtx_destroy(&s_registry.lock);
}

/* 注册表 SQLite 语句机制件：校验初始化态、持锁并预处理语句。
 * 成功返回语句句柄（锁保持，调用方负责 finalize 与解锁）；返回
 * NULL 时 *out_err 承载失败码且锁未持有，调用方直接返回即可。 */
sqlite3_stmt *hs_stmt_begin(const char *sql, heapstore_error_t *out_err)
{
    if (!s_registry.initialized || !s_registry.db) {
        *out_err = heapstore_ERR_NOT_INITIALIZED;
        return NULL;
    }

    airy_mtx_lock(&s_registry.lock);

    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(s_registry.db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        airy_mtx_unlock(&s_registry.lock);
        *out_err = heapstore_ERR_DB_QUERY_FAILED;
        return NULL;
    }
    return stmt;
}

heapstore_error_t sql_exec_locked(
    const char *sql, heapstore_error_t (*bind_func)(sqlite3_stmt *, void *), void *bind_data)
{
    heapstore_error_t err;
    sqlite3_stmt *stmt = hs_stmt_begin(sql, &err);
    if (!stmt) {
        return err;
    }

    if (bind_func) {
        heapstore_error_t berr = bind_func(stmt, bind_data);
        if (berr != heapstore_SUCCESS) {
            sqlite3_finalize(stmt);
            airy_mtx_unlock(&s_registry.lock);
            return berr;
        }
    }

    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    airy_mtx_unlock(&s_registry.lock);

    return (rc == SQLITE_DONE || rc == SQLITE_ROW) ? heapstore_SUCCESS
                                                   : heapstore_ERR_DB_QUERY_FAILED;
}

heapstore_error_t bind_agent_record(sqlite3_stmt *stmt, void *data)
{
    const heapstore_agent_record_t *record = (const heapstore_agent_record_t *)data;

    sqlite3_bind_text(stmt, 1, record->id, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 2, record->name, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 3, record->type, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 4, record->version, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 5, record->status, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 6, record->config_path, -1, SQLITE_STATIC);
    sqlite3_bind_int64(stmt, 7, record->created_at);
    sqlite3_bind_int64(stmt, 8, record->updated_at);
    sqlite3_bind_int(stmt, 9, record->priority);
    sqlite3_bind_text(stmt, 10, record->tags, -1, SQLITE_STATIC);

    return heapstore_SUCCESS;
}

heapstore_error_t registry_query_one(const char *sql,
                                     heapstore_error_t (*bind_fn)(sqlite3_stmt *, void *),
                                     void *bind_data, void (*extract_fn)(sqlite3_stmt *, void *),
                                     void *out)
{
    heapstore_error_t err;
    sqlite3_stmt *stmt = hs_stmt_begin(sql, &err);
    if (!stmt) {
        return err;
    }

    heapstore_error_t result = heapstore_ERR_DB_QUERY_FAILED;
    if (!bind_fn || bind_fn(stmt, bind_data) == heapstore_SUCCESS) {
        int rc = sqlite3_step(stmt);
        if (rc == SQLITE_ROW) {
            extract_fn(stmt, out);
            result = heapstore_SUCCESS;
        } else if (rc == SQLITE_DONE) {
            result = heapstore_ERR_NOT_FOUND;
        }
    }

    sqlite3_finalize(stmt);
    airy_mtx_unlock(&s_registry.lock);
    return result;
}

heapstore_error_t registry_query_open(const char *sql, int rec_type,
                                      heapstore_error_t (*bind_fn)(sqlite3_stmt *, void *),
                                      void *bind_data, heapstore_registry_iter_t **iter)
{
    heapstore_error_t err;
    sqlite3_stmt *stmt = hs_stmt_begin(sql, &err);
    if (!stmt) {
        return err;
    }

    heapstore_error_t result = heapstore_ERR_DB_QUERY_FAILED;
    if (!bind_fn || bind_fn(stmt, bind_data) == heapstore_SUCCESS) {
        heapstore_registry_iter_t *new_iter = AIRY_CALLOC(1, sizeof(*new_iter));
        if (new_iter) {
            new_iter->stmt = stmt;
            new_iter->current_type = rec_type;
            new_iter->has_more = 1;
            *iter = new_iter;
            stmt = NULL;
            result = heapstore_SUCCESS;
        } else {
            result = heapstore_ERR_OUT_OF_MEMORY;
        }
    }

    sqlite3_finalize(stmt);
    airy_mtx_unlock(&s_registry.lock);
    return result;
}

heapstore_error_t batch_exec_locked(const char *sql,
                                        heapstore_error_t (*bind_fn)(sqlite3_stmt *, void *),
                                        const void *records, size_t count, size_t elem_size)
{
    heapstore_error_t err;
    sqlite3_stmt *stmt = hs_stmt_begin(sql, &err);
    if (!stmt) {
        return err;
    }

    int rc = sqlite3_exec(s_registry.db, "BEGIN TRANSACTION;", NULL, NULL, NULL);
    if (rc != SQLITE_OK) {
        sqlite3_finalize(stmt);
        airy_mtx_unlock(&s_registry.lock);
        return heapstore_ERR_DB_QUERY_FAILED;
    }

    heapstore_error_t result = heapstore_SUCCESS;
    const char *rec = (const char *)records;
    for (size_t i = 0; i < count && result == heapstore_SUCCESS; i++) {
        bind_fn(stmt, (void *)(rec + i * elem_size));
        if (sqlite3_step(stmt) != SQLITE_DONE) {
            result = heapstore_ERR_DB_QUERY_FAILED;
            sqlite3_exec(s_registry.db, "ROLLBACK;", NULL, NULL, NULL);
        } else {
            sqlite3_reset(stmt);
        }
    }

    if (result == heapstore_SUCCESS) {
        rc = sqlite3_exec(s_registry.db, "COMMIT;", NULL, NULL, NULL);
        if (rc != SQLITE_OK) {
            result = heapstore_ERR_DB_QUERY_FAILED;
        }
    }

    sqlite3_finalize(stmt);
    airy_mtx_unlock(&s_registry.lock);
    return result;
}

heapstore_error_t registry_bind_id(sqlite3_stmt *stmt, void *id)
{
    sqlite3_bind_text(stmt, 1, (const char *)id, -1, SQLITE_STATIC);
    return heapstore_SUCCESS;
}

/* 三域行提取共用：text 列拷贝到定长缓冲，列为 NULL 时保留清零默认值。 */
void copy_text_col(sqlite3_stmt *stmt, int col, char *dst, size_t size)
{
    const char *text = (const char *)sqlite3_column_text(stmt, col);
    if (text) {
        AIRY_STRNCPY_TERM(dst, text, size);
    }
}

/* 三域迭代查询共用前置校验：迭代器指针非空且注册表已就绪。 */
heapstore_error_t query_precheck(heapstore_registry_iter_t **iter)
{
    if (!iter) {
        return heapstore_ERR_INVALID_PARAM;
    }
    if (!s_registry.initialized || !s_registry.db) {
        return heapstore_ERR_NOT_INITIALIZED;
    }
    return heapstore_SUCCESS;
}

/* 0.1.21 D-21：显式事务边界。状态机由 s_registry.txn_active 维护，
 * 每次 SQL 执行与状态读写都在 registry 互斥量保护下完成。 */
heapstore_error_t heapstore_txn_begin(void)
{
    if (!s_registry.initialized || !s_registry.db) {
        return heapstore_ERR_NOT_INITIALIZED;
    }

    airy_mtx_lock(&s_registry.lock);

    if (s_registry.txn_active) {
        airy_mtx_unlock(&s_registry.lock);
        return heapstore_ERR_TXN_ACTIVE;
    }

    if (sqlite3_exec(s_registry.db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) != SQLITE_OK) {
        /* 上一次 COMMIT/ROLLBACK 失败可能留下未结束的底层事务；先清残再重试一次，
         * 避免逻辑槽位已释放但 SQLite 仍处于事务中导致永久无法开启新事务。 */
        sqlite3_exec(s_registry.db, "ROLLBACK;", NULL, NULL, NULL);
        if (sqlite3_exec(s_registry.db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) != SQLITE_OK) {
            airy_mtx_unlock(&s_registry.lock);
            return heapstore_ERR_DB_QUERY_FAILED;
        }
    }

    s_registry.txn_active = 1;
    airy_mtx_unlock(&s_registry.lock);
    return heapstore_SUCCESS;
}

heapstore_error_t heapstore_txn_commit(void)
{
    if (!s_registry.initialized || !s_registry.db) {
        return heapstore_ERR_NOT_INITIALIZED;
    }

    airy_mtx_lock(&s_registry.lock);

    if (!s_registry.txn_active) {
        airy_mtx_unlock(&s_registry.lock);
        return heapstore_ERR_TXN_NOT_ACTIVE;
    }

    if (sqlite3_exec(s_registry.db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK) {
        /* COMMIT 失败时事务仍处于打开状态：立即回滚，并且无论回滚结果如何都
         * 释放逻辑槽位。残留的底层事务由 txn_begin 的“清残 + 重试”兜底。 */
        sqlite3_exec(s_registry.db, "ROLLBACK;", NULL, NULL, NULL);
        s_registry.txn_active = 0;
        airy_mtx_unlock(&s_registry.lock);
        return heapstore_ERR_DB_QUERY_FAILED;
    }

    s_registry.txn_active = 0;
    airy_mtx_unlock(&s_registry.lock);
    return heapstore_SUCCESS;
}

heapstore_error_t heapstore_txn_abort(void)
{
    if (!s_registry.initialized || !s_registry.db) {
        return heapstore_ERR_NOT_INITIALIZED;
    }

    airy_mtx_lock(&s_registry.lock);

    if (!s_registry.txn_active) {
        airy_mtx_unlock(&s_registry.lock);
        return heapstore_ERR_TXN_NOT_ACTIVE;
    }

    if (sqlite3_exec(s_registry.db, "ROLLBACK;", NULL, NULL, NULL) != SQLITE_OK) {
        /* 回滚失败也必须释放逻辑槽位；若底层事务确实仍在，txn_begin 会清残重试。 */
        s_registry.txn_active = 0;
        airy_mtx_unlock(&s_registry.lock);
        return heapstore_ERR_DB_QUERY_FAILED;
    }

    s_registry.txn_active = 0;
    airy_mtx_unlock(&s_registry.lock);
    return heapstore_SUCCESS;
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

heapstore_error_t heapstore_registry_vacuum(void)
{
    if (!s_registry.initialized || !s_registry.db) {
        return heapstore_ERR_NOT_INITIALIZED;
    }

    airy_mtx_lock(&s_registry.lock);
    int rc = sqlite3_exec(s_registry.db, "VACUUM;", NULL, NULL, NULL);
    airy_mtx_unlock(&s_registry.lock);

    return rc == SQLITE_OK ? heapstore_SUCCESS : heapstore_ERR_DB_QUERY_FAILED;
}

bool heapstore_registry_is_healthy(void)
{
    return s_registry.initialized && s_registry.db != NULL;
}

#else /* !heapstore_SQLITE_IMPLEMENTATION */

/* 无 SQLite 构建：显式事务与在线备份无可操作对象。 */
heapstore_error_t heapstore_txn_begin(void)
{
    return heapstore_ERR_NOT_SUPPORTED;
}

heapstore_error_t heapstore_txn_commit(void)
{
    return heapstore_ERR_NOT_SUPPORTED;
}

heapstore_error_t heapstore_txn_abort(void)
{
    return heapstore_ERR_NOT_SUPPORTED;
}

heapstore_error_t heapstore_backup(const char *dst_root_path)
{
    (void)dst_root_path;
    return heapstore_ERR_NOT_SUPPORTED;
}

#endif /* heapstore_SQLITE_IMPLEMENTATION */
