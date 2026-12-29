// calendar.h -- the town's own date ("content calendar").
// A town made by this port starts on CAL_START and its clock runs at normal speed from there;
// it only jumps forward (calendar_advance), when the player has finished the story that is out.
// So the game sees updates and events in the order they were released. Towns made before the
// calendar existed keep the real date. Stored per town in files/pc_calendar.txt.
#pragma once
#include <cstdint>
#include <string>

// call once, before the game starts: files_dir = the profile's files folder
void calendar_init(const std::string &files_dir);
bool calendar_on();
int64_t calendar_offset_ms();             // real time - town time (0 when off)
int64_t calendar_now_ms();                // the town's time, ms since 1970
int64_t real_ms_from_town(int64_t town_ms);
// moves the town's date forward to town_ms (never back); false when off or not forward
bool calendar_advance(int64_t town_ms, const std::string &why);
// ---- calendar_data.cpp: the release timeline (built from the DLC folder) ----
bool calendar_timeline_ready();
bool calendar_is_story(uint32_t quest_id);
int64_t calendar_next_point(int64_t after_ms);   // -1: none
// patches the gamescripts package the game is about to read (called by the DLC cache)
void calendar_patch_scripts(const std::string &pkg, const std::string &host_dir,
                            bool (*unpack)(const std::string &pkg, const std::string &entry, const std::string &host));
// the server saw the town saved: quests in progress, and whether the tutorial is done
#include <vector>
void calendar_land_saved(const std::vector<uint32_t> &active_quests, bool tutorial_done, int player_level);
int calendar_level_needed(int64_t town_ms, int player_level);   // 0: no story quest out needs more

// "2012-03-01 08:00" (UTC) <-> ms; parse returns -1 on bad text
int64_t calendar_parse(const std::string &s);
std::string calendar_format(int64_t ms);
