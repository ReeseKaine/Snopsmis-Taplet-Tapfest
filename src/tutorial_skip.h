// tutorial_skip.h -- the launcher's "skip the tutorial" (see tutorial_skip.cpp)
#pragma once
#include <string>

// the town's files folder has pc_skip_tutorial.txt (made by the launcher for a new town)
bool tutorial_skip_wanted(const std::string &files_dir);
// land = the game's first full save of the new town. On success it becomes the town as after the
// tutorial (plus the debris bonus) and true is returned: the caller saves it, sets the donuts to
// tutorial_skip_donuts(), ignores the game's later saves and restarts the game. On false (the
// town is no longer new, or the recipe does not fit) the land is unchanged and the wish dropped.
bool tutorial_skip_apply(std::string &land, const std::string &files_dir);
int tutorial_skip_donuts();
// at start (before the game runs): after a skip, removes the game's own copy of the old town
void tutorial_skip_startup(const std::string &files_dir);
