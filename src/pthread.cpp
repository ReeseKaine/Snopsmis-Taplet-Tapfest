// pthread.cpp -- threads, mutexes, condition variables, rwlocks, once, thread keys.
// The game's pthread objects keep bionic's sizes; their first 8 bytes hold a pointer to our
// host object, created on first use (bionic's static initialisers are zero, or 0x4000 for a
// recursive mutex).
#include "host.h"
#include "calendar.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <shared_mutex>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif
#include <vector>

// The host thread is always detached at once; pthread_join waits on `done` instead. (Before:
// a std::thread kept here and moved in after the thread had started; a thread that detached
// itself straight away could read it half-written, and winpthreads then freed the thread's
// record twice: heap corruption when worker threads ended, on Windows.)
struct HThread {
    u64 result = 0;
    std::atomic<bool> detached{false};
    u64 start = 0, arg = 0, stack = 0;
    std::mutex m;
    std::condition_variable cv;
    bool done = false;
    std::vector<u64> keys;   // pthread_getspecific values (not a thread_local: see me())
};
static thread_local HThread *self_thread;
static HThread main_thread;

// Every host thread gets its own record, made the first time it is needed (the main thread uses
// main_thread). No thread_local here has a destructor: on MinGW those run from a list kept in
// emutls storage that can already be freed when a detached thread ends (heap corruption, seen as
// crashes in libstdc++'s thread-exit "run" on Windows worker threads).
static std::atomic<bool> main_claimed{false};
static HThread *me() {
    if (!self_thread) self_thread = new HThread;
    return self_thread;
}
static u64 self_id() { return gptr(me()); }

// ---- mutex -----------------------------------------------------------------------------------
struct HMutex {
    std::mutex m;
    bool recursive = false;
    std::atomic<u64> owner{0};
    int count = 0;
    void lock() {
        u64 me = self_id();
        if (recursive && owner.load() == me) { count++; return; }
        m.lock();
        owner = me;
        count = 1;
    }
    bool try_lock() {
        u64 me = self_id();
        if (recursive && owner.load() == me) { count++; return true; }
        if (!m.try_lock()) return false;
        owner = me;
        count = 1;
        return true;
    }
    void unlock() {
        if (recursive && --count > 0) return;
        count = 0;
        owner = 0;
        m.unlock();
    }
};

template <typename T> static T *lazy(u64 addr, T *(*make)(u64 initial)) {
    std::atomic<u64> *slot = (std::atomic<u64> *)addr;
    u64 v = slot->load(std::memory_order_acquire);
    if (v > 0x10000) return (T *)v;
    T *o = make(v);
    u64 expected = v;
    if (slot->compare_exchange_strong(expected, gptr(o))) return o;
    delete o;
    return (T *)expected;
}
static HMutex *make_mutex(u64 init) { HMutex *m = new HMutex; m->recursive = ((u32)init & 0xC000) == 0x4000; return m; }
static HMutex *MX(u64 a) { return lazy<HMutex>(a, make_mutex); }

static int g_mutex_init(u64 m, u64 attr) {
    HMutex *h = new HMutex;
    h->recursive = attr && (rd<u32>(attr) & 3) == 1;   // PTHREAD_MUTEX_RECURSIVE = 1
    memset((void *)m, 0, 40);
    wr<u64>(m, gptr(h));
    return 0;
}
static int g_mutex_destroy(u64 m) {
    u64 v = rd<u64>(m);
    if (v > 0x10000) delete (HMutex *)v;
    memset((void *)m, 0, 40);
    return 0;
}
static int g_mutex_lock(u64 m) { MX(m)->lock(); return 0; }
static int g_mutex_trylock(u64 m) { return MX(m)->try_lock() ? 0 : EBUSY; }
static int g_mutex_unlock(u64 m) { MX(m)->unlock(); return 0; }
static int g_mutexattr_init(u64 a) { wr<u64>(a, 0); return 0; }
static int g_mutexattr_destroy(u64) { return 0; }
static int g_mutexattr_settype(u64 a, int type) { wr<u32>(a, (u32)type); return 0; }

// ---- condition variables ----------------------------------------------------------------------
struct HCond { std::condition_variable_any cv; };
static HCond *make_cond(u64) { return new HCond; }
static HCond *CV(u64 a) { return lazy<HCond>(a, make_cond); }
static int g_cond_init(u64 c, u64) { memset((void *)c, 0, 48); wr<u64>(c, gptr(new HCond)); return 0; }
static int g_cond_destroy(u64 c) { u64 v = rd<u64>(c); if (v > 0x10000) delete (HCond *)v; memset((void *)c, 0, 48); return 0; }
static int g_cond_signal(u64 c) { CV(c)->cv.notify_one(); return 0; }
static int g_cond_broadcast(u64 c) { CV(c)->cv.notify_all(); return 0; }
static int g_cond_wait(u64 c, u64 m) {
    HMutex *h = MX(m);
    int saved = h->count;
    h->count = 1;
    CV(c)->cv.wait(*h);
    h->count = saved;
    return 0;
}
static int g_cond_timedwait(u64 c, u64 m, u64 ts) {
    using namespace std::chrono;
    HMutex *h = MX(m);
    // the deadline is in the town's time (calendar.h); wait on the real clock
    auto until = system_clock::time_point(duration_cast<system_clock::duration>(seconds(rd<i64>(ts)) + nanoseconds(rd<i64>(ts + 8)) + milliseconds(calendar_offset_ms())));
    int saved = h->count;
    h->count = 1;
    auto r = CV(c)->cv.wait_until(*h, until);
    h->count = saved;
    return r == std::cv_status::timeout ? B_ETIMEDOUT : 0;
}

// ---- rwlocks ----------------------------------------------------------------------------------
struct HRw { std::shared_mutex m; std::atomic<u64> writer{0}; };
static HRw *make_rw(u64) { return new HRw; }
static HRw *RW(u64 a) { return lazy<HRw>(a, make_rw); }
static int g_rw_init(u64 r, u64) { memset((void *)r, 0, 56); wr<u64>(r, gptr(new HRw)); return 0; }
static int g_rw_destroy(u64 r) { u64 v = rd<u64>(r); if (v > 0x10000) delete (HRw *)v; memset((void *)r, 0, 56); return 0; }
static int g_rw_rdlock(u64 r) { RW(r)->m.lock_shared(); return 0; }
static int g_rw_wrlock(u64 r) { HRw *h = RW(r); h->m.lock(); h->writer = self_id(); return 0; }
static int g_rw_unlock(u64 r) {
    HRw *h = RW(r);
    if (h->writer.load() == self_id()) { h->writer = 0; h->m.unlock(); }
    else h->m.unlock_shared();
    return 0;
}

// ---- once --------------------------------------------------------------------------------------
static int g_once(u64 once, u64 fn) {
    std::atomic<i32> *s = (std::atomic<i32> *)once;
    i32 expected = 0;
    if (s->compare_exchange_strong(expected, 1)) {
        call_guest(fn);
        s->store(2);
        return 0;
    }
    while (s->load() != 2) std::this_thread::yield();
    return 0;
}

// ---- thread keys ------------------------------------------------------------------------------
static const int MAX_KEYS = 1024;
static std::mutex key_mutex;
static u64 key_dtor[MAX_KEYS];
static bool key_used[MAX_KEYS];
static int g_key_create(u64 out, u64 dtor) {
    std::lock_guard<std::mutex> lk(key_mutex);
    for (int i = 1; i < MAX_KEYS; i++)
        if (!key_used[i]) { key_used[i] = true; key_dtor[i] = dtor; wr<u32>(out, (u32)i); return 0; }
    return EAGAIN;
}
static int g_key_delete(u32 k) { std::lock_guard<std::mutex> lk(key_mutex); if (k < MAX_KEYS) key_used[k] = false; return 0; }
static u64 g_getspecific(u32 k) { auto &kv = me()->keys; return k < kv.size() ? kv[k] : 0; }
static int g_setspecific(u32 k, u64 v) {
    if (k >= MAX_KEYS) return EINVAL;
    auto &kv = me()->keys;
    if (kv.size() <= k) kv.resize(k + 1, 0);
    kv[k] = v;
    return 0;
}
static void run_key_dtors() {
    for (int round = 0; round < 4; round++) {
        bool any = false;
        auto &kv = me()->keys;
        for (size_t k = 1; k < kv.size(); k++) {
            u64 v = kv[k];
            if (!v || !key_used[k] || !key_dtor[k]) continue;
            kv[k] = 0;
            call_guest(key_dtor[k], {v});
            any = true;
        }
        if (!any) break;
    }
}

// ---- threads ----------------------------------------------------------------------------------
// bionic pthread_attr_t: u32 flags; void *stack_base; size_t stack_size; size_t guard_size;
//                        i32 sched_policy; i32 sched_priority; ...
static int g_attr_init(u64 a) { memset((void *)a, 0, 56); wr<u64>(a + 16, 1u << 20); wr<u64>(a + 24, 4096); return 0; }
static int g_attr_destroy(u64) { return 0; }
static int g_attr_setdetachstate(u64 a, int st) { u32 f = rd<u32>(a); wr<u32>(a, st == 1 ? (f | 1) : (f & ~1u)); return 0; }
static int g_attr_zero(u64, u64) { return 0; }

const char *sym_for_addr(u64 a, u64 *off);   // elf.cpp
static unsigned long host_thread_id() {
#ifdef _WIN32
    return (unsigned long)GetCurrentThreadId();
#else
    return (unsigned long)gettid();
#endif
}
static void thread_main(HThread *h) {
    self_thread = h;
    GuestThread *gt = cpu_thread_init(h->stack);
    {
        u64 off = 0;
        const char *s = sym_for_addr(h->start, &off);
        glog("[thread] guest %llu start (host %lu): %s+%llx\n", (unsigned long long)cpu_thread_id(), host_thread_id(), s ? s : "?", (unsigned long long)off);
    }
    (void)gt;
    u64 r = call_guest(h->start, {h->arg});
    if (!cpu_thread_exiting()) h->result = r;
    run_key_dtors();
    glog("[thread] guest %llu end\n", (unsigned long long)cpu_thread_id());
    cpu_thread_exit();
    std::lock_guard<std::mutex> lk(h->m);
    h->done = true;
    h->cv.notify_all();
}
static int g_create(u64 out, u64 attr, u64 start, u64 arg) {
    HThread *h = new HThread;
    h->start = start;
    h->arg = arg;
    h->stack = 1u << 20;
    if (attr) {
        u64 ss = rd<u64>(attr + 16);
        if (ss >= (64u << 10)) h->stack = ss;
        h->detached = rd<u32>(attr) & 1;
    }
    if (h->stack < (512u << 10)) h->stack = 512u << 10;
    wr<u64>(out, gptr(h));
    std::thread(thread_main, h).detach();
    return 0;
}
static int g_join(u64 t, u64 ret) {
    HThread *h = (HThread *)t;
    std::unique_lock<std::mutex> lk(h->m);
    h->cv.wait(lk, [h] { return h->done; });
    if (ret) wr<u64>(ret, h->result);
    return 0;
}
static int g_detach(u64 t) { ((HThread *)t)->detached = true; return 0; }
static u64 g_self() { return self_id(); }
static int g_equal(u64 a, u64 b) { return a == b; }
static int g_kill(u64, int) { return 0; }
static void h_exit(Ctx &c) {
    me()->result = c.x(0);
    cpu_set_exiting();
}
static int g_sched_yield() { std::this_thread::yield(); return 0; }
static int g_sched_prio_min(int) { return 0; }

void register_pthread() {
    self_thread = &main_thread;   // called on the main thread at start-up
    main_claimed = true;
    HOSTF("pthread_mutex_init", g_mutex_init); HOSTF("pthread_mutex_destroy", g_mutex_destroy);
    HOSTF("pthread_mutex_lock", g_mutex_lock); HOSTF("pthread_mutex_trylock", g_mutex_trylock);
    HOSTF("pthread_mutex_unlock", g_mutex_unlock);
    HOSTF("pthread_mutexattr_init", g_mutexattr_init); HOSTF("pthread_mutexattr_destroy", g_mutexattr_destroy);
    HOSTF("pthread_mutexattr_settype", g_mutexattr_settype);
    HOSTF("pthread_cond_init", g_cond_init); HOSTF("pthread_cond_destroy", g_cond_destroy);
    HOSTF("pthread_cond_signal", g_cond_signal); HOSTF("pthread_cond_broadcast", g_cond_broadcast);
    HOSTF("pthread_cond_wait", g_cond_wait); HOSTF("pthread_cond_timedwait", g_cond_timedwait);
    HOSTF("pthread_rwlock_init", g_rw_init); HOSTF("pthread_rwlock_destroy", g_rw_destroy);
    HOSTF("pthread_rwlock_rdlock", g_rw_rdlock); HOSTF("pthread_rwlock_wrlock", g_rw_wrlock);
    HOSTF("pthread_rwlock_unlock", g_rw_unlock);
    HOSTF("pthread_once", g_once);
    HOSTF("pthread_key_create", g_key_create); HOSTF("pthread_key_delete", g_key_delete);
    HOSTF("pthread_getspecific", g_getspecific); HOSTF("pthread_setspecific", g_setspecific);
    HOSTF("pthread_attr_init", g_attr_init); HOSTF("pthread_attr_destroy", g_attr_destroy);
    HOSTF("pthread_attr_setdetachstate", g_attr_setdetachstate);
    HOSTF("pthread_attr_setschedparam", g_attr_zero); HOSTF("pthread_attr_setschedpolicy", g_attr_zero);
    HOSTF("pthread_create", g_create); HOSTF("pthread_join", g_join); HOSTF("pthread_detach", g_detach);
    HOSTF("pthread_self", g_self); HOSTF("pthread_equal", g_equal); HOSTF("pthread_kill", g_kill);
    HOSTC("pthread_exit", h_exit);
    HOSTF("sched_yield", g_sched_yield); HOSTF("sched_get_priority_min", g_sched_prio_min);
}
