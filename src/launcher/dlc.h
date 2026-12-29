// dlc.h -- download the game's DLC from EA's download server (plain HTTP) into a folder that
// keeps the server's layout (DIR/dlc/DLCIndex.zip, DIR/dlc/..., DIR/<section>/...); the
// port's built-in server reads it from there (tsto --dlc DIR).
// Only English + language-neutral packages of the tiers the PC port uses are fetched.
#pragma once
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

struct DlcFile { std::string rel; long long size_kb; };

struct DlcStatus {
    std::mutex m;
    std::string phase;           // what is happening, for the screen
    int files_total = 0, files_done = 0, failed = 0;
    long long bytes_total = 0, bytes_done = 0;   // bytes_total from the index (approximate)
    bool running = false, finished = false;
    std::string error;
};

// what is already on disk (by the saved file list), without network
struct DlcLocal { bool have_index = false; int files_total = 0, files_present = 0; long long bytes_total = 0; };
DlcLocal dlc_local_state(const std::string &dir);

// the whole download (index first, then the missing files). Runs in the caller's thread.
void dlc_download(const std::string &dir, DlcStatus &st, std::atomic<bool> &cancel);

// a single HTTP GET into a file (.part while loading). Returns the HTTP status, or -1.
int http_get_file(const std::string &url, const std::string &dest, std::atomic<bool> &cancel,
                  const std::function<void(long long)> &on_bytes, std::string &error);
