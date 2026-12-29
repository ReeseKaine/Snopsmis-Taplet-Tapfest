// libc.cpp -- the parts of Android's C library that are pure computation: memory, strings,
// printf/scanf, number parsing, ctype/wchar/locale, math, stdio, sorting, setjmp.
#include "host.h"

#include <cctype>
#include <cerrno>
#include <climits>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <atomic>
#include <mutex>
#include <unordered_set>
#include <string>

#include <malloc.h>

// ---- guest heap -------------------------------------------------------------------------------
#ifdef _WIN32
// Windows has no posix_memalign whose blocks free() accepts, and _aligned_realloc must keep a
// block's alignment. So every guest block carries a small header: the raw malloc pointer, the
// size, the alignment and a magic number. realloc keeps the alignment; a free of a pointer
// without the magic (not from this heap) is logged and ignored instead of corrupting the heap.
// Blocks are also rounded up like Android's allocator (16-byte steps), with a 32-byte guard
// after them: game code that writes a little past its block (harmless on Android, where the
// slack is there anyway) then hits our guard instead of the next block's bookkeeping. Writes
// beyond the rounding slack are logged "[heap] overrun" when the block is freed.
namespace {
constexpr u64 kHeapMagic = 0x54535430484541ull;   // "TST0HEA"
constexpr size_t kGuard = 32;
constexpr u8 kFill = 0xA5;
struct BlockHdr { void *raw; u64 size, align, cap, pad, magic; };   // 48 bytes, right before the block
BlockHdr *hdr_of(void *p) { return (BlockHdr *)p - 1; }
size_t round_cap(size_t n) { return n <= 16 ? 16 : (n + 15) & ~(size_t)15; }
void fill_guard(BlockHdr *h, u8 *p) { memset(p + h->size, kFill, h->cap + kGuard - h->size); }
void *heap_alloc(size_t n, size_t align) {
    if (align < 16) align = 16;
    size_t cap = round_cap(n);
    void *raw = malloc(cap + kGuard + align + sizeof(BlockHdr));
    if (!raw) return nullptr;
    uintptr_t u = ((uintptr_t)raw + sizeof(BlockHdr) + align - 1) & ~(uintptr_t)(align - 1);
    BlockHdr *h = (BlockHdr *)u - 1;
    h->raw = raw; h->size = n; h->align = align; h->cap = cap; h->pad = 0; h->magic = kHeapMagic;
    fill_guard(h, (u8 *)u);
    return (void *)u;
}
bool heap_owns(void *p) {
    if (!p || ((uintptr_t)p & 15)) return false;
    return hdr_of(p)->magic == kHeapMagic;
}
std::atomic<int> overrun_reports{0};
void check_guard(BlockHdr *h, u8 *p) {
    size_t end = h->cap + kGuard, first_bad = 0;
    bool bad = false, beyond = false;
    for (size_t i = h->size; i < end; i++) {
        if (p[i] != kFill) { if (!bad) first_bad = i; bad = true; if (i >= h->cap) { beyond = true; break; } }
    }
    if (!beyond) return;   // writes inside the rounding slack: fine on Android too
    if (overrun_reports.fetch_add(1) >= 20) return;
    glog("[heap] overrun: block %p of %llu bytes was written past its end (first changed byte +%llu, guard +%llu)\n",
         p, (unsigned long long)h->size, (unsigned long long)first_bad, (unsigned long long)h->cap);
    cpu_dump_current("heap overrun found at free");
}
}
void *gmalloc(size_t n) { return heap_alloc(n, 16); }
static void heap_free(void *p) {
    if (!p) return;
    if (!heap_owns(p)) { glog("[heap] free of a block not from the guest heap: %p (ignored)\n", p); return; }
    BlockHdr *h = hdr_of(p);
    check_guard(h, (u8 *)p);
    h->magic = 0;
    free(h->raw);
}
void *grealloc(void *p, size_t n) {
    if (!p) return gmalloc(n);
    if (!heap_owns(p)) { glog("[heap] realloc of a block not from the guest heap: %p\n", p); return nullptr; }
    if (!n) { heap_free(p); return nullptr; }
    BlockHdr *h = hdr_of(p);
    if (n <= h->size && n + 4096 > h->size) {   // shrink in place
        check_guard(h, (u8 *)p);
        h->size = n;
        fill_guard(h, (u8 *)p);
        return p;
    }
    void *q = heap_alloc(n, h->align);
    if (!q) return nullptr;
    memcpy(q, p, n < h->size ? n : h->size);
    heap_free(p);
    return q;
}
static u64 g_malloc_usable_size(u64 p) { return heap_owns((void *)p) ? hdr_of((void *)p)->size : 0; }
#else
void *gmalloc(size_t n) { return malloc(n ? n : 1); }
void *grealloc(void *p, size_t n) { return realloc(p, n); }
static void heap_free(void *p) { free(p); }
static u64 g_malloc_usable_size(u64 p) { return malloc_usable_size((void *)p); }
#endif
void *gcalloc(size_t n, size_t m) {
    size_t t = n * m;
    void *p = gmalloc(t);
    if (p) memset(p, 0, t);
    return p;
}
// Blocks the game frees while something still uses them (see main.cpp, core package keep):
// free() leaves these alone.
static std::mutex pin_mutex;
static std::unordered_set<u64> pinned;
static std::atomic<bool> any_pinned{false};
void guest_pin(u64 p) {
    if (!p) return;
    std::lock_guard<std::mutex> l(pin_mutex);
    pinned.insert(p);
    any_pinned = true;
}
void gfree(void *p) {
    if (p && any_pinned) {
        std::lock_guard<std::mutex> l(pin_mutex);
        if (pinned.count(gptr(p))) return;
    }
    heap_free(p);
}
char *gstrdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *d = (char *)gmalloc(n);
    memcpy(d, s, n);
    return d;
}
static int g_posix_memalign(u64 out, u64 align, u64 size) {
    if (align < 8 || (align & (align - 1))) return EINVAL;
#ifdef _WIN32
    void *p = heap_alloc(size, align);
#else
    void *p = nullptr;
    if (posix_memalign(&p, align, size ? size : 1)) p = nullptr;
#endif
    if (!p) return ENOMEM;
    wr<u64>(out, gptr(p));
    return 0;
}

static u64 g_memalign(u64 align, u64 size) { u64 p = 0; return g_posix_memalign(gptr(&p), align, size) ? 0 : p; }

// ---- logging ----------------------------------------------------------------------------------
static std::mutex log_mutex;
static FILE *log_file;
void glog(const char *fmt, ...) {
    std::lock_guard<std::mutex> lk(log_mutex);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    if (log_file) {
        va_start(ap, fmt);
        vfprintf(log_file, fmt, ap);
        va_end(ap);
        fflush(log_file);
    }
}
void glog_open(const char *path) { log_file = fopen(path, "w"); }

// ---- printf core ------------------------------------------------------------------------------
static void put_utf8(std::string &o, u32 c) {
    if (c < 0x80) o += (char)c;
    else if (c < 0x800) { o += (char)(0xC0 | (c >> 6)); o += (char)(0x80 | (c & 63)); }
    else if (c < 0x10000) { o += (char)(0xE0 | (c >> 12)); o += (char)(0x80 | ((c >> 6) & 63)); o += (char)(0x80 | (c & 63)); }
    else { o += (char)(0xF0 | (c >> 18)); o += (char)(0x80 | ((c >> 12) & 63)); o += (char)(0x80 | ((c >> 6) & 63)); o += (char)(0x80 | (c & 63)); }
}

std::string guest_format(const char *f, ArgSource &src) {
    std::string out;
    char buf[512], sub[64];
    while (*f) {
        if (*f != '%') { out += *f++; continue; }
        const char *start = f++;
        if (*f == '%') { out += '%'; f++; continue; }
        std::string flags;
        while (*f && strchr("-+ #0'", *f)) flags += *f++;
        int width = -1, prec = -1;
        if (*f == '*') { width = (int)(i32)src.next_int(); f++; if (width < 0) { flags += '-'; width = -width; } }
        else if (isdigit((u8)*f)) { width = 0; while (isdigit((u8)*f)) width = width * 10 + (*f++ - '0'); }
        if (*f == '.') {
            f++;
            prec = 0;
            if (*f == '*') { prec = (int)(i32)src.next_int(); f++; }
            else while (isdigit((u8)*f)) prec = prec * 10 + (*f++ - '0');
        }
        // length: 0 none, 1 hh, 2 h, 3 l, 4 ll, 5 j, 6 z, 7 t, 8 L
        int len = 0;
        if (f[0] == 'h' && f[1] == 'h') { len = 1; f += 2; }
        else if (*f == 'h') { len = 2; f++; }
        else if (f[0] == 'l' && f[1] == 'l') { len = 4; f += 2; }
        else if (*f == 'l') { len = 3; f++; }
        else if (*f == 'q') { len = 4; f++; }
        else if (*f == 'j') { len = 5; f++; }
        else if (*f == 'z') { len = 6; f++; }
        else if (*f == 't') { len = 7; f++; }
        else if (*f == 'L') { len = 8; f++; }
        char conv = *f;
        if (!conv) { out.append(start); break; }
        f++;
        std::string spec = "%" + flags;
        if (width >= 0) spec += std::to_string(width);
        if (prec >= 0) spec += "." + std::to_string(prec);
        switch (conv) {
        case 'd': case 'i': {
            i64 v = (i64)src.next_int();
            if (len == 1) v = (i8)v; else if (len == 2) v = (i16)v; else if (len == 0) v = (i32)v;
            snprintf(sub, sizeof sub, "%sll%c", spec.c_str(), conv);
            snprintf(buf, sizeof buf, sub, (long long)v);
            out += buf;
            break;
        }
        case 'u': case 'o': case 'x': case 'X': {
            u64 v = src.next_int();
            if (len == 1) v = (u8)v; else if (len == 2) v = (u16)v; else if (len == 0) v = (u32)v;
            snprintf(sub, sizeof sub, "%sll%c", spec.c_str(), conv);
            snprintf(buf, sizeof buf, sub, (unsigned long long)v);
            out += buf;
            break;
        }
        case 'c': {
            u32 c = (u32)src.next_int();
            std::string s;
            if (len == 3) put_utf8(s, c); else s = std::string(1, (char)c);
            std::string sp = "%" + flags + (width >= 0 ? std::to_string(width) : "") + "s";
            snprintf(buf, sizeof buf, sp.c_str(), s.c_str());
            out += buf;
            break;
        }
        case 's': {
            u64 p = src.next_int();
            std::string s;
            if (!p) s = "(null)";
            else if (len == 3) {   // wide string, 4-byte wchar_t
                for (u64 q = p;; q += 4) { u32 c = rd<u32>(q); if (!c) break; if (prec >= 0 && (int)s.size() >= prec) break; put_utf8(s, c); }
            } else if (prec >= 0) {
                s.assign(gstr(p), strnlen(gstr(p), prec));
            } else {
                s = gstr(p);
            }
            std::string sp = "%" + flags + (width >= 0 ? std::to_string(width) : "") + "s";
            if (s.size() + (width > 0 ? width : 0) + 1 > sizeof buf) {   // long strings
                if (width > 0 && (int)s.size() < width) {
                    std::string pad(width - s.size(), ' ');
                    out += (flags.find('-') != std::string::npos) ? s + pad : pad + s;
                } else out += s;
            } else {
                snprintf(buf, sizeof buf, sp.c_str(), s.c_str());
                out += buf;
            }
            break;
        }
        case 'p': {
            u64 p = src.next_int();
            std::string sp = "%" + flags + (width >= 0 ? std::to_string(width) : "") + "s";
            char tmp[40];
            snprintf(tmp, sizeof tmp, "0x%llx", (unsigned long long)p);
            snprintf(buf, sizeof buf, sp.c_str(), tmp);
            out += buf;
            break;
        }
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
            double v = src.next_double();
            snprintf(sub, sizeof sub, "%s%c", spec.c_str(), conv);
            int n = snprintf(buf, sizeof buf, sub, v);
            if (n >= (int)sizeof buf) {
                std::string big(n + 1, 0);
                snprintf(&big[0], n + 1, sub, v);
                big.resize(n);
                out += big;
            } else out += buf;
            break;
        }
        case 'n': {
            u64 p = src.next_int();
            if (p) {
                if (len == 1) wr<u8>(p, (u8)out.size());
                else if (len == 2) wr<u16>(p, (u16)out.size());
                else if (len == 0) wr<u32>(p, (u32)out.size());
                else wr<u64>(p, out.size());
            }
            break;
        }
        case 'm': out += strerror(errno); break;
        default:
            out.append(start, f - start);
            break;
        }
    }
    return out;
}

struct RegArgs : ArgSource {
    ArgReader r;
    RegArgs(Ctx &c, int named) : r(c, named, 0) {}
    u64 next_int() override { return r.next_int(); }
    double next_double() override { return r.next_double(); }
};
struct VaArgs : ArgSource {
    VaListReader r;
    explicit VaArgs(u64 va) : r(va) {}
    u64 next_int() override { return r.next_int(); }
    double next_double() override { return r.next_double(); }
};

static int copy_out(u64 dst, u64 size, const std::string &s) {
    if (size) {
        size_t n = s.size() < size - 1 ? s.size() : size - 1;
        memcpy((void *)dst, s.data(), n);
        wr<u8>(dst + n, 0);
    }
    return (int)s.size();
}

// ---- scanf core: gathers the guest's output pointers and lets the host sscanf do the work ----
int guest_scan(const char *str, const char *f, ArgSource &src) {
    std::string hf;
    u64 ptrs[32] = {0};
    int np = 0;
    while (*f) {
        if (*f != '%') { hf += *f++; continue; }
        hf += *f++;
        if (*f == '%') { hf += *f++; continue; }
        bool suppress = false;
        if (*f == '*') { suppress = true; hf += *f++; }
        while (isdigit((u8)*f)) hf += *f++;
        int len = 0;   // 3 = l, 4 = ll
        if (f[0] == 'h' && f[1] == 'h') { hf += "hh"; f += 2; }
        else if (*f == 'h') { hf += 'h'; f++; }
        else if (f[0] == 'l' && f[1] == 'l') { len = 4; f += 2; }
        else if (*f == 'l') { len = 3; f++; }
        else if (*f == 'j' || *f == 'q') { len = 4; f++; }
        else if (*f == 'z' || *f == 't') { len = 4; f++; }
        else if (*f == 'L') { len = 4; f++; }
        char conv = *f;
        if (!conv) break;
        if (strchr("diouxXn", conv)) { if (len) hf += "ll"; }
        else if (strchr("feEgGaA", conv)) { if (len == 3) hf += 'l'; else if (len == 4) hf += 'l'; /* long double read as double */ }
        hf += *f++;
        if (conv == '[') {
            if (*f == '^') hf += *f++;
            if (*f == ']') hf += *f++;
            while (*f && *f != ']') hf += *f++;
            if (*f) hf += *f++;
        }
        if (!suppress && np < 32) ptrs[np++] = src.next_int();
    }
    void *p[32];
    for (int i = 0; i < 32; i++) p[i] = (void *)(uintptr_t)ptrs[i];
    return sscanf(str, hf.c_str(), p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], p[8], p[9], p[10], p[11], p[12],
                  p[13], p[14], p[15], p[16], p[17], p[18], p[19], p[20], p[21], p[22], p[23], p[24], p[25], p[26],
                  p[27], p[28], p[29], p[30], p[31]);
}

// ---- stdio: FILE* values are host FILE*, except bionic's __sF[3] (stdin, stdout, stderr) ----
static u8 g_sF[3 * 152];
static FILE *F(u64 p) {
    u64 b = gptr(g_sF);
    if (p >= b && p < b + sizeof g_sF) {
        int i = (int)((p - b) / 152);
        return i == 0 ? stdin : i == 1 ? stdout : stderr;
    }
    return (FILE *)(uintptr_t)p;
}
static bool is_std(FILE *f) { return f == stdout || f == stderr; }

static u64 g_fopen(const char *path, const char *mode) {
    std::string hp = host_path(path);
    std::string m = mode;
#ifdef _WIN32
    if (m.find('b') == std::string::npos) m += 'b';   // never translate line ends
#endif
    FILE *f = fopen(hp.c_str(), m.c_str());
    if (g_trace || !f) glog("[fs] fopen %s (%s) -> %s\n", path, mode, f ? "ok" : "fail");
    return gptr(f);
}
static int g_fclose(u64 f) { FILE *h = F(f); return (h == stdin || is_std(h)) ? 0 : fclose(h); }
static u64 g_fread(u64 p, u64 s, u64 n, u64 f) { return fread((void *)p, s, n, F(f)); }
static u64 g_fwrite(u64 p, u64 s, u64 n, u64 f) { return fwrite((const void *)p, s, n, F(f)); }
static int g_fseek(u64 f, i64 off, int wh) {
#ifdef _WIN32
    return _fseeki64(F(f), off, wh);
#else
    return fseeko(F(f), off, wh);
#endif
}
static i64 g_ftell(u64 f) {
#ifdef _WIN32
    return _ftelli64(F(f));
#else
    return ftello(F(f));
#endif
}
static int g_fflush(u64 f) { return fflush(f ? F(f) : nullptr); }
static int g_feof(u64 f) { return feof(F(f)); }
static int g_ferror(u64 f) { return ferror(F(f)); }
static void g_clearerr(u64 f) { clearerr(F(f)); }
static void g_rewind(u64 f) { rewind(F(f)); }
static int g_fgetc(u64 f) { return fgetc(F(f)); }
static int g_ungetc(int c, u64 f) { return ungetc(c, F(f)); }
static u64 g_fgets(u64 s, int n, u64 f) { return gptr(fgets((char *)s, n, F(f))); }
static int g_fputc(int c, u64 f) { return fputc(c, F(f)); }
static int g_fputs(const char *s, u64 f) { FILE *h = F(f); if (is_std(h)) { glog("%s", s); return 0; } return fputs(s, h); }
static int g_fileno(u64 f) { return fileno(F(f)); }
static void g_setbuf(u64 f, u64 b) { (void)f; (void)b; }
static int g_setvbuf(u64 f, u64 b, int mode, u64 sz) { (void)f; (void)b; (void)mode; (void)sz; return 0; }
static u64 g_fdopen(int fd, const char *mode) {
#ifdef _WIN32
    return gptr(_fdopen(fd, mode));
#else
    return gptr(fdopen(fd, mode));
#endif
}
static void g_perror(const char *s) { glog("%s: %s\n", s ? s : "", strerror(errno)); }

static void write_out(FILE *h, const std::string &s) {
    if (is_std(h)) glog("%s", s.c_str());
    else fwrite(s.data(), 1, s.size(), h);
}

// ---- numbers ----------------------------------------------------------------------------------
static i64 g_strtol(const char *s, u64 end, int base) { char *e; i64 v = strtoll(s, &e, base); if (end) wr<u64>(end, gptr(e)); return v; }
static u64 g_strtoul(const char *s, u64 end, int base) { char *e; u64 v = strtoull(s, &e, base); if (end) wr<u64>(end, gptr(e)); return v; }
static double g_strtod(const char *s, u64 end) { char *e; double v = strtod(s, &e); if (end) wr<u64>(end, gptr(e)); return v; }
static float g_strtof(const char *s, u64 end) { char *e; float v = strtof(s, &e); if (end) wr<u64>(end, gptr(e)); return v; }
static i64 g_atol(const char *s) { return atoll(s); }
static int g_atoi(const char *s) { return atoi(s); }
static double g_atof(const char *s) { return atof(s); }

// long double on ARM64 is IEEE binary128, returned in Q0.
static void double_to_quad(double d, u64 out[2]) {
    u64 b; memcpy(&b, &d, 8);
    u64 sign = b >> 63, exp = (b >> 52) & 0x7FF, man = b & ((1ull << 52) - 1);
    u64 qexp;
    if (exp == 0 && man == 0) qexp = 0;
    else if (exp == 0x7FF) qexp = 0x7FFF;
    else if (exp == 0) {   // subnormal double: normalise
        int sh = 0;
        while (!(man & (1ull << 52))) { man <<= 1; sh++; }
        man &= (1ull << 52) - 1;
        qexp = 1 - 1023 + 16383 - sh;
    } else qexp = exp - 1023 + 16383;
    // quad mantissa: 112 bits; double's 52 bits go to the top
    out[1] = (sign << 63) | (qexp << 48) | (man >> 4);
    out[0] = man << 60;
}
static double quad_to_double(const u64 q[2]) {
    u64 sign = q[1] >> 63, qexp = (q[1] >> 48) & 0x7FFF;
    u64 man = ((q[1] & ((1ull << 48) - 1)) << 4) | (q[0] >> 60);
    u64 b;
    if (qexp == 0) b = sign << 63;
    else if (qexp == 0x7FFF) b = (sign << 63) | (0x7FFull << 52) | man;
    else {
        i64 e = (i64)qexp - 16383 + 1023;
        if (e >= 0x7FF) b = (sign << 63) | (0x7FFull << 52);
        else if (e <= 0) b = sign << 63;
        else b = (sign << 63) | ((u64)e << 52) | man;
    }
    double d; memcpy(&d, &b, 8); return d;
}
static void h_strtold(Ctx &c) {
    char *e;
    const char *s = gstr(c.x(0));
    double v = strtod(s, &e);
    if (c.x(1)) wr<u64>(c.x(1), gptr(e));
    u64 q[2]; double_to_quad(v, q); c.set_v(0, q);
}

// ---- wide strings (Android wchar_t = 4 bytes; Windows' is 2, so these are our own) -----------
static u64 g_wcslen(u64 s) { u64 n = 0; while (rd<u32>(s + n * 4)) n++; return n; }
static u64 g_wmemchr(u64 s, u32 c, u64 n) { for (u64 i = 0; i < n; i++) if (rd<u32>(s + i * 4) == c) return s + i * 4; return 0; }
static int g_wmemcmp(u64 a, u64 b, u64 n) { for (u64 i = 0; i < n; i++) { i32 x = rd<i32>(a + i * 4), y = rd<i32>(b + i * 4); if (x != y) return x < y ? -1 : 1; } return 0; }
static u64 g_wmemcpy(u64 d, u64 s, u64 n) { memcpy((void *)d, (void *)s, n * 4); return d; }
static u64 g_wmemmove(u64 d, u64 s, u64 n) { memmove((void *)d, (void *)s, n * 4); return d; }
static u64 g_wmemset(u64 d, u32 c, u64 n) { for (u64 i = 0; i < n; i++) wr<u32>(d + i * 4, c); return d; }
static int g_wcscoll(u64 a, u64 b) { for (;; a += 4, b += 4) { i32 x = rd<i32>(a), y = rd<i32>(b); if (x != y) return x < y ? -1 : 1; if (!x) return 0; } }
static u64 g_wcsxfrm(u64 d, u64 s, u64 n) { u64 len = g_wcslen(s); if (n) { u64 m = len < n - 1 ? len : n - 1; memcpy((void *)d, (void *)s, m * 4); wr<u32>(d + m * 4, 0); } return len; }
static std::string wnarrow(u64 s, std::vector<u64> *map) {
    std::string o;
    for (u64 q = s;; q += 4) { u32 c = rd<u32>(q); if (!c) break; if (map) map->push_back(q); o += (c < 128) ? (char)c : '?'; }
    if (map) map->push_back(s + 4 * (map->size()));
    return o;
}
template <typename T, typename P> static T wconv(u64 s, u64 end, P parse) {
    std::vector<u64> map;
    std::string n = wnarrow(s, &map);
    char *e;
    T v = parse(n.c_str(), &e);
    if (end) wr<u64>(end, s + (u64)(e - n.c_str()) * 4);
    return v;
}
static i64 g_wcstol(u64 s, u64 e, int b) { return wconv<i64>(s, e, [b](const char *p, char **q) { return strtoll(p, q, b); }); }
static u64 g_wcstoul(u64 s, u64 e, int b) { return wconv<u64>(s, e, [b](const char *p, char **q) { return strtoull(p, q, b); }); }
static double g_wcstod(u64 s, u64 e) { return wconv<double>(s, e, [](const char *p, char **q) { return strtod(p, q); }); }
static float g_wcstof(u64 s, u64 e) { return wconv<float>(s, e, [](const char *p, char **q) { return strtof(p, q); }); }

// UTF-8 <-> UTF-32 (bionic's C locale is UTF-8)
static i64 utf8_dec(const u8 *s, u64 n, u32 *out) {
    if (!n) return -2;
    u8 c = s[0];
    if (c < 0x80) { *out = c; return c ? 1 : 0; }
    int len = (c >= 0xF0) ? 4 : (c >= 0xE0) ? 3 : (c >= 0xC0) ? 2 : 0;
    if (!len) return -1;
    if (n < (u64)len) return -2;
    u32 v = c & (0x7F >> len);
    for (int i = 1; i < len; i++) { if ((s[i] & 0xC0) != 0x80) return -1; v = (v << 6) | (s[i] & 63); }
    *out = v;
    return len;
}
static i64 g_mbrtowc(u64 pwc, u64 s, u64 n, u64 ps) {
    (void)ps;
    if (!s) return 0;
    u32 w = 0;
    i64 r = utf8_dec((const u8 *)s, n, &w);
    if (r == -1) { errno = B_EILSEQ; return -1; }
    if (r >= 0 && pwc) wr<u32>(pwc, w);
    return r;
}
static int g_mbtowc(u64 pwc, u64 s, u64 n) { i64 r = g_mbrtowc(pwc, s, n, 0); return r < 0 ? -1 : (int)r; }
static i64 g_mbrlen(u64 s, u64 n, u64 ps) { return g_mbrtowc(0, s, n, ps); }
static u64 g_wcrtomb(u64 s, u32 wc, u64 ps) {
    (void)ps;
    if (!s) return 1;
    std::string o; put_utf8(o, wc);
    memcpy((void *)s, o.data(), o.size());
    return o.size();
}
static i64 g_mbsnrtowcs(u64 dst, u64 srcp, u64 nms, u64 len, u64 ps) {
    (void)ps;
    u64 src = rd<u64>(srcp);
    u64 n = 0, used = 0;
    while (used < nms && (!dst || n < len)) {
        u32 w;
        i64 r = utf8_dec((const u8 *)(src + used), nms - used, &w);
        if (r < 0) { if (r == -1) { errno = B_EILSEQ; return -1; } break; }
        if (dst) wr<u32>(dst + n * 4, w);
        if (r == 0) { if (dst) wr<u64>(srcp, 0); return n; }
        used += r; n++;
    }
    if (dst) wr<u64>(srcp, src + used);
    return n;
}
static i64 g_mbsrtowcs(u64 dst, u64 srcp, u64 len, u64 ps) { return g_mbsnrtowcs(dst, srcp, ~0ull >> 1, len, ps); }
static i64 g_wcsnrtombs(u64 dst, u64 srcp, u64 nwc, u64 len, u64 ps) {
    (void)ps;
    u64 src = rd<u64>(srcp);
    u64 n = 0, i = 0;
    for (; i < nwc; i++) {
        u32 w = rd<u32>(src + i * 4);
        std::string o; put_utf8(o, w);
        if (w == 0) { if (dst) { wr<u8>(dst + n, 0); wr<u64>(srcp, 0); } return n; }
        if (dst && n + o.size() > len) break;
        if (dst) memcpy((void *)(dst + n), o.data(), o.size());
        n += o.size();
    }
    if (dst) wr<u64>(srcp, src + i * 4);
    return n;
}
static u32 g_btowc(int c) { return (c >= 0 && c < 0x80) ? (u32)c : 0xFFFFFFFFu; }
static int g_wctob(u32 c) { return c < 0x80 ? (int)c : -1; }

// ---- ctype (ASCII; the "_l" variants ignore the locale) -----------------------------------
static int a_isdigit(int c) { return c >= '0' && c <= '9'; }
static int a_islower(int c) { return c >= 'a' && c <= 'z'; }
static int a_isupper(int c) { return c >= 'A' && c <= 'Z'; }
static int a_isxdigit(int c) { return a_isdigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
static int a_isspace(int c) { return c == ' ' || (c >= 9 && c <= 13); }
static int a_isprint(int c) { return c >= 32 && c < 127; }
static int a_tolower(int c) { return a_isupper(c) ? c + 32 : c; }
static int a_toupper(int c) { return a_islower(c) ? c - 32 : c; }
static int a_isalpha(int c) { return a_islower(c) || a_isupper(c); }
static int a_ispunct(int c) { return a_isprint(c) && c != ' ' && !a_isalpha(c) && !a_isdigit(c); }
static int w_isalpha(u32 c) { return c >= 0x80 || a_isalpha((int)c); }
static int w_isprint(u32 c) { return c >= 0xA0 || a_isprint((int)c); }
static int w_iscntrl(u32 c) { return c < 32 || c == 127 || (c >= 0x80 && c < 0xA0); }
static int w_islower(u32 c) { return c < 128 && a_islower((int)c); }
static int w_isupper(u32 c) { return c < 128 && a_isupper((int)c); }
static int w_isdigit(u32 c) { return c < 128 && a_isdigit((int)c); }
static int w_isxdigit(u32 c) { return c < 128 && a_isxdigit((int)c); }
static int w_isspace(u32 c) { return c < 128 && a_isspace((int)c); }
static int w_ispunct(u32 c) { return c < 128 && a_ispunct((int)c); }
static int w_isblank(u32 c) { return c == ' ' || c == '\t'; }
static u32 w_tolower(u32 c) { return c < 128 ? (u32)a_tolower((int)c) : c; }
static u32 w_toupper(u32 c) { return c < 128 ? (u32)a_toupper((int)c) : c; }
// the _l functions take an extra locale argument, which the typed wrapper simply ignores
static int l_isdigit(int c, u64) { return a_isdigit(c); }
static int l_islower(int c, u64) { return a_islower(c); }
static int l_isupper(int c, u64) { return a_isupper(c); }
static int l_isxdigit(int c, u64) { return a_isxdigit(c); }
static int l_tolower(int c, u64) { return a_tolower(c); }
static int l_toupper(int c, u64) { return a_toupper(c); }
static int lw_isalpha(u32 c, u64) { return w_isalpha(c); }
static int lw_isblank(u32 c, u64) { return w_isblank(c); }
static int lw_iscntrl(u32 c, u64) { return w_iscntrl(c); }
static int lw_isdigit(u32 c, u64) { return w_isdigit(c); }
static int lw_islower(u32 c, u64) { return w_islower(c); }
static int lw_isprint(u32 c, u64) { return w_isprint(c); }
static int lw_ispunct(u32 c, u64) { return w_ispunct(c); }
static int lw_isspace(u32 c, u64) { return w_isspace(c); }
static int lw_isupper(u32 c, u64) { return w_isupper(c); }
static int lw_isxdigit(u32 c, u64) { return w_isxdigit(c); }
static u32 lw_tolower(u32 c, u64) { return w_tolower(c); }
static u32 lw_toupper(u32 c, u64) { return w_toupper(c); }
static int l_strcoll(const char *a, const char *b, u64) { return strcmp(a, b); }
static u64 l_strxfrm(u64 d, const char *s, u64 n, u64) { size_t len = strlen(s); if (n) { size_t m = len < n - 1 ? len : n - 1; memcpy((void *)d, s, m); wr<u8>(d + m, 0); } return len; }
static int l_wcscoll(u64 a, u64 b, u64) { return g_wcscoll(a, b); }
static u64 l_wcsxfrm(u64 d, u64 s, u64 n, u64) { return g_wcsxfrm(d, s, n); }
static i64 l_strtoll(const char *s, u64 e, int b, u64) { return g_strtol(s, e, b); }
static u64 l_strtoull(const char *s, u64 e, int b, u64) { return g_strtoul(s, e, b); }

// bionic's _ctype_ table: _U 1, _L 2, _N 4, _S 8, _P 0x10, _C 0x20, _X 0x40, _B 0x80.
// In bionic the symbol _ctype_ is a pointer to the table ("extern const char *_ctype_"), so the
// export is the address of g_ctype_ptr, not of the table.
static u8 g_ctype[1 + 256];
static const u8 *g_ctype_ptr = g_ctype;
static void build_ctype() {
    for (int c = 0; c < 256; c++) {
        u8 f = 0;
        if (c < 128) {
            if (a_isupper(c)) f |= 1;
            if (a_islower(c)) f |= 2;
            if (a_isdigit(c)) f |= 4;
            if (a_isspace(c)) f |= 8;
            if (a_ispunct(c)) f |= 0x10;
            if (c < 32 || c == 127) f |= 0x20;
            if (a_isxdigit(c) && !a_isdigit(c)) f |= 0x40;
            if (c == ' ') f |= 0x80;
        }
        g_ctype[1 + c] = f;
    }
}

// ---- locale -----------------------------------------------------------------------------------
static u8 g_dummy_locale[64];
static u64 g_newlocale(int, const char *, u64) { return gptr(g_dummy_locale); }
static void g_freelocale(u64) {}
static u64 g_uselocale(u64) { return ~0ull; /* LC_GLOBAL_LOCALE */ }
static const char *g_setlocale(int, const char *) { return "C"; }
static u64 g_localeconv_buf[10 + 2];
static u64 g_localeconv() {
    static bool init = false;
    if (!init) {
        static const char dot[] = ".", empty[] = "";
        g_localeconv_buf[0] = gptr(dot);
        for (int i = 1; i < 10; i++) g_localeconv_buf[i] = gptr(empty);
        memset(&g_localeconv_buf[10], 127, 14);   // CHAR_MAX
        init = true;
    }
    return gptr(g_localeconv_buf);
}
static u64 g_mb_cur_max() { return 4; }

// ---- misc ---------------------------------------------------------------------------------------
static u32 rand_state = 1;
static int g_rand() { rand_state = rand_state * 1103515245u + 12345u; return (int)((rand_state >> 1) & 0x7FFFFFFF); }
static void g_srand(u32 s) { rand_state = s; }
static i64 g_random() { return g_rand(); }
static void g_srand48(i64 s) { rand_state = (u32)s; }

static thread_local u64 qsort_cmp;
static int qsort_host_cmp(const void *a, const void *b) { return (int)(i32)call_guest(qsort_cmp, {gptr(a), gptr(b)}); }
static void g_qsort(u64 base, u64 n, u64 size, u64 cmp) {
    u64 saved = qsort_cmp;
    qsort_cmp = cmp;
    qsort((void *)base, n, size, qsort_host_cmp);
    qsort_cmp = saved;
}

static u64 g_memrchr(u64 s, int c, u64 n) { for (u64 i = n; i > 0; i--) if (rd<u8>(s + i - 1) == (u8)c) return s + i - 1; return 0; }
static u64 g_strtok_r(char *s, const char *delim, u64 save) {
    char *p = s ? s : (char *)(uintptr_t)rd<u64>(save);
    if (!p) return 0;
    p += strspn(p, delim);
    if (!*p) { wr<u64>(save, 0); return 0; }
    char *e = p + strcspn(p, delim);
    if (*e) { *e = 0; wr<u64>(save, gptr(e + 1)); } else wr<u64>(save, gptr(e));
    return gptr(p);
}
static int g_strcasecmp(const char *a, const char *b) {
    for (;; a++, b++) { int x = a_tolower((u8)*a), y = a_tolower((u8)*b); if (x != y || !x) return x - y; }
}
static int g_strncasecmp(const char *a, const char *b, u64 n) {
    for (u64 i = 0; i < n; i++, a++, b++) { int x = a_tolower((u8)*a), y = a_tolower((u8)*b); if (x != y || !x) return x - y; }
    return 0;
}
static u64 g_strdup(const char *s) { return gptr(gstrdup(s)); }
static int g_strerror_r(int e, u64 buf, u64 n) { std::string s = strerror(e); copy_out(buf, n, s); return 0; }
static u64 g_basename(const char *p) {
    static thread_local char buf[1024];
    std::string s = p ? p : "";
    while (s.size() > 1 && s.back() == '/') s.pop_back();
    size_t k = s.rfind('/');
    if (k != std::string::npos && s.size() > 1) s = s.substr(k + 1);
    if (s.empty()) s = ".";
    snprintf(buf, sizeof buf, "%s", s.c_str());
    return gptr(buf);
}
static int fnmatch_rec(const char *p, const char *s, int flags) {
    for (; *p; p++, s++) {
        if (*p == '*') {
            while (*p == '*') p++;
            if (!*p) return 0;
            for (; *s; s++) if (!fnmatch_rec(p, s, flags)) return 0;
            return 1;
        }
        if (!*s) return 1;
        if (*p == '?') continue;
        if (*p == '[') {
            bool neg = p[1] == '!' || p[1] == '^', hit = false;
            const char *q = p + 1 + neg;
            for (; *q && *q != ']'; q++) {
                if (q[1] == '-' && q[2] && q[2] != ']') { if (*s >= *q && *s <= q[2]) hit = true; q += 2; }
                else if (*q == *s) hit = true;
            }
            if (hit == neg) return 1;
            p = *q ? q : q - 1;
            continue;
        }
        if (*p == '\\' && p[1]) p++;
        if (*p != *s) return 1;
    }
    return *s ? 1 : 0;
}
static int g_fnmatch(const char *p, const char *s, int flags) { return fnmatch_rec(p, s, flags); }

static void h_assert2(Ctx &c) {
    glog("[game] assertion failed: %s:%d %s: %s\n", gstr(c.x(0)), (int)c.x(1), gstr(c.x(2)), gstr(c.x(3)));
    cpu_dump(c, "assert");
    exit(1);
}
static void h_stack_chk_fail(Ctx &c) { cpu_dump(c, "stack check failed"); exit(1); }
static void h_abort(Ctx &c) { cpu_dump(c, "abort() called by the game"); exit(1); }
static void h_exit(Ctx &c) { glog("[game] exit(%d)\n", (int)c.x(0)); fflush(nullptr); exit((int)c.x(0)); }

// android log: priority 2 verbose .. 7 fatal
int g_log_min_prio = 3;
static void android_log(int prio, const char *tag, const std::string &msg) {
    if (prio < g_log_min_prio) return;
    static const char pc[] = "??VDIWEFS";
    std::string m = msg;
    while (!m.empty() && m.back() == '\n') m.pop_back();
    glog("%c/%s: %s\n", pc[prio & 7], tag ? tag : "", m.c_str());
}

static u64 g_stack_chk_guard = 0x5eed5eed12345678ull;
static u64 g_timezone = 0;

// setjmp/longjmp: our own jmp_buf layout inside the guest's buffer (bionic's is 32 longs)
// [0..11] x19..x30  [12] sp  [13..20] d8..d15
static void h_setjmp(Ctx &c) {
    u64 b = c.x(0);
    for (int i = 0; i < 12; i++) wr<u64>(b + i * 8, c.x(19 + i));
    wr<u64>(b + 96, c.sp());
    for (int i = 0; i < 8; i++) { double d = c.d(8 + i); wr<double>(b + 104 + i * 8, d); }
    c.set_x(0, 0);
}
static void h_longjmp(Ctx &c) {
    u64 b = c.x(0);
    int v = (int)c.x(1);
    for (int i = 0; i < 12; i++) c.set_x(19 + i, rd<u64>(b + i * 8));
    c.set_sp(rd<u64>(b + 96));
    for (int i = 0; i < 8; i++) c.set_d(8 + i, rd<double>(b + 104 + i * 8));
    c.set_x(0, v ? v : 1);
    // the stub's RET jumps to the restored x30 = setjmp's return address
}

static double g_sincosf_dummy;
static void h_sincosf(Ctx &c) {
    float a = c.s(0);
    wr<float>(c.x(0), sinf(a));
    wr<float>(c.x(1), cosf(a));
}
static float g_modff(float v, u64 ip) { float i; float f = modff(v, &i); wr<float>(ip, i); return f; }
static double g_modf(double v, u64 ip) { double i; double f = modf(v, &i); wr<double>(ip, i); return f; }

static void h_cxa_atexit(Ctx &c) { c.set_x(0, 0); }
static void h_cxa_finalize(Ctx &) {}
static void h_cxa_thread_atexit(Ctx &c) { c.set_x(0, 0); }

// unambiguous versions of overloaded C++ functions
static u64 s_memchr(u64 p, int c, u64 n) { return gptr(memchr((const void *)p, c, n)); }
static u64 s_strchr(const char *p, int c) { return gptr(strchr(p, c)); }
static u64 s_strrchr(const char *p, int c) { return gptr(strrchr(p, c)); }
static u64 s_strstr(const char *a, const char *b) { return gptr(strstr(a, b)); }
static u64 s_strpbrk(const char *a, const char *b) { return gptr(strpbrk(a, b)); }
static float m_acosf(float x) { return acosf(x); }
static float m_atan2f(float y, float x) { return atan2f(y, x); }
static float m_atanf(float x) { return atanf(x); }
static double m_exp(double x) { return std::exp(x); }
static double m_fmod(double a, double b) { return std::fmod(a, b); }
static float m_fmodf(float a, float b) { return fmodf(a, b); }
static double m_log(double x) { return std::log(x); }
static double m_log10(double x) { return std::log10(x); }
static double m_pow(double a, double b) { return std::pow(a, b); }
static float m_powf(float a, float b) { return powf(a, b); }
static float m_sinf(float x) { return sinf(x); }
static float m_tanf(float x) { return tanf(x); }

// ---- registration -----------------------------------------------------------------------------
void register_libc() {
    build_ctype();
    elf_add_host_data("__sF", gptr(g_sF));
    elf_add_host_data("_ctype_", gptr(&g_ctype_ptr));
    elf_add_host_data("__stack_chk_guard", gptr(&g_stack_chk_guard));
    elf_add_host_data("timezone", gptr(&g_timezone));

    HOSTF("malloc", gmalloc);
    HOSTF("calloc", gcalloc);
    HOSTF("realloc", grealloc);
    HOSTF("free", gfree);
    HOSTF("posix_memalign", g_posix_memalign); HOSTF("memalign", g_memalign); HOSTF("aligned_alloc", g_memalign);
    HOSTF("malloc_usable_size", g_malloc_usable_size);

    HOST(memcpy); HOST(memmove); HOST(memset); HOST(memcmp); HOSTF("memchr", s_memchr);
    HOSTF("memrchr", g_memrchr);
    HOST(strlen); HOST(strcmp); HOST(strncmp); HOST(strcpy); HOST(strncpy); HOST(strcat);
    HOSTF("strchr", s_strchr); HOSTF("strrchr", s_strrchr); HOSTF("strstr", s_strstr); HOST(strspn); HOST(strcspn);
    HOSTF("strpbrk", s_strpbrk);
    HOSTF("strdup", g_strdup);
    HOSTF("strtok_r", g_strtok_r);
    HOSTF("strcasecmp", g_strcasecmp);
    HOSTF("strncasecmp", g_strncasecmp);
    HOST(strerror);
    HOSTF("strerror_r", g_strerror_r);
    HOSTF("basename", g_basename);
    HOSTF("fnmatch", g_fnmatch);
    HOSTC("__memcpy_chk", [](Ctx &c) { memcpy((void *)c.x(0), (void *)c.x(1), c.x(2)); });
    HOSTC("__memmove_chk", [](Ctx &c) { memmove((void *)c.x(0), (void *)c.x(1), c.x(2)); });
    HOSTC("__strlen_chk", [](Ctx &c) { c.set_x(0, strlen(gstr(c.x(0)))); });
    HOSTC("__strcpy_chk", [](Ctx &c) { strcpy((char *)c.x(0), gstr(c.x(1))); });
    HOSTC("__strcat_chk", [](Ctx &c) { strcat((char *)c.x(0), gstr(c.x(1))); });
    HOSTC("__strchr_chk", [](Ctx &c) { c.set_x(0, gptr(strchr(gstr(c.x(0)), (int)c.x(1)))); });

    // printf family
    HOSTC("printf", [](Ctx &c) { RegArgs a(c, 1); std::string s = guest_format(gstr(c.x(0)), a); glog("%s", s.c_str()); c.set_x(0, s.size()); });
    HOSTC("fprintf", [](Ctx &c) { RegArgs a(c, 2); std::string s = guest_format(gstr(c.x(1)), a); write_out(F(c.x(0)), s); c.set_x(0, s.size()); });
    HOSTC("vfprintf", [](Ctx &c) { VaArgs a(c.x(2)); std::string s = guest_format(gstr(c.x(1)), a); write_out(F(c.x(0)), s); c.set_x(0, s.size()); });
    HOSTC("sprintf", [](Ctx &c) { RegArgs a(c, 2); std::string s = guest_format(gstr(c.x(1)), a); memcpy((void *)c.x(0), s.c_str(), s.size() + 1); c.set_x(0, s.size()); });
    HOSTC("snprintf", [](Ctx &c) { RegArgs a(c, 3); std::string s = guest_format(gstr(c.x(2)), a); c.set_x(0, copy_out(c.x(0), c.x(1), s)); });
    HOSTC("vsnprintf", [](Ctx &c) { VaArgs a(c.x(3)); std::string s = guest_format(gstr(c.x(2)), a); c.set_x(0, copy_out(c.x(0), c.x(1), s)); });
    HOSTC("__vsnprintf_chk", [](Ctx &c) { VaArgs a(c.x(5)); std::string s = guest_format(gstr(c.x(4)), a); c.set_x(0, copy_out(c.x(0), c.x(1), s)); });
    HOSTC("asprintf", [](Ctx &c) { RegArgs a(c, 2); std::string s = guest_format(gstr(c.x(1)), a); wr<u64>(c.x(0), gptr(gstrdup(s.c_str()))); c.set_x(0, s.size()); });
    HOSTC("vasprintf", [](Ctx &c) { VaArgs a(c.x(2)); std::string s = guest_format(gstr(c.x(1)), a); wr<u64>(c.x(0), gptr(gstrdup(s.c_str()))); c.set_x(0, s.size()); });
    HOSTC("sscanf", [](Ctx &c) { RegArgs a(c, 2); c.set_x(0, (u64)(i64)guest_scan(gstr(c.x(0)), gstr(c.x(1)), a)); });
    HOSTC("vsscanf", [](Ctx &c) { VaArgs a(c.x(2)); c.set_x(0, (u64)(i64)guest_scan(gstr(c.x(0)), gstr(c.x(1)), a)); });
    HOSTC("swprintf", [](Ctx &c) {   // wide printf: narrow the format, format, widen the result
        std::string fmt = wnarrow(c.x(2), nullptr);
        RegArgs a(c, 3);
        std::string s = guest_format(fmt.c_str(), a);
        u64 d = c.x(0), n = c.x(1);
        if (!n) { c.set_x(0, (u64)-1); return; }
        u64 m = s.size() < n - 1 ? s.size() : n - 1;
        for (u64 i = 0; i < m; i++) wr<u32>(d + i * 4, (u8)s[i]);
        wr<u32>(d + m * 4, 0);
        c.set_x(0, s.size() < n ? s.size() : (u64)-1);
    });

    // stdio
    HOSTF("fopen", g_fopen); HOSTF("fclose", g_fclose); HOSTF("fread", g_fread); HOSTF("fwrite", g_fwrite);
    HOSTF("fseek", g_fseek); HOSTF("fseeko", g_fseek); HOSTF("ftell", g_ftell); HOSTF("ftello", g_ftell);
    HOSTF("fflush", g_fflush); HOSTF("feof", g_feof); HOSTF("ferror", g_ferror); HOSTF("clearerr", g_clearerr);
    HOSTF("rewind", g_rewind); HOSTF("fgetc", g_fgetc); HOSTF("getc", g_fgetc); HOSTF("ungetc", g_ungetc);
    HOSTF("fgets", g_fgets); HOSTF("fputc", g_fputc); HOSTF("fputs", g_fputs); HOSTF("fileno", g_fileno);
    HOSTF("setbuf", g_setbuf); HOSTF("setvbuf", g_setvbuf); HOSTF("fdopen", g_fdopen); HOSTF("perror", g_perror);

    // numbers
    HOSTF("atoi", g_atoi); HOSTF("atol", g_atol); HOSTF("atoll", g_atol); HOSTF("atof", g_atof);
    HOSTF("strtol", g_strtol); HOSTF("strtoll", g_strtol); HOSTF("strtoul", g_strtoul); HOSTF("strtoull", g_strtoul);
    HOSTF("strtod", g_strtod); HOSTF("strtof", g_strtof);
    HOSTC("strtold", h_strtold);
    HOSTC("strtold_l", h_strtold);
    HOSTF("strtoll_l", l_strtoll); HOSTF("strtoull_l", l_strtoull);
    HOSTF("wcstol", g_wcstol); HOSTF("wcstoll", g_wcstol); HOSTF("wcstoul", g_wcstoul); HOSTF("wcstoull", g_wcstoul);
    HOSTF("wcstod", g_wcstod); HOSTF("wcstof", g_wcstof);
    HOSTC("wcstold", [](Ctx &c) { double v = g_wcstod(c.x(0), c.x(1)); u64 q[2]; double_to_quad(v, q); c.set_v(0, q); });

    // wide / multibyte
    HOSTF("wcslen", g_wcslen); HOSTF("wmemchr", g_wmemchr); HOSTF("wmemcmp", g_wmemcmp); HOSTF("wmemcpy", g_wmemcpy);
    HOSTF("wmemmove", g_wmemmove); HOSTF("wmemset", g_wmemset);
    HOSTF("mbrtowc", g_mbrtowc); HOSTF("mbtowc", g_mbtowc); HOSTF("mbrlen", g_mbrlen); HOSTF("wcrtomb", g_wcrtomb);
    HOSTF("mbsnrtowcs", g_mbsnrtowcs); HOSTF("mbsrtowcs", g_mbsrtowcs); HOSTF("wcsnrtombs", g_wcsnrtombs);
    HOSTF("btowc", g_btowc); HOSTF("wctob", g_wctob);

    // ctype + locale
    HOSTF("isprint", a_isprint); HOSTF("isspace", a_isspace); HOSTF("tolower", a_tolower);
    HOSTF("isdigit_l", l_isdigit); HOSTF("islower_l", l_islower); HOSTF("isupper_l", l_isupper); HOSTF("isxdigit_l", l_isxdigit);
    HOSTF("tolower_l", l_tolower); HOSTF("toupper_l", l_toupper);
    HOSTF("iswalpha_l", lw_isalpha); HOSTF("iswblank_l", lw_isblank); HOSTF("iswcntrl_l", lw_iscntrl); HOSTF("iswdigit_l", lw_isdigit);
    HOSTF("iswlower_l", lw_islower); HOSTF("iswprint_l", lw_isprint); HOSTF("iswpunct_l", lw_ispunct); HOSTF("iswspace_l", lw_isspace);
    HOSTF("iswupper_l", lw_isupper); HOSTF("iswxdigit_l", lw_isxdigit); HOSTF("towlower_l", lw_tolower); HOSTF("towupper_l", lw_toupper);
    HOSTF("strcoll_l", l_strcoll); HOSTF("strxfrm_l", l_strxfrm); HOSTF("wcscoll_l", l_wcscoll); HOSTF("wcsxfrm_l", l_wcsxfrm);
    HOSTF("newlocale", g_newlocale); HOSTF("freelocale", g_freelocale); HOSTF("uselocale", g_uselocale);
    HOSTF("setlocale", g_setlocale); HOSTF("localeconv", g_localeconv); HOSTF("__ctype_get_mb_cur_max", g_mb_cur_max);

    // math
    HOSTF("acosf", m_acosf); HOSTF("atan2f", m_atan2f); HOSTF("atanf", m_atanf); HOSTF("exp", m_exp);
    HOSTF("fmod", m_fmod); HOSTF("fmodf", m_fmodf); HOSTF("log", m_log); HOSTF("log10", m_log10);
    HOSTF("pow", m_pow); HOSTF("powf", m_powf); HOSTF("sinf", m_sinf); HOSTF("tanf", m_tanf);
    HOSTF("modf", g_modf); HOSTF("modff", g_modff);
    HOSTC("sincosf", h_sincosf);
    (void)g_sincosf_dummy;

    // misc
    HOSTF("rand", g_rand); HOSTF("srand", g_srand); HOSTF("random", g_random); HOSTF("srand48", g_srand48);
    HOSTF("qsort", g_qsort);
    HOSTC("__assert2", h_assert2);
    HOSTC("__stack_chk_fail", h_stack_chk_fail);
    HOSTC("abort", h_abort);
    HOSTC("exit", h_exit);
    HOSTC("_exit", h_exit);
    HOSTC("android_set_abort_message", [](Ctx &c) { glog("[game] abort message: %s\n", gstr(c.x(0))); });
    HOSTC("__android_log_write", [](Ctx &c) { android_log((int)c.x(0), gstr(c.x(1)), gstr(c.x(2))); c.set_x(0, 1); });
    HOSTC("__android_log_print", [](Ctx &c) { RegArgs a(c, 3); android_log((int)c.x(0), gstr(c.x(1)), guest_format(gstr(c.x(2)), a)); c.set_x(0, 1); });
    HOSTC("__android_log_vprint", [](Ctx &c) { VaArgs a(c.x(3)); android_log((int)c.x(0), gstr(c.x(1)), guest_format(gstr(c.x(2)), a)); c.set_x(0, 1); });
    HOSTC("openlog", [](Ctx &) {});
    HOSTC("closelog", [](Ctx &) {});
    HOSTC("syslog", [](Ctx &c) { RegArgs a(c, 2); android_log(4, "syslog", guest_format(gstr(c.x(1)), a)); });
    HOSTC("__cxa_atexit", h_cxa_atexit);
    HOSTC("__cxa_finalize", h_cxa_finalize);
    HOSTC("__cxa_thread_atexit_impl", h_cxa_thread_atexit);
    HOSTC("setjmp", h_setjmp);
    HOSTC("longjmp", h_longjmp);
    HOSTC("siglongjmp", h_longjmp);
}
