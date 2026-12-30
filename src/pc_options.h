// pc_options.h -- the PC options panel (see pc_options.cpp)
#pragma once
#include <string>

void pc_options_load(const std::string &data_dir);
float pc_ui_scale();                 // 1.0 .. 0.5: the interface size this run started with
bool pc_restart_wanted();            // the player chose "Restart now"
void pc_request_restart();           // quit and let the launcher start the game again (any thread)
int pc_take_restart_fullscreen();    // -1: none; else the display mode to restart in (used once)

void pc_menu_draw(int picture_w, int picture_h, float picture_px_per_window_px, bool in_town);
bool pc_menu_click(int x, int y);    // picture position; true: the menu took the click
bool pc_menu_open();
void pc_menu_toggle();
void pc_menu_close();
