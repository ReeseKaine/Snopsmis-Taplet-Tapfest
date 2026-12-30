// tutorial_skip.cpp -- "skip the tutorial" (user's request, 2026-12-29).
// A new town of this port always starts the same: the same buildings with the same ids. The
// recipe (tutorial_recipe.inc, made by tools/make_tutorial_recipe.py from a recorded tutorial)
// holds what the tutorial changes: the sections it rewrites (quests, characters, jobs, level,
// money, open land, ...), the debris it clears, the buildings it adds. Plus a bonus: the debris
// still on the open land is cleared too, with its "Clean Up Springfield" rewards.
// The town's date is set to the moment the recorded tutorial ended, so the recipe's times fit.
#include "tutorial_skip.h"
#include "calendar.h"
#include "host.h"
#include "proto.h"
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <system_error>

#if __has_include("tutorial_recipe.inc")
#include "tutorial_recipe.inc"
#define HAVE_RECIPE 1
#else
#define HAVE_RECIPE 0
#endif

static std::string flag_path(const std::string &files_dir) { return files_dir + "/pc_skip_tutorial.txt"; }

bool tutorial_skip_wanted(const std::string &files_dir) {
    std::error_code ec;
    return HAVE_RECIPE && std::filesystem::exists(std::filesystem::u8path(flag_path(files_dir)), ec);
}

static void drop_wish(const std::string &files_dir) {
    std::error_code ec;
    std::filesystem::remove(std::filesystem::u8path(flag_path(files_dir)), ec);
}

static void emit(PbWriter &w, const PbField &f) {
    switch (f.wire) {
    case 0: w.u(f.field, f.v); break;
    case 1: w.fixed64(f.field, f.v); break;
    case 2: w.s(f.field, f.data); break;
    case 5: w.fixed32(f.field, (uint32_t)f.v); break;
    }
}

// moves the object ids at the recipe's id paths ("10.1.1": field 10, its header, the id): the new
// town's own objects by k, objects the tutorial made (recorded id >= TUT_START_NEXTID) by k2
static int64_t g_k2 = 0;
static std::string shift_ids(const std::string &msg, const std::string &path, int64_t k,
                             const std::set<std::string> &id_paths, const std::set<std::string> &msg_paths) {
    PbWriter w;
    for (auto &f : pb_parse(msg)) {
        std::string p = path.empty() ? std::to_string(f.field) : path + "." + std::to_string(f.field);
        if (f.wire == 0 && id_paths.count(p) && f.v) { PbField g = f; g.v = (uint64_t)((int64_t)f.v + (f.v >= TUT_START_NEXTID ? g_k2 : k)); emit(w, g); continue; }
        if (f.wire == 2 && msg_paths.count(p)) {
            bool ok = true;
            pb_parse(f.data, &ok);
            if (ok) { w.s(f.field, shift_ids(f.data, p, k, id_paths, msg_paths)); continue; }
        }
        emit(w, f);
    }
    return w.out;
}

static uint32_t header_id(const std::string &entity) {
    for (auto &g : pb_parse(entity))
        if (g.field == 1 && g.wire == 2)
            for (auto &h : pb_parse(g.data))
                if (h.field == 1 && h.wire == 0) return (uint32_t)h.v;
    return 0;
}

bool tutorial_skip_apply(std::string &land, const std::string &files_dir) {
#if !HAVE_RECIPE
    (void)land; drop_wish(files_dir);
    return false;
#else
    bool ok = true;
    auto fields = pb_parse(land, &ok);
    if (!ok) return false;
    // still the untouched new town? every debris piece of the recipe there, nothing new made
    std::map<uint32_t, uint32_t> ids;   // building id -> its type
    bool tutorial_done = false;
    uint32_t next_id = 0;
    for (auto &f : fields) {
        if (f.field == 7 && f.wire == 2) {
            uint32_t type = 0;
            for (auto &g : pb_parse(f.data)) if (g.field == 2 && g.wire == 0) type = (uint32_t)g.v;
            ids[header_id(f.data)] = type;
        }
        if (f.field == 3 && f.wire == 2)
            for (auto &g : pb_parse(f.data)) if (g.field == 23 && g.wire == 0) tutorial_done = g.v != 0;
        if (f.field == 4 && f.wire == 2)
            for (auto &g : pb_parse(f.data)) if (g.field == 3 && g.wire == 0) next_id = (uint32_t)g.v;
    }
    if (ids.empty()) return false;   // not a full town save yet: wait for the next one
    // a new town's objects all have the recorded ids + k (k: where the game's id counter started)
    // (the counter may have moved on a little more: objects the tutorial makes go above it)
    const int64_t k = ids.empty() ? 0 : (int64_t)ids.begin()->first - (int64_t)TUT_FIRST_BUILDING;
    g_k2 = (int64_t)next_id - (int64_t)TUT_START_NEXTID;
    bool fits = !tutorial_done && ids.size() == TUT_START_BUILDINGS && k >= 0 && g_k2 >= k;
    for (size_t i = 0; fits && i < std::size(TUT_REMOVE); i++) {
        auto it = ids.find((uint32_t)(TUT_REMOVE[i] + k));
        fits = it != ids.end() && it->second == TUT_REMOVE_TYPE[i];
    }
    for (auto &b : ids) fits = fits && b.first < next_id;
    if (!fits) {
        glog("[tutorial] skip not possible: the town is not the new town the recipe expects (%zu buildings, next id %u, tutorial %s); it plays the tutorial\n",
             ids.size(), next_id, tutorial_done ? "done" : "not done");
        drop_wish(files_dir);
        return false;
    }
    std::set<int> replace(std::begin(TUT_REPLACE), std::end(TUT_REPLACE));
    std::set<uint32_t> remove;
    for (uint32_t r : TUT_REMOVE) remove.insert((uint32_t)(r + k));
    std::set<std::string> id_paths(std::begin(TUT_ID_PATHS), std::end(TUT_ID_PATHS)), msg_paths(std::begin(TUT_MSG_PATHS), std::end(TUT_MSG_PATHS));
    auto shifted = [&](const unsigned char *d, size_t n) {
        std::string in((const char *)d, n);
        return k || g_k2 ? shift_ids(in, "", k, id_paths, msg_paths) : in;
    };
    PbWriter w;
    for (auto &f : fields) {
        if (replace.count(f.field)) continue;
        if (f.field == 7 && f.wire == 2 && remove.count(header_id(f.data))) continue;
        emit(w, f);
    }
    w.out += shifted(TUT_SECTIONS, sizeof TUT_SECTIONS);
    w.out += shifted(TUT_ADDED, sizeof TUT_ADDED);
    land = w.out;
    calendar_advance(TUT_TOWN_MS, "the tutorial was skipped");
    drop_wish(files_dir);
    std::error_code ec;
    {   // the next start clears the game's own copy of the town (tutorial_skip_startup)
        std::ofstream m(std::filesystem::u8path(files_dir + "/pc_skip_applied.txt"));
        m << "the tutorial was skipped: the next start removes the game's own copy of the old town\n";
    }
    std::filesystem::remove_all(std::filesystem::u8path(files_dir + "/pc_save/tutorial"), ec);   // nothing to record
    glog("[tutorial] object ids moved by %lld (new ones by %lld)\n", (long long)k, (long long)g_k2);
    glog("[tutorial] skipped: the town is as after the tutorial, plus %d debris cleaned (+%d cash, +%d XP, +%d donuts)\n",
         TUT_BONUS_DEBRIS, TUT_BONUS_MONEY, TUT_BONUS_XP, TUT_BONUS_DONUTS);
    return true;
#endif
}

// The game keeps its own copy of the town (files/save/<town id>, ...B, ...Extra, ...ExtraB) and
// loads that before asking the server; after a skip that copy is still the tutorial town (the
// game writes it when it quits). So the start after a skip removes it, and the game takes the
// skipped town from pc_save/land.pb.
void tutorial_skip_startup(const std::string &files_dir) {
    namespace fs = std::filesystem;
    std::error_code ec;
    std::string marker = files_dir + "/pc_skip_applied.txt";
    if (!fs::exists(fs::u8path(marker), ec)) return;
    std::string land, id;
    {
        std::ifstream f(fs::u8path(files_dir + "/pc_save/land.pb"), std::ios::binary);
        land.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }
    for (auto &f : pb_parse(land)) if (f.field == 1 && f.wire == 2) id = f.data;
    int n = 0;
    if (!id.empty() && id.find_first_not_of("0123456789") == std::string::npos)
        for (const char *suffix : {"", "B", "Extra", "ExtraB"})
            n += fs::remove(fs::u8path(files_dir + "/save/" + id + suffix), ec) ? 1 : 0;
    fs::remove(fs::u8path(marker), ec);
    glog("[tutorial] skipped town: the game's own copy of the old town removed (%d files)\n", n);
}

int tutorial_skip_donuts() {
#if HAVE_RECIPE
    return TUT_DONUTS;
#else
    return 0;
#endif
}
