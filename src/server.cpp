// server.cpp -- the in-process game server (the port runs without EA's servers).
// For now: serves DLC files from the local DLC folder, and logs every other request (saved as
// OUT/requests/NNN-*.txt) so the protocol can be filled in step by step.
#include "net.h"
#include "proto.h"
#include "calendar.h"
#include "tutorial_skip.h"
#include "pc_options.h"
#include "zlib.h"
#include "crypto_small.h"

#include <map>
#include <mutex>
#include <random>

#include <cstring>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>

static std::atomic<int> req_counter{0};

static void save_request(const HttpReq &req, int n) {
    if (g_out_dir.empty()) return;
    std::filesystem::create_directories(g_out_dir + "/requests");
    char name[64];
    snprintf(name, sizeof name, "/requests/%03d.txt", n);
    std::ofstream f(g_out_dir + name, std::ios::binary);
    f << req.method << ' ' << req.host << req.path << (req.query.empty() ? "" : "?") << req.query << "\n";
    for (auto &kv : req.headers) f << kv.first << ": " << kv.second << "\n";
    f << "\n" << req.body;
}

static bool read_file(const std::string &path, std::string &out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

// ---- the master DLC index: a device override for the PC ------------------------------------------
// DLCIndex.zip holds one XML whose <Overrides> list per-device <PropertySet>s (asset tier, menu
// art set, texture streaming sizes). The game's own device name here is "PC" (BGAndroidInfo).
// To get the full-quality assets we copy, at run time, the existing set that uses the highest
// tier (scale="4") and give it <Device type="PC" />; the files on disk are not changed.
static u32 rd16(const std::string &d, size_t o) { return (u8)d[o] | (u8)d[o + 1] << 8; }
static u32 rd32(const std::string &d, size_t o) { return rd16(d, o) | rd16(d, o + 2) << 16; }
static void put16(std::string &d, u32 v) { d += (char)v; d += (char)(v >> 8); }
static void put32(std::string &d, u32 v) { put16(d, v & 0xFFFF); put16(d, v >> 16); }
// first entry of a zip -> name + data (stored or deflated)
static bool zip_first(const std::string &z, std::string &name, std::string &data) {
    size_t eocd = z.rfind(std::string("PK\x05\x06", 4));
    if (eocd == std::string::npos || eocd + 22 > z.size()) return false;
    size_t cd = rd32(z, eocd + 16);
    if (cd + 46 > z.size() || rd32(z, cd) != 0x02014b50) return false;
    u32 method = rd16(z, cd + 10), csize = rd32(z, cd + 20), usize = rd32(z, cd + 24);
    u32 nlen = rd16(z, cd + 28), lho = rd32(z, cd + 42);
    name = z.substr(cd + 46, nlen);
    if (lho + 30 > z.size()) return false;
    size_t off = lho + 30 + rd16(z, lho + 26) + rd16(z, lho + 28);
    if (off + csize > z.size()) return false;
    if (method == 0) { data = z.substr(off, csize); return true; }
    if (method != 8) return false;
    data.assign(usize, '\0');
    z_stream st{};
    if (inflateInit2(&st, -MAX_WBITS) != Z_OK) return false;
    st.next_in = (Bytef *)z.data() + off;
    st.avail_in = csize;
    st.next_out = (Bytef *)data.data();
    st.avail_out = usize;
    int r = inflate(&st, Z_FINISH);
    inflateEnd(&st);
    return r == Z_STREAM_END;
}
// The game gzips some request bodies (the town it POSTs to protoland). Plain data is returned
// as it is; a gzip stream that does not unpack is returned unchanged too (logged).
static std::string gunzip_if_needed(const std::string &d) {
    if (d.size() < 18 || (u8)d[0] != 0x1f || (u8)d[1] != 0x8b) return d;
    z_stream st{};
    if (inflateInit2(&st, 16 + MAX_WBITS) != Z_OK) return d;
    std::string out;
    char buf[65536];
    st.next_in = (Bytef *)d.data();
    st.avail_in = (uInt)d.size();
    int r;
    do {
        st.next_out = (Bytef *)buf;
        st.avail_out = sizeof buf;
        r = inflate(&st, Z_NO_FLUSH);
        out.append(buf, sizeof buf - st.avail_out);
    } while (r == Z_OK);
    inflateEnd(&st);
    if (r != Z_STREAM_END) { glog("[server] gzip body did not unpack (%d), kept as it is\n", r); return d; }
    return out;
}

// a one-file zip, stored (no compression)
static std::string zip_stored(const std::string &name, const std::string &data) {
    u32 crc = (u32)crc32(0, (const Bytef *)data.data(), (uInt)data.size());
    std::string z;
    put32(z, 0x04034b50); put16(z, 20); put16(z, 0); put16(z, 0); put16(z, 0); put16(z, 0x21);
    put32(z, crc); put32(z, (u32)data.size()); put32(z, (u32)data.size()); put16(z, (u32)name.size()); put16(z, 0);
    z += name; z += data;
    size_t cd = z.size();
    put32(z, 0x02014b50); put16(z, 20); put16(z, 20); put16(z, 0); put16(z, 0); put16(z, 0); put16(z, 0x21);
    put32(z, crc); put32(z, (u32)data.size()); put32(z, (u32)data.size()); put16(z, (u32)name.size());
    put16(z, 0); put16(z, 0); put16(z, 0); put16(z, 0); put32(z, 0); put32(z, 0);
    z += name;
    size_t cdlen = z.size() - cd;
    put32(z, 0x06054b50); put16(z, 0); put16(z, 0); put16(z, 1); put16(z, 1);
    put32(z, (u32)cdlen); put32(z, (u32)cd); put16(z, 0);
    return z;
}
static std::string master_index_for_pc(const std::string &zip) {
    if (getenv("TSTO_NO_PC_TIER")) return zip;
    std::string name, xml;
    if (!zip_first(zip, name, xml)) { glog("[server] DLCIndex.zip: could not read\n"); return zip; }
    // find the highest-tier PropertySet
    size_t pos = 0, best = std::string::npos, best_end = 0;
    while ((pos = xml.find("<PropertySet", pos)) != std::string::npos) {
        size_t end = xml.find("</PropertySet>", pos);
        if (end == std::string::npos) break;
        end += 14;
        std::string set = xml.substr(pos, end - pos);
        if (set.find("scale=\"4\"") != std::string::npos && set.find("<Package") == std::string::npos) { best = pos; best_end = end; break; }
        pos = end;
    }
    size_t ov = xml.find("<Overrides>");
    if (best == std::string::npos || ov == std::string::npos) { glog("[server] DLCIndex: no full-quality set to copy\n"); return zip; }
    std::string set = xml.substr(best, best_end - best), out;
    // keep everything but the <Device .../> lines and comments, then add ours
    size_t i = 0;
    bool added = false;
    while (i < set.size()) {
        size_t nl = set.find('\n', i);
        if (nl == std::string::npos) nl = set.size() - 1;
        std::string line = set.substr(i, nl + 1 - i);
        i = nl + 1;
        if (line.find("<Device ") != std::string::npos || line.find("<!--") != std::string::npos) {
            if (!added) { out += "      <Device type=\"PC\" />\n"; added = true; }
            continue;
        }
        out += line;
    }
    xml.insert(ov + 11, "\n    " + out);
    glog("[server] DLCIndex: full-quality asset tier for the PC\n");
    return zip_stored(name, xml);
}

// DLC: http://dlc.tsto.local/<path>, or the game's built-in DLC address
// (.../netstorage/gameasset/direct/simpsons/<path>) -> g_dlc_root/<path>
static bool serve_dlc(const HttpReq &req, HttpResp &resp) {
    static const std::string ea_prefix = "/netstorage/gameasset/direct/simpsons/";
    std::string rel = req.path;
    if (req.host.find("tstodlc.eamobile.com") != std::string::npos && rel.rfind(ea_prefix, 0) == 0) rel = rel.substr(ea_prefix.size());
    else if (req.host.rfind("dlc.tsto.local", 0) != 0) return false;
    while (!rel.empty() && rel[0] == '/') rel.erase(0, 1);
    if (rel.find("..") != std::string::npos || g_dlc_root.empty() || !read_file(g_dlc_root + "/" + rel, resp.body)) {
        glog("[server] DLC file missing: %s\n", rel.c_str());
        resp.status = 404;
        return true;
    }
    if (rel == "dlc/DLCIndex.zip") resp.body = master_index_for_pc(resp.body);
    resp.status = 200;
    resp.type = "application/zip";
    return true;
}

static long long now_ms() { return calendar_now_ms(); }   // the town's time (calendar.h)

// Client configuration (ClientConfigResponse: repeated item = 2 {id = 1, name = 2, value = 3}).
// Our own settings for the PC port: this game version, saves every so often, no telemetry, and
// every server address pointing at the in-process server.
static const struct { int id; const char *name, *value; } client_config[] = {
    {1, "GameClient.MaxBundleSize", "50"},
    {5, "LocalSaveInterval", "10"},
    {6, "ServerSaveInterval", "100"},
    {10, "CheckDLCInterval", "3600"},
    {20, "MinimumVersion.android", "4.69.0"},
    {21, "CurrentVersion.android", "4.69.5"},
    {26, "CoppaEnabledNa", "0"},
    {27, "CoppaEnabledRow", "0"},
    {28, "MaxBuildingSoftCapEnabled", "1"},
    {29, "MaxBuildingSoftCapLimit", "19500"},
    {30, "MaxBuildingSoftCapRepeatAmount", "500"},
    {31, "MaxBuildingHardCapEnabled", "1"},
    {32, "MaxBuildingHardCapLimit", "24000"},
    {41, "ClientConfigInterval", "300"},
    {43, "TelemetryEnabled.android", "0"},
    {55, "TutorialDLCEnabled.android", "1"},
    {67, "EnableVBOCache", "1"},
    {74, "ExpiredTokenForcedLogoutEnabled", "0"},
    {75, "SortEnableDAGAndTopo", "2"},
    {85, "AkamaiClientEnabled.android", "0"},
    {88, "CustomFontEnabled.android.row.4.13.2", "1"},
    {89, "CustomFontEnabled.android.na.4.13.2", "1"},
    {92, "EnableOptAppSwitch.android", "1"},
    {101, "TopUpGrindEnabled", "1"},
    {105, "EnableRoadCacheOptimization", "1"},
    {106, "FixNegativeObjectiveCount", "1"},
    {107, "LandDataVersionUpgraderEnabled", "1"},
    {109, "Game:Enable:JobManagerEnabled", "1"},
    {115, "MinimumOSVersion.android", "3.0.0"},
    {117, "XZeroSortFix", "1"},
    {118, "DefaultJobCensus", "1"},
    {126, "EnableCheckIndex", "1"},
    {129, "CrashReportingAndroidOn", "0"},
    {131, "LogOalErrors", "0"},
    {133, "DeleteUserEnabled", "0"},
    {135, "EnableBGDownloadAndroid", "0"},
    {138, "MaxSimultaneousBGDownloadsAndroid", "1"},
    {950, "TntAuthUrl", "http://auth.tnt-ea.com"},
    {951, "TntWalletUrl", "http://wallet.tnt-ea.com"},
    {952, "TntNucleusUrl", "http://nucleus.tnt-ea.com"},
    {953, "OriginFriendUrl", "http://friends.tsto.local"},
    {954, "SynergyUrl", "http://synergy.tsto.local"},
    {949, "SynergyFormatUrl", "http://%s.tsto.local"},
    {995, "KillswitchAllowFriends", "0"},
    {994, "ServerVersion", "pc-local"},
    {1010, "MHVersion", "1"},
};
static std::string client_config_pb() {
    PbWriter w;
    for (auto &c : client_config) {
        PbWriter item;
        item.i(1, c.id);
        item.s(2, c.name);
        item.s(3, c.value);
        w.msg(2, item);
    }
    return w.out;
}

// The game server ("Mayhem", /mh/...). Answers are written from what the game asks for; see
// NOTES-dev.md for the list of endpoints.
static bool serve_game(const HttpReq &req, HttpResp &resp) {
    const std::string &p = req.path;
    if (p == "/mh/games/lobby/time") {
        resp.status = 200;
        resp.type = "application/xml";
        resp.body = "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?><Time><epochMilliseconds>" +
                    std::to_string(now_ms()) + "</epochMilliseconds></Time>";
        return true;
    }
    if (p == "/mh/games/bg_gameserver_plugin/protoClientConfig/") {
        resp.status = 200;
        resp.type = "application/x-protobuf";
        resp.body = client_config_pb();
        return true;
    }
    if (p == "/mh/gameplayconfig" || p == "/mh/gameplayconfig/") {
        // GameplayConfigResponse {repeated NameValue item = 1}: mostly event dates. Empty for now:
        // the game uses its built-in defaults. (Choosing events could become a launcher option.)
        resp.status = 200;
        resp.type = "application/x-protobuf";
        resp.body.clear();
        return true;
    }
    if (p == "/mh/games/bg_gameserver_plugin/trackinglog/" || p.rfind("/mh/clienttelemetry", 0) == 0) {
        save_request(req, req_counter);   // kept in the request log: the game's own error reports land here
        resp.status = 200;   // telemetry: accepted and dropped
        resp.type = "application/xml";
        resp.body = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><Resources><URI>OK</URI></Resources>";
        return true;
    }
    // the internet check (www.google.com): any answer means "online"
    if (req.host.rfind("www.google.com", 0) == 0) {
        resp.status = 200;
        resp.type = "text/html";
        resp.body = "<html></html>";
        return true;
    }
    return false;
}

// ---- the local player account ------------------------------------------------------------------
// One anonymous player per data folder, made on first login and kept in files/pc_account.txt.
struct Account { std::string user_id, mayhem_id, access_token, code, jwt_key, name, email; };
static std::mutex acct_mutex;
static std::string random_hex(int bytes) {
    std::random_device rd;
    std::string s;
    char b[3];
    for (int i = 0; i < bytes; i++) { snprintf(b, 3, "%02x", rd() & 0xFF); s += b; }
    return s;
}
static Account account() {
    std::lock_guard<std::mutex> lk(acct_mutex);
    std::string path = files_path("pc_account.txt");
    std::map<std::string, std::string> kv;
    {
        std::ifstream f(path);
        std::string line;
        while (std::getline(f, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();   // written on Windows, read on Linux
            size_t e = line.find('=');
            if (e != std::string::npos) kv[line.substr(0, e)] = line.substr(e + 1);
        }
    }
    if (kv["user_id"].empty()) {
        std::random_device rd;
        kv["user_id"] = std::to_string(1000000000ull + rd() % 900000000ull);
        kv["mayhem_id"] = std::to_string(3000000000000ull + ((unsigned long long)rd() << 8 | (rd() & 0xFF)) % 900000000000ull);
        kv["access_token"] = "AT" + random_hex(24);
        kv["code"] = "AC" + random_hex(16);
        kv["jwt_key"] = random_hex(32);
        kv["name"] = "Player";
        std::ofstream f(path);
        for (auto &e : kv) f << e.first << "=" << e.second << "\n";
        glog("[server] new local account %s\n", kv["user_id"].c_str());
    }
    Account a{kv["user_id"], kv["mayhem_id"], kv["access_token"], kv["code"], kv["jwt_key"], kv["name"], ""};
    // a savegame profile names the player (profile.txt: name=..., email=...)
    if (!g_profile_root.empty()) {
        std::ifstream f(g_profile_root + "/profile.txt");
        std::string line;
        while (std::getline(f, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.rfind("name=", 0) == 0 && line.size() > 5) a.name = line.substr(5);
            else if (line.rfind("email=", 0) == 0) a.email = line.substr(6);
        }
    }
    return a;
}
static std::string jwt(const Account &a) {
    long long now = now_ms() / 1000;
    std::string header = base64url(R"({"alg":"HS256","typ":"JWT"})");
    std::string claims = "{\"aud\":\"simpsons4-android-client\",\"iss\":\"accounts.ea.com\",\"iat\":" + std::to_string(now) +
                         ",\"exp\":" + std::to_string(now + 315360000) + ",\"pid_id\":\"" + a.user_id + "\",\"user_id\":\"" + a.user_id +
                         "\",\"persona_id\":" + a.user_id + ",\"pid_type\":\"AUTHENTICATOR_ANONYMOUS\",\"auth_time\":0}";
    std::string body = header + "." + base64url(claims);
    return body + "." + base64url(hmac_sha256(a.jwt_key, body));
}
static std::string query_param(const std::string &q, const std::string &name) {
    size_t p = 0;
    while (p < q.size()) {
        size_t e = q.find('&', p);
        if (e == std::string::npos) e = q.size();
        std::string kv = q.substr(p, e - p);
        size_t eq = kv.find('=');
        if (kv.substr(0, eq) == name) return eq == std::string::npos ? "" : kv.substr(eq + 1);
        p = e + 1;
    }
    return "";
}
static std::string json_esc(const std::string &v) {
    std::string o;
    for (unsigned char c : v) {
        if (c == '"' || c == '\\') { o += '\\'; o += (char)c; }
        else if (c < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", c); o += b; }
        else o += (char)c;
    }
    return o;
}
static void json_reply(HttpResp &resp, const std::string &body, int status = 200) {
    resp.status = status;
    resp.type = "application/json";
    resp.body = body;
}

// EA account services (Nimble "Nexus": accounts / gateway hosts)
static bool serve_nexus(const HttpReq &req, HttpResp &resp) {
    const std::string &p = req.path;
    if (p == "/probe" || p == "/probe/") { json_reply(resp, ""); resp.type = "text/plain"; return true; }
    if (p == "/connect/auth") {
        Account a = account();
        std::string rt = query_param(req.query, "response_type");
        std::string body = "{\"code\":\"" + a.code + "\"";
        if (rt.find("lnglv_token") != std::string::npos) body += ",\"lnglv_token\":\"" + a.access_token + "\"";
        json_reply(resp, body + "}");
        return true;
    }
    if (p == "/connect/token") {
        Account a = account();
        json_reply(resp, "{\"access_token\":\"" + a.access_token + "\",\"expires_in\":315360000,\"id_token\":\"" + jwt(a) +
                         "\",\"refresh_token\":\"RT" + a.access_token.substr(2) + "\",\"refresh_token_expires_in\":315360000,\"token_type\":\"Bearer\"}");
        return true;
    }
    if (p == "/connect/tokeninfo") {
        Account a = account();
        std::string body = "{\"client_id\":\"long_live_token\",\"expires_in\":315360000,\"persona_id\":" + a.user_id + ",\"pid_id\":\"" +
                           a.user_id + "\",\"pid_type\":\"AUTHENTICATOR_ANONYMOUS\",\"scope\":\"offline basic.identity basic.persona openid signin\",\"user_id\":\"" +
                           a.user_id + "\"";
        auto h = [&](const char *n) { auto it = req.headers.find(n); return it != req.headers.end() && it->second == "true"; };
        if (h("x-check-underage")) body += ",\"is_underage\":false";
        if (h("x-include-authenticators")) body += ",\"authenticators\":[{\"authenticator_pid_id\":" + a.user_id + ",\"authenticator_type\":\"AUTHENTICATOR_ANONYMOUS\"}]";
        if (h("x-include-stopprocess")) body += ",\"stopProcess\":\"OFF\"";
        if (h("x-include-tid")) body += ",\"telemetry_id\":" + a.user_id;
        json_reply(resp, body + "}");
        return true;
    }
    auto persona = [](const Account &acct) {
        Account a = acct;
        a.name = json_esc(a.name);
        return "{\"anonymousId\":\"" + a.name + "\",\"dateCreated\":\"2026-01-01T00:00Z\",\"displayName\":\"" + a.name +
               "\",\"isVisible\":true,\"lastAuthenticated\":\"\",\"name\":\"" + a.name +
               "\",\"namespaceName\":\"gsp-redcrow-simpsons4\",\"personaId\":" + a.user_id + ",\"pidId\":" + a.user_id +
               ",\"showPersona\":\"EVERYONE\",\"status\":\"ACTIVE\",\"statusReasonCode\":\"\"}";
    };
    if (p.rfind("/proxy/identity/pids/me/personas/", 0) == 0) {
        json_reply(resp, "{\"persona\":" + persona(account()) + "}");
        return true;
    }
    if (p.rfind("/proxy/identity/pids/", 0) == 0 && p.size() > 9 && p.compare(p.size() - 9, 9, "/personas") == 0) {
        json_reply(resp, "{\"personas\":{\"persona\":[" + persona(account()) + "]}}");
        return true;
    }
    if (p == "/proxy/identity/links") {
        Account a = account();
        std::string ns = query_param(req.query, "personaNamespace");
        json_reply(resp, "{\"pidGamePersonaMappings\":{\"pidGamePersonaMapping\":[{\"newCreated\":false,\"personaId\":" + a.user_id +
                         ",\"personaNamespace\":\"" + (ns.empty() ? "gsp-redcrow-simpsons4" : ns) + "\",\"pidGamePersonaMappingId\":" +
                         a.user_id + ",\"pidId\":" + a.user_id + ",\"status\":\"ACTIVE\"}]}}");
        return true;
    }
    if (p == "/proxy/identity/geoagerequirements") {
        resp.status = 200;
        resp.type = "application/json";
        resp.body = R"({"geoAgeRequirements":{"country":"US","minAgeWithConsent":"13","minLegalContactAge":13,"minLegalRegAge":13}})";
        return true;
    }
    return false;
}

// ---- save game: the town ("land") and donut balance, kept in files/pc_save/ ---------------------
static std::string save_dir() { return files_path("pc_save"); }
// "skip the tutorial": once the town is rewritten, the game still holds the tutorial town in memory
// until it restarts, so its later saves and donut changes are not kept
static std::atomic<bool> g_skip_applied{false};
// written to a temporary file first, so a crash during the write never loses the old save
static void write_file_safe(const std::string &path, const std::string &data) {
    std::filesystem::create_directories(std::filesystem::path(path).parent_path());
    std::string tmp = path + ".tmp";
    { std::ofstream f(tmp, std::ios::binary | std::ios::trunc); f.write(data.data(), (std::streamsize)data.size()); }
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
}
static const int START_DONUTS = 0;
// CurrencyData {id=1, vcTotalPurchased=2, vcTotalAwarded=3, vcBalance=4, createdAt=5, updatedAt=6}
static std::string currency_pb(const std::string &id, long long awarded, long long purchased, long long created) {
    PbWriter w;
    w.s(1, id);
    w.u(2, (uint64_t)purchased);
    w.u(3, (uint64_t)awarded);
    w.u(4, (uint64_t)(awarded + purchased));
    w.u(5, (uint64_t)created);
    w.u(6, (uint64_t)now_ms());
    return w.out;
}
static void currency_load(const std::string &id, long long &awarded, long long &purchased, long long &created) {
    awarded = START_DONUTS; purchased = 0; created = now_ms() / 1000;
    std::string d;
    if (!read_file(save_dir() + "/currency.pb", d)) return;
    for (auto &f : pb_parse(d)) {
        if (f.field == 2) purchased = (int32_t)f.v;
        if (f.field == 3) awarded = (int32_t)f.v;
        if (f.field == 5) created = (long long)f.v;
    }
    (void)id;
}
static void xml_error(HttpResp &resp, int code, const char *type, const char *field) {
    resp.status = code;
    resp.type = "application/xml";
    resp.body = std::string("<?xml version=\"1.0\" encoding=\"UTF-8\"?><error code=\"") + std::to_string(code) + "\" type=\"" + type +
                "\" field=\"" + field + "\"/>";
}
static void xml_ok(HttpResp &resp) {
    resp.status = 200;
    resp.type = "application/xml";
    resp.body = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><Resources><URI>OK</URI></Resources>";
}
static bool starts(const std::string &s, const char *prefix) { return s.rfind(prefix, 0) == 0; }

static bool serve_land(const HttpReq &req, HttpResp &resp) {
    std::string p = req.path;
    const std::string pre = "/mh/games/bg_gameserver_plugin/";
    if (!starts(p, pre.c_str())) return false;
    p = p.substr(pre.size());
    if (!p.empty() && p.back() == '/') p.pop_back();
    auto proto = [&](const std::string &body) { resp.status = 200; resp.type = "application/x-protobuf"; resp.body = body; };
    // the "whole land token" says which device may save; there is only this one
    if (starts(p, "protoWholeLandToken/") || (starts(p, "checkToken/") && p.find("/protoWholeLandToken") != std::string::npos)) {
        // POST protoWholeLandToken makes a new token; checkToken reports the current one
        std::string tok;
        bool have = read_file(save_dir() + "/land_token.txt", tok) && !tok.empty();
        if (!have || starts(p, "protoWholeLandToken/")) {
            tok = random_hex(16);
            write_file_safe(save_dir() + "/land_token.txt", tok);
        }
        PbWriter w;
        w.s(1, tok);
        w.u(2, 0);
        proto(w.out);
        return true;
    }
    if (starts(p, "deleteToken/")) {
        PbWriter w;
        w.u(1, 1);
        proto(w.out);
        return true;
    }
    if (starts(p, "protoland/")) {
        std::string path = save_dir() + "/land.pb";
        if (req.method == "GET") {
            std::string d;
            if (!read_file(path, d) || d.empty()) { xml_error(resp, 404, "NO_SUCH_RESOURCE", "LAND_NOT_FOUND"); return true; }
            proto(gunzip_if_needed(d));   // saves stored before the body was unpacked on arrival
            return true;
        }
        // PUT creates the land, POST replaces it with the whole town (gzipped by the game)
        std::string land = gunzip_if_needed(req.body);
        if (g_skip_applied) land.clear();   // see g_skip_applied
        std::string files_dir = save_dir().substr(0, save_dir().rfind('/'));   // .../files
        if (!land.empty() && tutorial_skip_wanted(files_dir) && tutorial_skip_apply(land, files_dir)) {
            write_file_safe(path, land);
            long long aw, pu, cr;
            currency_load("", aw, pu, cr);
            std::string cid;
            for (auto &f : pb_parse(land)) if (f.field == 1 && f.wire == 2) cid = f.data;
            write_file_safe(save_dir() + "/currency.pb", currency_pb(cid, tutorial_skip_donuts(), pu, cr));
            g_skip_applied = true;
            pc_request_restart();
            land.clear();
        }
        if (!land.empty()) {
            std::string old;
            if (read_file(path, old) && !old.empty()) write_file_safe(save_dir() + "/land.prev.pb", old);   // one backup
            write_file_safe(path, land);
            // the content calendar: which quests are in progress (LandMessage.questData = 11
            // {questID 2, questState 3: 3 = in progress}; userData = 3 {level 3, tutorialComplete 23})
            std::vector<uint32_t> active;
            bool tutorial_done = false;
            int level = 0;
            for (auto &f : pb_parse(land)) {
                if (f.field == 11 && f.wire == 2) {
                    uint32_t id = 0, state = 0;
                    for (auto &g : pb_parse(f.data)) {
                        if (g.field == 2 && g.wire == 0) id = (uint32_t)g.v;
                        if (g.field == 3 && g.wire == 0) state = (uint32_t)g.v;
                    }
                    if (state == 3) active.push_back(id);
                }
                if (f.field == 3 && f.wire == 2)
                    for (auto &g : pb_parse(f.data))
                        if (g.field == 23 && g.wire == 0) tutorial_done = g.v != 0;
                        else if (g.field == 3 && g.wire == 0) level = (int)g.v;
            }
            calendar_land_saved(active, tutorial_done, level);
            // the tutorial's record (for the launcher's "skip the tutorial", 2026-12-29): every
            // save made during the tutorial, then the first one after it, in pc_save/tutorial/.
            // Stops once done.pb exists. A town's own files: local, never shared.
            {
                std::string td = save_dir() + "/tutorial";
                std::error_code ec;
                // a town that was past the tutorial before this existed has no steps: nothing to record
                if (!std::filesystem::exists(std::filesystem::u8path(td + "/done.pb"), ec) &&
                    (!tutorial_done || std::filesystem::exists(std::filesystem::u8path(td), ec))) {
                    static int n = 0;
                    std::filesystem::create_directories(std::filesystem::u8path(td), ec);
                    if (!n) {   // carry on numbering after an earlier session
                        for (auto &e : std::filesystem::directory_iterator(std::filesystem::u8path(td), ec)) {
                            int k = 0;
                            if (sscanf(e.path().filename().string().c_str(), "step-%d.pb", &k) == 1 && k > n) n = k;
                        }
                    }
                    if (tutorial_done) {
                        write_file_safe(td + "/done.pb", land);
                        std::string cur;
                        if (read_file(save_dir() + "/currency.pb", cur)) write_file_safe(td + "/done-currency.pb", cur);
                        glog("[tutorial] finished: town saved in pc_save/tutorial/done.pb (level %d)\n", level);
                    } else {
                        char nm[32];
                        snprintf(nm, sizeof nm, "/step-%03d.pb", ++n);
                        write_file_safe(td + nm, land);
                    }
                }
            }
        }
        if (req.method == "PUT") proto(land);
        else { resp.status = 200; resp.type = "application/xml"; resp.body = "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?><WholeLandUpdateResponse/>"; }
        return true;
    }
    if (starts(p, "protocurrency/")) {
        std::string id = p.substr(14);
        long long aw, pu, cr;
        currency_load(id, aw, pu, cr);
        std::string d = currency_pb(id, aw, pu, cr);
        if (!std::filesystem::exists(save_dir() + "/currency.pb")) write_file_safe(save_dir() + "/currency.pb", d);
        proto(d);
        return true;
    }
    if (starts(p, "extraLandUpdate/")) {
        // ExtraLandMessage: currencyDelta=1 {id=1, reason=2, amount=3, updatedAt=4, productId=5}
        std::string id = p.substr(16);
        id = id.substr(0, id.find('/'));
        long long aw, pu, cr;
        currency_load(id, aw, pu, cr);
        PbWriter out;
        for (auto &f : pb_parse(g_skip_applied ? std::string() : gunzip_if_needed(req.body))) {
            if (f.field != 1) continue;
            long long amount = 0, did = 0;
            for (auto &g : pb_parse(f.data)) {
                if (g.field == 1) did = (int32_t)g.v;
                if (g.field == 3) amount = (int32_t)g.v;
            }
            aw += amount;
            PbWriter d;
            d.u(1, (uint64_t)did);
            out.msg(1, d);
        }
        write_file_safe(save_dir() + "/currency.pb", currency_pb(id, aw, pu, cr));
        proto(out.out);
        return true;
    }
    if (starts(p, "event/")) { proto(""); return true; }
    if (starts(p, "friendData")) { resp.status = 200; resp.type = "application/x-protobuf"; resp.body = ""; return true; }
    if (p == "trackingmetrics") { xml_ok(resp); return true; }
    return false;
}

// Mayhem: the game server's own user record (one per local account)
static bool serve_mayhem(const HttpReq &req, HttpResp &resp) {
    const std::string &p = req.path;
    if (p == "/mh/synergyId" || p == "/mh/synergyId/") {   // message {string synergyId = 1}
        PbWriter w;
        w.s(1, account().user_id);
        resp.status = 200;
        resp.type = "application/x-protobuf";
        resp.body = w.out;
        return true;
    }
    if (starts(p, "/mh/userstats")) { resp.status = 200; resp.body = ""; return true; }
    if (starts(p, "/mh/link/")) { xml_ok(resp); return true; }
    if (p == "/mh/users" || p == "/mh/users/") {
        Account a = account();
        if (req.method == "PUT") {
            PbWriter user, token, msg;
            user.s(1, a.mayhem_id);
            user.s(2, "42");
            token.s(1, "");
            msg.msg(1, user);
            msg.msg(2, token);
            resp.status = 200;
            resp.type = "application/x-protobuf";
            resp.body = msg.out;
        } else {
            resp.status = 200;
            resp.type = "application/xml";
            resp.body = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><Resources><URI>/users/" + a.mayhem_id + "</URI></Resources>";
        }
        return true;
    }
    return false;
}

// for a clean exit: requests in flight and when the last one ended (main.cpp waits for the save)
static std::atomic<int> in_flight{0};
static std::atomic<long long> last_end_ms{0};
static long long mono_ms() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
bool server_idle_for(int ms) { return in_flight.load() == 0 && mono_ms() - last_end_ms.load() >= ms; }
struct InFlight { InFlight() { ++in_flight; } ~InFlight() { last_end_ms = mono_ms(); --in_flight; } };

void server_handle(const HttpReq &req_in, HttpResp &resp) {
    InFlight busy;
    int n = ++req_counter;
    HttpReq req = req_in;   // "//path" (from the same-length URL rewrite) -> "/path"
    while (req.path.size() > 1 && req.path[0] == '/' && req.path[1] == '/') req.path.erase(0, 1);
    if (serve_game(req, resp) || serve_nexus(req, resp) || serve_mayhem(req, resp) || serve_land(req, resp)) {
        glog("[server] #%d %s %s%s -> %d\n", n, req.method.c_str(), req.host.c_str(), req.path.c_str(), resp.status);
        return;
    }
    if (serve_dlc(req, resp)) {
        glog("[server] #%d %s %s%s -> %d (%zu bytes)\n", n, req.method.c_str(), req.host.c_str(), req.path.c_str(), resp.status, resp.body.size());
        return;
    }
    save_request(req, n);
    resp.status = 404;
    glog("[server] #%d %s %s%s%s%s (%zu byte body) -> not handled yet\n", n, req.method.c_str(), req.host.c_str(),
         req.path.c_str(), req.query.empty() ? "" : "?", req.query.c_str(), req.body.size());
}
