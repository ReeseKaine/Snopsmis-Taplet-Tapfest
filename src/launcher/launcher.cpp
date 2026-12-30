// launcher.cpp -- the Snopsmis-Taplet-Tapfest launcher (Snopsmis-Launcher): savegame profiles, APK import, DLC download, Play.
//
// Folder layout (next to the launcher, a "portable" install):
//   Snopsmis-Taplet-Tapfest(.exe)  the game (the loader)
//   fonts/                     DejaVu Sans for the launcher
//   data/                      the imported APK (lib/, files/, base.apk, manifest_meta.txt) and
//                              profiles/ (one folder per savegame)
//   dlc/                       the downloaded DLC (another folder can be chosen)
//   logs/                      the game's log (tsto.log)
//   launcher.cfg               dlc=..., last=... (the last played profile)
//
// Test/command-line use (no window): --list, --new NAME [EMAIL], --import-apk FILE,
// --import-town FOLDER FILE, --copy FOLDER NAME, --dlc-status, --dlc-download.
// Window tests: --test-shot FILE.bmp --test-frames N [--test-click F:X,Y] [--test-type F:TEXT]
// [--test-key F:enter|esc|tab]. --base DIR uses another install folder.
#include "apk.h"
#include "dlc.h"
#include "fsutil.h"
#include "profiles.h"
#include "ui.h"

#include <SDL3/SDL.h>
#include <atomic>
#include <cmath>
#include <ctime>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

static const float W = 1000, H = 760;

struct Paths { std::string base, data, dlc, logs, fonts, game; bool test = false; };   // test: windows stay hidden

static std::map<std::string, std::string> cfg_read(const std::string &path) {
    std::map<std::string, std::string> kv;
    std::string s;
    if (!fs_read(path, s)) return kv;
    size_t p = 0;
    while (p < s.size()) {
        size_t e = s.find('\n', p);
        if (e == std::string::npos) e = s.size();
        std::string l = s.substr(p, e - p);
        if (!l.empty() && l.back() == '\r') l.pop_back();
        size_t eq = l.find('=');
        if (eq != std::string::npos) kv[l.substr(0, eq)] = l.substr(eq + 1);
        p = e + 1;
    }
    return kv;
}

static std::string fmt_time(long long t) {
    if (!t) return "never";
    time_t tt = (time_t)t, now = time(nullptr);
    struct tm a, b;
#ifdef _WIN32
    localtime_s(&a, &tt);
    localtime_s(&b, &now);
#else
    localtime_r(&tt, &a);
    localtime_r(&now, &b);
#endif
    char buf[64];
    if (a.tm_year == b.tm_year && a.tm_yday == b.tm_yday) strftime(buf, sizeof buf, "today %H:%M", &a);
    else strftime(buf, sizeof buf, "%d %b %Y", &a);
    return buf;
}
static std::string fmt_gb(long long bytes) {
    char b[32];
    snprintf(b, sizeof b, "%.1f GB", bytes / 1073741824.0);
    return b;
}

// ---- the launcher state -------------------------------------------------------------------------
struct App {
    Paths P;
    Ui ui;
    std::vector<Profile> profiles;
    std::string selected;          // profile folder
    // video: how the game window looks (launcher.cfg video_mode / video_res, passed to the game)
    bool video_window = false;     // false: borderless fullscreen
    std::string video_res = "desktop";   // "desktop" or WxH: the picture the game draws
    float scroll = 0;
    std::string status;            // bottom line
    Col status_col = pal::dim;

    // APK import (background)
    struct { std::mutex m; bool running = false, done = false, ok = false; double frac = 0; std::string what, error; } imp;
    std::atomic<bool> imp_cancel{false};
    ApkInfo apk;

    // DLC
    DlcStatus dl;
    std::atomic<bool> dl_cancel{false};
    struct { std::mutex m; bool running = false, done = false; DlcLocal st; } chk;

    // the game
    SDL_Process *game = nullptr;
    std::string game_profile;

    // file / folder dialogs answer on another thread
    std::mutex dlg_m;
    std::vector<std::pair<int, std::string>> dlg_results;   // kind, path ("" = cancelled)
    enum { PICK_APK = 1, PICK_TOWN, PICK_DLC_DIR };

    // the open dialog
    enum Dlg { D_NONE, D_NEW, D_RENAME, D_COPY, D_DELETE, D_TOWN, D_MESSAGE, D_DLC_CONFIRM, D_PATH, D_DONUTS };
    std::string f_count;   // D_DONUTS: how many
    Dlg dlg = D_NONE;
    std::string f_name, f_email, f_path, dlg_text, dlg_path, dlg_error;
    bool f_skip = false;   // New savegame: skip the tutorial
    int path_kind = 0;               // D_PATH: which pick it replaces (PICK_*)
    void picked(int kind, const std::string &path);

    void save_cfg() {
        fs_write(fs_join(P.base, "launcher.cfg"), "dlc=" + P.dlc + "\nlast=" + selected + "\nvideo_mode=" +
                 (video_window ? "window" : "borderless") + "\nvideo_res=" + video_res + "\n");
    }
    void reload_profiles() {
        profiles = profiles_list(P.data);
        bool found = false;
        for (auto &p : profiles) found |= p.folder == selected;
        if (!found) selected = profiles.empty() ? "" : profiles[0].folder;
    }
    const Profile *sel() const {
        for (auto &p : profiles) if (p.folder == selected) return &p;
        return nullptr;
    }
    void say(const std::string &s, Col c = pal::dim) { status = s; status_col = c; }
    void message(const std::string &s) { dlg = D_MESSAGE; dlg_text = s; }

    void start_check() {
        std::lock_guard<std::mutex> l(chk.m);
        if (chk.running) return;
        chk.running = true;
        std::string dir = P.dlc;
        std::thread([this, dir]() {
            DlcLocal st = dlc_local_state(dir);
            std::lock_guard<std::mutex> l(chk.m);
            chk.st = st;
            chk.running = false;
            chk.done = true;
        }).detach();
    }
    void start_import(const std::string &file) {
        {
            std::lock_guard<std::mutex> l(imp.m);
            if (imp.running) return;
            imp.running = true;
            imp.done = false;
            imp.frac = 0;
            imp.what = "Starting";
            imp.error.clear();
        }
        imp_cancel = false;
        std::string data = P.data;
        std::thread([this, file, data]() {
            std::string err;
            bool ok = apk_import(file, data, [this](double f, const std::string &w) {
                std::lock_guard<std::mutex> l(imp.m);
                imp.frac = f;
                imp.what = w;
            }, imp_cancel, err);
            std::lock_guard<std::mutex> l(imp.m);
            imp.running = false;
            imp.done = true;
            imp.ok = ok;
            imp.error = err;
        }).detach();
    }
    void start_download() {
        {
            std::lock_guard<std::mutex> l(dl.m);
            if (dl.running) return;
            dl.running = true;
            dl.finished = false;
            dl.error.clear();
            dl.failed = 0;
            dl.phase = "Starting";
        }
        dl_cancel = false;
        fs_mkdirs(P.dlc);
        std::string dir = P.dlc;
        std::thread([this, dir]() { dlc_download(dir, dl, dl_cancel); }).detach();
    }
    void play();
    void frame();
    void draw_list(float x, float y, float w, float h);
    void draw_side(float x, float y, float w);
    void draw_dialog();
};

static void SDLCALL dialog_done(void *userdata, const char *const *files, int filter) {
    (void)filter;
    auto *pr = (std::pair<App *, int> *)userdata;
    App *a = pr->first;
    std::lock_guard<std::mutex> l(a->dlg_m);
    a->dlg_results.push_back({pr->second, files && files[0] ? files[0] : ""});
    if (!files) a->dlg_results.back().second = std::string("\x01") + SDL_GetError();   // the dialog could not open
}

// a path typed or pasted by the player: quotes removed; under WSL "G:\x\y" becomes /mnt/g/x/y
static std::string clean_path(std::string p) {
    while (!p.empty() && (p.back() == ' ' || p.back() == '"' || p.back() == '\'')) p.pop_back();
    while (!p.empty() && (p[0] == ' ' || p[0] == '"' || p[0] == '\'')) p.erase(0, 1);
#ifndef _WIN32
    if (p.size() >= 3 && isalpha((unsigned char)p[0]) && p[1] == ':' && (p[2] == '\\' || p[2] == '/')) {
        std::string m = std::string("/mnt/") + (char)tolower((unsigned char)p[0]);
        if (fs_isdir(m)) {
            std::string rest = p.substr(2);
            for (auto &c : rest) if (c == '\\') c = '/';
            p = m + rest;
        }
    }
    if (p.rfind("file://", 0) == 0) p = p.substr(7);
#endif
    return p;
}

void App::picked(int kind, const std::string &path) {
    if (kind == PICK_APK) start_import(path);
    else if (kind == PICK_TOWN) { dlg = D_TOWN; dlg_path = path; dlg_error.clear(); }
    else if (kind == PICK_DLC_DIR) { P.dlc = path; save_cfg(); start_check(); }
}

void App::play() {
    const Profile *p = sel();
    if (!p) return;
    std::vector<std::string> args = {P.game, "--lib", fs_join(P.data, "lib"), "--data", P.data, "--dlc", P.dlc, "--out", P.logs, "--profile", p->folder};
    args.push_back("--size");
    args.push_back(video_res);
    if (!video_window) args.push_back("--fullscreen");
    if (P.test) { args.push_back("--hidden"); args.push_back("--frames"); args.push_back("300"); }
    std::vector<const char *> argv;
    for (auto &s : args) argv.push_back(s.c_str());
    argv.push_back(nullptr);
    fs_mkdirs(P.logs);
    game = SDL_CreateProcess(argv.data(), false);
    if (!game) { message(std::string("The game could not be started:\n") + SDL_GetError()); return; }
    game_profile = p->folder;
    save_cfg();
    SDL_HideWindow(ui.win);
}

// ---- drawing --------------------------------------------------------------------------------------
void App::draw_list(float x, float y, float w, float h) {
    ui.fill(x, y, w, h, pal::panel);
    ui.text(F_BOLD, x + 16, y + 12, "Savegames", pal::text);
    ui.text(F_SMALL, x + 120, y + 14, "each one is a separate player with its own town", pal::faint);
    float ly = y + 44, lh = h - 44 - 60, row = 62;
    ui.fill(x + 10, ly, w - 20, lh, pal::bg);
    float content = profiles.size() * row;
    if (ui.hover(x + 10, ly, w - 20, lh)) scroll -= ui.wheel * 40;
    if (scroll > content - lh) scroll = content - lh;
    if (scroll < 0) scroll = 0;
    SDL_Rect clip{(int)x + 10, (int)ly, (int)w - 20, (int)lh};
    SDL_SetRenderClipRect(ui.r, &clip);
    if (profiles.empty()) {
        ui.text_c(F_BODY, x + w / 2, ly + lh / 2 - 30, "No savegames yet.", pal::dim);
        ui.text_c(F_SMALL, x + w / 2, ly + lh / 2 - 4, "Press \"New\" to make one: a player name is all it needs.", pal::faint);
    }
    for (size_t i = 0; i < profiles.size(); i++) {
        const Profile &p = profiles[i];
        float ry = ly + i * row - scroll;
        if (ry + row < ly || ry > ly + lh) continue;
        bool hov = ui.hover(x + 10, std::max(ry, ly), w - 20, std::min(ry + row, ly + lh) - std::max(ry, ly));
        bool is_sel = p.folder == selected;
        if (is_sel) ui.fill(x + 10, ry, w - 20, row - 2, pal::sel);
        else if (hov) ui.fill(x + 10, ry, w - 20, row - 2, pal::panel2);
        if (is_sel) ui.fill(x + 10, ry, 4, row - 2, pal::yellow);
        ui.text(F_BOLD, x + 26, ry + 9, p.name, pal::text, w - 60);
        std::string line = p.level ? (p.town.empty() ? "" : p.town + "  -  ") + "level " + std::to_string(p.level) +
                                         (p.town_date.empty() ? "" : "  -  town date " + p.town_date) + "  -  last played " + fmt_time(p.last_played)
                                   : "new: no town yet";
        ui.text(F_SMALL, x + 26, ry + 35, line, p.level ? pal::dim : pal::faint, w - 60);
        if (hov && ui.pressed) {
            selected = p.folder;
            if (ui.double_click && apk.installed && !game) play();
        }
    }
    SDL_SetRenderClipRect(ui.r, nullptr);
    if (ui.key_up || ui.key_down) {
        for (size_t i = 0; i < profiles.size(); i++)
            if (profiles[i].folder == selected) {
                size_t j = ui.key_up ? (i ? i - 1 : 0) : (i + 1 < profiles.size() ? i + 1 : i);
                selected = profiles[j].folder;
                break;
            }
    }
    // buttons
    float by = y + h - 48, bw = (w - 20 - 6 * 8 - 24) / 7;   // "Import town" gets 24 px more
    const Profile *s = sel();
    bool busy = game != nullptr;
    if (ui.button("new", x + 10, by, bw, 36, "New")) { dlg = D_NEW; f_name.clear(); f_email.clear(); f_skip = false; dlg_error.clear(); ui.focus = "f_name"; }
    if (ui.button("ren", x + 10 + (bw + 8), by, bw, 36, "Rename", s && !busy)) { dlg = D_RENAME; f_name = s->name; f_email = s->email; dlg_error.clear(); ui.focus = "f_name"; }
    if (ui.button("copy", x + 10 + 2 * (bw + 8), by, bw, 36, "Copy", s && !busy)) { dlg = D_COPY; f_name = s->name + " (copy)"; dlg_error.clear(); ui.focus = "f_name"; }
    if (ui.button("del", x + 10 + 3 * (bw + 8), by, bw, 36, "Delete", s && !busy)) { dlg = D_DELETE; dlg_error.clear(); }
    if (ui.button("town", x + 10 + 4 * (bw + 8), by, bw + 24, 36, "Import town", s && !busy)) {
        static std::pair<App *, int> ud{this, PICK_TOWN};
        static const SDL_DialogFileFilter flt[] = {{"Town files", "pb;bin;gz;land;dat"}, {"All files", "*"}};
        SDL_ShowOpenFileDialog(dialog_done, &ud, ui.win, flt, 2, nullptr, false);
    }
    if (ui.button("donuts", x + 10 + 6 * (bw + 8) + 24, by, bw, 36, "Donuts", s && s->level && !busy)) { dlg = D_DONUTS; f_count = "10"; dlg_error.clear(); ui.focus = "f_count"; }
    if (ui.button("open", x + 10 + 5 * (bw + 8) + 24, by, bw, 36, "Folder", s != nullptr)) {
        std::string dir = profile_dir(P.data, s->folder);
#ifdef _WIN32
        for (auto &c : dir) if (c == '/') c = '\\';
        SDL_OpenURL(("file:///" + dir).c_str());
#else
        SDL_OpenURL(("file://" + dir).c_str());
#endif
    }
}

void App::draw_side(float x, float y, float w) {
    const Profile *s = sel();
    // Play
    bool can = apk.installed && s && !game;
    if (ui.button("play", x, y, w, 64, "PLAY", can, Ui::B_PLAY)) play();
    std::string why = !apk.installed ? "First import the game's APK (below)." : !s ? "Make or choose a savegame on the left." : "Plays \"" + s->name + "\"";
    ui.text_c(F_SMALL, x + w / 2, y + 72, why, apk.installed && s ? pal::dim : pal::yellow);

    // game files
    float gy = y + 110;
    ui.fill(x, gy, w, 150, pal::panel);
    ui.text(F_BOLD, x + 14, gy + 10, "Game files", pal::text);
    bool importing;
    { std::lock_guard<std::mutex> l(imp.m); importing = imp.running; }
    if (importing) {
        std::lock_guard<std::mutex> l(imp.m);
        ui.text(F_SMALL, x + 14, gy + 40, imp.what, pal::dim, w - 28);
        ui.progress(x + 14, gy + 64, w - 28, 14, imp.frac);
        if (ui.button("imp_stop", x + 14, gy + 98, 120, 36, "Stop")) imp_cancel = true;
    } else {
        if (apk.installed) {
            ui.text(F_BODY, x + 14, gy + 40, "Installed: version " + apk.version, pal::green);
            if (apk.version != APK_EXPECTED_VERSION)
                ui.text(F_SMALL, x + 14, gy + 64, std::string("This port was made for ") + APK_EXPECTED_VERSION + "; others may not work.", pal::yellow, w - 28);
            else ui.text(F_SMALL, x + 14, gy + 64, "From your own APK. Import again to replace it.", pal::faint, w - 28);
        } else {
            ui.text(F_BODY, x + 14, gy + 40, "Not imported yet", pal::yellow);
            ui.text(F_SMALL, x + 14, gy + 64, std::string("Choose your Tapped Out ") + APK_EXPECTED_VERSION + " APK, or drop it here.", pal::dim, w - 28);
        }
        if (ui.button("imp", x + 14, gy + 98, 160, 36, "Import APK...", !game, apk.installed ? Ui::B_NORMAL : Ui::B_PRIMARY)) {
            static std::pair<App *, int> ud{this, PICK_APK};
            static const SDL_DialogFileFilter flt[] = {{"Android APK", "apk;xapk;apkm"}, {"All files", "*"}};
            SDL_ShowOpenFileDialog(dialog_done, &ud, ui.win, flt, 2, nullptr, false);
        }
    }

    // DLC
    float dy = gy + 166;
    ui.fill(x, dy, w, 196, pal::panel);
    ui.text(F_BOLD, x + 14, dy + 10, "DLC (events, characters, buildings)", pal::text, w - 28);
    bool dl_running;
    { std::lock_guard<std::mutex> l(dl.m); dl_running = dl.running; }
    DlcLocal st;
    bool checking;
    { std::lock_guard<std::mutex> l(chk.m); st = chk.st; checking = chk.running || !chk.done; }
    if (dl_running) {
        std::lock_guard<std::mutex> l(dl.m);
        double frac = dl.bytes_total ? (double)dl.bytes_done / dl.bytes_total : 0;
        std::string line = dl.files_total ? std::to_string(dl.files_done) + " of " + std::to_string(dl.files_total) + " files, " + fmt_gb(dl.bytes_done) + " of about " + fmt_gb(dl.bytes_total)
                                          : dl.phase;
        ui.text(F_BODY, x + 14, dy + 40, line, pal::text, w - 28);
        ui.text(F_SMALL, x + 14, dy + 64, dl.phase, pal::faint, w - 28);
        ui.progress(x + 14, dy + 88, w - 28, 14, frac);
    } else if (checking) {
        ui.text(F_BODY, x + 14, dy + 40, "Checking the DLC folder...", pal::dim);
    } else if (!st.have_index) {
        ui.text(F_BODY, x + 14, dy + 40, "Not downloaded", pal::yellow);
        ui.text(F_SMALL, x + 14, dy + 64, "About 12 GB from EA's download server (English).", pal::dim, w - 28);
    } else {
        bool complete = st.files_present >= st.files_total;
        ui.text(F_BODY, x + 14, dy + 40, complete ? "Complete: " + std::to_string(st.files_total) + " files" :
                                                    std::to_string(st.files_present) + " of " + std::to_string(st.files_total) + " files",
                complete ? pal::green : pal::yellow);
        ui.text(F_SMALL, x + 14, dy + 64, complete ? "Download again to fetch anything new." : "Press Download to continue.", pal::dim, w - 28);
        if (!complete) ui.progress(x + 14, dy + 88, w - 28, 8, st.files_total ? (double)st.files_present / st.files_total : 0);
    }
    ui.text(F_SMALL, x + 14, dy + 112, "Folder: " + ui_shorten_path(ui, F_SMALL, P.dlc, w - 80), pal::faint);
    if (dl_running) {
        if (ui.button("dl_stop", x + 14, dy + 144, 120, 36, "Stop")) dl_cancel = true;
    } else {
        if (ui.button("dl", x + 14, dy + 144, 140, 36, "Download", !checking, st.have_index ? Ui::B_NORMAL : Ui::B_PRIMARY)) {
            long long free_b = fs_free_space(P.dlc);
            dlg = D_DLC_CONFIRM;
            dlg_text = "Download the DLC from EA's server into\n" + P.dlc + "\n\nAbout 12 GB in all (files already there are skipped)." +
                       (free_b >= 0 ? "\nFree space there: " + fmt_gb(free_b) : "");
        }
        if (ui.button("dl_dir", x + 166, dy + 144, 170, 36, "Change folder...", !checking)) {
            static std::pair<App *, int> ud{this, PICK_DLC_DIR};
            SDL_ShowOpenFolderDialog(dialog_done, &ud, ui.win, P.dlc.c_str(), false);
        }
    }

    // video
    float vy = dy + 212;
    ui.fill(x, vy, w, 162, pal::panel);
    ui.text(F_BOLD, x + 14, vy + 10, "Video", pal::text);
    ui.text(F_BODY, x + 14, vy + 46, "Display", pal::dim);
    if (ui.button("v_mode", x + 120, vy + 38, w - 134, 34, video_window ? "Window" : "Borderless fullscreen", !game)) {
        video_window = !video_window;
        save_cfg();
    }
    ui.text(F_BODY, x + 14, vy + 88, "Resolution", pal::dim);
    static const char *res_list[] = {"desktop", "1920x1080", "1600x900", "1280x720"};
    auto times = [](std::string r) { size_t p = r.find('x'); return p == std::string::npos ? r : r.substr(0, p) + " \u00D7 " + r.substr(p + 1); };
    std::string res_label = video_res == "desktop" ? "Desktop" : times(video_res);
    if (video_res == "desktop") {
        const SDL_DisplayMode *m = SDL_GetDesktopDisplayMode(SDL_GetPrimaryDisplay());
        if (m) {
            float d = m->pixel_density > 0 ? m->pixel_density : 1.0f;
            res_label += " (" + times(std::to_string((int)(m->w * d + 0.5f)) + "x" + std::to_string((int)(m->h * d + 0.5f))) + ")";
        }
    }
    if (ui.button("v_res", x + 120, vy + 80, w - 134, 34, res_label, !game)) {
        size_t i = 0;
        while (i < 4 && video_res != res_list[i]) i++;
        video_res = res_list[(i + 1) % 4];
        save_cfg();
    }
    ui.text(F_SMALL, x + 14, vy + 124, "Lower resolution: bigger menus, softer picture.", pal::faint, w - 28);
    ui.text(F_SMALL, x + 14, vy + 142, "In the game: Alt+Enter or F11 switches it.", pal::faint, w - 28);
}

// a centred dialog box; returns its rect via x,y
// 1234567 -> "1,234,567"
static std::string fmt_num(long long v) {
    std::string d = std::to_string(v < 0 ? -v : v), out;
    for (size_t i = 0; i < d.size(); i++) { if (i && (d.size() - i) % 3 == 0) out += ','; out += d[i]; }
    return (v < 0 ? "-" : "") + out;
}
static void dialog_box(Ui &ui, float w, float h, const std::string &title, float &x, float &y) {
    ui.fill(0, 0, W, H, Col{0, 0, 0, 150});
    x = (W - w) / 2;
    y = (H - h) / 2;
    ui.fill(x, y, w, h, pal::panel);
    ui.frame(x, y, w, h, pal::line);
    ui.fill(x, y, w, 4, pal::yellow);
    ui.text(F_BOLD, x + 20, y + 18, title, pal::text);
}
static void multiline(Ui &ui, float x, float y, float w, const std::string &s, Col c) {
    size_t p = 0;
    while (p <= s.size()) {
        size_t e = s.find('\n', p);
        if (e == std::string::npos) e = s.size();
        ui.text(F_BODY, x, y, s.substr(p, e - p), c, w);
        y += ui.line_h(F_BODY) + 2;
        p = e + 1;
    }
}

void App::draw_dialog() {
    if (dlg == D_NONE) { ui.modal = false; return; }
    ui.modal = true;
    float x, y;
    std::string err;
    const Profile *s = sel();
    if (dlg == D_NEW || dlg == D_RENAME || dlg == D_COPY) {
        bool with_email = dlg != D_COPY;
        float h = dlg == D_NEW ? 340 : with_email ? 300 : 220;
        dialog_box(ui, 520, h, dlg == D_NEW ? "New savegame" : dlg == D_RENAME ? "Rename savegame" : "Copy savegame", x, y);
        ui.text(F_SMALL, x + 20, y + 54, dlg == D_COPY ? "Name for the copy (it gets the same town as \"" + (s ? s->name : "") + "\")" : "Player name", pal::dim, 480);
        bool enter = ui.field("f_name", x + 20, y + 74, 480, f_name, "e.g. Homer", true);
        if (with_email) {
            ui.text(F_SMALL, x + 20, y + 122, "Email (optional, only stored with the profile)", pal::dim);
            enter |= ui.field("f_email", x + 20, y + 142, 480, f_email, "", true, 120);
        }
        if (dlg == D_NEW) {
            if (ui.button("f_skip", x + 20, y + 196, 200, 36, f_skip ? "Skip tutorial: YES" : "Skip tutorial: NO", true,
                          f_skip ? Ui::B_PRIMARY : Ui::B_NORMAL, true)) f_skip = !f_skip;
            ui.text(F_SMALL, x + 232, y + 198, "Start as if the tutorial was played, with the", pal::dim, 270);
            ui.text(F_SMALL, x + 232, y + 216, "debris on your land cleaned (cash + XP).", pal::dim, 270);
        }
        if (ui.key_tab && with_email) ui.focus = ui.focus == "f_name" ? "f_email" : "f_name";
        if (!dlg_error.empty()) ui.text(F_SMALL, x + 20, y + h - 82, dlg_error, pal::red_hi, 480);
        bool ok = ui.button("d_ok", x + 520 - 20 - 120, y + h - 54, 120, 36, dlg == D_NEW ? "Create" : dlg == D_RENAME ? "Save" : "Copy", true, Ui::B_PRIMARY, true) || enter;
        bool cancel = ui.button("d_cancel", x + 520 - 20 - 250, y + h - 54, 120, 36, "Cancel", true, Ui::B_NORMAL, true) || ui.key_esc;
        if (ok) {
            if (dlg == D_NEW) {
                std::string f = profile_create(P.data, f_name, f_email, err, f_skip);
                if (!f.empty()) { selected = f; reload_profiles(); dlg = D_NONE; say("Made \"" + f_name + "\". Press PLAY to start its town." + (f_skip ? " (The game restarts once to skip the tutorial.)" : "")); }
            } else if (dlg == D_RENAME && s) {
                if (profile_rename(P.data, s->folder, f_name, f_email, err)) { reload_profiles(); dlg = D_NONE; say("Saved."); }
            } else if (dlg == D_COPY && s) {
                std::string f = profile_copy(P.data, s->folder, f_name, err);
                if (!f.empty()) { selected = f; reload_profiles(); dlg = D_NONE; say("Copied to \"" + f_name + "\"."); }
            }
            dlg_error = err;
        } else if (cancel) dlg = D_NONE;
    } else if (dlg == D_DELETE && s) {
        dialog_box(ui, 520, 210, "Delete savegame", x, y);
        multiline(ui, x + 20, y + 56, 480, "Delete \"" + s->name + "\" and its town?\nThis cannot be undone.", pal::text);
        if (!dlg_error.empty()) ui.text(F_SMALL, x + 20, y + 120, dlg_error, pal::red_hi, 480);
        if (ui.button("d_del", x + 360, y + 156, 140, 36, "Delete", true, Ui::B_DANGER, true)) {
            if (profile_delete(P.data, s->folder, err)) { dlg = D_NONE; reload_profiles(); say("Deleted."); }
            else dlg_error = err;
        }
        if (ui.button("d_cancel", x + 210, y + 156, 140, 36, "Keep it", true, Ui::B_NORMAL, true) || ui.key_esc) dlg = D_NONE;
    } else if (dlg == D_TOWN && s) {
        dialog_box(ui, 560, 240, "Import town", x, y);
        multiline(ui, x + 20, y + 56, 520, "Replace the town of \"" + s->name + "\" with\n" + fs_basename(dlg_path) +
                  "?\nThe current town is kept as land.before-import.pb in its folder.", pal::text);
        if (!dlg_error.empty()) ui.text(F_SMALL, x + 20, y + 146, dlg_error, pal::red_hi, 520);
        if (ui.button("d_imp", x + 400, y + 186, 140, 36, "Import", true, Ui::B_PRIMARY, true)) {
            if (profile_import_town(P.data, s->folder, dlg_path, err)) { dlg = D_NONE; reload_profiles(); say("Town imported into \"" + s->name + "\"."); }
            else dlg_error = err;
        }
        if (ui.button("d_cancel", x + 250, y + 186, 140, 36, "Cancel", true, Ui::B_NORMAL, true) || ui.key_esc) dlg = D_NONE;
    } else if (dlg == D_DONUTS && s) {
        long long money = 0, donuts = 0;
        int level = 0;
        bool have = profile_wallet(P.data, s->folder, money, level, donuts);
        long long price = exchange_price(level), most = have && price ? money / price : 0;
        dialog_box(ui, 560, 330, "Donuts for money", x, y);
        if (!have) multiline(ui, x + 20, y + 56, 520, "This savegame has no town yet: play it once first.", pal::text);
        else {
            multiline(ui, x + 20, y + 56, 520,
                      "Town of \"" + s->name + "\": level " + std::to_string(level) + ", " + fmt_num(money) + " money, " +
                          fmt_num(donuts) + " donuts.\nOne donut costs " + fmt_num(price) + " money (100 x the level).\nYou can afford " + fmt_num(most) + ".",
                      pal::text);
            ui.text(F_SMALL, x + 20, y + 150, "How many donuts", pal::dim);
            for (auto it = f_count.begin(); it != f_count.end();) it = isdigit((unsigned char)*it) ? it + 1 : f_count.erase(it);
            if (f_count.size() > 9) f_count.resize(9);
            bool enter = ui.field("f_count", x + 20, y + 170, 200, f_count, "10", true, 9);
            if (ui.button("d_max", x + 232, y + 170, 90, 36, "Most", most > 0)) f_count = std::to_string(most);
            long long n = f_count.empty() ? 0 : atoll(f_count.c_str());
            ui.text(F_SMALL, x + 336, y + 180, n > 0 ? "costs " + fmt_num(n * price) : "", n * price > money ? pal::red_hi : pal::dim, 200);
            if (!dlg_error.empty()) ui.text(F_SMALL, x + 20, y + 222, dlg_error, pal::red_hi, 520);
            bool ok = ui.button("d_ok", x + 400, y + 276, 140, 36, "Exchange", n > 0 && n <= most, Ui::B_PRIMARY, true) || (enter && n > 0 && n <= most);
            if (ok) {
                if (profile_exchange(P.data, s->folder, n, err)) { dlg = D_NONE; reload_profiles(); say("Exchanged " + fmt_num(n * price) + " money for " + fmt_num(n) + " donuts."); }
                else dlg_error = err;
            }
        }
        if (ui.button("d_cancel", x + 250, y + 276, 140, 36, have ? "Cancel" : "OK", true, Ui::B_NORMAL, true) || ui.key_esc) dlg = D_NONE;
    } else if (dlg == D_DLC_CONFIRM) {
        dialog_box(ui, 600, 250, "Download the DLC", x, y);
        multiline(ui, x + 20, y + 56, 560, dlg_text, pal::text);
        if (ui.button("d_dl", x + 440, y + 196, 140, 36, "Download", true, Ui::B_PRIMARY, true)) { dlg = D_NONE; start_download(); }
        if (ui.button("d_cancel", x + 290, y + 196, 140, 36, "Cancel", true, Ui::B_NORMAL, true) || ui.key_esc) dlg = D_NONE;
    } else if (dlg == D_PATH) {
        const char *what = path_kind == PICK_APK ? "Tapped Out APK file" : path_kind == PICK_TOWN ? "town file" : "DLC folder";
        dialog_box(ui, 640, 250, std::string("Where is the ") + what + "?", x, y);
        ui.text(F_SMALL, x + 20, y + 54, "No file window is available here. Type or paste the full path (Ctrl+V):", pal::dim, 600);
        bool enter = ui.field("f_path", x + 20, y + 76, 600, f_path, path_kind == PICK_DLC_DIR ? "" : "e.g. G:\\Downloads\\TappedOut.apk", true, 1000);
        if (!dlg_error.empty()) ui.text(F_SMALL, x + 20, y + 124, dlg_error, pal::red_hi, 600);
        bool ok = ui.button("d_ok", x + 500, y + 196, 120, 36, "OK", true, Ui::B_PRIMARY, true) || enter;
        if (ui.button("d_cancel", x + 370, y + 196, 120, 36, "Cancel", true, Ui::B_NORMAL, true) || ui.key_esc) dlg = D_NONE;
        else if (ok) {
            std::string p = clean_path(f_path);
            bool good = path_kind == PICK_DLC_DIR ? (!p.empty() && (fs_isdir(p) || fs_mkdirs(p))) : (fs_exists(p) && !fs_isdir(p));
            if (!good) dlg_error = path_kind == PICK_DLC_DIR ? "That folder cannot be used." : "No file found at: " + p;
            else { dlg = D_NONE; picked(path_kind, p); }
        }
    } else if (dlg == D_MESSAGE) {
        int lines = 1;
        for (char c : dlg_text) lines += c == '\n';
        float h = 130 + lines * (ui.line_h(F_BODY) + 2);
        dialog_box(ui, 600, h, "Snopsmis-Taplet-Tapfest", x, y);
        multiline(ui, x + 20, y + 56, 560, dlg_text, pal::text);
        if (ui.button("d_ok", x + 460, y + h - 54, 120, 36, "OK", true, Ui::B_PRIMARY, true) || ui.key_enter || ui.key_esc) dlg = D_NONE;
    } else {
        dlg = D_NONE;
    }
}

void App::frame() {
    // background results
    {
        std::lock_guard<std::mutex> l(imp.m);
        if (imp.done) {
            imp.done = false;
            apk = apk_installed(P.data);
            if (imp.ok) say("The APK was imported (version " + apk.version + ").", pal::green);
            else message("The APK could not be imported:\n" + imp.error);
        }
    }
    {
        std::lock_guard<std::mutex> l(dl.m);
        if (dl.finished) {
            dl.finished = false;
            if (!dl.error.empty()) say(dl.error, pal::yellow);
            else say(dl.phase, dl.failed ? pal::yellow : pal::green);
            start_check();
        }
    }
    {
        std::vector<std::pair<int, std::string>> res;
        { std::lock_guard<std::mutex> l(dlg_m); res.swap(dlg_results); }
        for (auto &r : res) {
            if (r.second.empty()) continue;
            if (r.second[0] == '\x01') {   // no file window on this system: ask for the path instead
                dlg = D_PATH;
                path_kind = r.first;
                f_path = r.first == PICK_DLC_DIR ? P.dlc : "";
                dlg_error.clear();
                ui.focus = "f_path";
                continue;
            }
            picked(r.first, r.second);
        }
    }

    ui.begin_frame();
    ui.fill(0, 0, W, H, pal::bg);
    ui.text(F_TITLE, 34, 18, "Snopsmis-Taplet-Tapfest", pal::yellow);
    ui.text(F_BODY, 34 + ui.text_w(F_TITLE, "Snopsmis-Taplet-Tapfest") + 14, 28, "launcher", pal::dim);
    draw_list(20, 70, 590, 650);
    draw_side(630, 70, 350);
    ui.text(F_SMALL, 34, 732, status, status_col, 930);
    draw_dialog();
    ui.end_frame();
}

// ---- command line -------------------------------------------------------------------------------
static int cli(const Paths &P, int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i], err;
        if (a == "--list") {
            for (auto &p : profiles_list(P.data))
                printf("%-24s name=%s email=%s town=%s level=%d last=%s\n", p.folder.c_str(), p.name.c_str(), p.email.c_str(), p.town.c_str(), p.level,
                       fmt_time(p.last_played).c_str());
            return 0;
        }
        if (a == "--new" && i + 1 < argc) {
            std::string f = profile_create(P.data, argv[i + 1], i + 2 < argc ? argv[i + 2] : "", err);
            printf("%s\n", f.empty() ? err.c_str() : f.c_str());
            return f.empty();
        }
        if (a == "--exchange" && i + 2 < argc) {   // test: FOLDER DONUTS
            long long m0, d0, m1, d1;
            int lv;
            profile_wallet(P.data, argv[i + 1], m0, lv, d0);
            bool ok = profile_exchange(P.data, argv[i + 1], atoll(argv[i + 2]), err);
            profile_wallet(P.data, argv[i + 1], m1, lv, d1);
            printf("%s: level %d, money %lld -> %lld, donuts %lld -> %lld\n", ok ? "ok" : err.c_str(), lv, m0, m1, d0, d1);
            return !ok;
        }
        if (a == "--copy" && i + 2 < argc) {
            std::string f = profile_copy(P.data, argv[i + 1], argv[i + 2], err);
            printf("%s\n", f.empty() ? err.c_str() : f.c_str());
            return f.empty();
        }
        if (a == "--import-town" && i + 2 < argc) {
            bool ok = profile_import_town(P.data, argv[i + 1], argv[i + 2], err);
            printf("%s\n", ok ? "ok" : err.c_str());
            return !ok;
        }
        if (a == "--import-apk" && i + 1 < argc) {
            std::atomic<bool> cancel{false};
            int last = -1;
            bool ok = apk_import(argv[i + 1], P.data, [&](double f, const std::string &w) {
                int pc = (int)(f * 100);
                if (pc / 10 != last / 10) { printf("%3d%% %s\n", pc, w.c_str()); fflush(stdout); last = pc; }
            }, cancel, err);
            printf("%s\n", ok ? "imported" : err.c_str());
            return !ok;
        }
        if (a == "--dlc-status") {
            DlcLocal s = dlc_local_state(P.dlc);
            printf("index=%d files=%d present=%d about=%s\n", s.have_index, s.files_total, s.files_present, fmt_gb(s.bytes_total).c_str());
            return 0;
        }
        if (a == "--dlc-download") {
            DlcStatus st;
            std::atomic<bool> cancel{false};
            st.running = true;
            std::thread t([&]() { dlc_download(P.dlc, st, cancel); });
            std::string last;
            while (true) {
                SDL_Delay(1000);
                std::lock_guard<std::mutex> l(st.m);
                std::string line = st.phase + "  " + std::to_string(st.files_done) + "/" + std::to_string(st.files_total);
                if (line != last) { printf("%s\n", line.c_str()); fflush(stdout); last = line; }
                if (st.finished) break;
            }
            t.join();
            printf("%s failed=%d\n", st.error.empty() ? "done" : st.error.c_str(), st.failed);
            return st.failed || !st.error.empty();
        }
    }
    return -1;   // no command: open the window
}

int main(int argc, char **argv) {
    Paths P;
    const char *bp = SDL_GetBasePath();
    P.base = bp ? bp : ".";
    std::string dlc_arg, shot;
    int test_frames = -1;
    std::map<int, std::string> script;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--base" && i + 1 < argc) P.base = argv[++i];
        else if (a == "--dlc" && i + 1 < argc) dlc_arg = argv[++i];
        else if (a == "--test-shot" && i + 1 < argc) shot = argv[++i];
        else if (a == "--test-frames" && i + 1 < argc) test_frames = atoi(argv[++i]);
        else if ((a == "--test-click" || a == "--test-type" || a == "--test-key") && i + 1 < argc) {
            std::string v = argv[++i];
            size_t c = v.find(':');
            if (c != std::string::npos) script[atoi(v.c_str())] += a.substr(7) + ":" + v.substr(c + 1) + "\n";
        }
    }
    P.test = test_frames >= 0;
    P.data = fs_join(P.base, "data");
    P.logs = fs_join(P.base, "logs");
    P.fonts = fs_join(P.base, "fonts");
#ifdef _WIN32
    P.game = fs_join(P.base, "Snopsmis-Taplet-Tapfest.exe");
#else
    P.game = fs_join(P.base, "Snopsmis-Taplet-Tapfest");
#endif
    auto cfg = cfg_read(fs_join(P.base, "launcher.cfg"));
    P.dlc = !dlc_arg.empty() ? dlc_arg : !cfg["dlc"].empty() ? cfg["dlc"] : fs_join(P.base, "dlc");

    int r = cli(P, argc, argv);
    if (r >= 0) return r;

    if (!SDL_Init(SDL_INIT_VIDEO)) { fprintf(stderr, "SDL: %s\n", SDL_GetError()); return 1; }
    App app;
    app.P = P;
    SDL_Window *win = nullptr;
    SDL_Renderer *ren = nullptr;
    if (!SDL_CreateWindowAndRenderer("Snopsmis-Taplet-Tapfest - launcher", (int)W, (int)H, SDL_WINDOW_RESIZABLE | (P.test ? SDL_WINDOW_HIDDEN : 0), &win, &ren)) {
        fprintf(stderr, "SDL: %s\n", SDL_GetError());
        return 1;
    }
    SDL_SetRenderLogicalPresentation(ren, (int)W, (int)H, SDL_LOGICAL_PRESENTATION_LETTERBOX);
    SDL_SetRenderVSync(ren, 1);
    std::string err;
    if (!app.ui.init(win, ren, P.fonts, err)) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Snopsmis-Taplet-Tapfest launcher", err.c_str(), win);
        return 1;
    }
    SDL_StartTextInput(win);
    app.apk = apk_installed(P.data);
    app.selected = cfg["last"];
    app.video_window = cfg["video_mode"] == "window";
    if (!cfg["video_res"].empty()) app.video_res = cfg["video_res"];
    app.reload_profiles();
    app.start_check();
    if (!fs_exists(P.game)) app.say("The game program (" + fs_basename(P.game) + ") is missing next to the launcher.", pal::yellow);
    else if (!app.apk.installed) app.say("Welcome! Start by importing your Tapped Out APK (right side).");

    bool running = true;
    for (int frame = 0; running && (test_frames < 0 || frame < test_frames); frame++) {
        SDL_Event ev;
        bool got = test_frames >= 0 ? SDL_PollEvent(&ev) : SDL_WaitEventTimeout(&ev, app.game ? 250 : 100);
        while (got) {
            if (ev.type == SDL_EVENT_QUIT || ev.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) running = false;
            if (ev.type == SDL_EVENT_DROP_FILE && ev.drop.data && !app.game) {
                std::string f = ev.drop.data, low = f;
                for (auto &c : low) c = (char)tolower((unsigned char)c);
                bool apk_file = low.size() > 4 && (low.rfind(".apk") == low.size() - 4 || low.rfind(".xapk") == low.size() - 5 || low.rfind(".apkm") == low.size() - 5);
                if (apk_file) app.start_import(f);
                else if (app.sel()) { app.dlg = App::D_TOWN; app.dlg_path = f; app.dlg_error.clear(); }
            }
            app.ui.event(ev);
            got = SDL_PollEvent(&ev);
        }
        // scripted test input
        auto it = script.find(frame);
        if (it != script.end()) {
            size_t p = 0;
            std::string s = it->second;
            while (p < s.size()) {
                size_t e = s.find('\n', p);
                std::string cmd = s.substr(p, e - p);
                p = e + 1;
                std::string kind = cmd.substr(0, cmd.find(':')), v = cmd.substr(cmd.find(':') + 1);
                if (kind == "click") {
                    float x, y;
                    if (sscanf(v.c_str(), "%f,%f", &x, &y) == 2) { app.ui.mx = x; app.ui.my = y; app.ui.pressed = true; app.ui.down = true; }
                    script[frame + 1] += "release:" + v + "\n";
                } else if (kind == "release") { app.ui.down = false; app.ui.released = true; }
                else if (kind == "type") app.ui.typed += v;
                else if (kind == "key") {
                    if (v == "enter") app.ui.key_enter = true;
                    if (v == "esc") app.ui.key_esc = true;
                    if (v == "tab") app.ui.key_tab = true;
                }
            }
        }
        if (app.game) {
            int code = 0;
            if (SDL_WaitProcess(app.game, false, &code)) {
                SDL_DestroyProcess(app.game);
                app.game = nullptr;
                if (code == 3) {   // the game's PC options: restart with new settings (town saved)
                    app.play();
                    if (app.game) { app.ui.end_frame(); continue; }
                }
                SDL_ShowWindow(win);
                SDL_RaiseWindow(win);
                app.reload_profiles();
                if (code != 0) app.message("The game stopped with an error (code " + std::to_string(code) + ").\nIts log is " + fs_join(P.logs, "tsto.log"));
                else app.say("Welcome back. Your town was saved.");
            }
            app.ui.end_frame();
            SDL_Delay(100);   // nothing is drawn while the game runs, so nothing else paces this loop
            continue;
        }
        app.frame();
        if (!shot.empty() && frame == test_frames - 1) {
            if (SDL_Surface *s = SDL_RenderReadPixels(ren, nullptr)) {
                SDL_SaveBMP(s, shot.c_str());
                SDL_DestroySurface(s);
            }
        }
        SDL_RenderPresent(ren);
    }
    if (app.game && test_frames >= 0) {   // a test run ends: do not leave its game running
        SDL_KillProcess(app.game, true);
        SDL_WaitProcess(app.game, true, nullptr);
        SDL_DestroyProcess(app.game);
    }
    app.save_cfg();
    app.dl_cancel = true;
    app.imp_cancel = true;
    SDL_Delay(100);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}
