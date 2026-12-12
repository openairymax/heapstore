// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file utils.c
 * @brief AgentRT heapstore common utility functions implementation.
 */

// @owner: team-B
#include "utils.h"

#include "error.h"
#include "io.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include "airy_dirent.h"

#include <sys/stat.h>
#include <unistd.h>
#endif

bool heapstore_dir_ensure(const char *path)
{
    if (!path || !path[0])
        return false;

    return airy_io_mkdir_p(path, 0755) == 0;
}

bool heapstore_dir_size(const char *path, uint64_t *out_size, uint32_t *out_count)
{
    if (!path || !path[0] || !out_size || !out_count) {
        return false;
    }

    *out_size = 0;
    *out_count = 0;

#ifdef _WIN32
    char search_path[MAX_PATH];
    WIN32_FIND_DATAA find_data;
    HANDLE hFind;

    snprintf(search_path, sizeof(search_path), "%s\\*", path);

    hFind = FindFirstFileA(search_path, &find_data);
    if (hFind == INVALID_HANDLE_VALUE) {
        return false;
    }

    do {
        if (strcmp(find_data.cFileName, ".") == 0 || strcmp(find_data.cFileName, "..") == 0) {
            continue;
        }

        if (find_data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {

            char sub_path[MAX_PATH];
            snprintf(sub_path, sizeof(sub_path), "%s\\%s", path, find_data.cFileName);

            uint64_t sub_size = 0;
            uint32_t sub_count = 0;
            if (heapstore_dir_size(sub_path, &sub_size, &sub_count)) {
                *out_size += sub_size;
                *out_count += sub_count;
            }
        } else {
            LARGE_INTEGER file_size;
            file_size.HighPart = find_data.nFileSizeHigh;
            file_size.LowPart = find_data.nFileSizeLow;
            *out_size += (uint64_t)file_size.QuadPart;
            (*out_count)++;
        }
    } while (FindNextFileA(hFind, &find_data));

    FindClose(hFind);
#else
    DIR *dir = opendir(path);
    if (!dir) {
        return false;
    }

    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }

        char full_path[1024];
        snprintf(full_path, sizeof(full_path), "%s/%s", path, entry->d_name);

        struct stat st;
        if (stat(full_path, &st) != 0) {
            continue;
        }

        if (S_ISDIR(st.st_mode)) {

            uint64_t sub_size = 0;
            uint32_t sub_count = 0;
            if (heapstore_dir_size(full_path, &sub_size, &sub_count)) {
                *out_size += sub_size;
                *out_count += sub_count;
            }
        } else {
            *out_size += (uint64_t)st.st_size;
            (*out_count)++;
        }
    }

    closedir(dir);
#endif

    return true;
}

uint64_t heapstore_dir_clean(const char *dir, time_t cutoff, uint64_t *freed, bool dry_run)
{
    if (!dir || !dir[0]) {
        return 0;
    }

    uint64_t local_freed = 0;

#ifdef _WIN32
    char search_path[MAX_PATH];
    WIN32_FIND_DATAA find_data;

    snprintf(search_path, sizeof(search_path), "%s/*", dir);

    HANDLE h_find = FindFirstFileA(search_path, &find_data);
    if (h_find == INVALID_HANDLE_VALUE) {
        return 0;
    }

    do {
        if (find_data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            continue;
        }

        ULARGE_INTEGER uli;
        uli.LowPart = find_data.ftLastWriteTime.dwLowDateTime;
        uli.HighPart = find_data.ftLastWriteTime.dwHighDateTime;
        time_t file_time = (time_t)((uli.QuadPart - 116444736000000000ULL) / 10000000);

        if (file_time >= cutoff) {
            continue;
        }

        uint64_t file_size = ((uint64_t)find_data.nFileSizeHigh << 32) | find_data.nFileSizeLow;
        char filepath[MAX_PATH];
        snprintf(filepath, sizeof(filepath), "%s/%s", dir, find_data.cFileName);
        if (dry_run || DeleteFileA(filepath)) {
            local_freed += file_size;
            if (freed) {
                *freed += file_size;
            }
        }
    } while (FindNextFileA(h_find, &find_data));

    FindClose(h_find);
#else
    DIR *d = opendir(dir);
    if (!d) {
        return 0;
    }

    struct dirent *entry;
    while ((entry = readdir(d)) != NULL) {
        if (entry->d_type != DT_REG) {
            continue;
        }

        char filepath[1024];
        snprintf(filepath, sizeof(filepath), "%s/%s", dir, entry->d_name);

        struct stat st;
        if (stat(filepath, &st) != 0 || st.st_mtime >= cutoff) {
            continue;
        }

        uint64_t file_size = (uint64_t)st.st_size;
        if (dry_run || unlink(filepath) == 0) {
            local_freed += file_size;
            if (freed) {
                *freed += file_size;
            }
        }
    }

    closedir(d);
#endif

    return local_freed;
}

bool heapstore_pre_clean(bool initialized, int days_to_keep, uint64_t *freed_bytes,
                         time_t *cutoff, heapstore_error_t *st)
{
    if (!initialized) {
        *st = heapstore_ERR_NOT_INITIALIZED;
        return false;
    }

    if (freed_bytes) {
        *freed_bytes = 0;
    }

    if (days_to_keep <= 0) {
        *st = heapstore_SUCCESS;
        return false;
    }

    *cutoff = time(NULL) - (time_t)days_to_keep * 86400;
    return true;
}

/* 路径分量合法性：长度非空且留出终止符、不含穿越与分隔符。 */
static int heapstore_name_ok(const char *input, size_t input_len, size_t size)
{
    if (input_len == 0 || input_len >= size) {
        return 0;
    }
    if (strstr(input, "..") != NULL || strchr(input, '/') != NULL ||
        strchr(input, '\\') != NULL) {
        return 0;
    }
    return 1;
}

int heapstore_path_clean(char *output, const char *input, size_t size)
{
    if (!output || !input || size == 0) {
        return AIRY_EINVAL;
    }

    size_t input_len = strlen(input);
    if (!heapstore_name_ok(input, input_len, size)) {
        return AIRY_EINVAL;
    }

    for (size_t i = 0; i < input_len; i++) {
        unsigned char c = (unsigned char)input[i];
        if (isalnum(c) || c == '_' || c == '-' || c == '.') {
            output[i] = input[i];
        } else {
            output[i] = '_';
        }
    }
    output[input_len] = '\0';

    return 0;
}

bool heapstore_ident_safe(const char *input)
{
    if (!input || !input[0]) {
        return false;
    }

    if (strstr(input, "..") != NULL) {
        return false;
    }

    if (strchr(input, '/') != NULL) {
        return false;
    }

    if (strchr(input, '\\') != NULL) {
        return false;
    }

    size_t len = strlen(input);
    for (size_t i = 0; i < len; i++) {
        if (input[i] == '\0') {
            return false;
        }
        unsigned char c = (unsigned char)input[i];
        if (!(isalnum(c) || c == '_' || c == '-' || c == '.')) {
            return false;
        }
    }

    return true;
}

FILE *hs_open_append(const char *path)
{
    if (!path || !path[0]) {
        return NULL;
    }
#if defined(_WIN32)
    /* MSVC fopen 的共享模式只有 READ|WRITE，不含 DELETE：兄弟进程（同一
     * HOME 下并发的用例/守护）持有同一日志句柄时，MoveFileEx 轮换因
     * ERROR_SHARING_VIOLATION 必败，而 POSIX rename 对已打开文件照常成功。
     * 显式以 delete-share 打开，使轮换语义三端一致。 */
    HANDLE h = CreateFileA(path, FILE_APPEND_DATA | SYNCHRONIZE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return NULL;
    }
    int fd = _open_osfhandle((intptr_t)h, _O_APPEND | _O_TEXT);
    if (fd < 0) {
        CloseHandle(h);
        return NULL;
    }
    FILE *fp = _fdopen(fd, "a");
    if (!fp) {
        _close(fd);
    }
    return fp;
#else
    return fopen(path, "a");
#endif
}
