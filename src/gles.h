// gles.h -- the window and OpenGL ES 2 context.
#pragma once
#include "cpu.h"
#include <vector>

struct SDL_Window;
extern int g_win_w, g_win_h;
// The game draws a w x h picture; the window shows it scaled (black bars if the shapes differ).
bool gl_window_open(int w, int h, bool fullscreen, bool hidden, int win_w = 0, int win_h = 0);   // win_w/h: the window's size (default: the picture's)
bool gl_is_fullscreen();
float gl_picture_scale();   // picture pixels per window pixel
bool gl_desktop_size(int &w, int &h);   // the main display in pixels
bool gl_set_picture_size(int w, int h);   // the game's picture size changes (off-screen target)
void gl_window_pixels(int &w, int &h);
void gl_toggle_fullscreen();             // window <-> borderless fullscreen
bool gl_window_to_game(float x, float y, int &gx, int &gy);   // mouse -> picture; false on a black bar
void gl_swap();
void gl_clear_black();
bool gl_draw_video(const u8 *rgba, int w, int h);   // a video frame over the picture (nullptr: black)
SDL_Window *gl_sdl_window();
bool gl_read_rgb(int w, int h, std::vector<u8> &out);   // RGBA, bottom row first
void gl_debug_mark(const char *what);   // TSTO_GL_DEBUG: log the centre pixel
