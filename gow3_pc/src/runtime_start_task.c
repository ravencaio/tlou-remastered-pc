/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Start at any task (see runtime_start_task.h). */
#include "runtime_start_task.h"
#include "runtime_render_settings.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <SDL3/SDL.h>

enum {
    MAX_TASKS = 2048,
    RECORD_BYTES = 0x110, /* from the name pointer to the next record's tag */
    TEXT_AT = 0x10,       /* the sub-chapter text id */
    FLAGS_AT = 0x88,      /* bit 4: a sub-chapter of Story > Chapters starts here */
    NAME_BYTES = 128,
};
static const uint32_t RECORD_TAG = 0x1f8c6762u;
static const uint8_t CHAPTER_START = 0x10;
/* "Prologue", the first sub-chapter's text id: only the main game's graph has it. */
static const uint32_t PROLOGUE_TEXT = 0xe2db0a5du;

static uint32_t sid32(const char *s) {
    uint32_t crc = 0;
    for (; *s; ++s) {
        crc ^= (uint32_t)(unsigned char)*s << 24;
        for (int i = 0; i < 8; ++i) crc = crc & 0x80000000u ? crc << 1 ^ 0x04c11db7u : crc << 1;
    }
    return crc;
}

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned char *tasks[MAX_TASKS];
static uint8_t flags[MAX_TASKS]; /* each task's flags byte as the game has it */
static unsigned task_count;
static char target[NAME_BYTES];
static int target_read;

static const char *setting(void) {
    const char *value = getenv("GOW3_START_TASK");
    return value && value[0] ? value : NULL;
}

int runtime_start_task_wanted(void) { return setting() != NULL; }

static const char *record_name(const unsigned char *record) {
    uint64_t name;
    memcpy(&name, record, 8);
    return (const char *)(uintptr_t)name;
}

/* With the lock held: the flags back to the game's; with a target, only the target has the
 * sub-chapter bit, so Story > Chapters lists one chapter, the target's level area, with one
 * sub-chapter, the target. */
static void apply(void) {
    if (!task_count) return;
    for (unsigned i = 0; i < task_count; ++i) tasks[i][FLAGS_AT] = flags[i];
    if (!target[0]) {
        puts("Start task: the chapters start where the game starts them");
        fflush(stdout);
        return;
    }
    const uint32_t wanted = sid32(target);
    unsigned found = task_count;
    for (unsigned i = 0; i < task_count && found == task_count; ++i) {
        uint32_t id;
        memcpy(&id, tasks[i] + 8, 4);
        if (id == wanted && !strcmp(record_name(tasks[i]), target)) found = i;
    }
    if (found == task_count) {
        printf("Start task: no task \"%s\" in the task graph (the chapters are left as they are)\n", target);
        fflush(stdout);
        return;
    }
    for (unsigned i = 0; i < task_count; ++i) tasks[i][FLAGS_AT] = (uint8_t)(flags[i] & ~CHAPTER_START);
    tasks[found][FLAGS_AT] = (uint8_t)(flags[found] | CHAPTER_START);
    printf("Start task: Story > Chapters lists one sub-chapter, %s\n", target);
    fflush(stdout);
}

static void read_target(const char *path) {
    char name[NAME_BYTES] = "";
    FILE *f = fopen(path, "r");
    if (f) {
        if (fscanf(f, "%127s", name) != 1) name[0] = 0;
        fclose(f);
    }
    pthread_mutex_lock(&lock);
    const int changed = !target_read || strcmp(name, target) != 0;
    if (changed) {
        memcpy(target, name, sizeof(target));
        target_read = 1;
        apply();
    }
    pthread_mutex_unlock(&lock);
}

static void *watch(void *arg) {
    const char *path = arg;
    long long seen_time = -1, seen_size = -1;
    for (;; SDL_Delay(200)) {
        struct stat st;
        const long long when = stat(path, &st) == 0 ? (long long)st.st_mtime : 0;
        const long long size = when ? (long long)st.st_size : -1;
        if (when == seen_time && size == seen_size) continue;
        seen_time = when;
        seen_size = size;
        read_target(path);
    }
    return NULL;
}

static void start_watching(void) {
    static int started;
    const char *value = setting();
    if (started || !value) return;
    started = 1;
    if (value[0] != '@') {
        snprintf(target, sizeof(target), "%s", value);
        target_read = 1;
        return;
    }
    pthread_t thread;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&thread, &attr, watch, (void *)(value + 1)) != 0)
        printf("Start task: the watcher of %s could not start\n", value + 1);
    pthread_attr_destroy(&attr);
}

static int printable_name(const unsigned char *s, const unsigned char *end) {
    unsigned n = 0;
    for (; s + n < end && s[n]; ++n)
        if (s[n] < 0x20 || s[n] > 0x7e || n >= NAME_BYTES - 1) return 0;
    return n > 0 && s + n < end;
}

void runtime_start_task_module(const unsigned char *table) {
    /* Read for GOW3_START_TASK and for GOW3_GOTO_TASK (which needs the task nodes only). */
    if (!table || (!setting() && !getenv("GOW3_GOTO_TASK"))) return;
    uint32_t magic, count;
    uint64_t size, entries;
    memcpy(&magic, table - 16, 4);
    if (magic != 0x44433030u) return;
    memcpy(&size, table - 8, 8);
    memcpy(&count, table + 4, 4);
    memcpy(&entries, table + 8, 8);
    if (!entries || count > 0x10000 || size < 16 || size > (64u << 20)) return;
    static uint32_t graph_type;
    if (!graph_type) graph_type = sid32("game-task-graph");
    int graph = 0;
    for (uint32_t i = 0; i < count && !graph; ++i) {
        uint32_t type;
        memcpy(&type, (const unsigned char *)(uintptr_t)entries + 16 * (uint64_t)i + 4, 4);
        graph = type == graph_type;
    }
    if (!graph) return;
    start_watching();
    unsigned char *start = (unsigned char *)(uintptr_t)(table - 16), *end = start + size;
    /* The main game's graph has the Prologue (Left Behind's has its own, left alone). Static: the
     * game's loading thread has a small stack. */
    static unsigned char *found[MAX_TASKS];
    static uint8_t found_flags[MAX_TASKS];
    unsigned found_count = 0, prologue = 0;
    pthread_mutex_lock(&lock);
    for (unsigned char *at = start + 16; at + RECORD_BYTES <= end && found_count < MAX_TASKS; at += 8) {
        uint32_t tag, id, text;
        uint64_t name;
        memcpy(&tag, at - 4, 4);
        if (tag != RECORD_TAG) continue;
        memcpy(&name, at, 8);
        const unsigned char *s = (const unsigned char *)(uintptr_t)name;
        if (s < start || s >= end || !printable_name(s, end)) continue;
        memcpy(&id, at + 8, 4);
        if (id != sid32((const char *)s)) continue;
        memcpy(&text, at + TEXT_AT, 4);
        prologue += text == PROLOGUE_TEXT;
        found_flags[found_count] = at[FLAGS_AT];
        found[found_count++] = at;
    }
    if (!prologue) {
        pthread_mutex_unlock(&lock);
        return;
    }
    memcpy(tasks, found, found_count * sizeof(*found));
    memcpy(flags, found_flags, found_count);
    task_count = found_count;
    printf("Start task: %u tasks in the task graph\n", task_count);
    fflush(stdout);
    if (target_read) apply();
    pthread_mutex_unlock(&lock);
}

void ABI runtime_dc_module_loaded(const unsigned char *table) {
    runtime_start_task_module(table);
    runtime_render_settings_module(table);
}

/* ---- GOW3_GOTO_TASK (runtime_start_task.h) ---- */
/* The task records read above are the game's task nodes (Unk_TaskNode in TLOUDecomp): +0x08 the
 * node's id (sid32 of its name), +0x18/+0x20 its level's name and id, +0xe8 its definition (set
 * when the graph is created; +0x08 the definition's id). The debug command switch-to-task looks a
 * node up by another id (+0x2c, not the name's hash), so the walk queues the play command itself,
 * with the function the scripts' task-subnode-play uses. */
enum {
    TASK_GRAPH_MGR = 0x164a780, /* Unk_TaskGraphMgr g_164a780 */
    QUEUE_PLAY = 0x8349d0,      /* (manager, node, &frames, mode, flag): queue a play command */
    TASK_UPDATE = 0x834ab0,     /* runs the queued commands, updates the graphs */
    NODE_DEF_AT = 0xe8,
    PLAY_MODE = 2,              /* as switch-to-task: mode 2, no delay, flag 1 */
};
typedef ABI void (*QueuePlayFn)(void *manager, void *node, const int32_t *frames, int mode, int flag);
typedef ABI int (*TaskUpdateFn)(void *manager);

static unsigned char *goto_image;
static pthread_mutex_t goto_lock = PTHREAD_MUTEX_INITIALIZER;
static char goto_name[NAME_BYTES];
static volatile int goto_pending;

static const char *goto_setting(void) {
    const char *value = getenv("GOW3_GOTO_TASK");
    return value && value[0] ? value : NULL;
}

int runtime_goto_task_wanted(void) { return goto_setting() != NULL; }

static void goto_request(const char *name) {
    pthread_mutex_lock(&goto_lock);
    snprintf(goto_name, sizeof(goto_name), "%s", name);
    goto_pending = 1;
    pthread_mutex_unlock(&goto_lock);
}

static void *goto_watch(void *arg) {
    const char *path = arg;
    char seen[256] = "";
    int first = 1;
    for (;; SDL_Delay(200)) {
        char content[256] = "";
        FILE *f = fopen(path, "r");
        if (f) {
            const size_t n = fread(content, 1, sizeof(content) - 1, f);
            content[n] = 0;
            fclose(f);
        }
        /* What the file holds when the game starts is not a request: only its changes are. */
        const int changed = strcmp(content, seen) != 0;
        if (!changed || first) {
            memcpy(seen, content, sizeof(seen));
            first = 0;
            continue;
        }
        memcpy(seen, content, sizeof(seen));
        char name[NAME_BYTES] = "";
        if (sscanf(content, "%127s", name) == 1) goto_request(name);
    }
    return NULL;
}

void runtime_goto_task_set_image(unsigned char *image) {
    goto_image = image;
    const char *value = goto_setting();
    if (!image || !value) return;
    if (value[0] != '@') {
        goto_request(value);
        return;
    }
    pthread_t thread;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&thread, &attr, goto_watch, (void *)(value + 1)) != 0)
        printf("Go to task: the watcher of %s could not start\n", value + 1);
    pthread_attr_destroy(&attr);
}

/* The task node named `name`, or NULL (with the lock held). */
static unsigned char *task_node(const char *name) {
    const uint32_t id = sid32(name);
    for (unsigned i = 0; i < task_count; ++i) {
        uint32_t node_id;
        memcpy(&node_id, tasks[i] + 8, 4);
        if (node_id == id && !strcmp(record_name(tasks[i]), name)) return tasks[i];
    }
    return NULL;
}

int ABI runtime_goto_task_update(void) {
    void *manager = goto_image + TASK_GRAPH_MGR;
    if (goto_pending) {
        char name[NAME_BYTES];
        pthread_mutex_lock(&goto_lock);
        memcpy(name, goto_name, sizeof(name));
        goto_pending = 0;
        pthread_mutex_unlock(&goto_lock);
        pthread_mutex_lock(&lock);
        unsigned char *node = task_node(name);
        const unsigned count = task_count;
        pthread_mutex_unlock(&lock);
        uint64_t def = 0;
        if (node) memcpy(&def, node + NODE_DEF_AT, 8);
        if (!node) {
            printf("Go to task: no task \"%s\" among the %u of the task graph\n", name, count);
        } else if (!def) {
            printf("Go to task: %s has no graph yet (its definition is not set)\n", name);
        } else {
            const int32_t frames = 0;
            ((QueuePlayFn)(void *)(goto_image + QUEUE_PLAY))(manager, node, &frames, PLAY_MODE, 1);
            printf("Go to task: %s (play queued)\n", name);
        }
        fflush(stdout);
    }
    return ((TaskUpdateFn)(void *)(goto_image + TASK_UPDATE))(manager);
}
