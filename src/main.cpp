#include <chrono>
#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#endif
// main.cpp -- Tapped Out PC: loads the game's ARM64 libraries and drives them the way the
// Android Java code does (BGOGLESRenderer / ScorpioJNI / SimpsonsActivity).
#include "host.h"
#include "net.h"
#include "jni.h"
#include "gles.h"
#include "pc_options.h"
#include "video.h"
#include "calendar.h"
#include "tutorial_skip.h"

#include <SDL3/SDL.h>
#ifdef _WIN32
#include <windows.h>
#endif

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <map>
#include <array>
#include <cmath>
#include <string>

void glog_open(const char *path);
void install_debug_hooks();

static const char *BRIDGE = "com/bight/android/jni/BGCoreJNIBridge";
static const char *SJNI = "com/ea/simpsons/ScorpioJNI";

static void native_void(const char *cls, const char *name, std::vector<u64> a = {}) {
    glog("[main] -> %s.%s\n", strrchr(cls, '/') + 1, name);
    jni_call_native(cls, name, a);
}

static void save_ppm(const std::string &path, int w, int h) {
    std::vector<u8> px;
    gl_read_rgb(w, h, px);
    FILE *f = fopen(path.c_str(), "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int y = h - 1; y >= 0; y--)
        for (int x = 0; x < w; x++) fwrite(&px[((size_t)y * w + x) * 4], 1, 3, f);
    fclose(f);
}

// LifecycleStart marks the fonts for reloading (GL context rebuilt), and the game's main state
// reloads them on its next update. On our start-up path the loading screen draws its status
// text before that happens and finds no font, so we run the game's own "reload fonts if
// marked" routine (4.69.5 libscorpio-neon.so, offset 0x12c7a94) right after LifecycleStart.
// The bytes are checked first so another game version is left alone.
// The game's built-in https:// addresses are rewritten to http:// ones of the same length (a "/"
// is added at the end), so their requests reach the in-process server as plain HTTP. Same
// length keeps any length the compiler stored alongside the string valid.
static void redirect_urls(Module *m) {
    static const char *urls[] = {"https://www.google.com/", "https://auth.tnt-ea.com", "https://nucleus.tnt-ea.com",
                                 "https://simpson-tappedout.android.friends.dm.origin.com", "https://prod.simpsons-ea.com",
                                 "https://syn-dir.sn.eamobile.com", "https://oct2018-4-35-0-uam5h44a.tstodlc.eamobile.com"};
    u8 *b = (u8 *)m->base, *e = b + m->size;
    for (const char *u : urls) {
        size_t n = strlen(u);
        std::string rep = std::string("http://") + (u + 8) + "/";
        int count = 0;
        for (u8 *p = b; p + n < e; p++) {
            if (*p != 'h' || memcmp(p, u, n)) continue;
            memcpy(p, rep.data(), n);
            count++;
        }
        if (count) glog("[main] %s: %s -> %s (%d)\n", m->name.c_str(), u, rep.c_str(), count);
    }
}

void register_regex();
static void fonts_reload_shim() {
    if (getenv("TSTO_NO_FONT_SHIM")) return;
    Module *m = elf_find("libscorpio-neon.so");
    static const u8 expect[16] = {0xfd, 0x7b, 0xbd, 0xa9, 0xf6, 0x57, 0x01, 0xa9, 0xf4, 0x4f, 0x02, 0xa9, 0xfd, 0x03, 0x00, 0x91};
    if (!m || memcmp((const void *)(m->base + 0x12c7a94), expect, 16)) { glog("[main] font shim: unknown game version, skipped\n"); return; }
    call_guest(m->base + 0x12c7a94, {});
}

// Packages are zip archives read through an archive object (file object at +0x40, whose path is
// at +0x30; entry list at +0x48). While loading, the DLC task unmounts and remounts the core
// package (0x7296a0 -> 0xd73ea4), destroying its archive object, but the fonts already loaded
// from core/res-core keep streaming glyph data through the old one. On Android the freed memory
// happens to stay as it was; here it is handed out again at once, the fonts then read zip headers
// as font data and the login menu crashed. So an archive of the core package destroyed after
// start-up is kept alive instead: its destructor (0x13daddc, deleting form 0x13dae40) is
// skipped and its memory is never freed (a few KB, once per run).
static bool g_core_watch;
static void core_archive_dtor_hook(Ctx &c, u64 addr) {
    u64 a = c.x(0), sp = c.sp();
    bool on_stack = a + 0x100000 > sp && a < sp + 0x100000;
    u64 file = (a && !on_stack) ? *(const u64 *)(a + 0x40) : 0;
    const char *path = file ? *(const char *const *)(file + 0x30) : nullptr;
    if (g_core_watch && path && strstr(path, "/core/res-core/")) {
        glog("[main] core package remounted: old archive kept for the fonts that still read from it\n");
        guest_pin(a);
        guest_pin(*(const u64 *)(a + 0x48));
        guest_pin(file);
        c.set_pc(c.x(30));   // return without destroying it
        return;
    }
    cpu_hook_continue(c, addr);
}
static void install_core_archive_hook() {
    if (getenv("TSTO_NO_CORE_KEEP")) return;
    Module *m = elf_find("libscorpio-neon.so");
    // both destructors start "stp x29,x30,[sp,#-0x20]!; str x19,[sp,#0x10]; mov x29,sp; mov x19,x0; ldr x0,[x0,#0x48]"
    static const u8 head[20] = {0xfd, 0x7b, 0xbe, 0xa9, 0xf3, 0x0b, 0x00, 0xf9, 0xfd, 0x03, 0x00, 0x91,
                                0xf3, 0x03, 0x00, 0xaa, 0x00, 0x24, 0x40, 0xf9};
    if (!m || memcmp((const void *)(m->base + 0x13daddc), head, 20) || memcmp((const void *)(m->base + 0x13dae40), head, 20)) {
        glog("[main] core package keep: unknown game version, skipped\n");
        return;
    }
    cpu_add_hook(m->base + 0x13daddc, core_archive_dtor_hook);
    cpu_add_hook(m->base + 0x13dae40, core_archive_dtor_hook);
}

// The EA login menus read the account's email through 0xd62634, which returns NULL when there is
// none (our local account has none) or it is "unset"; most callers check for that, but four in
// the login menu code pass it straight to strlen and the "Login" button crashed. Right after
// those four calls a NULL result becomes an empty string, so the email field just shows empty.
static const char g_empty_str[1] = "";
static void email_null_hook(Ctx &c, u64 addr) {
    if (c.x(0) == 0) c.set_x(0, gptr(g_empty_str));
    cpu_hook_continue(c, addr);
}
static void install_email_hooks() {
    Module *m = elf_find("libscorpio-neon.so");
    // bl 0xd62634 followed by a "mov xN, x0" (the hooked instruction)
    static const struct { u64 off; u8 bytes[8]; } sites[] = {
        {0x76183c, {0x7e, 0x03, 0x18, 0x94, 0xf8, 0x03, 0x00, 0xaa}},
        {0x76439c, {0xa6, 0xf8, 0x17, 0x94, 0xf5, 0x03, 0x00, 0xaa}},
        {0x768a38, {0xff, 0xe6, 0x17, 0x94, 0xf6, 0x03, 0x00, 0xaa}},
        {0x76d1bc, {0x1e, 0xd5, 0x17, 0x94, 0xf5, 0x03, 0x00, 0xaa}},
    };
    for (auto &si : sites)
        if (!m || memcmp((const void *)(m->base + si.off), si.bytes, 8)) {
            glog("[main] login email fix: unknown game version, skipped\n");
            return;
        }
    for (auto &si : sites) cpu_add_hook(m->base + si.off + 4, email_null_hook);
}

// LifecycleOnResume (0x12c9058) sets a "screen blank" byte (+0x348 of the app object) that makes
// every frame end with a clear to black; RebuildTextureTask clears it once the textures lost with
// Android's GL context are rebuilt. On our start-up path that task has already run when the
// resume comes, and on PC the GL context is never lost, so the byte is cleared right after
// LifecycleResume. The app object is the pointer at 0x1afd038 (getter 0x13c7f3c).
static void resume_blank_shim() {
    if (getenv("TSTO_NO_BLANK_SHIM")) return;
    Module *m = elf_find("libscorpio-neon.so");
    static const u8 getter[12] = {0xa8, 0x39, 0x00, 0xd0, 0x00, 0x1d, 0x40, 0xf9, 0xc0, 0x03, 0x5f, 0xd6};
    static const u8 setter[8] = {0x34, 0x00, 0x80, 0x52, 0x14, 0x20, 0x0d, 0x39};   // mov w20,#1; strb w20,[x0,#0x348]
    if (!m || memcmp((const void *)(m->base + 0x13c7f3c), getter, 12) || memcmp((const void *)(m->base + 0x12c9094), setter, 8)) {
        glog("[main] blank-screen shim: unknown game version, skipped\n");
        return;
    }
    u64 app = *(const u64 *)(m->base + 0x1afd038);
    if (app) *(volatile u8 *)(app + 0x348) = 0;
}

// ---- savegame profiles ------------------------------------------------------------------------
// DATA/profiles/<folder>/ holds one player: profile.txt (name=, email=) and files/ with
// everything of the game's files/ folder that is not shared game data (see files_path).
static bool valid_profile_folder(const std::string &n) {
    if (n.empty() || n.size() > 64 || n[0] == '.') return false;
    for (char c : n)
        if (!(isalnum((unsigned char)c) || c == '-' || c == '_' || c == ' ' || c == '.')) return false;
    return true;
}
static bool setup_profile(const std::string &data, const std::string &folder, const std::string &name, const std::string &email) {
    namespace fs = std::filesystem;
    if (!valid_profile_folder(folder)) { glog("[profile] bad folder name '%s' (letters, digits, space . - _)\n", folder.c_str()); return false; }
    std::string root = data + "/profiles/" + folder;
    std::error_code ec;
    bool any_profile = fs::exists(data + "/profiles", ec) && !fs::is_empty(data + "/profiles", ec);
    bool is_new = !fs::exists(root + "/profile.txt", ec);
    fs::create_directories(root + "/files", ec);
    if (ec) { glog("[profile] cannot create %s\n", root.c_str()); return false; }
    if (is_new) {
        std::ofstream f(root + "/profile.txt");
        f << "name=" << (name.empty() ? folder : name) << "\n" << "email=" << email << "\n";
        glog("[profile] new profile '%s'\n", folder.c_str());
        // the first profile takes over the town played before profiles existed (moved, once)
        if (!any_profile && fs::exists(data + "/files/pc_account.txt", ec)) {
            int moved = 0;
            for (auto &e : fs::directory_iterator(data + "/files", ec)) {
                std::string n = e.path().filename().string();
                static const char *shared[] = {"core", "audio", "dlc", "dexopt", "DOWNLOADCACHE", "appVersion",
                                               "CachedTierOverrideV2", "dlcindexcodesave"};
                bool sh = false;
                for (const char *x : shared) sh |= n == x;
                if (sh) continue;
                std::error_code e2;
                fs::rename(e.path(), root + "/files/" + n, e2);
                if (!e2) moved++;
                else glog("[profile] could not move %s: %s\n", n.c_str(), e2.message().c_str());
            }
            glog("[profile] moved the earlier town and login files into '%s' (%d entries)\n", folder.c_str(), moved);
        }
    } else if (!name.empty() || !email.empty()) {
        glog("[profile] '%s' exists; --name/--email are only used when creating one\n", folder.c_str());
    }
    g_profile_root = root;
    return true;
}

// ---- text boxes --------------------------------------------------------------------------------
static void text_submit(bool keep) {
    if (!keep) g_text_entry.text = g_text_entry.original;
    g_text_entry.active = false;
    SDL_StopTextInput(gl_sdl_window());
    glog("[text] %s\n", keep ? "entered" : "cancelled");
    jni_call_native(SJNI, "setText", {gptr(jni_string(g_text_entry.text))});
}
// keyboard events while a text box is open; returns true when the event was used
// Android key codes for BGCoreJNIBridge.keyPressed/keyReleased
static const int AKEY_BACK = 4;
const char *sym_for_addr(u64 a, u64 *off);   // elf.cpp
bool server_idle_for(int ms);                // server.cpp

// ---- crash report (Windows) ---------------------------------------------------------------------
// An exception nobody handled (dynarmic's own fault handling comes first): log what and where, the
// host call stack as module+offset (match with ~/tsto-build/obj-win/tsto-debug.exe: addr2line -f -e),
// and the game's ARM state if the thread was running game code.
#ifdef _WIN32
static void crash_report(EXCEPTION_POINTERS *ep) {
    auto *er = ep->ExceptionRecord;
    glog("\n==== crash: exception %08lx at %p", (unsigned long)er->ExceptionCode, er->ExceptionAddress);
    if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2)
        glog(" (%s address %p)", er->ExceptionInformation[0] == 0 ? "read" : er->ExceptionInformation[0] == 1 ? "write" : "execute",
             (void *)er->ExceptionInformation[1]);
    glog(", thread %lu (%s) ====\n", (unsigned long)GetCurrentThreadId(), cpu_role());
    auto where = [](void *a) {
        HMODULE m = nullptr;
        char name[MAX_PATH] = "?";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)a, &m) && m) {
            GetModuleFileNameA(m, name, sizeof name);
            const char *b = strrchr(name, '\\');
            glog("  %p %s+%llx\n", a, b ? b + 1 : name, (unsigned long long)((char *)a - (char *)m));
        } else {
            u64 off = 0;
            const char *s = sym_for_addr((u64)a, &off);
            glog("  %p %s+%llx\n", a, s ? s : "(JIT code or no module)", (unsigned long long)off);
        }
    };
    glog("faulting instruction:\n");
    where(er->ExceptionAddress);
    // walk the faulting thread's stack from its saved context
    CONTEXT ctx = *ep->ContextRecord;
    glog("host stack:\n");
    for (int i = 0; i < 32 && ctx.Rip; i++) {
        where((void *)ctx.Rip);
        DWORD64 base = 0;
        PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &base, nullptr);
        if (!fn) { ctx.Rip = *(DWORD64 *)ctx.Rsp; ctx.Rsp += 8; continue; }   // leaf function
        void *hd = nullptr;
        DWORD64 est = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, ctx.Rip, fn, &ctx, &hd, &est, nullptr);
    }
    if (!cpu_dump_current("crash")) glog("(not inside the game's code)\n");
    glog("==== end of crash report ====\n");
}
static LONG WINAPI crash_filter(EXCEPTION_POINTERS *ep) { crash_report(ep); return EXCEPTION_CONTINUE_SEARCH; }
// heap corruption ends the process without reaching the filter above: catch it first-chance
// (other exceptions pass untouched: dynarmic handles its own memory faults)
static LONG CALLBACK fatal_first_chance(EXCEPTION_POINTERS *ep) {
    DWORD c = ep->ExceptionRecord->ExceptionCode;
    if (c == 0xC0000374 /*STATUS_HEAP_CORRUPTION*/ || c == 0xC0000409 /*STACK_BUFFER_OVERRUN*/) crash_report(ep);
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif

// ---- touch input --------------------------------------------------------------------------------
// BGCoreJNIBridge.pointerPressed/Released(x, y, pointerId) and pointerMoved(x, y, prevX, prevY,
// pointerId), the order SimpsonsActivity.onTouch uses (checked: with (id, x, y) a click on the
// title's EA Login button landed elsewhere). Finger 0 is the mouse; the wheel pinch uses 0 and 1.
static std::map<int, std::pair<int, int>> g_touch;   // finger -> last position
static void touch_down(int id, int x, int y) {
    g_touch[id] = {x, y};
    jni_call_native(BRIDGE, "pointerPressed", {(u64)x, (u64)y, (u64)id});
}
static void touch_move(int id, int x, int y) {
    auto it = g_touch.find(id);
    if (it == g_touch.end()) return;
    auto prev = it->second;
    if (prev.first == x && prev.second == y) return;
    it->second = {x, y};
    jni_call_native(BRIDGE, "pointerMoved", {(u64)x, (u64)y, (u64)prev.first, (u64)prev.second, (u64)id});
}
static void touch_up(int id) {
    auto it = g_touch.find(id);
    if (it == g_touch.end()) return;
    auto pos = it->second;
    g_touch.erase(it);
    jni_call_native(BRIDGE, "pointerReleased", {(u64)pos.first, (u64)pos.second, (u64)id});
}

// Mouse wheel = pinch zoom: two fingers either side of the pointer move apart (wheel up, zoom in)
// or together (wheel down, zoom out). More notches during a pinch extend it; the fingers lift
// once the wheel has been still for a few frames.
// The game zooms about a fixed point, not about the fingers: (w/2 + 167, h/2) at every picture
// size (measured 2026-12-23 at 1024x768, 1280x720, 1920x1080; most likely the middle of the area
// beside the quest column, whose menus have a fixed size in pixels). So the zoom slid the town
// sideways (user: "zooming scrolled left or right"). Measured: the zoom is r^0.64 for a finger
// distance ratio r = d / d0, and the game pans by kPan of the fingers' midpoint movement, so
// moving the midpoint by (1 - r^0.64) * (pointer - pivot) / kPan keeps the spot under the
// pointer where it is, as in PC games.
// TSTO_WHEEL_PIVOT=off: the old behaviour; =X: another pivot offset (tests).
struct WheelPinch {
    bool active = false, flip = false;
    int idle = 0;
    float px = 0, py = 0, fx = 0, fy = 0;      // pointer, the game's zoom pivot
    float d = 0, d0 = 0, target = 0;           // half the distance between the fingers
    float mx = 0, my = 0;                      // the fingers' midpoint now
    static constexpr float kStart = 120, kStep = 1.2f, kMin = 30, kMax = 600, kSpeed = 0.3f;
    static constexpr float kZoomPow = 0.64f, kPan = 0.705f;
    void wheel(int x, int y, float notches, int w, int h) {
        if (!active) {
            static const char *env = getenv("TSTO_WHEEL_PIVOT");
            bool off = env && !strcmp(env, "off");
            float off_x = env && !off ? (float)atof(env) : 131.0f;   // fitted with the pan (no pan: 167)
            active = true; px = mx = (float)x; py = my = (float)y;
            fx = off ? px : w / 2.0f + off_x; fy = off ? py : h / 2.0f;
            d = d0 = target = kStart;
            touch_down(0, (int)std::lround(mx - d), (int)std::lround(my));
            touch_down(1, (int)std::lround(mx + d), (int)std::lround(my));
        }
        target *= std::pow(kStep, notches);
        if (target < kMin) target = kMin;
        if (target > kMax) target = kMax;
        idle = 0;
    }
    void update() {
        if (!active) return;
        if (std::fabs(target - d) > 0.5f) {
            // The game reads each finger's move on its own (half pinch, half pan, scaled by the
            // zoom of that moment): small steps, alternating which finger goes first, as a real
            // two-finger pinch does.
            float nd = d + (target - d) * kSpeed, z = std::pow(nd / d0, kZoomPow);
            float nmx = px + (1 - z) * (px - fx) / kPan, nmy = py + (1 - z) * (py - fy) / kPan;
            float span = std::max({std::fabs(nd - d), std::fabs(nmx - mx), std::fabs(nmy - my)});
            int steps = std::max(1, (int)std::ceil(span / 2));
            for (int k = 1; k <= steps; k++) {
                float t = (float)k / steps, sd = d + (nd - d) * t, sx = mx + (nmx - mx) * t, sy = my + (nmy - my) * t;
                int x0 = (int)std::lround(sx - sd), x1 = (int)std::lround(sx + sd), yy = (int)std::lround(sy);
                if (flip) { touch_move(1, x1, yy); touch_move(0, x0, yy); }
                else      { touch_move(0, x0, yy); touch_move(1, x1, yy); }
                flip = !flip;
            }
            d = nd; mx = nmx; my = nmy;
        } else if (++idle > 6) {
            touch_up(0);
            touch_up(1);
            active = false;
        }
    }
};

// TSTO_PERF=1: every 60 frames the log gets the average and the slowest frame, the part spent in
// the game's own frame (OGLESRender: its update and drawing calls), and the memory in use
struct Perf {
    bool on = getenv("TSTO_PERF") != nullptr;
    long long game_us = 0, worst_us = 0, sum_us = 0;
    int n = 0;
    std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
    long long game_sum = 0;
    void frame_done(int frame) {
        auto t = std::chrono::steady_clock::now();
        long long us = std::chrono::duration_cast<std::chrono::microseconds>(t - last).count();
        last = t;
        if (!on) { game_us = 0; return; }
        if (us > 500000) glog("[perf] frame %d took %.1f s\n", frame, us / 1e6);
        sum_us += us; worst_us = std::max(worst_us, us); game_sum += game_us; game_us = 0;
        if (++n < 60) return;
        glog("[perf] frame %d: %.1f ms average (%.0f fps), slowest %.1f ms, game %.1f ms, memory %lld MB\n", frame,
             sum_us / 1000.0 / n, n * 1e6 / sum_us, worst_us / 1000.0, game_sum / 1000.0 / n, mem_mb());
        n = 0; sum_us = worst_us = game_sum = 0;
    }
    static long long mem_mb() {
#ifdef _WIN32
        PROCESS_MEMORY_COUNTERS pmc;
        if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc)) return (long long)(pmc.WorkingSetSize >> 20);
        return -1;
#else
        FILE *f = fopen("/proc/self/statm", "r");
        long long pages = 0, rss = 0;
        if (f) { if (fscanf(f, "%lld %lld", &pages, &rss) != 2) rss = 0; fclose(f); }
        return rss * 4096 / (1 << 20);
#endif
    }
};
static Perf perf;

// ---- zoom-out limit ----
// The game reads the town's zoom range (min, max: floats at +0xa8/+0xac of a camera settings
// object; 0.6..1.4 when there is none) at these three places in libscorpio-neon. Before each read
// the min is set to the town's own min times g_zoom_out (1 = the game's limit, 0.25 = 4x further).
// The camera copies the range when a town loads (0x1050b9c, also hooked) and later changes its copy,
// so a new setting applies from the next start (the options panel offers a restart).
float g_zoom_out = 1.0f;
static std::map<u64, float> g_zoom_orig;
static void h_zoom_limits(Ctx &c, u64 site) {
    u64 o = c.x(0);
    if (!o) return;
    float *mn = (float *)(uintptr_t)(o + 0xa8);
    auto it = g_zoom_orig.find(o);
    if (it == g_zoom_orig.end()) {
        it = g_zoom_orig.emplace(o, *mn).first;
        glog("[zoom] town zoom range %.3f..%.3f\n", mn[0], mn[1]);
    }
    *mn = it->second * g_zoom_out;
}
static void install_zoom_hooks() {
    Module *m = elf_find("libscorpio-neon.so");
    if (!m) return;
    if (const char *e = getenv("TSTO_ZOOM_OUT")) g_zoom_out = (float)atof(e);   // test
    for (u64 off : {0x109702cull, 0x1096eb0ull, 0xe37bd4ull}) cpu_add_hook(m->base + off, h_zoom_limits);
    cpu_add_hook(m->base + 0x1050b9c, h_zoom_limits);
}

static void android_key(int code) {
    glog("[main] key %d\n", code);
    jni_call_native(BRIDGE, "keyPressed", {(u64)code});
    jni_call_native(BRIDGE, "keyReleased", {(u64)code});
}
static bool text_event(const SDL_Event &ev) {
    if (!g_text_entry.active) return false;
    if (!SDL_TextInputActive(gl_sdl_window())) SDL_StartTextInput(gl_sdl_window());
    if (ev.type == SDL_EVENT_TEXT_INPUT) {
        g_text_entry.text += ev.text.text;
        return true;
    }
    if (ev.type != SDL_EVENT_KEY_DOWN) return false;
    SDL_Keycode k = ev.key.key;
    if (k == SDLK_BACKSPACE) {
        std::string &t = g_text_entry.text;
        while (!t.empty() && ((unsigned char)t.back() & 0xC0) == 0x80) t.pop_back();   // UTF-8 continuation bytes
        if (!t.empty()) t.pop_back();
    } else if (k == SDLK_RETURN || k == SDLK_KP_ENTER) {
        text_submit(true);
    } else if (k == SDLK_ESCAPE) {
        text_submit(false);
    } else if (k == SDLK_V && (ev.key.mod & SDL_KMOD_CTRL)) {
        if (char *c = SDL_GetClipboardText()) { g_text_entry.text += c; SDL_free(c); }
    } else {
        return false;
    }
    return true;
}

int main(int argc, char **argv) {
#ifdef _WIN32
    SetUnhandledExceptionFilter(crash_filter);
    AddVectoredExceptionHandler(1, fatal_first_chance);
#endif
    std::string libdir = "lib", data = "data", out = ".", profile, pname, pemail;
    int frames = -1, w = 1280, h = 720, quit_frame = -1;
    bool hidden = false, debug_hooks = false, fullscreen = false;
    std::set<int> shots;
    std::map<int, std::pair<int, int>> taps;
    std::map<int, std::array<int, 3>> wheels;
    std::map<int, std::string> typed;
    std::map<int, int> keys;   // --tap FRAME:X,Y (test runs): press, release 4 frames later
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--lib") && i + 1 < argc) libdir = argv[++i];
        else if (!strcmp(argv[i], "--data") && i + 1 < argc) data = argv[++i];
        else if (!strcmp(argv[i], "--profile") && i + 1 < argc) profile = argv[++i];
        else if (!strcmp(argv[i], "--name") && i + 1 < argc) pname = argv[++i];
        else if (!strcmp(argv[i], "--email") && i + 1 < argc) pemail = argv[++i];
        else if (!strcmp(argv[i], "--dlc") && i + 1 < argc) g_dlc_root = argv[++i];
        else if (!strcmp(argv[i], "--out") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--shot") && i + 1 < argc) shots.insert(atoi(argv[++i]));
        else if (!strcmp(argv[i], "--tap") && i + 1 < argc) {
            int f, x, y;
            if (sscanf(argv[++i], "%d:%d,%d", &f, &x, &y) == 3) taps[f] = {x, y};
        }
        else if (!strcmp(argv[i], "--quit") && i + 1 < argc) quit_frame = atoi(argv[++i]);   // test: quit as the game's menu does
        else if (!strcmp(argv[i], "--wheel") && i + 1 < argc) {   // FRAME:X,Y,NOTCHES (+ zooms in)
            int f, x, y, n;
            if (sscanf(argv[++i], "%d:%d,%d,%d", &f, &x, &y, &n) == 4) wheels[f] = {x, y, n};
        }
        else if (!strcmp(argv[i], "--key") && i + 1 < argc) {   // FRAME:androidkeycode (4 = Back)
            int f, k;
            if (sscanf(argv[++i], "%d:%d", &f, &k) == 2) keys[f] = k;
        }
        else if (!strcmp(argv[i], "--type") && i + 1 < argc) {   // FRAME:text  (types into an open text box + Enter)
            std::string v = argv[++i];
            size_t c = v.find(':');
            if (c != std::string::npos) typed[atoi(v.c_str())] = v.substr(c + 1);
        }
        else if (!strcmp(argv[i], "--size") && i + 1 < argc) {   // WxH, or "desktop" (the main display's pixels)
            const char *v = argv[++i];
            if (!strcmp(v, "desktop")) w = h = 0; else sscanf(v, "%dx%d", &w, &h);
        }
        else if (!strcmp(argv[i], "--fullscreen")) fullscreen = true;   // borderless, desktop size
        else if (!strcmp(argv[i], "--hidden")) hidden = true;
        else if (!strcmp(argv[i], "--trace")) g_trace = 1;
        else if (!strcmp(argv[i], "--debug-hooks")) debug_hooks = true;
    }
    g_data_root = data;
    g_out_dir = out;
    { std::error_code ec; std::filesystem::create_directories(out, ec); }
    glog_open((out + "/tsto.log").c_str());
    if (!profile.empty() && !setup_profile(data, profile, pname, pemail)) return 1;
    if (!profile.empty()) { tutorial_skip_startup(g_profile_root + "/files"); calendar_init(g_profile_root + "/files"); }

    if (w <= 0 || h <= 0) { if (!gl_desktop_size(w, h)) { w = 1920; h = 1080; } }
    if (w < 640 || h < 360) { w = 640; h = 360; }
    // PC options: a smaller interface = a bigger picture, scaled into a window of the asked size
    pc_options_load(data);
    int rf = pc_take_restart_fullscreen();   // restarted from the options panel: same display mode
    if (rf >= 0) fullscreen = rf == 1;
    int win_w = w, win_h = h;
    {
        float ui = pc_ui_scale();
        double pw = w / ui, ph = h / ui, k = std::min(1.0, 8192.0 / std::max(pw, ph));   // GL size limit
        if (ui < 1.0f) { w = (int)(pw * k + 0.5); h = (int)(ph * k + 0.5); glog("[main] interface %.0f%%: picture %dx%d\n", ui * 100, w, h); }
    }
    if (!gl_window_open(w, h, fullscreen, hidden, win_w, win_h)) return 1;
    cpu_init();
    cpu_thread_init();
    register_libc();
    register_posix();
    register_net();
    register_regex();
    register_pthread();
    register_gles();
    register_openal();
    register_zlib();
    register_android();
    jni_init();

    // same order as SimpsonsActivity.LoadLibraries(): c++_shared, Nimble, scorpio-neon;
    // each library's constructors, then its JNI_OnLoad (as System.loadLibrary does)
    for (const char *lib : {"libc++_shared.so", "libNimble.so", "libscorpio-neon.so"}) {
        Module *m = elf_load(libdir, lib);
        if (!m) { glog("could not load %s from %s\n", lib, libdir.c_str()); return 1; }
        redirect_urls(m);
        elf_run_init(m);
        u64 onload = elf_sym(m, "JNI_OnLoad");
        if (!strcmp(lib, "libscorpio-neon.so")) {
            install_core_archive_hook();
            install_email_hooks();
            install_zoom_hooks();
            if (debug_hooks) install_debug_hooks();
        }
        if (onload) call_guest(onload, {jni_vm(), 0});
    }
    // Nimble's Java Base starts its components when the app launches
    nimble_components_launch();
    glog("[main] %zu functions nobody provides yet:", g_missing.size());
    for (auto &s : g_missing) glog(" %s", s.c_str());
    glog("\n");

    // BGAndroidInfo, as the Java constructor fills it
    JObject *info = jni_new("com/bight/android/app/BGAndroidInfo");
    auto S = [](const char *s) { return JV::O(jni_string(s)); };
    info->fields["appBundle"] = S("base.apk");
    info->fields["appPath"] = S("/tsto/base.apk");
    info->fields["appVersion"] = S("4.69.5");
    info->fields["clientVersion"] = S("4.69.5");
    // density, screenOverride and model do not change the menu size (tested 2026-12-21 at 1080p:
    // density 3, screenOverride 0..3, model 1..2 look the same); menus keep a fixed size in pixels
    // (the dialog box is 736 px wide at 720p and at 1080p), so a smaller picture = bigger menus
    const int dpi = 320;
    info->fields["density"] = JV::F(2.0);
    info->fields["densityDPI"] = JV::F((double)dpi);
    info->fields["deviceName"] = S("PC");
    info->fields["dpiFromCategory"] = JV::I(dpi);
    info->fields["width"] = JV::I(w);
    info->fields["height"] = JV::I(h);
    info->fields["language"] = S("en");
    info->fields["locale"] = S("en_US");
    info->fields["manufacturerName"] = S("PC");
    info->fields["model"] = JV::I(0);
    info->fields["orientation"] = JV::I(2);
    info->fields["scaledDensity"] = JV::I(2);
    info->fields["screenOverride"] = JV::I(-1);
    info->fields["screenScale"] = JV::F(1.0);
    info->fields["writablePath"] = S("/tsto/files");
    info->fields["xdpi"] = JV::I(dpi);
    info->fields["ydpi"] = JV::I(dpi);
    info->fields["sdk_int"] = JV::I(33);
    info->fields["deviceVersion"] = S("13");
    info->fields["mbExternalStorageUnusable"] = JV::I(0);
    jni_class("com/bight/android/app/BGActivity")->statics["info"] = JV::O(info);

    // onSurfaceCreated -> BGCoreJNIBridge.init(): init(info), OGLESInit(0, 0)
    native_void(BRIDGE, "init", {gptr(info)});
    native_void(BRIDGE, "OGLESInit", {0, 0});
    // onSurfaceChanged
    native_void(BRIDGE, "OGLESResize", {(u64)w, (u64)h});

    // the metadata string ScorpioJNI.start() passes to init(): "key=value\n" lines from the
    // app manifest, kept in data/manifest_meta.txt (made from the player's own APK)
    std::string meta;
    {
        std::ifstream mf(data + "/manifest_meta.txt");
        std::string line;
        while (std::getline(mf, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (!line.empty()) meta += line + "\n";
        }
    }
    jni_audio_defaults(meta);   // SimpsonsActivity does this on first run

    int resume_timer = 4;
    bool started = false;
    bool running = true;
    int mouse_down = 0;
    WheelPinch pinch;
    // quitting: window closed or the game's own "quit" (pressBackButton). As Android does when the
    // app goes to the background, the game is paused (it saves its town to the built-in server);
    // the loop keeps the game's background work going until the server has been idle a moment.
    bool quit_wanted = false, quitting = false, minimized = false;
    Uint64 quit_start = 0;
    for (int frame = 0; running && (frames < 0 || frame < frames); frame++) {
        if (quit_frame >= 0 && frame == quit_frame) quit_wanted = true;
        if (g_quit_requested.exchange(false)) quit_wanted = true;
        if (pc_restart_wanted()) quit_wanted = true;
        if (quit_wanted && !quitting) {
            if (!started || resume_timer != -1) break;   // still starting: nothing to save
            quitting = true;
            quit_start = SDL_GetTicks();
            SDL_HideWindow(gl_sdl_window());
            video_stop();
            glog("[main] quitting: pausing the game so it saves\n");
            native_void(SJNI, "LifecyclePause");          // ScorpioJNI_Instance.onPause
            native_void(SJNI, "LifecycleStop");
            native_void(BRIDGE, "pause");                 // BGCoreJNIBridge.pause
            native_void(SJNI, "LifecycleApplicationPause");
        }
        if (quitting) {
            nimble_pump();
            Uint64 t = SDL_GetTicks() - quit_start;
            if ((t >= 1000 && server_idle_for(1000)) || t >= 10000) {
                glog("[main] quit after %llu ms%s\n", (unsigned long long)t, t >= 10000 ? " (server still busy)" : "");
                break;
            }
            SDL_Delay(15);
            continue;
        }
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_EVENT_QUIT) quit_wanted = true;
            if (!started || resume_timer != -1 || quitting) continue;
            if (video_active()) {   // clicks and Esc belong to the video (Android: a view on top)
                if (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN && ev.button.button == SDL_BUTTON_LEFT) video_tap();
                else if (ev.type == SDL_EVENT_KEY_DOWN && !ev.key.repeat && ev.key.key == SDLK_ESCAPE) video_back();
                else if (ev.type == SDL_EVENT_KEY_DOWN && !ev.key.repeat &&
                         (ev.key.key == SDLK_F11 || (ev.key.key == SDLK_RETURN && (ev.key.mod & SDL_KMOD_ALT)))) gl_toggle_fullscreen();
                continue;
            }
            if (ev.type == SDL_EVENT_WINDOW_MINIMIZED) minimized = true;
            if (ev.type == SDL_EVENT_WINDOW_RESTORED || ev.type == SDL_EVENT_WINDOW_MAXIMIZED || ev.type == SDL_EVENT_WINDOW_SHOWN) minimized = false;
            if (text_event(ev)) continue;
            if (ev.type == SDL_EVENT_KEY_DOWN && !ev.key.repeat && ev.key.key == SDLK_F10) { pc_menu_toggle(); continue; }
            if (pc_menu_open() && ev.type == SDL_EVENT_KEY_DOWN && !ev.key.repeat && ev.key.key == SDLK_ESCAPE) { pc_menu_close(); continue; }
            if (ev.type == SDL_EVENT_KEY_DOWN && !ev.key.repeat && ev.key.key == SDLK_ESCAPE) android_key(AKEY_BACK);   // Esc = Android Back
            if (ev.type == SDL_EVENT_KEY_DOWN && !ev.key.repeat &&
                (ev.key.key == SDLK_F11 || (ev.key.key == SDLK_RETURN && (ev.key.mod & SDL_KMOD_ALT)))) { gl_toggle_fullscreen(); continue; }
            int gx = 0, gy = 0;
            bool on_picture = true;
            if (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN || ev.type == SDL_EVENT_MOUSE_BUTTON_UP) on_picture = gl_window_to_game(ev.button.x, ev.button.y, gx, gy);
            else if (ev.type == SDL_EVENT_MOUSE_MOTION) on_picture = gl_window_to_game(ev.motion.x, ev.motion.y, gx, gy);
            else if (ev.type == SDL_EVENT_MOUSE_WHEEL) on_picture = gl_window_to_game(ev.wheel.mouse_x, ev.wheel.mouse_y, gx, gy);
            if (!mouse_down && (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN || ev.type == SDL_EVENT_MOUSE_BUTTON_UP || ev.type == SDL_EVENT_MOUSE_WHEEL) && pc_menu_open()) {
                if (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN && ev.button.button == SDL_BUTTON_LEFT) pc_menu_click(gx, gy);
                continue;   // the open panel takes the mouse
            }
            if (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN && ev.button.button == SDL_BUTTON_LEFT && on_picture && pc_menu_click(gx, gy)) continue;
            if (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN && ev.button.button == SDL_BUTTON_LEFT && !pinch.active && on_picture) {
                mouse_down = 1;
                touch_down(0, gx, gy);
            } else if (ev.type == SDL_EVENT_MOUSE_BUTTON_UP && ev.button.button == SDL_BUTTON_LEFT && mouse_down) {
                touch_move(0, gx, gy);
                mouse_down = 0;
                touch_up(0);
            } else if (ev.type == SDL_EVENT_MOUSE_MOTION && mouse_down) {
                touch_move(0, gx, gy);   // a drag onto a black bar stays at the picture's edge
            } else if (ev.type == SDL_EVENT_MOUSE_WHEEL && !mouse_down && ev.wheel.y != 0 && g_in_town && on_picture) {
                float n = ev.wheel.y * (ev.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -1.0f : 1.0f);
                pinch.wheel(gx, gy, n, w, h);
            }
        }

        nimble_pump();
        if (g_ea_form_opened) {
            // EA accounts need EA's servers; in this port each savegame profile is its own player
            g_ea_form_opened = false;
            android_key(AKEY_BACK);
            glog("[main] EA login form closed: not available offline\n");
            if (!hidden)
                SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, "EA Login",
                    "EA accounts are not used in the PC version.\n\n"
                    "Your town is saved on this computer in your savegame profile.\n"
                    "To play another town, choose or create a profile in the launcher.",
                    gl_sdl_window());
        }
        if (resume_timer == -1) {
            auto t = taps.find(frame);
            if (t != taps.end()) {
                glog("[main] tap %d,%d (frame %d)\n", t->second.first, t->second.second, frame);
                int tx = t->second.first, ty = t->second.second;
                if (getenv("TSTO_PRESENT_TEST")) gl_window_to_game((float)tx, (float)ty, tx, ty);   // window position
                if (video_active()) { video_tap(); taps.erase(t); }
                else if (pc_menu_click(tx, ty)) taps.erase(t);
                else touch_down(0, tx, ty);
            }
            auto ky = keys.find(frame);
            if (ky != keys.end() && ky->second == 9999) { pc_menu_toggle(); ky = keys.end(); }   // test: 9999 = F10
            if (ky != keys.end()) { if (video_active() && ky->second == AKEY_BACK) video_back(); else android_key(ky->second); }
            auto ty = typed.find(frame);
            if (ty != typed.end()) {
                if (g_text_entry.active) { g_text_entry.text = ty->second; text_submit(true); }
                else glog("[main] --type at frame %d: no text box open\n", frame);
            }
            t = taps.find(frame - 4);
            if (t != taps.end()) touch_up(0);
            auto wh = wheels.find(frame);
            if (wh != wheels.end() && g_in_town) { glog("[main] wheel %d at %d,%d (frame %d)\n", wh->second[2], wh->second[0], wh->second[1], frame); pinch.wheel(wh->second[0], wh->second[1], (float)wh->second[2], w, h); }
        }
        if (resume_timer == -1) pinch.update();
        // BGOGLESRenderer.onDrawFrame
        bool rendered = false;
        if (resume_timer == 0) {
            native_void(BRIDGE, "OGLESInit", {(u64)w, (u64)h});
            native_void(BRIDGE, "resume");
            // ScorpioJNI_Instance.onResume(true)
            native_void(SJNI, "LifecycleStart", {1});
            fonts_reload_shim();
            native_void(SJNI, "LifecycleResume", {1});
            resume_blank_shim();
            g_core_watch = true;
            resume_timer--;
        } else if (resume_timer == -1) {
            gl_debug_mark("before render");
            auto r0 = std::chrono::steady_clock::now();
            jni_call_native(BRIDGE, "OGLESRender", {});
            perf.game_us += std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - r0).count();
            gl_debug_mark("after render");
            rendered = true;
        } else {
            resume_timer--;
        }
        if (!rendered) gl_clear_black();
        // ScorpioOGLESRenderer.onDrawFrame: the first frame starts the game
        if (!started) {
            started = true;
            glog("[main] -> ScorpioJNI.init + LifecycleOnCreate\n");
            jni_call_native(SJNI, "init", {gptr(jni_string(meta))});
            native_void(SJNI, "LifecycleOnCreate");
        }
        video_frame();   // a playing video goes over the game's picture
        pc_menu_draw(w, h, gl_picture_scale(), g_in_town && !video_active() && resume_timer == -1);
        if (shots.count(frame)) {
            char p[512];
            snprintf(p, sizeof p, "%s/shot_%05d.ppm", out.c_str(), frame);
            save_ppm(p, w, h);
        }
        if (minimized && !hidden) SDL_Delay(40);   // minimized: the game keeps running, nothing is shown
        else gl_swap();
        perf.frame_done(frame);
    }
    glog("[main] done\n");
    fflush(nullptr);
    _Exit(pc_restart_wanted() ? 3 : 0);   // skip the game's static destructors; 3: the launcher starts it again
}
