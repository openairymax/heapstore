// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file heapstore_registry.c
 * @brief AgentRT data partition registry implementation.
 */

// @owner: team-B
#include "heapstore_registry.h"
#include "heapstore_registry_internal.h"

#ifndef heapstore_SQLITE_IMPLEMENTATION

typedef struct registry_node {
    void *data;
    size_t data_size;
    struct registry_node *next;
} registry_node_t;

typedef struct {
    registry_node_t *agents;
    registry_node_t *skills;
    registry_node_t *sessions;
    size_t agent_count;
    size_t skill_count;
    size_t session_count;
    int initialized;
} registry_db_t;

struct heapstore_registry_iter {
    registry_node_t *current;
    int type;
    /* 非 SQLite 后端也必须应用过滤谓词，不能返回未过滤全集。 */
    int has_type;
    int has_status;
    size_t type_off;
    size_t status_off;
    char filter_type[64];
    char filter_status[32];
};

static registry_db_t s_registry = {0};

static registry_node_t *find_node_by_id(registry_node_t *head, const char *id, size_t id_offset)
{
    registry_node_t *node = head;
    while (node) {
        if (node->data) {
            const char *node_id = (const char *)((char *)node->data + id_offset);
            if (node_id && strcmp(node_id, id) == 0) {
                return node;
            }
        }
        node = node->next;
    }
    return NULL;
}

static void free_node_list(registry_node_t **head)
{
    registry_node_t *node = *head;
    while (node) {
        registry_node_t *next = node->next;
        AIRY_FREE(node->data);
        AIRY_FREE(node);
        node = next;
    }
    *head = NULL;
}

/* 三域（agent/skill/session）共用的机制视图：各域一条按 id 索引的链表 + 计数。
 * 使域内增删改查批量逻辑单点化，公开 API 退化为薄包装。 */
typedef struct {
    registry_node_t **head;
    size_t *count;
    size_t id_off;
    size_t rec_size;
    size_t type_off;
    size_t status_off;
    int type;
} reg_domain_t;

static const reg_domain_t s_domains[] = {
    {&s_registry.agents, &s_registry.agent_count, offsetof(heapstore_agent_record_t, id),
     sizeof(heapstore_agent_record_t), offsetof(heapstore_agent_record_t, type),
     offsetof(heapstore_agent_record_t, status), 0},
    {&s_registry.skills, &s_registry.skill_count, offsetof(heapstore_skill_record_t, id),
     sizeof(heapstore_skill_record_t), SIZE_MAX, SIZE_MAX, 1},
    {&s_registry.sessions, &s_registry.session_count, offsetof(heapstore_session_record_t, id),
     sizeof(heapstore_session_record_t), SIZE_MAX,
     offsetof(heapstore_session_record_t, status), 2},
};

static heapstore_error_t reg_add(const reg_domain_t *d, const void *record)
{
    if (!record || ((const char *)record)[d->id_off] == '\0')
        return heapstore_ERR_INVALID_PARAM;
    if (!s_registry.initialized)
        return heapstore_ERR_NOT_INITIALIZED;
    if (find_node_by_id(*d->head, (const char *)record + d->id_off, d->id_off))
        return heapstore_ERR_ALREADY_INITIALIZED;
    registry_node_t *node = AIRY_CALLOC(1, sizeof(registry_node_t));
    if (!node)
        return heapstore_ERR_OUT_OF_MEMORY;
    node->data = AIRY_MALLOC(d->rec_size);
    if (!node->data) {
        AIRY_FREE(node);
        return heapstore_ERR_OUT_OF_MEMORY;
    }
    __builtin_memcpy(node->data, record, d->rec_size);
    node->data_size = d->rec_size;
    node->next = *d->head;
    *d->head = node;
    (*d->count)++;
    return heapstore_SUCCESS;
}

static heapstore_error_t reg_get(const reg_domain_t *d, const char *id, void *out)
{
    if (!id || !out)
        return heapstore_ERR_INVALID_PARAM;
    if (!s_registry.initialized)
        return heapstore_ERR_NOT_INITIALIZED;
    registry_node_t *node = find_node_by_id(*d->head, id, d->id_off);
    if (!node)
        return heapstore_ERR_NOT_FOUND;
    __builtin_memcpy(out, node->data, d->rec_size);
    return heapstore_SUCCESS;
}

static heapstore_error_t reg_update(const reg_domain_t *d, const void *record)
{
    if (!record || ((const char *)record)[d->id_off] == '\0')
        return heapstore_ERR_INVALID_PARAM;
    if (!s_registry.initialized)
        return heapstore_ERR_NOT_INITIALIZED;
    registry_node_t *node = find_node_by_id(*d->head, (const char *)record + d->id_off, d->id_off);
    if (!node)
        return heapstore_ERR_NOT_FOUND;
    __builtin_memcpy(node->data, record, d->rec_size);
    return heapstore_SUCCESS;
}

static heapstore_error_t reg_delete(const reg_domain_t *d, const char *id)
{
    if (!id)
        return heapstore_ERR_INVALID_PARAM;
    if (!s_registry.initialized)
        return heapstore_ERR_NOT_INITIALIZED;
    registry_node_t **pp = d->head;
    while (*pp) {
        const char *node_id = (const char *)((char *)(*pp)->data + d->id_off);
        if (strcmp(node_id, id) == 0) {
            registry_node_t *victim = *pp;
            *pp = victim->next;
            AIRY_FREE(victim->data);
            AIRY_FREE(victim);
            (*d->count)--;
            return heapstore_SUCCESS;
        }
        pp = &(*pp)->next;
    }
    return heapstore_ERR_NOT_FOUND;
}

static void copy_filter_text(char *dst, size_t cap, const char *src)
{
    if (!src || cap == 0) {
        if (cap > 0)
            dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n >= cap)
        n = cap - 1;
    __builtin_memcpy(dst, src, n);
    dst[n] = '\0';
}

static heapstore_error_t reg_query(const reg_domain_t *d, const char *filter_type,
                                   const char *filter_status,
                                   heapstore_registry_iter_t **iter)
{
    if (!iter)
        return heapstore_ERR_INVALID_PARAM;
    if (!s_registry.initialized)
        return heapstore_ERR_NOT_INITIALIZED;
    heapstore_registry_iter_t *it = AIRY_CALLOC(1, sizeof(heapstore_registry_iter_t));
    if (!it)
        return heapstore_ERR_OUT_OF_MEMORY;
    it->current = *d->head;
    it->type = d->type;
    it->type_off = d->type_off;
    it->status_off = d->status_off;
    it->has_type = (filter_type != NULL && d->type_off != SIZE_MAX);
    it->has_status = (filter_status != NULL && d->status_off != SIZE_MAX);
    copy_filter_text(it->filter_type, sizeof(it->filter_type), filter_type);
    copy_filter_text(it->filter_status, sizeof(it->filter_status), filter_status);
    *iter = it;
    return heapstore_SUCCESS;
}

static heapstore_error_t reg_batch(const reg_domain_t *d, const void *records, size_t count)
{
    if (!records || count == 0)
        return heapstore_ERR_INVALID_PARAM;
    if (!s_registry.initialized)
        return heapstore_ERR_NOT_INITIALIZED;
    size_t added = 0;
    for (size_t i = 0; i < count; i++) {
        heapstore_error_t err = reg_add(d, (const char *)records + i * d->rec_size);
        if (err != heapstore_SUCCESS) {
            /* 批内失败回滚已写入项，避免留下“半批”数据让调用方无法重试。 */
            for (size_t j = 0; j < added; j++) {
                const char *id =
                    (const char *)records + j * d->rec_size + d->id_off;
                (void)reg_delete(d, id);
            }
            return err;
        }
        added++;
    }
    return heapstore_SUCCESS;
}

heapstore_error_t heapstore_registry_init(void)
{
    __builtin_memset(&s_registry, 0, sizeof(s_registry));
    s_registry.initialized = 1;
    hs_jmem_init();
    return heapstore_SUCCESS;
}

void heapstore_registry_shutdown(void)
{
    hs_jmem_drop();
    free_node_list(&s_registry.agents);
    free_node_list(&s_registry.skills);
    free_node_list(&s_registry.sessions);
    __builtin_memset(&s_registry, 0, sizeof(s_registry));
}

heapstore_error_t heapstore_registry_add_agent(const heapstore_agent_record_t *record)
{
    return reg_add(&s_domains[0], record);
}

heapstore_error_t heapstore_registry_get_agent(const char *id, heapstore_agent_record_t *record)
{
    return reg_get(&s_domains[0], id, record);
}

heapstore_error_t heapstore_registry_update_agent(const heapstore_agent_record_t *record)
{
    return reg_update(&s_domains[0], record);
}

heapstore_error_t heapstore_registry_delete_agent(const char *id)
{
    return reg_delete(&s_domains[0], id);
}

heapstore_error_t heapstore_registry_query_agents(const char *filter_type,
                                                  const char *filter_status,
                                                  heapstore_registry_iter_t **iter)
{
    return reg_query(&s_domains[0], filter_type, filter_status, iter);
}

heapstore_error_t heapstore_registry_add_skill(const heapstore_skill_record_t *record)
{
    return reg_add(&s_domains[1], record);
}

heapstore_error_t heapstore_registry_get_skill(const char *id, heapstore_skill_record_t *record)
{
    return reg_get(&s_domains[1], id, record);
}

heapstore_error_t heapstore_registry_delete_skill(const char *id)
{
    return reg_delete(&s_domains[1], id);
}

heapstore_error_t heapstore_registry_query_skills(heapstore_registry_iter_t **iter)
{
    return reg_query(&s_domains[1], NULL, NULL, iter);
}

heapstore_error_t heapstore_registry_add_session(const heapstore_session_record_t *record)
{
    return reg_add(&s_domains[2], record);
}

heapstore_error_t heapstore_registry_get_session(const char *id, heapstore_session_record_t *record)
{
    return reg_get(&s_domains[2], id, record);
}

heapstore_error_t heapstore_registry_update_session(const heapstore_session_record_t *record)
{
    return reg_update(&s_domains[2], record);
}

heapstore_error_t heapstore_registry_delete_session(const char *id)
{
    return reg_delete(&s_domains[2], id);
}

heapstore_error_t heapstore_registry_query_sessions(const char *filter_status,
                                                    heapstore_registry_iter_t **iter)
{
    return reg_query(&s_domains[2], NULL, filter_status, iter);
}

heapstore_error_t heapstore_registry_iter_next(heapstore_registry_iter_t *iter, void *record)
{
    if (!iter || !record)
        return heapstore_ERR_INVALID_PARAM;

    while (iter->current) {
        registry_node_t *node = iter->current;
        iter->current = node->next;
        const char *data = (const char *)node->data;
        if (iter->has_type &&
            strcmp(data + iter->type_off, iter->filter_type) != 0)
            continue;
        if (iter->has_status &&
            strcmp(data + iter->status_off, iter->filter_status) != 0)
            continue;
        __builtin_memcpy(record, node->data, node->data_size);
        return heapstore_SUCCESS;
    }
    return heapstore_ERR_NOT_FOUND;
}

void heapstore_registry_iter_destroy(heapstore_registry_iter_t *iter)
{
    AIRY_FREE(iter);
}

heapstore_error_t heapstore_registry_vacuum(void)
{
    if (!s_registry.initialized)
        return heapstore_ERR_NOT_INITIALIZED;
    /* O-78 残留显式化：jmem（非 SQLite）后端的注册表常驻内存，无
     * WAL/页文件/碎片可回收，VACUUM 语义为显式空操作。此前静默返回
     * 成功易被审计误读为漏实现；此处置顶声明并留痕，SQLite 后端的
     * 同名接口仍执行真实 VACUUM。 */
    return heapstore_SUCCESS;
}

heapstore_error_t heapstore_registry_batch_insert_agents(const heapstore_agent_record_t *records,
                                                         size_t count)
{
    return reg_batch(&s_domains[0], records, count);
}

heapstore_error_t hs_batch_insert_sessions(
    const heapstore_session_record_t *records, size_t count)
{
    return reg_batch(&s_domains[2], records, count);
}

heapstore_error_t heapstore_registry_batch_insert_skills(const heapstore_skill_record_t *records,
                                                         size_t count)
{
    return reg_batch(&s_domains[1], records, count);
}

bool heapstore_registry_is_healthy(void)
{
    return s_registry.initialized != 0;
}

#endif
