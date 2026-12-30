// profiles.h -- the savegames: DATA/profiles/<folder>/ with profile.txt (name=, email=),
// files/pc_account.txt (the local player account) and files/pc_save/ (land.pb = the town,
// currency.pb = donuts). The game side is in src/main.cpp (setup_profile) and src/server.cpp.
#pragma once
#include <string>
#include <vector>

struct Profile {
    std::string folder, name, email;
    std::string town;          // the town's name (from the save), empty before the first play
    int level = 0;             // 0: no town yet
    long long last_played = 0; // seconds since 1970 (the save's time), 0: never
    std::string town_date;     // the content calendar's date ("2013-10-17"), empty: real date
};

std::vector<Profile> profiles_list(const std::string &data);       // newest first
// a new profile; returns its folder ("" + error on failure)
// skip_tutorial: the new town starts as after the tutorial (files/pc_skip_tutorial.txt; the game does it)
std::string profile_create(const std::string &data, const std::string &name, const std::string &email, std::string &error, bool skip_tutorial = false);
bool profile_rename(const std::string &data, const std::string &folder, const std::string &name, const std::string &email, std::string &error);
bool profile_delete(const std::string &data, const std::string &folder, std::string &error);
// a new profile holding a copy of another one's town (the copy gets its own player id)
std::string profile_copy(const std::string &data, const std::string &folder, const std::string &new_name, std::string &error);
// replaces the profile's town with a town file (LandMessage protobuf, raw or gzip); the old town
// is kept as land.before-import.pb
bool profile_import_town(const std::string &data, const std::string &folder, const std::string &town_file, std::string &error);
std::string profile_dir(const std::string &data, const std::string &folder);
// donuts for in-game money: the price of one donut (100 x the town's level), the town's money,
// level and donuts, and the exchange itself (backups: land/currency.before-exchange.pb)
long long exchange_price(int level);
bool profile_wallet(const std::string &data, const std::string &folder, long long &money, int &level, long long &donuts);
bool profile_exchange(const std::string &data, const std::string &folder, long long count, std::string &error);
