#ifndef _WIN32

#if !defined(_GNU_SOURCE)
#  define _GNU_SOURCE
#endif

#include "win32_compat.h"

#include <errno.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sched.h>
#include <SDL3/SDL_error.h>
#include <SDL3/SDL_system.h>
#include <SDL3/SDL_thread.h>

enum { OBJ_EVENT = 1, OBJ_THREAD };
#define OBJ_MAGIC 0x57333234u

typedef struct ps3_obj {
    uint32_t       magic;
    int            kind;
    int            refs;
    pthread_cond_t cv;

    int            manual, signaled;

    pthread_t      pt;
    DWORD          tid;
    int            started, done;
    int            priority;
    PS3_THREAD_FN  fn;
    unsigned     (*fn_crt)(void*);
    LPVOID         arg;
} ps3_obj;

static pthread_mutex_t s_lock  = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  s_multi;
static pthread_once_t  s_multi_once = PTHREAD_ONCE_INIT;
static int             s_multi_waiters;

static _Thread_local ps3_obj* t_current_thread;

static void multi_init(void) { ps3_cond_init(&s_multi); }

static ps3_obj* obj_new(int kind)
{
    ps3_obj* o = (ps3_obj*)calloc(1, sizeof *o);
    if (!o) return NULL;
    o->magic = OBJ_MAGIC;
    o->kind  = kind;
    o->refs  = 1;
    ps3_cond_init(&o->cv);
    return o;
}

static ps3_obj* obj_of(HANDLE h)
{
    if (!h || h == GetCurrentThread()) return NULL;
    ps3_obj* o = (ps3_obj*)h;
    return o->magic == OBJ_MAGIC ? o : NULL;
}

static void obj_release_locked(ps3_obj* o)
{
    if (--o->refs > 0) return;
    o->magic = 0;
    pthread_cond_destroy(&o->cv);
    free(o);
}

static void obj_changed_locked(ps3_obj* o)
{
    pthread_cond_broadcast(&o->cv);
    if (s_multi_waiters) pthread_cond_broadcast(&s_multi);
}

static unsigned long long mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec;
}

static int obj_signaled_locked(const ps3_obj* o)
{
    return o->kind == OBJ_EVENT ? o->signaled : o->done;
}

static void obj_consume_locked(ps3_obj* o)
{
    if (o->kind == OBJ_EVENT && !o->manual) o->signaled = 0;
}

static int wait_until_locked(pthread_cond_t* cv, unsigned long long deadline_ns)
{
    if (!deadline_ns) return pthread_cond_wait(cv, &s_lock);
    unsigned long long now = mono_ns();
    if (now >= deadline_ns) return ETIMEDOUT;
    const struct timespec ts = ps3_wait_deadline_ns(deadline_ns - now);
    int rc = pthread_cond_timedwait(cv, &s_lock, &ts);
    if (rc == ETIMEDOUT && mono_ns() < deadline_ns) rc = 0;
    return rc;
}

static unsigned long long deadline_from_ms(DWORD ms)
{
    return ms == INFINITE ? 0ull : mono_ns() + (unsigned long long)ms * 1000000ull;
}

HANDLE CreateEventA(void* sa, BOOL manual_reset, BOOL initial_state, LPCSTR name)
{
    (void)sa; (void)name;
    ps3_obj* o = obj_new(OBJ_EVENT);
    if (!o) return NULL;
    o->manual   = manual_reset ? 1 : 0;
    o->signaled = initial_state ? 1 : 0;
    return (HANDLE)o;
}
BOOL SetEvent(HANDLE h)
{
    ps3_obj* o = obj_of(h);
    if (!o || o->kind != OBJ_EVENT) return FALSE;
    pthread_mutex_lock(&s_lock);
    o->signaled = 1;
    obj_changed_locked(o);
    pthread_mutex_unlock(&s_lock);
    return TRUE;
}

static void apply_priority(DWORD tid, int level, int is_self)
{
    if (is_self) tid = GetCurrentThreadId();
    if (!tid) return;
    if (level >= THREAD_PRIORITY_ABOVE_NORMAL) {
        static int s_denied;
        const int critical = level >= THREAD_PRIORITY_TIME_CRITICAL;
        if (!SDL_SetLinuxThreadPriorityAndPolicy((Sint64)tid, critical ? SDL_THREAD_PRIORITY_TIME_CRITICAL : SDL_THREAD_PRIORITY_HIGH,
                                                 critical ? SCHED_RR : SCHED_OTHER) &&
            !__atomic_exchange_n(&s_denied, 1, __ATOMIC_RELAXED))
            fprintf(stderr, "[thread] raising thread priority was denied (rtkit: %s); threads keep normal priority\n", SDL_GetError());
        return;
    }
    setpriority(PRIO_PROCESS, (id_t)tid, level == THREAD_PRIORITY_NORMAL ? 0 : level >= THREAD_PRIORITY_BELOW_NORMAL ? 5 : level >= THREAD_PRIORITY_LOWEST ? 10 : 19);
}

static void* thread_trampoline(void* p)
{
    ps3_obj* t = (ps3_obj*)p;
    t_current_thread = t;

    pthread_mutex_lock(&s_lock);
    t->tid = GetCurrentThreadId();
    t->started = 1;
    int prio = t->priority;
    pthread_mutex_unlock(&s_lock);

    if (prio != THREAD_PRIORITY_NORMAL) apply_priority(t->tid, prio, 1);

    if (t->fn) t->fn(t->arg); else t->fn_crt(t->arg);
    t_current_thread = NULL;
    pthread_mutex_lock(&s_lock);
    t->done = 1;
    obj_changed_locked(t);
    obj_release_locked(t);
    pthread_mutex_unlock(&s_lock);
    return NULL;
}

static HANDLE create_thread(SIZE_T stack, PS3_THREAD_FN fn, unsigned (*fn_crt)(void*), LPVOID arg)
{
    ps3_obj* t = obj_new(OBJ_THREAD);
    if (!t) return NULL;
    t->refs   = 2;
    t->fn     = fn;
    t->fn_crt = fn_crt;
    t->arg    = arg;

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (stack) {
        size_t page = (size_t)sysconf(_SC_PAGESIZE);
        if (page == 0) page = 4096;
        size_t sz = (stack + page - 1) & ~(page - 1);
        if (sz < (size_t)PTHREAD_STACK_MIN) sz = ((size_t)PTHREAD_STACK_MIN + page - 1) & ~(page - 1);
        pthread_attr_setstacksize(&attr, sz);
    }
    int rc = pthread_create(&t->pt, &attr, thread_trampoline, t);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        t->magic = 0;
        pthread_cond_destroy(&t->cv);
        free(t);
        return NULL;
    }
    return (HANDLE)t;
}

HANDLE CreateThread(void* sa, SIZE_T stack, PS3_THREAD_FN fn, LPVOID arg, DWORD flags, DWORD* out_tid)
{
    (void)sa; (void)flags;
    if (out_tid) *out_tid = 0;
    return create_thread(stack, fn, NULL, arg);
}

uintptr_t _beginthreadex(void* sa, unsigned stack, unsigned (*fn)(void*), void* arg,
                         unsigned flags, unsigned* out_tid)
{
    (void)sa; (void)flags;
    if (out_tid) *out_tid = 0;
    return (uintptr_t)create_thread(stack, NULL, fn, arg);
}

DWORD GetFileAttributesA(const char* path)
{
    struct stat st;
    if (!path || stat(path, &st) != 0) return INVALID_FILE_ATTRIBUTES;
    return S_ISDIR(st.st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
}

static int resolve_thread(HANDLE h, pthread_t* pt, DWORD* tid, int* is_self, ps3_obj** obj)
{
    *obj = NULL;
    if (h == GetCurrentThread()) {
        *pt = pthread_self(); *tid = GetCurrentThreadId(); *is_self = 1;
        *obj = t_current_thread;
        return 1;
    }
    ps3_obj* t = obj_of(h);
    if (!t || t->kind != OBJ_THREAD) return 0;
    *pt = t->pt; *tid = t->tid; *is_self = (t == t_current_thread); *obj = t;
    return 1;
}

BOOL SetThreadPriority(HANDLE h, int priority)
{
    pthread_t pt; DWORD tid; int self; ps3_obj* t;
    if (!resolve_thread(h, &pt, &tid, &self, &t)) return FALSE;
    int started = 1;
    if (t) {
        pthread_mutex_lock(&s_lock);
        t->priority = priority;
        started = t->started;
        pthread_mutex_unlock(&s_lock);
    }
    if (started) apply_priority(tid, priority, self);
    return TRUE;
}

LONG SetThreadDescription(HANDLE h, PCWSTR description)
{
    pthread_t pt; DWORD tid; int self; ps3_obj* t;
    if (!resolve_thread(h, &pt, &tid, &self, &t)) return (LONG)0x80070006L;
    char name[64] = {0};
    if (description) {
        size_t n = wcstombs(name, description, sizeof name - 1);
        if (n == (size_t)-1) name[0] = '\0';
    }
    char short_name[16];
    size_t n = strnlen(name, sizeof short_name - 1);
    memcpy(short_name, name, n);
    short_name[n] = '\0';
    pthread_setname_np(pt, short_name);
    return 0;
}

DWORD WaitForSingleObject(HANDLE h, DWORD ms)
{
    ps3_obj* o = obj_of(h);
    if (!o) return WAIT_FAILED;
    unsigned long long deadline = deadline_from_ms(ms);
    DWORD result = WAIT_TIMEOUT;

    pthread_mutex_lock(&s_lock);
    o->refs++;
    for (;;) {
        if (obj_signaled_locked(o)) { obj_consume_locked(o); result = WAIT_OBJECT_0; break; }
        if (ms == 0) break;
        if (wait_until_locked(&o->cv, deadline) == ETIMEDOUT) {
            if (obj_signaled_locked(o)) { obj_consume_locked(o); result = WAIT_OBJECT_0; }
            break;
        }
    }
    obj_release_locked(o);
    pthread_mutex_unlock(&s_lock);
    return result;
}

DWORD WaitForMultipleObjects(DWORD count, const HANDLE* handles, BOOL wait_all, DWORD ms)
{
    enum { MAX_WAIT = 64 };
    if (count == 0 || count > MAX_WAIT || !handles) return WAIT_FAILED;
    ps3_obj* objs[MAX_WAIT];
    for (DWORD i = 0; i < count; i++) {
        objs[i] = obj_of(handles[i]);
        if (!objs[i]) return WAIT_FAILED;
    }
    unsigned long long deadline = deadline_from_ms(ms);
    DWORD result = WAIT_TIMEOUT;

    pthread_once(&s_multi_once, multi_init);
    pthread_mutex_lock(&s_lock);
    for (DWORD i = 0; i < count; i++) objs[i]->refs++;
    s_multi_waiters++;
    for (;;) {
        if (wait_all) {
            DWORD ready = 0;
            for (DWORD i = 0; i < count; i++) ready += obj_signaled_locked(objs[i]) ? 1 : 0;
            if (ready == count) {
                for (DWORD i = 0; i < count; i++) obj_consume_locked(objs[i]);
                result = WAIT_OBJECT_0;
                break;
            }
        } else {
            DWORD hit = count;
            for (DWORD i = 0; i < count; i++)
                if (obj_signaled_locked(objs[i])) { hit = i; break; }
            if (hit < count) { obj_consume_locked(objs[hit]); result = WAIT_OBJECT_0 + hit; break; }
        }
        if (ms == 0) break;
        if (wait_until_locked(&s_multi, deadline) == ETIMEDOUT) break;
    }
    s_multi_waiters--;
    for (DWORD i = 0; i < count; i++) obj_release_locked(objs[i]);
    pthread_mutex_unlock(&s_lock);
    return result;
}

BOOL CloseHandle(HANDLE h)
{
    if (h == GetCurrentThread()) return TRUE;
    ps3_obj* o = obj_of(h);
    if (!o) return FALSE;
    pthread_mutex_lock(&s_lock);
    obj_release_locked(o);
    pthread_mutex_unlock(&s_lock);
    return TRUE;
}

#define PL_BUCKETS 64
static struct { pthread_mutex_t m; pthread_cond_t c; } s_pl[PL_BUCKETS];
static pthread_once_t s_pl_once = PTHREAD_ONCE_INIT;

static void pl_init(void)
{
    for (int i = 0; i < PL_BUCKETS; i++) {
        pthread_mutex_init(&s_pl[i].m, NULL);
        ps3_cond_init(&s_pl[i].c);
    }
}
static unsigned pl_bucket(const volatile void* a)
{
    uintptr_t x = (uintptr_t)a;
    x ^= x >> 17; x *= 0x9E3779B1u; x ^= x >> 13;
    return (unsigned)(x % PL_BUCKETS);
}
static int pl_equal(const volatile void* a, const void* cmp, size_t size)
{
    switch (size) {
    case 1: return *(const volatile uint8_t*)a  == *(const uint8_t*)cmp;
    case 2: return *(const volatile uint16_t*)a == *(const uint16_t*)cmp;
    case 4: return *(const volatile uint32_t*)a == *(const uint32_t*)cmp;
    default: return *(const volatile uint64_t*)a == *(const uint64_t*)cmp;
    }
}

BOOL WaitOnAddress(volatile VOID* address, PVOID compare, SIZE_T size, DWORD ms)
{
    if (!address || !compare || (size != 1 && size != 2 && size != 4 && size != 8)) return FALSE;
    pthread_once(&s_pl_once, pl_init);
    unsigned b = pl_bucket(address);
    pthread_mutex_lock(&s_pl[b].m);
    BOOL ok = TRUE;
    if (pl_equal(address, compare, size)) {
        int rc;
        if (ms == INFINITE) rc = pthread_cond_wait(&s_pl[b].c, &s_pl[b].m);
        else { struct timespec ts = ps3_wait_deadline_ns((unsigned long long)ms * 1000000ull); rc = pthread_cond_timedwait(&s_pl[b].c, &s_pl[b].m, &ts); }
        if (rc == ETIMEDOUT && pl_equal(address, compare, size)) ok = FALSE;
    }
    pthread_mutex_unlock(&s_pl[b].m);
    return ok;
}

void WakeByAddressAll(PVOID address)
{
    pthread_once(&s_pl_once, pl_init);
    unsigned b = pl_bucket(address);
    pthread_mutex_lock(&s_pl[b].m);
    pthread_cond_broadcast(&s_pl[b].c);
    pthread_mutex_unlock(&s_pl[b].m);
}
void WakeByAddressSingle(PVOID address) { WakeByAddressAll(address); }

#else
typedef int ps3_win32_compat_not_needed_on_windows;
#endif
