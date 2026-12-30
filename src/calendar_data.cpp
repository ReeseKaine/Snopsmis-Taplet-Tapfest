// calendar_data.cpp -- what the content calendar knows about the game's updates, worked out on the
// player's own computer from their DLC folder (nothing of EA's is shipped with the port):
//
//  * The DLC folder holds the game scripts ("gamescripts-r<rev>-*.zip") of 125 versions, from
//    4.13 (2015) to 4.69 (2024). The version in which a quest first appears is its update.
//  * Each version is dated by the event dates that first appear in it (the earliest "<x>_Start"
//    not before the previous version's date). There are no file dates in the packages.
//  * Release points: every date the scripts name (event starts, acts, store waves, ends) plus the
//    version dates. The calendar jumps from one to the next.
//  * Story quests: quests with an icon in the task list, not repeatable, not daily tasks.
//
// The result is cached in files/calendar_timeline.txt. The scripts the game reads (the newest
// gamescripts package, unpacked in files/dlc/) then get, for each quest of a later update than the
// first version, a requirement <Requirement type="time" start="<its update's date>" />, so the quest
// cannot start before the town's date reaches its update. Entry "0" of the package (BGrm map: per
// file its unpacked size) is fixed up to match.
#include "calendar.h"
#include "host.h"
#include "net.h"
#include "launcher/zipread.h"
#include "launcher/fsutil.h"

#include <zlib.h>
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <vector>

namespace fs = std::filesystem;

static const int TIMELINE_VERSION = 14;   // 4: wiki release dates before 4.13; 5/6: and per update for 4.14 - 4.29; 7: events hold back other updates; 8: retired event dates restored; 10: level rule, one update at a time
// the patch mark follows the timeline version: a new timeline redoes the patch

struct Timeline {
    bool ok = false;
    int64_t base_ms = 0;                        // the first version's content: no gate
    std::map<std::string, int64_t> gate;        // "Quest:name", "Building:name", ... -> its update's date
    std::set<uint32_t> story;                   // story quest ids
    std::vector<int64_t> points;                // sorted release points
    std::map<std::string, std::map<std::string, int64_t>> undate;   // date file (lower case) -> name -> its first date
    std::vector<std::pair<int64_t, int>> slevel;   // story quests' (release date, level they need)
    std::string fixes;                          // release_dates.txt's checksum when it was made
    uint32_t crc = 0;                           // of the cache file: the patch mark (a new timeline redoes the patch)
};
static Timeline g_tl;
static std::mutex g_tl_mu;

// ---- small XML helpers (the game's scripts are simple, machine-written XML) ----
static std::string attr(const std::string &tag, const char *name) {
    std::string key = std::string(" ") + name + "=\"";
    size_t p = tag.find(key);
    if (p == std::string::npos) { key[0] = '\t'; p = tag.find(key); }
    if (p == std::string::npos) return "";
    p += key.size();
    size_t e = tag.find('"', p);
    return e == std::string::npos ? "" : tag.substr(p, e - p);
}
// calls fn(tag text, offset) for every "<Name ..." start tag
template <class F> static void each_tag(const std::string &xml, const std::string &name, F fn) {
    std::string key = "<" + name;
    size_t p = 0;
    while ((p = xml.find(key, p)) != std::string::npos) {
        char c = p + key.size() < xml.size() ? xml[p + key.size()] : 0;
        size_t e = xml.find('>', p);
        if (e == std::string::npos) break;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') fn(xml.substr(p, e - p + 1), p);
        p = e;
    }
}
template <class F> static void each_quest_tag(const std::string &xml, F fn) { each_tag(xml, "Quest", fn); }
// shop items: their definitions carry the level rules (VisibilityRequirements: shown in the
// shop, Requirements: can be bought); the shop menus only list them
static const char *ITEM_TAGS[] = {"Building", "Character", "Consumable"};
static bool ends_with(const std::string &s, const char *t) {
    size_t n = strlen(t);
    return s.size() >= n && s.compare(s.size() - n, n, t) == 0;
}
static std::string lower(std::string s) { for (auto &c : s) c = (char)tolower((unsigned char)c); return s; }
static bool is_quest_file(const std::string &n) { return ends_with(n, ".xml") && lower(n).find("quest") != std::string::npos; }
static bool is_date_file(const std::string &n) {
    std::string l = lower(n);
    return ends_with(l, ".xml") && (ends_with(l, "_dates.xml") || l == "dates.xml" || ends_with(l, "/dates.xml") || l.find("gameconfig") != std::string::npos);
}
// name="X" value|date="2015-03-29 8:00" pairs
template <class F> static void each_named_date(const std::string &xml, F fn) {
    size_t p = 0;
    while ((p = xml.find("name=\"", p)) != std::string::npos) {
        size_t ne = xml.find('"', p + 6);
        if (ne == std::string::npos) break;
        size_t q = ne + 1;
        while (q < xml.size() && (xml[q] == ' ' || xml[q] == '\t')) q++;
        int skip = xml.compare(q, 7, "value=\"") == 0 ? 7 : xml.compare(q, 6, "date=\"") == 0 ? 6 : 0;
        if (skip) {
            size_t vs = q + skip, ve = xml.find('"', vs);
            if (ve != std::string::npos && ve - vs >= 10 && isdigit((unsigned char)xml[vs])) {
                int64_t ms = calendar_parse(xml.substr(vs, ve - vs));
                if (ms > 0) fn(xml.substr(p + 6, ne - p - 6), ms);
            }
        }
        p = ne;
    }
}

// the inner zip ("1") of a gamescripts package zip, opened from memory via a temp file
static bool read_inner(const std::string &outer_zip, const std::string &tmp, ZipReader &inner) {
    ZipReader o;
    if (!o.open(outer_zip)) return false;
    const ZipEntry *e = o.find("1");
    if (!e || !o.extract(*e, tmp)) return false;
    return inner.open(tmp);
}

// ---- the updates before 4.13 (2012 - early 2015) ----
// Their scripts are not in the DLC folder (the first version there, 4.13, already holds them all),
// but their content folders are: "3_0_0_Thanksgiving", "4_1_0r5_StPatricksDay", "4_10_ArtieZiff_...".
// The folder names give the order. The dates are the release dates listed on simpsonswiki.com
// ("The Simpsons: Tapped Out content updates and gameplays"); the level updates are matched by
// the level their files require (artieziff_*.xml: level 45 -> "Level 45", 2014-09-17). Updates
// without a date get one between their neighbours. A quest or shop item of the
// first version is given the date of the update whose name its file starts with
// (thanksgiving2014_quests.xml -> 4_11_Thanksgiving2014). Files that match nothing (the general
// ones: quests_general.xml, quests_social.xml, ...) stay "there from the start".
// data/release_dates.txt can correct or add dates: lines "<name> YYYY-MM-DD", e.g.
// "Thanksgiving2014 2014-11-20" (the name as in the folder, without numbers and code).
static const char *OLD_DATES[][2] = {
    {"", "2012-10-03"},                   // 3_0_0 (Treehouse of Horror XXIII, version 3.0.0)
    {"Thanksgiving", "2012-11-08"}, {"Christmas", "2012-12-05"}, {"Ralphd", "2013-01-30"},   // Valentine's 2013
    {"StPatricksDay", "2013-03-07"}, {"WhackingDay", "2013-04-10"}, {"SpringfieldMafia", "2013-04-19"},   // level 28
    {"AgnesSkinner", "2013-05-10"}, {"Season24Finale", "2013-05-16"}, {"Herman", "2013-05-31"},
    {"Waterfront", "2013-06-12"},         // Squidport
    {"4thJuly", "2013-06-28"}, {"Wolfcastle", "2013-07-15"}, {"RodandTodd", "2013-07-25"},
    {"Krustyland", "2013-07-31"}, {"Cops", "2013-08-15"}, {"Chalmers", "2013-08-29"},
    {"PattyAndSelma", "2013-09-12"}, {"THOH2013", "2013-10-01"}, {"Dolph", "2013-10-23"},
    {"Kirk", "2013-11-07"}, {"Thanksgiving2013", "2013-11-15"}, {"XMAS2013", "2013-12-10"},
    {"JudgeSnyder", "2014-01-16"}, {"FEB2014", "2014-02-05"}, {"MWGTM", "2014-03-05"},
    {"StPatricks2014", "2014-03-12"}, {"WarOfArt", "2014-03-19"}, {"Sanjay", "2014-03-28"},
    {"Easter2014", "2014-04-15"}, {"MissHoover", "2014-04-30"}, {"YBoC", "2014-05-15"},
    {"MrsHibbert", "2014-05-22"}, {"Stonecutters", "2014-06-03"}, {"RogerMyersJr", "2014-06-18"},
    {"July4th2014", "2014-07-02"}, {"YardSaleJuly2014", "2014-07-17"}, {"Krustyland2", "2014-07-23"},
    {"Medieval", "2014-08-19"}, {"PromoShadowKnight", "2014-08-19"},   // Clash of Clones
    {"ArtieZiff", "2014-09-17"}, {"SeasonPremiere2014", "2014-09-24"},
    {"THOH2014", "2014-10-07"}, {"Halloween2014", "2014-10-07"}, {"MrsMuntz", "2014-10-22"},
    {"MattGroening", "2014-11-05"}, {"FreddyQuimby", "2014-11-12"},
    {"Thanksgiving2014", "2014-11-20"}, {"Covercraft", "2014-11-20"},
    {"PromoBlackFriday", "2014-11-27"}, {"BlackFriday2014", "2014-11-27"},   // (not on the wiki list: estimate)
    {"XMAS2014", "2014-12-03"}, {"Janey", "2014-12-16"}, {"QueenHelvetica", "2015-01-15"},
    {"ElonMusk", "2015-01-21"}, {"DAmico", "2015-01-28"}, {"StonecuttersSale", "2015-02-05"},
    {"Valentines2015", "2015-02-12"}, {"Superheroes", "2015-02-18"}, {"HelenLovejoy", "2015-03-04"},
    {"TheHomer", "2015-03-11"}, {"StPatricks2015", "2015-03-16"},
    {"MysteryBoxUpgrade", "2015-04-01"}, {"Easter2015", "2015-04-01"}, {"MarvinMonroe", "2015-04-08"},
};
// ---- the updates from 4.14 on (2015 - 2017) ----
// Their quests and shop items are in the DLC folder's script versions, but one version often
// holds the content of several updates (versions 4.14 - 4.17 would all open on 2015-05-26). So a
// quest or item whose file names a dated update of about the same version (terwilligers_quests.xml
// -> 4_14_Terwilligers, 2015-04-14) gets that update's date; the others keep their version's date.
// Dates: simpsonswiki.com's list, level updates matched by the level their files require.
static const char *LATER_DATES[][2] = {
    {"Terwilligers", "2015-04-14"}, {"KidsAreAllFight", "2015-04-22"}, {"LunchladyDora", "2015-05-06"},   // level 52
    {"MoneyMountainTerwilligers", "2015-05-06"}, {"MathletesFeat", "2015-05-13"},
    {"MarthaQuimby", "2015-05-28"}, {"PrideWeek2015", "2015-06-03"}, {"EndOfSchool2015", "2015-06-12"},
    {"RuthPowers", "2015-06-17"}, {"June2015", "2015-06-23"}, {"SoccerCup2015", "2015-06-23"},   // Tap Ball
    {"DecDesmond", "2015-07-15"}, {"SpringfieldHeightsHomerball", "2015-07-22"}, {"GinaMalloy", "2015-11-10"},   // levels 55, 59
    {"4thofJuly2015", "2015-06-30"}, {"IceCreamManHomer", "2015-07-30"}, {"DareDevilBart", "2015-08-06"},
    {"Monorail", "2015-08-11"}, {"MuscleMarge", "2015-08-26"}, {"OldJewishMan", "2015-09-03"},
    {"FrankieSquealer", "2015-09-17"}, {"EveryMansDream", "2015-09-23"}, {"IRS", "2015-09-24"},
    {"IRSBuilding", "2015-09-24"}, {"JobManager", "2015-09-24"}, {"Oktoberfest", "2015-09-30"},
    {"THOH2015", "2015-10-06"}, {"HalloweenOfHorror", "2015-10-15"}, {"NewUserPowerUpsTHOH2015", "2015-10-22"},
    {"HalloweenPromo", "2015-10-28"}, {"Thanksgiving2015", "2015-11-19"}, {"BlackFriday2015", "2015-11-26"},
    {"SpringfieldHeights2", "2015-12-02"}, {"XMAS2015", "2015-12-08"}, {"MuchApuAboutSomething", "2016-01-13"},
    {"DSH", "2016-01-21"},                // Deep Space Homer
    {"Tailgate", "2016-02-04"}, {"Valentines2016", "2016-02-10"}, {"WorldsLargestRedwood", "2016-02-17"},
    {"Casino", "2016-02-23"}, {"Margeian", "2016-03-09"}, {"Easter2016", "2016-03-16"},
    {"CrookAndLadder", "2016-03-31"}, {"SpringCleaning2016", "2016-04-13"}, {"WildWest", "2016-04-19"},
    {"WhackingDayPromo", "2016-05-09"}, {"HomersChiliad", "2016-06-02"}, {"Superheroes2", "2016-06-14"},
    {"4thOfJuly2016", "2016-06-29"}, {"Railyard", "2016-07-26"}, {"SuperRailyard", "2016-07-26"},
    {"SpringfieldGames", "2016-08-03"}, {"SciFi", "2016-08-16"}, {"SeasonPremiere2016", "2016-09-21"},
    {"THOH2016", "2016-10-04"}, {"HavanaWildWeekend", "2016-11-09"}, {"TheMostDangerousGame", "2016-11-16"},
    {"XMAS2016", "2016-12-06"}, {"Xmas2016", "2016-12-06"}, {"HomerTheHeretic", "2017-01-03"},
    {"TheGreatPhatsby", "2017-01-11"}, {"LunarNewYear", "2017-01-25"}, {"AroundTheWorld", "2017-01-31"},   // Destination Springfield
    {"22For30", "2017-03-08"}, {"Rommelwood", "2017-03-15"}, {"SecretAgents", "2017-03-28"},
    {"PinPals", "2017-05-10"}, {"ForgottenAnniversary", "2017-05-24"}, {"TTT", "2017-05-30"},
    {"TimeTravellingToaster", "2017-05-30"}, {"Pride2017", "2017-07-05"}, {"SuperheroesReturn", "2017-07-19"},
    {"StuntCannon", "2017-07-26"}, {"Music", "2017-08-01"},   // Homerpalooza
    {"CountyFair", "2017-09-12"}, {"TheSerfsons", "2017-09-28"}, {"THOH2017", "2017-10-03"},
    {"AFT", "2017-11-14"}, {"AnimalFriendlyThanksgiving", "2017-11-14"}, {"XMASPromo2017", "2017-11-29"},
};
// "Level N" updates (simpsonswiki.com): story quests of the general files that need level N are
// counted from then on by the level rule (calendar_level_needed)
static const char *LEVEL_DATES[] = {
    "2012-09-21", "2012-10-03", "2012-11-05", "2012-12-05", "2013-01-11", "2013-02-14", "2013-03-21",   // 21 - 27
    "2013-04-19", "2013-05-10", "2013-05-31", "2013-07-15", "2013-07-25", "2013-08-15", "2013-08-29",   // 28 - 34
    "2013-09-12", "2013-10-23", "2013-11-07", "2014-01-16", "2014-03-28", "2014-04-30", "2014-05-22",   // 35 - 41
    "2014-06-18", "2014-07-23", "2014-09-05", "2014-09-17", "2014-10-22", "2014-11-12", "2014-12-16",   // 42 - 48
    "2015-01-28", "2015-03-04", "2015-04-08", "2015-05-06", "2015-05-28", "2015-06-17", "2015-07-15",   // 49 - 55
    "2015-08-06", "2015-09-03", "2015-09-17", "2015-11-10", "2016-05-18",                               // 56 - 60
};
static const int LEVEL_MAX = 60;   // the last "Level" update; higher needs (milestone quests up to 939) are not counted
// files of the first version whose name matches no update folder (found 2026-12-29: their
// stories came out in a 2012 town). {file name start, date}; simpsonswiki.com dates, except
// MoesNewSuit (needs Respectable Moe: "Whiskey Business" update). release_dates.txt can change them.
static const char *FILE_DATES[][2] = {
    {"thoh", "2012-10-03"},               // quests_thoh.xml: Treehouse of Horror XXIII
    {"valentines", "2013-01-30"},         // quests_valentines.xml: Valentine's Day 2013
    {"moesnewsuit", "2013-05-02"},        // Whiskey Business
    {"seasonfinale24", "2013-05-16"},     // Season 24 finale (YardSale)
    {"seasonpremiere2013", "2013-09-23"}, // Homerland
    {"marriedtotheblob", "2014-01-08"},
    {"superbowl", "2014-01-29"},
    {"doff", "2014-04-09"},               // Days of Future Future
    {"promoqueenhelvetica", "2015-01-15"},
};
// file names that differ from their update's folder name: {file name, folder name}
static const char *LATER_ALIASES[][2] = {
    {"July4th2015", "4thofJuly2015"}, {"MuscularMarge", "MuscleMarge"}, {"Halloween2015", "THOH2015"},
    {"DeclanDesmond", "DecDesmond"}, {"GinaVendetti", "GinaMalloy"},
};
struct OldUpdate { std::vector<int> key; std::string name, label; int64_t date = -1; };
static std::string lc(std::string s) { for (auto &c : s) c = (char)tolower((unsigned char)c); return s; }
// "4_1_0r5_StPatricksDay" -> key {4,1,0,5}, label "StPatricksDay"
static bool parse_old(const std::string &name, OldUpdate &u, bool later = false) {
    std::vector<std::string> tok;
    size_t b = 0;
    while (b <= name.size()) { size_t e = name.find('_', b); if (e == std::string::npos) e = name.size(); tok.push_back(name.substr(b, e - b)); b = e + 1; }
    size_t i = 0;
    for (; i < tok.size() && i < 3; i++) {
        const std::string &t = tok[i];
        if (t.empty() || !isdigit((unsigned char)t[0])) break;
        size_t r = t.find('r');
        if (r != std::string::npos && t.find_first_not_of("0123456789r") == std::string::npos) { u.key.push_back(atoi(t.c_str())); u.key.push_back(atoi(t.c_str() + r + 1)); i++; break; }
        if (t.find_first_not_of("0123456789") != std::string::npos) break;
        u.key.push_back(atoi(t.c_str()));
    }
    if (u.key.size() < 2) return false;
    if (later ? u.key[0] != 4 || u.key[1] < 14 || u.key[1] > 29 : u.key[0] < 3 || u.key[0] > 4 || (u.key[0] == 4 && u.key[1] > 13)) return false;
    while (u.key.size() < 4) u.key.push_back(0);
    u.name = name;
    u.label = i < tok.size() ? tok[i] : "";
    return true;
}
// data/release_dates.txt: the player's corrections ("<name> YYYY-MM-DD")
static void read_fixes(std::map<std::string, int64_t> &known) {
    std::ifstream f(fs::u8path(g_data_root + "/release_dates.txt"));   // the player's corrections
    std::string line;
    while (std::getline(f, line)) {
        std::istringstream s(line);
        std::string n, d;
        if (line.empty() || line[0] == '#' || !(s >> n >> d)) continue;
        int64_t ms = calendar_parse(d + " 08:00");
        if (ms > 0) known[lc(n)] = ms;
    }
}
static std::vector<OldUpdate> old_updates(const std::string &dlc_root) {
    std::vector<OldUpdate> v;
    std::error_code ec;
    for (auto &d : fs::directory_iterator(fs::u8path(dlc_root), ec)) {
        OldUpdate u;
        if (d.is_directory(ec) && parse_old(fs_s(d.path().filename()), u)) v.push_back(u);
    }
    std::map<std::string, int64_t> known;
    for (auto &d : OLD_DATES) known[lc(d[0])] = calendar_parse(std::string(d[1]) + " 08:00");
    read_fixes(known);
    for (auto &u : v) { auto k = known.find(lc(u.label)); if (k != known.end()) u.date = k->second; }
    // by version; within one version number (4.10 to 4.13 have several updates each) the dated
    // ones by date, the others after them
    std::sort(v.begin(), v.end(), [](const OldUpdate &a, const OldUpdate &b) {
        if (a.key != b.key) return a.key < b.key;
        int64_t da = a.date < 0 ? INT64_MAX : a.date, db = b.date < 0 ? INT64_MAX : b.date;
        return da != db ? da < db : a.name < b.name;
    });
    // the others: evenly between the dated neighbours (and never before the one before)
    int64_t start = calendar_parse("2012-03-01 08:00");
    for (size_t i = 0; i < v.size(); i++) {
        if (v[i].date >= 0) continue;
        size_t j = i;
        while (j < v.size() && v[j].date < 0) j++;
        int64_t a = i ? v[i - 1].date : start, z = j < v.size() ? v[j].date : a + 30LL * 86400000;
        for (size_t k = i; k < j; k++) v[k].date = a + (z - a) * (int64_t)(k - i + 1) / (int64_t)(j - i + 1);
        i = j;
    }
    return v;
}
// the updates 4.14 - 4.29 with a known date (the others are left out)
static std::vector<OldUpdate> later_updates(const std::string &dlc_root) {
    std::vector<OldUpdate> v;
    std::map<std::string, int64_t> known;
    for (auto &d : LATER_DATES) known[lc(d[0])] = calendar_parse(std::string(d[1]) + " 08:00");
    read_fixes(known);
    std::error_code ec;
    for (auto &d : fs::directory_iterator(fs::u8path(dlc_root), ec)) {
        OldUpdate u;
        if (!d.is_directory(ec) || !parse_old(fs_s(d.path().filename()), u, true)) continue;
        auto k = known.find(lc(u.label));
        if (k == known.end()) continue;
        u.date = k->second;
        v.push_back(u);
        for (auto &a : LATER_ALIASES)
            if (lc(a[1]) == lc(u.label)) { OldUpdate w = u; w.label = a[0]; v.push_back(w); }
    }
    return v;
}
// the file's name -> its update ("thanksgiving2014_buildings.xml" -> "thanksgiving2014")
static std::string file_stem(const std::string &file) {
    std::string f = lc(file);
    size_t sl = f.rfind('/');
    if (sl != std::string::npos) f = f.substr(sl + 1);
    if (ends_with(f, ".xml")) f.resize(f.size() - 4);
    if (f.compare(0, 7, "quests_") == 0) f = f.substr(7);
    size_t u = f.find('_');
    return u == std::string::npos ? f : f.substr(0, u);
}
static const OldUpdate *update_for_file(const std::vector<OldUpdate> &v, const std::string &file) {
    std::string st = file_stem(file);
    if (st.size() < 4) return nullptr;
    const OldUpdate *best = nullptr;
    for (auto &u : v) {
        std::string l = lc(u.label);
        if (l.empty()) continue;
        if (l == st) return &u;
        // "medievaltimes" ~ "Medieval", "agnes" ~ "AgnesSkinner"; not "valentines" ~ "Valentines2015"
        bool pre = st.compare(0, l.size(), l) == 0 && l.size() >= 5;
        bool post = l.compare(0, st.size(), st) == 0 && st.size() >= 5 && !isdigit((unsigned char)l[st.size()]);
        if ((pre || post) && (!best || l.size() > best->label.size())) best = &u;
    }
    return best;
}

// checksum of data/release_dates.txt ("none" when there is none)
static std::string fixes_stamp() {
    std::string d;
    if (!fs_read(g_data_root + "/release_dates.txt", d)) return "none";
    char b[16];
    snprintf(b, sizeof b, "%08x", (unsigned)crc32(0, (const Bytef *)d.data(), (uInt)d.size()));
    return b;
}

// ---- events hold back the other updates (user, 2026-12-23) ----
// While an event's acts are still coming, nothing else new should come out: the calendar jumps
// on when no story quest is in progress, and between two acts it would otherwise release
// whatever update falls in between. An event = an update whose date file (<stem>_dates.xml /
// <stem>_gameconfig.xml) holds act dates after its start (its items' earliest date); its acts are
// the named dates with Act/Chapter/Part/Week/Start in the name (not End/Kill/Takedown/...) from
// a day before its start to 75 days after it (the files keep stale dates of older years).
// Content of the other, non-event updates dated after an event's start and up to its last act
// moves to a minute after the last act: it comes when that act's story is finished. Other
// events keep their dates: held past their own end, their quests would be lost.
struct Ev { int64_t a, z; std::string stem; };
template <class G>
static std::vector<Ev> find_events(const std::vector<G> &gates, std::map<std::string, std::map<std::string, int64_t>> stem_dates) {
    std::map<std::string, int64_t> start;   // update (file stem) -> its items' earliest date
    for (auto &g : gates) { auto it = start.find(g.stem); if (it == start.end() || g.date < it->second) start[g.stem] = g.date; }
    // the updates before 2015 keep their dates in the shared dates.xml, named after the update
    // ("THOHTwentyFourteenSecondPart" -> thoh2014): each goes to the longest update name it starts with
    auto sh = stem_dates.find("dates");
    if (sh != stem_dates.end()) {
        auto shared = sh->second;
        for (auto &nd : shared) {
            std::string n = lower(nd.first);
            for (auto &w : std::vector<std::pair<std::string, std::string>>{{"twentytwelve", "2012"}, {"twentythirteen", "2013"},
                     {"twentyfourteen", "2014"}, {"twentyfifteen", "2015"}, {"twentysixteen", "2016"}})
                for (size_t q; (q = n.find(w.first)) != std::string::npos;) n.replace(q, w.first.size(), w.second);
            const std::string *best = nullptr;
            for (auto &st : start)
                if (st.first.size() >= 5 && n.compare(0, st.first.size(), st.first) == 0 && (!best || st.first.size() > best->size())) best = &st.first;
            if (best) stem_dates[*best][nd.first] = nd.second;
        }
    }
    std::vector<Ev> ev;
    const int64_t day = 86400000LL;
    for (auto &sd : stem_dates) {
        auto st = start.find(sd.first);
        if (st == start.end() || sd.first.size() < 4 || sd.first == "gameconfig") continue;
        int64_t a = st->second, z = a;
        for (auto &nd : sd.second) {
            std::string n = lower(nd.first);
            for (size_t w; (w = n.find("weekend")) != std::string::npos;) n.replace(w, 7, "week");   // "WeekendOneStart" is no end
            bool act = n.find("act") != std::string::npos || n.find("chapter") != std::string::npos ||
                       n.find("part") != std::string::npos || n.find("week") != std::string::npos || n.find("start") != std::string::npos;
            for (const char *x : {"end", "kill", "takedown", "reminder", "last", "expire", "stop", "close", "prize"})
                if (n.find(x) != std::string::npos) act = false;
            if (act && nd.second >= a - day && nd.second <= a + 75 * day) z = std::max(z, nd.second);
        }
        if (z > a + day) ev.push_back({a, z, sd.first});
    }
    return ev;
}
template <class G>
static int hold_back_for_events(std::vector<G> &gates, const std::vector<Ev> &ev, std::set<int64_t> &points) {
    std::set<std::string> ev_stems;
    for (auto &e : ev) ev_stems.insert(e.stem);
    int held = 0;
    for (auto &g : gates) {
        if (ev_stems.count(g.stem)) continue;
        int64_t d = g.date;
        for (int pass = 0; pass < 8; pass++) {   // a later event may hold it again
            bool moved = false;
            for (auto &e : ev) if (d > e.a && d <= e.z) { d = e.z + 60000; moved = true; }
            if (!moved) break;
        }
        if (d != g.date) { g.date = d; points.insert(d); held++; }
    }
    glog("[calendar] %zu events with acts\n", ev.size());
    if (getenv("TSTO_CALENDAR_EVENTS"))
        for (auto &e : ev) glog("[calendar] event %s %s .. %s\n", e.stem.c_str(), calendar_format(e.a).c_str(), calendar_format(e.z).c_str());
    return held;
}

// ---- one update at a time (user, 2026-12-23) ----
// Updates with story quests that come out on the same date (Level 52 and Money Mountain, both
// 2015-05-06) come one after the other: the second a minute after the first, so the calendar
// (which moves on when no story quest is in progress) brings it once the first one's story is
// done. Events first (all of one date together), then by name. The general quest files are no
// update of their own.
static bool generic_stem(const std::string &s) {
    for (const char *g : {"general", "social", "dynamic", "tutorial", "buildingunlocks", "daily", "weekly", "quests"})
        if (s == g) return true;
    return false;
}
template <class G>
static int one_update_at_a_time(std::vector<G> &gates, const std::set<std::string> &story_names, const std::vector<Ev> &ev,
                                std::set<int64_t> &points) {
    std::set<std::string> ev_stems;
    for (auto &e : ev) ev_stems.insert(e.stem);
    std::map<int64_t, std::set<std::string>> by_date;   // date -> the update stems with story quests
    for (auto &g : gates)
        if (g.key->compare(0, 6, "Quest:") == 0 && story_names.count(g.key->substr(6)) && !generic_stem(g.stem)) by_date[g.date].insert(g.stem);
    std::map<std::pair<int64_t, std::string>, int64_t> shift;
    for (auto &d : by_date) {
        if (d.second.size() < 2) continue;
        std::vector<std::string> v(d.second.begin(), d.second.end());
        std::stable_sort(v.begin(), v.end(), [&](const std::string &a, const std::string &b) { return ev_stems.count(a) > ev_stems.count(b); });
        // events of one date stay together (one live event often has two folders: THOH2014 and
        // Halloween2014); the other updates queue after them
        int64_t k = 0;
        for (size_t i = 0; i < v.size(); i++) {
            if (ev_stems.count(v[i])) { k = std::max<int64_t>(k, 1); continue; }
            if (k) { shift[{d.first, v[i]}] = k * 60000; points.insert(d.first + k * 60000); }
            k++;
        }
    }
    int n = 0;
    for (auto &g : gates) {
        auto it = shift.find({g.date, g.stem});
        if (it != shift.end()) { g.date += it->second; n++; }
    }
    return n;
}

// the highest <Requirement type="level"> directly in a <Requirements> block (those inside a
// conditional, e.g. "level 45 OR quest X", do not count)
static int direct_level(const std::string &rq) {
    int depth = 0, lv = 0;
    for (size_t i = 0; i < rq.size();) {
        size_t o = rq.find("<Requirement", i), c = rq.find("</Requirement>", i);
        while (o != std::string::npos && rq.compare(o, 13, "<Requirements") == 0) o = rq.find("<Requirement", o + 1);
        if (o == std::string::npos && c == std::string::npos) break;
        if (c != std::string::npos && (o == std::string::npos || c < o)) { if (depth) depth--; i = c + 14; continue; }
        size_t te = rq.find('>', o);
        if (te == std::string::npos) break;
        std::string t = rq.substr(o, te - o + 1);
        if (depth == 0 && attr(t, "type") == "level") lv = std::max(lv, atoi(attr(t, "level").c_str()));
        if (t.size() < 2 || t[t.size() - 2] != '/') depth++;
        i = te + 1;
    }
    return lv;
}

// ---- building the timeline from the DLC folder ----
static bool build_timeline(const std::string &dlc_root, const std::string &cache) {
    std::vector<std::pair<int, std::string>> versions;   // rev, zip path
    std::error_code ec;
    for (auto &d : fs::directory_iterator(fs::u8path(dlc_root), ec)) {
        if (!d.is_directory(ec)) continue;
        for (auto &f : fs::directory_iterator(d.path(), ec)) {
            std::string fn = fs_s(f.path().filename());
            if (fn.compare(0, 13, "gamescripts-r") != 0 || !ends_with(fn, ".zip")) continue;
            versions.push_back({atoi(fn.c_str() + 13), fs_s(f.path())});
        }
    }
    std::sort(versions.begin(), versions.end());
    if (versions.size() < 2) { glog("[calendar] the DLC folder has %zu script versions: no timeline\n", versions.size()); return false; }
    glog("[calendar] building the release timeline from %zu script versions (once)...\n", versions.size());

    std::map<std::string, int> first_rev;      // quest name -> rev
    std::map<int, int64_t> rev_date;
    std::set<std::string> seen_dates;
    std::set<int64_t> points;
    std::vector<OldUpdate> old = old_updates(dlc_root);
    std::map<std::string, std::string> base_file;   // element -> the file it first appears in
    std::map<std::string, std::map<std::string, int64_t>> stem_dates;   // date file's update -> its named dates
    std::map<std::pair<std::string, std::string>, std::pair<int64_t, int64_t>> named;   // (date file, name) -> first, newest date
    std::vector<OldUpdate> later = later_updates(dlc_root);
    std::map<int, int> rev_minor;                   // rev -> its folder's version (4_17_... -> 17)
    for (auto &v : versions) {
        std::string dir = fs_s(fs::u8path(v.second).parent_path().filename());
        if (dir.compare(0, 2, "4_") == 0) rev_minor[v.first] = atoi(dir.c_str() + 2);
    }
    int64_t prev = calendar_parse("2012-03-01 08:00");
    for (auto &u : old) { points.insert(u.date); prev = std::max(prev, u.date); }   // later versions come after these
    std::string tmp = cache + ".inner.tmp";
    for (size_t vi = 0; vi < versions.size(); vi++) {
        int rev = versions[vi].first;
        ZipReader z;
        if (!read_inner(versions[vi].second, tmp, z)) { glog("[calendar] could not read %s\n", versions[vi].second.c_str()); continue; }
        int64_t min_start = INT64_MAX;
        for (auto &e : z.entries()) {
            if (!ends_with(e.name, ".xml")) continue;
            bool qf = is_quest_file(e.name), df = is_date_file(e.name);
            std::string xml;
            if (!z.read(e, xml)) continue;
            if (qf) each_quest_tag(xml, [&](const std::string &tag, size_t) {
                std::string n = attr(tag, "name");
                if (!n.empty() && first_rev.emplace("Quest:" + n, rev).second ) base_file["Quest:" + n] = e.name;
            });
            else
                for (const char *t : ITEM_TAGS)
                    if (xml.find(std::string("<") + t + " ") != std::string::npos)
                        each_tag(xml, t, [&](const std::string &tag, size_t) {
                            std::string n = attr(tag, "name");
                            std::string k = std::string(t) + ":" + n;
                            if (!n.empty() && !attr(tag, "id").empty() && first_rev.emplace(k, rev).second) base_file[k] = e.name;
                        });
            if (df) each_named_date(xml, [&](const std::string &name, int64_t ms) {
                points.insert(ms);
                auto &v = named[{lower(fs_s(fs::u8path(e.name).filename())), name}];
                if (!v.first) v.first = ms;
                v.second = ms;
                if (!seen_dates.insert(name).second) return;
                if (vi > 0 && ends_with(name, "_Start") && ms >= prev && ms < min_start) min_start = ms;
            });
        }
        z.close();
        if (vi > 0 && min_start != INT64_MAX) prev = min_start;
        rev_date[rev] = prev;
        points.insert(prev);
    }
    fs::remove(fs::u8path(tmp), ec);
    // EA retired old events by moving their dates back one year (Terwilligers_ActOne_Start: 2015-01-01
    // when it came out, 2014-01-01 in later versions): 521 dates of 34 events from 2015 - 2017. A
    // calendar town runs the newest scripts, so those events would be over before they came. Such
    // dates get their first value back in the patched scripts ("undate").
    std::vector<std::pair<std::pair<std::string, std::string>, int64_t>> undates;
    for (auto &n : named) {
        int64_t back = n.second.first - n.second.second, day = 86400000LL;
        bool retired = back == 365 * day || back == 366 * day;
        if (retired) { undates.push_back({n.first, n.second.first}); points.insert(n.second.first); }
        stem_dates[file_stem(n.first.first)][n.first.second] = retired ? n.second.first : n.second.second;
    }

    // story quests, from the newest version
    std::set<uint32_t> story;
    struct StoryQ { std::string name; int level; std::vector<std::string> refs; };
    std::vector<StoryQ> story_q;
    std::set<std::string> story_names;
    {
        ZipReader z;
        if (read_inner(versions.back().second, tmp, z))
            for (auto &e : z.entries()) {
                if (!is_quest_file(e.name)) continue;
                std::string xml;
                if (!z.read(e, xml)) continue;
                each_quest_tag(xml, [&](const std::string &tag, size_t p) {
                    if (attr(tag, "icon").empty() || attr(tag, "repeatable") == "true" || attr(tag, "dailyTask") == "true") return;
                    uint32_t id = (uint32_t)strtoul(attr(tag, "id").c_str(), nullptr, 10);
                    if (!id) return;
                    story.insert(id);
                    size_t end = xml.find("</Quest>", p);
                    std::string body = xml.substr(p, end == std::string::npos ? std::string::npos : end - p);
                    StoryQ q{attr(tag, "name"), 0, {}};
                    // the level it needs: <Requirement type="level"> directly in <Requirements> (not in a conditional)
                    size_t r0 = body.find("<Requirements>"), r1 = body.find("</Requirements>");
                    if (r0 != std::string::npos && r1 != std::string::npos && r1 > r0) {
                        std::string rq = body.substr(r0, r1 - r0);
                        q.level = direct_level(rq);
                    }
                    // the names it refers to (buildings, characters, other quests ...)
                    for (size_t i = 0; (i = body.find("=\"", i)) != std::string::npos;) {
                        size_t ve = body.find('"', i + 2);
                        if (ve == std::string::npos) break;
                        if (ve - i - 2 >= 3) q.refs.push_back(body.substr(i + 2, ve - i - 2));
                        i = ve + 1;
                    }
                    story_names.insert(q.name);
                    story_q.push_back(std::move(q));
                });
            }
        z.close();
        fs::remove(fs::u8path(tmp), ec);
    }

    int base_rev = versions.front().first;
    std::ofstream f(fs::u8path(cache + ".tmp"), std::ios::trunc | std::ios::binary);   // text mode on Windows wrote CRLF, and the reader then took it for broken
    f << "tsto-calendar-timeline " << TIMELINE_VERSION << "\n";
    f << "# made from the DLC folder's game scripts; local data, do not share\n";
    f << "base " << calendar_parse("2012-03-01 08:00") << "\n";
    f << "fixes " << fixes_stamp() << "\n";   // gates after this date apply
    for (auto &r : rev_date) f << "rev " << r.first << " " << r.second << " " << calendar_format(r.second) << "\n";
    int gated = 0, old_gated = 0, later_dated = 0;
    std::map<std::string, int64_t> file_dates;
    for (auto &d : FILE_DATES) file_dates[d[0]] = calendar_parse(std::string(d[1]) + " 08:00");
    {   // the player's corrections win
        std::map<std::string, int64_t> fx;
        read_fixes(fx);
        for (auto &e : file_dates) { auto k = fx.find(e.first); if (k != fx.end()) e.second = k->second; }
    }
    struct Gate { int64_t date; const std::string *key; std::string stem; };
    std::vector<Gate> gates;
    for (auto &q : first_rev)
        if (q.second != base_rev) {
            int64_t d = rev_date[q.second];
            const OldUpdate *u = update_for_file(later, base_file[q.first]);
            if (u && std::abs(u->key[1] - rev_minor[q.second]) <= 1) { d = u->date; points.insert(d); later_dated++; }
            gates.push_back({d, &q.first, file_stem(base_file[q.first])}); gated++;
        }
        else if (const OldUpdate *u = update_for_file(old, base_file[q.first])) { gates.push_back({u->date, &q.first, file_stem(base_file[q.first])}); old_gated++; }
        else {   // exact file names only ("valentines" must not catch valentines2016_*.xml)
            auto fd = file_dates.find(file_stem(base_file[q.first]));
            if (fd != file_dates.end()) { gates.push_back({fd->second, &q.first, fd->first}); points.insert(fd->second); old_gated++; }
        }
    std::vector<int64_t> orig;
    for (auto &g : gates) orig.push_back(g.date);
    std::vector<Ev> ev = find_events(gates, stem_dates);
    int split = one_update_at_a_time(gates, story_names, ev, points);
    int held = hold_back_for_events(gates, ev, points);
    // never hold back what a story that is out needs: a story in progress waiting for a held
    // building would stop the calendar for good. Such things come with the story's quest.
    std::map<std::string, size_t> gi;
    for (size_t i = 0; i < gates.size(); i++) gi[*gates[i].key] = i;
    auto when = [&](const std::string &key) -> int64_t { auto it = gi.find(key); return it == gi.end() ? 0 : gates[it->second].date; };
    int kept = 0;
    for (int pass = 0; pass < 10; pass++) {
        bool changed = false;
        for (auto &q : story_q) {
            int64_t r = when("Quest:" + q.name);
            for (auto &v : q.refs)
                for (const char *t : {"Building:", "Character:", "Consumable:", "Quest:"}) {
                    auto it = gi.find(t + v);
                    if (it == gi.end()) continue;
                    size_t i = it->second;
                    if (gates[i].date > r && orig[i] <= r) { gates[i].date = r; changed = true; kept++; }
                }
        }
        if (!changed) break;
    }
    // the level rule: each story quest's need (up to LEVEL_MAX) from its release; story quests of
    // the general files (no gate) from the "Level N" update
    int64_t base_ms = calendar_parse("2012-03-01 08:00");
    std::vector<std::pair<int64_t, int>> slevel;
    for (auto &q : story_q) {
        if (q.level < 2 || q.level > LEVEL_MAX) continue;
        int64_t r = when("Quest:" + q.name);
        if (!r) r = q.level >= 21 ? calendar_parse(std::string(LEVEL_DATES[q.level - 21]) + " 08:00") : base_ms;
        slevel.push_back({r, q.level});
    }
    for (auto &g : gates) f << "gate " << g.date << " " << *g.key << "\n";
    for (auto &u : old) f << "old " << u.date << " " << calendar_format(u.date) << " " << u.name << "\n";
    for (auto id : story) f << "story " << id << "\n";
    for (auto &l : slevel) f << "slevel " << l.first << " " << l.second << "\n";
    for (auto &u : undates) f << "undate " << u.first.first << " " << u.first.second << " " << u.second << "\n";
    int64_t lo = calendar_parse("2012-03-01 08:00"), hi = calendar_parse("2025-01-25 00:00");
    for (auto p : points) if (p > lo && p < hi) f << "point " << p << "\n";
    f.close();
    fs::rename(fs::u8path(cache + ".tmp"), fs::u8path(cache), ec);
    glog("[calendar] timeline: %zu quests and shop items, %d from later updates (%d dated by their update's name), %d from %zu updates before 4.13, %zu story quests, %zu dates, %d held back until an event's last act, %d moved for one update at a time, %d kept with the story that needs them, %zu story levels, %zu retired event dates restored\n",
         first_rev.size(), gated, later_dated, old_gated, old.size(), story.size(), points.size(), held, split, kept, slevel.size(), undates.size());
    return !ec;
}

static bool load_timeline(const std::string &cache, Timeline &t) {
    std::string all;
    if (!fs_read(cache, all)) return false;
    t.crc = (uint32_t)crc32(0, (const Bytef *)all.data(), (uInt)all.size());
    std::istringstream f(all);
    std::string line;
    auto get = [&](std::string &l) { if (!std::getline(f, l)) return false; if (!l.empty() && l.back() == '\r') l.pop_back(); return true; };
    if (!get(line) || line != "tsto-calendar-timeline " + std::to_string(TIMELINE_VERSION)) return false;
    while (get(line)) {
        std::istringstream s(line);
        std::string k;
        s >> k;
        if (k == "base") s >> t.base_ms;
        else if (k == "fixes") s >> t.fixes;
        else if (k == "gate") { int64_t ms; std::string n; s >> ms >> n; t.gate[n] = ms; }
        else if (k == "story") { uint32_t id; s >> id; t.story.insert(id); }
        else if (k == "point") { int64_t ms; s >> ms; t.points.push_back(ms); }
        else if (k == "slevel") { int64_t ms; int lv; s >> ms >> lv; t.slevel.push_back({ms, lv}); }
        else if (k == "undate") { std::string file, n; int64_t ms; s >> file >> n >> ms; t.undate[file][n] = ms; }
    }
    std::sort(t.points.begin(), t.points.end());
    t.ok = !t.gate.empty() && !t.points.empty();
    return t.ok;
}

// the timeline, built when missing (call before the game reads its scripts)
bool calendar_timeline_ready() {
    std::lock_guard<std::mutex> l(g_tl_mu);
    if (g_tl.ok) return true;
    if (g_dlc_root.empty()) return false;
    std::string cache = g_data_root + "/files/calendar_timeline.txt";   // shared by all towns
    // the player's date corrections (data/release_dates.txt) changed (or went): work it out again
    bool stale = false;
    if (load_timeline(cache, g_tl) && g_tl.fixes != fixes_stamp()) {
        glog("[calendar] release_dates.txt changed: the timeline is made again\n");
        stale = true;
    }
    if (stale || !g_tl.ok) {
        g_tl = Timeline();
        if (!build_timeline(g_dlc_root, cache) || !load_timeline(cache, g_tl)) { glog("[calendar] no timeline: content is not held back\n"); return false; }
    }
    return true;
}

bool calendar_is_story(uint32_t quest_id) { return g_tl.ok && g_tl.story.count(quest_id); }
// the lowest level above the player's that a story quest out by this date needs (0: none)
int calendar_level_needed(int64_t town_ms, int player_level) {
    int need = 0;
    if (!g_tl.ok) return 0;
    for (auto &l : g_tl.slevel)
        if (l.first <= town_ms && l.second > player_level && (!need || l.second < need)) need = l.second;
    return need;
}
int64_t calendar_next_point(int64_t after_ms) {
    auto it = std::upper_bound(g_tl.points.begin(), g_tl.points.end(), after_ms);
    return it == g_tl.points.end() ? -1 : *it;
}

// ---- writing a zip (deflate) ----
struct ZipOut {
    std::string data, central;
    int count = 0;
    static void u16(std::string &s, uint32_t v) { s += (char)(v & 255); s += (char)(v >> 8 & 255); }
    static void u32(std::string &s, uint32_t v) { u16(s, v & 0xffff); u16(s, v >> 16); }
    bool add(const std::string &name, const std::string &body) {
        uLong crc = crc32(0, (const Bytef *)body.data(), (uInt)body.size());
        std::string comp(compressBound((uLong)body.size()) + 64, '\0');
        z_stream z{};
        if (deflateInit2(&z, 6, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK) return false;
        z.next_in = (Bytef *)body.data(); z.avail_in = (uInt)body.size();
        z.next_out = (Bytef *)&comp[0]; z.avail_out = (uInt)comp.size();
        int r = deflate(&z, Z_FINISH);
        comp.resize(z.total_out);
        deflateEnd(&z);
        if (r != Z_STREAM_END) return false;
        uint32_t off = (uint32_t)data.size();
        auto common = [&](std::string &s) {
            u16(s, 20); u16(s, 0); u16(s, 8); u16(s, 0); u16(s, 0x21);   // version, flags, deflate, time, date (1980-01-01)
            u32(s, (uint32_t)crc); u32(s, (uint32_t)comp.size()); u32(s, (uint32_t)body.size());
            u16(s, (uint32_t)name.size()); u16(s, 0);
        };
        u32(data, 0x04034b50); common(data); data += name; data += comp;
        u32(central, 0x02014b50); u16(central, 20); common(central);
        u16(central, 0); u16(central, 0); u16(central, 0); u32(central, 0); u32(central, off); central += name;
        count++;
        return true;
    }
    std::string finish() {
        std::string out = data + central;
        u32(out, 0x06054b50); u16(out, 0); u16(out, 0); u16(out, count); u16(out, count);
        u32(out, (uint32_t)central.size()); u32(out, (uint32_t)data.size()); u16(out, 0);
        return out;
    }
};

// Adds the update's date to an element's own requirement lists (direct children only: a nested
// element, a job say, can have Requirements of its own). lists: which ones (created when missing).
struct Ins { size_t at; size_t cut; std::string text; };
static void gate_element(const std::string &xml, size_t p, const std::string &tag, const std::string &elem,
                         const std::vector<std::string> &lists, const std::string &req, std::vector<Ins> &ins, int &skipped) {
    size_t open_end = p + tag.size();
    if (tag.size() >= 2 && tag[tag.size() - 2] == '/') {   // <Building ... />
        std::string body;
        for (auto &l : lists) body += "<" + l + ">" + req + "</" + l + ">";
        ins.push_back({open_end - 2, 2, ">" + body + "</" + elem + ">"});
        return;
    }
    std::map<std::string, std::pair<size_t, std::string>> found;   // direct child list -> (offset, its start tag)
    int depth = 0;
    size_t q = open_end;
    while ((q = xml.find('<', q)) != std::string::npos) {
        if (xml.compare(q, 4, "<!--") == 0) { size_t e = xml.find("-->", q); if (e == std::string::npos) return; q = e + 3; continue; }
        size_t e = xml.find('>', q);
        if (e == std::string::npos) return;
        if (xml[q + 1] == '/') { if (--depth < 0) break; q = e; continue; }
        if (xml[q + 1] == '?' || xml[q + 1] == '!') { q = e; continue; }
        bool self = xml[e - 1] == '/';
        if (depth == 0) {
            size_t ne = q + 1;
            while (ne < e && !isspace((unsigned char)xml[ne]) && xml[ne] != '/' && xml[ne] != '>') ne++;
            std::string n = xml.substr(q + 1, ne - q - 1);
            for (auto &l : lists) if (n == l && !found.count(l)) found[l] = {q, xml.substr(q, e - q + 1)};
        }
        if (!self) depth++;
        q = e;
    }
    if (q == std::string::npos) return;
    for (auto &l : lists) {
        auto f = found.find(l);
        if (f == found.end()) { ins.push_back({open_end, 0, "<" + l + ">" + req + "</" + l + ">"}); continue; }
        const std::string &st = f->second.second;
        if (attr(st, "reqType") == "any") { skipped++; continue; }   // "any one of": a date would not hold it back
        if (st[st.size() - 2] == '/') ins.push_back({f->second.first, st.size(), "<" + l + ">" + req + "</" + l + ">"});
        else ins.push_back({f->second.first + st.size(), 0, req});
    }
}

// adds the date requirement to every quest and shop item of a later update; returns how many
static int gate_file(std::string &xml, bool quest_file, const Timeline &t, int &skipped) {
    std::vector<Ins> ins;
    int n = 0;
    auto one = [&](const std::string &elem, const std::vector<std::string> &lists) {
        each_tag(xml, elem, [&](const std::string &tag, size_t p) {
            auto g = t.gate.find(elem + ":" + attr(tag, "name"));
            if (g == t.gate.end() || g->second <= t.base_ms) return;
            if (elem == "Quest" && attr(tag, "reqType") == "any") { skipped++; return; }
            if (elem != "Quest" && attr(tag, "id").empty()) return;
            std::string req = "<Requirement type=\"time\" start=\"" + calendar_format(g->second) + "\" triggerEvent=\"true\" />";
            gate_element(xml, p, tag, elem, lists, req, ins, skipped);
            n++;
        });
    };
    if (quest_file) one("Quest", {"Requirements"});
    else
        for (const char *it : ITEM_TAGS)
            if (xml.find(std::string("<") + it + " ") != std::string::npos) one(it, {"VisibilityRequirements", "Requirements"});
    std::sort(ins.begin(), ins.end(), [](const Ins &a, const Ins &b) { return a.at < b.at; });
    for (auto it = ins.rbegin(); it != ins.rend(); ++it) xml.replace(it->at, it->cut, it->text);
    return n;
}

// a date file: the retired event dates get their first value back
static int undate_file(std::string &xml, const std::map<std::string, int64_t> &dates) {
    std::vector<std::pair<size_t, std::pair<size_t, std::string>>> rp;   // at, (length, text)
    size_t p = 0;
    while ((p = xml.find("name=\"", p)) != std::string::npos) {
        size_t ne = xml.find('"', p + 6);
        if (ne == std::string::npos) break;
        size_t q = ne + 1;
        while (q < xml.size() && (xml[q] == ' ' || xml[q] == '\t')) q++;
        int skip = xml.compare(q, 7, "value=\"") == 0 ? 7 : xml.compare(q, 6, "date=\"") == 0 ? 6 : 0;
        auto d = dates.find(xml.substr(p + 6, ne - p - 6));
        if (skip && d != dates.end()) {
            size_t vs = q + skip, ve = xml.find('"', vs);
            if (ve != std::string::npos && ve - vs >= 10 && isdigit((unsigned char)xml[vs])) rp.push_back({vs, {ve - vs, calendar_format(d->second)}});
        }
        p = ne;
    }
    for (auto it = rp.rbegin(); it != rp.rend(); ++it) xml.replace(it->first, it->second.first, it->second.second);
    return (int)rp.size();
}

// BGrm map ("0"): ... <len>name\0 <len>ext\0 <len>name\0 <u32 BE unpacked size> ...
static bool fix_map_size(std::string &map, const std::string &name, uint32_t old_size, uint32_t new_size) {
    std::string key = name + std::string(1, '\0');
    size_t p = 0;
    while ((p = map.find(key, p)) != std::string::npos) {
        size_t s = p + key.size();
        if (p > 0 && (unsigned char)map[p - 1] == name.size() + 1 && s + 4 <= map.size()) {
            uint32_t v = (uint32_t)(unsigned char)map[s] << 24 | (uint32_t)(unsigned char)map[s + 1] << 16 |
                         (uint32_t)(unsigned char)map[s + 2] << 8 | (unsigned char)map[s + 3];
            if (v == old_size) {
                map[s] = (char)(new_size >> 24); map[s + 1] = (char)(new_size >> 16);
                map[s + 2] = (char)(new_size >> 8); map[s + 3] = (char)new_size;
                return true;
            }
        }
        p += key.size();
    }
    return false;
}

// called by the DLC cache for a gamescripts package the game is about to read: makes sure its
// unpacked "0" and "1" carry the gates (pkg = "<dir>/gamescripts-r...", host_dir = its folder)
void calendar_patch_scripts(const std::string &pkg, const std::string &host_dir,
                            bool (*unpack)(const std::string &, const std::string &, const std::string &)) {
    std::error_code ec;
    // the list of patched packages lives outside files/dlc/: the game takes every name in a
    // files/dlc/<dir>/ folder for a package
    std::string marks = g_data_root + "/files/calendar_patched.txt", list;
    fs_read(marks, list);
    if (!calendar_on() || !calendar_timeline_ready()) return;
    char stamp[16];
    snprintf(stamp, sizeof stamp, "%08x", g_tl.crc);
    std::string line = "calendar-v" + std::to_string(TIMELINE_VERSION) + "-" + stamp + " " + pkg + "\n";
    if (list.find(line) != std::string::npos) return;
    // always from EA's originals in the DLC folder (the unpacked ones may carry an older patch)
    std::string f0 = host_dir + "/0", f1 = host_dir + "/1";
    std::string s0 = g_data_root + "/files/calendar_src0.tmp", s1 = g_data_root + "/files/calendar_src1.tmp";
    fs::remove(fs::u8path(s0), ec);
    fs::remove(fs::u8path(s1), ec);
    if (!unpack(pkg, "0", s0) || !unpack(pkg, "1", s1)) return;
    struct Cleanup { std::string a, b; ~Cleanup() { std::error_code e; fs::remove(fs::u8path(a), e); fs::remove(fs::u8path(b), e); } } cleanup{s0, s1};
    std::string map;
    if (!fs_read(s0, map)) return;
    ZipReader z;
    if (!z.open(s1)) { glog("[calendar] cannot open %s: %s\n", s1.c_str(), z.error.c_str()); return; }
    ZipOut out;
    int gated = 0, skipped = 0, files = 0, undated = 0;
    for (auto &e : z.entries()) {
        std::string body;
        if (!z.read(e, body)) { glog("[calendar] cannot read %s from the scripts\n", e.name.c_str()); return; }
        if (ends_with(e.name, ".xml")) {
            uint32_t old = (uint32_t)body.size();
            int n = gate_file(body, is_quest_file(e.name), g_tl, skipped);
            auto ud = g_tl.undate.find(lower(fs_s(fs::u8path(e.name).filename())));
            int u = ud != g_tl.undate.end() && is_date_file(e.name) ? undate_file(body, ud->second) : 0;
            undated += u;
            if (n || u) {
                if (!fix_map_size(map, e.name, old, (uint32_t)body.size())) { glog("[calendar] %s is not in the scripts' map: not patched\n", e.name.c_str()); return; }
                gated += n; files++;
            }
        }
        if (!out.add(e.name, body)) { glog("[calendar] zip write failed\n"); return; }
    }
    z.close();
    // EA's originals stay in the DLC folder's zip: to undo, delete the package folder and its line
    // in calendar_patched.txt (the game's cache then unpacks the originals again)
    if (!fs_write(f1 + ".tmp", out.finish()) || !fs_write(f0 + ".tmp", map)) { glog("[calendar] could not write the patched scripts\n"); return; }
    fs::rename(fs::u8path(f1 + ".tmp"), fs::u8path(f1), ec);
    fs::rename(fs::u8path(f0 + ".tmp"), fs::u8path(f0), ec);
    fs_write(marks, list + line);
    glog("[calendar] scripts patched: %d quests and shop items in %d files wait for their update's date (%d left as they are), %d retired event dates restored\n", gated, files, skipped, undated);
}
