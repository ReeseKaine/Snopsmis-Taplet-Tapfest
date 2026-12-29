// ui.cpp -- see ui.h
#include "ui.h"
#include "fsutil.h"

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "stb_truetype.h"

#include <vector>

// Latin-1 (32..255) per font; anything else is drawn as '?'
static const int FIRST = 32, COUNT = 224, ATLAS = 1024;
static stbtt_packedchar glyphs[F_COUNT][COUNT];
static float font_px[F_COUNT] = {14.5f, 17.0f, 17.0f, 27.0f};
static float ascent[F_COUNT], lineh[F_COUNT];
static SDL_Texture *atlas;

bool Ui::init(SDL_Window *w, SDL_Renderer *rr, const std::string &font_dir, std::string &error) {
    win = w;
    r = rr;
    std::string reg, bold;
    if (!fs_read(fs_join(font_dir, "DejaVuSans.ttf"), reg) || !fs_read(fs_join(font_dir, "DejaVuSans-Bold.ttf"), bold)) {
        error = "The fonts folder is missing (" + font_dir + ").";
        return false;
    }
    std::vector<unsigned char> pix(ATLAS * ATLAS);
    stbtt_pack_context pc;
    if (!stbtt_PackBegin(&pc, pix.data(), ATLAS, ATLAS, 0, 1, nullptr)) { error = "font atlas"; return false; }
    stbtt_PackSetOversampling(&pc, 2, 1);
    for (int f = 0; f < F_COUNT; f++) {
        const std::string &ttf = (f == F_BOLD || f == F_TITLE) ? bold : reg;
        const unsigned char *data = (const unsigned char *)ttf.data();
        if (!stbtt_PackFontRange(&pc, data, 0, font_px[f], FIRST, COUNT, glyphs[f])) { error = "font packing"; return false; }
        stbtt_fontinfo fi;
        stbtt_InitFont(&fi, data, stbtt_GetFontOffsetForIndex(data, 0));
        int a, d, g;
        stbtt_GetFontVMetrics(&fi, &a, &d, &g);
        float sc = stbtt_ScaleForPixelHeight(&fi, font_px[f]);
        ascent[f] = a * sc;
        lineh[f] = (a - d + g) * sc;
    }
    stbtt_PackEnd(&pc);
    std::vector<Uint32> rgba(ATLAS * ATLAS);
    for (int i = 0; i < ATLAS * ATLAS; i++) rgba[i] = (Uint32)pix[i] << 24 | 0xFFFFFF;
    atlas = SDL_CreateTexture(r, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, ATLAS, ATLAS);
    if (!atlas) { error = SDL_GetError(); return false; }
    SDL_UpdateTexture(atlas, nullptr, rgba.data(), ATLAS * 4);
    SDL_SetTextureBlendMode(atlas, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    return true;
}

void Ui::event(const SDL_Event &e) {
    SDL_Event c = e;
    SDL_ConvertEventToRenderCoordinates(r, &c);
    switch (c.type) {
    case SDL_EVENT_MOUSE_MOTION: mx = c.motion.x; my = c.motion.y; break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
        if (c.button.button == SDL_BUTTON_LEFT) { down = pressed = true; mx = c.button.x; my = c.button.y; double_click = c.button.clicks >= 2; }
        break;
    case SDL_EVENT_MOUSE_BUTTON_UP:
        if (c.button.button == SDL_BUTTON_LEFT) { down = false; released = true; mx = c.button.x; my = c.button.y; }
        break;
    case SDL_EVENT_MOUSE_WHEEL: wheel += c.wheel.y; break;
    case SDL_EVENT_TEXT_INPUT: typed += c.text.text; break;
    case SDL_EVENT_KEY_DOWN:
        switch (c.key.key) {
        case SDLK_BACKSPACE: key_back = true; break;
        case SDLK_RETURN: case SDLK_KP_ENTER: key_enter = true; break;
        case SDLK_ESCAPE: key_esc = true; break;
        case SDLK_TAB: key_tab = true; break;
        case SDLK_UP: key_up = true; break;
        case SDLK_DOWN: key_down = true; break;
        case SDLK_V: if (c.key.mod & SDL_KMOD_CTRL) key_paste = true; break;
        default: break;
        }
        break;
    default: break;
    }
}

void Ui::begin_frame() {
    if (!down && !released) active.clear();
}

void Ui::end_frame() {
    pressed = released = double_click = false;
    wheel = 0;
    typed.clear();
    key_back = key_enter = key_esc = key_tab = key_up = key_down = key_paste = false;
}

void Ui::fill(float x, float y, float w, float h, Col c) {
    SDL_SetRenderDrawColor(r, c.r, c.g, c.b, c.a);
    SDL_FRect f{x, y, w, h};
    SDL_RenderFillRect(r, &f);
}
void Ui::frame(float x, float y, float w, float h, Col c) {
    SDL_SetRenderDrawColor(r, c.r, c.g, c.b, c.a);
    SDL_FRect f{x, y, w, h};
    SDL_RenderRect(r, &f);
}

// UTF-8 -> code points (Latin-1 range kept, others '?')
static int next_cp(const std::string &s, size_t &i) {
    unsigned char c = (unsigned char)s[i++];
    if (c < 0x80) return c;
    int n = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
    int cp = c & (0x3F >> n);
    for (int k = 0; k < n && i < s.size(); k++) cp = cp << 6 | ((unsigned char)s[i++] & 0x3F);
    return cp;
}
static int glyph_index(int cp) { return (cp >= FIRST && cp < FIRST + COUNT) ? cp - FIRST : '?' - FIRST; }

float Ui::line_h(Font f) { return lineh[f]; }
float Ui::text_w(Font f, const std::string &s) {
    float w = 0;
    for (size_t i = 0; i < s.size();) w += glyphs[f][glyph_index(next_cp(s, i))].xadvance;
    return w;
}
float Ui::text(Font f, float x, float y, const std::string &s_in, Col c, float max_w) {
    std::string s = s_in;
    if (max_w > 0 && text_w(f, s) > max_w) {
        float ell = text_w(f, "...");
        while (!s.empty() && text_w(f, s) + ell > max_w) {
            s.pop_back();
            while (!s.empty() && ((unsigned char)s.back() & 0xC0) == 0x80) s.pop_back();
            if (!s.empty() && (unsigned char)s.back() >= 0xC0) s.pop_back();
        }
        s += "...";
    }
    SDL_SetTextureColorMod(atlas, c.r, c.g, c.b);
    SDL_SetTextureAlphaMod(atlas, c.a);
    float px = x, py = y + ascent[f];
    for (size_t i = 0; i < s.size();) {
        stbtt_aligned_quad q;
        stbtt_GetPackedQuad(glyphs[f], ATLAS, ATLAS, glyph_index(next_cp(s, i)), &px, &py, &q, 0);
        SDL_FRect src{q.s0 * ATLAS, q.t0 * ATLAS, (q.s1 - q.s0) * ATLAS, (q.t1 - q.t0) * ATLAS};
        SDL_FRect dst{q.x0, q.y0, q.x1 - q.x0, q.y1 - q.y0};
        SDL_RenderTexture(r, atlas, &src, &dst);
    }
    return px - x;
}
void Ui::text_c(Font f, float cx, float y, const std::string &s, Col c) { text(f, cx - text_w(f, s) / 2, y, s, c); }

bool Ui::hover(float x, float y, float w, float h, bool modal_widget) const {
    if (modal && !modal_widget) return false;
    return mx >= x && mx < x + w && my >= y && my < y + h;
}

bool Ui::button(const char *id, float x, float y, float w, float h, const std::string &label, bool enabled, BtnStyle st, bool mw) {
    bool hov = enabled && hover(x, y, w, h, mw);
    if (hov && pressed) active = id;
    bool clicked = hov && released && active == id;
    Col bgc = pal::panel2, fg = pal::text;
    if (st == B_PRIMARY) bgc = hov ? pal::blue_hi : pal::blue;
    else if (st == B_PLAY) { bgc = hov ? pal::yellow_hi : pal::yellow; fg = pal::dark; }
    else if (st == B_DANGER) bgc = hov ? pal::red_hi : pal::red;
    else if (hov) bgc = pal::line;
    if (!enabled) { bgc = pal::panel2; fg = pal::faint; }
    if (hov && down && active == id) { bgc.r = (Uint8)(bgc.r * 0.85); bgc.g = (Uint8)(bgc.g * 0.85); bgc.b = (Uint8)(bgc.b * 0.85); }
    fill(x, y, w, h, bgc);
    if (st == B_NORMAL) frame(x, y, w, h, pal::line);
    Font f = st == B_PLAY ? F_TITLE : st == B_NORMAL ? F_BODY : F_BOLD;
    text(f, x + (w - text_w(f, label)) / 2, y + (h - line_h(f)) / 2, label, fg);
    return clicked;
}

bool Ui::field(const char *id, float x, float y, float w, std::string &value, const std::string &hint, bool mw, size_t max_len) {
    float h = 34;
    bool hov = hover(x, y, w, h, mw);
    if (hov && pressed) focus = id;
    bool focused = focus == id;
    fill(x, y, w, h, pal::bg);
    frame(x, y, w, h, focused ? pal::yellow : pal::line);
    bool enter = false;
    if (focused) {
        if (!typed.empty() && value.size() + typed.size() <= max_len) value += typed;
        if (key_paste) {
            if (char *c = SDL_GetClipboardText()) {
                std::string p = c;
                SDL_free(c);
                for (auto &ch : p) if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
                if (value.size() + p.size() <= max_len) value += p;
            }
        }
        if (key_back && !value.empty()) {
            while (!value.empty() && ((unsigned char)value.back() & 0xC0) == 0x80) value.pop_back();
            if (!value.empty()) value.pop_back();
        }
        enter = key_enter;
    }
    float tx = x + 9, ty = y + (h - line_h(F_BODY)) / 2;
    if (value.empty() && !focused) text(F_BODY, tx, ty, hint, pal::faint, w - 18);
    else {
        // show the end of a long value
        std::string shown = value;
        while (!shown.empty() && text_w(F_BODY, shown) > w - 24) {
            size_t i = 0;
            next_cp(shown, i);
            shown.erase(0, i);
        }
        float tw = text(F_BODY, tx, ty, shown, pal::text);
        if (focused && (SDL_GetTicks() / 500) % 2 == 0) fill(tx + tw + 1, y + 7, 2, h - 14, pal::yellow);
    }
    return enter;
}

void Ui::progress(float x, float y, float w, float h, double frac, Col c) {
    if (frac < 0) frac = 0;
    if (frac > 1) frac = 1;
    fill(x, y, w, h, pal::bg);
    fill(x, y, (float)(w * frac), h, c);
    frame(x, y, w, h, pal::line);
}

std::string ui_shorten_path(Ui &ui, Font f, const std::string &path, float max_w) {
    if (ui.text_w(f, path) <= max_w) return path;
    std::string s = path;
    while (s.size() > 4 && ui.text_w(f, "..." + s) > max_w) s.erase(0, 1);
    return "..." + s;
}
