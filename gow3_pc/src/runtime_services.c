/* System services for an offline, single-user console:
 *   - one local user (id 1) who is logged in but not signed in to PSN;
 *   - network cable unplugged: NetCtl disconnected, sockets unavailable
 *     (GOW3_NP_SIGNED_IN=1 pretends a connection and a PSN sign-in, still with no transfers);
 *   - common dialogs complete immediately (no UI is drawn yet);
 *   - the whole package is installed (PlayGo reports every chunk local).
 * Every entry here is an explicit contract; unknown functions still stop. */
#define _GNU_SOURCE
#include "runtime.h"
#include "gpu/gow3gpu.h"
#include "runtime_menu_saves.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#define USER_ID 1
#define ORBIS_OK 0
#define USER_INVALID_ARGUMENT ((int32_t)0x80960005)
#define USER_NO_EVENT ((int32_t)0x80960007)
#define SYSTEM_NO_EVENT ((int32_t)0x80A10004)
#define SYSTEM_PARAMETER ((int32_t)0x80A10003)
#define NET_CTL_NOT_CONNECTED ((int32_t)0x80412108)
#define NET_CTL_INVALID_ADDR ((int32_t)0x80412107)
#define NP_SIGNED_OUT ((int32_t)0x80550006)
#define NP_INVALID_ARGUMENT ((int32_t)0x80550003)
#define NET_ENETUNREACH ((int32_t)0x80410133)
#define NET_EINVAL ((int32_t)0x80410116)
#define HTTP_NETWORK ((int32_t)0x80431063)
#define DIALOG_NOT_INITIALIZED ((int32_t)0x80B80003)
#define PLAYGO_BAD_HANDLE ((int32_t)0x80B20009)
#define PLAYGO_BAD_POINTER ((int32_t)0x80B2000A)
#define PLAYGO_BAD_SIZE ((int32_t)0x80B2000B)
#define PLAYGO_BAD_CHUNK ((int32_t)0x80B2000C)
#define AUDIO_IN_NOT_OPENED ((int32_t)0x80260109)
#define TROPHY_INVALID ((int32_t)0x80551604)

static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static int next_id=1;
static int new_id(void) { pthread_mutex_lock(&lock); int id=next_id++; pthread_mutex_unlock(&lock); return id; }
static void note(const char *what) { printf("Runtime: %s\n",what); }
/* Local execution has no Remote Play session or streaming transport. */
static ABI int32_t remoteplay_initialize(void) {
    note("Remote Play initialized (local execution, streaming unavailable)");
    return 0;
}
/* The 1.00 executable asks whether a Remote Play session is connected: never here. */
static ABI int32_t remoteplay_connection_status(int32_t user,int32_t *status) {
    (void)user;
    if (status) *status=0; /* SCE_REMOTEPLAY_CONNECTION_STATUS_DISCONNECT */
    return 0;
}

/* ---- UserService ---- */
static int login_event_pending=1;
static ABI int32_t user_initialize(const void *params) { (void)params; note("UserService initialized (user 1 logged in)"); return 0; }
static ABI int32_t user_terminate(void) { return 0; }
static ABI int32_t user_initial(int32_t *id) { if (!id) return USER_INVALID_ARGUMENT; *id=USER_ID; return 0; }
static ABI int32_t user_list(int32_t *ids) {
    if (!ids) return USER_INVALID_ARGUMENT;
    ids[0]=USER_ID; ids[1]=ids[2]=ids[3]=-1; return 0;
}
static ABI int32_t user_name(int32_t id,char *name,uint64_t size) {
    if (id!=USER_ID || !name) return USER_INVALID_ARGUMENT;
    const char *value=getenv("GOW3_USER_NAME") ? getenv("GOW3_USER_NAME") : "Hunter";
    if (strlen(value)+1>size) return (int32_t)0x8096000a; /* BUFFER_TOO_SHORT */
    strcpy(name,value); return 0;
}
static ABI int32_t user_event(int32_t *event) {
    if (!event) return USER_INVALID_ARGUMENT;
    pthread_mutex_lock(&lock);
    int pending=login_event_pending; login_event_pending=0;
    pthread_mutex_unlock(&lock);
    if (!pending) return USER_NO_EVENT;
    event[0]=0; event[1]=USER_ID; /* LOGIN */
    return 0;
}

/* ---- SystemService ---- */
static int language(void) { const char *v=getenv("GOW3_LANGUAGE"); return v ? atoi(v) : 1; }
static ABI int32_t system_param(int32_t id,int32_t *value) {
    if (!value) return SYSTEM_PARAMETER;
    switch (id) {
    case 1: *value=language(); break;           /* language (1 = English US, 8 = Russian) */
    case 2: *value=1; break;                    /* date format DD/MM/YYYY */
    case 3: *value=1; break;                    /* 24-hour clock */
#ifdef _WIN32
    case 4: *value=(int32_t)(compat_utc_offset(time(NULL))/60); break;
#else
    case 4: { time_t now=time(NULL); struct tm t; localtime_r(&now,&t); *value=(int32_t)(t.tm_gmtoff/60); break; }
#endif
    case 5: *value=0; break;                    /* summer time */
    case 7: *value=0; break;                    /* parental level off */
    case 1000: *value=1; break;                 /* enter button = cross */
    default: fprintf(stderr,"STOP: unsupported system parameter %d\n",id); exit(21);
    }
    return 0;
}
static ABI int32_t system_status(unsigned char *status) {
    if (!status) return SYSTEM_PARAMETER;
    memset(status,0,12); /* event_num=0, no overlay, foreground, normal CPU mode */
    return 0;
}
static ABI int32_t system_event(void *event) { (void)event; return SYSTEM_NO_EVENT; }
static ABI int32_t hide_splash(void) { note("SystemService: splash screen hidden"); return 0; }
static ABI int32_t safe_area(float *info) { if (!info) return SYSTEM_PARAMETER; *info=1.0f; return 0; } /* full screen */
static ABI int32_t disable_music_player(void) { return 0; }
static ABI int32_t launch_browser(void) { note("SystemService: web browser request ignored (offline)"); return 0; }
/* LoadExec switches to another executable of the game, with argv the new program's complete argv
 * (argv[0] "eboot.bin"). The PS4 replaces the running process;
 * here the path and arguments go to GOW3_LOADEXEC_FILE (one per line) and the process exits
 * with LOADEXEC_EXIT so the launcher prepares and starts the requested executable. */
#define LOADEXEC_EXIT 30
static ABI int32_t load_exec(const char *path,const char *const *argv) {
    if (!path || !*path) return SYSTEM_PARAMETER;
    printf("Runtime: sceSystemServiceLoadExec(%s",path);
    for (const char *const *a=argv;a && *a;++a) printf(", \"%s\"",*a);
    puts(")");
    const char *handoff=getenv("GOW3_LOADEXEC_FILE");
    FILE *f=handoff ? fopen(handoff,"w") : NULL;
    if (!f) {
        puts("STOP: game asked to switch executable; no launcher handoff (GOW3_LOADEXEC_FILE)");
        fflush(NULL);
        _exit(LOADEXEC_EXIT+1);
    }
    fprintf(f,"%s\n",path);
    for (const char *const *a=argv;a && *a;++a) fprintf(f,"%s\n",*a);
    fclose(f);
    puts("Runtime: executable switch handed to the launcher; exiting");
    fflush(NULL);
    _exit(LOADEXEC_EXIT); /* no destructors: GPU, audio and guest threads are still running */
}

/* ---- NetCtl / Net / Http / Ssl: no network ---- */
/* POSIX sockets (through libScePosix): the cable is unplugged. */
#define GUEST_EBADF 9
#define GUEST_ENETDOWN 50
static ABI int32_t posix_socket_none(void) { *runtime_errno()=GUEST_ENETDOWN; return -1; }
static ABI int32_t posix_socket_badf(void) { *runtime_errno()=GUEST_EBADF; return -1; }
static ABI int32_t posix_fcntl(int32_t fd,int32_t cmd,int64_t arg) {
    (void)fd; (void)cmd; (void)arg;
    return 0; /* F_GETFD/F_GETFL: no flags; set commands accepted */
}
static ABI int32_t pthread_thread_id(void) {
#ifdef _WIN32
    return (int32_t)GetCurrentThreadId();
#else
    return (int32_t)pthread_self();
#endif
}
static int32_t net_errno;
static ABI int32_t net_init(void) { return 0; }
static ABI int32_t net_term(void) { return 0; }
static ABI int32_t *net_errno_loc(void) { return &net_errno; }
static ABI int32_t net_pool_create(const char *name,int size,int flags) { (void)name; (void)size; (void)flags; return new_id(); }
static ABI int32_t net_pool_destroy(int id) { (void)id; return 0; }
static ABI int32_t net_unreachable(void) { net_errno=51; return NET_ENETUNREACH; }
static ABI int32_t net_epoll_create(const char *name,int flags) { (void)name; (void)flags; return new_id(); }
static ABI int32_t net_epoll_destroy(int id) { (void)id; return 0; }
static ABI int32_t net_resolver_create(const char *name,int pool,int flags) { (void)name; (void)pool; (void)flags; return new_id(); }
static ABI int32_t net_resolver_destroy(int id) { (void)id; return 0; }
static ABI uint16_t net_htons(uint16_t v) { return htons(v); }
static ABI uint16_t net_ntohs(uint16_t v) { return ntohs(v); }
static ABI uint32_t net_htonl(uint32_t v) { return htonl(v); }
static ABI uint32_t net_ntohl(uint32_t v) { return ntohl(v); }
static ABI int32_t net_pton(int af,const char *src,void *dst) {
    if (af!=2) { net_errno=47; return NET_EINVAL; }
    return inet_pton(AF_INET,src,dst);
}
static ABI const char *net_ntop(int af,const void *src,char *dst,uint32_t size) {
    if (af!=2) { net_errno=47; return NULL; }
    return inet_ntop(AF_INET,src,dst,size);
}
/* GOW3_NP_SIGNED_IN=1 (multiplayer research, off by default): the user is signed in to a PSN
 * that exists nowhere. NetCtl reports a connected cable with the address GOW3_NET_IP (default
 * 10.0.0.2) and NP reports a signed-in account named GOW3_NP_ONLINE_ID (default the user name),
 * so the game's online menus run as far as they can. No socket or HTTP transfer is made: they
 * still fail as unplugged, so nothing reaches Sony's or Naughty Dog's servers. */
static int np_signed_in_mode=-1; /* -1: read GOW3_NP_SIGNED_IN on first use */
static int np_signed_in(void) {
    if (np_signed_in_mode<0) { const char *e=getenv("GOW3_NP_SIGNED_IN"); np_signed_in_mode=e && e[0]=='1'; }
    return np_signed_in_mode;
}
static const char *net_ip(void) { const char *e=getenv("GOW3_NET_IP"); return e && *e ? e : "10.0.0.2"; }
typedef void (ABI *NetCtlCallback)(int32_t,void *);
static NetCtlCallback netctl_cb;
static void *netctl_cb_arg;
static int netctl_cb_pending;
static ABI int32_t netctl_state(int32_t *state) {
    if (!state) return NET_CTL_INVALID_ADDR;
    *state=np_signed_in() ? 3 : 0; /* IPOBTAINED / DISCONNECTED */
    return 0;
}
/* SceNetCtlInfo is a union: each code writes its own member. */
static ABI int32_t netctl_info(int code,void *info) {
    if (!np_signed_in()) return NET_CTL_NOT_CONNECTED;
    if (!info) return NET_CTL_INVALID_ADDR;
    uint32_t value=0;
    char text[16]={0};
    switch (code) {
    case 2: { static const unsigned char mac[6]={0x02,0x00,0x00,0x00,0x00,0x02}; memcpy(info,mac,6); return 0; }
    case 3: value=1500; break;                                     /* MTU */
    case 4: value=1; break;                                        /* link up */
    case 14: snprintf(text,sizeof(text),"%s",net_ip()); memcpy(info,text,16); return 0;
    case 15: snprintf(text,sizeof(text),"255.255.255.0"); memcpy(info,text,16); return 0;
    case 16: case 17: case 18: snprintf(text,sizeof(text),"10.0.0.1"); memcpy(info,text,16); return 0;
    default: memset(info,0,16); return 0;                          /* wired, DHCP, no proxy, ... */
    }
    memcpy(info,&value,4);
    return 0;
}
static ABI int32_t netctl_register(NetCtlCallback cb,void *arg,int32_t *cid) {
    if (!cid) return NET_CTL_INVALID_ADDR;
    *cid=new_id();
    netctl_cb=cb; netctl_cb_arg=arg; netctl_cb_pending=np_signed_in();
    return 0;
}
static ABI int32_t netctl_check(void) {
    if (netctl_cb_pending && netctl_cb) { netctl_cb_pending=0; netctl_cb(3,netctl_cb_arg); } /* IPOBTAINED */
    return 0;
}
static ABI int32_t netctl_unregister(int cid) { (void)cid; netctl_cb=NULL; return 0; }
static ABI int32_t netctl_nat(uint32_t *info) {
    if (!info) return NET_CTL_INVALID_ADDR;
    /* SceNetCtlNatInfo: size, stunStatus (0 unchecked, 1 failed, 2 ok), natType (1-3), mapped address */
    if (np_signed_in()) { info[1]=2; info[2]=2; inet_pton(AF_INET,net_ip(),&info[3]); return 0; } /* STUN ok, NAT type 2 */
    info[1]=0; info[2]=3; info[3]=0; /* stun failed, NAT type 3, no mapped address */
    return 0;
}
static ABI int32_t lib_init_id(void) { return new_id(); }
static ABI int32_t ok_void(void) { return 0; }
/* HTTP requests (templates, connections, requests, epoll, responses) are in runtime_http.c:
 * every transfer fails as unplugged unless GOW3_HTTP_FILES serves it from a file. */
/* sceHttpUriParse(SceHttpUriElement *out, const char *uri, void *pool, size_t *require, size_t
 * prepare): splits a URI, no network involved. Without a pool it only reports the pool size it
 * needs; with one, the parts are copied there. SceHttpUriElement: int32 opaque, then char *scheme
 * @8, username @16, password @24, hostname @32, path @40, query @48, fragment @56, uint16 port @64.
 * Missing parts are empty strings. */
#define HTTP_INVALID_VALUE ((int32_t)0x80431077)
#define HTTP_OUT_OF_MEMORY ((int32_t)0x80431022)
static ABI int32_t http_uri_parse(unsigned char *out,const char *uri,char *pool,uint64_t *require,uint64_t prepare) {
    if (!uri) return HTTP_INVALID_VALUE;
    const char *part[7][2]={{0}}; /* scheme, user, password, host, path, query, fragment: begin/end */
    const char *p=uri, *end=uri+strlen(uri);
    const char *colon=strstr(p,"://");
    int opaque=0;
    if (colon) { part[0][0]=p; part[0][1]=colon; p=colon+3; }
    else { const char *c=strchr(p,':'); if (c && c<end) { part[0][0]=p; part[0][1]=c; p=c+1; opaque=1; } }
    uint16_t port=0;
    if (!opaque && colon) {
        const char *authority_end=p+strcspn(p,"/?#");
        const char *at=memchr(p,'@',(size_t)(authority_end-p));
        if (at) {
            const char *c=memchr(p,':',(size_t)(at-p));
            part[1][0]=p; part[1][1]=c ? c : at;
            if (c) { part[2][0]=c+1; part[2][1]=at; }
            p=at+1;
        }
        const char *c=memchr(p,':',(size_t)(authority_end-p));
        part[3][0]=p; part[3][1]=c ? c : authority_end;
        if (c) port=(uint16_t)atoi(c+1);
        p=authority_end;
    }
    const char *q=p+strcspn(p,"?#");
    part[4][0]=p; part[4][1]=q;
    if (*q=='?') { const char *h=q+strcspn(q,"#"); part[5][0]=q; part[5][1]=h; q=h; }
    if (*q=='#') { part[6][0]=q; part[6][1]=end; }
    if (!port && part[0][0]) {
        size_t n=(size_t)(part[0][1]-part[0][0]);
        port=n==5 && !strncmp(part[0][0],"https",5) ? 443 : n==4 && !strncmp(part[0][0],"http",4) ? 80 : 0;
    }
    uint64_t need=0;
    for (int i=0;i<7;++i) need+=(uint64_t)(part[i][1]-part[i][0])+1;
    if (require) *require=need;
    if (!pool) return out || require ? 0 : HTTP_INVALID_VALUE;
    if (prepare<need) return HTTP_OUT_OF_MEMORY;
    if (!out) return HTTP_INVALID_VALUE;
    memset(out,0,80);
    int32_t opaque_flag=opaque; memcpy(out,&opaque_flag,4);
    char *w=pool;
    for (int i=0;i<7;++i) {
        size_t n=(size_t)(part[i][1]-part[i][0]);
        if (n) memcpy(w,part[i][0],n);
        w[n]=0;
        memcpy(out+8+8*i,&w,8);
        w+=n+1;
    }
    memcpy(out+64,&port,2);
    return 0;
}
/* sceHttpUriBuild(char *out, size_t *require, size_t prepare, const SceHttpUriElement *element,
 * uint32_t option): the reverse of UriParse. Option bits: scheme 1, hostname 2, port 4, path 8,
 * username 16, password 32, query 64, fragment 128. A port that is the scheme's default is left
 * out. */
static ABI int32_t http_uri_build(char *out,uint64_t *require,uint64_t prepare,const unsigned char *element,uint32_t option) {
    if (!element) return HTTP_INVALID_VALUE;
    const char *part[7];
    for (int i=0;i<7;++i) { memcpy(&part[i],element+8+8*i,8); if (!part[i]) part[i]=""; }
    uint16_t port; memcpy(&port,element+64,2);
    int32_t opaque; memcpy(&opaque,element,4);
    char text[4096]; size_t n=0;
#define URI_ADD(s) do { size_t l_=strlen(s); if (n+l_>=sizeof(text)) return HTTP_OUT_OF_MEMORY; memcpy(text+n,s,l_); n+=l_; } while (0)
    if ((option&1) && *part[0]) { URI_ADD(part[0]); URI_ADD(opaque ? ":" : "://"); }
    if ((option&16) && *part[1]) {
        URI_ADD(part[1]);
        if ((option&32) && *part[2]) { URI_ADD(":"); URI_ADD(part[2]); }
        URI_ADD("@");
    }
    if (option&2) URI_ADD(part[3]);
    if ((option&4) && port) {
        int default_port=(!strcmp(part[0],"http") && port==80) || (!strcmp(part[0],"https") && port==443);
        if (!default_port) { char p[8]; snprintf(p,sizeof(p),":%u",(unsigned)port); URI_ADD(p); }
    }
    if (option&8) URI_ADD(part[4]);
    if (option&64) URI_ADD(part[5]);
    if (option&128) URI_ADD(part[6]);
#undef URI_ADD
    text[n]=0;
    if (require) *require=n+1;
    if (!out) return require ? 0 : HTTP_INVALID_VALUE;
    if (prepare<n+1) return HTTP_OUT_OF_MEMORY;
    memcpy(out,text,n+1);
    return 0;
}

/* ---- NP (PSN): signed out ---- */
static ABI int32_t np_state(int32_t user,int32_t *state) {
    if (!state) return NP_INVALID_ARGUMENT;
    (void)user; *state=np_signed_in() ? 2 : 1; /* SIGNED_IN / SIGNED_OUT */
    return 0;
}
static ABI int32_t np_signed_out(void) { return NP_SIGNED_OUT; }
/* Signed-in account (GOW3_NP_SIGNED_IN=1). SceNpOnlineId: char data[16], term, dummy[3];
 * SceNpId: SceNpOnlineId, opt[8], reserved[8]. */
static void np_online_id(unsigned char out[20]) {
    const char *name=getenv("GOW3_NP_ONLINE_ID");
    if (!name || !*name) name=getenv("GOW3_USER_NAME");
    if (!name || !*name) name="Hunter";
    memset(out,0,20);
    memcpy(out,name,strnlen(name,16));
}
static uint64_t np_account_id(void) {
    unsigned char id[20]; np_online_id(id);
    uint64_t h=UINT64_C(1469598103934665603);
    for (int i=0;i<16;++i) h=(h^id[i])*UINT64_C(1099511628211);
    return h|1;
}
static ABI int32_t np_get_online_id(int32_t user,unsigned char *id) {
    (void)user;
    if (!np_signed_in()) return NP_SIGNED_OUT;
    if (!id) return NP_INVALID_ARGUMENT;
    np_online_id(id); return 0;
}
static ABI int32_t np_get_np_id(int32_t user,unsigned char *id) {
    (void)user;
    if (!np_signed_in()) return NP_SIGNED_OUT;
    if (!id) return NP_INVALID_ARGUMENT;
    memset(id,0,36); np_online_id(id); return 0;
}
static ABI int32_t np_get_account_id(int32_t user,uint64_t *id) {
    (void)user;
    if (!np_signed_in()) return NP_SIGNED_OUT;
    if (!id) return NP_INVALID_ARGUMENT;
    *id=np_account_id(); return 0;
}
static ABI int32_t np_get_country(int32_t user,char *country) {
    (void)user;
    if (!np_signed_in()) return NP_SIGNED_OUT;
    if (!country) return NP_INVALID_ARGUMENT;
    memset(country,0,4); country[0]='u'; country[1]='s'; return 0;
}
/* Requests answered at once: the account may play online, has PS Plus, no restrictions. */
static ABI int32_t np_availability(int32_t req,const void *id,void *result) {
    (void)req; (void)id; (void)result;
    return np_signed_in() ? 0 : NP_SIGNED_OUT;
}
static ABI int32_t np_parental(int32_t req,const void *id,int8_t *age,unsigned char *info) {
    (void)req; (void)id;
    if (!np_signed_in()) return NP_SIGNED_OUT;
    if (age) *age=30;
    if (info) memset(info,0,3);
    return 0;
}
static ABI int32_t np_check_plus(int32_t req,const void *param,unsigned char *result) {
    (void)req; (void)param;
    if (!np_signed_in()) return NP_SIGNED_OUT;
    if (result) { memset(result,0,8); result[0]=1; } /* authorized */
    return 0;
}
/* sceNpAuthGetAuthorizationCode(req, const param *, SceNpAuthorizationCode *code, int *issuer):
 * param = {size, const SceNpOnlineId *, const SceNpClientId *, const char *scope}. A game hands the
 * code to its own server, which redeems it with PSN; here the code is a placeholder that only a
 * private server of this port would accept. SceNpAuthorizationCode: char code[129], padding[7]. */
static ABI int32_t np_auth_code(int32_t req,const unsigned char *param,char *code,int32_t *issuer) {
    (void)req;
    if (!np_signed_in()) return NP_SIGNED_OUT;
    if (!code) return NP_INVALID_ARGUMENT;
    if (param) {
        const char *scope; const unsigned char *client;
        memcpy(&client,param+16,8); memcpy(&scope,param+24,8);
        printf("Runtime: NP authorization code requested (client id %.24s, scope %.80s)\n",
               client ? (const char *)client : "-",scope ? scope : "-");
    }
    unsigned char id[20]; np_online_id(id);
    memset(code,0,136);
    snprintf(code,129,"PCPORT-%s-%016llx",(const char *)id,(unsigned long long)np_account_id());
    if (issuer) *issuer=256; /* NP (production) */
    return 0;
}
/* sceNpRegisterStateCallback: void cb(userId, state, const SceNpId *, void *arg); called once
 * from sceNpCheckCallback with the signed-in state. */
typedef void (ABI *NpStateCallback)(int32_t,int32_t,const void *,void *);
static NpStateCallback np_state_cb;
static void *np_state_arg;
static int np_state_pending;
static ABI int32_t np_register_state(NpStateCallback cb,void *arg) {
    np_state_cb=cb; np_state_arg=arg; np_state_pending=np_signed_in();
    return new_id();
}
static ABI int32_t np_check_callback(void) {
    if (np_state_pending && np_state_cb) {
        static unsigned char id[36];
        memset(id,0,sizeof(id)); np_online_id(id);
        np_state_pending=0;
        np_state_cb(USER_ID,2,id,np_state_arg);
    }
    return 0;
}
/* TUS has no contexts/requests while the local user is signed out of PSN. */
static ABI int32_t np_tus_no_login(void) { return (int32_t)0x80550705; }
static ABI int32_t np_tus_invalid_id(void) { return (int32_t)0x8055070e; }
static ABI int32_t np_register(void *cb,void *arg) { (void)cb; (void)arg; return new_id(); }
static ABI void np_register_void(void *cb,void *arg) { (void)cb; (void)arg; }
static ABI int32_t np_request(const void *param) { (void)param; return new_id(); }
static ABI int32_t np_request_ctx(int32_t ctx,const void *param) { (void)ctx; (void)param; return new_id(); }
static ABI int32_t np_poll(int32_t request,int32_t *result) { (void)request; if (result) *result=np_signed_in() ? 0 : NP_SIGNED_OUT; return 0; }
static ABI int32_t np_compare(const void *a,const void *b) {
    if (!a || !b) return NP_INVALID_ARGUMENT;
    return memcmp(a,b,16) ? (int32_t)0x80550609 : 0; /* NP_UTIL NOT_MATCH */
}

/* ---- Voice chat: ports exist, carry no audio ---- */
static ABI int32_t voice_port(void *param,uint32_t *port) { (void)param; if (!port) return (int32_t)0x8029000b; *port=(uint32_t)new_id(); return 0; }
static ABI int32_t voice_read(uint32_t port,void *data,uint32_t *size) { (void)port; (void)data; if (size) *size=0; return 0; }
static ABI int32_t voice_write(uint32_t port,const void *data,uint32_t *size) { (void)port; (void)data; (void)size; return 0; }
static ABI int32_t voice_info(uint32_t port,uint32_t *info) {
    (void)port;
    if (!info) return (int32_t)0x8029000b;
    memset(info,0,40); /* type, state=unconnected, no bytes available */
    return 0;
}

/* ---- Common dialogs: nothing is displayed; an opened dialog finishes. ---- */
typedef struct { const char *name; int initialized, status; uint32_t button; } Dialog;
static Dialog dialogs[]={{"CommonDialog",0,0,0},{"MsgDialog",0,0,0},{"SaveDataDialog",0,0,0},
                         {"NpProfileDialog",0,0,0},{"NpCommerceDialog",0,0,0},{"ImeDialog",0,0,0},
                         {"InvitationDialog",0,0,0},{"NpSnsFacebookDialog",0,0,0}};
#define DIALOG_RUNNING 2
#define DIALOG_FINISHED 3
#define DIALOG_NOT_FINISHED ((int32_t)0x80B80005)
#define DIALOG_PARAM_INVALID ((int32_t)0x80B8000A)
#define DIALOG_NOT_RUNNING ((int32_t)0x80B8000B)
#define DIALOG_ARG_NULL ((int32_t)0x80B8000D)
#define DIALOG_NOT_SUPPORTED ((int32_t)0x80B8000F)
static ABI int32_t common_init(void) { return 0; }
static int32_t dialog_init(int i) {
    if (dialogs[i].initialized) return (int32_t)0x80B80004;
    dialogs[i].initialized=1; dialogs[i].status=1; return 0;
}
static int32_t dialog_open(int i) {
    if (!dialogs[i].initialized) return DIALOG_NOT_INITIALIZED;
    printf("Runtime: %s opened; completed immediately (no dialog UI yet)\n",dialogs[i].name);
    dialogs[i].status=DIALOG_FINISHED; dialogs[i].button=1; return 0; /* OK / YES */
}
/* A progress bar shows the game's own work: it runs until the game closes it. */
static int32_t dialog_open_progress(int i) {
    if (!dialogs[i].initialized) return DIALOG_NOT_INITIALIZED;
    printf("Runtime: %s progress bar opened (runs until closed)\n",dialogs[i].name);
    dialogs[i].status=DIALOG_RUNNING; dialogs[i].button=0; return 0;
}
static int32_t dialog_close(int i) {
    if (dialogs[i].status!=DIALOG_RUNNING) return DIALOG_NOT_RUNNING;
    dialogs[i].status=DIALOG_FINISHED; return 0;
}
static int32_t dialog_progress(int i, uint32_t target) {
    if (dialogs[i].status!=DIALOG_RUNNING) return DIALOG_NOT_RUNNING;
    return target ? DIALOG_PARAM_INVALID : 0;
}
/* Result: result (OK), button, reserved; SaveDataDialog's begins with the mode. */
static int32_t dialog_result(int i, unsigned char *out, size_t offset) {
    if (dialogs[i].status!=DIALOG_FINISHED) return DIALOG_NOT_FINISHED;
    if (!out) return DIALOG_ARG_NULL;
    uint32_t values[2]={0,dialogs[i].button};
    memcpy(out+offset,values,8);
    return 0;
}
static int32_t dialog_status(int i) { return dialogs[i].status; }
static int32_t dialog_term(int i) {
    if (!dialogs[i].initialized) return DIALOG_NOT_INITIALIZED;
    dialogs[i].initialized=0; dialogs[i].status=0; return 0;
}
#define DIALOG(tag,i) \
    static ABI int32_t tag##_init(void) { return dialog_init(i); } \
    static ABI int32_t tag##_open(const void *p) { (void)p; return dialog_open(i); } \
    static ABI int32_t tag##_status(void) { return dialog_status(i); } \
    static ABI int32_t tag##_term(void) { return dialog_term(i); }
DIALOG(profile,3) DIALOG(commerce,4)
/* OrbisMsgDialogParam: BaseParam (48 bytes), size, mode (2 = progress bar).
 * OrbisSaveDataDialogParam: BaseParam, int32 size, mode (5 = progress bar). */
static int32_t dialog_open_mode(int i, const unsigned char *param, size_t mode_offset, uint32_t progress_mode) {
    if (!param) return DIALOG_ARG_NULL;
    uint32_t mode; memcpy(&mode,param+mode_offset,4);
    return mode==progress_mode ? dialog_open_progress(i) : dialog_open(i);
}
static ABI int32_t msg_init(void) { return dialog_init(1); }
static ABI int32_t msg_open(const unsigned char *p) { return dialog_open_mode(1,p,56,2); }
static ABI int32_t msg_status(void) { return dialog_status(1); }
static ABI int32_t msg_term(void) { return dialog_term(1); }
static ABI int32_t msg_close(void) { return dialog_close(1); }
static ABI int32_t msg_progress(uint32_t target, uint32_t value) { (void)value; return dialog_progress(1,target); }
static ABI int32_t msg_result(unsigned char *out) { return dialog_result(1,out,0); }
/* SaveDataDialog. OrbisSaveDataDialogParam: BaseParam (48), size, mode @52, dispType @56,
 * animParam @64, items @72, ..., userData @112. SaveDialogItems: userId @0, titleId @8,
 * dirName @16 (32-byte names), dirNameNum @24, newItem @32 (title @0), focusPos @40.
 * A list (mode 1) is shown for the player to choose; every other mode answers for the
 * first listed save. The result names the chosen save ("" = the new item). */
#define SAVE_MODE_LIST 1
#define SAVE_RESULT_CANCELED 1
static struct {
    uint32_t mode, result;
    void *user_data;
    char dirs[32][32];
    int dir_count, has_new, choosing;
    int shown; /* rows in save_labels and save_icons ("" = no picture) */
    const char *title;
} save_dialog;
/* Load Game on the game's menu page (runtime_menu_saves.c): the rows it shows, by name. */
static struct { char dirs[33][32]; int has_new, type; } save_page;
static char save_labels[33][200], save_icons[33][720], save_rows[33][160], save_chapters[33][320];
static void save_label(char *out, size_t size, const char *dir) {
    unsigned char param[RUNTIME_SAVE_PARAM_SIZE];
    if (runtime_savedata_param(USER_ID,dir,param)) { snprintf(out,size,"%s",dir); return; }
    int64_t mtime; memcpy(&mtime,param+1288,8);
    time_t t=(time_t)mtime; struct tm tm;
#ifdef _WIN32
    localtime_s(&tm,&t);
#else
    localtime_r(&t,&tm);
#endif
    char when[32]; strftime(when,sizeof(when),"%Y-%m-%d %H:%M",&tm);
    const char *title=(const char *)param, *subtitle=(const char *)param+128;
    /* Title, subtitle and date on their own lines, beside the save's picture. */
    snprintf(out,size,"%.60s\n%.60s%s%s",title[0] ? title : dir,subtitle,subtitle[0] ? "\n" : "",when);
}
/* One line for the game's own list page: the subtitle ("Save Game 7") and the date. */
static void save_row(char *out, size_t size, const char *dir) {
    unsigned char param[RUNTIME_SAVE_PARAM_SIZE];
    if (runtime_savedata_param(USER_ID,dir,param)) { snprintf(out,size,"%s",dir); return; }
    int64_t mtime; memcpy(&mtime,param+1288,8);
    time_t t=(time_t)mtime; struct tm tm;
#ifdef _WIN32
    localtime_s(&tm,&t);
#else
    localtime_r(&t,&tm);
#endif
    char when[32]; strftime(when,sizeof(when),"%Y-%m-%d %H:%M",&tm);
    const char *title=(const char *)param, *subtitle=(const char *)param+128;
    snprintf(out,size,"%.60s - %s",subtitle[0] ? subtitle : title[0] ? title : dir,when);
}
/* A save's detail, in the game's language: the chapter it was made in ("Sewers"), then the
 * completion and play time ("52% Complete (9h3min)") and the collectibles, one per line. */
static void save_chapter(char *out, size_t size, const char *dir) {
    unsigned char param[RUNTIME_SAVE_PARAM_SIZE];
    out[0]=0;
    if (runtime_savedata_param(USER_ID,dir,param)) return;
    const char *detail=(const char *)param+256;
    size_t n=0; while (n<size-1 && n<1024 && detail[n]) ++n;
    memcpy(out,detail,n); out[n]=0;
}
/* The overlay list (New save first when offered, then the saves); the saves can be deleted from it
 * (Triangle / Y or Delete, twice: 28 Nov 2026, after the Uncharted port's 3f1905f). Nothing to show
 * or no window: the dialog ends cancelled. */
static void save_list_show(int focus) {
    const char *labels[33], *icons[33]; int n=0;
    if (save_dialog.has_new) { snprintf(save_labels[n],sizeof(save_labels[n]),"New save"); labels[n]=save_labels[n]; icons[n]=NULL; ++n; }
    for (int i=0;i<save_dialog.dir_count;++i) {
        save_label(save_labels[n],sizeof(save_labels[n]),save_dialog.dirs[i]); labels[n]=save_labels[n];
        icons[n]=runtime_savedata_icon(USER_ID,save_dialog.dirs[i],save_icons[n],sizeof(save_icons[n])) ? NULL : save_icons[n];
        ++n;
    }
    if (focus>=n) focus=n-1;
    if (focus<0) focus=0;
    const char *title=save_dialog.title;
    const int deletable=save_dialog.dir_count ? save_dialog.has_new : -1;
    if (!n || !gow3gpu_choice_begin(title,labels,icons,n,focus,deletable)) {
        printf("Runtime: SaveDataDialog list (%s): %s\n",title,n ? "no window, cancelled" : "no saves, cancelled");
        save_dialog.choosing=0;
        save_dialog.result=SAVE_RESULT_CANCELED;
        save_dialog.dir_count=0;
        dialogs[2].status=DIALOG_FINISHED; dialogs[2].button=0;
        return;
    }
    printf("Runtime: SaveDataDialog list (%s): %d entries shown\n",title,n);
    save_dialog.choosing=1;
    dialogs[2].status=DIALOG_RUNNING;
}
/* The game's save list page (runtime_menu_saves.c): the save of its row `row` is deleted. */
int runtime_save_page_delete(int row) {
    const int at=row-save_page.has_new;
    if (at<0 || at>=32 || !save_page.dirs[at][0]) return -1;
    return runtime_savedata_trash(USER_ID,save_page.dirs[at]);
}
static ABI int32_t save_init(void) { return dialog_init(2); }
static ABI int32_t save_open(const unsigned char *p) {
    if (!p) return DIALOG_ARG_NULL;
    if (!dialogs[2].initialized) return DIALOG_NOT_INITIALIZED;
    memset(&save_dialog,0,sizeof(save_dialog));
    memcpy(&save_dialog.mode,p+52,4);
    memcpy(&save_dialog.user_data,p+112,8);
    const unsigned char *items; memcpy(&items,p+72,8);
    if (items) {
        const char *dirs; uint32_t count; const void *new_item;
        memcpy(&dirs,items+16,8); memcpy(&count,items+24,4); memcpy(&new_item,items+32,8);
        for (uint32_t i=0;dirs && i<count && save_dialog.dir_count<32;++i)
            if (dirs[i*32]) memcpy(save_dialog.dirs[save_dialog.dir_count++],dirs+i*32,31);
        save_dialog.has_new=new_item!=NULL;
    }
    if (save_dialog.mode!=SAVE_MODE_LIST) return dialog_open_mode(2,p,52,5);
    const char *labels[33], *rows[33], *icons[33], *chapters[33]; int n=0;
    if (save_dialog.has_new) {
        snprintf(save_labels[n],sizeof(save_labels[n]),"New save"); labels[n]=save_labels[n]; rows[n]=save_labels[n]; icons[n]=NULL; save_icons[n][0]=0; chapters[n]=""; ++n;
    }
    for (int i=0;i<save_dialog.dir_count;++i) {
        save_label(save_labels[n],sizeof(save_labels[n]),save_dialog.dirs[i]); labels[n]=save_labels[n];
        save_row(save_rows[n],sizeof(save_rows[n]),save_dialog.dirs[i]); rows[n]=save_rows[n];
        save_chapter(save_chapters[n],sizeof(save_chapters[n]),save_dialog.dirs[i]); chapters[n]=save_chapters[n];
        icons[n]=runtime_savedata_icon(USER_ID,save_dialog.dirs[i],save_icons[n],sizeof(save_icons[n])) ? NULL : save_icons[n];
        if (!icons[n]) save_icons[n][0]=0;
        ++n;
    }
    uint32_t type; memcpy(&type,p+56,4);
    /* The replayed button (Load Game, Save Game, ...): the save chosen on the game's menu page, at
     * once (the same dialog type as the page showed). */
    const int pick=runtime_menu_saves_take_choice();
    if (pick==GOW3_MENU_SAVES_NO_SAVE && (int)type==save_page.type) {
        /* "Continue without saving": answered as Back was in the overlay list. */
        save_dialog.result=SAVE_RESULT_CANCELED;
        dialogs[2].status=DIALOG_FINISHED; dialogs[2].button=0;
        puts("Runtime: SaveDataDialog list: continue without saving (on the game's menu page)");
        return 0;
    }
    if (pick>=0 && (int)type==save_page.type) {
        const int at=pick-save_page.has_new;
        if (at<0 && save_dialog.has_new) {
            /* The new save row: no name, as the overlay list answers it. */
            save_dialog.dirs[0][0]=0;
            save_dialog.dir_count=save_dialog.dir_count ? 1 : 0;
            dialogs[2].status=DIALOG_FINISHED; dialogs[2].button=1;
            puts("Runtime: SaveDataDialog list: chose new save (on the game's menu page)");
            return 0;
        }
        const char *want=at>=0 && at<33 ? save_page.dirs[at] : "";
        int found=-1;
        for (int i=0;want[0] && i<save_dialog.dir_count;++i) if (!strcmp(save_dialog.dirs[i],want)) found=i;
        if (found>=0) {
            memcpy(save_dialog.dirs[0],save_dialog.dirs[found],32);
            save_dialog.dir_count=1;
            dialogs[2].status=DIALOG_FINISHED; dialogs[2].button=1;
            printf("Runtime: SaveDataDialog list: chose %s (on the game's menu page)\n",save_dialog.dirs[0]);
            return 0;
        }
        printf("Runtime: SaveDataDialog list: %s chosen on the game's menu page is not listed\n",want);
    }
    const char *title=type==1 ? "Save game" : type==2 ? "Load game" : "Delete save";
    /* The game's own menu page when it can show it (src/runtime_menu_saves.c), else the overlay. */
    save_dialog.shown=n; save_dialog.title=title;
    if (n && runtime_menu_saves_open((int)type,n,save_dialog.has_new,rows,icons,chapters)) {
        /* The page shows them; this dialog ends as Back would (the game's Load Game script stops
         * quietly), and a choice there dispatches Load Game again. */
        for (int i=0;i<save_dialog.dir_count;++i) memcpy(save_page.dirs[i],save_dialog.dirs[i],32);
        save_page.has_new=save_dialog.has_new;
        save_page.type=(int)type;
        printf("Runtime: SaveDataDialog list (%s): %d entries on the game's menu page\n",title,n);
        save_dialog.result=SAVE_RESULT_CANCELED;
        dialogs[2].status=DIALOG_FINISHED; dialogs[2].button=0;
        return 0;
    }
    (void)labels; (void)icons;
    save_list_show(0);
    return 0;
}
static ABI int32_t save_status(void) {
    if (save_dialog.choosing) {
        int choice=gow3gpu_choice_poll();
        if (choice<=-3) {
            /* The player deleted a save from the list: it leaves the list, which shows again. */
            const int entry=-3-choice, dir=entry-save_dialog.has_new;
            if (dir>=0 && dir<save_dialog.dir_count && !runtime_savedata_trash(USER_ID,save_dialog.dirs[dir])) {
                for (int i=dir;i+1<save_dialog.dir_count;++i) memcpy(save_dialog.dirs[i],save_dialog.dirs[i+1],32);
                --save_dialog.dir_count;
            }
            save_list_show(entry);
            return dialog_status(2);
        }
        if (choice!=-1) {
            save_dialog.choosing=0;
            dialogs[2].status=DIALOG_FINISHED;
            if (choice<0) { save_dialog.result=SAVE_RESULT_CANCELED; dialogs[2].button=0; }
            else {
                int dir=choice-save_dialog.has_new;
                /* The chosen save goes first; the new item has no name. */
                if (dir>=0) memcpy(save_dialog.dirs[0],save_dialog.dirs[dir],32);
                else save_dialog.dirs[0][0]=0;
                save_dialog.dir_count=dir>=0 || save_dialog.dir_count ? 1 : 0;
                dialogs[2].button=1;
            }
            printf("Runtime: SaveDataDialog list: %s%s\n",choice<0 ? "cancelled" : "chose ",
                   choice<0 ? "" : save_dialog.dirs[0][0] ? save_dialog.dirs[0] : "new save");
        }
    }
    return dialog_status(2);
}
static ABI int32_t save_term(void) { return dialog_term(2); }
static ABI int32_t save_close(void) { return dialog_close(2); }
static ABI int32_t save_progress(uint32_t target, uint32_t rate) { (void)rate; return dialog_progress(2,target); }
/* OrbisSaveDataDialogResult: mode, result, buttonId, dirName* @16, param* @24, userData @32. */
static ABI int32_t save_result(unsigned char *out) {
    int32_t r=dialog_result(2,out,4);
    if (r) return r;
    memcpy(out,&save_dialog.mode,4);
    memcpy(out+4,&save_dialog.result,4);
    char *dir; unsigned char *param;
    memcpy(&dir,out+16,8); memcpy(&param,out+24,8);
    const char *name=save_dialog.dir_count && !save_dialog.result ? save_dialog.dirs[0] : "";
    if (dir) { memset(dir,0,32); memcpy(dir,name,strnlen(name,31)); }
    if (param && name[0]) runtime_savedata_param(USER_ID,name,param);
    memcpy(out+32,&save_dialog.user_data,8);
    return 0;
}
static ABI int32_t save_ready(void) { return 1; }
static ABI int32_t profile_result(void *result) { if (result) memset(result,0,4); return 0; }
/* ImeDialog: text typed on the keyboard into the game window (title bar shows it).
 * OrbisImeDialogParam: user, type, languages(8), enter label, method, filter,
 * option, max length, char16 buffer, position, alignment, placeholder, title. */
typedef struct {
    int32_t user; uint32_t type; uint64_t languages; uint32_t enter_label, input_method;
    void *filter; uint32_t option, max_length; uint16_t *buffer;
    float x, y; uint32_t halign, valign; const uint16_t *placeholder, *title; int8_t reserved[16];
} ImeParam;
static struct { int running, finished, end_status; uint16_t *buffer; uint32_t max_length; } ime;
static size_t utf16_to_utf8(const uint16_t *in, size_t limit, char *out, size_t size) {
    size_t n=0;
    for (size_t i=0; in && i<limit && in[i] && n+4<size; ++i) {
        uint32_t c=in[i];
        if (c>=0xD800 && c<0xDC00 && i+1<limit && in[i+1]>=0xDC00 && in[i+1]<0xE000) { c=0x10000+((c-0xD800)<<10)+(in[i+1]-0xDC00); ++i; }
        if (c<0x80) out[n++]=(char)c;
        else if (c<0x800) { out[n++]=(char)(0xC0|c>>6); out[n++]=(char)(0x80|(c&63)); }
        else if (c<0x10000) { out[n++]=(char)(0xE0|c>>12); out[n++]=(char)(0x80|((c>>6)&63)); out[n++]=(char)(0x80|(c&63)); }
        else { out[n++]=(char)(0xF0|c>>18); out[n++]=(char)(0x80|((c>>12)&63)); out[n++]=(char)(0x80|((c>>6)&63)); out[n++]=(char)(0x80|(c&63)); }
    }
    out[n]=0; return n;
}
static void utf8_to_utf16(const char *in, uint16_t *out, uint32_t max) {
    uint32_t n=0;
    for (const unsigned char *p=(const unsigned char *)in; *p && n<max;) {
        uint32_t c; int extra;
        if (*p<0x80) { c=*p; extra=0; } else if ((*p&0xE0)==0xC0) { c=*p&31; extra=1; }
        else if ((*p&0xF0)==0xE0) { c=*p&15; extra=2; } else { c=*p&7; extra=3; }
        ++p;
        for (int k=0;k<extra && (*p&0xC0)==0x80;++k) c=(c<<6)|(*p++&63);
        if (c>=0x10000) { if (n+2>max) break; c-=0x10000; out[n++]=(uint16_t)(0xD800+(c>>10)); out[n++]=(uint16_t)(0xDC00+(c&1023)); }
        else out[n++]=(uint16_t)c;
    }
    out[n<max ? n : max]=0;
}
static void ime_complete(int end_status, const char *text) {
    if (!end_status && ime.buffer && ime.max_length) utf8_to_utf16(text,ime.buffer,ime.max_length);
    ime.end_status=end_status; ime.finished=1; ime.running=0;
    printf("Runtime: ImeDialog %s%s%s\n",end_status ? "cancelled" : "text: ",end_status ? "" : text,"");
}
static ABI int32_t ime_init(const ImeParam *param, const void *extended) {
    (void)extended;
    if (!param || !param->buffer || !param->max_length) return (int32_t)0x80BC0004; /* IME INVALID_ADDRESS */
    if (ime.running) return (int32_t)0x80BC0003;                                  /* BUSY */
    memset(&ime,0,sizeof(ime));
    ime.buffer=param->buffer; ime.max_length=param->max_length; ime.running=1;
    char initial[512], prompt[256];
    utf16_to_utf8(param->buffer,param->max_length,initial,sizeof(initial));
    utf16_to_utf8(param->title,128,prompt,sizeof(prompt));
    const char *preset=getenv("GOW3_IME_TEXT");
    if (preset) { ime_complete(0,preset); return 0; }
    /* An empty field starts with the player name (launcher) or "Hunter": a controller alone
     * can accept it (the port has no on-screen keyboard). */
    const char *name=getenv("GOW3_USER_NAME");
    const char *start=initial[0] ? initial : name && *name ? name : "Hunter";
    if (!gow3gpu_text_input_begin(start,prompt[0] ? prompt : "Text")) ime_complete(0,start);
    else printf("Runtime: ImeDialog opened: shown on screen; keyboard Enter or Cross accepts, Esc or Circle cancels\n");
    return 0;
}
static ABI int32_t ime_status(void) {
    if (ime.running) {
        char text[512];
        int state=gow3gpu_text_input_poll(text,sizeof(text));
        if (state) ime_complete(state==1 ? 0 : 1,text);
    }
    return ime.running ? 1 : ime.finished ? 2 : 0; /* Running / Finished / None */
}
static ABI int32_t ime_result(uint32_t *result) {
    if (!ime.finished) return (int32_t)0x80BC0101; /* DIALOG NOT_FINISHED */
    if (result) *result=(uint32_t)ime.end_status;
    return 0;
}
static ABI int32_t ime_term(void) { memset(&ime,0,sizeof(ime)); return 0; }

/* ---- Trophies (gow3_trophies.cpp shows them) ----
 * A game keeps its trophy lists in sce_sys/trophy/trophyNN.trp (The Last of Us Remastered: one,
 * trophy00.trp, service label 0); a game's context names its list by its service label (0-3;
 * any other label has no list and its trophies are not kept). Earned trophies are saved in
 * <user>/trophy/trophyNN.txt (an "id time" line each) and reported back to the game; a newly
 * earned one is shown as a popup. */
#define TROPHY_LISTS 4
#include "runtime_achievements.h"
static pthread_mutex_t trophy_lock=PTHREAD_MUTEX_INITIALIZER;
static struct { int32_t ctx; int list; } trophy_contexts[8];
static uint32_t trophy_flags[TROPHY_LISTS][4];
static int trophy_loaded[TROPHY_LISTS];
static void trophy_file(int list,char *out,size_t size) {
    snprintf(out,size,"%s/trophy/trophy%02d.txt",runtime_file_user_dir(),list);
}
static void trophy_load(int list) { /* trophy_lock held */
    if (trophy_loaded[list]) return;
    trophy_loaded[list]=1;
    char path[700]; trophy_file(list,path,sizeof(path));
    FILE *f=fopen(path,"r");
    if (!f) return;
    int id; long long when;
    while (fscanf(f,"%d %lld",&id,&when)==2) if (id>=0 && id<128) trophy_flags[list][id/32]|=1u<<(id%32);
    fclose(f);
}
static int trophy_list_of(int32_t ctx) { /* trophy_lock held; -1: no list */
    if (ctx<=0) return -1;
    for (int i=0;i<8;++i) if (trophy_contexts[i].ctx==ctx) return trophy_contexts[i].list;
    return -1;
}
/* Passes the context's list (pack and earned flags) to the overlay. */
static void trophy_show_list(int32_t ctx) {
    pthread_mutex_lock(&trophy_lock);
    const int list=trophy_list_of(ctx);
    uint32_t flags[4]={0};
    if (list>=0) memcpy(flags,trophy_flags[list],sizeof(flags));
    pthread_mutex_unlock(&trophy_lock);
    if (list>=0) {
        char guest[64], pack[1024];
        snprintf(guest,sizeof(guest),"/app0/sce_sys/trophy/trophy%02d.trp",list);
        if (!runtime_file_translate(guest,pack,sizeof(pack))) gow3gpu_trophy_list(pack,list,flags);
    }
}
static ABI int32_t trophy_context(int32_t *ctx,int32_t user,uint32_t label,uint64_t options) {
    (void)user; (void)options;
    if (!ctx) return TROPHY_INVALID;
    *ctx=new_id();
    const int list=label<TROPHY_LISTS ? (int)label : -1;
    printf("Runtime: trophy context %d: service label %u (list %d)\n",*ctx,label,list);
    pthread_mutex_lock(&trophy_lock);
    for (int i=0;i<8;++i) if (!trophy_contexts[i].ctx) { trophy_contexts[i].ctx=*ctx; trophy_contexts[i].list=list; break; }
    if (list>=0) {
        int first = !trophy_loaded[list];
        trophy_load(list);
        if (first) for (int id=0; id<128; ++id)
            if (trophy_flags[list][id/32] & (1u<<(id%32))) runtime_achievements_trophy(list,id,1);
    }
    pthread_mutex_unlock(&trophy_lock);
    trophy_show_list(*ctx); /* also without sceNpTrophyRegisterContext */
    return 0;
}
static ABI int32_t trophy_handle(int32_t *handle) { if (!handle) return TROPHY_INVALID; *handle=new_id(); return 0; }
static ABI int32_t trophy_register(int32_t ctx,int32_t handle,uint64_t options) {
    (void)handle; (void)options;
    trophy_show_list(ctx);
    return 0;
}
static ABI int32_t trophy_unlock(int32_t ctx,int32_t handle,int32_t id,int32_t *platinum) {
    (void)handle;
    if (platinum) *platinum=-1;
    if (id<0 || id>=128) return TROPHY_INVALID;
    pthread_mutex_lock(&trophy_lock);
    const int list=trophy_list_of(ctx);
    int earned_now=0;
    if (list>=0 && !(trophy_flags[list][id/32]>>(id%32) & 1)) {
        trophy_flags[list][id/32]|=1u<<(id%32);
        earned_now=1;
        char path[700]; trophy_file(list,path,sizeof(path));
        char folder[700]; snprintf(folder,sizeof(folder),"%s/trophy",runtime_file_user_dir());
        mkdir(folder,0755);
        FILE *f=fopen(path,"a");
        if (f) { fprintf(f,"%d %lld\n",id,(long long)time(NULL)); fclose(f); }
    }
    pthread_mutex_unlock(&trophy_lock);
    printf("Runtime: trophy %d of list %d %s\n",id,list,earned_now ? "earned" : list>=0 ? "unlocked again" : "ignored (no list)");
    fflush(stdout);
    if (earned_now) {
        runtime_achievements_trophy(list,id,0);
        gow3gpu_trophy_earned(id);
    }
    return 0;
}
static ABI int32_t trophy_game_info(int32_t ctx,int32_t handle,void *details,void *data) {
    (void)ctx; (void)handle;
    if (details) { uint64_t size; memcpy(&size,details,8); memset((char *)details+8,0,size>8 && size<4096 ? size-8 : 0); }
    if (data) { uint64_t size; memcpy(&size,data,8); memset((char *)data+8,0,size>8 && size<4096 ? size-8 : 0); }
    return 0;
}
static ABI int32_t trophy_info(int32_t ctx,int32_t handle,int32_t id,void *details,void *data) {
    (void)id; return trophy_game_info(ctx,handle,details,data);
}
/* The saved trophies of the context's list: a 128-trophy flag set. */
static ABI int32_t trophy_unlock_state(int32_t ctx,int32_t handle,uint32_t *flags,uint32_t *count) {
    if (!flags || !count) return TROPHY_INVALID;
    if (ctx<=0 || handle<=0) return TROPHY_INVALID;
    memset(flags,0,16); *count=0;
    pthread_mutex_lock(&trophy_lock);
    const int list=trophy_list_of(ctx);
    if (list>=0) memcpy(flags,trophy_flags[list],16);
    pthread_mutex_unlock(&trophy_lock);
    for (int i=0;i<4;++i) for (uint32_t bits=flags[i];bits;bits&=bits-1) ++*count;
    return 0;
}
static ABI int32_t trophy_release(int32_t id) { return id>0 ? 0 : TROPHY_INVALID; }

/* ---- PlayGo: fully installed package ---- */
static int playgo_handle, playgo_chunks=-1;
static uint64_t playgo_language_mask;
/* Chunks whose data is not there. The Americas package lists a chunk for each of the 11 dubs
 * (<language>-sp / <language>-mp, the file build/ps4/main/sound1/streams/speech/<label>.psarc)
 * but ships four of them; the other regions' files can be added. Before it uses a dub the game
 * asks PlayGo whether that chunk is local and takes English when not (languagemanager.cpp,
 * FindPlayGoAvailableLanguage, 1.11 at 0xbe9b20), so a dub without its file is reported as
 * not downloaded. GOW3_PLAYGO_ALL_LOCAL=1: every chunk local, as before. */
#define PLAYGO_MAX_CHUNKS 1000
static unsigned char playgo_absent[PLAYGO_MAX_CHUNKS];
static int speech_chunk(const char *label) {
    size_t n=strlen(label);
    return n>3 && n<64 && (!strcmp(label+n-3,"-sp") || !strcmp(label+n-3,"-mp")) && !strchr(label,'/');
}
/* playgo-chunk.dat: chunk count (u16) at 10; {offset, size} of the chunk attributes at 0xc0 and of
 * their labels at 0xd0; a 32-byte attribute has the label's offset (u32) at +28. */
static void playgo_find_absent(const unsigned char *dat,size_t size) {
    if (getenv("GOW3_PLAYGO_ALL_LOCAL") && !strcmp(getenv("GOW3_PLAYGO_ALL_LOCAL"),"1")) return;
    if (size<0xd8) return;
    uint32_t attrs,labels,labels_size;
    memcpy(&attrs,dat+0xc0,4); memcpy(&labels,dat+0xd0,4); memcpy(&labels_size,dat+0xd4,4);
    if (labels>size || labels_size>size-labels) return;
    char present[512]="", absent[512]="";
    for (int i=0;i<playgo_chunks;++i) {
        uint32_t at=attrs+32u*(uint32_t)i, label_offset;
        if (at>size || size-at<32) break;
        memcpy(&label_offset,dat+at+28,4);
        if (label_offset>=labels_size) continue;
        const char *label=(const char *)dat+labels+label_offset;
        if (!memchr(label,0,labels_size-label_offset) || !speech_chunk(label)) continue;
        char path[128]; uint64_t stat[16];
        snprintf(path,sizeof(path),"/app0/build/ps4/main/sound1/streams/speech/%s.psarc",label);
        int missing=runtime_file_stat(path,stat)<0;
        playgo_absent[i]=(unsigned char)missing;
        char *list=missing ? absent : present;
        size_t used=strlen(list);
        snprintf(list+used,512-used,"%s%s",used ? " " : "",label);
    }
    printf("Runtime: PlayGo dubs on disk: %s\n",present[0] ? present : "none");
    if (absent[0]) printf("Runtime: PlayGo dubs not on disk (reported not downloaded): %s\n",absent);
}
static ABI int32_t playgo_init(const void *params) {
    (void)params;
    /* 21 Nov 2026: a dump without playgo-chunk.dat had 1 chunk here; the game called it a stub
     * package and its first save load stopped at an assertion (PrefetchChunkSet: the
     * "languages" set names chunk ids up to 63, each PLAYGO_BAD_CHUNK). Without the file: the
     * 64 chunks of TLOU's package, all local (missing dubs are then not detected here; the
     * launcher hides them from the menu). GOW3_PLAYGO_CHUNK_DAT=0 ignores the file (test). */
    const char *use_dat=getenv("GOW3_PLAYGO_CHUNK_DAT");
    int fd=use_dat && use_dat[0]=='0' ? -1 : (int)runtime_file_open("/app0/sce_sys/playgo-chunk.dat",0,0);
    static unsigned char dat[65536];
    int64_t size=0;
    playgo_chunks=64;
    memset(playgo_absent,0,sizeof(playgo_absent));
    int lang=language();
    __atomic_store_n(&playgo_language_mask,lang>=0 && lang<48 ? UINT64_C(1)<<(63-lang) : 0,__ATOMIC_RELAXED);
    if (fd>=0) {
        size=runtime_file_read(fd,dat,sizeof(dat));
        if (size>=12) playgo_chunks=dat[10]|dat[11]<<8;
        if (playgo_chunks>PLAYGO_MAX_CHUNKS) playgo_chunks=PLAYGO_MAX_CHUNKS;
        runtime_file_close(fd);
    }
    printf("Runtime: PlayGo initialized; %d chunks installed locally\n",playgo_chunks);
    if (size>0) playgo_find_absent(dat,(size_t)size);
    return 0;
}
static ABI int32_t playgo_open(int32_t *handle,const void *param) {
    (void)param;
    if (!handle) return PLAYGO_BAD_POINTER;
    playgo_handle=1; *handle=1; return 0;
}
static ABI int32_t playgo_chunk_ids(int32_t handle,uint16_t *ids,uint32_t count,uint32_t *out) {
    if (handle!=playgo_handle || !handle) return PLAYGO_BAD_HANDLE;
    if (!out) return PLAYGO_BAD_POINTER;
    if (ids && !count) return PLAYGO_BAD_SIZE;
    if (!ids) { *out=(uint32_t)playgo_chunks; return 0; }
    uint32_t n=count<(uint32_t)playgo_chunks ? count : (uint32_t)playgo_chunks;
    for (uint32_t i=0;i<n;++i) ids[i]=(uint16_t)i;
    *out=n; return 0;
}
static ABI int32_t playgo_locus(int32_t handle,const uint16_t *ids,uint32_t count,int8_t *loci) {
    if (handle!=playgo_handle || !handle) return PLAYGO_BAD_HANDLE;
    if (!ids || !loci) return PLAYGO_BAD_POINTER;
    if (!count) return PLAYGO_BAD_SIZE;
    for (uint32_t i=0;i<count;++i) {
        if (ids[i]>=playgo_chunks) return PLAYGO_BAD_CHUNK;
        loci[i]=playgo_absent[ids[i]] ? 0 : 3; /* NotDownloaded / LocalFast */
    }
    return 0;
}
static ABI int32_t playgo_speed(int32_t handle,int32_t speed) { (void)speed; return handle==playgo_handle && handle ? 0 : PLAYGO_BAD_HANDLE; }
static ABI int32_t playgo_get_speed(int32_t handle,int32_t *speed) {
    if (handle!=playgo_handle || !handle) return PLAYGO_BAD_HANDLE;
    if (!speed) return PLAYGO_BAD_POINTER;
    *speed=2; return 0; /* Full: nothing left to install */
}
/* Progress of installed chunks: done (1 of 1, never a zero total to divide by). */
static ABI int32_t playgo_progress(int32_t handle,const uint16_t *ids,uint32_t count,uint64_t *out) {
    if (handle!=playgo_handle || !handle) return PLAYGO_BAD_HANDLE;
    if (!ids || !out) return PLAYGO_BAD_POINTER;
    if (!count) return PLAYGO_BAD_SIZE;
    for (uint32_t i=0;i<count;++i) if (ids[i]>=playgo_chunks) return PLAYGO_BAD_CHUNK;
    out[0]=out[1]=1; return 0;
}
static ABI int32_t playgo_todo(int32_t handle,const void *list,uint32_t count) {
    if (handle!=playgo_handle || !handle) return PLAYGO_BAD_HANDLE;
    if (!list) return PLAYGO_BAD_POINTER;
    return count ? 0 : PLAYGO_BAD_SIZE; /* everything is installed: nothing to schedule */
}
static ABI int32_t playgo_close(int32_t handle) {
    if (handle!=playgo_handle || !handle) return PLAYGO_BAD_HANDLE;
    playgo_handle=0; return 0;
}
static ABI int32_t playgo_get_language(int32_t handle,uint64_t *mask) {
    if (handle!=playgo_handle || !handle) return PLAYGO_BAD_HANDLE;
    if (!mask) return PLAYGO_BAD_POINTER;
    *mask=__atomic_load_n(&playgo_language_mask,__ATOMIC_RELAXED); return 0;
}
static ABI int32_t playgo_set_language(int32_t handle,uint64_t mask) {
    if (handle!=playgo_handle || !handle) return PLAYGO_BAD_HANDLE;
    __atomic_store_n(&playgo_language_mask,mask,__ATOMIC_RELAXED); return 0;
}
static ABI int32_t playgo_eta(int32_t handle,const uint16_t *ids,uint32_t count,int64_t *eta) {
    if (handle!=playgo_handle || !handle) return PLAYGO_BAD_HANDLE;
    if (!ids || !eta) return PLAYGO_BAD_POINTER;
    if (!count) return PLAYGO_BAD_SIZE;
    for (uint32_t i=0;i<count;++i) if (ids[i]>=playgo_chunks) return PLAYGO_BAD_CHUNK;
    *eta=0; return 0; /* Fully extracted package: no download time remaining. */
}
static ABI int32_t playgo_prefetch(int32_t handle,const uint16_t *ids,uint32_t count,int32_t locus) {
    int64_t eta;
    int32_t result=playgo_eta(handle,ids,count,&eta);
    if (result) return result;
    return locus<0 || locus>3 ? (int32_t)0x80b20006 : 0;
}
static ABI int32_t playgo_get_todo(int32_t handle,void *list,uint32_t capacity,uint32_t *count) {
    if (handle!=playgo_handle || !handle) return PLAYGO_BAD_HANDLE;
    if (!list || !count) return PLAYGO_BAD_POINTER;
    if (!capacity) return PLAYGO_BAD_SIZE;
    *count=0; return 0; /* All chunks already present locally. */
}
static ABI int32_t playgo_terminate(void) { playgo_handle=0; return 0; }

/* ---- DiscMap: the game is fully installed, no disc bitmap exists ---- */
#define DISC_MAP_NO_BITMAP ((int32_t)0x81100004)
static ABI int32_t discmap_on_hdd(const char *path,int64_t offset,int64_t size,int32_t *result) {
    (void)path; (void)offset; (void)size; (void)result; return DISC_MAP_NO_BITMAP;
}
static ABI int32_t discmap_8a82(const char *path,int64_t offset,int64_t size,int32_t *flags,int32_t *r1,int32_t *r2) {
    (void)path; (void)offset; (void)size; (void)flags; (void)r1; (void)r2; return DISC_MAP_NO_BITMAP;
}

/* ---- Devices that are absent: mouse, microphone, voice chat ---- */
/* A mouse port opens but never reports a connected device. */
static ABI int32_t mouse_open(int32_t user,int32_t type,int32_t index,const void *param) { (void)user; (void)type; (void)index; (void)param; return new_id(); }
static ABI int32_t mouse_read(int32_t handle,unsigned char *data,int32_t count) {
    (void)handle;
    if (!data || count<1) return (int32_t)0x80DF0001;
    memset(data,0,40); return 1; /* timestamp 0, connected=false */
}
static ABI int32_t mouse_close(int32_t handle) { (void)handle; return 0; }
static ABI int32_t audio_in_open(void) { return AUDIO_IN_NOT_OPENED; }

/* ---- The Last of Us Remastered: more of the same contracts ---- */
static ABI int32_t posix_inet_pton(int af,const char *src,void *dst) {
    if (af!=2) { *runtime_errno()=47; return -1; } /* EAFNOSUPPORT */
    return inet_pton(AF_INET,src,dst);
}
static ABI uint64_t net_htonll(uint64_t v) { return __builtin_bswap64(v); }
/* Voice chat: ports carry no audio; their volume and mute flag read back as default. */
static ABI int32_t voice_mute_flag(uint32_t port,uint32_t *flag) { (void)port; if (!flag) return (int32_t)0x8029000b; *flag=0; return 0; }
static ABI int32_t voice_volume(uint32_t port,float *volume) { (void)port; if (!volume) return (int32_t)0x8029000b; *volume=1.0f; return 0; }
/* A USB keyboard (libSceIme) opens but none is ever connected: no events arrive. */
static ABI int32_t ime_keyboard_open(int32_t user,const void *param) { (void)user; return param ? 0 : (int32_t)0x80BC0004; }
static ABI int32_t ime_keyboard_resources(int32_t user,int32_t *ids) {
    if (!ids) return (int32_t)0x80BC0004;
    ids[0]=user; memset(ids+1,0,5*sizeof(*ids)); /* userId, resourceId[5]: none */
    return 0;
}
/* Picture decoders/encoders (profile pictures, photo mode sharing): not provided. */
static ABI int32_t picture_unsupported(void) {
    note("picture decoder/encoder requested: not provided");
    return (int32_t)0x80650001;
}
/* SDK heap tracing (Razor): no trace data. HeapInfoInfo: size, flag, getSegmentInfo,
 * mspace_atomic_id_mask*, mstate_table*. */
static uint64_t heap_trace_mask, heap_trace_table[64];
static ABI void heap_trace_info(unsigned char *info) {
    if (!info) return;
    uint32_t zero=0; void *mask=&heap_trace_mask, *table=heap_trace_table;
    memcpy(info+8,&zero,4); memcpy(info+12,&zero,4);
    memcpy(info+16,&mask,8); memcpy(info+24,&table,8);
}
DIALOG(invitation,6) DIALOG(facebook,7)


static const RuntimeExport exports[]={
    {"sceUserServiceInitialize",user_initialize}, {"sceUserServiceTerminate",user_terminate},
    {"sceUserServiceGetInitialUser",user_initial}, {"sceUserServiceGetLoginUserIdList",user_list},
    {"sceUserServiceGetUserName",user_name}, {"sceUserServiceGetEvent",user_event},
    {"sceSystemServiceParamGetInt",system_param}, {"sceSystemServiceGetStatus",system_status},
    {"sceSystemServiceReceiveEvent",system_event}, {"sceSystemServiceHideSplashScreen",hide_splash},
    {"sceSystemServiceLaunchWebBrowser",launch_browser},
    {"sceSystemServiceLoadExec",load_exec},
    {"socket",posix_socket_none}, {"accept",posix_socket_badf}, {"bind",posix_socket_badf},
    {"connect",posix_socket_badf}, {"listen",posix_socket_badf}, {"send",posix_socket_badf},
    {"recv",posix_socket_badf}, {"setsockopt",posix_socket_badf}, {"select",posix_socket_badf},
    {"fcntl",posix_fcntl}, {"scePthreadGetthreadid",pthread_thread_id},
    {"sceSystemServiceGetDisplaySafeAreaInfo",safe_area}, {"sceSystemServiceDisableMusicPlayer",disable_music_player},
    {"sceNetInit",net_init}, {"sceNetTerm",net_term}, {"sceNetErrnoLoc",net_errno_loc},
    {"sceNetPoolCreate",net_pool_create}, {"sceNetPoolDestroy",net_pool_destroy},
    {"sceNetEpollCreate",net_epoll_create}, {"sceNetEpollDestroy",net_epoll_destroy},
    {"sceNetResolverCreate",net_resolver_create}, {"sceNetResolverDestroy",net_resolver_destroy},
    {"sceNetHtons",net_htons}, {"sceNetNtohs",net_ntohs}, {"sceNetHtonl",net_htonl}, {"sceNetNtohl",net_ntohl},
    {"sceNetInetPton",net_pton}, {"sceNetInetNtop",net_ntop},
    {"sceNetSocket",net_unreachable}, {"sceNetConnect",net_unreachable}, {"sceNetBind",net_unreachable},
    {"sceNetListen",net_unreachable}, {"sceNetAccept",net_unreachable}, {"sceNetSend",net_unreachable},
    {"sceNetSendto",net_unreachable}, {"sceNetRecv",net_unreachable}, {"sceNetRecvfrom",net_unreachable},
    {"sceNetSetsockopt",net_unreachable}, {"sceNetGetsockopt",net_unreachable},
    {"sceNetGetsockname",net_unreachable}, {"sceNetShutdown",net_unreachable},
    {"sceNetSocketClose",net_unreachable}, {"sceNetSocketAbort",net_unreachable},
    {"sceNetEpollControl",net_unreachable}, {"sceNetEpollWait",net_unreachable}, {"sceNetEpollAbort",net_unreachable},
    {"sceNetResolverStartNtoa",net_unreachable}, {"sceNetResolverStartAton",net_unreachable},
    {"sceNetCtlGetState",netctl_state}, {"sceNetCtlGetInfo",netctl_info},
    {"sceNetCtlRegisterCallback",netctl_register}, {"sceNetCtlCheckCallback",netctl_check},
    {"sceNetCtlUnregisterCallback",netctl_unregister}, {"sceNetCtlGetNatInfo",netctl_nat},
    {"sceSslInit",lib_init_id}, {"sceSslTerm",ok_void},
    {"sceHttpInit",lib_init_id}, {"sceHttpTerm",ok_void},
    {"sceHttpSetNonblock",ok_void}, {"sceHttpSetConnectTimeOut",ok_void},
    {"sceHttpsEnableOption",ok_void}, {"sceHttpsDisableOption",ok_void},
    {"sceHttpAddRequestHeader",ok_void}, {"sceHttpSetRequestContentLength",ok_void},
    {"sceNpGetState",np_state}, {"sceNpGetOnlineId",np_get_online_id}, {"sceNpGetNpId",np_get_np_id},
    {"sceNpRegisterStateCallback",np_register_state}, {"sceNpUnregisterStateCallback",ok_void},
    {"sceNpRegisterGamePresenceCallback",np_register_void}, {"sceNpRegisterPlusEventCallback",np_register},
    {"sceNpUnregisterPlusEventCallback",ok_void}, {"sceNpCheckCallback",np_check_callback},
    {"sceNpSetNpTitleId",ok_void}, {"sceNpNotifyPlusFeature",ok_void}, {"sceNpSetContentRestriction",ok_void},
    {"sceNpCreateAsyncRequest",np_request}, {"sceNpDeleteRequest",ok_void}, {"sceNpAbortRequest",ok_void},
    {"sceNpPollAsync",np_poll}, {"sceNpCheckNpAvailability",np_availability},
    {"sceNpGetParentalControlInfo",np_parental}, {"sceNpCheckPlus",np_check_plus},
    {"sceNpGetGamePresenceStatus",np_signed_out},
    {"sceNpTusCreateNpTitleCtx",np_tus_no_login}, {"sceNpTusCreateRequest",np_tus_invalid_id},
    {"sceNpTusDeleteNpTitleCtx",np_tus_invalid_id}, {"sceNpTusDeleteRequest",np_tus_invalid_id},
    {"sceNpTusPollAsync",np_tus_invalid_id}, {"sceNpTusGetDataAsync",np_tus_invalid_id},
    {"sceNpTusGetFriendsDataStatusAsync",np_tus_invalid_id}, {"sceNpTusSetDataAsync",np_tus_invalid_id},
    {"sceNpCmpNpId",np_compare}, {"sceNpCmpOnlineId",np_compare},
    {"sceNpAuthCreateAsyncRequest",np_request}, {"sceNpAuthDeleteRequest",ok_void},
    {"sceNpAuthPollAsync",np_poll}, {"sceNpAuthGetAuthorizationCode",np_auth_code},
    {"sceNpLookupCreateTitleCtx",np_request}, {"sceNpLookupDeleteTitleCtx",ok_void},
    {"sceNpLookupCreateAsyncRequest",np_request_ctx}, {"sceNpLookupDeleteRequest",ok_void},
    {"sceNpLookupAbortRequest",ok_void}, {"sceNpLookupPollAsync",np_poll}, {"sceNpLookupNpId",np_signed_out},
    {"sceNpScoreCreateNpTitleCtx",np_request_ctx}, {"sceNpScoreDeleteNpTitleCtx",ok_void},
    {"sceNpScoreCreateRequest",np_request}, {"sceNpScoreDeleteRequest",ok_void}, {"sceNpScoreAbortRequest",ok_void},
    {"sceNpWebApiInitialize",lib_init_id}, {"sceNpWebApiTerminate",ok_void},
    {"sceNpWebApiCreateContext",np_signed_out},
    {"sceNpWebApiCreateRequest",np_signed_out}, {"sceNpWebApiSendRequest",np_signed_out},
    {"sceNpWebApiDeleteRequest",ok_void}, {"sceNpWebApiAbortRequest",ok_void},
    {"sceNpWebApiDeleteContext",ok_void}, {"sceNpWebApiReadData",np_signed_out},
    {"sceNpWebApiGetHttpStatusCode",np_signed_out}, {"sceNpWebApiGetHttpResponseHeaderValue",np_signed_out},
    {"sceNpWebApiGetHttpResponseHeaderValueLength",np_signed_out},
    {"sceNpWebApiCreatePushEventFilter",np_signed_out}, {"sceNpWebApiDeletePushEventFilter",ok_void},
    {"sceNpWebApiRegisterPushEventCallback",np_signed_out}, {"sceNpWebApiUnregisterPushEventCallback",ok_void},
    {"sceNpWebApiUtilityParseNpId",np_signed_out},
    {"sceNpMatching2ContextStart",np_signed_out}, {"sceNpMatching2ContextStop",ok_void},
    {"sceNpMatching2DestroyContext",ok_void},
    {"sceNpMatching2RegisterContextCallback",ok_void}, {"sceNpMatching2RegisterLobbyEventCallback",ok_void},
    {"sceNpMatching2RegisterRoomEventCallback",ok_void}, {"sceNpMatching2RegisterSignalingCallback",ok_void},
    {"sceNpMatching2SetDefaultRequestOptParam",ok_void},
    {"sceNpMatching2CreateJoinRoom",np_signed_out}, {"sceNpMatching2JoinRoom",np_signed_out},
    {"sceNpMatching2LeaveRoom",np_signed_out}, {"sceNpMatching2SearchRoom",np_signed_out},
    {"sceNpMatching2GetServerId",np_signed_out}, {"sceNpMatching2GetWorldInfoList",np_signed_out},
    {"sceNpMatching2GetLobbyInfoList",np_signed_out}, {"sceNpMatching2JoinLobby",np_signed_out},
    {"sceNpMatching2LeaveLobby",np_signed_out}, {"sceNpMatching2GrantRoomOwner",np_signed_out},
    {"sceNpMatching2KickoutRoomMember",np_signed_out}, {"sceNpMatching2SetRoomDataExternal",np_signed_out},
    {"sceNpMatching2SetRoomDataInternal",np_signed_out}, {"sceNpMatching2SetRoomMemberDataInternal",np_signed_out},
    {"sceNpMatching2SignalingGetConnectionStatus",np_signed_out}, {"sceNpMatching2SignalingGetPingInfo",np_signed_out},
    {"sceNpSignalingDeleteContext",ok_void}, {"sceNpSignalingActivateConnection",np_signed_out},
    {"sceNpSignalingDeactivateConnection",ok_void}, {"sceNpSignalingGetConnectionStatus",np_signed_out},
    {"sceNpScoreCensorComment",np_signed_out}, {"sceNpScoreSanitizeComment",np_signed_out},
    {"sceNpScoreGetBoardInfo",np_signed_out}, {"sceNpScoreGetGameData",np_signed_out},
    {"sceNpScoreGetRankingByNpIdPcId",np_signed_out}, {"sceNpScoreGetRankingByRange",np_signed_out},
    {"sceNpScoreRecordGameData",np_signed_out}, {"sceNpScoreRecordScore",np_signed_out},
    {"sceNpScoreSetPlayerCharacterId",ok_void},
    {"sceVoiceCreatePort",voice_port}, {"sceVoiceDeletePort",ok_void},
    {"sceVoiceConnectIPortToOPort",ok_void}, {"sceVoiceDisconnectIPortFromOPort",ok_void},
    {"sceVoiceStart",ok_void}, {"sceVoiceStop",ok_void}, {"sceVoiceGetPortInfo",voice_info},
    {"sceVoiceReadFromOPort",voice_read}, {"sceVoiceWriteToIPort",voice_write},
    {"sceAudioInInput",audio_in_open}, {"sceAudioInClose",audio_in_open},
    {"sceNpMatching2Initialize",ok_void}, {"sceNpMatching2Terminate",ok_void},
    {"sceNpMatching2CreateContext",np_signed_out},
    {"sceNpSignalingInitialize",ok_void}, {"sceNpSignalingTerminate",ok_void},
    {"sceNpSignalingGetConnectionInfo",np_signed_out}, {"sceNpSignalingTerminateConnection",ok_void},
    {"sceNpSignalingGetPeerNetInfo",np_signed_out}, {"sceNpScorePollAsync",np_poll},
    {"sceNpSignalingCreateContext",np_signed_out},
    {"sceCommonDialogInitialize",common_init},
    {"sceMsgDialogInitialize",msg_init}, {"sceMsgDialogOpen",msg_open},
    {"sceMsgDialogUpdateStatus",msg_status}, {"sceMsgDialogTerminate",msg_term},
    {"sceMsgDialogClose",msg_close}, {"sceMsgDialogProgressBarSetValue",msg_progress},
    {"sceMsgDialogGetResult",msg_result}, {"sceMsgDialogGetStatus",msg_status},
    {"sceSaveDataDialogInitialize",save_init}, {"sceSaveDataDialogOpen",save_open},
    {"sceSaveDataDialogUpdateStatus",save_status}, {"sceSaveDataDialogTerminate",save_term},
    {"sceSaveDataDialogGetStatus",save_status}, {"sceSaveDataDialogClose",save_close},
    {"sceSaveDataDialogProgressBarSetValue",save_progress}, {"sceSaveDataDialogGetResult",save_result},
    {"sceSaveDataDialogIsReadyToDisplay",save_ready},
    {"sceNpProfileDialogInitialize",profile_init}, {"sceNpProfileDialogOpen",profile_open},
    {"sceNpProfileDialogUpdateStatus",profile_status}, {"sceNpProfileDialogTerminate",profile_term},
    {"sceNpProfileDialogGetResult",profile_result},
    {"sceNpCommerceDialogInitialize",commerce_init}, {"sceNpCommerceDialogOpen",commerce_open},
    {"sceNpCommerceDialogUpdateStatus",commerce_status}, {"sceNpCommerceDialogTerminate",commerce_term},
    {"sceImeDialogInit",ime_init}, {"sceImeDialogGetStatus",ime_status}, {"sceImeDialogGetResult",ime_result},
    {"sceImeDialogTerm",ime_term}, {"sceImeDialogAbort",ime_term},
    {"sceNpTrophyCreateContext",trophy_context}, {"sceNpTrophyCreateHandle",trophy_handle},
    {"sceNpTrophyRegisterContext",trophy_register}, {"sceNpTrophyUnlockTrophy",trophy_unlock},
    {"sceNpTrophyGetGameInfo",trophy_game_info}, {"sceNpTrophyGetTrophyInfo",trophy_info},
    {"sceNpTrophyGetTrophyUnlockState",trophy_unlock_state}, {"sceNpTrophyAbortHandle",trophy_release},
    {"sceNpTrophyDestroyHandle",trophy_release}, {"sceNpTrophyDestroyContext",trophy_release},
    {"scePlayGoInitialize",playgo_init}, {"scePlayGoOpen",playgo_open}, {"scePlayGoGetChunkId",playgo_chunk_ids},
    {"scePlayGoGetLocus",playgo_locus}, {"scePlayGoSetInstallSpeed",playgo_speed},
    {"scePlayGoGetInstallSpeed",playgo_get_speed}, {"scePlayGoGetProgress",playgo_progress},
    {"scePlayGoSetToDoList",playgo_todo}, {"scePlayGoClose",playgo_close}, {"scePlayGoTerminate",playgo_terminate},
    {"scePlayGoGetLanguageMask",playgo_get_language}, {"scePlayGoSetLanguageMask",playgo_set_language},
    {"scePlayGoGetEta",playgo_eta}, {"scePlayGoPrefetch",playgo_prefetch}, {"scePlayGoGetToDoList",playgo_get_todo},
    {"sceMouseInit",ok_void}, {"sceMouseOpen",mouse_open}, {"sceMouseRead",mouse_read}, {"sceMouseClose",mouse_close},
    {"sceAudioInOpen",audio_in_open},
    {"sceDiscMapIsRequestOnHDD",discmap_on_hdd}, {"sceDiscMap_8A828CAEE7EDD5E9",discmap_8a82},
    {"sceVoiceInit",ok_void}, {"sceVoiceEnd",ok_void},
    {"inet_pton",posix_inet_pton}, {"getpeername",posix_socket_badf}, {"getsockopt",posix_socket_badf},
    {"recvfrom",posix_socket_badf}, {"sendto",posix_socket_badf}, {"shutdown",posix_socket_badf},
    {"sceNetGetpeername",net_unreachable}, {"sceNetHtonll",net_htonll}, {"sceNetNtohll",net_htonll},
    {"sceNetCtlInit",ok_void},
    {"sceHttpUriBuild",http_uri_build}, {"sceHttpUriParse",http_uri_parse},
    {"sceHttpRemoveRequestHeader",ok_void}, {"sceHttpsSetSslCallback",ok_void},
    {"sceNpCreateRequest",np_request}, {"sceNpGetAccountCountry",np_get_country},
    {"sceNpGetAccountIdA",np_get_account_id},
    {"sceNpInGameMessageInitialize",lib_init_id}, {"sceNpInGameMessageCreateHandle",np_request_ctx},
    {"sceNpInGameMessagePrepare",np_signed_out}, {"sceNpInGameMessageSendData",np_signed_out},
    {"sceNpInGameMessageAbortHandle",ok_void}, {"sceNpInGameMessageTerminate",ok_void},
    {"sceNpWebApiCreateHandle",np_signed_out}, {"sceNpWebApiSendRequest2",np_signed_out},
    {"sceNpWebApiCreateExtdPushEventFilter",np_signed_out}, {"sceNpWebApiDeleteExtdPushEventFilter",ok_void},
    {"sceNpWebApiCreateServicePushEventFilter",np_signed_out}, {"sceNpWebApiDeleteServicePushEventFilter",ok_void},
    {"sceNpWebApiRegisterExtdPushEventCallback",np_signed_out}, {"sceNpWebApiUnregisterExtdPushEventCallback",ok_void},
    {"sceNpWebApiRegisterServicePushEventCallback",np_signed_out},
    {"sceNpSignalingGetConnectionFromNpId",np_signed_out}, {"sceNpSignalingGetPeerNetInfoResult",np_signed_out},
    {"sceNpCommerceShowPsStoreIcon",ok_void}, {"sceNpCommerceHidePsStoreIcon",ok_void},
    {"sceNpAuthCreateRequest",np_request}, {"sceNpAuthAbortRequest",ok_void},
    {"sceNpLookupCreateRequest",np_request_ctx},
    {"sceNpSnsFacebookCreateRequest",np_request}, {"sceNpSnsFacebookAbortRequest",ok_void},
    {"sceNpSnsFacebookDeleteRequest",ok_void}, {"sceNpSnsFacebookGetAccessToken",np_signed_out},
    {"sceVoiceGetMuteFlag",voice_mute_flag}, {"sceVoiceGetVolume",voice_volume},
    {"sceVoiceSetMuteFlag",ok_void}, {"sceVoiceSetMuteFlagAll",ok_void}, {"sceVoiceSetVolume",ok_void},
    {"sceImeKeyboardOpen",ime_keyboard_open}, {"sceImeKeyboardClose",ok_void},
    {"sceImeKeyboardGetResourceId",ime_keyboard_resources}, {"sceImeUpdate",ok_void},
    {"scePngDecCreate",picture_unsupported}, {"scePngDecDecode",picture_unsupported},
    {"scePngDecDelete",ok_void}, {"scePngDecParseHeader",picture_unsupported},
    {"scePngDecQueryMemorySize",picture_unsupported},
    {"sceJpegDecCreate",picture_unsupported}, {"sceJpegDecDecode",picture_unsupported},
    {"sceJpegDecDelete",ok_void}, {"sceJpegDecParseHeader",picture_unsupported},
    {"sceJpegDecQueryMemorySize",picture_unsupported},
    {"sceJpegEncCreate",picture_unsupported}, {"sceJpegEncEncode",picture_unsupported},
    {"sceJpegEncDelete",ok_void}, {"sceJpegEncQueryMemorySize",picture_unsupported},
    {"sceInvitationDialogInitialize",invitation_init}, {"sceInvitationDialogOpen",invitation_open},
    {"sceInvitationDialogUpdateStatus",invitation_status}, {"sceInvitationDialogTerminate",invitation_term},
    {"sceInvitationDialogGetResult",profile_result},
    {"sceNpSnsFacebookDialogInitialize",facebook_init}, {"sceNpSnsFacebookDialogOpen",facebook_open},
    {"sceNpSnsFacebookDialogUpdateStatus",facebook_status}, {"sceNpSnsFacebookDialogTerminate",facebook_term},
    {"sceNpSnsFacebookDialogGetResult",profile_result},
    {"sceCoredumpRegisterCoredumpHandler",ok_void}, {"sceCoredumpWriteUserData",ok_void},
    {"sceRemoteplayTerminate",ok_void}, {"sceRemoteplayGetConnectionStatus",remoteplay_connection_status},
    {"sceLibcHeapGetTraceInfo",heap_trace_info},
    {"sceDiscMapFunc_7C980FFB0AA27E7A",discmap_8a82},
};
uintptr_t runtime_services_resolve(const char *name) {
    if (!strcmp(name,"k1SwgkMSOM8#libSceRemoteplay")) return (uintptr_t)remoteplay_initialize;
    return RUNTIME_LOOKUP(exports,name);
}
