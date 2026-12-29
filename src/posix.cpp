// posix.cpp -- files, folders, time, process, memory mapping, dynamic loading, network.
// Struct layouts are converted to/from bionic's ARM64 layouts explicitly.
#include "host.h"
#include "calendar.h"
#include "net.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <set>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#include <windows.h>
#else
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <linux/futex.h>
#endif

namespace fs = std::filesystem;

std::string g_data_root = ".";
std::string g_profile_root;   // empty: no profiles, everything in g_data_root

// With a profile, files/ is split: the shared game data stays in g_data_root/files, everything
// else (who is logged in, tokens, settings, the town) goes to g_profile_root/files.
static bool shared_file(const std::string &rel) {   // rel: path below files/, e.g. "dlc/x/1"
    static const char *shared[] = {"core", "audio", "dlc", "dexopt", "DOWNLOADCACHE", "appVersion",
                                   "CachedTierOverrideV2", "dlcindexcodesave"};
    std::string first = rel.substr(0, rel.find('/'));
    for (const char *s : shared)
        if (first == s) return true;
    return false;
}
std::string files_path(const std::string &rel) {
    if (g_profile_root.empty() || shared_file(rel)) return g_data_root + "/files/" + rel;
    return g_profile_root + "/files/" + rel;
}

// ---- paths ------------------------------------------------------------------------------------
// The game only ever sees "/tsto/..." paths (we hand those out through JNI). Anything else is
// logged once and passed through.
void dlc_cache_fill(const std::string &rel, const std::string &host);   // dlc_cache.cpp
std::string loading_screen_redirect(const std::string &rel);           // loading_screen.cpp
std::string host_path(const char *gp) {
    if (!gp) return "";
    std::string p = gp;
    if (p.compare(0, 16, "/tsto/files/dlc/") == 0) {   // shared; unpacked from the DLC folder if needed
        std::string rel = p.substr(12), hp = files_path(rel);
        dlc_cache_fill(rel, hp);
        return hp;
    }
    if (p.compare(0, 31, "/tsto/files/core/core-splashes-") == 0) {   // the town date's loading screen
        std::string r = loading_screen_redirect(p.substr(12));
        if (!r.empty()) return r;
    }
    if (!g_profile_root.empty()) {
        if (p.compare(0, 12, "/tsto/files/") == 0) return files_path(p.substr(12));
        if (p == "/tsto/files") return g_profile_root + "/files";
    }
    if (p.compare(0, 6, "/tsto/") == 0 || p == "/tsto") return g_data_root + p.substr(5);
    if (!p.empty() && p[0] != '/') return p;   // relative: as is
    static std::mutex m;
    static std::map<std::string, int> seen;
    {
        std::lock_guard<std::mutex> lk(m);
        std::string dir = p.substr(0, p.find('/', 1));
        if (seen[dir]++ == 0) glog("[fs] path outside /tsto: %s\n", gp);
    }
#ifdef _WIN32
    return g_data_root + "/root" + p;
#else
    return p;
#endif
}

static int set_errno_ret(int e) { errno = e; return -1; }

// ---- stat -------------------------------------------------------------------------------------
static void put_stat(u64 st, u64 dev, u64 ino, u32 mode, u32 nlink, i64 size, i64 atime, i64 mtime, i64 ctime_) {
    memset((void *)st, 0, 128);
    wr<u64>(st + 0, dev);
    wr<u64>(st + 8, ino);
    wr<u32>(st + 16, mode);
    wr<u32>(st + 20, nlink);
    wr<i64>(st + 48, size);
    wr<i32>(st + 56, 4096);
    wr<i64>(st + 64, (size + 511) / 512);
    wr<i64>(st + 72, atime);
    wr<i64>(st + 88, mtime);
    wr<i64>(st + 104, ctime_);
}
static int stat_host(const std::string &hp, u64 st) {
#ifdef _WIN32
    struct _stat64 s;
    if (_stat64(hp.c_str(), &s)) return -1;
    u32 mode = (s.st_mode & _S_IFDIR) ? 0040755 : 0100644;
    put_stat(st, s.st_dev, s.st_ino, mode, 1, s.st_size, s.st_atime, s.st_mtime, s.st_ctime);
#else
    struct stat s;
    if (::stat(hp.c_str(), &s)) return -1;
    put_stat(st, s.st_dev, s.st_ino, s.st_mode, s.st_nlink, s.st_size, s.st_atime, s.st_mtime, s.st_ctime);
#endif
    return 0;
}
static int g_stat(const char *p, u64 st) { return stat_host(host_path(p), st); }
static int g_fstat(int fd, u64 st) {
#ifdef _WIN32
    struct _stat64 s;
    if (_fstat64(fd, &s)) return -1;
    u32 mode = (s.st_mode & _S_IFDIR) ? 0040755 : 0100644;
    put_stat(st, s.st_dev, s.st_ino, mode, 1, s.st_size, s.st_atime, s.st_mtime, s.st_ctime);
#else
    struct stat s;
    if (::fstat(fd, &s)) return -1;
    put_stat(st, s.st_dev, s.st_ino, s.st_mode, s.st_nlink, s.st_size, s.st_atime, s.st_mtime, s.st_ctime);
#endif
    return 0;
}
static int g_access(const char *p, int mode) {
    (void)mode;
    std::error_code ec;
    if (fs::exists(host_path(p), ec)) return 0;
    return set_errno_ret(ENOENT);
}

// ---- file descriptors -------------------------------------------------------------------------
static int conv_oflags(int g) {
    int h = 0;
    switch (g & 3) { case 0: h = O_RDONLY; break; case 1: h = O_WRONLY; break; default: h = O_RDWR; }
    if (g & 0100) h |= O_CREAT;
    if (g & 0200) h |= O_EXCL;
    if (g & 01000) h |= O_TRUNC;
    if (g & 02000) h |= O_APPEND;
#ifdef _WIN32
    h |= O_BINARY;
#else
    if (g & 04000) h |= O_NONBLOCK;
    if (g & 040000) h |= O_DIRECTORY;
    if (g & 02000000) h |= O_CLOEXEC;
#endif
    return h;
}
#ifdef _WIN32
// /dev/urandom and /dev/random (libc++'s random_device reads them): a handle on NUL whose reads
// are filled with random bytes from Windows
static int g_getentropy(u64 b, u64 n);
static std::mutex rnd_mutex;
static std::set<int> rnd_fds;
static bool is_rnd_fd(int fd) { std::lock_guard<std::mutex> lk(rnd_mutex); return rnd_fds.count(fd) != 0; }
#endif
static int g_open(const char *p, int flags, int mode) {
#ifdef _WIN32
    if (p && (!strcmp(p, "/dev/urandom") || !strcmp(p, "/dev/random"))) {
        int fd = _open("NUL", O_RDONLY | O_BINARY);
        if (fd >= 0) { std::lock_guard<std::mutex> lk(rnd_mutex); rnd_fds.insert(fd); }
        return fd;
    }
#endif
    std::string hp = host_path(p);
#ifdef _WIN32
    int fd = _open(hp.c_str(), conv_oflags(flags), _S_IREAD | _S_IWRITE);
    (void)mode;
#else
    int fd = ::open(hp.c_str(), conv_oflags(flags), mode ? mode : 0644);
#endif
    if (g_trace || fd < 0) glog("[fs] open %s flags %o -> %d\n", p, flags, fd);
    return fd;
}
static int g_open2(const char *p, int flags) { return g_open(p, flags, 0644); }
static int g_close(int fd) {
    if (vsock_is(fd)) return vsock_close(fd);
#ifdef _WIN32
    { std::lock_guard<std::mutex> lk(rnd_mutex); rnd_fds.erase(fd); }
    return _close(fd);
#else
    return ::close(fd);
#endif
}
static i64 g_read(int fd, u64 buf, u64 n) {
    if (vsock_is(fd)) return vsock_read(fd, (u8 *)buf, n);
#ifdef _WIN32
    if (is_rnd_fd(fd)) { g_getentropy(buf, n); return (i64)n; }
    return _read(fd, (void *)buf, (unsigned)n);
#else
    return ::read(fd, (void *)buf, n);
#endif
}
static i64 g_read_chk(int fd, u64 buf, u64 n, u64) { return g_read(fd, buf, n); }
static i64 g_write(int fd, u64 buf, u64 n) {
    if (vsock_is(fd)) return vsock_write(fd, (const u8 *)buf, n);
    if (fd == 1 || fd == 2) { std::string s((const char *)buf, n); glog("%s", s.c_str()); return (i64)n; }
#ifdef _WIN32
    return _write(fd, (const void *)buf, (unsigned)n);
#else
    return ::write(fd, (const void *)buf, n);
#endif
}
static i64 g_lseek(int fd, i64 off, int wh) {
#ifdef _WIN32
    return _lseeki64(fd, off, wh);
#else
    return ::lseek(fd, off, wh);
#endif
}
static int g_ftruncate(int fd, i64 len) {
#ifdef _WIN32
    return _chsize_s(fd, len) ? -1 : 0;
#else
    return ::ftruncate(fd, len);
#endif
}
static int g_truncate(const char *p, i64 len) { std::error_code ec; fs::resize_file(host_path(p), len, ec); return ec ? -1 : 0; }
static int g_fsync(int fd) {
#ifdef _WIN32
    return _commit(fd);
#else
    return ::fsync(fd);
#endif
}
static int g_dup2(int a, int b) {
#ifdef _WIN32
    return _dup2(a, b);
#else
    return ::dup2(a, b);
#endif
}
static int g_pipe(u64 fds) {
    int f[2];
#ifdef _WIN32
    if (_pipe(f, 65536, O_BINARY)) return -1;
#else
    if (::pipe(f)) return -1;
#endif
    wr<i32>(fds, f[0]);
    wr<i32>(fds + 4, f[1]);
    return 0;
}
static int g_fcntl(int fd, int cmd, u64 arg) {
    if (vsock_is(fd)) return vsock_fcntl(fd, cmd, arg);
#ifndef _WIN32
    if (cmd == 3) {   // F_GETFL
        int h = ::fcntl(fd, F_GETFL);
        if (h < 0) return h;
        int g = h & 3;
        if (h & O_NONBLOCK) g |= 04000;
        if (h & O_APPEND) g |= 02000;
        return g;
    }
    if (cmd == 4) {   // F_SETFL
        int h = ::fcntl(fd, F_GETFL);
        if (arg & 04000) h |= O_NONBLOCK; else h &= ~O_NONBLOCK;
        return ::fcntl(fd, F_SETFL, h);
    }
#endif
    (void)fd; (void)arg;
    return 0;   // F_GETFD/F_SETFD etc.
}
static int g_ioctl(int fd, u64 req, u64 arg) {
    if (vsock_is(fd) && req == 0x5421) return vsock_fcntl(fd, 4, rd<i32>(arg) ? 04000 : 0);   // FIONBIO
    if (vsock_is(fd) && req == 0x541B) { wr<i32>(arg, 0); return 0; }                          // FIONREAD
    return set_errno_ret(ENOTTY);
}
static i64 g_sendfile(int out, int in, u64 offp, u64 count) {
    std::vector<u8> buf(count < (1 << 20) ? count : (1 << 20));
    if (offp) g_lseek(in, rd<i64>(offp), SEEK_SET);
    i64 total = 0;
    while ((u64)total < count) {
        i64 n = g_read(in, gptr(buf.data()), std::min<u64>(buf.size(), count - total));
        if (n <= 0) break;
        if (g_write(out, gptr(buf.data()), n) != n) break;
        total += n;
    }
    if (offp) wr<i64>(offp, rd<i64>(offp) + total);
    return total;
}

// ---- folders ----------------------------------------------------------------------------------
static int g_mkdir(const char *p, u32) { std::error_code ec; if (fs::exists(host_path(p), ec)) return set_errno_ret(EEXIST); return fs::create_directory(host_path(p), ec) ? 0 : set_errno_ret(ENOENT); }
static int g_rmdir(const char *p) { std::error_code ec; return fs::remove(host_path(p), ec) ? 0 : set_errno_ret(ENOENT); }
static int g_unlink(const char *p) { std::error_code ec; return fs::remove(host_path(p), ec) ? 0 : set_errno_ret(ENOENT); }
static int g_rename(const char *a, const char *b) { std::error_code ec; fs::rename(host_path(a), host_path(b), ec); return ec ? set_errno_ret(ENOENT) : 0; }
static int g_chdir(const char *) { return 0; }
static u64 g_getcwd(u64 buf, u64 n) {
    const char *cwd = "/tsto/files";
    if (!buf) return gptr(gstrdup(cwd));
    if (n < strlen(cwd) + 1) { errno = ERANGE; return 0; }
    strcpy((char *)buf, cwd);
    return buf;
}
static u64 g_realpath(const char *p, u64 out) {
    std::string s = p;   // the game's paths are already absolute and clean
    if (!out) return gptr(gstrdup(s.c_str()));
    snprintf((char *)out, 4096, "%s", s.c_str());
    return out;
}
static i64 g_readlink(const char *, u64, u64) { return set_errno_ret(EINVAL); }
static int g_symlink(const char *, const char *) { return set_errno_ret(EPERM); }
static int g_link(const char *a, const char *b) { std::error_code ec; fs::copy_file(host_path(a), host_path(b), ec); return ec ? -1 : 0; }
static int g_zero() { return 0; }

struct GDir {
    std::vector<std::pair<std::string, u8>> entries;
    size_t pos = 0;
    u8 dirent[280];
};
static u64 g_opendir(const char *p) {
    std::error_code ec;
    std::string hp = host_path(p);
    if (!fs::is_directory(hp, ec)) { errno = ENOENT; return 0; }
    GDir *d = new GDir;
    d->entries.push_back({".", 4});
    d->entries.push_back({"..", 4});
    for (auto &e : fs::directory_iterator(hp, ec)) d->entries.push_back({e.path().filename().string(), (u8)(e.is_directory() ? 4 : 8)});
    return gptr(d);
}
static u64 g_readdir(u64 h) {
    GDir *d = (GDir *)h;
    if (!d || d->pos >= d->entries.size()) return 0;
    auto &e = d->entries[d->pos++];
    memset(d->dirent, 0, sizeof d->dirent);
    wr<u64>(gptr(d->dirent), d->pos);
    wr<i64>(gptr(d->dirent) + 8, (i64)d->pos);
    wr<u16>(gptr(d->dirent) + 16, 280);
    d->dirent[18] = e.second;
    snprintf((char *)d->dirent + 19, 256, "%s", e.first.c_str());
    return gptr(d->dirent);
}
static int g_closedir(u64 h) { delete (GDir *)h; return 0; }
static u64 g_fts_open(u64, int, u64) { errno = B_ENOSYS; return 0; }
static int g_statvfs(const char *, u64 b) {
    memset((void *)b, 0, 112);
    wr<u64>(b + 0, 4096);              // f_bsize
    wr<u64>(b + 8, 4096);              // f_frsize
    wr<u64>(b + 16, 64ull << 20);      // f_blocks (256 GB)
    wr<u64>(b + 24, 32ull << 20);      // f_bfree
    wr<u64>(b + 32, 32ull << 20);      // f_bavail
    wr<u64>(b + 40, 1 << 20);
    wr<u64>(b + 48, 1 << 20);
    wr<u64>(b + 56, 1 << 20);
    wr<u64>(b + 80, 255);              // f_namemax
    return 0;
}
static i64 g_pathconf(const char *, int) { return 4096; }

// ---- time -------------------------------------------------------------------------------------
// the town's time: the real time minus the content calendar's offset (calendar.h)
static i64 now_ns_real() { using namespace std::chrono; return duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count() - calendar_offset_ms() * 1000000; }
static i64 now_ns_mono() { using namespace std::chrono; return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count(); }
static i64 g_time(u64 t) { i64 v = now_ns_real() / 1000000000; if (t) wr<i64>(t, v); return v; }
static int g_gettimeofday(u64 tv, u64) {
    i64 ns = now_ns_real();
    if (tv) { wr<i64>(tv, ns / 1000000000); wr<i64>(tv + 8, (ns / 1000) % 1000000); }
    return 0;
}
static int g_clock_gettime(int clk, u64 ts) {
    i64 ns = (clk == 0 || clk == 5) ? now_ns_real() : now_ns_mono();
    wr<i64>(ts, ns / 1000000000);
    wr<i64>(ts + 8, ns % 1000000000);
    return 0;
}
static int g_nanosleep(u64 req, u64) {
    i64 ns = rd<i64>(req) * 1000000000 + rd<i64>(req + 8);
    std::this_thread::sleep_for(std::chrono::nanoseconds(ns));
    return 0;
}
static int g_usleep(u32 us) { std::this_thread::sleep_for(std::chrono::microseconds(us)); return 0; }
static u32 g_sleep(u32 s) { std::this_thread::sleep_for(std::chrono::seconds(s)); return 0; }

// bionic struct tm: 9 ints, then long tm_gmtoff (offset 40), const char *tm_zone (offset 48)
static struct tm tm_in(u64 a) {
    struct tm t{};
    t.tm_sec = rd<i32>(a); t.tm_min = rd<i32>(a + 4); t.tm_hour = rd<i32>(a + 8); t.tm_mday = rd<i32>(a + 12);
    t.tm_mon = rd<i32>(a + 16); t.tm_year = rd<i32>(a + 20); t.tm_wday = rd<i32>(a + 24); t.tm_yday = rd<i32>(a + 28);
    t.tm_isdst = rd<i32>(a + 32);
    return t;
}
static i64 local_offset(i64 t) {
    time_t tt = (time_t)t;
    struct tm l{}, g{};
#ifdef _WIN32
    localtime_s(&l, &tt); gmtime_s(&g, &tt);
#else
    localtime_r(&tt, &l); gmtime_r(&tt, &g);
#endif
    l.tm_isdst = 0; g.tm_isdst = 0;
    return (i64)difftime(mktime(&l), mktime(&g));
}
static const char *k_zone_local = "LOCAL", *k_zone_utc = "UTC";
static void tm_out(const struct tm &t, u64 a, i64 gmtoff, bool utc) {
    wr<i32>(a, t.tm_sec); wr<i32>(a + 4, t.tm_min); wr<i32>(a + 8, t.tm_hour); wr<i32>(a + 12, t.tm_mday);
    wr<i32>(a + 16, t.tm_mon); wr<i32>(a + 20, t.tm_year); wr<i32>(a + 24, t.tm_wday); wr<i32>(a + 28, t.tm_yday);
    wr<i32>(a + 32, t.tm_isdst); wr<i32>(a + 36, 0);
    wr<i64>(a + 40, gmtoff);
    wr<u64>(a + 48, gptr(utc ? k_zone_utc : k_zone_local));
}
static u64 g_localtime_r(u64 tp, u64 out) {
    time_t tt = (time_t)rd<i64>(tp);
    struct tm t{};
#ifdef _WIN32
    localtime_s(&t, &tt);
#else
    localtime_r(&tt, &t);
#endif
    tm_out(t, out, local_offset(tt), false);
    return out;
}
static u64 g_gmtime_r(u64 tp, u64 out) {
    time_t tt = (time_t)rd<i64>(tp);
    struct tm t{};
#ifdef _WIN32
    gmtime_s(&t, &tt);
#else
    gmtime_r(&tt, &t);
#endif
    tm_out(t, out, 0, true);
    return out;
}
static thread_local u8 tm_buf[56];
static u64 g_localtime(u64 tp) { return g_localtime_r(tp, gptr(tm_buf)); }
static u64 g_gmtime(u64 tp) { return g_gmtime_r(tp, gptr(tm_buf)); }
static i64 g_mktime(u64 a) {
    struct tm t = tm_in(a);
    time_t r = mktime(&t);
    tm_out(t, a, local_offset(r), false);
    return r;
}
static double g_difftime(i64 a, i64 b) { return (double)(a - b); }

static const char *k_wday[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
static const char *k_mon[] = {"January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December"};
static std::string fmt_time(const char *f, u64 ta) {
    struct tm t = tm_in(ta);
    i64 gmtoff = rd<i64>(ta + 40);
    std::string o;
    char b[64];
    for (; *f; f++) {
        if (*f != '%') { o += *f; continue; }
        f++;
        while (*f == 'E' || *f == 'O' || *f == '-' || *f == '_' || *f == '0') f++;
        switch (*f) {
        case 'a': o += std::string(k_wday[(t.tm_wday % 7 + 7) % 7]).substr(0, 3); break;
        case 'A': o += k_wday[(t.tm_wday % 7 + 7) % 7]; break;
        case 'b': case 'h': o += std::string(k_mon[(t.tm_mon % 12 + 12) % 12]).substr(0, 3); break;
        case 'B': o += k_mon[(t.tm_mon % 12 + 12) % 12]; break;
        case 'c': snprintf(b, sizeof b, "%.3s %.3s %2d %02d:%02d:%02d %d", k_wday[(t.tm_wday + 7) % 7], k_mon[(t.tm_mon + 12) % 12], t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec, t.tm_year + 1900); o += b; break;
        case 'C': snprintf(b, sizeof b, "%02d", (t.tm_year + 1900) / 100); o += b; break;
        case 'd': snprintf(b, sizeof b, "%02d", t.tm_mday); o += b; break;
        case 'D': snprintf(b, sizeof b, "%02d/%02d/%02d", t.tm_mon + 1, t.tm_mday, t.tm_year % 100); o += b; break;
        case 'e': snprintf(b, sizeof b, "%2d", t.tm_mday); o += b; break;
        case 'F': snprintf(b, sizeof b, "%d-%02d-%02d", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday); o += b; break;
        case 'H': snprintf(b, sizeof b, "%02d", t.tm_hour); o += b; break;
        case 'I': snprintf(b, sizeof b, "%02d", (t.tm_hour + 11) % 12 + 1); o += b; break;
        case 'j': snprintf(b, sizeof b, "%03d", t.tm_yday + 1); o += b; break;
        case 'm': snprintf(b, sizeof b, "%02d", t.tm_mon + 1); o += b; break;
        case 'M': snprintf(b, sizeof b, "%02d", t.tm_min); o += b; break;
        case 'n': o += '\n'; break;
        case 'p': o += t.tm_hour < 12 ? "AM" : "PM"; break;
        case 'r': snprintf(b, sizeof b, "%02d:%02d:%02d %s", (t.tm_hour + 11) % 12 + 1, t.tm_min, t.tm_sec, t.tm_hour < 12 ? "AM" : "PM"); o += b; break;
        case 'R': snprintf(b, sizeof b, "%02d:%02d", t.tm_hour, t.tm_min); o += b; break;
        case 'S': snprintf(b, sizeof b, "%02d", t.tm_sec); o += b; break;
        case 's': { struct tm c = t; snprintf(b, sizeof b, "%lld", (long long)mktime(&c)); o += b; break; }
        case 't': o += '\t'; break;
        case 'T': snprintf(b, sizeof b, "%02d:%02d:%02d", t.tm_hour, t.tm_min, t.tm_sec); o += b; break;
        case 'u': snprintf(b, sizeof b, "%d", t.tm_wday == 0 ? 7 : t.tm_wday); o += b; break;
        case 'w': snprintf(b, sizeof b, "%d", t.tm_wday); o += b; break;
        case 'x': snprintf(b, sizeof b, "%02d/%02d/%02d", t.tm_mon + 1, t.tm_mday, t.tm_year % 100); o += b; break;
        case 'X': snprintf(b, sizeof b, "%02d:%02d:%02d", t.tm_hour, t.tm_min, t.tm_sec); o += b; break;
        case 'y': snprintf(b, sizeof b, "%02d", t.tm_year % 100); o += b; break;
        case 'Y': snprintf(b, sizeof b, "%d", t.tm_year + 1900); o += b; break;
        case 'z': snprintf(b, sizeof b, "%c%02d%02d", gmtoff < 0 ? '-' : '+', (int)(llabs(gmtoff) / 3600), (int)(llabs(gmtoff) / 60 % 60)); o += b; break;
        case 'Z': { u64 z = rd<u64>(ta + 48); o += z ? gstr(z) : "UTC"; break; }
        case '%': o += '%'; break;
        case 0: return o;
        default: o += '%'; o += *f; break;
        }
    }
    return o;
}
static u64 g_strftime(u64 s, u64 max, const char *f, u64 t) {
    std::string o = fmt_time(f, t);
    if (o.size() + 1 > max) return 0;
    memcpy((void *)s, o.c_str(), o.size() + 1);
    return o.size();
}
static u64 g_strftime_l(u64 s, u64 max, const char *f, u64 t, u64) { return g_strftime(s, max, f, t); }
static thread_local char asc_buf[64];
static u64 g_asctime(u64 t) { std::string o = fmt_time("%a %b %e %H:%M:%S %Y\n", t); snprintf(asc_buf, sizeof asc_buf, "%s", o.c_str()); return gptr(asc_buf); }
static u64 g_ctime(u64 tp) { u8 tmp[56]; g_localtime_r(tp, gptr(tmp)); return g_asctime(gptr(tmp)); }
static int g_utimes(const char *, u64) { return 0; }

// ---- process ----------------------------------------------------------------------------------
static int g_getpid() { return 4242; }
static int g_gettid() { return (int)cpu_thread_id(); }
static u32 g_geteuid() { return 10123; }
static int g_fail_nosys() { return set_errno_ret(B_ENOSYS); }
static int g_kill(int pid, int sig) { glog("[game] kill(%d, %d)\n", pid, sig); return 0; }
static int g_raise(int sig) { glog("[game] raise(%d)\n", sig); if (sig == 6 || sig == 11) exit(1); return 0; }
static u64 g_getauxval(u64 type) {
    if (type == 16) return 0x3;   // AT_HWCAP: FP + ASIMD
    if (type == 26) return 0;     // AT_HWCAP2
    if (type == 6) return 4096;   // AT_PAGESZ
    return 0;
}
static i64 g_sysconf(int name) {
    switch (name) {
    case 0x27: case 0x28: return 4096;                                    // _SC_PAGESIZE
    case 0x60: case 0x61: return (i64)std::thread::hardware_concurrency(); // _SC_NPROCESSORS_*
    case 0x62: return 2ll << 20;                                           // _SC_PHYS_PAGES (8 GB)
    case 0x63: return 1ll << 20;
    case 0x06: return 100;                                                 // _SC_CLK_TCK
    case 0x0b: return 1024;                                                // _SC_OPEN_MAX
    }
    glog("[game] sysconf(%#x) unknown\n", name);
    return -1;
}
static int g_uname(u64 b) {
    memset((void *)b, 0, 65 * 6);
    strcpy((char *)b, "Linux");
    strcpy((char *)b + 65, "localhost");
    strcpy((char *)b + 130, "4.19.0");
    strcpy((char *)b + 195, "#1 SMP PREEMPT");
    strcpy((char *)b + 260, "aarch64");
    return 0;
}
static u64 g_getenv(const char *name) {
    static const char *tmp = "/tsto/cache";
    if (!strcmp(name, "TMPDIR")) return gptr(tmp);
    return 0;
}
static int g_gethostname(u64 b, u64 n) { snprintf((char *)b, n, "localhost"); return 0; }
static int g_getpwuid_r(u32, u64, u64, u64, u64 result) { wr<u64>(result, 0); return ENOENT; }
static int g_getentropy(u64 b, u64 n) {
    static std::random_device rd_;
    for (u64 i = 0; i < n; i++) wr<u8>(b + i, (u8)rd_());
    return 0;
}

// futex for libc++'s atomic wait (ARM64 syscall numbers)
#ifdef _WIN32
#pragma comment(lib, "synchronization")
#endif
static void h_syscall(Ctx &c) {
    u64 nr = c.x(0);
    if (nr == 178) { c.set_x(0, cpu_thread_id()); return; }       // gettid
    if (nr == 278) { g_getentropy(c.x(1), c.x(2)); c.set_x(0, c.x(2)); return; }   // getrandom
    if (nr == 98) {   // futex(uaddr, op, val, timeout)
        u64 ua = c.x(1);
        int op = (int)c.x(2) & 0x7F;
        u32 val = (u32)c.x(3);
        if (op == 0) {   // FUTEX_WAIT
#ifdef _WIN32
            WaitOnAddress((volatile void *)ua, &val, 4, c.x(4) ? 1 : INFINITE);
#else
            syscall(SYS_futex, (u32 *)ua, FUTEX_WAIT_PRIVATE, val, c.x(4) ? (void *)c.x(4) : nullptr, nullptr, 0);
#endif
            c.set_x(0, 0);
        } else if (op == 1) {   // FUTEX_WAKE
#ifdef _WIN32
            if (val == 1) WakeByAddressSingle((void *)ua); else WakeByAddressAll((void *)ua);
#else
            syscall(SYS_futex, (u32 *)ua, FUTEX_WAKE_PRIVATE, val, nullptr, nullptr, 0);
#endif
            c.set_x(0, 0);
        } else {
            c.set_x(0, (u64)-1);
        }
        return;
    }
    glog("[game] syscall(%llu) not supported\n", (unsigned long long)nr);
    errno = B_ENOSYS;
    c.set_x(0, (u64)-1);
}

// signals: the game installs crash handlers; we keep them out
static int g_sigemptyset(u64 s) { wr<u64>(s, 0); return 0; }
static int g_sigfillset(u64 s) { wr<u64>(s, ~0ull); return 0; }
static int g_sigaddset(u64 s, int n) { wr<u64>(s, rd<u64>(s) | (1ull << ((n - 1) & 63))); return 0; }
static int g_sigdelset(u64 s, int n) { wr<u64>(s, rd<u64>(s) & ~(1ull << ((n - 1) & 63))); return 0; }
static int g_sigaction(int, u64, u64 old) { if (old) memset((void *)old, 0, 32); return 0; }
static u64 g_signal(int, u64) { return 0; }
static int g_sigprocmask(int, u64, u64 old) { if (old) wr<u64>(old, 0); return 0; }

// ---- memory mapping ---------------------------------------------------------------------------
static std::mutex map_mutex;
static std::map<u64, u64> mappings;   // base -> size
static void *os_alloc(size_t n) {
#ifdef _WIN32
    return VirtualAlloc(nullptr, n, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
    void *p = ::mmap(nullptr, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? nullptr : p;
#endif
}
static void os_free(void *p, size_t n) {
#ifdef _WIN32
    (void)n;
    VirtualFree(p, 0, MEM_RELEASE);
#else
    ::munmap(p, n);
#endif
}
static u64 g_mmap(u64 addr, u64 len, int prot, int flags, int fd, i64 off) {
    (void)addr; (void)prot;
    u64 size = (len + 4095) & ~4095ull;
    void *p = os_alloc(size);
    if (!p) { errno = ENOMEM; return ~0ull; }
    if (!(flags & 0x20) && fd >= 0) {   // file mapping: copy the file in
        i64 save = g_lseek(fd, 0, SEEK_CUR);
        g_lseek(fd, off, SEEK_SET);
        u64 got = 0;
        while (got < len) {
            i64 n = g_read(fd, gptr(p) + got, len - got);
            if (n <= 0) break;
            got += n;
        }
        g_lseek(fd, save, SEEK_SET);
    }
    std::lock_guard<std::mutex> lk(map_mutex);
    mappings[gptr(p)] = size;
    return gptr(p);
}
static int g_munmap(u64 addr, u64 len) {
    std::lock_guard<std::mutex> lk(map_mutex);
    auto it = mappings.find(addr);
    if (it == mappings.end()) return 0;   // partial unmaps are ignored
    (void)len;
    os_free((void *)it->first, it->second);
    mappings.erase(it);
    return 0;
}
static u64 g_mremap(u64 old, u64 oldlen, u64 newlen, int) {
    u64 n = g_mmap(0, newlen, 3, 0x22, -1, 0);
    if (n == ~0ull) return n;
    memcpy((void *)n, (void *)old, oldlen < newlen ? oldlen : newlen);
    g_munmap(old, oldlen);
    return n;
}

// ---- dynamic loading --------------------------------------------------------------------------
static const char *dl_err = nullptr;
static u8 host_lib_handle[16];
static u64 g_dlopen(const char *name, int) {
    if (!name) return gptr(host_lib_handle);
    const char *base = strrchr(name, '/') ? strrchr(name, '/') + 1 : name;
    if (Module *m = elf_find(base)) return gptr(m);
    static const char *host_libs[] = {"libGLESv2.so", "libGLESv1_CM.so", "libGLESv3.so", "libEGL.so", "libandroid.so",
                                      "liblog.so", "libc.so", "libm.so", "libdl.so", "libz.so", "libOpenSLES.so", "libopenal.so"};
    for (const char *h : host_libs) if (!strcmp(base, h)) return gptr(host_lib_handle);
    glog("[dl] dlopen(%s) -> not available\n", name);
    dl_err = "library not found";
    return 0;
}
static u64 g_dlsym(u64 h, const char *name) {
    u64 a = 0;
    if (h && h != gptr(host_lib_handle) && h != ~0ull && h != 0) {
        for (Module *m : elf_modules()) if (gptr(m) == h) { a = elf_sym(m, name); break; }
    }
    if (!a) a = elf_sym_global(name);
    if (!a) { glog("[dl] dlsym(%s) -> not found\n", name); dl_err = "symbol not found"; }
    return a;
}
static int g_dlclose(u64) { return 0; }
static u64 g_dlerror() { const char *e = dl_err; dl_err = nullptr; return gptr(e); }
static void h_dl_iterate_phdr(Ctx &c) {
    u64 cb = c.x(0), data = c.x(1);
    struct Info { u64 addr, name, phdr; u16 phnum; u16 pad[3]; u64 adds, subs, tls_modid, tls_data; };
    int r = 0;
    for (Module *m : elf_modules()) {
        Info *i = (Info *)gcalloc(1, sizeof(Info));
        i->addr = m->base;
        i->name = gptr(m->name.c_str());
        i->phdr = m->phdr;
        i->phnum = m->phnum;
        i->adds = 1;
        r = (int)(i32)call_guest(cb, {gptr(i), sizeof(Info), data});
        gfree(i);
        if (r) break;
    }
    c.set_x(0, (u64)(i64)r);
}

// ---- network helpers (sockets themselves are in net.cpp) --------------------------------------
static int g_inet_pton(int af, const char *src, u64 dst) {
    if (af != 2) return 0;
    unsigned a, b, c, d;
    if (sscanf(src, "%u.%u.%u.%u", &a, &b, &c, &d) != 4 || a > 255 || b > 255 || c > 255 || d > 255) return 0;
    wr<u8>(dst, (u8)a); wr<u8>(dst + 1, (u8)b); wr<u8>(dst + 2, (u8)c); wr<u8>(dst + 3, (u8)d);
    return 1;
}
static u64 g_inet_ntop(int af, u64 src, u64 dst, u32 n) {
    if (af != 2) return 0;
    snprintf((char *)dst, n, "%u.%u.%u.%u", rd<u8>(src), rd<u8>(src + 1), rd<u8>(src + 2), rd<u8>(src + 3));
    return dst;
}
static u32 g_if_nametoindex(const char *) { return 0; }
static void h_fd_set(Ctx &c) { int fd = (int)c.x(0); u64 s = c.x(1); wr<u64>(s + (fd / 64) * 8, rd<u64>(s + (fd / 64) * 8) | (1ull << (fd % 64))); }
static void h_fd_isset(Ctx &c) { int fd = (int)c.x(0); u64 s = c.x(1); c.set_x(0, (rd<u64>(s + (fd / 64) * 8) >> (fd % 64)) & 1); }

static thread_local int tls_errno_dummy;
static void h_errno_loc(Ctx &c) { (void)tls_errno_dummy; c.set_x(0, gptr(&errno)); }

void register_posix() {
    HOSTC("__errno", h_errno_loc);
    HOSTF("stat", g_stat); HOSTF("lstat", g_stat); HOSTF("fstat", g_fstat); HOSTF("access", g_access);
    HOSTF("open", g_open); HOSTF("__open_2", g_open2); HOSTF("close", g_close); HOSTF("read", g_read);
    HOSTF("__read_chk", g_read_chk); HOSTF("write", g_write); HOSTF("lseek", g_lseek); HOSTF("lseek64", g_lseek);
    HOSTF("ftruncate", g_ftruncate); HOSTF("truncate", g_truncate); HOSTF("fsync", g_fsync); HOSTF("dup2", g_dup2);
    HOSTF("pipe", g_pipe); HOSTF("fcntl", g_fcntl); HOSTF("ioctl", g_ioctl); HOSTF("sendfile", g_sendfile);
    HOSTF("mkdir", g_mkdir); HOSTF("rmdir", g_rmdir); HOSTF("unlink", g_unlink); HOSTF("remove", g_unlink);
    HOSTF("rename", g_rename); HOSTF("chdir", g_chdir); HOSTF("getcwd", g_getcwd); HOSTF("realpath", g_realpath);
    HOSTF("readlink", g_readlink); HOSTF("symlink", g_symlink); HOSTF("link", g_link);
    HOSTF("chmod", g_zero); HOSTF("fchmod", g_zero); HOSTF("fchmodat", g_zero); HOSTF("fchown", g_zero);
    HOSTF("utimes", g_utimes); HOSTF("utimensat", g_zero);
    HOSTF("opendir", g_opendir); HOSTF("readdir", g_readdir); HOSTF("closedir", g_closedir);
    HOSTF("fts_open", g_fts_open); HOSTF("fts_read", g_fts_open); HOSTF("fts_close", g_zero);
    HOSTF("statvfs", g_statvfs); HOSTF("pathconf", g_pathconf);

    HOSTF("time", g_time); HOSTF("gettimeofday", g_gettimeofday); HOSTF("clock_gettime", g_clock_gettime);
    HOSTF("nanosleep", g_nanosleep); HOSTF("usleep", g_usleep); HOSTF("sleep", g_sleep);
    HOSTF("localtime_r", g_localtime_r); HOSTF("gmtime_r", g_gmtime_r); HOSTF("localtime", g_localtime);
    HOSTF("gmtime", g_gmtime); HOSTF("mktime", g_mktime); HOSTF("difftime", g_difftime);
    HOSTF("strftime", g_strftime); HOSTF("strftime_l", g_strftime_l); HOSTF("asctime", g_asctime); HOSTF("ctime", g_ctime);

    HOSTF("getpid", g_getpid); HOSTF("gettid", g_gettid); HOSTF("geteuid", g_geteuid);
    HOSTF("fork", g_fail_nosys); HOSTF("execl", g_fail_nosys); HOSTF("waitpid", g_fail_nosys);
    HOSTF("kill", g_kill); HOSTF("raise", g_raise); HOSTF("getauxval", g_getauxval); HOSTF("sysconf", g_sysconf);
    HOSTC("getpagesize", [](Ctx &c) { c.set_x(0, 4096); });
    HOSTF("uname", g_uname); HOSTF("getenv", g_getenv); HOSTF("gethostname", g_gethostname);
    HOSTF("getpwuid_r", g_getpwuid_r); HOSTF("getentropy", g_getentropy);
    HOSTC("syscall", h_syscall);
    HOSTF("sigemptyset", g_sigemptyset); HOSTF("sigfillset", g_sigfillset); HOSTF("sigaddset", g_sigaddset);
    HOSTF("sigdelset", g_sigdelset); HOSTF("sigaction", g_sigaction); HOSTF("signal", g_signal);
    HOSTF("sigprocmask", g_sigprocmask);

    HOSTF("mmap", g_mmap); HOSTF("munmap", g_munmap); HOSTF("mremap", g_mremap);
    HOSTF("mprotect", g_zero); HOSTF("madvise", g_zero); HOSTF("mlock", g_zero);

    HOSTF("dlopen", g_dlopen); HOSTF("dlsym", g_dlsym); HOSTF("dlclose", g_dlclose); HOSTF("dlerror", g_dlerror);
    HOSTC("dl_iterate_phdr", h_dl_iterate_phdr);

    HOSTF("inet_pton", g_inet_pton); HOSTF("inet_ntop", g_inet_ntop); HOSTF("if_nametoindex", g_if_nametoindex);
    HOSTC("__FD_SET_chk", h_fd_set);
    HOSTC("__FD_ISSET_chk", h_fd_isset);
}
