/* runtime.h — thread-safe production bridge for records + Context MMU. */
#pragma once
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct memory_runtime memory_runtime;
struct cJSON;

/* Snapshot active records for an exact scope, or global records if scope is NULL. */
struct cJSON *memory_runtime_summary_records(memory_runtime *rt, const char *scope, size_t budget, int *too_large);

memory_runtime *memory_runtime_new(const char *state_root);
char *memory_runtime_recall_ex(memory_runtime *rt,const char *scope,const char *query,int char_budget,int include_shared);
void memory_runtime_free(memory_runtime *rt);

/* Returns Context-MMU JSON for the requested isolation scope. */
char *memory_runtime_recall(memory_runtime *rt, const char *scope,
                            const char *query, int char_budget);

/* Promote a completed, evidenced task into the canonical record store. */
int memory_runtime_learn(memory_runtime *rt, const char *scope,
                         const char *task, const char *answer,
                         int successful_tools, int all_actions_ok);

/* Import a structured, authenticated Evolver observation into the canonical
 * record store. source identifies the configured producer namespace. */
#define MEMORY_EVOLVER_BODY_MAX (208u * 1024u)
typedef enum {
    MEMORY_EVOLVER_STORED = 0,
    MEMORY_EVOLVER_DUPLICATE,
    MEMORY_EVOLVER_RETIRED,
    MEMORY_EVOLVER_INVALID,
    MEMORY_EVOLVER_CONFLICT,
    MEMORY_EVOLVER_UNAVAILABLE
} memory_evolver_status;
memory_evolver_status memory_runtime_ingest_lesson(memory_runtime *rt, const char *source, const char *json,
                                                    size_t len, char *record_id, size_t record_id_cap);
/* Persist an irreversible retirement, even if the original import has not arrived. */
memory_evolver_status memory_runtime_revoke_lesson(memory_runtime *rt, const char *source, const char *json,
                                                    size_t len, char *record_id, size_t record_id_cap);

int memory_runtime_count(memory_runtime *rt);

#ifdef __cplusplus
}
#endif
