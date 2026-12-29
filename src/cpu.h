// cpu.h -- runs the game's ARM64 code on a PC through dynarmic.
//
// Memory model: guest address == host address (dynarmic fastmem with base 0). Everything the
// game allocates comes from the host heap, so pointers pass between ARM code and our C++ code
// unchanged.
//
// Guest -> host calls: every imported function gets a 8-byte stub "SVC #n; RET". dynarmic
// reports the SVC, we run host function n, which reads its arguments from X0-X7/V0-V7 (and the
// stack) and writes the result to X0/V0. The RET then returns to the ARM caller.
//
// Host -> guest calls: call_guest() sets up the arguments and a return address that points at
// a stub "SVC #RET_MAGIC". When that SVC fires, the JIT stops and call_guest() returns X0.
// A host function that is itself running inside the JIT (e.g. qsort calling a comparator) uses
// a second JIT instance, so calls can nest.
#pragma once
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <string>
#include <vector>

typedef uint64_t u64;
typedef int64_t i64;
typedef uint32_t u32;
typedef int32_t i32;
typedef uint16_t u16;
typedef uint8_t u8;
typedef int16_t i16;
typedef int8_t i8;

struct GuestThread;

// Register access for host functions called from ARM code.
struct Ctx {
    GuestThread *t;
    int depth;  // which JIT of the thread is running
    u32 svc = 0;  // host function index being called
    u64 x(int i) const;
    void set_x(int i, u64 v);
    double d(int i) const;
    float s(int i) const;
    void set_d(int i, double v);
    void set_s(int i, float v);
    u64 sp() const;
    void set_sp(u64 v);
    u64 pc() const;
    void set_pc(u64 v);
    u64 lr() const { return x(30); }
    // vector register as 2 x u64
    void get_v(int i, u64 out[2]) const;
    void set_v(int i, const u64 in[2]);
};

// Reads arguments in AAPCS64 order: integers/pointers from X0-X7 then the stack, floats from
// V0-V7 then the stack. Start after the named arguments to read variadic ones.
struct ArgReader {
    const Ctx *c;
    int gr = 0, vr = 0;
    u64 stack;
    explicit ArgReader(const Ctx &ctx, int named_gr = 0, int named_vr = 0)
        : c(&ctx), gr(named_gr), vr(named_vr), stack(ctx.sp()) {}
    u64 next_int();
    double next_double();
};

// Reads arguments from an AAPCS64 va_list (struct {stack, gr_top, vr_top, gr_offs, vr_offs}).
struct VaListReader {
    u64 stack, gr_top, vr_top;
    i32 gr_offs, vr_offs;
    explicit VaListReader(u64 va_list_addr);
    u64 next_int();
    double next_double();
};

typedef void (*HostFn)(Ctx &);

// Register a host function; returns the guest address of its stub.
u64 cpu_register_host(const char *name, HostFn fn);
const char *cpu_host_name(u32 index);

// Run a guest function on the current thread. Up to 8 integer arguments.
u64 call_guest(u64 fn, const std::vector<u64> &args = {});
// Same, with floating-point arguments too: vbits[i] is the low 64 bits of V<i> (a float's 4
// bytes or a double's 8). The V0 result's low 64 bits go to *vret.
u64 call_guest_fp(u64 fn, const std::vector<u64> &iargs, const std::vector<u64> &vbits, u64 *vret = nullptr);
static inline u64 fbits(float f) { u32 b; memcpy(&b, &f, 4); return b; }
static inline u64 dbits(double d) { u64 b; memcpy(&b, &d, 8); return b; }

// Per-thread setup. The main thread calls cpu_thread_init() once; guest pthreads are created by
// the pthread host functions.
void cpu_init();
GuestThread *cpu_thread_init(size_t stack_size = 8u << 20);
void cpu_thread_exit();
GuestThread *cpu_current();
u64 cpu_thread_id();
bool cpu_thread_exiting();
void cpu_set_exiting();   // pthread_exit: every call_guest level returns at once

// Invalidate translated code (after the guest changes code memory, rare).
void cpu_invalidate(u64 addr, size_t len);

// Debug hooks: replace the instruction at `addr` with a host call. The callback runs with the
// guest registers and must leave PC where execution should continue; cpu_hook_continue() runs
// the replaced instruction (copied to a trampoline; it must not be PC-relative) and returns to
// addr + 4. Install hooks before the code first runs.
typedef void (*HookFn)(Ctx &c, u64 addr);
void cpu_add_hook(u64 addr, HookFn fn);
void cpu_hook_continue(Ctx &c, u64 addr);

// Debug: print guest registers + a short backtrace via the frame pointer.
void cpu_dump(const Ctx &c, const char *why);
void cpu_set_role(const char *role);   // "guest thread N", "server thread", ... (for crash reports)
const char *cpu_role();
bool cpu_dump_current(const char *why);   // the calling thread, if inside the game; false otherwise
extern int g_trace;  // 1 = log every host call

// Guest-visible memory helpers.
template <typename T> static inline T rd(u64 a) { T v; memcpy(&v, (const void *)a, sizeof v); return v; }
template <typename T> static inline void wr(u64 a, T v) { memcpy((void *)a, &v, sizeof v); }
static inline const char *gstr(u64 a) { return (const char *)a; }
static inline u64 gptr(const void *p) { return (u64)(uintptr_t)p; }
