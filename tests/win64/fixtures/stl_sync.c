#include "api.h"

// Guest buffers include guard words. A C++ library may initialize the
// mutex bytes statically or ask the runtime to construct them in place.
typedef struct { u32 type, pad; u64 storage[8]; u32 owner, depth; } Mutex;
typedef struct { u64 storage[9]; } Condition;
typedef struct { long long sec; int ns; } Deadline;
typedef struct { handle token; u32 id; } Thread;
_Static_assert(sizeof(Mutex)==80 && sizeof(Condition)==72 && sizeof(Thread)==16,"Win64 ABI");

IMPORT void _Mtx_init_in_situ(Mutex*, int);
IMPORT void _Mtx_destroy_in_situ(Mutex*);
IMPORT int _Mtx_init(Mutex**, int);
IMPORT void _Mtx_destroy(Mutex*);
IMPORT int _Mtx_lock(Mutex*);
IMPORT int _Mtx_trylock(Mutex*);
IMPORT int _Mtx_timedlock(Mutex*, const Deadline*);
IMPORT int _Mtx_unlock(Mutex*);
IMPORT int _Mtx_current_owns(Mutex*);
IMPORT void _Cnd_init_in_situ(Condition*);
IMPORT void _Cnd_destroy_in_situ(Condition*);
IMPORT int _Cnd_init(Condition**);
IMPORT void _Cnd_destroy(Condition*);
IMPORT int _Cnd_wait(Condition*, Mutex*);
IMPORT int _Cnd_timedwait(Condition*, Mutex*, const Deadline*);
IMPORT int _Cnd_signal(Condition*);
IMPORT int _Cnd_broadcast(Condition*);
IMPORT void _Cnd_register_at_thread_exit(Condition*, Mutex*, int*);
IMPORT void _Cnd_unregister_at_thread_exit(Mutex*);
IMPORT void _Cnd_do_broadcast_at_thread_exit(void);
IMPORT int _Thrd_create(Thread*, int (*)(void*), void*);
IMPORT int _Thrd_join(Thread, int*);
IMPORT int _Thrd_detach(Thread);
IMPORT void _Thrd_sleep(const Deadline*);
IMPORT long long _Xtime_get_ticks(void);
IMPORT void _Smtx_lock_shared(u64*);
IMPORT void _Smtx_unlock_shared(u64*);
IMPORT int _Smtx_try_lock_exclusive(u64*);
IMPORT void _Smtx_unlock_exclusive(u64*);

#define CHECK(test) do { if (!(test)) return __LINE__; } while (0)
static struct { u64 left; Mutex m; u64 middle; Condition cv; u64 right; } storage;
static volatile unsigned phase;
static handle started;
static int broadcast, ignored;
static u64 shared;
static Deadline past;
static int signaler(void* arg) {
    Mutex* m=arg;
    CHECK(!_Mtx_current_owns(m) && _Mtx_trylock(m)==3 && _Mtx_timedlock(m,&past)==2);
    CHECK(!_Smtx_try_lock_exclusive(&shared));
    CHECK(SetEvent(started));
    CHECK(!_Mtx_lock(m) && _Mtx_current_owns(m));
    CHECK(m->owner==GetCurrentThreadId() && m->depth==1 && phase==1);
    phase=2;
    CHECK(!_Cnd_signal(&storage.cv));
    CHECK(!_Mtx_unlock(m));
    return -71;
}

static int on_exit(void* arg) {
    Mutex* m=arg;
    CHECK(!_Mtx_lock(m));
    _Cnd_register_at_thread_exit(&storage.cv,m,&ignored);
    _Cnd_unregister_at_thread_exit(m);
    _Cnd_register_at_thread_exit(&storage.cv,m,&broadcast);
    phase=3;
    return 42;
}

static int detached(void* arg) {
    CHECK(SetEvent(arg));
    return 0;
}

int entry(void) {
    Mutex* m=&storage.m;
    Condition* cv=&storage.cv;
    storage.left=storage.middle=storage.right=0x789abcde;
    _Mtx_init_in_situ(m,2);
    _Cnd_init_in_situ(cv);
    CHECK(m->type==2 && !m->depth && m->owner==0xffffffffu);
    CHECK(!_Mtx_trylock(m) && _Mtx_current_owns(m));
    CHECK(_Mtx_trylock(m)==3 && m->depth==1);
    CHECK(_Cnd_timedwait(cv,m,&past)==2 && _Mtx_current_owns(m));
    CHECK(_Xtime_get_ticks()>10000000000000000LL);
    _Thrd_sleep(&past);
    _Smtx_lock_shared(&shared);
    phase=1;
    started=CreateEventW(0,0,0,0);
    Thread worker;
    CHECK(started && !_Thrd_create(&worker,signaler,m) && worker.id!=GetCurrentThreadId());
    CHECK(WaitForSingleObject(started,5000)==0);
    _Smtx_unlock_shared(&shared);
    CHECK(_Smtx_try_lock_exclusive(&shared));
    _Smtx_unlock_exclusive(&shared);
    while (phase==1) CHECK(!_Cnd_wait(cv,m));
    CHECK(phase==2 && _Mtx_current_owns(m));
    int code;
    CHECK(!_Thrd_join(worker,&code) && code==-71);
    CHECK(!_Thrd_create(&worker,on_exit,m));
    while (!broadcast) CHECK(!_Cnd_wait(cv,m));
    CHECK(!_Thrd_join(worker,&code) && code==42 && phase==3 && !ignored);
    CHECK(!_Mtx_unlock(m) && !_Mtx_current_owns(m));
    CHECK(!_Cnd_broadcast(cv));
    _Cnd_do_broadcast_at_thread_exit();
    _Cnd_destroy_in_situ(cv);
    _Mtx_destroy_in_situ(m);
    CHECK(storage.left==0x789abcde && storage.middle==storage.left && storage.right==storage.left);

    CHECK(!_Mtx_init(&m,0x102) && m && !_Cnd_init(&cv) && cv);
    CHECK(!_Mtx_lock(m) && !_Mtx_trylock(m) && m->depth==2);
    CHECK(!_Mtx_unlock(m) && _Mtx_current_owns(m));
    CHECK(!_Mtx_unlock(m) && !_Mtx_current_owns(m));
    _Mtx_destroy(m);
    _Cnd_destroy(cv);
    static Mutex ready={.type=2,.owner=~0u};
    CHECK(!_Mtx_timedlock(&ready,&past) && !_Mtx_unlock(&ready));
    CHECK(!_Thrd_create(&worker,detached,started) && !_Thrd_detach(worker));
    CHECK(WaitForSingleObject(started,5000)==0 && CloseHandle(started));
    CHECK(!GetProcAddress(GetModuleHandleW(W("kernel32")),"_Mtx_lock"));
    return PRINT("C++ locks, conditions and thread lifecycle OK\n") ? 0 : 99;
}
