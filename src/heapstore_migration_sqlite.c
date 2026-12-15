// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file heapstore_migration_sqlite.c
 * @brief AgentRT heapstore schema migration 的 SQLite 列操作域。
 *
 * 自 heapstore_migration.c 拆出（G24 单文件体量）：承载迁移步骤对
 * registry.db 的列探测、加列、删列重建与行数统计；版本管理与步骤执行
 * 引擎仍在 heapstore_migration.c，前向步骤在 heapstore_migration_forward.c。
 */

// @owner: team-C
#include "heapstore_migration_internal.h"

#include <stdio.h>
#include <string.h>

#ifdef AIRY_HAS_SQLITE3

sqlite3 *mig_db_open(void)
{
    char db_path[heapstore_MAX_PATH_LEN];
    mig_db_path(db_path, sizeof(db_path));

    sqlite3 *db = NULL;
    if (sqlite3_open_v2(db_path, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL) !=
        SQLITE_OK) {
        if (db) {
            sqlite3_close(db);
        }
        return NULL;
    }
    return db;
}

bool mig_table_has_column(sqlite3 *db, const char *table, const char *column)
{
    char sql[192];
    snprintf(sql, sizeof(sql), "PRAGMA table_info(%s);", table);

    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        return false;
    }

    bool found = false;
    int rc;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        const char *name = (const char *)sqlite3_column_text(stmt, 1);
        if (name && strcmp(name, column) == 0) {
            found = true;
            break;
        }
    }
    sqlite3_finalize(stmt);
    return found;
}

static heapstore_error_t mig_count_rows(sqlite3 *db, const char *table, uint64_t *out)
{
    char sql[256];
    snprintf(sql, sizeof(sql), "SELECT COUNT(*) FROM %s;", table);
    *out = 0;
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK &&
        sqlite3_step(stmt) == SQLITE_ROW) {
        *out = (uint64_t)sqlite3_column_int64(stmt, 0);
    }
    if (stmt) {
        sqlite3_finalize(stmt);
    }
    return heapstore_SUCCESS;
}

heapstore_error_t mig_add_column(sqlite3 *db, const char *table, const char *column,
                                 const char *column_def, uint64_t *records_affected)
{
    if (mig_table_has_column(db, table, column)) {
        *records_affected = 0;
        return heapstore_SUCCESS;
    }

    char sql[256];
    snprintf(sql, sizeof(sql), "ALTER TABLE %s ADD COLUMN %s;", table, column_def);

    char *err_msg = NULL;
    int rc = sqlite3_exec(db, sql, NULL, NULL, &err_msg);
    if (rc != SQLITE_OK) {
        sqlite3_free(err_msg);
        return heapstore_ERR_DB_QUERY_FAILED;
    }
    if (err_msg) {
        sqlite3_free(err_msg);
    }
    return mig_count_rows(db, table, records_affected);
}

static heapstore_error_t mig_exec(sqlite3 *db, const char *sql, bool rollback_on_fail)
{
    char *err_msg = NULL;
    int rc = sqlite3_exec(db, sql, NULL, NULL, &err_msg);
    if (err_msg) {
        sqlite3_free(err_msg);
    }
    if (rc != SQLITE_OK) {
        if (rollback_on_fail) {
            sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        }
        return heapstore_ERR_DB_QUERY_FAILED;
    }
    return heapstore_SUCCESS;
}

static heapstore_error_t mig_keep_cols(sqlite3 *db, const char *table,
                                       const char *const *drop_columns, size_t drop_count,
                                       char *keep_cols, size_t keep_size)
{
    char sql[192];
    snprintf(sql, sizeof(sql), "PRAGMA table_info(%s);", table);
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        return heapstore_ERR_DB_QUERY_FAILED;
    }
    int rc;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        const char *name = (const char *)sqlite3_column_text(stmt, 1);
        if (!name) {
            continue;
        }
        bool drop = false;
        for (size_t i = 0; i < drop_count; i++) {
            if (strcmp(name, drop_columns[i]) == 0) {
                drop = true;
                break;
            }
        }
        if (drop) {
            continue;
        }
        if (keep_cols[0]) {
            strncat(keep_cols, ", ", keep_size - strlen(keep_cols) - 1);
        }
        strncat(keep_cols, name, keep_size - strlen(keep_cols) - 1);
    }
    sqlite3_finalize(stmt);
    if (keep_cols[0] == '\0') {
        return heapstore_ERR_DB_QUERY_FAILED;
    }
    return heapstore_SUCCESS;
}

static void mig_restore_idx(sqlite3 *db, const char *table)
{
    if (strcmp(table, "agents") == 0) {
        sqlite3_exec(db, "CREATE INDEX IF NOT EXISTS idx_agent_type ON agents(type);", NULL, NULL,
                     NULL);
    } else if (strcmp(table, "sessions") == 0) {
        sqlite3_exec(db, "CREATE INDEX IF NOT EXISTS idx_session_user ON sessions(user_id);", NULL,
                     NULL, NULL);
    }
}

/**
 * Only runs if the column exists; restores the table and indexes afterwards.
 */
heapstore_error_t mig_drop_columns(sqlite3 *db, const char *table,
                                   const char *const *drop_columns, size_t drop_count,
                                   uint64_t *records_affected)
{
    *records_affected = 0;

    char keep_cols[1024] = {0};
    if (mig_keep_cols(db, table, drop_columns, drop_count, keep_cols, sizeof(keep_cols)) !=
        heapstore_SUCCESS) {
        return heapstore_ERR_DB_QUERY_FAILED;
    }

    if (mig_exec(db, "BEGIN;", false) != heapstore_SUCCESS) {
        return heapstore_ERR_DB_QUERY_FAILED;
    }

    char sql[1200];
    snprintf(sql, sizeof(sql), "CREATE TABLE %s_tmp AS SELECT %s FROM %s;", table, keep_cols,
             table);
    if (mig_exec(db, sql, true) != heapstore_SUCCESS) {
        return heapstore_ERR_DB_QUERY_FAILED;
    }

    snprintf(sql, sizeof(sql), "DROP TABLE %s;", table);
    if (mig_exec(db, sql, true) != heapstore_SUCCESS) {
        return heapstore_ERR_DB_QUERY_FAILED;
    }

    snprintf(sql, sizeof(sql), "ALTER TABLE %s_tmp RENAME TO %s;", table, table);
    if (mig_exec(db, sql, true) != heapstore_SUCCESS) {
        return heapstore_ERR_DB_QUERY_FAILED;
    }

    mig_restore_idx(db, table);

    if (mig_exec(db, "COMMIT;", true) != heapstore_SUCCESS) {
        return heapstore_ERR_DB_QUERY_FAILED;
    }

    return mig_count_rows(db, table, records_affected);
}

#endif /* AIRY_HAS_SQLITE3 */
