/* Recomp Achievements integration. SDK calls all run on this one worker: trophy
 * services can be called from guest threads while the SDK pumps its channel. */
#include "runtime_achievements.h"
#include "rl_achievements.h"
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define LISTS 4
#define IDS 128
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake = PTHREAD_COND_INITIALIZER;
static pthread_once_t once = PTHREAD_ONCE_INIT;
static pthread_t worker;
static int started, stopping;
static unsigned char earlier_pending[LISTS][IDS], live_pending[LISTS][IDS];

static void *run(void *unused) {
    (void)unused;
    rl_ach_set_info("tlou-remastered-pc", "");
    rl_ach_init("", NULL, NULL);
    /* A draft until save-load and cheat detection are reviewed with the service. */
    rl_ach_casual("unverified_ps4_trophies");
    for (;;) {
        unsigned char earlier[LISTS][IDS], live[LISTS][IDS];
        pthread_mutex_lock(&lock);
        memcpy(earlier, earlier_pending, sizeof earlier);
        memcpy(live, live_pending, sizeof live);
        memset(earlier_pending, 0, sizeof earlier_pending);
        memset(live_pending, 0, sizeof live_pending);
        int stop = stopping;
        pthread_mutex_unlock(&lock);
        for (int l=0; l<LISTS; ++l) for (int id=0; id<IDS; ++id) {
            if (!earlier[l][id] && !live[l][id]) continue;
            char event[32];
            snprintf(event, sizeof event, "ps4_trophy_%02d_%03d", l, id);
            if (earlier[l][id]) rl_ach_event_earlier(event);
            if (live[l][id]) rl_ach_event(event);
        }
        rl_ach_frame();
        if (stop) break;
        struct timespec until;
        timespec_get(&until, TIME_UTC);
        until.tv_nsec += 100000000;
        if (until.tv_nsec >= 1000000000) { ++until.tv_sec; until.tv_nsec -= 1000000000; }
        pthread_mutex_lock(&lock);
        if (!stopping) pthread_cond_timedwait(&wake, &lock, &until);
        pthread_mutex_unlock(&lock);
    }
    rl_ach_shutdown();
    return NULL;
}

static void stop_worker(void) {
    if (!started) return;
    pthread_mutex_lock(&lock);
    stopping = 1;
    pthread_cond_signal(&wake);
    pthread_mutex_unlock(&lock);
    pthread_join(worker, NULL);
}

static void start_worker(void) {
    const char *session = getenv("RL_SESSION"), *test = getenv("RL_ACH_TEST");
    if ((!session || !*session) && (!test || !*test)) return;
    if (!pthread_create(&worker, NULL, run, NULL)) {
        started = 1;
        atexit(stop_worker);
    }
}

void runtime_achievements_start(void) {
    pthread_once(&once, start_worker);
}

void runtime_achievements_trophy(int list, int id, int earlier) {
    if (list<0 || list>=LISTS || id<0 || id>=IDS) return;
    runtime_achievements_start();
    if (!started) return;
    pthread_mutex_lock(&lock);
    (earlier ? earlier_pending : live_pending)[list][id] = 1;
    pthread_cond_signal(&wake);
    pthread_mutex_unlock(&lock);
}
