// ui.h -- a small immediate-mode UI on SDL_Renderer for the launcher: TrueType text (stb_truetype,
// DejaVu Sans shipped in fonts/), buttons, list rows, text fields, progress bars.
#pragma once
#include <SDL3/SDL.h>
#include <string>

enum Font { F_SMALL, F_BODY, F_BOLD, F_TITLE, F_COUNT };

struct Col { Uint8 r, g, b, a; };
namespace pal {
const Col bg{24, 29, 43, 255}, panel{33, 40, 58, 255}, panel2{42, 51, 73, 255}, line{58, 69, 96, 255};
const Col text{236, 239, 245, 255}, dim{150, 160, 182, 255}, faint{100, 110, 132, 255};
const Col yellow{255, 217, 15, 255}, yellow_hi{255, 230, 90, 255}, dark{30, 24, 10, 255};
const Col blue{64, 118, 214, 255}, blue_hi{88, 140, 232, 255}, sel{52, 70, 110, 255};
const Col red{196, 64, 64, 255}, red_hi{220, 88, 88, 255}, green{90, 190, 110, 255};
}

struct Ui {
    SDL_Window *win = nullptr;
    SDL_Renderer *r = nullptr;
    float mx = -1, my = -1;          // mouse, in logical coordinates
    bool down = false;               // left button held
    bool pressed = false;            // went down this frame
    bool released = false;           // went up this frame
    bool double_click = false;
    float wheel = 0;
    std::string typed;               // text typed this frame
    bool key_back = false, key_enter = false, key_esc = false, key_tab = false, key_up = false, key_down = false, key_paste = false;
    bool modal = false;              // while a dialog is open, only widgets with modal=true react
    std::string active;              // id of the widget pressed (until release)
    std::string focus;               // id of the text field being typed into

    bool init(SDL_Window *w, SDL_Renderer *rr, const std::string &font_dir, std::string &error);
    void begin_frame();              // call after the frame's events were fed to event()
    void event(const SDL_Event &e);
    void end_frame();                // clears this frame's clicks and keys

    void fill(float x, float y, float w, float h, Col c);
    void frame(float x, float y, float w, float h, Col c);
    float text_w(Font f, const std::string &s);
    float line_h(Font f);
    // draws s with its top-left at x,y (cut with "..." to max_w when max_w > 0); returns the width
    float text(Font f, float x, float y, const std::string &s, Col c, float max_w = 0);
    void text_c(Font f, float cx, float y, const std::string &s, Col c);   // centred

    bool hover(float x, float y, float w, float h, bool modal_widget = false) const;
    enum BtnStyle { B_NORMAL, B_PRIMARY, B_PLAY, B_DANGER };
    bool button(const char *id, float x, float y, float w, float h, const std::string &label, bool enabled = true,
                BtnStyle st = B_NORMAL, bool modal_widget = false);
    // a one-line text field; returns true when Enter was pressed in it
    bool field(const char *id, float x, float y, float w, std::string &value, const std::string &hint, bool modal_widget = false, size_t max_len = 60);
    void progress(float x, float y, float w, float h, double frac, Col c = pal::yellow);
};

std::string ui_shorten_path(Ui &ui, Font f, const std::string &path, float max_w);   // "...end/of/path"
