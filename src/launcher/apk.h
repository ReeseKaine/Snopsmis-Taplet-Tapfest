// apk.h -- import the player's own Tapped Out APK into the data folder:
//   DATA/lib/*.so          the arm64-v8a libraries the loader runs
//   DATA/files/...         the APK's assets/ (what SimpsonsActivity.copyAssets does on Android)
//   DATA/base.apk          a copy of the APK (the game's appPath)
//   DATA/manifest_meta.txt the manifest's <meta-data> as key=value, with the two server
//                          addresses pointed at the port's built-in server
//   DATA/apk_info.txt      version=..., source=...
// Accepts a plain .apk or an .xapk/.apkm bundle (split APKs inside a zip).
#pragma once
#include <atomic>
#include <functional>
#include <string>

struct ApkInfo {
    bool installed = false;
    std::string version;     // e.g. 4.69.5
};
ApkInfo apk_installed(const std::string &data_dir);

// progress(fraction 0..1, what) is called from the importing thread; cancel stops it.
bool apk_import(const std::string &apk_path, const std::string &data_dir,
                const std::function<void(double, const std::string &)> &progress,
                std::atomic<bool> &cancel, std::string &error);

extern const char *APK_EXPECTED_VERSION;   // the version the port was made for
