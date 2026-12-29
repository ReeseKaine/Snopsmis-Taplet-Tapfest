// host.h -- helpers for writing host functions the ARM code calls.
//
//   HOST(strlen)                      -- wrap a C function whose types match on both sides
//   HOSTF("name", my_function)        -- wrap any C++ function (typed arguments)
//   HOSTC("name", [](Ctx &c) {...})   -- raw access to registers (varargs, setjmp, ...)
//
// Typed wrappers read integer/pointer arguments from X0..X7 then the stack, float/double ones
// from V0..V7, in AAPCS64 order, and store the result in X0 or V0.
// Careful on Windows: `long` is 32-bit there, while the game's `long` is 64-bit. Host
// functions with long in their signature must use int64_t / uint64_t instead.
#pragma once
#include "cpu.h"
#include "elf.h"

#include <tuple>
#include <type_traits>
#include <utility>

namespace hostwrap {

template <typename T> struct is_fp : std::is_floating_point<T> {};

template <typename T> static T get_arg(ArgReader &r) {
    if constexpr (std::is_same_v<T, float>) {
        if (r.vr < 8) return r.c->s(r.vr++);
        float v = rd<float>(r.stack); r.stack += 8; return v;
    } else if constexpr (std::is_same_v<T, double>) {
        return r.next_double();
    } else if constexpr (std::is_pointer_v<T>) {
        return (T)(uintptr_t)r.next_int();
    } else {
        return (T)r.next_int();
    }
}

template <typename R> static void set_ret(Ctx &c, R v) {
    if constexpr (std::is_same_v<R, float>) c.set_s(0, v);
    else if constexpr (std::is_same_v<R, double>) c.set_d(0, v);
    else if constexpr (std::is_pointer_v<R>) c.set_x(0, (u64)(uintptr_t)v);
    else if constexpr (std::is_signed_v<R>) c.set_x(0, (u64)(i64)v);
    else c.set_x(0, (u64)v);
}

template <typename F> struct Caller;
template <typename R, typename... A> struct Caller<R (*)(A...) noexcept> : Caller<R (*)(A...)> {};
template <typename R, typename... A> struct Caller<R (*)(A...)> {
    template <R (*fn)(A...)> static void call(Ctx &c) {
        ArgReader r(c);
        std::tuple<A...> args{get_arg<A>(r)...};   // braced init: evaluated left to right
        if constexpr (std::is_void_v<R>) std::apply(fn, args);
        else set_ret<R>(c, std::apply(fn, args));
    }
};

}  // namespace hostwrap

#define HOSTW(fnptr) (&hostwrap::Caller<decltype(fnptr)>::template call<fnptr>)
// register helpers -- used inside register_xxx() functions
#define HOST(name) elf_add_host_func(#name, HOSTW(&::name))
#define HOSTF(name, fn) elf_add_host_func(name, HOSTW(&fn))
#define HOSTC(name, ...) elf_add_host_func(name, (HostFn)(__VA_ARGS__))

// guest memory allocation (the game frees what we give it)
void *gmalloc(size_t n);
void *gcalloc(size_t n, size_t m);
void *grealloc(void *p, size_t n);
void gfree(void *p);
void guest_pin(u64 p);   // free() leaves this block alone from now on
char *gstrdup(const char *s);

// path translation: "/tsto/..." (the paths we hand to the game) -> the real data folder
std::string host_path(const char *guest_path);
extern std::string g_data_root;   // real folder holding files/, cache/, assets/
extern std::string g_profile_root;   // the savegame profile's folder (empty: none)
std::string files_path(const std::string &rel);   // real path of files/<rel> (profile-aware)

// error numbers as the game (Android/bionic) knows them; the small ones (ENOENT, EINVAL, EAGAIN,
// ENOMEM, EEXIST, ERANGE...) are the same everywhere, these differ on Windows
enum { B_ENOSYS = 38, B_EILSEQ = 84, B_ETIMEDOUT = 110 };

// logging
void glog(const char *fmt, ...);

// printf-family core: formats with the guest's argument source (registers or va_list)
struct ArgSource {
    virtual u64 next_int() = 0;
    virtual double next_double() = 0;
    virtual ~ArgSource() {}
};
std::string guest_format(const char *fmt, ArgSource &src);
int guest_scan(const char *str, const char *fmt, ArgSource &src);

// register groups
void register_libc();
void register_posix();
void register_pthread();
void register_gles();
void register_openal();
void register_zlib();
void register_android();
