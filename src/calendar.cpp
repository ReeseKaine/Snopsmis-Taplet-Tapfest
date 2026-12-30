// calendar.cpp -- see calendar.h
#include "calendar.h"
#include "host.h"
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>

// The game came out on 2012-03-01. Nothing dated earlier exists in its scripts.
static const char *CAL_START = "2012-03-01 08:00";

static std::atomic<int64_t> g_offset{0};
static std::atomic<bool> g_on{false};
static std::string g_file;
static std::mutex g_mu;
static int64_t g_last_jump = 0;   // real time of the last date change (or of the town's start)
// one real day between two updates (user, 2026-12-29): time to earn money and XP for what came out
static const int64_t REST_MS = 24LL * 3600000;

static int64_t real_now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

// days since 1970-01-01 for a civil date (proleptic Gregorian, UTC)
static int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}
int64_t calendar_parse(const std::string &s) {
    int y, mo, d, h = 0, mi = 0;
    int n = sscanf(s.c_str(), "%d-%d-%d %d:%d", &y, &mo, &d, &h, &mi);
    if (n < 3 || mo < 1 || mo > 12 || d < 1 || d > 31) return -1;
    return ((days_from_civil(y, (unsigned)mo, (unsigned)d) * 24 + h) * 60 + mi) * 60000LL;
}
std::string calendar_format(int64_t ms) {
    int64_t z = ms / 86400000, rem = ms % 86400000;
    if (rem < 0) { rem += 86400000; z--; }
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = (unsigned)(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = (int64_t)yoe + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    const unsigned d = doy - (153 * mp + 2) / 5 + 1;
    const unsigned m = mp + (mp < 10 ? 3 : -9);
    y += m <= 2;
    char b[40];
    snprintf(b, sizeof b, "%04lld-%02u-%02u %02d:%02d", (long long)y, m, d, (int)(rem / 3600000), (int)(rem / 60000 % 60));
    return b;
}

// file: town_ms=<the town's date when saved> real_ms=<the real time then>
static void save_locked(int64_t town_ms, int64_t real_ms) {
    std::string tmp = g_file + ".tmp";
    {
        std::ofstream f(tmp, std::ios::trunc);
        f << "# the town's own date (content calendar), see the README\n";
        f << "date=" << calendar_format(town_ms) << "\n";
        f << "town_ms=" << town_ms << "\nreal_ms=" << real_ms << "\n";
    }
    std::error_code ec;
    std::filesystem::rename(std::filesystem::u8path(tmp), std::filesystem::u8path(g_file), ec);
}

void calendar_init(const std::string &files_dir) {
    namespace fs = std::filesystem;
    std::lock_guard<std::mutex> l(g_mu);
    g_file = files_dir + "/pc_calendar.txt";
    std::error_code ec;
    if (!fs::exists(fs::u8path(g_file), ec)) {
        if (fs::exists(fs::u8path(files_dir + "/pc_save/land.pb"), ec)) {
            glog("[calendar] off: this town is older than the calendar (it keeps the real date)\n");
            return;
        }
        save_locked(calendar_parse(CAL_START), real_now_ms());
        glog("[calendar] new town: starts on %s\n", CAL_START);
    }
    std::ifstream f(fs::u8path(g_file));
    std::string line;
    int64_t town = -1, real = -1;
    bool off = false;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();   // edited on Windows
        if (line.rfind("town_ms=", 0) == 0) town = std::stoll(line.substr(8));
        if (line.rfind("real_ms=", 0) == 0) real = std::stoll(line.substr(8));
        if (line == "off" || line == "calendar=off") off = true;
    }
    if (off || town < 0 || real < 0) { glog("[calendar] off (%s)\n", off ? "switched off in pc_calendar.txt" : "unreadable file"); return; }
    g_offset = real - town;
    g_on = true;
    g_last_jump = real;
    glog("[calendar] on: the town's date is %s\n", calendar_format(real_now_ms() - g_offset).c_str());
}

bool calendar_on() { return g_on; }
int64_t calendar_offset_ms() { return g_offset; }
int64_t calendar_now_ms() { return real_now_ms() - g_offset; }
int64_t real_ms_from_town(int64_t town_ms) { return town_ms + g_offset; }

bool calendar_advance(int64_t town_ms, const std::string &why) {
    std::lock_guard<std::mutex> l(g_mu);
    if (!g_on) return false;
    int64_t real = real_now_ms(), now = real - g_offset;
    if (town_ms <= now) return false;
    g_offset = real - town_ms;
    g_last_jump = real;
    save_locked(town_ms, real);
    glog("[calendar] %s -> %s (%s)\n", calendar_format(now).c_str(), calendar_format(town_ms).c_str(), why.c_str());
    return true;
}

// ---- moving on when the story that is out is finished ----
// A town save with no story quest in progress starts the clock; if the next saves still show none
// two minutes later, the date jumps to the next release point -- but only one real day (REST_MS)
// after the last jump or the town's start, so the player has time to earn for the new content. Level first (user, 2026-12-23):
// while a story quest that is out needs a higher level than the player's, the date waits. Never during the tutorial, and at
// most once per two minutes (the game needs a moment to start what the new date brings).
static int64_t g_idle_since = 0;
void calendar_land_saved(const std::vector<uint32_t> &active, bool tutorial_done, int player_level) {
    // TSTO_CALENDAR_TEST (tests only): no tutorial check, 10 seconds instead of two minutes
    static const bool test = getenv("TSTO_CALENDAR_TEST") != nullptr;
    const int64_t wait = test ? 10000 : 120000;
    if (!g_on || !(tutorial_done || test) || !calendar_timeline_ready()) return;
    int story = 0;
    for (auto id : active) story += calendar_is_story(id);
    // test: always move on ("rest": and keep the real one-day rest)
    const bool test_rest = test && strcmp(getenv("TSTO_CALENDAR_TEST"), "rest") == 0;
    if (test && (strcmp(getenv("TSTO_CALENDAR_TEST"), "jump") == 0 || test_rest)) story = 0;
    int64_t now = real_now_ms();
    std::lock_guard<std::mutex> l(g_mu);
    static int last_need = 0;
    int need = player_level > 0 && !(test && (strcmp(getenv("TSTO_CALENDAR_TEST"), "jump") == 0 || test_rest)) ? calendar_level_needed(now - g_offset, player_level) : 0;
    if (need != last_need) {
        if (need) glog("[calendar] waiting for level %d (the town is at level %d): a story that is out needs it\n", need, player_level);
        else if (last_need) glog("[calendar] level %d reached\n", player_level);
        last_need = need;
    }
    if (need) { g_idle_since = 0; return; }
    if (story) {
        if (g_idle_since) glog("[calendar] %d story quest(s) in progress\n", story);
        g_idle_since = 0;
        return;
    }
    if (!g_idle_since) { g_idle_since = now; glog("[calendar] no story quest in progress (%zu quests running)\n", active.size()); return; }
    if (now - g_idle_since < wait) return;
    const int64_t rest = test && !test_rest ? wait : REST_MS;
    if (now - g_last_jump < rest) {
        static int64_t told = 0;
        if (!told || now - told > 3600000) {
            told = now;
            glog("[calendar] story finished; the next update comes in %.1f hours (one real day after the last)\n",
                 (g_last_jump + rest - now) / 3600000.0);
        }
        return;
    }
    int64_t next = calendar_next_point(now - g_offset);
    if (next < 0) return;
    g_mu.unlock();
    bool ok = calendar_advance(next, "the story that was out is finished");
    g_mu.lock();
    if (ok) g_idle_since = 0;
}
