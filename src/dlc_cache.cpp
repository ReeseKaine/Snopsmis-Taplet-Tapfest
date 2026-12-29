// dlc_cache.cpp -- the game's DLC cache, filled from the player's DLC folder when needed.
//
// The game keeps each content package unpacked in files/dlc/<dir>/<package>/ (the zip's entries
// "0", "1", ... as files) and looks for "<package>/0" to see whether it has it. Missing packages
// are "downloaded in the background" ("Downloading x/3029 MB" on the title screen), but the
// background downloader is Android's, so they never arrive. Instead, the first time the game
// opens a file of a package it does not have, that one file is unpacked from
// <DLC folder>/<dir>/<package>.zip. Nothing is downloaded; only what the game reads is unpacked.
#include "host.h"
#include "net.h"
#include "calendar.h"
#include "launcher/zipread.h"
#include "launcher/fsutil.h"

#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <vector>

namespace fs = std::filesystem;

namespace {
std::mutex mu;
std::set<std::string> no_zip;              // packages not in the DLC folder (asked once)
std::map<std::string, std::unique_ptr<ZipReader>> open_zips;   // a few recent ones stay open
int unpacked = 0;
}

// One entry of a package into the cache, as the game would have it after downloading.
// Called with mu held.
static bool unpack_entry(const std::string &pkg, const std::string &entry, const std::string &host) {
    std::error_code ec;
    if (fs::exists(fs::u8path(host), ec)) return true;
    if (no_zip.count(pkg)) return false;
    auto it = open_zips.find(pkg);
    if (it == open_zips.end()) {
        std::string zip = g_dlc_root + "/" + pkg + ".zip";
        auto z = std::make_unique<ZipReader>();
        if (!fs::exists(fs::u8path(zip), ec) || !z->open(zip)) { no_zip.insert(pkg); return false; }
        if (open_zips.size() >= 8) open_zips.clear();
        it = open_zips.emplace(pkg, std::move(z)).first;
    }
    const ZipEntry *e = it->second->find(entry);
    if (!e) return false;
    fs::create_directories(fs::u8path(host).parent_path(), ec);
    if (!it->second->extract(*e, host)) {
        glog("[dlc] could not unpack %s/%s: %s\n", pkg.c_str(), entry.c_str(), it->second->error.c_str());
        return false;
    }
    if (++unpacked <= 3 || unpacked % 500 == 0) glog("[dlc] unpacked from the DLC folder: %s/%s (%d so far)\n", pkg.c_str(), entry.c_str(), unpacked);
    return true;
}

// Movies: packages marked unzip="true" in the DLC index (only the movie-* ones) hold a second
// zip as entry "1"; after downloading, the game unpacks that into files/dlc/ (intro.mp4, ...).
// Asked for files/dlc/<name>.mp4, we look among the movie packages whose "0" the game has (so
// the size it uses) for one that holds <name>.mp4; packages named "movie-...-<stem>-..." first.
static bool fill_movie(const std::string &name, const std::string &host) {
    std::error_code ec;
    std::string stem = name.substr(0, name.rfind('.'));
    std::vector<std::string> first, rest;
    for (auto &d : fs::directory_iterator(fs::u8path(g_dlc_root), ec)) {
        if (!d.is_directory(ec)) continue;
        for (auto &f : fs::directory_iterator(d.path(), ec)) {
            std::string fn = fs_s(f.path().filename());
            if (fn.compare(0, 6, "movie-") != 0 || fn.size() < 5 || fn.compare(fn.size() - 4, 4, ".zip") != 0) continue;
            std::string pkg = fs_s(d.path().filename()) + "/" + fn.substr(0, fn.size() - 4);
            if (!fs::exists(fs::u8path(files_path("dlc/" + pkg + "/0")), ec)) continue;   // not the game's size/language
            (fn.find("-" + stem + "-") != std::string::npos ? first : rest).push_back(pkg);
        }
    }
    first.insert(first.end(), rest.begin(), rest.end());
    for (auto &pkg : first) {
        std::string inner = files_path("dlc/" + pkg + "/1");
        if (!unpack_entry(pkg, "1", inner)) continue;
        ZipReader z;
        if (!z.open(inner)) continue;
        const ZipEntry *e = z.find(name);
        if (!e) continue;
        if (!z.extract(*e, host)) { glog("[dlc] could not unpack %s from %s: %s\n", name.c_str(), pkg.c_str(), z.error.c_str()); return false; }
        glog("[dlc] movie %s unpacked from %s\n", name.c_str(), pkg.c_str());
        return true;
    }
    glog("[dlc] movie %s: no movie package in the DLC folder has it\n", name.c_str());
    return false;
}

// rel: path below files/ ("dlc/<dir>/<package>/<entry>"); host: where the game wants it
void dlc_cache_fill(const std::string &rel, const std::string &host) {
    if (g_dlc_root.empty() || rel.compare(0, 4, "dlc/") != 0) return;
    if (rel.find('/', 4) == std::string::npos && rel.size() > 8 && rel.compare(rel.size() - 4, 4, ".mp4") == 0) {
        std::error_code ec;
        if (fs::exists(fs::u8path(host), ec)) return;
        std::lock_guard<std::mutex> lk(mu);
        static std::set<std::string> tried;
        if (!fs::exists(fs::u8path(host), ec) && tried.insert(rel).second) fill_movie(rel.substr(4), host);
        return;
    }
    size_t slash = rel.rfind('/');
    if (slash == std::string::npos || slash <= 4 || slash + 1 >= rel.size()) return;
    std::string pkg = rel.substr(4, slash - 4), entry = rel.substr(slash + 1);
    if (pkg.find('/') == std::string::npos || pkg.find("..") != std::string::npos || entry.find('.') != std::string::npos) return;

    std::error_code ec;
    if (pkg.find("/gamescripts-") != std::string::npos) {   // the content calendar's gates (calendar_data.cpp)
        static std::set<std::string> checked;
        std::lock_guard<std::mutex> lk(mu);
        if (checked.insert(pkg).second) calendar_patch_scripts(pkg, files_path("dlc/" + pkg), unpack_entry);
    }
    if (fs::exists(fs::u8path(host), ec)) return;
    std::lock_guard<std::mutex> lk(mu);
    unpack_entry(pkg, entry, host);
}
