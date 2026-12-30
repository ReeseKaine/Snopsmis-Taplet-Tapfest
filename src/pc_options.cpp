#include <atomic>
// pc_options.cpp -- the PC options panel (F10 or the button at the top right of the town).
//
//   Interface size  100% .. 50%: the game draws a bigger picture (picture = chosen size / UI size)
//                   that is scaled into the window, so its menus look smaller and more of the town
//                   fits. The game reads its screen size once, so this applies after a restart
//                   (the panel offers one; the town is saved first, the launcher starts it again).
//   Zoom out        how far the town can zoom out, beyond the game's own limit (after a restart:
//                   the camera copies its range when a town loads).
//   Display         fullscreen <-> window (the window can be maximized and minimized).
// Saved in <data>/pc_options.txt.
#include "pc_options.h"
#include "gles.h"
#include "host.h"
#include "overlay.h"

#include <SDL3/SDL.h>
#include <algorithm>
#include <fstream>
#include <map>
#include <sstream>

static const int UI_SIZES[] = {100, 85, 70, 60, 50};
static const int N_UI = 5;
static const float ZOOMS[] = {1.0f, 0.5f, 1.0f / 3, 0.2f, 0.1f};
static const char *ZOOM_NAMES[] = {"Game's limit", "2x farther", "3x farther", "5x farther", "10x (whole town)"};
static const int N_ZOOM = 5;

static std::string g_file;
static int g_ui = 0, g_ui_running = 0, g_zoom = 0, g_zoom_running = 0;
static bool g_open = false;
static std::atomic<bool> g_restart{false};
static std::map<std::string, std::string> g_extra;   // other keys, kept as they are

extern float g_zoom_out;   // main.cpp: the zoom-out limit hook (set once, at start)

static void save() {
    if (g_file.empty()) return;
    std::ofstream f(g_file, std::ios::binary);
    f << "ui_size=" << UI_SIZES[g_ui] << "\nzoom_out=" << g_zoom << "\n";
    for (auto &e : g_extra) f << e.first << "=" << e.second << "\n";
}

void pc_options_load(const std::string &data_dir) {
    g_file = data_dir + "/pc_options.txt";
    std::ifstream f(g_file, std::ios::binary);
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        if (k == "ui_size") {
            int pct = atoi(v.c_str());
            for (int i = 0; i < N_UI; i++) if (UI_SIZES[i] == pct) g_ui = i;
        } else if (k == "zoom_out") {
            g_zoom = std::clamp(atoi(v.c_str()), 0, N_ZOOM - 1);
        } else g_extra[k] = v;
    }
    g_ui_running = g_ui;
    g_zoom_running = g_zoom;
    g_zoom_out = ZOOMS[g_zoom];
    glog("[options] interface size %d%%, zoom out: %s\n", UI_SIZES[g_ui], ZOOM_NAMES[g_zoom]);
}

float pc_ui_scale() { return UI_SIZES[g_ui_running] / 100.0f; }
bool pc_restart_wanted() { return g_restart; }


int pc_take_restart_fullscreen() {
    auto it = g_extra.find("restart_fullscreen");
    if (it == g_extra.end()) return -1;
    int v = atoi(it->second.c_str());
    g_extra.erase(it);
    save();
    return v;
}
void pc_set_restart_fullscreen(bool on) { g_extra["restart_fullscreen"] = on ? "1" : "0"; save(); }
// from another thread (the in-process server, after "skip the tutorial"): quit, and the launcher starts the game again
void pc_request_restart() { pc_set_restart_fullscreen(gl_is_fullscreen()); g_restart = true; }

// ---- layout (picture pixels; u = picture pixels per window pixel) ----------------------------------
struct Box { float x, y, w, h; bool in(float px, float py) const { return px >= x && py >= y && px < x + w && py < y + h; } };
enum Act { A_NONE, A_MENU, A_UI_MINUS, A_UI_PLUS, A_ZOOM_MINUS, A_ZOOM_PLUS, A_DISPLAY, A_MINIMIZE, A_RESTART, A_CLOSE, A_PANEL };
struct Btn { Box b; Act a; };
static std::vector<Btn> g_btns;   // from the last drawn frame
static bool g_shown_button = false;

static const Color C_PANEL{24, 28, 40, 235}, C_BTN{60, 110, 200, 255}, C_BTN_OFF{70, 74, 86, 255}, C_TEXT{255, 255, 255, 255},
    C_DIM{190, 196, 210, 255}, C_GO{40, 160, 80, 255}, C_DARK{0, 0, 0, 120};

static void button(const Box &b, const std::string &label, float px, Color bg, Act a, bool enabled = true) {
    overlay_rect(b.x, b.y, b.w, b.h, enabled ? bg : C_BTN_OFF);
    float tw = overlay_text_width(label, px, true);
    overlay_text(b.x + (b.w - tw) / 2, b.y + (b.h - px * 1.17f) / 2, label, px, enabled ? C_TEXT : C_DIM, true);
    if (enabled) g_btns.push_back({b, a});
}

void pc_menu_draw(int pw, int ph, float u, bool in_town) {
    g_btns.clear();
    g_shown_button = in_town;
    if (!in_town && !g_open) return;
    if (!overlay_begin(pw, ph)) return;
    // the menu button: three bars, top right
    if (!g_open) {
        float s = 44 * u, x = pw - s - 12 * u, y = 12 * u;
        Box b{x, y, s, s};
        overlay_rect(b.x, b.y, b.w, b.h, C_DARK);
        for (int i = 0; i < 3; i++) overlay_rect(x + 10 * u, y + (11 + i * 9) * u, s - 20 * u, 4 * u, C_TEXT);
        g_btns.push_back({b, A_MENU});
        overlay_end();
        return;
    }
    overlay_rect(0, 0, (float)pw, (float)ph, Color{0, 0, 0, 110});
    float W = 600 * u, H = 470 * u, x0 = (pw - W) / 2, y0 = (ph - H) / 2;
    if (H > ph) y0 = 0;
    overlay_rect(x0, y0, W, H, C_PANEL);
    g_btns.push_back({Box{x0, y0, W, H}, A_PANEL});
    float T = 30 * u, F = 21 * u, S = 16 * u;
    overlay_text(x0 + 28 * u, y0 + 20 * u, "PC options", T, C_TEXT, true);
    button(Box{x0 + W - 58 * u, y0 + 16 * u, 42 * u, 42 * u}, "X", F, Color{150, 50, 50, 255}, A_CLOSE);

    float lx = x0 + 28 * u, cx = x0 + 250 * u, bw = 44 * u, bh = 40 * u, vw = 220 * u;
    auto stepper = [&](float y, const std::string &label, const std::string &value, Act minus, Act plus, bool can_minus, bool can_plus) {
        overlay_text(lx, y + 8 * u, label, F, C_TEXT, true);
        button(Box{cx, y, bw, bh}, "-", F * 1.2f, C_BTN, minus, can_minus);
        float tw = overlay_text_width(value, F, true);
        overlay_text(cx + bw + (vw - tw) / 2, y + 8 * u, value, F, C_TEXT, true);
        button(Box{cx + bw + vw, y, bw, bh}, "+", F * 1.2f, C_BTN, plus, can_plus);
    };
    float y = y0 + 84 * u;
    // bigger percentage = bigger menus; "+" makes the interface bigger
    stepper(y, "Interface size", std::to_string(UI_SIZES[g_ui]) + "%", A_UI_MINUS, A_UI_PLUS, g_ui < N_UI - 1, g_ui > 0);
    overlay_text(lx, y + 48 * u, "Smaller menus leave more room for the town.", S, C_DIM);
    y += 90 * u;
    stepper(y, "Zoom out", ZOOM_NAMES[g_zoom], A_ZOOM_MINUS, A_ZOOM_PLUS, g_zoom > 0, g_zoom < N_ZOOM - 1);
    overlay_text(lx, y + 48 * u, "How far the mouse wheel can zoom out.", S, C_DIM);
    y += 80 * u;
    if (g_ui != g_ui_running || g_zoom != g_zoom_running) {
        overlay_text(lx, y + 6 * u, "Changes apply after a restart:", S, C_DIM);
        button(Box{cx, y, 308 * u, 32 * u}, "Restart now (your town is saved)", S, C_GO, A_RESTART);
    } else overlay_text(lx, y + 6 * u, "Size and zoom changes apply after a restart.", S, C_DIM);
    y += 52 * u;
    overlay_text(lx, y + 8 * u, "Display", F, C_TEXT, true);
    bool fs = gl_is_fullscreen();
    button(Box{cx, y, 308 * u, bh}, fs ? "Fullscreen (switch to window)" : "Window (switch to fullscreen)", S, C_BTN, A_DISPLAY);
    y += 56 * u;
    button(Box{cx, y, 308 * u, bh}, "Minimize the game", S, C_BTN, A_MINIMIZE);
    overlay_text(lx, y0 + H - 34 * u, "F10: this menu    F11: fullscreen    Esc: back", S, C_DIM);
    overlay_end();
}

bool pc_menu_open() { return g_open; }
void pc_menu_toggle() { g_open = !g_open; }
void pc_menu_close() { g_open = false; }

static void act(Act a) {
    switch (a) {
    case A_MENU: g_open = true; break;
    case A_CLOSE: g_open = false; break;
    case A_UI_MINUS: if (g_ui < N_UI - 1) { g_ui++; save(); } break;
    case A_UI_PLUS: if (g_ui > 0) { g_ui--; save(); } break;
    case A_ZOOM_MINUS: if (g_zoom > 0) { g_zoom--; save(); } break;
    case A_ZOOM_PLUS: if (g_zoom < N_ZOOM - 1) { g_zoom++; save(); } break;
    case A_DISPLAY: gl_toggle_fullscreen(); break;
    case A_MINIMIZE: g_open = false; if (SDL_Window *w = gl_sdl_window()) { if (gl_is_fullscreen()) gl_toggle_fullscreen(); SDL_MinimizeWindow(w); } break;
    case A_RESTART: g_restart = true; g_open = false; pc_set_restart_fullscreen(gl_is_fullscreen()); break;
    default: break;
    }
    if (a != A_NONE && a != A_PANEL) glog("[options] %d: interface %d%%, zoom %s\n", (int)a, UI_SIZES[g_ui], ZOOM_NAMES[g_zoom]);
}

// a click at picture position x, y: true when it belongs to the menu (the game does not get it)
bool pc_menu_click(int x, int y) {
    for (auto it = g_btns.rbegin(); it != g_btns.rend(); ++it)
        if (it->b.in((float)x, (float)y)) { act(it->a); return true; }
    return g_open;   // an open panel takes every click
}
