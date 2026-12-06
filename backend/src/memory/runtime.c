#include "memory/runtime.h"
#include "memory/record.h"
#include "memory/vector.h"
#include "memory/promotion.h"
#include "context/mmu.h"
#include "infra/util.h"
#include "infra/logging.h"
#include "os/os_thread.h"
#include "os/os_time.h"
#include "cJSON.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>

struct memory_runtime {
    mem_records *records;
    vectorstore *vectors;
    mutex_t lock;
};

static char *bounded_copy(const char *text, size_t cap) {
    size_t n = strlen(text);
    if (n > cap) n = cap;
    while (n > 0 && ((unsigned char)text[n] & 0xc0) == 0x80) n--;
    char *out = malloc(n + 1);
    if (out) { memcpy(out, text, n); out[n] = 0; }
    return out;
}

static void scoped(char out[MEM_SCOPE_MAX], const char *scope) {
    snprintf(out, MEM_SCOPE_MAX, "%s", scope && *scope ? scope : "global");
}

memory_runtime *memory_runtime_new(const char *state_root) {
    memory_runtime *rt = calloc(1, sizeof(*rt));
    char root[768];
    if (!rt) return NULL;
    if (mutex_init(&rt->lock) != 0) { free(rt); return NULL; }
    snprintf(root, sizeof(root), "%s/memory", state_root && *state_root ? state_root : "state");
    rt->records = mem_records_new(root);
    rt->vectors = vectorstore_new();
    if (!rt->records || !rt->vectors) { memory_runtime_free(rt); return NULL; }
    mem_records_rebuild_index(rt->records, rt->vectors);
    return rt;
}

void memory_runtime_free(memory_runtime *rt) {
    if (!rt) return;
    mem_records_free(rt->records);
    vectorstore_free(rt->vectors);
    mutex_destroy(&rt->lock);
    free(rt);
}

char *memory_runtime_recall_ex(memory_runtime *rt, const char *scope,
                            const char *query, int char_budget,int include_shared) {
    ctx_mmu_config cfg;
    ctx_mmu *mmu;
    char *json;
    char scope_buf[MEM_SCOPE_MAX];
    if (!rt) return xstrdup("[]");
    scoped(scope_buf, scope);
    ctx_mmu_config_default(&cfg);
    cfg.scope = scope_buf;
    cfg.private_only=!include_shared;
    if (char_budget > 0) cfg.token_budget = (size_t)char_budget / 4u;
    if (cfg.token_budget < 64u) cfg.token_budget = 64u;
    /* Residency is scoped to one recall. This prevents a shared lane from
     * carrying HOT pages from session A into session B. Canonical records and
     * the vector mirror remain shared and durable. */
    mmu = ctx_mmu_new();
    if (!mmu) return xstrdup("[]");
    mutex_lock(&rt->lock);
    json = ctx_mmu_recall(mmu, rt->records, rt->vectors, query, &cfg);
    log_info("memory-mmu: scope=%s records=%d recalled_bytes=%zu budget_tokens=%zu",
             scope_buf, mem_records_count(rt->records), json ? strlen(json) : 0, cfg.token_budget);
    mutex_unlock(&rt->lock);
    ctx_mmu_free(mmu);
    return json ? json : xstrdup("[]");
}

char *memory_runtime_recall(memory_runtime *rt,const char *scope,const char *query,int char_budget){return memory_runtime_recall_ex(rt,scope,query,char_budget,1);}
int memory_runtime_learn(memory_runtime *rt, const char *scope,
                         const char *task, const char *answer,
                         int successful_tools, int all_actions_ok) {
    mem_candidate c;
    mem_gate_result result;
    mem_gate_config gate;
    strbuf body, identity;
    char hex[17];
    char *task_cap = NULL, *answer_cap = NULL;
    if (!rt || !task || !*task || !answer || !*answer || successful_tools <= 0)
        return 0;
    mem_candidate_init(&c);
    c.type = MEMR_EPISODIC;
    scoped(c.scope, scope);
    c.importance = 0.72;
    c.confidence = all_actions_ok ? 0.88 : 0.68;
    c.salience = 0.70;
    c.outcome = all_actions_ok ? MEM_OUTCOME_SUCCESS : MEM_OUTCOME_PARTIAL;
    snprintf(c.source, sizeof(c.source), "experience");
    snprintf(c.evidence, sizeof(c.evidence), "%d successful tool receipt%s",
             successful_tools, successful_tools == 1 ? "" : "s");
    strbuf_init(&identity);
    strbuf_append(&identity, c.scope); strbuf_append(&identity, "|"); strbuf_append(&identity, task);
    hash_hex(hex, hash64(identity.buf ? identity.buf : "", identity.len));
    snprintf(c.origin_id, sizeof(c.origin_id), "task_%.12s", hex);
    strbuf_free(&identity);
    strbuf_init(&body);
    task_cap = bounded_copy(task, 2048); answer_cap = bounded_copy(answer, 4096);
    if (!task_cap || !answer_cap) { free(task_cap); free(answer_cap); mem_candidate_free(&c); return 0; }
    strbuf_append(&body, "Task: "); strbuf_append(&body, task_cap);
    strbuf_append(&body, "\nResult: "); strbuf_append(&body, answer_cap);
    free(task_cap); free(answer_cap);
    c.content = strbuf_detach(&body);
    mem_gate_config_default(&gate);
    mutex_lock(&rt->lock);
    mem_gate_decision_t decision = mem_gate_apply(rt->records, rt->vectors, &gate, &c, &result);
    mutex_unlock(&rt->lock);
    mem_candidate_free(&c);
    return decision == MEM_GATE_REJECT ? 0 : 1;
}

static int evolver_identifier(const char *text) {
    static const char alnum[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    static const char allowed[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-";
    if (!text || !*text || !strchr(alnum, *text))
        return 0;
    size_t len = strspn(text, allowed);
    return len <= 96 && text[len] == '\0';
}

static int evolver_run_id(const char *text) {
    if (!text || text[0] < '1' || text[0] > '9')
        return 0;
    size_t len = strspn(text, "0123456789");
    return text[len] == '\0' &&
           (len < 19 || (len == 19 && strcmp(text, "9223372036854775807") <= 0));
}

static int trace_order(const void *left, const void *right) {
    return strcmp(*(const char *const *)left, *(const char *const *)right);
}

static int bounded_count(const cJSON *item, int min, int max) {
    return cJSON_IsNumber(item) && item->valuedouble == item->valueint &&
           item->valueint >= min && item->valueint <= max;
}

static char *evolver_metadata(const char *source, const char *run_id, const char *category,
                              const char *const *trace_ids, int trace_count, int observed, int recovered) {
    cJSON *root = cJSON_CreateObject();
    char *json = NULL;
    if (!root)
        return NULL;
    if (!cJSON_AddStringToObject(root, "source", source) || !cJSON_AddStringToObject(root, "run_id", run_id) ||
        !cJSON_AddStringToObject(root, "category", category))
        goto done;
    cJSON *traces = cJSON_AddArrayToObject(root, "source_traces");
    if (!traces)
        goto done;
    for (int i = 0; i < trace_count; i++) {
        cJSON *trace = cJSON_CreateString(trace_ids[i]);
        if (!cJSON_AddItemToArray(traces, trace)) {
            cJSON_Delete(trace);
            goto done;
        }
    }
    cJSON *result = cJSON_AddObjectToObject(root, "historical_result");
    if (!result || !cJSON_AddNumberToObject(result, "observed", observed) ||
        !cJSON_AddNumberToObject(result, "recovered", recovered))
        goto done;
    json = cJSON_PrintUnformatted(root);
done:
    cJSON_Delete(root);
    return json;
}

static cJSON *evolver_parse_body(const char *json, size_t len, memory_evolver_status *status) {
    *status = MEMORY_EVOLVER_INVALID;
    if (!json || !len || len > MEMORY_EVOLVER_BODY_MAX || memchr(json, '\0', len))
        return NULL;
    char *body = malloc(len + 1);
    if (!body) {
        *status = MEMORY_EVOLVER_UNAVAILABLE;
        return NULL;
    }
    memcpy(body, json, len);
    body[len] = '\0';
    /* cJSON values are NUL-terminated C strings and cannot retain embedded
     * NULs in decoded identifiers. The protocol uses ASCII identifiers. */
    cJSON *root = strstr(body, "\\u0000") ? NULL : cJSON_ParseWithLengthOpts(body, len + 1, NULL, 1);
    free(body);
    return root;
}

static void evolver_identify(mem_record *record, const char *source, const char *run_id) {
    char identity[120], digest[17];
    snprintf(identity, sizeof identity, "%s:%s", source, run_id);
    hash_hex(digest, hash64(identity, strlen(identity)));
    snprintf(record->id, sizeof record->id, "mem_evolver_%s", digest);
    snprintf(record->scope, sizeof record->scope, "global");
    snprintf(record->source, sizeof record->source, "agent_evolver");
    snprintf(record->origin_id, sizeof record->origin_id, "%s", record->id);
    snprintf(record->evidence, sizeof record->evidence, "Authenticated producer %s, historical run %s", source, run_id);
    record->type = MEMR_SEMANTIC;
    record->version = 1;
    record->created_ms = record->updated_ms = record->last_access_ms = time_now_ms();
}

static int evolver_same_identity(const mem_record *left, const mem_record *right) {
    return strcmp(left->source, right->source) == 0 && strcmp(left->evidence, right->evidence) == 0 &&
           strcmp(left->origin_id, right->origin_id) == 0;
}

memory_evolver_status memory_runtime_ingest_lesson(memory_runtime *rt, const char *source, const char *json,
                                                    size_t len, char *record_id, size_t record_id_cap) {
    if (!rt || !evolver_identifier(source) || !record_id || record_id_cap < MEM_ID_MAX)
        return MEMORY_EVOLVER_UNAVAILABLE;
    memory_evolver_status status;
    cJSON *root = evolver_parse_body(json, len, &status);
    if (!cJSON_IsObject(root) || cJSON_GetArraySize(root) != 4)
        goto done;

    const char *run_id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "run_id"));
    const char *category = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "category"));
    const cJSON *traces = cJSON_GetObjectItemCaseSensitive(root, "source_traces");
    const cJSON *result = cJSON_GetObjectItemCaseSensitive(root, "historical_result");
    int count = cJSON_GetArraySize(traces);
    if (!evolver_run_id(run_id) || !evolver_identifier(category) || !cJSON_IsArray(traces) || count < 2 ||
        count > 2000 || !cJSON_IsObject(result) || cJSON_GetArraySize(result) != 3)
        goto done;
    const char *result_category = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(result, "category"));
    const cJSON *observed = cJSON_GetObjectItemCaseSensitive(result, "observed");
    const cJSON *recovered = cJSON_GetObjectItemCaseSensitive(result, "recovered");
    if (!result_category || strcmp(category, result_category) || !bounded_count(observed, 3, 2000) ||
        !bounded_count(recovered, 0, observed->valueint) || recovered->valueint * 2 <= observed->valueint)
        goto done;
    const char *ids[2000];
    int i = 0;
    const cJSON *trace;
    cJSON_ArrayForEach(trace, traces) {
        const char *id = cJSON_GetStringValue(trace);
        if (!evolver_identifier(id))
            goto done;
        ids[i++] = id;
    }
    qsort(ids, (size_t)count, sizeof(ids[0]), trace_order);
    for (i = 1; i < count; i++)
        if (strcmp(ids[i - 1], ids[i]) == 0)
            goto done;
    char *metadata = evolver_metadata(source, run_id, category, ids, count, observed->valueint, recovered->valueint);
    status = MEMORY_EVOLVER_UNAVAILABLE;
    if (!metadata)
        goto done;
    char summary[352];
    snprintf(summary, sizeof summary,
             "Agent Evolver historical replay for %s failures: %d of %d recovered after one retry. "
             "A runtime caller must independently verify idempotency before retrying.\n\n",
             category, recovered->valueint, observed->valueint);
    size_t content_size = strlen(summary) + strlen(metadata) + 2;
    mem_record record = {0};
    record.content = malloc(content_size);
    if (record.content)
        snprintf(record.content, content_size, "%s%s\n", summary, metadata);
    free(metadata);
    if (!record.content)
        goto done;

    evolver_identify(&record, source, run_id);
    snprintf(record.title, sizeof record.title, "Historical retry evidence for %s", category);
    record.status = MEM_STATUS_VERIFIED;
    record.outcome = MEM_OUTCOME_SUCCESS;
    record.importance = 0.60;
    record.confidence = 0.85;
    record.salience = 0.55;

    mutex_lock(&rt->lock);
    const mem_record *prior = mem_records_find(rt->records, record.id);
    if (prior) {
        if (!evolver_same_identity(prior, &record))
            status = MEMORY_EVOLVER_CONFLICT;
        else if (prior->status >= MEM_STATUS_DEPRECATED)
            status = MEMORY_EVOLVER_RETIRED;
        else
            status = strcmp(prior->content, record.content) == 0 ? MEMORY_EVOLVER_DUPLICATE : MEMORY_EVOLVER_CONFLICT;
    } else if (mem_records_put(rt->records, &record) == 0) {
        char vector_id[MEM_ID_MAX + 2];
        snprintf(vector_id, sizeof vector_id, "r:%s", record.id);
        vectorstore_add(rt->vectors, vector_id, record.content, "record");
        status = MEMORY_EVOLVER_STORED;
    }
    if (status == MEMORY_EVOLVER_STORED || status == MEMORY_EVOLVER_DUPLICATE || status == MEMORY_EVOLVER_RETIRED)
        snprintf(record_id, record_id_cap, "%s", record.id);
    mutex_unlock(&rt->lock);
    free(record.content);
done:
    cJSON_Delete(root);
    return status;
}

memory_evolver_status memory_runtime_revoke_lesson(memory_runtime *rt, const char *source, const char *json,
                                                    size_t len, char *record_id, size_t record_id_cap) {
    if (!rt || !evolver_identifier(source) || !record_id || record_id_cap < MEM_ID_MAX)
        return MEMORY_EVOLVER_UNAVAILABLE;
    memory_evolver_status status;
    cJSON *root = evolver_parse_body(json, len, &status);
    const char *run_id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "run_id"));
    if (!cJSON_IsObject(root) || cJSON_GetArraySize(root) != 1 || !evolver_run_id(run_id)) {
        cJSON_Delete(root);
        return status;
    }
    mem_record retired = {0};
    evolver_identify(&retired, source, run_id);
    cJSON_Delete(root);

    mutex_lock(&rt->lock);
    const mem_record *prior = mem_records_find(rt->records, retired.id);
    if (prior && !evolver_same_identity(prior, &retired)) {
        status = MEMORY_EVOLVER_CONFLICT;
    } else if (prior && prior->status >= MEM_STATUS_DEPRECATED) {
        status = MEMORY_EVOLVER_DUPLICATE;
    } else {
        if (prior) {
            retired = *prior; /* the record store copies content before replacing prior */
            if (retired.version < INT_MAX)
                retired.version++;
            retired.updated_ms = time_now_ms();
        } else {
            snprintf(retired.title, sizeof retired.title, "Retired Agent Evolver lesson");
            retired.content = "Authenticated retirement recorded before lesson import.\n";
        }
        retired.status = MEM_STATUS_DEPRECATED;
        status = MEMORY_EVOLVER_UNAVAILABLE;
        if (mem_records_put(rt->records, &retired) == 0) {
            char vector_id[MEM_ID_MAX + 2];
            snprintf(vector_id, sizeof vector_id, "r:%s", retired.id);
            vectorstore_remove(rt->vectors, vector_id);
            status = MEMORY_EVOLVER_STORED;
        }
    }
    if (status == MEMORY_EVOLVER_STORED || status == MEMORY_EVOLVER_DUPLICATE)
        snprintf(record_id, record_id_cap, "%s", retired.id);
    mutex_unlock(&rt->lock);
    return status;
}

cJSON *memory_runtime_summary_records(memory_runtime *rt, const char *scope, size_t budget, int *too_large) {
    cJSON *rows = cJSON_CreateArray();
    if (!rt || !rows) return rows;
    mutex_lock(&rt->lock);
    size_t bytes = 2;
    for (int i = 0; i < mem_records_count(rt->records); ++i) {
        const mem_record *record = mem_records_at(rt->records, i);
        if (record->status >= MEM_STATUS_DEPRECATED || !record->content) continue;
        if (scope ? strcmp(record->scope, scope) :
            (strcmp(record->scope, "global") && strcmp(record->scope, "user/global"))) continue;
        cJSON *item = cJSON_CreateObject();
        if (!item || !cJSON_AddStringToObject(item, "id", record->id) ||
            !cJSON_AddStringToObject(item, "type", mem_record_type_name(record->type)) ||
            !cJSON_AddStringToObject(item, "status", mem_record_status_name(record->status)) ||
            !cJSON_AddStringToObject(item, "content", record->content)) {
            cJSON_Delete(item); cJSON_Delete(rows); rows = NULL; break;
        }
        char *encoded = cJSON_PrintUnformatted(item);
        if (!encoded) { cJSON_Delete(item); cJSON_Delete(rows); rows = NULL; break; }
        size_t size = strlen(encoded) + 1;
        free(encoded);
        if (size > budget || bytes > budget - size) {
            *too_large = 1;
            cJSON_Delete(item); cJSON_Delete(rows); rows = NULL; break;
        }
        bytes += size;
        cJSON_AddItemToArray(rows, item);
    }
    mutex_unlock(&rt->lock);
    return rows;
}

int memory_runtime_count(memory_runtime *rt) {
    int n = 0;
    if (!rt) return 0;
    mutex_lock(&rt->lock); n = mem_records_count(rt->records); mutex_unlock(&rt->lock);
    return n;
}
