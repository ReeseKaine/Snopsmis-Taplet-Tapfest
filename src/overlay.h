// overlay.h -- the port's own drawing over the game's picture (see overlay.cpp)
#pragma once
#include <string>

struct Color { unsigned char r, g, b, a; };

// between begin and end: coordinates in picture pixels, origin top left
bool overlay_begin(int picture_w, int picture_h);   // false: cannot draw (no fonts, no GL)
void overlay_end();
void overlay_rect(float x, float y, float w, float h, Color c);
void overlay_text(float x, float y, const std::string &s, float px, Color c, bool bold = false);
float overlay_text_width(const std::string &s, float px, bool bold = false);
