// profiles.cpp -- see profiles.h
#include "profiles.h"
#include "fsutil.h"
#include "proto.h"

#include <algorithm>
#include <ctime>
#include <map>
#include <random>
#include <zlib.h>

std::string profile_dir(const std::string &data, const std::string &folder) { return fs_join(fs_join(data, "profiles"), folder); }

static std::map<std::string, std::string> read_kv(const std::string &path) {
    std::map<std::string, std::string> kv;
    std::string s;
    if (!fs_read(path, s)) return kv;
    size_t p = 0;
    while (p < s.size()) {
        size_t e = s.find('\n', p);
        if (e == std::string::npos) e = s.size();
        std::string line = s.substr(p, e - p);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t eq = line.find('=');
        if (eq != std::string::npos) kv[line.substr(0, eq)] = line.substr(eq + 1);
        p = e + 1;
    }
    return kv;
}
static std::string one_line(std::string s) {   // names are stored one per line
    for (auto &c : s) if (c == '\n' || c == '\r') c = ' ';
    while (!s.empty() && s.back() == ' ') s.pop_back();
    while (!s.empty() && s[0] == ' ') s.erase(0, 1);
    return s;
}

static std::string gunzip(const std::string &in) {
    if (in.size() < 18 || (unsigned char)in[0] != 0x1f || (unsigned char)in[1] != 0x8b) return in;
    z_stream z{};
    if (inflateInit2(&z, 16 + MAX_WBITS) != Z_OK) return in;
    std::string out;
    char buf[65536];
    z.next_in = (Bytef *)in.data();
    z.avail_in = (uInt)in.size();
    int r;
    do {
        z.next_out = (Bytef *)buf;
        z.avail_out = sizeof buf;
        r = inflate(&z, Z_NO_FLUSH);
        out.append(buf, sizeof buf - z.avail_out);
    } while (r == Z_OK);
    inflateEnd(&z);
    return r == Z_STREAM_END ? out : in;
}

// LandMessage: id = 1 (the owner's player id), friendData = 2 {level 4, name 5},
// userData = 3 {level 3}
static void town_info(const std::string &land, std::string &town, int &level) {
    for (auto &f : pb_parse(land)) {
        if (f.field == 2 && f.wire == 2)
            for (auto &g : pb_parse(f.data)) {
                if (g.field == 5 && g.wire == 2) town = g.data;
                if (g.field == 4 && g.wire == 0 && !level) level = (int)g.v;
            }
        if (f.field == 3 && f.wire == 2)
            for (auto &g : pb_parse(f.data))
                if (g.field == 3 && g.wire == 0) level = (int)g.v;
    }
}

std::vector<Profile> profiles_list(const std::string &data) {
    std::vector<Profile> r;
    std::string root = fs_join(data, "profiles");
    for (auto &folder : fs_list(root)) {
        std::string dir = fs_join(root, folder);
        if (!fs_exists(fs_join(dir, "profile.txt"))) continue;
        auto kv = read_kv(fs_join(dir, "profile.txt"));
        Profile p;
        p.folder = folder;
        p.name = kv["name"].empty() ? folder : kv["name"];
        p.email = kv["email"];
        std::string land_path = fs_join(dir, "files/pc_save/land.pb"), land;
        if (fs_read(land_path, land)) town_info(gunzip(land), p.town, p.level);
        p.last_played = fs_mtime(land_path);
        // the content calendar (src/calendar.cpp): town_ms at real_ms, running at normal speed since
        auto cal = read_kv(fs_join(dir, "files/pc_calendar.txt"));
        if (!cal["town_ms"].empty() && !cal["real_ms"].empty()) {
            long long t = (atoll(cal["town_ms"].c_str()) + (long long)time(nullptr) * 1000 - atoll(cal["real_ms"].c_str())) / 1000;
            time_t tt = (time_t)t;
            struct tm g;
#ifdef _WIN32
            gmtime_s(&g, &tt);
#else
            gmtime_r(&tt, &g);
#endif
            char b[16];
            strftime(b, sizeof b, "%Y-%m-%d", &g);
            p.town_date = b;
        }
        if (!p.last_played) p.last_played = fs_mtime(fs_join(dir, "profile.txt"));
        r.push_back(p);
    }
    std::sort(r.begin(), r.end(), [](const Profile &a, const Profile &b) { return a.last_played > b.last_played; });
    return r;
}

static std::string random_hex(int bytes) {
    std::random_device rd;
    std::string s;
    char b[3];
    for (int i = 0; i < bytes; i++) { snprintf(b, 3, "%02x", rd() & 0xFF); s += b; }
    return s;
}
// same fields as the game's server writes on first start (src/server.cpp account())
static std::map<std::string, std::string> new_account(const std::string &name) {
    std::random_device rd;
    std::map<std::string, std::string> kv;
    kv["user_id"] = std::to_string(1000000000ull + rd() % 900000000ull);
    kv["mayhem_id"] = std::to_string(3000000000000ull + ((unsigned long long)rd() << 8 | (rd() & 0xFF)) % 900000000000ull);
    kv["access_token"] = "AT" + random_hex(24);
    kv["code"] = "AC" + random_hex(16);
    kv["jwt_key"] = random_hex(32);
    kv["name"] = name;
    return kv;
}
static bool write_kv(const std::string &path, const std::map<std::string, std::string> &kv) {
    std::string s;
    for (auto &e : kv) s += e.first + "=" + e.second + "\n";
    return fs_write(path, s);
}
static std::string folder_for(const std::string &data, const std::string &name) {
    std::string base;
    for (unsigned char c : name) {
        if (isalnum(c) || c == '-' || c == '_') base += (char)c;
        else if (c == ' ' && !base.empty() && base.back() != '_') base += '_';
        if (base.size() >= 40) break;
    }
    while (!base.empty() && base.back() == '_') base.pop_back();
    if (base.empty()) base = "player";
    std::string f = base;
    for (int i = 2; fs_exists(profile_dir(data, f)); i++) f = base + "_" + std::to_string(i);
    return f;
}

std::string profile_create(const std::string &data, const std::string &name_in, const std::string &email_in, std::string &error, bool skip_tutorial) {
    std::string name = one_line(name_in), email = one_line(email_in);
    if (name.empty()) { error = "Please enter a player name."; return ""; }
    std::string folder = folder_for(data, name), dir = profile_dir(data, folder);
    if (!fs_mkdirs(fs_join(dir, "files/pc_save"))) { error = "Could not create " + dir; return ""; }
    if (!write_kv(fs_join(dir, "files/pc_account.txt"), new_account(name)) ||
        !fs_write(fs_join(dir, "profile.txt"), "name=" + name + "\nemail=" + email + "\n")) {
        error = "Could not write the profile files.";
        fs_remove_all(dir);
        return "";
    }
    if (skip_tutorial) fs_write(fs_join(dir, "files/pc_skip_tutorial.txt"), "the game starts this town as after the tutorial (then this file goes)\n");
    return folder;
}

bool profile_rename(const std::string &data, const std::string &folder, const std::string &name_in, const std::string &email_in, std::string &error) {
    std::string name = one_line(name_in), email = one_line(email_in);
    if (name.empty()) { error = "Please enter a player name."; return false; }
    std::string path = fs_join(profile_dir(data, folder), "profile.txt");
    auto kv = read_kv(path);
    kv["name"] = name;
    kv["email"] = email;
    if (!write_kv(path, kv)) { error = "Could not write " + path; return false; }
    return true;
}

bool profile_delete(const std::string &data, const std::string &folder, std::string &error) {
    if (folder.empty() || folder.find("..") != std::string::npos || folder.find('/') != std::string::npos || folder.find('\\') != std::string::npos) {
        error = "bad profile folder";
        return false;
    }
    if (!fs_remove_all(profile_dir(data, folder))) { error = "Could not delete the profile folder (is the game still running?)"; return false; }
    return true;
}

// the town with the owner id (field 1) set to this player
static std::string land_with_owner(const std::string &land, const std::string &mayhem_id) {
    PbWriter w;
    w.s(1, mayhem_id);
    std::string rest;
    for (auto &f : pb_parse(land)) {
        if (f.field == 1) continue;
        // copy the field back unchanged
        PbWriter one;
        if (f.wire == 0) one.u(f.field, f.v);
        else if (f.wire == 2) one.s(f.field, f.data);
        else if (f.wire == 1) one.fixed64(f.field, f.v);
        else if (f.wire == 5) one.fixed32(f.field, (uint32_t)f.v);
        rest += one.out;
    }
    return w.out + rest;
}
static bool looks_like_town(const std::string &land) {
    bool ok = false, has3 = false;
    auto fields = pb_parse(land, &ok);
    for (auto &f : fields) has3 |= f.field == 3 && f.wire == 2;
    return ok && has3 && land.size() > 64;
}

static bool install_town(const std::string &data, const std::string &folder, const std::string &land_in, std::string &error) {
    std::string dir = profile_dir(data, folder);
    auto acct = read_kv(fs_join(dir, "files/pc_account.txt"));
    if (acct["mayhem_id"].empty()) {
        acct = new_account(read_kv(fs_join(dir, "profile.txt"))["name"]);
        if (!write_kv(fs_join(dir, "files/pc_account.txt"), acct)) { error = "Could not write the profile's account file."; return false; }
    }
    std::string save = fs_join(dir, "files/pc_save");
    std::string old;
    if (fs_read(fs_join(save, "land.pb"), old) && !old.empty()) fs_write(fs_join(save, "land.before-import.pb"), old);
    if (!fs_write(fs_join(save, "land.pb"), land_with_owner(land_in, acct["mayhem_id"]))) { error = "Could not write the town file."; return false; }
    fs_remove(fs_join(save, "land_token.txt"));   // the server makes a new one
    return true;
}

bool profile_import_town(const std::string &data, const std::string &folder, const std::string &town_file, std::string &error) {
    std::string raw;
    if (!fs_read(town_file, raw)) { error = "Could not read " + town_file; return false; }
    std::string land = gunzip(raw);
    if (!looks_like_town(land)) { error = "This file is not a Tapped Out town (LandMessage) file."; return false; }
    return install_town(data, folder, land, error);
}

std::string profile_copy(const std::string &data, const std::string &folder, const std::string &new_name, std::string &error) {
    std::string src = profile_dir(data, folder);
    auto kv = read_kv(fs_join(src, "profile.txt"));
    std::string nf = profile_create(data, new_name, kv["email"], error);
    if (nf.empty()) return "";
    std::string land;
    if (fs_read(fs_join(src, "files/pc_save/land.pb"), land) && !land.empty()) {
        if (!install_town(data, nf, gunzip(land), error)) return "";
        fs_remove(fs_join(profile_dir(data, nf), "files/pc_save/land.before-import.pb"));
        std::string cur;
        if (fs_read(fs_join(src, "files/pc_save/currency.pb"), cur)) fs_write(fs_join(profile_dir(data, nf), "files/pc_save/currency.pb"), cur);
    }
    return nf;
}

// ---- donuts for in-game money -------------------------------------------------------------
// LandMessage.userData (3): level = 3, money = 5 (plain numbers). The donut balance is the
// port's own (files/pc_save/currency.pb, CurrencyData {id 1, purchased 2, awarded 3,
// balance 4, created 5, updated 6}; see src/server.cpp); exchanged donuts count as purchased.
static std::string pb_copy(const PbField &f) {
    PbWriter one;
    if (f.wire == 0) one.u(f.field, f.v);
    else if (f.wire == 2) one.s(f.field, f.data);
    else if (f.wire == 1) one.fixed64(f.field, f.v);
    else if (f.wire == 5) one.fixed32(f.field, (uint32_t)f.v);
    return one.out;
}
long long exchange_price(int level) { return 100LL * (level < 1 ? 1 : level); }

static bool read_wallet(const std::string &dir, std::string &land, long long &money, int &level, long long &donuts,
                        std::string &cur_id, long long &purchased, long long &awarded, long long &created) {
    money = 0; level = 0; donuts = 0; purchased = awarded = created = 0; cur_id.clear();
    std::string raw;
    if (!fs_read(fs_join(dir, "files/pc_save/land.pb"), raw) || raw.empty()) return false;
    land = gunzip(raw);
    bool ok = false;
    for (auto &f : pb_parse(land, &ok)) {
        if (f.field == 1 && f.wire == 2) cur_id = f.data;
        if (f.field == 3 && f.wire == 2)
            for (auto &g : pb_parse(f.data)) {
                if (g.field == 3 && g.wire == 0) level = (int)g.v;
                if (g.field == 5 && g.wire == 0) money = (long long)(int64_t)g.v;
            }
    }
    if (!ok || level <= 0) return false;
    std::string cur;
    if (fs_read(fs_join(dir, "files/pc_save/currency.pb"), cur))
        for (auto &f : pb_parse(cur)) {
            if (f.field == 1 && f.wire == 2) cur_id = f.data;
            if (f.field == 2) purchased = (int32_t)f.v;
            if (f.field == 3) awarded = (int32_t)f.v;
            if (f.field == 5) created = (long long)f.v;
        }
    donuts = purchased + awarded;
    return true;
}

bool profile_wallet(const std::string &data, const std::string &folder, long long &money, int &level, long long &donuts) {
    std::string land, id;
    long long pu, aw, cr;
    return read_wallet(profile_dir(data, folder), land, money, level, donuts, id, pu, aw, cr);
}

bool profile_exchange(const std::string &data, const std::string &folder, long long count, std::string &error) {
    std::string dir = profile_dir(data, folder), land, id;
    long long money, donuts, pu, aw, cr;
    int level;
    if (!read_wallet(dir, land, money, level, donuts, id, pu, aw, cr)) { error = "This savegame has no town yet: play it once first."; return false; }
    if (count <= 0) { error = "Choose how many donuts."; return false; }
    long long cost = count * exchange_price(level);
    if (cost > money) { error = "Not enough money: that costs " + std::to_string(cost) + "."; return false; }
    // the town with userData.money lowered; every other field copied unchanged
    std::string out;
    for (auto &f : pb_parse(land)) {
        if (f.field == 3 && f.wire == 2) {
            std::string ud;
            for (auto &g : pb_parse(f.data)) {
                if (g.field == 5 && g.wire == 0) { PbWriter m; m.i(5, money - cost); ud += m.out; }
                else ud += pb_copy(g);
            }
            PbWriter u;
            u.s(3, ud);
            out += u.out;
        } else out += pb_copy(f);
    }
    std::string save = fs_join(dir, "files/pc_save"), old;
    if (fs_read(fs_join(save, "land.pb"), old)) fs_write(fs_join(save, "land.before-exchange.pb"), old);
    if (fs_read(fs_join(save, "currency.pb"), old)) fs_write(fs_join(save, "currency.before-exchange.pb"), old);
    long long now = (long long)time(nullptr);
    PbWriter c;
    c.s(1, id);
    c.u(2, (uint64_t)(pu + count));
    c.u(3, (uint64_t)aw);
    c.u(4, (uint64_t)(pu + count + aw));
    c.u(5, (uint64_t)(cr ? cr : now));
    c.u(6, (uint64_t)now * 1000);
    if (!fs_write(fs_join(save, "currency.pb"), c.out)) { error = "Could not write the donut balance."; return false; }
    if (!fs_write(fs_join(save, "land.pb"), out)) {
        fs_write(fs_join(save, "currency.pb"), old);   // undo
        error = "Could not write the town file.";
        return false;
    }
    fs_remove(fs_join(save, "land_token.txt"));   // the game takes the town from the server (as after an import)
    return true;
}

