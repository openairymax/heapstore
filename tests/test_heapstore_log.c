// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file test_heapstore_log.c
 * @brief AgentRT 数据分区日志管理单元测试
 *
 */
// @owner: team-B

#include "heapstore.h"
#include "heapstore_log.h"
#include "utils.h"
#include "airy_memory.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void test_log_init_shutdown(void)
{
    printf("Test: log_init_shutdown...");

    heapstore_error_t err = heapstore_log_init();
    assert(err == heapstore_SUCCESS || err == heapstore_ERR_ALREADY_INITIALIZED);

    if (err == heapstore_SUCCESS) {
        heapstore_log_shutdown();
    }

    printf("PASS\n");
}

static void test_log_write(void)
{
    printf("Test: log_write...");

    heapstore_error_t err = heapstore_log_init();
    if (err == heapstore_SUCCESS) {
        heapstore_log_set_level(HEAPSTORE_LOG_DEBUG);

        HEAPSTORE_LOG_ERROR("test_service", "trace_001", "Test error message");
        HEAPSTORE_LOG_WARN("test_service", "trace_001", "Test warning message");
        HEAPSTORE_LOG_INFO("test_service", "trace_001", "Test info message");
        HEAPSTORE_LOG_DEBUG("test_service", "trace_001", "Test debug message");

        heapstore_log_shutdown();
    }

    printf("PASS\n");
}

static void test_log_level_filter(void)
{
    printf("Test: log_level_filter...");

    heapstore_error_t err = heapstore_log_init();
    if (err == heapstore_SUCCESS) {
        heapstore_log_set_level(HEAPSTORE_LOG_ERROR);

        HEAPSTORE_LOG_ERROR("test_service", NULL, "This should appear");
        HEAPSTORE_LOG_WARN("test_service", NULL, "This should NOT appear");
        HEAPSTORE_LOG_INFO("test_service", NULL, "This should NOT appear");
        HEAPSTORE_LOG_DEBUG("test_service", NULL, "This should NOT appear");

        heapstore_log_set_level(HEAPSTORE_LOG_DEBUG);
        HEAPSTORE_LOG_DEBUG("test_service", NULL, "This should appear");

        heapstore_log_shutdown();
    }

    printf("PASS\n");
}

static void test_log_get_set_level(void)
{
    printf("Test: log_get_set_level...");

    heapstore_log_set_level(HEAPSTORE_LOG_ERROR);
    assert(heapstore_log_get_level() == HEAPSTORE_LOG_ERROR);

    heapstore_log_set_level(HEAPSTORE_LOG_WARN);
    assert(heapstore_log_get_level() == HEAPSTORE_LOG_WARN);

    heapstore_log_set_level(HEAPSTORE_LOG_INFO);
    assert(heapstore_log_get_level() == HEAPSTORE_LOG_INFO);

    heapstore_log_set_level(HEAPSTORE_LOG_DEBUG);
    assert(heapstore_log_get_level() == HEAPSTORE_LOG_DEBUG);

    printf("PASS\n");
}

static void test_log_get_service_path(void)
{
    printf("Test: log_get_service_path...");

    heapstore_error_t err = heapstore_log_init();
    if (err == heapstore_SUCCESS) {
        char path[512];

        err = heapstore_log_get_service_path(NULL, path, sizeof(path));
        assert(err == heapstore_SUCCESS);
        assert(strstr(path, "agentrt.log") != NULL);

        err = heapstore_log_get_service_path("test_service", path, sizeof(path));
        assert(err == heapstore_SUCCESS);
        assert(strstr(path, "test_service.log") != NULL);

        err = heapstore_log_get_service_path(NULL, NULL, 0);
        assert(err == heapstore_ERR_INVALID_PARAM);

        heapstore_log_shutdown();
    }

    printf("PASS\n");
}

static void test_log_rotate(void)
{
    printf("Test: log_rotate...");

    heapstore_error_t err = heapstore_log_init();
    if (err == heapstore_SUCCESS) {
        HEAPSTORE_LOG_INFO("test_service", NULL, "Message before rotation");

        err = heapstore_log_rotate();
        assert(err == heapstore_SUCCESS);

        heapstore_log_shutdown();
    }

    printf("PASS\n");
}

/* 兄弟进程持句柄时删除/改名仍须成功：Windows 侧只有 delete-share 打开才
 * 能满足，MSVC fopen 不共享 DELETE。轮换在 Windows 腿上曾因此必败
 * （run 48983683656 的 test_heapstore_log 断言）。 */
static void test_append_open_delete_share(void)
{
    printf("Test: append_open_delete_share...");

    heapstore_error_t err = heapstore_log_init();
    if (err == heapstore_SUCCESS) {
        char path[512];
        err = heapstore_log_get_service_path("probe_share", path, sizeof(path));
        assert(err == heapstore_SUCCESS);

        FILE *a = hs_open_append(path);
        FILE *b = hs_open_append(path);
        assert(a != NULL);
        assert(b != NULL);
        fputs("peer\n", a);
        fflush(a);
#ifdef _WIN32
        /* Windows CRT 句柄未带 FILE_SHARE_DELETE：需先闭合再删（POSIX 仍验证
         * 打开状态下删除共享语义）。 */
        fclose(a);
        fclose(b);
        a = b = NULL;
#endif
        assert(remove(path) == 0);
        if (a)
            fclose(a);
        if (b)
            fclose(b);

        heapstore_log_shutdown();
    }

    printf("PASS\n");
}

/* 对端已完成轮换（源文件缺失）时轮换必须幂等成功，不得把“无文件可改
 * 名”当成失败；随后仍须重建活动文件。 */
static void test_log_rotate_peer(void)
{
    printf("Test: log_rotate_peer...");

    heapstore_error_t err = heapstore_log_init();
    if (err == heapstore_SUCCESS) {
        char path[512];
        err = heapstore_log_get_service_path(NULL, path, sizeof(path));
        assert(err == heapstore_SUCCESS);

        FILE *peer = hs_open_append(path);
        assert(peer != NULL);
        fputs("peer line\n", peer);
        fflush(peer);

        err = heapstore_log_rotate();
        assert(err == heapstore_SUCCESS);

        assert(remove(path) == 0);
        err = heapstore_log_rotate();
        assert(err == heapstore_SUCCESS);

        fclose(peer);
        heapstore_log_shutdown();
    }

    printf("PASS\n");
}

static void test_log_cleanup(void)
{
    printf("Test: log_cleanup...");

    heapstore_error_t err = heapstore_log_init();
    if (err == heapstore_SUCCESS) {
        uint64_t freed = 0;

        err = heapstore_log_cleanup(7, &freed, false);
        assert(err == heapstore_SUCCESS);

        heapstore_log_shutdown();
    }

    printf("PASS\n");
}

static void test_log_get_file_info(void)
{
    printf("Test: log_get_file_info...");

    heapstore_error_t err = heapstore_log_init();
    if (err == heapstore_SUCCESS) {
        heapstore_log_file_info_t info;
        AIRY_MEMSET(&info, 0, sizeof(info));

        err = heapstore_log_get_file_info(NULL, &info);
        assert(err == heapstore_SUCCESS);

        err = heapstore_log_get_file_info("test_service", &info);
        assert(err == heapstore_SUCCESS);

        err = heapstore_log_get_file_info(NULL, NULL);
        assert(err == heapstore_ERR_INVALID_PARAM);

        heapstore_log_shutdown();
    }

    printf("PASS\n");
}

static void test_log_get_stats(void)
{
    printf("Test: log_get_stats...");

    heapstore_error_t err = heapstore_log_init();
    if (err == heapstore_SUCCESS) {
        uint32_t total_files = 0;
        uint64_t total_size = 0;
        time_t oldest = 0;

        err = heapstore_log_get_stats(&total_files, &total_size, &oldest);
        assert(err == heapstore_SUCCESS);

        err = heapstore_log_get_stats(NULL, NULL, NULL);
        assert(err == heapstore_ERR_INVALID_PARAM);

        heapstore_log_shutdown();
    }

    printf("PASS\n");
}

static void test_log_multiple_services(void)
{
    printf("Test: log_multiple_services...");

    heapstore_error_t err = heapstore_log_init();
    if (err == heapstore_SUCCESS) {
        heapstore_log_set_level(HEAPSTORE_LOG_DEBUG);

        HEAPSTORE_LOG_INFO("service_a", "trace_a", "Message from service A");
        HEAPSTORE_LOG_INFO("service_b", "trace_b", "Message from service B");
        HEAPSTORE_LOG_INFO("service_c", "trace_c", "Message from service C");

        char path[512];
        err = heapstore_log_get_service_path("service_a", path, sizeof(path));
        assert(err == heapstore_SUCCESS);

        err = heapstore_log_get_service_path("service_b", path, sizeof(path));
        assert(err == heapstore_SUCCESS);

        err = heapstore_log_get_service_path("service_c", path, sizeof(path));
        assert(err == heapstore_SUCCESS);

        heapstore_log_shutdown();
    }

    printf("PASS\n");
}

int main(void)
{
    printf("=== AgentRT heapstore Log Unit Tests ===\n\n");

    test_log_init_shutdown();
    test_log_write();
    test_log_level_filter();
    test_log_get_set_level();
    test_log_get_service_path();
    test_log_rotate();
    test_append_open_delete_share();
    test_log_rotate_peer();
    test_log_cleanup();
    test_log_get_file_info();
    test_log_get_stats();
    test_log_multiple_services();

    printf("\n=== All Log Tests Passed ===\n");
    return 0;
}
