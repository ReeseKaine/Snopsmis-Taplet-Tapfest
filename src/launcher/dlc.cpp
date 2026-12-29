// dlc.cpp -- see dlc.h
#include "dlc.h"
#include "fsutil.h"
#include "zipread.h"

#include <cstring>
#include <set>
#include <thread>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET sock_t;
static void sock_close(sock_t s) { closesocket(s); }
static bool sock_ok(sock_t s) { return s != INVALID_SOCKET; }
static void net_init() { static bool done = false; if (!done) { WSADATA w; WSAStartup(MAKEWORD(2, 2), &w); done = true; } }
#else
#include <netdb.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
typedef int sock_t;
static void sock_close(sock_t s) { close(s); }
static bool sock_ok(sock_t s) { return s >= 0; }
static void net_init() {}
#endif

static const char *DLC_BASE = "http://oct2018-4-35-0-uam5h44a.tstodlc.eamobile.com/netstorage/gameasset/direct/simpsons/";
static const std::set<std::string> LANGS = {"all", "en"};
static const std::set<std::string> TIERS = {"all", "100", "mp3", "retina", "ipad3", "wav"};

// ---- HTTP/1.1 GET (no TLS: EA's DLC server answers plain HTTP) ---------------------------------
int http_get_file(const std::string &url, const std::string &dest, std::atomic<bool> &cancel,
                  const std::function<void(long long)> &on_bytes, std::string &error) {
    net_init();
    if (url.rfind("http://", 0) != 0) { error = "only http:// addresses"; return -1; }
    std::string rest = url.substr(7);
    size_t sl = rest.find('/');
    std::string host = rest.substr(0, sl), path = sl == std::string::npos ? "/" : rest.substr(sl);
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host.c_str(), "80", &hints, &res) != 0 || !res) { error = "cannot find " + host + " (no internet?)"; return -1; }
    sock_t s = (sock_t)-1;
    for (addrinfo *a = res; a; a = a->ai_next) {
        s = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (!sock_ok(s)) continue;
#ifdef _WIN32
        DWORD tv = 30000;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof tv);
#else
        timeval tv{30, 0};
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
#endif
        if (connect(s, a->ai_addr, (int)a->ai_addrlen) == 0) break;
        sock_close(s);
        s = (sock_t)-1;
    }
    freeaddrinfo(res);
    if (!sock_ok(s)) { error = "cannot connect to " + host; return -1; }
    std::string req = "GET " + path + " HTTP/1.1\r\nHost: " + host + "\r\nUser-Agent: tsto-pc-port\r\nConnection: close\r\n\r\n";
    send(s, req.data(), (int)req.size(), 0);

    std::string head;
    char buf[1 << 16];
    int status = -1;
    long long clen = -1, got = 0;
    bool chunked = false;
    FILE *out = nullptr;
    std::string part = dest + ".part";
    // body handling: plain or chunked transfer encoding
    std::string pending;            // chunked: undecoded bytes
    long long chunk_left = -1;      // chunked: bytes left in the current chunk (-1 = read a size line)
    bool done = false, ok = true;
    auto write_body = [&](const char *p, size_t n) {
        if (n && fwrite(p, 1, n, out) != n) { error = "disk full? writing " + dest; ok = false; }
        got += (long long)n;
        on_bytes((long long)n);
    };
    auto feed = [&](const char *p, size_t n) {
        if (!chunked) { write_body(p, n); if (clen >= 0 && got >= clen) done = true; return; }
        pending.append(p, n);
        size_t i = 0;
        while (ok && !done) {
            if (chunk_left < 0) {
                size_t e = pending.find("\r\n", i);
                if (e == std::string::npos) break;
                chunk_left = strtoll(pending.c_str() + i, nullptr, 16);
                i = e + 2;
                if (chunk_left == 0) { done = true; break; }
            }
            size_t take = (size_t)std::min<long long>(chunk_left, (long long)(pending.size() - i));
            write_body(pending.data() + i, take);
            i += take;
            chunk_left -= (long long)take;
            if (chunk_left > 0) break;
            if (pending.size() - i < 2) { chunk_left = 0; break; }   // wait for the CRLF
            i += 2;
            chunk_left = -1;
        }
        if (chunk_left == 0 && !done && pending.size() - i >= 2) { i += 2; chunk_left = -1; }
        pending.erase(0, i);
    };
    while (!cancel && ok && !done) {
        int n = recv(s, buf, sizeof buf, 0);
        if (n <= 0) break;
        if (status < 0) {
            head.append(buf, (size_t)n);
            size_t e = head.find("\r\n\r\n");
            if (e == std::string::npos) { if (head.size() > 65536) break; continue; }
            status = atoi(head.c_str() + head.find(' ') + 1);
            std::string h = head.substr(0, e);
            for (auto &c : h) c = (char)tolower((unsigned char)c);
            size_t cl = h.find("\ncontent-length:");
            if (cl != std::string::npos) clen = atoll(h.c_str() + cl + 16);
            chunked = h.find("transfer-encoding: chunked") != std::string::npos;
            if (status != 200) break;
            fs_mkdirs_for(dest);
            out = fs_fopen(part, "wb");
            if (!out) { error = "cannot write " + dest; ok = false; break; }
            feed(head.data() + e + 4, head.size() - e - 4);
            if (clen == 0) done = true;
        } else {
            feed(buf, (size_t)n);
        }
    }
    sock_close(s);
    if (out) {
        if (fclose(out) != 0) ok = false;
        bool complete = done || (!chunked && clen < 0);   // no length: the server closed the connection at the end
        if (ok && !cancel && status == 200 && complete && fs_replace(part, dest)) return 200;
        fs_remove(part);
        if (ok && !cancel) error = "the download broke off: " + dest;
        return cancel ? -1 : (ok ? -1 : -1);
    }
    if (status < 0 && error.empty()) error = cancel ? "cancelled" : "no answer from " + host;
    return status;
}

// ---- index files ---------------------------------------------------------------------------------
// tiny XML scan: calls fn(tag, attrs) for every start tag
static void xml_tags(const std::string &x, const std::function<void(const std::string &, const std::vector<std::pair<std::string, std::string>> &)> &fn) {
    size_t p = 0;
    while ((p = x.find('<', p)) != std::string::npos) {
        p++;
        if (p >= x.size() || x[p] == '/' || x[p] == '?' || x[p] == '!') continue;
        size_t e = p;
        while (e < x.size() && !isspace((unsigned char)x[e]) && x[e] != '>' && x[e] != '/') e++;
        std::string tag = x.substr(p, e - p);
        std::vector<std::pair<std::string, std::string>> attrs;
        while (e < x.size() && x[e] != '>') {
            while (e < x.size() && (isspace((unsigned char)x[e]) || x[e] == '/')) e++;
            size_t eq = x.find('=', e), gt = x.find('>', e);
            if (eq == std::string::npos || eq > gt) break;
            std::string name = x.substr(e, eq - e);
            while (!name.empty() && isspace((unsigned char)name.back())) name.pop_back();
            size_t q1 = eq + 1;
            while (q1 < x.size() && isspace((unsigned char)x[q1])) q1++;
            if (q1 >= x.size()) break;
            char qc = x[q1];
            size_t q2 = x.find(qc, q1 + 1);
            if (q2 == std::string::npos) break;
            attrs.push_back({name, x.substr(q1 + 1, q2 - q1 - 1)});
            e = q2 + 1;
        }
        fn(tag, attrs);
        p = e;
    }
}
static std::string attr(const std::vector<std::pair<std::string, std::string>> &a, const char *n) {
    for (auto &kv : a) if (kv.first == n) return kv.second;
    return "";
}
static std::string colon_to_slash(std::string s) { for (auto &c : s) if (c == ':') c = '/'; return s; }

// the packages to fetch, from the index files on disk
static bool dlc_wanted(const std::string &dir, std::vector<DlcFile> &out, std::vector<std::string> *section_indexes) {
    std::string z, x;
    if (!fs_read(fs_join(dir, "dlc/DLCIndex.zip"), z) || !zip_first_file_from_memory(z, x)) return false;
    std::vector<std::string> idx;
    xml_tags(x, [&](const std::string &t, auto &a) { if (t == "IndexFile" && !attr(a, "index").empty()) idx.push_back(colon_to_slash(attr(a, "index"))); });
    if (section_indexes) *section_indexes = idx;
    std::set<std::string> seen;
    for (auto &rel : idx) {
        std::string sz, sx;
        if (!fs_read(fs_join(dir, rel), sz) || !zip_first_file_from_memory(sz, sx)) continue;   // gone from the server
        // <Package tier="..."> <FileName val=".."/> <Language val=".."/> <FileSize val=".."/> </Package>
        std::string tier, file, lang;
        long long size = 0;
        bool in = false;
        auto flush = [&]() {
            if (in && !file.empty() && LANGS.count(lang) && TIERS.count(tier) && seen.insert(file).second) out.push_back({colon_to_slash(file), size});
            tier.clear(); file.clear(); lang.clear(); size = 0;
        };
        xml_tags(sx, [&](const std::string &t, auto &a) {
            auto v = [&]() { std::string s = attr(a, "val"); return s.empty() ? attr(a, "name") : s; };
            if (t == "Package") { flush(); in = true; tier = attr(a, "tier"); }
            else if (in && t == "FileName") file = v();
            else if (in && t == "Language") lang = v();
            else if (in && t == "FileSize") size = atoll(v().c_str());
        });
        flush();
    }
    return true;
}

DlcLocal dlc_local_state(const std::string &dir) {
    DlcLocal r;
    std::vector<DlcFile> files;
    if (dir.empty() || !dlc_wanted(dir, files, nullptr)) return r;
    r.have_index = true;
    r.files_total = (int)files.size();
    for (auto &f : files) {
        r.bytes_total += f.size_kb * 1024;
        if (fs_size(fs_join(dir, f.rel)) > 0) r.files_present++;
    }
    return r;
}

void dlc_download(const std::string &dir, DlcStatus &st, std::atomic<bool> &cancel) {
    auto set_phase = [&](const std::string &p) { std::lock_guard<std::mutex> l(st.m); st.phase = p; };
    auto fail = [&](const std::string &e) { std::lock_guard<std::mutex> l(st.m); st.error = e; st.running = false; st.finished = true; };
    std::string err;
    auto nop = [](long long) {};
    set_phase("Downloading the DLC index");
    std::string master = fs_join(dir, "dlc/DLCIndex.zip");
    // the master index is fetched fresh each time (small); section indexes only when missing
    fs_remove(master + ".new");
    if (http_get_file(std::string(DLC_BASE) + "dlc/DLCIndex.zip", master + ".new", cancel, nop, err) == 200) fs_replace(master + ".new", master);
    else if (!fs_exists(master)) return fail(cancel ? "Cancelled." : "Could not download the DLC index: " + err);
    std::vector<std::string> idx;
    std::vector<DlcFile> files;
    if (!dlc_wanted(dir, files, &idx)) return fail("The DLC index could not be read.");
    int n = 0;
    for (auto &rel : idx) {
        if (cancel) return fail("Cancelled.");
        set_phase("Downloading the DLC index (" + std::to_string(++n) + " of " + std::to_string(idx.size()) + ")");
        if (fs_size(fs_join(dir, rel)) > 0) continue;
        err.clear();
        http_get_file(std::string(DLC_BASE) + rel, fs_join(dir, rel), cancel, nop, err);   // 404: that section is gone
    }
    files.clear();
    dlc_wanted(dir, files, nullptr);
    {
        std::lock_guard<std::mutex> l(st.m);
        st.files_total = (int)files.size();
        st.files_done = 0;
        st.bytes_total = 0;
        st.bytes_done = 0;
        for (auto &f : files) st.bytes_total += f.size_kb * 1024;
    }
    for (auto &f : files) {
        if (cancel) return fail("Cancelled. Start again to continue where it stopped.");
        std::string dest = fs_join(dir, f.rel);
        if (fs_size(dest) <= 0) {
            set_phase("Downloading " + f.rel);
            bool ok = false;
            for (int attempt = 0; attempt < 4 && !ok && !cancel; attempt++) {
                err.clear();
                long long got = 0;
                int status = http_get_file(std::string(DLC_BASE) + f.rel, dest, cancel, [&](long long b) {
                    got += b;
                    std::lock_guard<std::mutex> l(st.m);
                    st.bytes_done += b;
                }, err);
                ok = status == 200;
                if (!ok) { std::lock_guard<std::mutex> l(st.m); st.bytes_done -= got; }
                if (status == 404) break;
                if (!ok && !cancel) std::this_thread::sleep_for(std::chrono::seconds(3));
            }
            if (!ok && !cancel) { std::lock_guard<std::mutex> l(st.m); st.failed++; }
            if (!ok) continue;
        } else {
            std::lock_guard<std::mutex> l(st.m);
            st.bytes_done += f.size_kb * 1024;
        }
        std::lock_guard<std::mutex> l(st.m);
        st.files_done++;
    }
    std::lock_guard<std::mutex> l(st.m);
    st.phase = st.failed ? std::to_string(st.failed) + " files could not be downloaded; start again to retry." : "The DLC is complete.";
    st.running = false;
    st.finished = true;
}
