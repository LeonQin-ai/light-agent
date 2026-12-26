/* flow.c — Flow Compiler MVP (see flow.h for the contract).
 *
 * Execution model: Kahn's algorithm for cycle detection and layering; each
 * topological layer runs in parallel via threads, mirroring the orchestrator's
 * per-agent isolation (independent history/session notes, shared locked
 * infra, no shared code index / snapshot). */
#include "runtime/flow.h"

#include "infra/util.h"
#include "infra/logging.h"
#include "os/os_thread.h"
#include "os/os_time.h"
#include "os/os_fs.h"
#include "os/os_proc.h"
#include "os/http_cancel.h"
#include "security/secret.h"
#include "api/manju_pipeline.h"
#include "runtime/manju_paint.h"
#include "runtime/manju_references.h"
#include "runtime/manju_story.h"
#include "runtime/manju_video.h"
#include "llm/usage.h"
#include "infra/trace.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <math.h>
#include "cJSON.h"

#define FLOW_MAX_PARALLEL 8
#define FLOW_MAX_TASKLEN 8192 /* original node instruction; expansion is separate */
#define FLOW_MAX_EXPANDED_CONTEXT (512 * 1024)
#define FLOW_SUBST_CAP 4096 /* max chars substituted per {{ref}} */

static void flow_event(runtime_ctx *ctx, const char *stage, const char *id, const char *agent, const char *detail) {
    cJSON *o;
    char *js;

    if (!ctx || !ctx->bus)
        return;
    o = cJSON_CreateObject();
    if (!o)
        return;
    cJSON_AddStringToObject(o, "stage", stage);
    if (id)
        cJSON_AddStringToObject(o, "node", id);
    if (agent)
        cJSON_AddStringToObject(o, "agent", agent);
    if (detail)
        cJSON_AddStringToObject(o, "detail", detail);
    js = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (js) {
        event_bus_publish_json(ctx->bus, EV_SYSTEM, "flow", js);
        free(js);
    }
}

static void flow_err(char **err, const char *fmt, ...) {
    va_list ap;
    char buf[512];

    if (!err)
        return;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    *err = xstrdup(buf);
}

/* ---------- DAG parsing ---------- */

typedef struct flow_node {
    char id[64];
    char agent[64];
    char task[FLOW_MAX_TASKLEN];
    int manju_compose_episode;
    int manju_paint_episode;
    int manju_voice_episode;
    int manju_story_episode;
    int manju_dialogue;
    char *manju_cast_json;
    int manju_prior_episode;
    manju_story_video_mode manju_story_video_mode;
    int manju_video_episode;
    int manju_character_episode;
    int manju_clip_seconds;
    int manju_compose_clips;
    int manju_use_generated_references;
    char manju_reference_set[MANJU_REFERENCE_KEY_CAP];
    char manju_image_route[128];
    char manju_text_route[128];
    char manju_video_route[128];
    char manju_video_routes[3][128];
    char manju_chapter[320];
    int layer;
    int indeg;
    int nadj;                /* out-degree */
    int adj[FLOW_MAX_NODES]; /* successor indices */
} flow_node;

typedef struct flow_dag {
    int n;
    flow_node nodes[FLOW_MAX_NODES];
} flow_dag;

static void flow_dag_free(flow_dag *dag) {
    for (int i = 0; i < dag->n; i++) free(dag->nodes[i].manju_cast_json);
    free(dag);
}

static int flow_node_index(flow_dag *d, const char *id) {
    for (int i = 0; i < d->n; i++)
        if (strcmp(d->nodes[i].id, id) == 0)
            return i;
    return -1;
}

static int flow_add_edge(flow_dag *d, int from, int to, char **err) {
    if(from==to) { flow_err(err,"node '%s' depends on itself",d->nodes[to].id); return -1; }
    for(int i=0;i<d->nodes[from].nadj;i++) if(d->nodes[from].adj[i]==to) return 0;
    if(d->nodes[from].nadj>=FLOW_MAX_NODES) { flow_err(err,"too many dependency edges"); return -1; }
    d->nodes[from].adj[d->nodes[from].nadj++]=to; d->nodes[to].indeg++;
    return 0;
}

/* Older imported flows persist only the generated command in task. Match
 * that shape so continuing an existing import also uses the bounded step. */
static int flow_legacy_manju_episode(const flow_node *node) {
    if (strcmp(node->id, "step4") || strcmp(node->agent, "manju-editor") ||
        !strstr(node->task, "把画面与配音合成漫剧") ||
        !strstr(node->task, "manju_pipeline.py\" compose --shots \""))
        return 0;
    const char *episode_arg = strstr(node->task, " --ep ");
    if (!episode_arg)
        return 0;
    const char *number = episode_arg + strlen(" --ep ");
    char *end = NULL;
    long episode = strtol(number, &end, 10);
    if (episode < 1 || episode > 500 || strncmp(end, " --manifest \"", 13))
        return 0;
    return (int)episode;
}

static int flow_legacy_paint_episode(const flow_node *node) {
    if (strcmp(node->id, "step2") || strcmp(node->agent, "manju-artist") ||
        !strstr(node->task, "依据镜头脚本") || !strstr(node->task, "manju_pipeline.py\" panels --shots \""))
        return 0;
    const char *arg = strstr(node->task, " --ep ");
    if (!arg) return 0;
    char *end = NULL;
    long episode = strtol(arg + 6, &end, 10);
    return episode >= 1 && episode <= 500 && !strncmp(end, "。", sizeof("。") - 1) ? (int)episode : 0;
}

/* Parse the JSON document into `d`. Returns 0 ok; on failure -1 with *err. */
static int flow_parse(const char *dag_json, flow_dag *d, char **err) {
    cJSON *root;
    cJSON *jnodes;
    cJSON *jn;
    /* edges: [{"from","to"}] or [["from","to"]] */
    cJSON *jedges;

    memset(d, 0, sizeof(*d));
    root = cJSON_Parse(dag_json);
    if (!root || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        flow_err(err, "invalid JSON document");
        return -1;
    }

    jnodes = cJSON_GetObjectItemCaseSensitive(root, "nodes");
    if (!jnodes || !cJSON_IsArray(jnodes) || cJSON_GetArraySize(jnodes) == 0) {
        cJSON_Delete(root);
        flow_err(err, "missing 'nodes' array");
        return -1;
    }

    if (cJSON_GetArraySize(jnodes) > FLOW_MAX_NODES) {
        cJSON_Delete(root);
        flow_err(err, "too many nodes (max %d)", FLOW_MAX_NODES);
        return -1;
    }

    cJSON_ArrayForEach(jn, jnodes) {
        cJSON *jid = cJSON_GetObjectItemCaseSensitive(jn, "id");
        cJSON *jag = cJSON_GetObjectItemCaseSensitive(jn, "agent");
        cJSON *jtk = cJSON_GetObjectItemCaseSensitive(jn, "task");
        if (!cJSON_IsString(jid) || !*jid->valuestring || !cJSON_IsString(jag) || !*jag->valuestring ||
            !cJSON_IsString(jtk) || !*jtk->valuestring) {
            cJSON_Delete(root);
            flow_err(err, "each node needs string 'id', 'agent' and 'task'");
            return -1;
        }

        flow_node *nd = &d->nodes[d->n];
        if(strlen(jid->valuestring)>=sizeof(nd->id) || strlen(jag->valuestring)>=sizeof(nd->agent) ||
           strlen(jtk->valuestring)>=sizeof(nd->task)) {
            cJSON_Delete(root); flow_err(err,"node id, agent or task exceeds its supported length"); return -1;
        }
        snprintf(nd->id, sizeof(nd->id), "%s", jid->valuestring);
        snprintf(nd->agent, sizeof(nd->agent), "%s", jag->valuestring);
        snprintf(nd->task, sizeof(nd->task), "%s", jtk->valuestring);
        cJSON *compose_episode = cJSON_GetObjectItemCaseSensitive(jn, "manju_compose_episode");
        if (compose_episode) {
            double episode = cJSON_GetNumberValue(compose_episode);
            if (strcmp(nd->agent, "manju-editor") || !isfinite(episode) ||
                episode < 1 || episode > 500 || (int)episode != episode) {
                cJSON_Delete(root);
                flow_err(err, "manju_compose_episode requires manju-editor and an episode from 1 to 500");
                return -1;
            }
            nd->manju_compose_episode = (int)episode;
        } else {
            nd->manju_compose_episode = flow_legacy_manju_episode(nd);
        }
        cJSON *compose_clips = cJSON_GetObjectItemCaseSensitive(jn, "manju_compose_clips");
        if (compose_clips) {
            if (!cJSON_IsBool(compose_clips) || !nd->manju_compose_episode) {
                cJSON_Delete(root);
                flow_err(err, "manju_compose_clips requires manju_compose_episode");
                return -1;
            }
            nd->manju_compose_clips = cJSON_IsTrue(compose_clips);
        }
        cJSON *paint = cJSON_GetObjectItemCaseSensitive(jn, "manju_paint_episode");
        cJSON *character = cJSON_GetObjectItemCaseSensitive(jn, "manju_character_episode");
        cJSON *image = cJSON_GetObjectItemCaseSensitive(jn, "manju_image_route");
        if (paint || character) {
            double episode = cJSON_GetNumberValue(paint ? paint : character);
            if (strcmp(nd->agent, "manju-artist") || !isfinite(episode) ||
                (paint && character) || episode < 1 || episode > 500 || (int)episode != episode ||
                (image && (!cJSON_IsString(image) || !*image->valuestring ||
                          strlen(image->valuestring) >= sizeof nd->manju_image_route))) {
                cJSON_Delete(root);
                flow_err(err, "Manju art requires manju-artist, an episode from 1 to 500 and an optional image route");
                return -1;
            }
            if (character) nd->manju_character_episode = (int)episode;
            else nd->manju_paint_episode = (int)episode;
            if (image) snprintf(nd->manju_image_route, sizeof nd->manju_image_route, "%s", image->valuestring);
        } else {
            nd->manju_paint_episode = flow_legacy_paint_episode(nd);
        }
        cJSON *video = cJSON_GetObjectItemCaseSensitive(jn, "manju_video_episode");
        cJSON *seconds = cJSON_GetObjectItemCaseSensitive(jn, "manju_clip_seconds");
        if (seconds) {
            double length = cJSON_GetNumberValue(seconds);
            if (length != 3 && length != 4) {
                cJSON_Delete(root);
                flow_err(err, "manju_clip_seconds must be 3 or 4");
                return -1;
            }
            nd->manju_clip_seconds = (int)length;
        }
        if (video) {
            double episode = cJSON_GetNumberValue(video);
            const cJSON *single = cJSON_GetObjectItemCaseSensitive(jn, "manju_video_route");
            const cJSON *mixed = cJSON_GetObjectItemCaseSensitive(jn, "manju_video_routes");
            const char *name = cJSON_GetStringValue(single);
            if (strcmp(nd->agent, "manju-artist") || nd->manju_paint_episode || nd->manju_character_episode ||
                !(episode >= 1 && episode <= 500) || (int)episode != episode ||
                (!!single == !!mixed) ||
                (single && (!name || !*name || strlen(name) >= sizeof nd->manju_video_route)) ||
                (image && (!cJSON_IsString(image) || !*image->valuestring ||
                           strlen(image->valuestring) >= sizeof nd->manju_image_route))) {
                cJSON_Delete(root);
                flow_err(err, "manju_video_episode requires manju-artist and a named video route");
                return -1;
            }
            if (mixed) {
                static const char *keys[] = {"text", "first_frame", "reference"};
                for (size_t k = 0; k < 3; k++) {
                    const char *value = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(mixed, keys[k]));
                    if (!value || !*value || strlen(value) >= sizeof nd->manju_video_routes[k]) {
                        cJSON_Delete(root);
                        flow_err(err, "manju_video_routes requires text, first_frame and reference");
                        return -1;
                    }
                    snprintf(nd->manju_video_routes[k], sizeof nd->manju_video_routes[k], "%s", value);
                }
            } else {
                snprintf(nd->manju_video_route, sizeof nd->manju_video_route, "%s", name);
            }
            if (image) snprintf(nd->manju_image_route, sizeof nd->manju_image_route, "%s", image->valuestring);
            nd->manju_video_episode = (int)episode;
            if (!nd->manju_clip_seconds) nd->manju_clip_seconds = 4;
        }
        cJSON *voice = cJSON_GetObjectItemCaseSensitive(jn, "manju_voice_episode");
        if (voice) {
            double episode = cJSON_GetNumberValue(voice);
            if (strcmp(nd->agent, "manju-voice") || !isfinite(episode) ||
                episode < 1 || episode > 500 || (int)episode != episode) {
                cJSON_Delete(root);
                flow_err(err, "manju_voice_episode requires manju-voice and an episode from 1 to 500");
                return -1;
            }
            nd->manju_voice_episode = (int)episode;
        }
        cJSON *text_route = cJSON_GetObjectItemCaseSensitive(jn, "manju_text_route");
        if (text_route) {
            const char *name = cJSON_GetStringValue(text_route);
            if (strcmp(nd->agent, "manju-director") || !name || !*name ||
                strlen(name) >= sizeof nd->manju_text_route) {
                cJSON_Delete(root);
                flow_err(err, "manju_text_route requires manju-director and a named chat route");
                return -1;
            }
            snprintf(nd->manju_text_route, sizeof nd->manju_text_route, "%s", name);
        }
        cJSON *story = cJSON_GetObjectItemCaseSensitive(jn, "manju_story_episode");
        const cJSON *dialogue = cJSON_GetObjectItemCaseSensitive(jn, "manju_dialogue");
        const cJSON *cast = cJSON_GetObjectItemCaseSensitive(jn, "manju_cast");
        if ((dialogue && (!story || !cJSON_IsBool(dialogue))) ||
            (cast && (!story || !cJSON_IsTrue(dialogue) || !cJSON_IsObject(cast)))) {
            cJSON_Delete(root);
            flow_err(err, "Manju cast requires a dialogue director node");
            return -1;
        }
        nd->manju_dialogue = cJSON_IsTrue(dialogue);
        if (story) {
            double episode = cJSON_GetNumberValue(story);
            const char *chapter = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(jn, "manju_chapter"));
            if (strcmp(nd->agent, "manju-director") || !(episode >= 1 && episode <= 500) ||
                (int)episode != episode || !chapter || !*chapter ||
                strlen(chapter) >= sizeof nd->manju_chapter) {
                cJSON_Delete(root);
                flow_err(err, "manju_story_episode requires manju-director and a valid manju_chapter path");
                return -1;
            }
            nd->manju_story_episode = (int)episode;
            snprintf(nd->manju_chapter, sizeof nd->manju_chapter, "%s", chapter);
            const cJSON *video_plan = cJSON_GetObjectItemCaseSensitive(jn, "manju_story_video_mode");
            if (video_plan) {
                double mode = cJSON_GetNumberValue(video_plan);
                if (!nd->manju_clip_seconds || (mode != MANJU_STORY_VIDEO_MIXED &&
                    mode != MANJU_STORY_VIDEO_WITH_CHARACTER_VIEWS)) {
                    cJSON_Delete(root);
                    flow_err(err, "invalid mix of Manju director video options");
                    return -1;
                }
                nd->manju_story_video_mode = (manju_story_video_mode)mode;
            }
        }
        const cJSON *reference_set = cJSON_GetObjectItemCaseSensitive(jn, "manju_reference_set");
        if (reference_set) {
            const char *key = cJSON_GetStringValue(reference_set);
            if (!manju_references_valid_key(key) ||
                (!nd->manju_story_episode && !nd->manju_video_episode && !nd->manju_character_episode)) {
                cJSON_Delete(root);
                flow_err(err, "invalid Manju character reference set");
                return -1;
            }
            memcpy(nd->manju_reference_set, key, sizeof nd->manju_reference_set);
        }
        const cJSON *use_generated = cJSON_GetObjectItemCaseSensitive(jn, "manju_use_generated_references");
        if (use_generated) {
            if (!nd->manju_video_episode || !reference_set || !cJSON_IsBool(use_generated)) {
                cJSON_Delete(root);
                flow_err(err, "generated character fallback requires a Manju video node with uploaded references");
                return -1;
            }
            nd->manju_use_generated_references = cJSON_IsTrue(use_generated);
        }
        const cJSON *prior_episode = cJSON_GetObjectItemCaseSensitive(jn, "manju_prior_episode");
        if (prior_episode) {
            double previous = cJSON_GetNumberValue(prior_episode);
            if (!nd->manju_story_episode || previous < 1 || previous != nd->manju_story_episode - 1) {
                cJSON_Delete(root);
                flow_err(err, "Manju previous episode must immediately precede a director node episode");
                return -1;
            }
            nd->manju_prior_episode = (int)previous;
        }
        d->n++;
        if (cast) {
            nd->manju_cast_json = cJSON_PrintUnformatted(cast);
            if (!nd->manju_cast_json || strlen(nd->manju_cast_json) > 64 * 1024) {
                cJSON_Delete(root);
                flow_err(err, "Manju cast exceeds 64 KiB or cannot be serialized");
                return -1;
            }
        }
    }

    /* unique ids */
    for (int i = 0; i < d->n; i++)
        for (int j = i + 1; j < d->n; j++)
            if (strcmp(d->nodes[i].id, d->nodes[j].id) == 0) {
                cJSON_Delete(root);
                flow_err(err, "duplicate node id '%s'", d->nodes[i].id);
                return -1;
            }

    /* edges: [{"from","to"}] or [["from","to"]] */
    jedges = cJSON_GetObjectItemCaseSensitive(root, "edges");
    if(jedges && !cJSON_IsArray(jedges)) { cJSON_Delete(root); flow_err(err,"edges must be an array"); return -1; }
    if (jedges && cJSON_IsArray(jedges)) {
        cJSON *je;
        cJSON_ArrayForEach(je, jedges) {
            const char *from = NULL, *to = NULL;
            if (cJSON_IsObject(je)) {
                cJSON *jf = cJSON_GetObjectItemCaseSensitive(je, "from");
                cJSON *jt = cJSON_GetObjectItemCaseSensitive(je, "to");
                if (cJSON_IsString(jf))
                    from = jf->valuestring;
                if (cJSON_IsString(jt))
                    to = jt->valuestring;
            } else if (cJSON_IsArray(je) && cJSON_GetArraySize(je) == 2) {
                cJSON *jf = cJSON_GetArrayItem(je, 0);
                cJSON *jt = cJSON_GetArrayItem(je, 1);
                if (cJSON_IsString(jf))
                    from = jf->valuestring;
                if (cJSON_IsString(jt))
                    to = jt->valuestring;
            }

            if (!from || !to) {
                cJSON_Delete(root);
                flow_err(err, "each edge needs 'from' and 'to'");
                return -1;
            }

            int fi = flow_node_index(d, from), ti = flow_node_index(d, to);
            if (fi < 0 || ti < 0) {
                /* from/to borrow into the cJSON tree — copy before freeing it */
                char fbuf[128], tbuf[128];
                snprintf(fbuf, sizeof(fbuf), "%s", from);
                snprintf(tbuf, sizeof(tbuf), "%s", to);
                cJSON_Delete(root);
                flow_err(err, "edge references unknown node ('%s' -> '%s')", fbuf, tbuf);
                return -1;
            }

            if(flow_add_edge(d,fi,ti,err)) { cJSON_Delete(root); return -1; }
        }
    }

    /* A result reference is also a dependency, even if an edge was omitted. */
    for(int i=0;i<d->n;i++) {
        const char *p=d->nodes[i].task;
        while((p=strstr(p,"{{"))!=NULL) {
            const char *end=strstr(p+2,"}}"); size_t n=end ? (size_t)(end-p-2):0;
            if(!end || !n || n>=64) { cJSON_Delete(root); flow_err(err,"invalid result reference in node '%s'",d->nodes[i].id); return -1; }
            char ref[64]; memcpy(ref,p+2,n); ref[n]=0;
            int from=flow_node_index(d,ref);
            if(from<0) { cJSON_Delete(root); flow_err(err,"unknown result reference '%s' in node '%s'",ref,d->nodes[i].id); return -1; }
            if(flow_add_edge(d,from,i,err)) { cJSON_Delete(root); return -1; }
            p=end+2;
        }
    }
    cJSON_Delete(root);
    return 0;
}

/* Kahn's algorithm: assign layers (longest path from sources); detect cycles.
 * Returns number of nodes assigned (< n means a cycle exists). */
static int flow_layer(flow_dag *d) {
    /* working copy of indeg so the dag stays reusable */
    int indeg[FLOW_MAX_NODES];

    int queue[FLOW_MAX_NODES], qh = 0, qt = 0, done = 0;
    for (int i = 0; i < d->n; i++) {
        d->nodes[i].layer = 0;
        if (d->nodes[i].indeg == 0)
            queue[qt++] = i;
    }

    for (int i = 0; i < d->n; i++)
        indeg[i] = d->nodes[i].indeg;
    while (qh < qt) {
        int u = queue[qh++];
        done++;
        for (int k = 0; k < d->nodes[u].nadj; k++) {
            int v = d->nodes[u].adj[k];
            if (d->nodes[u].layer + 1 > d->nodes[v].layer)
                d->nodes[v].layer = d->nodes[u].layer + 1;
            if (--indeg[v] == 0)
                queue[qt++] = v;
        }
    }

    return done;
}

/* ---------- execution ---------- */

/* ---------- per-node progress registry (keyed by scheduler task id) ----------
 * Flow container tasks never drive the main reasoning engine's progress
 * counters (each node runs its own isolated reasoning instance in a worker
 * thread), so /v1/tasks/<id> previously reported static zeros. This registry
 * snapshots the node list when a run starts and tracks queued/running/ok/error
 * per node so the API can render real execution progress. */
#define FLOW_PROG_MAX 8 /* concurrent tracked runs; full table -> reuse finished slots */

enum { FP_QUEUED = 0, FP_RUNNING = 1, FP_OK = 2, FP_ERROR = 3, FP_BLOCKED = 4, FP_CANCELLED = 5, FP_TIMEOUT = 6 };

typedef struct flow_prog_node {
    char id[64];
    char agent[64];
    int layer;
    int state; /* FP_* */
    int64_t start_ms, end_ms;
    /* Live reasoning instance of the node's agent loop while FP_RUNNING.
     * Set/cleared by the worker under flow_prog_mtx so flow_progress_json can
     * surface in-node progress (round / current tool / executed steps).
     * Display-grade accuracy: the pointer is only ever dereferenced by the
     * lock-free progress pollers, never by the run itself. */
    reasoning *rn;
    cJSON *diagnostics; /* final snapshot, owned by this registry slot */
} flow_prog_node;

typedef struct flow_prog {
    int64_t task_id;
    int n;
    int done; /* run finished; slot reusable */
    flow_prog_node nodes[FLOW_MAX_NODES];
} flow_prog;

static flow_prog flow_progs[FLOW_PROG_MAX];
static mutex_t flow_prog_mtx;
static atomic_int flow_prog_ready; /* 0=uninit 1=initializing 2=ready */

/* First-use init: C11 CAS elects exactly one initializer, late arrivals spin
 * through the tiny init window. */
static void flow_prog_init_once(void) {
    int expect = 0;
    if (atomic_compare_exchange_strong(&flow_prog_ready, &expect, 1)) {
        mutex_init(&flow_prog_mtx);
        atomic_store(&flow_prog_ready, 2);
    } else {
        while (atomic_load(&flow_prog_ready) == 1) {
            /* init takes nanoseconds */
        }
    }
}

/* caller holds flow_prog_mtx */
static flow_prog *flow_prog_slot(int64_t task_id) {
    for (int i = 0; i < FLOW_PROG_MAX; i++)
        if (flow_progs[i].task_id == task_id && flow_progs[i].n > 0)
            return &flow_progs[i];
    return NULL;
}

static void flow_prog_begin(int64_t task_id, const flow_dag *d) {
    flow_prog *p;

    if (task_id < 0)
        return;
    flow_prog_init_once();
    mutex_lock(&flow_prog_mtx);
    p = flow_prog_slot(task_id);
    if (!p) {
        for (int i = 0; i < FLOW_PROG_MAX; i++)
            if (flow_progs[i].n == 0 || flow_progs[i].done) {
                p = &flow_progs[i];
                break;
            }
        if (!p)
            p = &flow_progs[0]; /* table full: overwrite — display-grade data */
    }
    for (int i=0;i<p->n;i++) cJSON_Delete(p->nodes[i].diagnostics);
    memset(p, 0, sizeof(*p));
    p->task_id = task_id;
    p->n = d->n;
    for (int i = 0; i < d->n; i++) {
        snprintf(p->nodes[i].id, sizeof(p->nodes[i].id), "%s", d->nodes[i].id);
        snprintf(p->nodes[i].agent, sizeof(p->nodes[i].agent), "%s", d->nodes[i].agent);
        p->nodes[i].layer = d->nodes[i].layer;
        p->nodes[i].state = FP_QUEUED;
    }
    mutex_unlock(&flow_prog_mtx);
}

static void flow_prog_node_mark(int64_t task_id, const char *id, int state) {
    int64_t now;

    if (task_id < 0 || !id)
        return;
    flow_prog_init_once();
    now = time_now_ms();
    mutex_lock(&flow_prog_mtx);
    flow_prog *p = flow_prog_slot(task_id);
    if (p) {
        for (int i = 0; i < p->n; i++)
            if (strcmp(p->nodes[i].id, id) == 0) {
                p->nodes[i].state = state;
                if (state == FP_RUNNING)
                    p->nodes[i].start_ms = now;
                else
                    p->nodes[i].end_ms = now;
            }
    }
    mutex_unlock(&flow_prog_mtx);
}

static cJSON *flow_node_diagnostics(reasoning *rn) {
    cJSON *o=cJSON_CreateObject();
    if (!o) return NULL;
    char *saved=reasoning_progress_snapshot(rn);cJSON *snapshot=saved?cJSON_Parse(saved):NULL;free(saved);
    const char *keys[]={"stage","activity","model","usage_available","model_failures","model_error"};
    for(size_t i=0;i<sizeof(keys)/sizeof(keys[0]);i++){
        cJSON *field=cJSON_GetObjectItemCaseSensitive(snapshot,keys[i]);
        if(field)cJSON_AddItemToObject(o,keys[i],cJSON_Duplicate(field,1));
    }
    cJSON_Delete(snapshot);
    long long elapsed=0,tin=0,tout=0,llm_ms=0,tool_ms=0;
    int round=0,tools=0,calls=0; const char *cur=NULL;
    reasoning_progress_ex(rn,&elapsed,&round,&tools,&cur,&tin,&tout,&llm_ms,&tool_ms,&calls);
    cJSON_AddNumberToObject(o,"round",round);
    cJSON_AddNumberToObject(o,"tool_calls",tools);
    cJSON_AddNumberToObject(o,"llm_calls",calls);
    cJSON_AddNumberToObject(o,"tokens_in",(double)tin);
    cJSON_AddNumberToObject(o,"tokens_out",(double)tout);
    cJSON_AddNumberToObject(o,"llm_ms",(double)llm_ms);
    cJSON_AddNumberToObject(o,"tool_ms",(double)tool_ms);
    cJSON_AddNumberToObject(o,"elapsed_ms",(double)elapsed);
    if(cur && *cur) cJSON_AddStringToObject(o,"cur_tool",cur);
    char *steps=reasoning_steps_json(rn);
    cJSON *arr=steps ? cJSON_Parse(steps):NULL; free(steps);
    if(arr) cJSON_AddItemToObject(o,"steps",arr);
    return o;
}

/* Bind/unbind the node's live reasoning instance (rn=NULL when the node's
 * agent loop is not running) so flow_progress_json can poll in-node progress. */
static void flow_prog_node_attach(int64_t task_id, const char *id, reasoning *rn) {
    if (task_id < 0 || !id)
        return;
    flow_prog_init_once();
    mutex_lock(&flow_prog_mtx);
    flow_prog *p = flow_prog_slot(task_id);
    if (p) {
        for (int i = 0; i < p->n; i++)
            if (strcmp(p->nodes[i].id, id) == 0) {
                if (!rn && p->nodes[i].rn) {
                    cJSON_Delete(p->nodes[i].diagnostics);
                    p->nodes[i].diagnostics=flow_node_diagnostics(p->nodes[i].rn);
                }
                p->nodes[i].rn = rn;
            }
    }
    mutex_unlock(&flow_prog_mtx);
}

static void flow_prog_end(int64_t task_id) {
    if (task_id < 0)
        return;
    flow_prog_init_once();
    mutex_lock(&flow_prog_mtx);
    flow_prog *p = flow_prog_slot(task_id);
    if (p) {
        int64_t now = time_now_ms();
        for (int i = 0; i < p->n; i++)
            if (p->nodes[i].state == FP_QUEUED || p->nodes[i].state == FP_RUNNING) {
                p->nodes[i].state = FP_ERROR;
                p->nodes[i].end_ms = now;
                p->nodes[i].rn = NULL;
            }
        p->done = 1;
    }
    mutex_unlock(&flow_prog_mtx);
}

char *flow_progress_json(int64_t task_id) {
    char *out = NULL;

    if (task_id < 0)
        return NULL;
    flow_prog_init_once();
    mutex_lock(&flow_prog_mtx);
    flow_prog *p = flow_prog_slot(task_id);
    if (p) {
        cJSON *arr = cJSON_CreateArray();
        if (arr) {
            for (int i = 0; i < p->n; i++) {
                cJSON *o = cJSON_CreateObject();
                if (!o)
                    continue;
                cJSON_AddStringToObject(o, "id", p->nodes[i].id);
                cJSON_AddStringToObject(o, "agent", p->nodes[i].agent);
                cJSON_AddNumberToObject(o, "layer", (double)p->nodes[i].layer);
                cJSON_AddStringToObject(o, "status", p->nodes[i].state == FP_QUEUED  ? "queued"
                                                     : p->nodes[i].state == FP_RUNNING ? "running"
                                                     : p->nodes[i].state == FP_OK      ? "ok"
                                                     : p->nodes[i].state == FP_BLOCKED ? "blocked"
                                                     : p->nodes[i].state == FP_CANCELLED ? "cancelled"
                                                     : p->nodes[i].state == FP_TIMEOUT ? "timeout"
                                                                                       : "error");
                cJSON_AddNumberToObject(o, "start_ms", (double)p->nodes[i].start_ms);
                cJSON_AddNumberToObject(o, "end_ms", (double)p->nodes[i].end_ms);
                /* In-node live progress: poll the node's own reasoning engine
                 * (lock-free display-grade pollers) while its agent loop runs. */
                if (p->nodes[i].rn || p->nodes[i].diagnostics) {
                    cJSON *snapshot=p->nodes[i].rn ? flow_node_diagnostics(p->nodes[i].rn) :
                        cJSON_Duplicate(p->nodes[i].diagnostics,1);
                    cJSON *field;
                    cJSON_ArrayForEach(field,snapshot) {
                        if(field->string) cJSON_AddItemToObject(o,field->string,cJSON_Duplicate(field,1));
                    }
                    cJSON_Delete(snapshot);
                }
                cJSON_AddItemToArray(arr, o);
            }
            out = cJSON_PrintUnformatted(arr);
            cJSON_Delete(arr);
        }
    }
    mutex_unlock(&flow_prog_mtx);
    return out;
}

typedef struct flow_job {
    runtime_ctx *ctx;
    int64_t task_id;
    unsigned step_id;
    task *parent;
    const char *workspace;
    flow_node *nd;
    char *task; /* dynamically expanded; never truncate the node instruction */
    char *result_path; /* durable full result for downstream paginated reads */
    char *out;
    int rc;
} flow_job;

/* Per-agent model override: resolve the agent's provider/model against the
 * route table so each role can run on its own LLM. Returns NULL when the
 * agent has no override or no route matches (node uses ctx->llm). Caller
 * owns the returned client and must llm_destroy it after the node run. */
static llm *flow_agent_llm(runtime_ctx *ctx, const char *agent) {
    if (!ctx || !ctx->agents || !agent || !*agent || !ctx->router) return NULL;
    char *provider = NULL, *model = NULL;
    if (agent_pool_model_copy(ctx->agents, agent, &provider, &model) != 0 ||
        (!provider && !model)) {
        free(provider); free(model);
        return NULL;
    }
    const route *rt = NULL;
    if (provider) {
        for (int i = 0; i < router_count(ctx->router); i++) {
            const route *cand = router_get(ctx->router, (size_t)i);
            if (route_is_chat(cand) && cand->provider && strcmp(cand->provider, provider) == 0) {
                rt = cand;
                break;
            }
        }
    } else {
        rt = router_pick(ctx->router);
    }
    llm *nl = NULL;
    if (rt && (!model || route_is_chat(&(route){.provider = rt->provider, .model = model}))) {
        nl = llm_create(rt->provider, rt->base_url, rt->api_key, model ? model : rt->model);
        if (nl) {
            nl->context_window_tokens = rt->context_window_tokens;
            nl->max_output_tokens = rt->max_output_tokens;
            log_info("flow: agent '%s' runs on %s/%s", agent, rt->provider,
                     model ? model : (rt->model ? rt->model : ""));
        }
    }
    free(provider); free(model);
    return nl;
}

static llm *flow_named_chat_llm(runtime_ctx *ctx, const char *name) {
    route selected = {0};
    llm *model = NULL;
    if (router_copy_named(ctx->router, name, &selected) == 0 && route_is_chat(&selected)) {
        model = llm_create(selected.provider, selected.base_url, selected.api_key, selected.model);
        if (model) {
            model->context_window_tokens = selected.context_window_tokens;
            model->max_output_tokens = selected.max_output_tokens;
        }
    }
    route_clear(&selected);
    return model;
}

/* Same isolation rules as the orchestrator's per-agent instances. */
static reasoning *flow_reasoning_new(runtime_ctx *ctx,const char *workspace,const flow_node *node,llm **owned_llm) {
    reasoning_config rc;
    memset(&rc, 0, sizeof(rc));
    *owned_llm = node->manju_text_route[0] ? flow_named_chat_llm(ctx, node->manju_text_route) :
        flow_agent_llm(ctx, node->agent);
    if (node->manju_text_route[0] && !*owned_llm) return NULL;
    rc.llm = *owned_llm ? *owned_llm : ctx->llm;
    rc.tools = ctx->tools;
    rc.memory = ctx->memory;
    rc.memory_runtime = ctx->memory_v3;
    rc.memory_mmu_enabled = ctx->config ? (int)config_get_int(ctx->config, "context.mmu.enabled", 1) : 1;
    rc.policy = ctx->policy;
    rc.bus = ctx->bus;
    rc.metrics = ctx->metrics;
    rc.trace = ctx->trace;
    rc.workspace = workspace?workspace:ctx->workspace;
    rc.skills = ctx->skills;
    rc.mcp = ctx->mcp;
    rc.state_root = ctx->state_root;
    rc.max_rounds = ctx->config ? (int)config_get_int(ctx->config, "reasoning.max_rounds", AGENT_LOOP_MAX_ROUNDS) : AGENT_LOOP_MAX_ROUNDS;
    rc.usage_acc = ctx->usage; /* per-node token accounting lands on the dashboard */
    reasoning *run = reasoning_new(&rc);
    if (!strcmp(node->agent, "manju-director"))
        reasoning_set_default_effort(run, "none");
    return run;
}

static int flow_abort_requested(void *parent) { return parent && task_should_abort((task *)parent); }

static int flow_story_abort(void *context) {
    flow_job *job = context;
    return flow_abort_requested(job->parent);
}

static void flow_story_progress(const char *stage, int requests, void *context) {
    flow_job *job = context;
    mutex_lock(&flow_prog_mtx);
    flow_prog *flow = flow_prog_slot(job->task_id);
    for (int i = 0; flow && i < flow->n; i++) {
        flow_prog_node *progress = &flow->nodes[i];
        if (strcmp(progress->id, job->nd->id)) continue;
        cJSON *diagnostics = cJSON_CreateObject();
        if (diagnostics) {
            cJSON_AddStringToObject(diagnostics, "director_stage", stage);
            cJSON_AddNumberToObject(diagnostics, "llm_calls", requests);
            cJSON_Delete(progress->diagnostics);
            progress->diagnostics = diagnostics;
        }
        break;
    }
    mutex_unlock(&flow_prog_mtx);
}

static void flow_manju_story(flow_job *j) {
    runtime_ctx *ctx = j->ctx;
    const flow_node *node = j->nd;
    llm *client = node->manju_text_route[0] ? flow_named_chat_llm(ctx, node->manju_text_route) :
        flow_agent_llm(ctx, node->agent);
    if (!client && !node->manju_text_route[0] && ctx->llm) {
        llm *active = ctx->llm;
        client = llm_create(active->provider, active->base_url, active->api_key, active->model);
        if (client) {
            client->context_window_tokens = active->context_window_tokens;
            client->max_output_tokens = active->max_output_tokens;
        }
    }
    if (!client) {
        j->rc = -1;
        j->out = xstrdup("无法使用指定的分镜模型路由。请检查 Model routes 后重试。");
        return;
    }
    int requests = 0;
    int64_t started = time_now_ms();
    j->rc = manju_story_episode(client, j->workspace, node->manju_chapter, node->manju_story_episode,
                               node->manju_clip_seconds, node->manju_story_video_mode,
                               node->manju_reference_set, router_has_image(ctx->router), node->manju_prior_episode,
                               node->manju_dialogue, node->manju_cast_json,
                               flow_story_progress, flow_story_abort, j, &requests, &j->out);
    long long input = 0, output = 0;
    llm_usage_totals(client, &input, &output);
    long long thought = llm_usage_reason_total(client);
    if (ctx->usage && (input || output))
        usage_add_task(ctx->usage, client->model ? client->model : "?", (long)input,
                       (long)(output > thought ? output - thought : 0), (long)thought, j->task_id);
    mutex_lock(&flow_prog_mtx);
    flow_prog *flow = flow_prog_slot(j->task_id);
    for (int i = 0; flow && i < flow->n; i++) {
        flow_prog_node *progress = &flow->nodes[i];
        if (strcmp(progress->id, node->id)) continue;
        cJSON *diagnostics = cJSON_CreateObject();
        if (diagnostics) {
            const char *stage = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(progress->diagnostics, "director_stage"));
            if (stage) cJSON_AddStringToObject(diagnostics, "director_stage", stage);
            cJSON_AddStringToObject(diagnostics, "model", client->model ? client->model : "");
            cJSON_AddNumberToObject(diagnostics, "llm_calls", requests);
            cJSON_AddBoolToObject(diagnostics, "usage_available", input > 0 || output > 0);
            cJSON_AddNumberToObject(diagnostics, "tokens_in", (double)input);
            cJSON_AddNumberToObject(diagnostics, "tokens_out", (double)output);
            cJSON_AddNumberToObject(diagnostics, "elapsed_ms", (double)(time_now_ms() - started));
            cJSON_Delete(progress->diagnostics);
            progress->diagnostics = diagnostics;
        }
        break;
    }
    mutex_unlock(&flow_prog_mtx);
    llm_destroy(client);
}

static int flow_paint_abort(void *context) {
    flow_job *job = context;
    return flow_abort_requested(job->parent);
}

static void flow_paint_progress(int ready, int total, int requests, void *context) {
    flow_job *job = context;
    mutex_lock(&flow_prog_mtx);
    flow_prog *p = flow_prog_slot(job->task_id);
    if (p) {
        for (int i = 0; i < p->n; i++) {
            flow_prog_node *node = &p->nodes[i];
            if (strcmp(node->id, job->nd->id)) continue;
            cJSON *progress = cJSON_CreateObject();
            if (progress) {
                char summary[64];
                int video = job->nd->manju_video_episode != 0;
                const char *stage = video ? "短视频" : job->nd->manju_character_episode ? "角色三视图" : "文生图";
                snprintf(summary, sizeof summary, "%s %d/%d", stage, ready, total);
                if (ready < total) cJSON_AddStringToObject(progress, "cur_tool", summary);
                cJSON_AddNumberToObject(progress, video ? "clips_ready" : "images_ready", ready);
                cJSON_AddNumberToObject(progress, video ? "clips_total" : "images_total", total);
                cJSON_AddNumberToObject(progress, video ? "video_requests" : "image_requests", requests);
                cJSON_Delete(node->diagnostics);
                node->diagnostics = progress;
            }
            break;
        }
    }
    mutex_unlock(&flow_prog_mtx);
}

static void flow_manju_pipeline(flow_job *j, int voice) {
    const char *workspace = j->workspace ? j->workspace : ".";
    const int episode = voice ? j->nd->manju_voice_episode : j->nd->manju_compose_episode;
    int clips = !voice && j->nd->manju_compose_clips;
    const size_t script_size = sizeof(manju_pipeline_py) - 1;
    const char success[] = "\n[light-agent] pipeline complete";
    char script_length[32], shots[64], panels[64], audio[64], audio_manifest[64], video[64], manifest[64], ep[16];
    snprintf(script_length, sizeof(script_length), "%zu", script_size);
    snprintf(ep, sizeof(ep), "%d", episode);
    snprintf(shots, sizeof(shots), "manju/ep%02d/shots.json", episode);
    snprintf(panels, sizeof(panels), "manju/ep%02d/%s", episode, clips ? "clips" : "frames");
    snprintf(audio, sizeof(audio), "manju/ep%02d/audio", episode);
    snprintf(audio_manifest, sizeof(audio_manifest), "manju/ep%02d/audio/audio.json", episode);
    snprintf(video, sizeof(video), "manju/ep%02d/videos/ep%02d%s.mp4", episode, episode, clips ? "-motion" : "");
    snprintf(manifest, sizeof(manifest), "manju/ep%02d/%smanifest.json", episode, clips ? "video-" : "");

    /* Feed the shipped pipeline to Python, without shell interpolation or
     * executing any script left in the workspace by a previous agent. */
    char bootstrap[] =
        "import os, sys\n"
        "source = sys.stdin.buffer.read(int(sys.argv[1]))\n"
        "os.chdir(sys.argv[2])\n"
        "sys.argv = ['manju_pipeline.py'] + sys.argv[3:]\n"
        "workspace = os.path.realpath('.')\n"
        "for i, flag in enumerate(sys.argv):\n"
        "    if flag in ('--shots', '--panels', '--clips', '--audio', '--out', '--manifest'):\n"
        "        path = os.path.realpath(sys.argv[i + 1])\n"
        "        if os.path.commonpath([workspace, path]) != workspace:\n"
        "            raise ValueError('Manju path escapes the workspace')\n"
        "exec(compile(source, 'manju_pipeline.py', 'exec'), {'__name__': '__main__'})\n"
        "print('[light-agent] pipeline complete', flush=True)\n";
#ifdef _WIN32
    char python[] = "python";
#else
    char python[] = "python3";
#endif
    char *argv[] = {python, "-I", "-X", "utf8", "-u", "-c", bootstrap, script_length, (char *)workspace,
                    "compose", "--shots", shots, clips ? "--clips" : "--panels", panels, "--audio", audio,
                    "--out", video, "--ep", ep, "--manifest", manifest, NULL};
    char clip_seconds[4];
    snprintf(clip_seconds, sizeof(clip_seconds), "%d", j->nd->manju_clip_seconds);
    char *voice_argv[] = {python, "-I", "-X", "utf8", "-u", "-c", bootstrap, script_length, (char *)workspace,
                         "tts", "--shots", shots, "--out", audio, "--ep", ep,
                         j->nd->manju_clip_seconds ? "--clip-seconds" : NULL, clip_seconds, NULL};
    const char *stage = voice ? "配音" : "合成";
    j->rc = -1;
    proc_popen *proc = proc_popen_new_direct(voice ? voice_argv : argv, 1);
    if (!proc || proc_popen_write(proc, manju_pipeline_py, script_size) != 0) {
        proc_popen_free(proc);
        j->out = xstrdup("无法启动 Python 漫剧流程，请检查 Python 和漫剧依赖。");
        return;
    }
    int64_t deadline = time_now_ms() + 15 * 60 * 1000;
    while (proc_popen_alive(proc) && !flow_abort_requested(j->parent) && time_now_ms() < deadline) {
        proc_popen_read(proc, 200);
        size_t length = strlen(proc_popen_buffer(proc));
        if (length > 16384) {
            const char *tail = proc_popen_buffer(proc);
            size_t drop = length - 8192;
            while ((tail[drop] & 0xc0) == 0x80) drop++;
            proc_popen_trim(proc, drop);
        }
    }
    if (flow_abort_requested(j->parent) || proc_popen_alive(proc)) {
        j->rc = -4;
        j->out = xstrdup("漫剧流程超过时限或已取消，已停止处理。");
        proc_popen_free(proc);
        return;
    }
    while (proc_popen_read(proc, 50)) {}
    const char *output = proc_popen_buffer(proc);
    size_t length = strlen(output);
    while (length && (output[length - 1] == '\r' || output[length - 1] == '\n'))
        length--;
    size_t marker_length = sizeof(success) - 1;
    int verified = length >= marker_length &&
        !memcmp(output + length - marker_length, success, marker_length);
    strbuf result;
    strbuf_init(&result);
    if (verified) {
        j->rc = 0;
        char *absolute = fs_absolute_path(workspace);
        strbuf_appendf(&result, "漫剧%s完成，产物 `%s/%s`。\n", stage,
                       absolute ? absolute : workspace, voice ? audio_manifest : video);
        free(absolute);
        strbuf_append_n(&result, output, length - marker_length);
    } else {
        strbuf_appendf(&result, "漫剧%s失败，已停止。\n%s", stage, output);
    }
    j->out = strbuf_detach(&result);
    proc_popen_free(proc);
}

static void flow_worker(void *arg) {
    reasoning *r;
    char key[96];

    flow_job *j = (flow_job *)arg;
    if(!j->task){j->rc=-1;j->out=xstrdup("Unable to prepare complete upstream context (allocation or context limit); no node actions executed.");flow_prog_node_mark(j->task_id,j->nd->id,FP_ERROR);return;}
    int64_t node_span = trace_begin_task(j->ctx->trace, j->task_id, "workflow.step");
    trace_span_context(j->ctx->trace, node_span, j->step_id, 0);
    http_set_cancel_check(flow_abort_requested,j->parent);
    flow_event(j->ctx, "execute", j->nd->id, j->nd->agent, j->task);
    flow_prog_node_mark(j->task_id, j->nd->id, FP_RUNNING);
    if (j->nd->manju_story_episode) {
        flow_manju_story(j);
        goto finish;
    }
    if (j->nd->manju_video_episode) {
        if (j->nd->manju_video_routes[0][0]) {
            const char *names[3] = {j->nd->manju_video_routes[0], j->nd->manju_video_routes[1],
                                    j->nd->manju_video_routes[2]};
            j->rc = manju_video_episode_mixed(j->ctx->router, names, j->nd->manju_image_route, j->workspace,
                                             j->nd->manju_video_episode, j->nd->manju_clip_seconds,
                                             j->nd->manju_reference_set, j->nd->manju_use_generated_references,
                                             flow_paint_abort, flow_paint_progress, j, &j->out);
        } else {
            j->rc = manju_video_episode_selected(j->ctx->router, j->nd->manju_video_route,
                                                j->nd->manju_image_route, j->workspace,
                                                j->nd->manju_video_episode, j->nd->manju_clip_seconds,
                                                j->nd->manju_reference_set, j->nd->manju_use_generated_references,
                                                flow_paint_abort, flow_paint_progress, j, &j->out);
        }
        goto finish;
    }
    if (j->nd->manju_character_episode) {
        j->rc = manju_character_views(j->ctx->router, j->nd->manju_image_route, j->workspace,
                                     j->nd->manju_character_episode, j->nd->manju_reference_set, flow_paint_abort,
                                     flow_paint_progress, j, &j->out);
        goto finish;
    }
    if (j->nd->manju_paint_episode) {
        j->rc = manju_paint_episode(j->ctx->router, j->nd->manju_image_route, j->workspace,
                                    j->nd->manju_paint_episode, flow_paint_abort, flow_paint_progress, j, &j->out);
        goto finish;
    }
    if (j->nd->manju_compose_episode || j->nd->manju_voice_episode) {
        flow_manju_pipeline(j, j->nd->manju_voice_episode != 0);
        goto finish;
    }
    llm *node_llm = NULL;
    r = flow_reasoning_new(j->ctx,j->workspace,j->nd,&node_llm);
    if (r) {
        char *prompt = agent_pool_task_prompt(j->ctx->agents, j->nd->agent, j->task);
        reasoning_set_trace_task_id(r, j->task_id);
        reasoning_set_trace_parent(r, node_span);
        reasoning_set_completion_prompt(r,j->nd->task);
        reasoning_set_abort_parent(r,j->parent);
        flow_prog_node_attach(j->task_id, j->nd->id, r);
        char agent_session[192];
        snprintf(agent_session,sizeof(agent_session),"agent:%s",j->nd->agent[0]?j->nd->agent:"default");
        j->rc = prompt ? reasoning_run_ex(r, agent_session, prompt, &j->out) : -1;
        if (j->rc == 0 && !agent_pool_deliverable_valid(j->ctx->agents, j->nd->agent,
                                                           j->task, j->out, j->workspace)) {
            strbuf retry;
            strbuf_init(&retry);
            strbuf_appendf(&retry, "原任务：%s\n尚未交付可验证的 PPTX 文件。"
                                   "请实际生成并检查文件，最终用反引号写出 .pptx 路径。", j->task);
            char *retry_prompt = agent_pool_task_prompt(j->ctx->agents, j->nd->agent, retry.buf);
            strbuf_free(&retry);
            free(j->out); j->out = NULL;
            j->rc = retry_prompt ? reasoning_run_ex(r, agent_session, retry_prompt, &j->out) : -1;
            free(retry_prompt);
            if (j->rc == 0 && !agent_pool_deliverable_valid(j->ctx->agents, j->nd->agent,
                                                               j->task, j->out, j->workspace)) {
                free(j->out);
                j->out = xstrdup("PPT 文件未生成，或最终回答未提供可验证的 .pptx 路径。");
                j->rc = -1;
            }
        }
        flow_prog_node_attach(j->task_id, j->nd->id, NULL);
        free(prompt);
        reasoning_free(r);
    } else {
        j->rc = -1;
        if (j->nd->manju_text_route[0])
            j->out = xstrdup("无法使用指定的分镜模型路由。请检查 Model routes 后重试。");
    }
    llm_destroy(node_llm);

finish:
    http_set_cancel_check(NULL,NULL);
    if (j->parent && task_should_abort(j->parent))
        j->rc = j->parent->cancel_flag ? -3 : -4;
    trace_end(j->ctx->trace, node_span, j->rc == 0 ? 1 : -1);
    if(j->result_path) {
        strbuf full;strbuf_init(&full);
        strbuf_appendf(&full,"# Flow node %s (%s)\n\nExecution workspace: %s\n\n## Original instruction\n%s\n\n## Resolved instruction and upstream context\n%s\n\n## Result (%s)\n%s",
            j->nd->id,j->nd->agent,j->workspace?j->workspace:".",j->nd->task,j->task,j->rc==0?"ok":"error",j->out?j->out:"");
        char *safe=full.buf?secret_redact_ssh_passwords(full.buf,full.len,NULL):NULL;
        if(!safe || fs_write_file(j->result_path,safe,strlen(safe))) {free(j->result_path);j->result_path=NULL;}
        free(safe);strbuf_free(&full);
    }
    const char *result = j->out && *j->out ? j->out : "";
    snprintf(key, sizeof(key), "flow/%s/result", j->nd->id);
    blackboard_put(j->ctx->blackboard, key, result);
    flow_event(j->ctx, "done", j->nd->id, j->nd->agent, j->rc == 0 ? "ok" : "error");
    flow_prog_node_mark(j->task_id, j->nd->id, j->rc == 0 ? FP_OK : j->rc == -3 ? FP_CANCELLED : j->rc == -4 ? FP_TIMEOUT : FP_ERROR);
}

/* Inline a bounded preview only if the complete result was saved. The full
 * artifact includes the original instruction and execution directory, so a
 * downstream reviewer can recover provenance and limitations beyond the head.
 * Node instructions themselves are never cut off by substituted material. */
static char *flow_substitute(flow_dag *d,flow_node *nd,char **results,flow_job *jobs) {
    strbuf out;strbuf_init(&out);
    const char *t=nd->task;
    while(*t) {
        if(t[0]=='{' && t[1]=='{') {
            const char *close=strstr(t+2,"}}");
            if(close && close-t-2>0 && close-t-2<64) {
                char ref[64];size_t n=(size_t)(close-t-2);memcpy(ref,t+2,n);ref[n]=0;
                int ri=flow_node_index(d,ref);
                if(ri>=0 && results[ri]) {
                    const char *body=results[ri],*scan=body,*last=NULL;
                    while((scan=strstr(scan,"\n回答: "))){last=scan+strlen("\n回答: ");++scan;}
                    if(last && *last)body=last;
                    size_t length=strlen(body),preview=length;
                    if(jobs[ri].result_path && preview>FLOW_SUBST_CAP) {
                        preview=FLOW_SUBST_CAP;
                        while(preview && ((unsigned char)body[preview]&0xc0)==0x80)--preview;
                    }
                    size_t overhead=512+(jobs[ri].result_path?strlen(jobs[ri].result_path):0);
                    if(preview>FLOW_MAX_EXPANDED_CONTEXT || overhead>FLOW_MAX_EXPANDED_CONTEXT-preview ||
                       out.len>FLOW_MAX_EXPANDED_CONTEXT-preview-overhead) {
                        strbuf_free(&out);return NULL;
                    }
                    strbuf_appendf(&out,"「上游 %s 结果开始」\n",ref);
                    strbuf_append_n(&out,body,preview);
                    if(preview<length) {
                        strbuf_appendf(&out,"\n[Upstream preview truncated: %llu/%llu bytes. Full result, original instruction and execution workspace: %s. Read this file with file_read and follow next_offset_bytes to retrieve missing implementation details, limitations and unread-file lists. Do not treat the preview as the complete result.]\n",
                            (unsigned long long)preview,(unsigned long long)length,jobs[ri].result_path);
                    } else if(jobs[ri].result_path) {
                        strbuf_appendf(&out,"\n[Upstream complete result/provenance (original instruction and execution workspace): %s.]\n",jobs[ri].result_path);
                    }
                    strbuf_append(&out,"\n「上游结果结束」");
                    t=close+2;continue;
                }
            }
        }
        strbuf_append_n(&out,t++,1);
    }
    if(out.len>FLOW_MAX_EXPANDED_CONTEXT){strbuf_free(&out);return NULL;}
    return strbuf_detach(&out);
}

int flow_validate(const char *dag_json, char **err) {
    if (err)
        *err = NULL;
    if (!dag_json || !*dag_json) {
        flow_err(err, "empty flow document");
        return -1;
    }

    flow_dag *d = (flow_dag *)calloc(1, sizeof(*d));
    if (!d) {
        flow_err(err, "out of memory");
        return -1;
    }
    if (flow_parse(dag_json, d, err) != 0) {
        flow_dag_free(d);
        return -1;
    }
    if (flow_layer(d) < d->n) {
        flow_err(err, "cycle detected in flow graph");
        flow_dag_free(d);
        return -1;
    }

    flow_dag_free(d);
    return 0;
}

int flow_run(runtime_ctx *ctx, const char *dag_json, int64_t task_id, char **answer, char **trace_json) {
    char *err = NULL;
    int maxlayer = 0;
    int failed = 0;
    char **results;
    char **tasks;
    /* trace + answer (sink nodes = no outgoing edges) */
    cJSON *trace;
    strbuf fin;
    char *trace_str;

    if (answer)
        *answer = NULL;
    if (trace_json)
        *trace_json = NULL;
    if (!ctx || !dag_json || !*dag_json || !answer)
        return -1;

    flow_dag *d = (flow_dag *)calloc(1, sizeof(*d));
    if (!d)
        return -1;
    if (flow_parse(dag_json, d, &err) != 0) {
        log_warn("flow: parse failed: %s", err ? err : "?");
        free(err);
        flow_dag_free(d);
        return -1;
    }

    if (flow_layer(d) < d->n) {
        log_warn("flow: cycle detected");
        flow_dag_free(d);
        return -1;
    }

    /* every node's agent must be registered */
    for (int i = 0; i < d->n; i++) {
        if (agent_pool_find(ctx->agents, d->nodes[i].agent) < 0) {
            log_warn("flow: node '%s' references unregistered agent '%s'", d->nodes[i].id, d->nodes[i].agent);
            flow_dag_free(d);
            return -1;
        }
    }

    for (int i = 0; i < d->n; i++)
        if (d->nodes[i].layer > maxlayer)
            maxlayer = d->nodes[i].layer;

    flow_prog_begin(task_id, d);

    results = (char **)calloc((size_t)d->n, sizeof(char *));
    tasks = (char **)calloc((size_t)d->n, sizeof(char *));
    flow_job *jobs = (flow_job *)calloc((size_t)d->n, sizeof(flow_job));
    if (!results || !tasks || !jobs) {
        free(results);
        free(tasks);
        free(jobs);
        flow_prog_end(task_id);
        flow_dag_free(d);
        return -1;
    }

    task *parent = ctx->scheduler && task_id >= 0 ? scheduler_acquire(ctx->scheduler,task_id) : NULL;
    for (int L = 0; L <= maxlayer; L++) {
        int layern = 0, runidx[FLOW_MAX_NODES];
        for (int i = 0; i < d->n; i++) {
            if (d->nodes[i].layer != L) continue;
            if (parent && task_should_abort(parent)) {
                jobs[i].rc=parent->cancel_flag ? -3 : -4; failed=1;
                results[i]=xstrdup(parent->cancel_flag ? "Flow cancelled" : "Flow timed out");
                flow_prog_node_mark(task_id,d->nodes[i].id,parent->cancel_flag ? FP_CANCELLED : FP_TIMEOUT);
                continue;
            }
            const char *blocked_by = NULL;
            for (int u=0;u<d->n && !blocked_by;u++)
                for(int k=0;k<d->nodes[u].nadj;k++)
                    if(d->nodes[u].adj[k]==i && jobs[u].rc!=0) { blocked_by=d->nodes[u].id; break; }
            if (blocked_by) {
                jobs[i].rc=-2; failed=1;
                char message[256]; snprintf(message,sizeof(message),"前置节点 %s 未成功完成，本节点未执行。",blocked_by);
                results[i]=xstrdup(message);
                flow_prog_node_mark(task_id,d->nodes[i].id,FP_BLOCKED);
                flow_event(ctx,"blocked",d->nodes[i].id,d->nodes[i].agent,message);
            } else runidx[layern++]=i;
        }
        /* substitute upstream results into task templates, set up jobs */
        for (int k = 0; k < layern; k++) {
            int i = runidx[k];
            tasks[i] = flow_substitute(d, &d->nodes[i], results,jobs);
            jobs[i].ctx = ctx;
            jobs[i].parent = parent;
            jobs[i].workspace=parent && parent->workspace?parent->workspace:ctx->workspace;
            jobs[i].task_id = task_id;
            jobs[i].step_id = (unsigned)i + 1;
            jobs[i].nd = &d->nodes[i];
            jobs[i].task=tasks[i];
            if(ctx->state_root && task_id>=0) {
                char relative[96],directory[4096],path[4096];
                snprintf(relative,sizeof(relative),"flow-results/%lld",(long long)task_id);
                path_join(directory,sizeof(directory),ctx->state_root,relative);
                if(!fs_mkdirs(directory)) {
                    snprintf(relative,sizeof(relative),"node-%02d.md",i);
                    path_join(path,sizeof(path),directory,relative);
                    jobs[i].result_path=fs_absolute_path(path);
                }
            }
            jobs[i].out = NULL;
            jobs[i].rc = -1;
        }
        /* Keep per-layer concurrency bounded as the graph grows. */
        for (int base = 0; base < layern; base += FLOW_MAX_PARALLEL) {
            thread_t *threads[FLOW_MAX_PARALLEL] = {0};
            int batch = layern - base;
            if (batch > FLOW_MAX_PARALLEL)
                batch = FLOW_MAX_PARALLEL;
            for (int k = 0; k < batch; k++) {
                int i = runidx[base + k];
                threads[k] = thread_create(flow_worker, &jobs[i]);
                if (!threads[k])
                    flow_worker(&jobs[i]); /* spawn failed → inline */
            }
            for (int k = 0; k < batch; k++) {
                int i = runidx[base + k];
                if (threads[k])
                    thread_join(threads[k]);
                results[i] = jobs[i].out; /* may be NULL on failure */
                if (jobs[i].rc!=0) failed=1;
            }
        }
    }

    /* trace + answer (sink nodes = no outgoing edges) */
    trace = cJSON_CreateArray();
    strbuf_init(&fin);
    for (int i = 0; i < d->n; i++) {
        const char *result = results[i] ? results[i] : "";
        cJSON *st = cJSON_CreateObject();
        if (st) {
            cJSON_AddStringToObject(st, "id", d->nodes[i].id);
            cJSON_AddStringToObject(st, "agent", d->nodes[i].agent);
            cJSON_AddStringToObject(st, "task", tasks[i] ? tasks[i] : d->nodes[i].task);
            cJSON_AddNumberToObject(st, "layer", (double)d->nodes[i].layer);
            cJSON_AddStringToObject(st, "status", jobs[i].rc == 0 ? "ok" : jobs[i].rc == -2 ? "blocked" : jobs[i].rc == -3 ? "cancelled" : jobs[i].rc == -4 ? "timeout" : "error");
            cJSON_AddStringToObject(st, "result", result);
            if(jobs[i].result_path)cJSON_AddStringToObject(st,"result_path",jobs[i].result_path);
            cJSON_AddItemToArray(trace, st);
        }
        if (jobs[i].rc != 0) {
            /* failed node: surface the failure explicitly so the merge LLM
             * reports it instead of inventing content around an empty slot */
            strbuf_appendf(&fin, "%s: [%s] %s\n", d->nodes[i].id,
                               jobs[i].rc == -2 ? "依赖未完成，节点未执行" : "节点执行失败",
                               result && *result ? result : "(agent run failed)");
            continue;
        }
        if (d->nodes[i].nadj == 0 && *result)
            strbuf_appendf(&fin, "%s: %s\n", d->nodes[i].id, result);
        /* publish per-node result to the agent pool like agent runs do */
        if (jobs[i].rc == 0 && results[i] && *results[i]) {
            char rk[160];
            snprintf(rk, sizeof(rk), "result:%s", d->nodes[i].agent);
            agent_post(ctx->agents, d->nodes[i].agent, rk, results[i]);
        }
    }

    trace_str = cJSON_PrintUnformatted(trace);
    if (trace_str) {
        blackboard_put(ctx->blackboard, "flow/trace", trace_str);
        if (trace_json)
            *trace_json = xstrdup(trace_str);
        free(trace_str);
    }

    flow_prog_end(task_id);
    cJSON_Delete(trace);
    for (int i = 0; i < d->n; i++)
        free(results[i]);
    for (int i = 0; i < d->n; i++)
        free(tasks[i]);
    free(results);
    free(tasks);
    for(int i=0;i<d->n;i++)free(jobs[i].result_path);
    free(jobs);
    flow_dag_free(d);

    *answer = fin.len > 0 ? fin.buf : xstrdup("(flow produced no output)");
    if (parent) {
        if (task_should_abort(parent) && !parent->cancel_flag) parent->timed_out=1;
        scheduler_release(ctx->scheduler,parent);
    }
    return failed ? -1 : 0;
}
