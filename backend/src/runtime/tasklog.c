/* tasklog.c — durable task journal. See tasklog.h. */
#ifndef _WIN32
#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L
#endif
#include "runtime/tasklog.h"
#include "infra/util.h"
#include "os/os_fs.h"
#include "os/os_thread.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <errno.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <io.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif
#include "cJSON.h"


struct tasklog {
    mutex_t mtx;
    cJSON *session_states; /* initialized lazily; updated on append */
    char path[600]; /* <state_root>/tasks.jsonl */
};

static void session_state_set(tasklog *tl,int64_t id,const char *session,const char *status){
    const char *key=session && *session?session:"default";
    cJSON *o=cJSON_CreateObject();cJSON_AddNumberToObject(o,"id",(double)id);cJSON_AddStringToObject(o,"status",status?status:"?");
    cJSON_DeleteItemFromObjectCaseSensitive(tl->session_states,key);cJSON_AddItemToObject(tl->session_states,key,o);
}
static void tasklog_path(char *out, size_t n, const char *state_root) {
    char dir[600];

    path_join(dir, sizeof(dir), state_root ? state_root : "state", "journal");
    fs_mkdirs(dir);
    path_join(out, n, dir, "tasks.jsonl");
}

tasklog *tasklog_new(const char *state_root) {
    tasklog *tl = (tasklog *)calloc(1, sizeof(tasklog));

    if (!tl)
        return NULL;
    tasklog_path(tl->path, sizeof(tl->path), state_root);
    mutex_init(&tl->mtx);
    return tl;
}

void tasklog_free(tasklog *tl) {
    if (!tl)
        return;
    cJSON_Delete(tl->session_states);
    mutex_destroy(&tl->mtx);
    free(tl);
}

static void checkpoint_path(tasklog *tl,int64_t id,unsigned slot,char *path,size_t size) {
    snprintf(path,size,"%s.%lld.progress.%u",tl->path,(long long)id,slot);
}
int tasklog_checkpoint(tasklog *tl,int64_t id,unsigned seq,const char *trace) {
    if(!tl || id<0 || !trace)return -1;
    cJSON *array=cJSON_Parse(trace),*o=cJSON_CreateObject();
    if(!cJSON_IsArray(array) || !o){cJSON_Delete(array);cJSON_Delete(o);return -1;}
    cJSON_AddNumberToObject(o,"id",(double)id);cJSON_AddNumberToObject(o,"seq",seq);
    cJSON_AddItemToObject(o,"trace",array);char *text=cJSON_PrintUnformatted(o);cJSON_Delete(o);
    if(!text)return -1;
    char path[700];checkpoint_path(tl,id,seq%2,path,sizeof(path));
    mutex_lock(&tl->mtx);int rc=fs_write_file(path,text,strlen(text));mutex_unlock(&tl->mtx);
    free(text);return rc;
}
static char *checkpoint_read(tasklog *tl,int64_t id) {
    cJSON *best=NULL;double seq=-1;
    for(unsigned i=0;i<2;i++) {
        char path[700];checkpoint_path(tl,id,i,path,sizeof(path));char *text=fs_read_file(path);
        cJSON *o=text?cJSON_Parse(text):NULL;free(text);
        cJSON *key=cJSON_GetObjectItemCaseSensitive(o,"id"),*version=cJSON_GetObjectItemCaseSensitive(o,"seq");
        if(cJSON_IsNumber(key) && key->valuedouble==(double)id && cJSON_IsNumber(version) && version->valuedouble>seq && cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(o,"trace"))) {
            cJSON_Delete(best);best=o;seq=version->valuedouble;
        } else cJSON_Delete(o);
    }
    char *text=best?cJSON_PrintUnformatted(cJSON_GetObjectItemCaseSensitive(best,"trace")):NULL;
    cJSON_Delete(best);return text;
}

void tasklog_record(tasklog *tl, int64_t id, const char *status, const char *session, const char *input,
                    const char *output, const char *trace_json, const char *spans_json) {
    tasklog_record_access(tl,id,status,session,input,output,trace_json,spans_json,0);
}
void tasklog_record_access(tasklog *tl,int64_t id,const char *status,const char *session,const char *input,
    const char *output,const char *trace_json,const char *spans_json,int permission_mode){
    cJSON *o;
    char *line;
    FILE *f;

    /* Scheduler task ids begin at zero; only negative ids are invalid. */
    if (!tl || id < 0)
        return;
    o = cJSON_CreateObject();
    if (!o)
        return;
    cJSON_AddNumberToObject(o, "id", (double)id);
    cJSON_AddStringToObject(o, "status", status ? status : "?");
    cJSON_AddNumberToObject(o,"permission_mode",permission_mode>=0&&permission_mode<=2?permission_mode:1);
    cJSON_AddStringToObject(o, "session", session && *session ? session : "");
    cJSON_AddStringToObject(o, "input", input ? input : "");
    if (output && *output) {
        /* This is the durable answer, not an input-context preview. Cutting
         * here silently destroys the result after navigation/restart and can
         * split a UTF-8 codepoint. Context packing has its own budgets. */
        char *safe = str_utf8_sanitize(output);
        cJSON_AddStringToObject(o, "output", safe ? safe : "");
        free(safe);
    }
    /* task_trace_add already bounds the timeline to 128 events. A byte cap
     * here discarded the entire failed execution record for long tasks. */
    if (trace_json && *trace_json) {
        cJSON *trace = cJSON_Parse(trace_json);
        if (trace && cJSON_IsArray(trace))
            cJSON_AddItemToObject(o, "trace", trace);
        else
            cJSON_Delete(trace);
    }
    if (spans_json && *spans_json) {
        cJSON *spans = cJSON_Parse(spans_json);
        if (spans && cJSON_IsArray(spans))
            cJSON_AddItemToObject(o, "spans", spans);
        else
            cJSON_Delete(spans);
    }
    cJSON_AddNumberToObject(o, "ts", (double)time(NULL) * 1000);
    line = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (!line)
        return;

    mutex_lock(&tl->mtx);
    f = fopen(tl->path, "a+b");
    if (f) {
        fseek(f,0,SEEK_END);
        long size=ftell(f);
        if(size>0) {
            fseek(f,-1,SEEK_END); int tail=fgetc(f); fseek(f,0,SEEK_END);
            if(tail!='\n') fputc('\n',f); /* isolate an interrupted partial JSON line */
        }
        fputs(line, f);
        fputc('\n', f);
        fclose(f);
        if(status && strcmp(status,"RUNNING") && strcmp(status,"QUEUED")) {
            for(unsigned i=0;i<2;i++){char path[700];checkpoint_path(tl,id,i,path,sizeof(path));fs_remove(path);}
        }
        if(tl->session_states)session_state_set(tl,id,session,status);
    }
    mutex_unlock(&tl->mtx);
    free(line);
}

/* Parse up to `limit` (0 = all) newest records; returns a cJSON array or
 * NULL. `pick` (optional) filters by task id (any status). */
static cJSON *journal_parse_session(const char *path, int limit, int64_t pick_id,const char *session) {
    FILE *f=fopen(path,"rb");
    if(!f)return NULL;
    cJSON *arr=cJSON_CreateArray();
    size_t cap=4096,used=0; char *buf=malloc(cap);
    if(!arr || !buf){free(buf);cJSON_Delete(arr);fclose(f);return NULL;}
    /* Stream complete records; file growth must not hide all historical answers.
     * Limit the number of records retained, never the text within a record. */
    int ch;
    do {
        ch=fgetc(f);
        if(ch!='\n' && ch!=EOF){
            if(used+1>=cap){
                if(cap>SIZE_MAX/2){free(buf);cJSON_Delete(arr);fclose(f);return NULL;}
                size_t next=cap*2;char *grown=realloc(buf,next);
                if(!grown){free(buf);cJSON_Delete(arr);fclose(f);return NULL;}
                buf=grown;cap=next;
            }
            buf[used++]=(char)ch;continue;
        }
        if(!used)continue;
        buf[used]=0;used=0;
        /* Old versions could cut a UTF-8 sequence inside an answer. */
        char *valid=str_utf8_sanitize(buf);
        cJSON *o=valid?cJSON_Parse(valid):NULL;free(valid);
        if(!o)continue;
        if(session){
            const char *tag=cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(o,"session"));
            if(strcmp(tag&&*tag?tag:"default",session)){cJSON_Delete(o);continue;}
            cJSON *id=cJSON_GetObjectItemCaseSensitive(o,"id");
            if(cJSON_IsNumber(id))for(int i=cJSON_GetArraySize(arr)-1;i>=0;i--){
                cJSON *previous=cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(arr,i),"id");
                if(cJSON_IsNumber(previous)&&previous->valuedouble==id->valuedouble){cJSON_DeleteItemFromArray(arr,i);break;}
            }
        }
        if(pick_id!=INT64_MIN){
            cJSON *id=cJSON_GetObjectItemCaseSensitive(o,"id");
            if(!cJSON_IsNumber(id) || (int64_t)id->valuedouble!=pick_id){cJSON_Delete(o);continue;}
        }
        cJSON_AddItemToArray(arr,o);
        if(limit>0 && cJSON_GetArraySize(arr)>limit)cJSON_Delete(cJSON_DetachItemFromArray(arr,0));
    }while(ch!=EOF);
    free(buf);fclose(f);
    return arr;
}

static cJSON *journal_parse(const char *path,int limit,int64_t pick_id){return journal_parse_session(path,limit,pick_id,NULL);}
char *tasklog_session_json(tasklog *tl,const char *session){
    if(!tl)return xstrdup("[]");
    mutex_lock(&tl->mtx);cJSON *arr=journal_parse_session(tl->path,0,INT64_MIN,session&&*session?session:"default");mutex_unlock(&tl->mtx);
    char *text=arr?cJSON_PrintUnformatted(arr):xstrdup("[]");cJSON_Delete(arr);return text;
}
char *tasklog_json(tasklog *tl, int limit) {
    cJSON *arr;
    char *s;

    if (!tl)
        return xstrdup("[]");
    mutex_lock(&tl->mtx);
    arr = journal_parse(tl->path, limit > 0 ? limit : 0, INT64_MIN);
    mutex_unlock(&tl->mtx);
    if (!arr)
        return xstrdup("[]");
    s = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    return s ? s : xstrdup("[]");
}

/* A page scans a fixed snapshot of the append-only journal. The file identity
 * distinguishes rotation, while an anchor over the most recent public
 * record's metadata detects changed contents without publishing user data. */
#define TRACE_LINE_LIMIT (32u * 1024u * 1024u)

typedef struct {
    uint64_t file;
    uint64_t offset;
    uint64_t anchor_offset;
    uint64_t anchor;
} trace_cursor;

static int journal_seek(FILE *file, uint64_t offset) {
    if (offset > INT64_MAX)
        return -1;
#ifdef _WIN32
    return _fseeki64(file, (int64_t)offset, SEEK_SET);
#else
    return fseeko(file, (off_t)offset, SEEK_SET);
#endif
}

static int journal_identity(FILE *file, uint64_t *generation, uint64_t *size) {
#ifdef _WIN32
    BY_HANDLE_FILE_INFORMATION info;
    intptr_t handle = _get_osfhandle(_fileno(file));
    if (handle == -1 || !GetFileInformationByHandle((HANDLE)handle, &info) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
        return -1;
    const uint64_t identity[] = {
        info.dwVolumeSerialNumber,
        ((uint64_t)info.nFileIndexHigh << 32) | info.nFileIndexLow,
        ((uint64_t)info.ftCreationTime.dwHighDateTime << 32) | info.ftCreationTime.dwLowDateTime
    };
    *size = ((uint64_t)info.nFileSizeHigh << 32) | info.nFileSizeLow;
#else
    struct stat info;
    if (fstat(fileno(file), &info) != 0 || !S_ISREG(info.st_mode) || info.st_size < 0)
        return -1;
    const uint64_t identity[] = { (uint64_t)info.st_dev, (uint64_t)info.st_ino };
    *size = (uint64_t)info.st_size;
#endif
    *generation = hash64(identity, sizeof identity);
    return *size <= INT64_MAX ? 0 : -1;
}

static int trace_cursor_parse(const char *text, trace_cursor *cursor) {
    memset(cursor, 0, sizeof(*cursor));
    if (!text || !*text)
        return 0;
    if (strlen(text) != 70 || memcmp(text, "v1.", 3) != 0)
        return -1;
    uint64_t values[4] = {0};
    const char *p = text + 3;
    for (unsigned i = 0; i < 4; i++) {
        for (unsigned digit = 0; digit < 16; digit++, p++) {
            unsigned char c = (unsigned char)*p;
            if (c >= '0' && c <= '9')
                values[i] = values[i] * 16 + (c - '0');
            else if (c >= 'a' && c <= 'f')
                values[i] = values[i] * 16 + (c - 'a' + 10);
            else
                return -1;
        }
        if (i < 3 && *p++ != '.')
            return -1;
    }
    *cursor = (trace_cursor){values[0], values[1], values[2], values[3]};
    if (cursor->offset > INT64_MAX || (cursor->anchor && cursor->anchor_offset >= cursor->offset) ||
        (!cursor->anchor && cursor->anchor_offset))
        return -1;
    return 0;
}

/* Returns 1 on a complete line, 0 for a partial tail, -1 for I/O/allocation
 * failure, -2 when one record exceeds the configured safety bound. */
static int read_trace_line(FILE *file, uint64_t available, char **buffer, size_t *capacity, size_t *consumed) {
    *consumed = 0;
    while (*consumed < available) {
        int ch = fgetc(file);
        if (ch == EOF)
            return -1;
        if (ch == '\n') {
            if (*consumed)
                (*buffer)[*consumed] = '\0';
            (*consumed)++;
            return 1;
        }
        if (*consumed >= TRACE_LINE_LIMIT)
            return -2;
        if (*consumed + 1 >= *capacity) {
            size_t next = *capacity ? *capacity * 2 : 4096;
            if (next > TRACE_LINE_LIMIT + 1u)
                next = TRACE_LINE_LIMIT + 1u;
            char *grown = realloc(*buffer, next);
            if (!grown)
                return -1;
            *buffer = grown;
            *capacity = next;
        }
        (*buffer)[(*consumed)++] = (char)ch;
    }
    return 0;
}

static cJSON *parse_trace_line(const char *line, size_t len) {
    if (!line || !len || memchr(line, '\0', len))
        return NULL;
    if (str_utf8_valid_n(line, (long long)len))
        return cJSON_ParseWithLengthOpts(line, len + 1, NULL, 1);
    char *smoothed = str_utf8_sanitize(line);
    cJSON *record = smoothed ? cJSON_ParseWithOpts(smoothed, NULL, 1) : NULL;
    free(smoothed);
    return record;
}

static uint64_t trace_anchor(cJSON *record) {
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(record, "id");
    const cJSON *ts = cJSON_GetObjectItemCaseSensitive(record, "ts");
    const char *status = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(record, "status"));
    if (!cJSON_IsNumber(id) || !cJSON_IsNumber(ts) || !status || strlen(status) > 24)
        return 0;
    char metadata[120];
    int size = snprintf(metadata, sizeof metadata, "%.17g|%.17g|%s", id->valuedouble, ts->valuedouble, status);
    return size > 0 && (size_t)size < sizeof metadata ? hash64(metadata, (size_t)size) : 0;
}

static int trace_is_terminal(cJSON *record) {
    const char *s = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(record, "status"));
    return s && (!strcmp(s,"DONE") || !strcmp(s,"FAILED") || !strcmp(s,"TIMEOUT") ||
                 !strcmp(s,"CANCELLED") || !strcmp(s,"INTERRUPTED"));
}

static int trace_copy_field(cJSON *output, const cJSON *input, const char *name, int string, size_t max_len) {
    const cJSON *field = cJSON_GetObjectItemCaseSensitive(input, name);
    if (string) {
        const char *value = cJSON_GetStringValue(field);
        return !value || strlen(value) > max_len || cJSON_AddStringToObject(output, name, value);
    }
    return !cJSON_IsNumber(field) || cJSON_AddNumberToObject(output, name, field->valuedouble);
}

static const char *trace_public_name(const char *name) {
    static const char *allowed[] = {
        "task.run", "llm.plan", "workflow.step", "evolver.file_read.retry",
        "tool.file_read", "tool.file_write", "tool.file_edit", "tool.file_delete",
        "tool.file_copy", "tool.glob", "tool.grep", "tool.list_dir", "tool.shell",
        "tool.git", "tool.delegate", "tool.http_request", "tool.web_fetch", "tool.web_search",
        "tool.image_generate", "tool.skill_manage", "tool.memory_search", "tool.memory_store"
    };
    if (!name)
        return "other";
    for (size_t i = 0; i < sizeof allowed / sizeof allowed[0]; i++)
        if (strcmp(name, allowed[i]) == 0)
            return allowed[i];
    return strncmp(name, "tool.", 5) == 0 ? "tool.other" : "other";
}

static int trace_copy_counter(cJSON *out, const cJSON *in, const char *name) {
    const cJSON *field = cJSON_GetObjectItemCaseSensitive(in, name);
    if (!cJSON_IsNumber(field) || !(field->valuedouble >= 0 && field->valuedouble <= 9007199254740991.0) ||
        field->valuedouble != (double)(uint64_t)field->valuedouble)
        return 1;
    return cJSON_AddNumberToObject(out, name, field->valuedouble) != NULL;
}

static int append_trace_event(cJSON *records, cJSON *record, unsigned version) {
    const cJSON *spans = cJSON_GetObjectItemCaseSensitive(record, "spans");
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(record, "id");
    if (!trace_is_terminal(record) || !cJSON_IsArray(spans) || !cJSON_IsNumber(id) ||
        id->valuedouble < 0 || id->valuedouble >= 9007199254740991.0)
        return 0;
    cJSON *entry = cJSON_CreateObject();
    if (!entry)
        return -1;
    if (!trace_copy_field(entry, record, "id", 0, 0) || !trace_copy_field(entry, record, "status", 1, 24) ||
        (version == 1 && !trace_copy_field(entry, record, "session", 1, 128)) ||
        !trace_copy_field(entry, record, "ts", 0, 0))
        goto failed;
    cJSON *dst = cJSON_AddArrayToObject(entry, "spans");
    if (!dst)
        goto failed;
    const cJSON *span;
    unsigned remaining = 128;
    cJSON_ArrayForEach(span, spans) {
        if (remaining == 0)
            break;
        if (!cJSON_IsObject(span))
            continue;
        cJSON *item = cJSON_CreateObject();
        if (!cJSON_AddItemToArray(dst, item)) {
            cJSON_Delete(item);
            goto failed;
        }
        remaining--;
        static const char *numbers[] = {"id", "task_id", "start_ms", "end_ms", "duration_ms", "status"};
        for (size_t i = 0; i < sizeof numbers / sizeof numbers[0]; i++)
            if (!trace_copy_field(item, span, numbers[i], 0, 0))
                goto failed;
        if (version == 1) {
            if (!trace_copy_field(item, span, "name", 1, 120))
                goto failed;
        } else {
            const char *name = trace_public_name(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(span, "name")));
            if (!cJSON_AddStringToObject(item, "name", name))
                goto failed;
            static const char *context[] = {"step_id", "parent_id", "tokens_in", "tokens_out"};
            for (size_t i = 0; i < sizeof context / sizeof context[0]; i++)
                if (!trace_copy_counter(item, span, context[i]))
                    goto failed;
        }
    }
    if (!cJSON_AddItemToArray(records, entry))
        goto failed;
    return 1;
failed:
    cJSON_Delete(entry);
    return -1;
}

tasklog_trace_result tasklog_trace_page_version(tasklog *tl, const char *after, unsigned limit,
                                                unsigned version, char **page) {
    if (!tl || !page)
        return TASKLOG_TRACE_PAGE_ERROR;
    *page = NULL;
    trace_cursor cursor;
    if (limit < 1 || limit > 100 || (version != 1 && version != 2) || trace_cursor_parse(after, &cursor) != 0)
        return TASKLOG_TRACE_CURSOR_INVALID;
    int resume = after && *after;
    uint64_t size = 0, generation = 0;
    mutex_lock(&tl->mtx);
    FILE *file = fopen(tl->path, "rb");
    int missing = !file && errno == ENOENT;
    int opened = file && journal_identity(file, &generation, &size) == 0;
    mutex_unlock(&tl->mtx);
    if (!opened && !missing) {
        if (file)
            fclose(file);
        return TASKLOG_TRACE_PAGE_ERROR;
    }
    tasklog_trace_result status = TASKLOG_TRACE_PAGE_ERROR;
    cJSON *root = NULL;
    char *line = NULL;
    size_t capacity = 0;
    unsigned skipped = 0, count = 0;
    int more = 0;
    if (resume && (!file || generation != cursor.file)) {
        status = TASKLOG_TRACE_CURSOR_ROTATED;
        goto done;
    }
    if (resume && size < cursor.offset) {
        status = TASKLOG_TRACE_CURSOR_TRUNCATED;
        goto done;
    }
    if (file && cursor.offset) {
        if (journal_seek(file, cursor.offset - 1) != 0 || fgetc(file) != '\n') {
            status = TASKLOG_TRACE_CURSOR_CHANGED;
            goto done;
        }
        if (cursor.anchor) {
            size_t used;
            if (journal_seek(file, cursor.anchor_offset) != 0 ||
                read_trace_line(file, cursor.offset - cursor.anchor_offset, &line, &capacity, &used) != 1) {
                status = TASKLOG_TRACE_CURSOR_CHANGED;
                goto done;
            }
            cJSON *anchored = parse_trace_line(line, used - 1);
            uint64_t anchor = trace_anchor(anchored);
            cJSON_Delete(anchored);
            if (anchor != cursor.anchor) {
                status = TASKLOG_TRACE_CURSOR_CHANGED;
                goto done;
            }
        }
    }

    root = cJSON_CreateObject();
    cJSON *records = root ? cJSON_AddArrayToObject(root, "records") : NULL;
    if (!records)
        goto done;
    if (file && journal_seek(file, cursor.offset) != 0)
        goto done;
    uint64_t start = cursor.offset;
    for (unsigned scanned = 0; cursor.offset < size; scanned++) {
        if (count == limit || scanned == 512 || cursor.offset - start >= TRACE_LINE_LIMIT) {
            more = 1;
            break;
        }
        size_t used;
        int read = read_trace_line(file, size - cursor.offset, &line, &capacity, &used);
        if (read == 0)
            break; /* Never advance past a torn/in-flight line. */
        if (read == -2) {
            if (cursor.offset != start) {
                more = 1;
                break;
            }
            status = TASKLOG_TRACE_RECORD_LIMIT;
            goto done;
        }
        if (read < 0)
            goto done;
        cJSON *record = parse_trace_line(line, used - 1);
        if (cJSON_IsObject(record)) {
            int added = append_trace_event(records, record, version);
            uint64_t anchor = trace_anchor(record);
            cJSON_Delete(record);
            if (added < 0)
                goto done;
            count += (unsigned)added;
            if (anchor) {
                cursor.anchor_offset = cursor.offset;
                cursor.anchor = anchor;
            }
        } else {
            cJSON_Delete(record);
            if (used > 1)
                skipped++;
        }
        cursor.offset += used;
    }
    char next[TASKLOG_TRACE_CURSOR_MAX] = "";
    if (file)
        snprintf(next, sizeof next, "v1.%016llx.%016llx.%016llx.%016llx", (unsigned long long)generation,
                 (unsigned long long)cursor.offset, (unsigned long long)cursor.anchor_offset,
                 (unsigned long long)cursor.anchor);
    if ((version == 2 && !cJSON_AddNumberToObject(root, "version", 2)) ||
        !cJSON_AddStringToObject(root, "next_cursor", next) || !cJSON_AddBoolToObject(root, "has_more", more) ||
        !cJSON_AddNumberToObject(root, "skipped_records", skipped))
        goto done;
    *page = cJSON_PrintUnformatted(root);
    if (*page)
        status = TASKLOG_TRACE_PAGE_OK;
done:
    cJSON_Delete(root);
    free(line);
    if (file)
        fclose(file);
    return status;
}

tasklog_trace_result tasklog_trace_page(tasklog *tl, const char *after, unsigned limit, char **page) {
    return tasklog_trace_page_version(tl, after, limit, 1, page);
}

char *tasklog_session_states_json(tasklog *tl){
    if(!tl)return xstrdup("{}");mutex_lock(&tl->mtx);
    if(!tl->session_states){
        tl->session_states=cJSON_CreateObject();cJSON *records=journal_parse(tl->path,0,INT64_MIN),*it;
        cJSON_ArrayForEach(it,records){cJSON *id=cJSON_GetObjectItemCaseSensitive(it,"id");
            if(cJSON_IsNumber(id))session_state_set(tl,(int64_t)id->valuedouble,cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(it,"session")),cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(it,"status")));}
        cJSON_Delete(records);
    }
    char *text=cJSON_PrintUnformatted(tl->session_states);mutex_unlock(&tl->mtx);return text;
}

int tasklog_permission_mode(tasklog *tl,int64_t id){
    if(!tl)return 1;mutex_lock(&tl->mtx);cJSON *arr=journal_parse(tl->path,0,id);mutex_unlock(&tl->mtx);
    if(!arr)return 1;
    int mode=0;cJSON *it;cJSON_ArrayForEach(it,arr){cJSON *v=cJSON_GetObjectItemCaseSensitive(it,"permission_mode");
        if(v)mode=cJSON_IsNumber(v)&&v->valuedouble>=0&&v->valuedouble<=2&&(int)v->valuedouble==v->valuedouble?v->valueint:1;}
    cJSON_Delete(arr);return mode;
}
int tasklog_find(tasklog *tl, int64_t id, char **status, char **session, char **input, char **output) {
    cJSON *arr = NULL, *hit = NULL, *it;
    int found = 0;

    if (!tl || id < 0)
        return 0;
    mutex_lock(&tl->mtx);
    arr = journal_parse(tl->path, 0, id);
    mutex_unlock(&tl->mtx);
    if (!arr)
        return 0;
    cJSON_ArrayForEach(it, arr) {
        cJSON *st = cJSON_GetObjectItemCaseSensitive(it, "status");
        /* only terminal tasks are resumable */
        if (st && cJSON_IsString(st) && st->valuestring)
            hit = it;
    }
    if (hit) {
        found = 1;
        if (status) {
            cJSON *st = cJSON_GetObjectItemCaseSensitive(hit, "status");
            *status = (st && cJSON_IsString(st) && st->valuestring) ? xstrdup(st->valuestring) : NULL;
        }
        if (session) {
            cJSON *se = cJSON_GetObjectItemCaseSensitive(hit, "session");
            *session = (se && cJSON_IsString(se) && se->valuestring && *se->valuestring) ? xstrdup(se->valuestring)
                                                                                         : NULL;
        }
        if (input) {
            cJSON *in = cJSON_GetObjectItemCaseSensitive(hit, "input");
            *input = (in && cJSON_IsString(in) && in->valuestring) ? xstrdup(in->valuestring) : NULL;
        }
        if (output) {
            cJSON *ou = cJSON_GetObjectItemCaseSensitive(hit, "output");
            *output = (ou && cJSON_IsString(ou) && ou->valuestring) ? xstrdup(ou->valuestring) : NULL;
        }
    }
    cJSON_Delete(arr);
    return found;
}

typedef struct recovery_record { int64_t id; size_t order; cJSON *json; } recovery_record;
static int compare_recovery(const void *a,const void *b) {
    const recovery_record *x=a,*y=b;
    if(x->id!=y->id) return (x->id>y->id)-(x->id<y->id);
    return (x->order>y->order)-(x->order<y->order);
}
int tasklog_recover(tasklog *tl,int64_t *next_id) {
    if(next_id) *next_id=0;
    if(!tl) return -1;
    mutex_lock(&tl->mtx); cJSON *arr=journal_parse(tl->path,0,INT64_MIN); mutex_unlock(&tl->mtx);
    if(!arr) return fs_file_size(tl->path)>0 ? -1 : 0; /* never reuse IDs after a read/allocation failure */
    size_t count=(size_t)cJSON_GetArraySize(arr),n=0,order=0;
    if(!count && fs_file_size(tl->path)>0){cJSON_Delete(arr);return -1;} /* corrupt journal is not an empty history */
    recovery_record *records=calloc(count ? count:1,sizeof(*records));
    if(!records) { cJSON_Delete(arr); return -1; }
    cJSON *it;
    cJSON_ArrayForEach(it,arr) {
        cJSON *id=cJSON_GetObjectItemCaseSensitive(it,"id");
        if(cJSON_IsNumber(id) && id->valuedouble>=0 && id->valuedouble<9007199254740991.0 &&
           (double)(int64_t)id->valuedouble==id->valuedouble) {
            records[n++]=(recovery_record){(int64_t)id->valuedouble,order,it};
            if(next_id && *next_id<records[n-1].id+1) *next_id=records[n-1].id+1;
        }
        order++;
    }
    qsort(records,n,sizeof(*records),compare_recovery);
    int interrupted=0;
    for(size_t i=0;i<n;i++) {
        if(i+1<n && records[i].id==records[i+1].id) continue; /* newest transition only */
        cJSON *o=records[i].json;
        const char *status=cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(o,"status"));
        if(status && (!strcmp(status,"RUNNING") || !strcmp(status,"QUEUED"))) {
            cJSON *access=cJSON_GetObjectItemCaseSensitive(o,"permission_mode");
            char *checkpoint=checkpoint_read(tl,records[i].id);
            tasklog_record_access(tl,records[i].id,"INTERRUPTED",
                cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(o,"session")),
                cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(o,"input")),
                "Runtime restarted before task completion; inspect checkpoint and explicitly resume. Saved usage is last-known only; an in-flight request may have unreported cost.",checkpoint,NULL,
                !access?0:(cJSON_IsNumber(access)&&access->valuedouble>=0&&access->valuedouble<=2&&access->valuedouble==access->valueint?access->valueint:1));
            free(checkpoint);
            interrupted++;
        }
    }
    free(records); cJSON_Delete(arr); return interrupted;
}
