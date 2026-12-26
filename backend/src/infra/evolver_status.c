#include "infra/evolver_status.h"
#include "os/http.h"
#include "cJSON.h"

#include <stdlib.h>
#include <string.h>

static unsigned loopback_port(const char *base) {
    static const char prefix[] = "http://127.0.0.1:";
    if (!base || strncmp(base, prefix, sizeof prefix - 1))
        return 0;
    const char *port = base + sizeof prefix - 1;
    size_t digits = strlen(port);
    if (!digits || digits > 5 || strspn(port, "0123456789") != digits)
        return 0;
    unsigned parsed = (unsigned)strtoul(port, NULL, 10);
    return parsed <= 65535 ? parsed : 0;
}

const char *evolver_retry_service(void) {
    const char *base = getenv("LIGHT_AGENT_EVOLVER_RETRY_URL");
    return loopback_port(base) ? base : NULL;
}

const char *evolver_workflow_service(void) {
    const char *base = getenv("LIGHT_AGENT_EVOLVER_WORKFLOW_URL");
    return loopback_port(base) ? base : NULL;
}

static int match_pattern(const char *text, const char *pattern) {
    for (; *pattern; ++pattern, ++text) {
        if (*pattern == '#' ? *text < '0' || *text > '9' : *text != *pattern)
            return 0;
    }
    return 1;
}

static int timestamp(const char *text) {
    if (strlen(text) < 20 || !match_pattern(text, "####-##-##T##:##:##"))
        return 0;
    text += 19;
    if (*text == '.') {
        size_t digits = strspn(++text, "0123456789");
        if (!digits || digits > 9)
            return 0;
        text += digits;
    }
    return !strcmp(text, "Z") || (strlen(text) == 6 &&
           (*text == '+' || *text == '-') && match_pattern(text + 1, "##:##"));
}

static int member(const char *text, const char *values) {
    size_t length = strlen(text);
    while (*values) {
        size_t size = strcspn(values, "|");
        if (size == length && !strncmp(text, values, length))
            return 1;
        values += size;
        if (*values)
            ++values;
    }
    return 0;
}

typedef enum { FIELD_INTEGER, FIELD_SIGNED_INTEGER, FIELD_BOOLEAN, FIELD_ENUM,
               FIELD_DATE, FIELD_TIME, FIELD_OPTIONAL_TIME, FIELD_WORKFLOW_NAME } field_kind;
typedef struct { const char *name; field_kind kind; const char *values; } field;

static int copy_fields(cJSON *out, const cJSON *in, const field *fields, size_t count) {
    if (!out || !cJSON_IsObject(in))
        return 0;
    for (size_t i = 0; i < count; ++i) {
        const field *spec = &fields[i];
        const cJSON *value = cJSON_GetObjectItemCaseSensitive(in, spec->name);
        int valid = 0;
        if (spec->kind == FIELD_INTEGER || spec->kind == FIELD_SIGNED_INTEGER) {
            double minimum = spec->kind == FIELD_INTEGER ? 0.0 : -9007199254740991.0;
            valid = cJSON_IsNumber(value) && value->valuedouble >= minimum &&
                    value->valuedouble <= 9007199254740991.0 &&
                    (double)(int64_t)value->valuedouble == value->valuedouble;
        } else if (spec->kind == FIELD_BOOLEAN) {
            valid = cJSON_IsBool(value);
        } else if (spec->kind == FIELD_OPTIONAL_TIME && cJSON_IsNull(value)) {
            valid = 1;
        } else if (cJSON_IsString(value)) {
            const char *str = value->valuestring;
            if (spec->kind == FIELD_ENUM)
                valid = member(str, spec->values);
            else if (spec->kind == FIELD_WORKFLOW_NAME)
                valid = *str >= 'a' && *str <= 'z' && strlen(str) <= 48 &&
                        strspn(str, "abcdefghijklmnopqrstuvwxyz0123456789_-") == strlen(str);
            else if (spec->kind == FIELD_DATE)
                valid = strlen(str) == 10 && match_pattern(str, "####-##-##");
            else
                valid = timestamp(str);
        }
        if (!valid)
            return 0;
        cJSON *copy = cJSON_Duplicate(value, 0);
        if (!cJSON_AddItemToObject(out, spec->name, copy)) {
            cJSON_Delete(copy);
            return 0;
        }
    }
    return 1;
}

static int copy_section(cJSON *out, const cJSON *in, const char *name, int optional,
                        const field *fields, size_t count) {
    const cJSON *section = cJSON_GetObjectItemCaseSensitive(in, name);
    if (optional && cJSON_IsNull(section))
        return cJSON_AddNullToObject(out, name) != NULL;
    return copy_fields(cJSON_AddObjectToObject(out, name), section, fields, count);
}

static int copy_runtime_retry(cJSON *out, const cJSON *in, int runtime_configured) {
    static const field rollout_fields[] = {
        {"source", FIELD_ENUM, "automatic_daily|operator"}, {"at", FIELD_TIME, NULL},
        {"run_id", FIELD_INTEGER, NULL}, {"observed", FIELD_INTEGER, NULL},
        {"recovered", FIELD_INTEGER, NULL},
    };
    const cJSON *active = cJSON_GetObjectItemCaseSensitive(in, "active");
    if (!out || !cJSON_IsBool(active))
        return 0;
    int enabled = runtime_configured && cJSON_IsTrue(active);
    if (!cJSON_AddBoolToObject(out, "active", enabled))
        return 0;
    const cJSON *rollout = cJSON_GetObjectItemCaseSensitive(in, "rollout");
    if (enabled && cJSON_IsObject(rollout)) {
        cJSON *copy = cJSON_CreateObject();
        if (copy_fields(copy, rollout, rollout_fields, sizeof rollout_fields / sizeof *rollout_fields) &&
            cJSON_GetObjectItemCaseSensitive(copy, "run_id")->valuedouble > 0 &&
            cJSON_GetObjectItemCaseSensitive(copy, "recovered")->valuedouble <=
            cJSON_GetObjectItemCaseSensitive(copy, "observed")->valuedouble &&
            cJSON_AddItemToObject(out, "rollout", copy))
            return 1;
        cJSON_Delete(copy);
    }
    return cJSON_AddNullToObject(out, "rollout") != NULL;
}

static int copy_workflow_profile(cJSON *out, const cJSON *in) {
    static const field profile[] = {
        {"name", FIELD_WORKFLOW_NAME, NULL}, {"active", FIELD_BOOLEAN, NULL},
        {"generation", FIELD_INTEGER, NULL}, {"frozen", FIELD_BOOLEAN, NULL},
    };
    static const field event[] = {
        {"action", FIELD_ENUM, "promoted|automatic_rollback|rollback|resume"}, {"at", FIELD_TIME, NULL},
    };
    static const field review[] = {
        {"run_id", FIELD_INTEGER, NULL},
        {"action", FIELD_ENUM, "awaiting_examples|unchanged|rejected|promoted|automatic_rollback|frozen"},
        {"at", FIELD_TIME, NULL}, {"training_count", FIELD_INTEGER, NULL}, {"holdout_count", FIELD_INTEGER, NULL},
        {"baseline_matches", FIELD_INTEGER, NULL}, {"challenger_matches", FIELD_INTEGER, NULL},
    };
    if (!copy_fields(out, in, profile, sizeof profile / sizeof *profile) ||
        !copy_section(out, in, "event", 1, event, sizeof event / sizeof *event) ||
        !copy_section(out, in, "review", 1, review, sizeof review / sizeof *review))
        return 0;
    const cJSON *summary = cJSON_GetObjectItemCaseSensitive(out, "review");
    if (cJSON_IsNull(summary))
        return 1;
    double holdout = cJSON_GetObjectItemCaseSensitive(summary, "holdout_count")->valuedouble;
    return cJSON_GetObjectItemCaseSensitive(summary, "run_id")->valuedouble > 0 && holdout <= 32 &&
           cJSON_GetObjectItemCaseSensitive(summary, "training_count")->valuedouble <= 32 &&
           cJSON_GetObjectItemCaseSensitive(summary, "baseline_matches")->valuedouble <= holdout &&
           cJSON_GetObjectItemCaseSensitive(summary, "challenger_matches")->valuedouble <= holdout;
}

static int copy_workflows(cJSON *out, const cJSON *source, int workflow_configured) {
    const cJSON *profiles = cJSON_GetObjectItemCaseSensitive(source, "learned_workflows");
    if (workflow_configured && cJSON_IsArray(profiles) && cJSON_GetArraySize(profiles) <= 6) {
        cJSON *list = cJSON_CreateArray();
        if (!list)
            return 0;
        const cJSON *in;
        cJSON_ArrayForEach(in, profiles) {
            cJSON *copy = cJSON_CreateObject();
            if (!copy_workflow_profile(copy, in) || !cJSON_AddItemToArray(list, copy)) {
                cJSON_Delete(copy);
                cJSON_Delete(list);
                return cJSON_AddNullToObject(out, "learned_workflows") != NULL;
            }
        }
        if (cJSON_AddItemToObject(out, "learned_workflows", list))
            return 1;
        cJSON_Delete(list);
        return 0;
    }
    return cJSON_AddNullToObject(out, "learned_workflows") != NULL;
}

static char *safe_overview(const cJSON *source, int runtime_configured, int workflow_configured) {
    static const field strategy[] = {
        {"revision", FIELD_INTEGER, NULL}, {"generation", FIELD_INTEGER, NULL},
        {"min_failures", FIELD_INTEGER, NULL}, {"frozen", FIELD_BOOLEAN, NULL},
    };
    static const field change[] = {
        {"action", FIELD_ENUM, "promote|rollback|resume"}, {"from_min_failures", FIELD_INTEGER, NULL},
        {"to_min_failures", FIELD_INTEGER, NULL}, {"at", FIELD_TIME, NULL},
        {"trigger", FIELD_ENUM, "daily|manual|event|other"}, {"audit_samples", FIELD_INTEGER, NULL},
        {"net_recovery_gain", FIELD_SIGNED_INTEGER, NULL}, {"lost_recoveries", FIELD_INTEGER, NULL},
    };
    static const field daily[] = {
        {"id", FIELD_INTEGER, NULL}, {"date", FIELD_DATE, NULL},
        {"state", FIELD_ENUM, "pending|completed|cancelled|failed"}, {"started_at", FIELD_TIME, NULL},
        {"finished_at", FIELD_OPTIONAL_TIME, NULL}, {"stages_completed", FIELD_INTEGER, NULL},
        {"stages_total", FIELD_INTEGER, NULL},
        {"outcome", FIELD_ENUM, "pending|promoted|unchanged|insufficient_fresh_evidence|frozen|stale_baseline|rejected|cancelled|failed"},
    };
    static const field evidence[] = {
        {"category", FIELD_ENUM, "tool|timeout|execution|cancelled|success|other"},
        {"observed", FIELD_INTEGER, NULL}, {"recovered", FIELD_INTEGER, NULL},
    };
    const cJSON *schema = cJSON_GetObjectItemCaseSensitive(source, "schema");
    if (!cJSON_IsObject(source) || !cJSON_IsNumber(schema) || schema->valuedouble != 1.0)
        return NULL;

    char *text = NULL;
    cJSON *result = cJSON_CreateObject();
    const cJSON *daily_source = cJSON_GetObjectItemCaseSensitive(source, "latest_daily");
    const cJSON *retry_source = cJSON_GetObjectItemCaseSensitive(source, "runtime_retry");
    if (result && cJSON_AddStringToObject(result, "connection", "connected") &&
        cJSON_AddNumberToObject(result, "schema", 1) &&
        copy_section(result, source, "strategy", 0, strategy, sizeof strategy / sizeof *strategy) &&
        copy_section(result, source, "last_change", 1, change, sizeof change / sizeof *change) &&
        copy_section(result, source, "latest_daily", 1, daily, sizeof daily / sizeof *daily) &&
        (cJSON_IsNull(daily_source) ||
         copy_section(cJSON_GetObjectItemCaseSensitive(result, "latest_daily"), daily_source,
                      "holdout", 1, evidence, sizeof evidence / sizeof *evidence)) &&
        copy_runtime_retry(cJSON_AddObjectToObject(result, "runtime_retry"), retry_source, runtime_configured) &&
        copy_workflows(result, source, workflow_configured))
        text = cJSON_PrintUnformatted(result);
    cJSON_Delete(result);
    return text;
}

char *evolver_overview_json(void) {
    const char *base = getenv("LIGHT_AGENT_EVOLVER_STATUS_URL");
    const char *retry = getenv("LIGHT_AGENT_EVOLVER_RETRY_URL");
    const char *workflow = evolver_workflow_service();
    if (!base || !*base)
        base = retry && *retry ? retry : workflow;
    if (!base || !*base)
        return xstrdup("{\"connection\":\"unconfigured\"}");
    unsigned port = loopback_port(base);
    char *result = NULL;
    http_stream *stream = port ? http_stream_open(base, "GET", EVOLVER_OVERVIEW_PATH, NULL, NULL, NULL, 750) : NULL;
    if (stream) {
        if (http_stream_status(stream) == 200) {
            char body[4097];
            size_t length = 0;
            int read = -1;
            while (length < sizeof body - 1) {
                read = http_stream_read(stream, body + length, sizeof body - 1 - length);
                if (read <= 0)
                    break;
                length += (size_t)read;
            }
            body[length] = '\0';
            if (read == 0 && length && !memchr(body, '\0', length) && !strstr(body, "\\u0000")) {
                cJSON *source = cJSON_ParseWithLengthOpts(body, length + 1, NULL, 1);
                result = safe_overview(source, port == loopback_port(retry), port == loopback_port(workflow));
                cJSON_Delete(source);
            }
        }
        http_stream_close(stream);
    }
    return result ? result : xstrdup("{\"connection\":\"unavailable\"}");
}
