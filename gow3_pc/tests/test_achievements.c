/* Exercise the runtime's worker without a real launcher or a player's saves. */
#undef NDEBUG
#include "../src/runtime_achievements.c"
#include <assert.h>

static int initialised, casual, frames, stopped, old_count, new_count;
static char old_name[32], new_name[32];
void rl_ach_set_info(const char *id, const char *version) { (void)version; assert(!strcmp(id,"tlou-remastered-pc")); }
int rl_ach_init(const char *console, rl_ach_read_fn read, void *ud) { (void)console; (void)read; (void)ud; initialised++; return 0; }
void rl_ach_casual(const char *reason) { assert(!strcmp(reason,"unverified_ps4_trophies")); casual++; }
void rl_ach_event_earlier(const char *name) { ++old_count; snprintf(old_name,sizeof old_name,"%s",name); }
void rl_ach_event(const char *name) { ++new_count; snprintf(new_name,sizeof new_name,"%s",name); }
void rl_ach_frame(void) { ++frames; }
void rl_ach_shutdown(void) { ++stopped; }

int main(void) {
#ifdef _WIN32
    _putenv_s("RL_ACH_TEST", "1");
#else
    setenv("RL_ACH_TEST", "1", 1);
#endif
    runtime_achievements_start();
    runtime_achievements_trophy(0,7,1);
    runtime_achievements_trophy(2,5,0);
    runtime_achievements_trophy(-1,5,0);
    runtime_achievements_trophy(0,128,0);
    stop_worker();
    started=0; /* atexit has no second worker to join */
    assert(initialised==1 && casual==1 && frames>0 && stopped==1);
    assert(old_count==1 && !strcmp(old_name,"ps4_trophy_00_007"));
    assert(new_count==1 && !strcmp(new_name,"ps4_trophy_02_005"));
    puts("achievement worker: ok");
    return 0;
}
