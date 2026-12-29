// cpu.cpp -- dynarmic wrapper: per-thread JITs, host-call stubs, guest calls. See cpu.h.
#include "cpu.h"
void glog(const char *fmt, ...);   // libc.cpp

#ifdef _WIN32
#include <windows.h>
#endif
#include <atomic>
#include <map>
#include <vector>
#include <algorithm>
#include <thread>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>

#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/A64/config.h"
#include "dynarmic/interface/exclusive_monitor.h"

using namespace Dynarmic;

int g_trace = 0;

// ---- host function table + stubs -------------------------------------------------------------
static const u32 RET_MAGIC = 0xFFFF;      // SVC number that ends call_guest()
static const u32 MAX_HOST = 0xFFF0;
static HostFn host_fns[MAX_HOST];
static const char *host_names[MAX_HOST];
static u32 host_count = 1;                // 0 unused
static u32 *stub_area;                    // 2 words per host function + the return stub
static u64 ret_stub;
static std::mutex reg_mutex;

static inline u32 svc(u32 n) { return 0xD4000001u | (n << 5); }
static const u32 RET = 0xD65F03C0u;

u64 cpu_register_host(const char *name, HostFn fn) {
    std::lock_guard<std::mutex> lk(reg_mutex);
    if (host_count >= MAX_HOST) { glog("too many host functions\n"); abort(); }
    u32 n = host_count++;
    host_fns[n] = fn;
    host_names[n] = name;
    stub_area[n * 2] = svc(n);
    stub_area[n * 2 + 1] = RET;
    return gptr(&stub_area[n * 2]);
}
const char *cpu_host_name(u32 i) { return i < host_count ? host_names[i] : "?"; }

// ---- per-thread state -------------------------------------------------------------------------
static const size_t MAX_CPUS = 512;            // processor ids for the exclusive monitor
static ExclusiveMonitor *g_monitor;
static std::atomic<u32> next_cpu_id{0};

struct Callbacks;
struct JitSlot {
    std::unique_ptr<Callbacks> cb;
    std::unique_ptr<A64::Jit> jit;
};

struct GuestThread {
    std::vector<JitSlot> jits;  // index = nesting depth
    int depth = -1;             // JIT currently inside Run(), -1 = none
    u64 tpidr = 0;
    u64 stack_base = 0, stack_top = 0;
    u64 id = 0;
    std::vector<u8> tls_block;
    bool exiting = false;      // pthread_exit called: unwind all call_guest levels
    std::atomic<A64::Jit *> running{nullptr};   // the JIT inside Run() now (TSTO_PROF)
    std::atomic<bool> prof_req{false};
};

// ---- TSTO_PROF=1: a sampling profiler for the game's main thread ----
// A host thread asks the main thread's running JIT to halt ~200 times a second; the run loop
// records the guest PC and LR and goes on. Every 10 s the log gets the most frequent ones
// ("[prof]"), as library offsets (look them up in the disassembly).
static std::atomic<GuestThread *> g_prof_thread{nullptr};
static std::thread::id g_main_id;
static std::mutex g_prof_mu;
static std::map<u64, int> g_prof_pc, g_prof_lr;
static bool prof_on() { static const bool on = getenv("TSTO_PROF") != nullptr; return on; }
const char *sym_for_addr(u64 a, u64 *off);  // elf.cpp
static void prof_dump() {
    std::vector<std::pair<int, u64>> pcs, lrs;
    int total = 0;
    {
        std::lock_guard<std::mutex> l(g_prof_mu);
        for (auto &e : g_prof_pc) { pcs.push_back({e.second, e.first}); total += e.second; }
        for (auto &e : g_prof_lr) lrs.push_back({e.second, e.first});
        g_prof_pc.clear(); g_prof_lr.clear();
    }
    if (!total) return;
    std::sort(pcs.rbegin(), pcs.rend()); std::sort(lrs.rbegin(), lrs.rend());
    glog("[prof] %d samples\n", total);
    for (size_t i = 0; i < pcs.size() && i < 12; i++) { u64 o = 0; const char *n = sym_for_addr(pcs[i].second, &o); glog("[prof]   pc %5.1f%% %llx %s+%llx\n", 100.0 * pcs[i].first / total, (unsigned long long)pcs[i].second, n ? n : "?", (unsigned long long)o); }
    for (size_t i = 0; i < lrs.size() && i < 12; i++) { u64 o = 0; const char *n = sym_for_addr(lrs[i].second, &o); glog("[prof]   lr %5.1f%% %llx %s+%llx\n", 100.0 * lrs[i].first / total, (unsigned long long)lrs[i].second, n ? n : "?", (unsigned long long)o); }
}
static void prof_start() {
    static std::once_flag once;
    std::call_once(once, [] {
        std::thread([] {
            auto last = std::chrono::steady_clock::now();
            for (;;) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                if (GuestThread *t = g_prof_thread.load())
                    if (A64::Jit *j = t->running.load()) { t->prof_req = true; j->HaltExecution(); }
                if (std::chrono::steady_clock::now() - last > std::chrono::seconds(10)) { last = std::chrono::steady_clock::now(); prof_dump(); }
            }
        }).detach();
    });
}


static thread_local GuestThread *cur_thread;
static std::atomic<u64> next_tid{1000};
bool cpu_thread_exiting() { return cur_thread && cur_thread->exiting; }
void cpu_set_exiting() { if (cur_thread) cur_thread->exiting = true; }

struct Callbacks final : A64::UserCallbacks {
    GuestThread *t;
    int depth;
    A64::Jit *jit = nullptr;
    bool returned = false;

    void check(u64 a, const char *what) {
        if (a >= 0x10000 && a < 0x800000000000ull) return;
        glog("[cpu] bad %s at address %llx\n", what, (unsigned long long)a);
        Ctx c{t, depth};
        cpu_dump(c, "bad memory access");
        abort();
    }
    template <typename T> T rdm(u64 a) { check(a, "read"); T v; memcpy(&v, (void *)a, sizeof v); return v; }
    template <typename T> void wrm(u64 a, T v) { check(a, "write"); memcpy((void *)a, &v, sizeof v); }

    std::optional<u32> MemoryReadCode(u64 a) override { return rdm<u32>(a); }
    u8 MemoryRead8(u64 a) override { return rdm<u8>(a); }
    u16 MemoryRead16(u64 a) override { return rdm<u16>(a); }
    u32 MemoryRead32(u64 a) override { return rdm<u32>(a); }
    u64 MemoryRead64(u64 a) override { return rdm<u64>(a); }
    A64::Vector MemoryRead128(u64 a) override { check(a, "read"); A64::Vector v; memcpy(v.data(), (void *)a, 16); return v; }
    void MemoryWrite8(u64 a, u8 v) override { wrm(a, v); }
    void MemoryWrite16(u64 a, u16 v) override { wrm(a, v); }
    void MemoryWrite32(u64 a, u32 v) override { wrm(a, v); }
    void MemoryWrite64(u64 a, u64 v) override { wrm(a, v); }
    void MemoryWrite128(u64 a, A64::Vector v) override { check(a, "write"); memcpy((void *)a, v.data(), 16); }
    template <typename T> bool cas(u64 a, T v, T e) {
        return __atomic_compare_exchange_n((T *)a, &e, v, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    }
    bool MemoryWriteExclusive8(u64 a, u8 v, u8 e) override { return cas(a, v, e); }
    bool MemoryWriteExclusive16(u64 a, u16 v, u16 e) override { return cas(a, v, e); }
    bool MemoryWriteExclusive32(u64 a, u32 v, u32 e) override { return cas(a, v, e); }
    bool MemoryWriteExclusive64(u64 a, u64 v, u64 e) override { return cas(a, v, e); }
    bool MemoryWriteExclusive128(u64 a, A64::Vector v, A64::Vector e) override {
        unsigned __int128 vv, ee;
        memcpy(&vv, v.data(), 16); memcpy(&ee, e.data(), 16);
        return __atomic_compare_exchange_n((unsigned __int128 *)a, &ee, vv, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    }

    void InterpreterFallback(u64 pc, size_t n) override {
        glog("[cpu] interpreter fallback at %llx (%zu instructions) -- not supported\n",
                (unsigned long long)pc, n);
        Ctx c{t, depth};
        cpu_dump(c, "interpreter fallback");
        abort();
    }
    void CallSVC(u32 n) override;
    void ExceptionRaised(u64 pc, A64::Exception e) override {
        if (e == A64::Exception::Yield || e == A64::Exception::WaitForEvent ||
            e == A64::Exception::SendEvent || e == A64::Exception::SendEventLocal ||
            e == A64::Exception::WaitForInterrupt)
            return;
        glog("[cpu] exception %d at %llx\n", (int)e, (unsigned long long)pc);
        Ctx c{t, depth};
        cpu_dump(c, "exception");
        abort();
    }
    void AddTicks(u64) override {}
    u64 GetTicksRemaining() override { return ~0ull >> 2; }
    u64 GetCNTPCT() override {
        using namespace std::chrono;
        // 19.2 MHz, like most phones
        return (u64)(duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count() * 192 / 10000);
    }
};

static A64::Jit *jit_at(GuestThread *t, int depth) {
    while ((int)t->jits.size() <= depth) {
        JitSlot s;
        s.cb = std::make_unique<Callbacks>();
        s.cb->t = t;
        s.cb->depth = (int)t->jits.size();
        A64::UserConfig cfg;
        cfg.callbacks = s.cb.get();
        cfg.processor_id = next_cpu_id++ % MAX_CPUS;
        cfg.global_monitor = g_monitor;
        cfg.fastmem_pointer = (uintptr_t)0;
        cfg.fastmem_address_space_bits = 64;
        cfg.silently_mirror_fastmem = false;
        cfg.fastmem_exclusive_access = true;
        cfg.tpidr_el0 = &t->tpidr;
        cfg.tpidrro_el0 = &t->tpidr;
        cfg.enable_cycle_counting = false;
        cfg.wall_clock_cntpct = true;
        cfg.cntfrq_el0 = 19200000;
        cfg.dczid_el0 = 4;          // DC ZVA block = 64 bytes
        cfg.ctr_el0 = 0x8444c004;
        cfg.define_unpredictable_behaviour = true;
        cfg.code_cache_size = (s.cb->depth == 0) ? (512u << 20) : (64u << 20);
        s.jit = std::make_unique<A64::Jit>(cfg);
        s.cb->jit = s.jit.get();
        t->jits.push_back(std::move(s));
    }
    return t->jits[depth].jit.get();
}

static inline A64::Jit *J(const Ctx *c) { return c->t->jits[c->depth].jit.get(); }

u64 Ctx::x(int i) const { return J(this)->GetRegister(i); }
void Ctx::set_x(int i, u64 v) { J(this)->SetRegister(i, v); }
double Ctx::d(int i) const { auto v = J(this)->GetVector(i); double r; memcpy(&r, &v[0], 8); return r; }
float Ctx::s(int i) const { auto v = J(this)->GetVector(i); float r; memcpy(&r, &v[0], 4); return r; }
void Ctx::set_d(int i, double v) { A64::Vector vec{0, 0}; memcpy(&vec[0], &v, 8); J(this)->SetVector(i, vec); }
void Ctx::set_s(int i, float v) { A64::Vector vec{0, 0}; memcpy(&vec[0], &v, 4); J(this)->SetVector(i, vec); }
u64 Ctx::sp() const { return J(this)->GetSP(); }
void Ctx::set_sp(u64 v) { J(this)->SetSP(v); }
u64 Ctx::pc() const { return J(this)->GetPC(); }
void Ctx::set_pc(u64 v) { J(this)->SetPC(v); }
void Ctx::get_v(int i, u64 out[2]) const { auto v = J(this)->GetVector(i); out[0] = v[0]; out[1] = v[1]; }
void Ctx::set_v(int i, const u64 in[2]) { J(this)->SetVector(i, A64::Vector{in[0], in[1]}); }

u64 ArgReader::next_int() {
    if (gr < 8) return c->x(gr++);
    u64 v = rd<u64>(stack);
    stack += 8;
    return v;
}
double ArgReader::next_double() {
    if (vr < 8) return c->d(vr++);
    double v = rd<double>(stack);
    stack += 8;
    return v;
}

VaListReader::VaListReader(u64 va) {
    stack = rd<u64>(va);
    gr_top = rd<u64>(va + 8);
    vr_top = rd<u64>(va + 16);
    gr_offs = rd<i32>(va + 24);
    vr_offs = rd<i32>(va + 28);
}
u64 VaListReader::next_int() {
    if (gr_offs < 0) {
        u64 v = rd<u64>(gr_top + (i64)gr_offs);
        gr_offs += 8;
        return v;
    }
    u64 v = rd<u64>(stack);
    stack += 8;
    return v;
}
double VaListReader::next_double() {
    if (vr_offs < 0) {
        double v = rd<double>(vr_top + (i64)vr_offs);
        vr_offs += 16;
        return v;
    }
    double v = rd<double>(stack);
    stack += 8;
    return v;
}

void Callbacks::CallSVC(u32 n) {
    if (n == RET_MAGIC) {
        returned = true;
        jit->HaltExecution();
        return;
    }
    Ctx c{t, depth, n};
    if (n == 0 || n >= host_count) {
        glog("[cpu] bad SVC %u\n", n);
        cpu_dump(c, "bad svc");
        abort();
    }
    if (g_trace) glog("[t%llu] %s(%llx, %llx, %llx) lr=%llx\n", (unsigned long long)t->id, host_names[n],
                         (unsigned long long)c.x(0), (unsigned long long)c.x(1), (unsigned long long)c.x(2),
                         (unsigned long long)c.x(30));
    // TSTO_NULL_CHECK (debug): show where a str*/mem* function gets a null first argument
    static const bool null_check = getenv("TSTO_NULL_CHECK") != nullptr;
    if (null_check && c.x(0) == 0 && (!strncmp(host_names[n], "str", 3) || !strncmp(host_names[n], "mem", 3))) {
        glog("[cpu] %s(NULL, ...)\n", host_names[n]);
        cpu_dump(c, "null string argument");
    }
    host_fns[n](c);
    if (t->exiting) jit->HaltExecution();
}

void cpu_init() {
    g_main_id = std::this_thread::get_id();
    g_monitor = new ExclusiveMonitor(MAX_CPUS);
    stub_area = (u32 *)calloc(MAX_HOST + 2, 8);
    stub_area[0] = svc(RET_MAGIC);
    stub_area[1] = RET;
    ret_stub = gptr(&stub_area[0]);
}

// what the calling host thread is, for crash reports. A Windows TLS slot, not thread_local:
// MinGW frees thread_local storage first when a thread ends, and that is where crashes showed up.
#ifdef _WIN32
static DWORD role_slot = TlsAlloc();
void cpu_set_role(const char *role) { TlsSetValue(role_slot, (void *)role); }
const char *cpu_role() { const char *r = (const char *)TlsGetValue(role_slot); return r ? r : "host thread"; }
#else
static thread_local const char *role_ptr;
void cpu_set_role(const char *role) { role_ptr = role; }
const char *cpu_role() { return role_ptr ? role_ptr : "host thread"; }
#endif

// Guest stacks: on Windows from VirtualAlloc with 64 KB of no-access pages below, so a stack
// overflow faults at once (with the game's state) instead of overwriting the heap.
static const size_t kStackGuard = 64 << 10;
static u8 *stack_alloc(size_t n) {
#ifdef _WIN32
    u8 *p = (u8 *)VirtualAlloc(nullptr, n + kStackGuard, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!p) return nullptr;
    DWORD old;
    VirtualProtect(p, kStackGuard, PAGE_NOACCESS, &old);
    return p + kStackGuard;
#else
    return (u8 *)malloc(n);
#endif
}
static void stack_free(u64 base) {
#ifdef _WIN32
    VirtualFree((u8 *)base - kStackGuard, 0, MEM_RELEASE);
#else
    free((void *)base);
#endif
}

GuestThread *cpu_thread_init(size_t stack_size) {
    GuestThread *t = new GuestThread;
    u8 *stk = stack_alloc(stack_size);
    t->stack_base = gptr(stk);
    t->stack_top = (gptr(stk) + stack_size) & ~15ull;
    t->tls_block.assign(4096, 0);
    t->tpidr = gptr(t->tls_block.data()) + 1024;  // bionic reads small slots below/above
    t->id = next_tid++;
    cur_thread = t;
    char *role = (char *)malloc(48);   // kept: read by crash reports until the thread is gone
    snprintf(role, 48, "guest thread %llu", (unsigned long long)t->id);
    cpu_set_role(role);
    return t;
}

void cpu_thread_exit() {
    GuestThread *t = cur_thread;
    if (!t) return;
    cur_thread = nullptr;
    // JITs are freed with the thread; stack memory too.
    u64 tid = t->id;
    stack_free(t->stack_base);
    delete t;
    char *role = (char *)malloc(48);
    snprintf(role, 48, "guest thread %llu (ended)", (unsigned long long)tid);
    cpu_set_role(role);
}

GuestThread *cpu_current() { return cur_thread; }
u64 cpu_thread_id() { return cur_thread ? cur_thread->id : 0; }

u64 call_guest_fp(u64 fn, const std::vector<u64> &iargs, const std::vector<u64> &fargs, u64 *fret) {
    GuestThread *t = cur_thread;
    if (!t) t = cpu_thread_init();
    int outer = t->depth;
    int d = outer + 1;
    A64::Jit *jit = jit_at(t, d);
    u64 sp;
    if (outer >= 0) {
        sp = (t->jits[outer].jit->GetSP() - 512) & ~15ull;   // below the caller's frame
    } else {
        sp = t->stack_top;
    }
    std::array<u64, 31> regs{};
    jit->SetRegisters(regs);
    for (size_t i = 0; i < iargs.size() && i < 8; i++) jit->SetRegister(i, iargs[i]);
    // more than 8 integer args go on the stack
    if (iargs.size() > 8) {
        size_t extra = iargs.size() - 8;
        sp -= ((extra * 8) + 15) & ~15ull;
        for (size_t i = 0; i < extra; i++) wr<u64>(sp + i * 8, iargs[8 + i]);
    }
    for (size_t i = 0; i < fargs.size() && i < 8; i++) {
        jit->SetVector(i, A64::Vector{fargs[i], 0});
    }
    jit->SetRegister(30, ret_stub);
    jit->SetRegister(29, 0);
    jit->SetSP(sp);
    jit->SetPC(fn);
    jit->SetPstate(0);
    jit->SetFpcr(0);
    Callbacks *cb = t->jits[d].cb.get();
    cb->returned = false;
    t->depth = d;
    if (prof_on() && !g_prof_thread.load() && std::this_thread::get_id() == g_main_id) { g_prof_thread = t; prof_start(); }
    while (!cb->returned && !t->exiting) {
        A64::Jit *prev = t->running.exchange(jit);
        jit->Run();
        t->running = prev;
        if (t->prof_req.exchange(false) && !cb->returned) {
            std::lock_guard<std::mutex> l(g_prof_mu);
            g_prof_pc[jit->GetPC()]++;
            g_prof_lr[jit->GetRegister(30)]++;
        }
    }
    t->depth = outer;
    if (fret) *fret = jit->GetVector(0)[0];
    return jit->GetRegister(0);
}

u64 call_guest(u64 fn, const std::vector<u64> &args) { return call_guest_fp(fn, args, {}); }

void cpu_invalidate(u64 addr, size_t len) {
    GuestThread *t = cur_thread;
    if (!t) return;
    for (auto &s : t->jits) s.jit->InvalidateCacheRange(addr, len);
}

const char *sym_for_addr(u64 a, u64 *off);  // elf.cpp

// for crash reports: the guest state of the calling thread, if it is inside the game's code
bool cpu_dump_current(const char *why) {
    GuestThread *t = cur_thread;
    if (!t || t->depth < 0 || t->depth >= (int)t->jits.size()) return false;
    Ctx c{t, t->depth};
    cpu_dump(c, why);
    return true;
}
void cpu_dump(const Ctx &c, const char *why) {
    glog("---- guest state (%s), thread %llu depth %d ----\n", why, (unsigned long long)c.t->id, c.depth);
    u64 off;
    const char *s = sym_for_addr(c.pc(), &off);
    glog("pc %016llx %s+%llx\n", (unsigned long long)c.pc(), s ? s : "?", (unsigned long long)off);
    for (int i = 0; i < 31; i++) {
        glog("x%-2d %016llx%s", i, (unsigned long long)c.x(i), (i % 4 == 3) ? "\n" : "  ");
    }
    glog("sp  %016llx\n", (unsigned long long)c.sp());
    s = sym_for_addr(c.x(30), &off);
    glog("lr  %s+%llx\n", s ? s : "?", (unsigned long long)off);
    u64 fp = c.x(29);
    for (int i = 0; i < 24 && fp > 0x1000 && (fp & 7) == 0; i++) {
        u64 ra = rd<u64>(fp + 8);
        s = sym_for_addr(ra, &off);
        glog("  #%d %016llx %s+%llx\n", i, (unsigned long long)ra, s ? s : "?", (unsigned long long)off);
        u64 nfp = rd<u64>(fp);
        if (nfp <= fp) break;
        fp = nfp;
    }
}

// ---- debug hooks -------------------------------------------------------------------------------
#include <map>
struct Hook { HookFn fn; u64 tramp; };
static std::map<u64, Hook> hooks;
static std::map<u32, u64> hook_by_svc;
static void hook_entry(Ctx &c) {
    u64 addr = hook_by_svc[c.svc];
    hooks[addr].fn(c, addr);
}
void cpu_add_hook(u64 addr, HookFn fn) {
    // trampoline: original instruction; LDR x17, #8; BR x17; .quad addr+4
    u32 *t = (u32 *)calloc(1, 32);
    t[0] = rd<u32>(addr);
    t[1] = 0x58000051;      // ldr x17, #8
    t[2] = 0xD61F0220;      // br x17
    u64 back = addr + 4;
    memcpy(&t[3], &back, 8);
    char *name = (char *)malloc(32);
    snprintf(name, 32, "hook@%llx", (unsigned long long)addr);
    u64 stub = cpu_register_host(name, hook_entry);
    u32 n = rd<u32>(stub) >> 5 & 0xFFFF;
    hook_by_svc[n] = addr;
    hooks[addr] = Hook{fn, gptr(t)};
    // the hooked instruction becomes "SVC #n"; the SVC handler leaves PC = addr + 4 by default,
    // so the callback must set PC (cpu_hook_continue or its own choice)
    wr<u32>(addr, svc(n));
}
void cpu_hook_continue(Ctx &c, u64 addr) { c.set_pc(hooks[addr].tramp); }
