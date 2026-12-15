// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file heapstore_migration.c
 * @brief AgentRT heapstore schema versioning and data migration: version
 *        detection, shared helpers and step execution engine.
 *
 * Functional domain after heapstore_migration.c split:
 * - version management of the heapstore data format (.schema_version)
 * - SQLite column operations live in heapstore_migration_sqlite.c
 * - forward steps live in heapstore_migration_forward.c
 */

// @owner: team-C
#include "heapstore_migration_internal.h"

#include "utils.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifndef _WIN32
#include <unistd.h>
#else
#include <io.h>
#include <process.h>
#endif

#include "airy_memory.h"
#include "platform.h"

void mig_get_version_file_path(char *buffer, size_t buffer_size)
{
    const char *root = heapstore_get_root();
    snprintf(buffer, buffer_size, "%s/%s", root, HEAPSTORE_MIGRATION_VERSION_FILE);
}

static int mig_fsync_file(FILE *f)
{
    if (fflush(f) != 0) {
        return -1;
    }
#ifndef _WIN32
    return fsync(fileno(f));
#else
    return _commit(_fileno(f));
#endif
}

heapstore_error_t mig_backup_data_file(const char *file_path)
{
    char backup_path[heapstore_MAX_PATH_LEN];
    snprintf(backup_path, sizeof(backup_path), "%s%s", file_path,
             HEAPSTORE_MIGRATION_BACKUP_SUFFIX);

    FILE *src = fopen(file_path, "rb");
    if (!src) {
        return heapstore_ERR_FILE_OPEN_FAILED;
    }

    FILE *dst = fopen(backup_path, "wb");
    if (!dst) {
        fclose(src);
        return heapstore_ERR_FILE_OPEN_FAILED;
    }

    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), src)) > 0) {
        if (fwrite(buf, 1, n, dst) != n) {
            fclose(src);
            fclose(dst);
            return heapstore_ERR_FILE_OPERATION_FAILED;
        }
    }

    if (ferror(src)) {
        /* Read error mid-copy: the backup would be silently truncated. */
        fclose(src);
        fclose(dst);
        return heapstore_ERR_FILE_OPERATION_FAILED;
    }

    if (mig_fsync_file(dst) != 0) {
        fclose(src);
        fclose(dst);
        return heapstore_ERR_FILE_OPERATION_FAILED;
    }

    fclose(src);
    fclose(dst);
    return heapstore_SUCCESS;
}

heapstore_error_t mig_restore_data_file(const char *file_path)
{
    char backup_path[heapstore_MAX_PATH_LEN];
    snprintf(backup_path, sizeof(backup_path), "%s%s", file_path,
             HEAPSTORE_MIGRATION_BACKUP_SUFFIX);

    if (heapstore_atomic_replace(backup_path, file_path) != 0) {
        return heapstore_ERR_FILE_OPERATION_FAILED;
    }
    return heapstore_SUCCESS;
}

void mig_cleanup_backup_file(const char *file_path)
{
    char backup_path[heapstore_MAX_PATH_LEN];
    snprintf(backup_path, sizeof(backup_path), "%s%s", file_path,
             HEAPSTORE_MIGRATION_BACKUP_SUFFIX);
    remove(backup_path);
}

void mig_db_path(char *buffer, size_t buffer_size)
{
    const char *root = heapstore_get_root();
    snprintf(buffer, buffer_size, "%s%s", root, HEAPSTORE_MIGRATION_DB_REL_PATH);
}

heapstore_error_t mig_entry_begin(uint32_t *current_version)
{
    if (!heapstore_ready()) {
        return heapstore_ERR_NOT_INITIALIZED;
    }
    return heapstore_migration_get_version(current_version);
}

void mig_report_noop(heapstore_migration_report_t *report, uint32_t version)
{
    if (!report) {
        return;
    }
    AIRY_MEMSET(report, 0, sizeof(*report));
    report->from_version = version;
    report->to_version = version;
    report->success = true;
}

heapstore_error_t mig_apply_cols(const mig_col_op_t *ops, size_t op_count,
                                 uint64_t *records_affected)
{
    *records_affected = 0;

#ifndef AIRY_HAS_SQLITE3
    (void)ops;
    (void)op_count;
    /* 无 SQLite 后端时迁移无法执行；返回成功会让上层误以为列已应用。 */
    return heapstore_ERR_NOT_SUPPORTED;
#else
    char db_path[heapstore_MAX_PATH_LEN];
    struct stat st;
    mig_db_path(db_path, sizeof(db_path));
    if (stat(db_path, &st) != 0) {
        return heapstore_SUCCESS;
    }

    heapstore_error_t err = mig_backup_data_file(db_path);
    if (err != heapstore_SUCCESS) {
        return err;
    }

    sqlite3 *db = mig_db_open();
    if (!db) {
        mig_restore_data_file(db_path);
        return heapstore_ERR_DB_INIT_FAILED;
    }

    uint64_t affected = 0;
    uint64_t op_affected = 0;
    for (size_t i = 0; i < op_count; i++) {
        const mig_col_op_t *op = &ops[i];
        if (op->drop_columns) {
            err = mig_drop_columns(db, op->table, op->drop_columns, op->drop_count,
                                   &op_affected);
        } else {
            err = mig_add_column(db, op->table, op->column, op->column_def, &op_affected);
        }
        if (err != heapstore_SUCCESS) {
            sqlite3_close(db);
            mig_restore_data_file(db_path);
            return err;
        }
        affected += op_affected;
    }

    sqlite3_close(db);
    mig_cleanup_backup_file(db_path);
    *records_affected = affected;
    return heapstore_SUCCESS;
#endif
}

heapstore_error_t heapstore_migration_get_version(uint32_t *version)
{
    if (!version) {
        return heapstore_ERR_INVALID_PARAM;
    }

    if (!heapstore_ready()) {
        return heapstore_ERR_NOT_INITIALIZED;
    }

    char version_path[heapstore_MAX_PATH_LEN];
    mig_get_version_file_path(version_path, sizeof(version_path));

    FILE *f = fopen(version_path, "r");
    if (!f) {
        if (errno == ENOENT) {
            /* Fresh install: no version file means schema version 0. */
            *version = 0;
            return heapstore_SUCCESS;
        }
        /* Any other open failure must not be mistaken for "version 0". */
        return heapstore_ERR_FILE_OPEN_FAILED;
    }

    char ver_buf[32];
    if (fgets(ver_buf, sizeof(ver_buf), f) == NULL) {
        /* Empty or unreadable file: corrupted, not "version 0". */
        fclose(f);
        return heapstore_ERR_FILE_CORRUPT;
    }
    fclose(f);

    errno = 0;
    char *end = NULL;
    unsigned long val = strtoul(ver_buf, &end, 10);
    if (end == ver_buf || errno == ERANGE) {
        return heapstore_ERR_FILE_CORRUPT;
    }

    /* Reject sign prefixes: strtoul would silently negate "-5" into a huge
     * value that could mask a schema mismatch. */
    const char *scan = ver_buf;
    while (*scan == ' ' || *scan == '\t' || *scan == '\r' || *scan == '\n') {
        scan++;
    }
    if (*scan < '0' || *scan > '9') {
        return heapstore_ERR_FILE_CORRUPT;
    }

    /* Only whitespace may follow the number; anything else is corruption. */
    while (*end != '\0') {
        if (*end != ' ' && *end != '\t' && *end != '\r' && *end != '\n') {
            return heapstore_ERR_FILE_CORRUPT;
        }
        end++;
    }

    *version = (uint32_t)val;
    return heapstore_SUCCESS;
}

heapstore_error_t heapstore_migration_set_version(uint32_t version)
{
    if (!heapstore_ready()) {
        return heapstore_ERR_NOT_INITIALIZED;
    }

    char version_path[heapstore_MAX_PATH_LEN];
    mig_get_version_file_path(version_path, sizeof(version_path));

    /* 多进程同时首启会并发写同一个 .tmp：先完成者将其 rename 走，后到者写进
     * 的是已脱离目录的 inode，随后的 rename 必报 ENOENT 使 init 失败（285H
     * 实机 5 个 core daemon 并发首启实证：schema version check FAILED）。
     * 临时名带 pid 隔离；目标内容恒为同一版本号，重复 rename 幂等。 */
    char tmp_path[heapstore_MAX_PATH_LEN];
#ifdef _WIN32
    long pid = (long)_getpid();
#else
    long pid = (long)getpid();
#endif
    int printed = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%ld", version_path, pid);
    if (printed < 0 || (size_t)printed >= sizeof(tmp_path)) {
        return heapstore_ERR_CONFIG_INVALID;
    }

    /* Atomic replace: a crash mid-update must never leave an empty or
     * partially written version file behind (it would look like corruption,
     * or worse, force a wrong schema version on the next start). */
    FILE *f = fopen(tmp_path, "w");
    if (!f) {
        return heapstore_ERR_FILE_OPEN_FAILED;
    }

    if (fprintf(f, "%u\n", version) < 0 || mig_fsync_file(f) != 0) {
        fclose(f);
        remove(tmp_path);
        return heapstore_ERR_FILE_OPERATION_FAILED;
    }

    if (fclose(f) != 0) {
        remove(tmp_path);
        return heapstore_ERR_FILE_OPERATION_FAILED;
    }

    if (heapstore_atomic_replace(tmp_path, version_path) != 0) {
        remove(tmp_path);
        return heapstore_ERR_FILE_OPERATION_FAILED;
    }

    return heapstore_SUCCESS;
}

heapstore_error_t heapstore_migration_check(bool *needs_migration, uint32_t *current_version)
{
    if (!needs_migration) {
        return heapstore_ERR_INVALID_PARAM;
    }

    uint32_t disk_version = 0;
    heapstore_error_t err = heapstore_migration_get_version(&disk_version);
    if (err != heapstore_SUCCESS) {
        return err;
    }

    if (current_version) {
        *current_version = disk_version;
    }

    if (disk_version == 0) {

        *needs_migration = false;
        return heapstore_migration_set_version(HEAPSTORE_SCHEMA_VERSION_CURRENT);
    }

    *needs_migration = (disk_version < HEAPSTORE_SCHEMA_VERSION_CURRENT);
    return heapstore_SUCCESS;
}

/**
  * @brief Fill the report header and allocate the per-step array.
 */
static void mig_report_prepare(heapstore_migration_report_t *report, uint32_t from_version,
                               uint32_t to_version, size_t step_count)
{
    if (!report) {
        return;
    }

    AIRY_MEMSET(report, 0, sizeof(*report));
    report->from_version = from_version;
    report->to_version = to_version;
    report->step_count = step_count;
    report->steps = (heapstore_migration_step_t *)AIRY_MALLOC(
        step_count * sizeof(heapstore_migration_step_t));
    if (report->steps) {
        AIRY_MEMSET(report->steps, 0, step_count * sizeof(heapstore_migration_step_t));
    }
}

heapstore_error_t mig_run_steps(const migration_step_def_t *steps, size_t step_count,
                                uint32_t current_version, uint32_t target_version,
                                heapstore_migration_report_t *report)
{
    const migration_step_def_t *applicable_steps[HEAPSTORE_MIGRATION_MAX_STEPS];
    size_t applicable_count = 0;

    for (size_t i = 0; i < step_count && applicable_count < HEAPSTORE_MIGRATION_MAX_STEPS; i++) {
        bool applicable = steps[i].from_version >= current_version &&
                          steps[i].to_version <= target_version;
        if (applicable) {
            applicable_steps[applicable_count++] = &steps[i];
        }
    }

    mig_report_prepare(report, current_version, target_version, applicable_count);

    uint64_t total_start = airy_time_ms();
    bool all_success = true;

    for (size_t i = 0; i < applicable_count; i++) {
        uint64_t step_start = airy_time_ms();
        uint64_t records = 0;

        heapstore_error_t step_err = applicable_steps[i]->execute(&records);
        uint64_t step_duration = airy_time_ms() - step_start;

        if (report && report->steps) {
            AIRY_STRNCPY_TERM(report->steps[i].name, applicable_steps[i]->name,
                              sizeof(report->steps[i].name));
            report->steps[i].result = step_err;
            report->steps[i].records_affected = records;
            report->steps[i].duration_ms = step_duration;
        }

        if (step_err != heapstore_SUCCESS) {
            all_success = false;

            break;
        }
    }

    if (all_success) {

        heapstore_error_t err = heapstore_migration_set_version(target_version);
        if (err != heapstore_SUCCESS) {
            all_success = false;
        }
    }

    if (report) {
        report->success = all_success;
        report->total_duration_ms = airy_time_ms() - total_start;
    }

    return all_success ? heapstore_SUCCESS : heapstore_ERR_INTERNAL;
}

void heapstore_migration_report_free(heapstore_migration_report_t *report)
{
    if (!report || !report->steps) {
        return;
    }
    AIRY_FREE(report->steps);
    report->steps = NULL;
    report->step_count = 0;
}
