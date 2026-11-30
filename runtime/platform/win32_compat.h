#ifndef PS3RECOMP_WIN32_COMPAT_H
#define PS3RECOMP_WIN32_COMPAT_H

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else

#include <pthread.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sched.h>
#include <wchar.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <linux/membarrier.h>
#include <sys/mman.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef FALSE
#  define FALSE 0
#endif
#ifndef TRUE
#  define TRUE 1
#endif
#ifndef INFINITE
#  define INFINITE 0xFFFFFFFFu
#endif

#ifndef WINAPI
#  define WINAPI
#endif

typedef int                BOOL;
typedef uint32_t           DWORD;
typedef uint32_t           ULONG;
typedef int32_t            LONG;
typedef long long          LONGLONG;
typedef unsigned long long ULONGLONG;
typedef size_t             SIZE_T;
typedef void               VOID;
typedef void*              PVOID;
typedef void*              LPVOID;
typedef void*              HANDLE;
typedef const char*        LPCSTR;
typedef const wchar_t*     PCWSTR;

typedef union {
    struct { DWORD LowPart; LONG HighPart; };
    struct { DWORD LowPart; LONG HighPart; } u;
    LONGLONG QuadPart;
} LARGE_INTEGER;

#define WAIT_OBJECT_0          0u
#define WAIT_TIMEOUT           258u
#define WAIT_FAILED            0xFFFFFFFFu

#define THREAD_PRIORITY_IDLE          (-15)
#define THREAD_PRIORITY_LOWEST        (-2)
#define THREAD_PRIORITY_BELOW_NORMAL  (-1)
#define THREAD_PRIORITY_NORMAL        0
#define THREAD_PRIORITY_ABOVE_NORMAL  1
#define THREAD_PRIORITY_HIGHEST       2
#define THREAD_PRIORITY_TIME_CRITICAL 15

static inline void* ps3_lazy_obj(void** slot, size_t sz,
                                 void (*init)(void*))
{
    void* cur = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (cur) return cur;
    void* fresh = calloc(1, sz);
    if (!fresh) return NULL;
    init(fresh);
    void* expected = NULL;
    if (__atomic_compare_exchange_n(slot, &expected, fresh, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return fresh;
    free(fresh);
    return expected;
}

static inline void ps3_cond_init(pthread_cond_t* c)
{
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(c, &attr);
    pthread_condattr_destroy(&attr);
}

static inline struct timespec ps3_wait_deadline_ns(unsigned long long ns)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec  += (time_t)(ns / 1000000000ull);
    ts.tv_nsec += (long)(ns % 1000000000ull);
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    return ts;
}

#define PS3__ILK_DEFINE(SUF, T) \
static inline T ps3__ilk_inc_##SUF(volatile T* t)            { return __atomic_add_fetch(t, 1, __ATOMIC_SEQ_CST); } \
static inline T ps3__ilk_xchg_##SUF(volatile T* t, T v)      { return __atomic_exchange_n(t, v, __ATOMIC_SEQ_CST); } \
static inline T ps3__ilk_xadd_##SUF(volatile T* t, T v)      { return __atomic_fetch_add(t, v, __ATOMIC_SEQ_CST); } \
static inline T ps3__ilk_add_##SUF(volatile T* t, T v)       { return __atomic_add_fetch(t, v, __ATOMIC_SEQ_CST); } \
static inline T ps3__ilk_cas_##SUF(volatile T* t, T x, T c)  \
{ __atomic_compare_exchange_n(t, &c, x, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); return c; }

PS3__ILK_DEFINE(i, int)
PS3__ILK_DEFINE(l, long)
PS3__ILK_DEFINE(ll, long long)
#undef PS3__ILK_DEFINE

#ifdef __cplusplus
extern "C++" {
#define PS3__ILK_OVERLOADS(NAME, OP) \
static inline int       NAME(volatile int* t)       { return ps3__ilk_##OP##_i(t); } \
static inline long      NAME(volatile long* t)      { return ps3__ilk_##OP##_l(t); } \
static inline long long NAME(volatile long long* t) { return ps3__ilk_##OP##_ll(t); }
#define PS3__ILK_OVERLOADS2(NAME, OP) \
static inline int       NAME(volatile int* t, int v)             { return ps3__ilk_##OP##_i(t, v); } \
static inline long      NAME(volatile long* t, long v)           { return ps3__ilk_##OP##_l(t, v); } \
static inline long long NAME(volatile long long* t, long long v) { return ps3__ilk_##OP##_ll(t, v); }
#define PS3__ILK_OVERLOADS3(NAME) \
static inline int       NAME(volatile int* t, int x, int c)                        { return ps3__ilk_cas_i(t, x, c); } \
static inline long      NAME(volatile long* t, long x, long c)                     { return ps3__ilk_cas_l(t, x, c); } \
static inline long long NAME(volatile long long* t, long long x, long long c)      { return ps3__ilk_cas_ll(t, x, c); }
PS3__ILK_OVERLOADS(InterlockedIncrement, inc)
PS3__ILK_OVERLOADS2(InterlockedExchange, xchg)
PS3__ILK_OVERLOADS2(InterlockedExchangeAdd, xadd)
PS3__ILK_OVERLOADS2(InterlockedAdd, add)
PS3__ILK_OVERLOADS3(InterlockedCompareExchange)
#undef PS3__ILK_OVERLOADS
#undef PS3__ILK_OVERLOADS2
#undef PS3__ILK_OVERLOADS3
}
#else
#define PS3__ILK_PICK(p, OP) _Generic((p), \
    volatile int*:       ps3__ilk_##OP##_i,  int*:       ps3__ilk_##OP##_i,  \
    volatile long*:      ps3__ilk_##OP##_l,  long*:      ps3__ilk_##OP##_l,  \
    volatile long long*: ps3__ilk_##OP##_ll, long long*: ps3__ilk_##OP##_ll)
#define InterlockedIncrement(p)            PS3__ILK_PICK((p), inc)((p))
#define InterlockedExchange(p, v)          PS3__ILK_PICK((p), xchg)((p), (v))
#define InterlockedExchangeAdd(p, v)       PS3__ILK_PICK((p), xadd)((p), (v))
#define InterlockedAdd(p, v)               PS3__ILK_PICK((p), add)((p), (v))
#define InterlockedCompareExchange(p, x, c) PS3__ILK_PICK((p), cas)((p), (x), (c))
#endif

static inline int ps3__membarrier_cmd(void)
{
    static int resolved = -1;
    int cmd = __atomic_load_n(&resolved, __ATOMIC_ACQUIRE);
    if (cmd >= 0) return cmd;
    const long supported = syscall(__NR_membarrier, MEMBARRIER_CMD_QUERY, 0, 0);
    if (supported > 0 && (supported & MEMBARRIER_CMD_PRIVATE_EXPEDITED) &&
        syscall(__NR_membarrier, MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED, 0, 0) == 0)
        cmd = MEMBARRIER_CMD_PRIVATE_EXPEDITED;
    else if (supported > 0 && (supported & MEMBARRIER_CMD_GLOBAL))
        cmd = MEMBARRIER_CMD_GLOBAL;
    else
        cmd = 0;
    __atomic_store_n(&resolved, cmd, __ATOMIC_RELEASE);
    return cmd;
}

static inline void ps3__tlb_shootdown_barrier(void)
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static void* page;
    const size_t size = (size_t)sysconf(_SC_PAGESIZE);
    pthread_mutex_lock(&lock);
    if (!page) {
        page = mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (page == MAP_FAILED) abort();
    }
    mprotect(page, size, PROT_READ | PROT_WRITE);
    __atomic_add_fetch((volatile int*)page, 1, __ATOMIC_SEQ_CST);
    mprotect(page, size, PROT_NONE);
    pthread_mutex_unlock(&lock);
}

static inline void FlushProcessWriteBuffers(void)
{
    const int cmd = ps3__membarrier_cmd();
    if (!cmd || syscall(__NR_membarrier, cmd, 0, 0) != 0) ps3__tlb_shootdown_barrier();
}

static inline void YieldProcessor(void)
{
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
    __asm__ __volatile__("yield" ::: "memory");
#endif
}

typedef void*  SRWLOCK;
#define SRWLOCK_INIT NULL

static inline void ps3__rwl_init(void* p) { pthread_rwlock_init((pthread_rwlock_t*)p, NULL); }
static inline pthread_rwlock_t* ps3_srw(SRWLOCK* l)
{ return (pthread_rwlock_t*)ps3_lazy_obj((void**)l, sizeof(pthread_rwlock_t), ps3__rwl_init); }

static inline void InitializeSRWLock(SRWLOCK* l)          { *l = NULL; }
static inline void AcquireSRWLockExclusive(SRWLOCK* l)    { pthread_rwlock_wrlock(ps3_srw(l)); }
static inline void ReleaseSRWLockExclusive(SRWLOCK* l)    { pthread_rwlock_unlock(ps3_srw(l)); }
static inline void AcquireSRWLockShared(SRWLOCK* l)       { pthread_rwlock_rdlock(ps3_srw(l)); }
static inline void ReleaseSRWLockShared(SRWLOCK* l)       { pthread_rwlock_unlock(ps3_srw(l)); }

typedef struct {
    pthread_mutex_t m;
    int             initialised;
} CRITICAL_SECTION;

static inline void InitializeCriticalSection(CRITICAL_SECTION* cs)
{
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&cs->m, &a);
    pthread_mutexattr_destroy(&a);
    cs->initialised = 1;
}
static inline void EnterCriticalSection(CRITICAL_SECTION* cs)    { pthread_mutex_lock(&cs->m); }
static inline void LeaveCriticalSection(CRITICAL_SECTION* cs)    { pthread_mutex_unlock(&cs->m); }
static inline void DeleteCriticalSection(CRITICAL_SECTION* cs)
{ if (cs->initialised) { pthread_mutex_destroy(&cs->m); cs->initialised = 0; } }

typedef void*  CONDITION_VARIABLE;
#define CONDITION_VARIABLE_INIT NULL

typedef struct { pthread_mutex_t m; pthread_cond_t c; unsigned gen; } ps3_condvar;

static inline void ps3__cv_init(void* p)
{
    ps3_condvar* cv = (ps3_condvar*)p;
    pthread_mutex_init(&cv->m, NULL);
    ps3_cond_init(&cv->c);
    cv->gen = 0;
}
static inline ps3_condvar* ps3_cv(CONDITION_VARIABLE* c)
{ return (ps3_condvar*)ps3_lazy_obj((void**)c, sizeof(ps3_condvar), ps3__cv_init); }

static inline void InitializeConditionVariable(CONDITION_VARIABLE* c) { *c = NULL; }
static inline void WakeConditionVariable(CONDITION_VARIABLE* c)
{
    ps3_condvar* cv = ps3_cv(c);
    if (!cv) return;
    pthread_mutex_lock(&cv->m);
    cv->gen++;
    pthread_cond_signal(&cv->c);
    pthread_mutex_unlock(&cv->m);
}
static inline void WakeAllConditionVariable(CONDITION_VARIABLE* c)
{
    ps3_condvar* cv = ps3_cv(c);
    if (!cv) return;
    pthread_mutex_lock(&cv->m);
    cv->gen++;
    pthread_cond_broadcast(&cv->c);
    pthread_mutex_unlock(&cv->m);
}

static inline BOOL SleepConditionVariableSRW(CONDITION_VARIABLE* c, SRWLOCK* l, DWORD ms, ULONG flags)
{
    (void)flags;
    ps3_condvar* cv = ps3_cv(c);
    if (!cv) return FALSE;
    pthread_mutex_lock(&cv->m);
    unsigned g = cv->gen;
    ReleaseSRWLockExclusive(l);
    int rc = 0;
    if (ms == INFINITE) {
        while (cv->gen == g && rc == 0) rc = pthread_cond_wait(&cv->c, &cv->m);
    } else {
        struct timespec ts = ps3_wait_deadline_ns((unsigned long long)ms * 1000000ull);
        while (cv->gen == g && rc == 0) rc = pthread_cond_timedwait(&cv->c, &cv->m, &ts);
    }
    BOOL woke = (cv->gen != g);
    pthread_mutex_unlock(&cv->m);
    AcquireSRWLockExclusive(l);
    return woke;
}

static inline unsigned long long ps3__mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec;
}
static inline ULONGLONG GetTickCount64(void) { return ps3__mono_ns() / 1000000ull; }
static inline DWORD     GetTickCount(void)   { return (DWORD)(ps3__mono_ns() / 1000000ull); }
static inline BOOL QueryPerformanceFrequency(LARGE_INTEGER* f) { f->QuadPart = 1000000000LL; return TRUE; }
static inline BOOL QueryPerformanceCounter  (LARGE_INTEGER* c) { c->QuadPart = (LONGLONG)ps3__mono_ns(); return TRUE; }

static inline void Sleep(DWORD ms)
{
    if (ms == 0) { sched_yield(); return; }
    struct timespec d = { (time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L };
    nanosleep(&d, NULL);
}
static inline BOOL  SwitchToThread(void)              { sched_yield(); return TRUE; }

static inline DWORD  GetCurrentThreadId(void) { return (DWORD)syscall(SYS_gettid); }
static inline HANDLE GetCurrentThread(void)   { return (HANDLE)(intptr_t)-2; }

typedef DWORD (*PS3_THREAD_FN)(LPVOID);
typedef PS3_THREAD_FN LPTHREAD_START_ROUTINE;

HANDLE CreateEventA(void* sa, BOOL manual_reset, BOOL initial_state, LPCSTR name);
BOOL   SetEvent(HANDLE h);

HANDLE CreateThread(void* sa, SIZE_T stack, PS3_THREAD_FN fn, LPVOID arg,
                    DWORD flags, DWORD* out_tid);
uintptr_t _beginthreadex(void* sa, unsigned stack, unsigned (*fn)(void*),
                         void* arg, unsigned flags, unsigned* out_tid);

#define INVALID_FILE_ATTRIBUTES  ((DWORD)0xFFFFFFFFu)
#define FILE_ATTRIBUTE_DIRECTORY 0x00000010u
#define FILE_ATTRIBUTE_NORMAL    0x00000080u
DWORD  GetFileAttributesA(const char* path);
BOOL   SetThreadPriority(HANDLE h, int priority);
LONG   SetThreadDescription(HANDLE h, PCWSTR description);

DWORD  WaitForSingleObject(HANDLE h, DWORD ms);
DWORD  WaitForMultipleObjects(DWORD count, const HANDLE* handles, BOOL wait_all, DWORD ms);
BOOL   CloseHandle(HANDLE h);

BOOL   WaitOnAddress(volatile VOID* address, PVOID compare, SIZE_T size, DWORD ms);
void   WakeByAddressSingle(PVOID address);
void   WakeByAddressAll(PVOID address);

#ifdef __cplusplus
}
#endif

#endif
#endif
