// net.cpp -- virtual sockets. Every host name resolves to 127.0.0.1, and every TCP connection is
// a pair of in-memory byte queues to a server thread running server_handle() (server.cpp).
// No real socket is ever opened. Structure layouts are bionic's (sockaddr_in, addrinfo, pollfd,
// fd_set); errno values are Linux/bionic numbers.
#include "net.h"

#include <chrono>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <cerrno>
#include <cstring>

#ifndef _WIN32
#include <poll.h>
#include <sys/select.h>
#endif

std::string g_dlc_root, g_out_dir;

enum { B_EAGAIN = 11, B_EINPROGRESS = 115, B_EAFNOSUPPORT = 97, B_EBADF = 9, B_ENOTCONN = 107, B_EPIPE = 32,
       B_ECONNRESET = 104 };
static int err(int e) { errno = e; return -1; }

// ---- connection: two byte queues --------------------------------------------------------------
struct Conn {
    std::mutex m;
    std::condition_variable cv;
    std::deque<u8> to_server, to_client;
    bool client_closed = false, server_closed = false;
};
static std::mutex g_mutex;                 // guards socks; also used to wake poll()
static std::condition_variable g_wake;
static void wake_all() { std::lock_guard<std::mutex> lk(g_mutex); g_wake.notify_all(); }

// conn is made with the socket (TCP) and never replaced: other threads (poll, reads) use it
// without g_mutex, and replacing a shared_ptr while another thread copies it corrupts the heap
// (seen on Windows: exit 0xC0000374 during parallel DLC requests).
struct VSock {
    int fd, family, type;
    std::atomic<bool> nonblock{false}, connected{false};
    std::atomic<u16> port{0};
    std::shared_ptr<Conn> conn;   // TCP only; set before the socket is published
};
static std::map<int, std::shared_ptr<VSock>> socks;
static int next_fd = 0x4000;

static std::shared_ptr<VSock> get(int fd) {
    std::lock_guard<std::mutex> lk(g_mutex);
    auto it = socks.find(fd);
    return it == socks.end() ? nullptr : it->second;
}
bool vsock_is(int fd) { return fd >= 0x4000 && get(fd) != nullptr; }

// ---- server side: parse HTTP requests off the queue, answer them -------------------------------
static bool srv_read_line(Conn &c, std::string &line) {
    std::unique_lock<std::mutex> lk(c.m);
    line.clear();
    for (;;) {
        while (!c.to_server.empty()) {
            char ch = (char)c.to_server.front();
            c.to_server.pop_front();
            if (ch == '\n') { if (!line.empty() && line.back() == '\r') line.pop_back(); return true; }
            line += ch;
        }
        if (c.client_closed) return false;
        c.cv.wait(lk);
    }
}
static bool srv_read_n(Conn &c, std::string &out, size_t n) {
    std::unique_lock<std::mutex> lk(c.m);
    while (out.size() < n) {
        while (!c.to_server.empty() && out.size() < n) { out += (char)c.to_server.front(); c.to_server.pop_front(); }
        if (out.size() < n) { if (c.client_closed) return false; c.cv.wait(lk); }
    }
    return true;
}
static void srv_send(Conn &c, const std::string &s) {
    { std::lock_guard<std::mutex> lk(c.m); c.to_client.insert(c.to_client.end(), s.begin(), s.end()); }
    wake_all();
}
static const char *reason(int s) {
    switch (s) { case 200: return "OK"; case 204: return "No Content"; case 304: return "Not Modified"; case 400: return "Bad Request";
                 case 403: return "Forbidden"; case 404: return "Not Found"; case 409: return "Conflict"; default: return "Error"; }
}
static void server_thread(std::shared_ptr<Conn> c) {
    cpu_set_role("server thread");
    for (;;) {
        std::string line;
        if (!srv_read_line(*c, line)) break;
        if (line.empty()) continue;
        if ((u8)line[0] == 0x16) {   // TLS ClientHello: an https:// URL we have not redirected
            glog("[server] TLS connection refused (an https URL still points at a real server)\n");
            break;
        }
        HttpReq req;
        size_t a = line.find(' '), b = line.rfind(' ');
        if (a == std::string::npos || b == a) break;
        req.method = line.substr(0, a);
        std::string target = line.substr(a + 1, b - a - 1);
        size_t q = target.find('?');
        req.path = target.substr(0, q);
        if (q != std::string::npos) req.query = target.substr(q + 1);
        for (;;) {
            if (!srv_read_line(*c, line)) return;
            if (line.empty()) break;
            size_t k = line.find(':');
            if (k == std::string::npos) continue;
            std::string name = line.substr(0, k), val = line.substr(k + 1);
            for (auto &ch : name) ch = (char)tolower((u8)ch);
            while (!val.empty() && val[0] == ' ') val.erase(0, 1);
            req.headers[name] = val;
        }
        req.host = req.headers["host"];
        if (req.headers.count("content-length")) {
            if (!srv_read_n(*c, req.body, strtoull(req.headers["content-length"].c_str(), nullptr, 10))) break;
        } else if (req.headers["transfer-encoding"].find("chunked") != std::string::npos) {
            for (;;) {
                if (!srv_read_line(*c, line)) return;
                size_t n = strtoull(line.c_str(), nullptr, 16);
                if (n == 0) { srv_read_line(*c, line); break; }
                std::string chunk;
                if (!srv_read_n(*c, chunk, n + 2)) return;
                req.body += chunk.substr(0, n);
            }
        }
        HttpResp resp;
        server_handle(req, resp);
        std::string h = "HTTP/1.1 " + std::to_string(resp.status) + " " + reason(resp.status) + "\r\n";
        h += "Content-Type: " + resp.type + "\r\nContent-Length: " + std::to_string(resp.body.size()) + "\r\n";
        for (auto &kv : resp.headers) h += kv.first + ": " + kv.second + "\r\n";
        h += "Connection: keep-alive\r\n\r\n";
        srv_send(*c, h + (req.method == "HEAD" ? std::string() : resp.body));
    }
    { std::lock_guard<std::mutex> lk(c->m); c->server_closed = true; }
    wake_all();
}

// ---- guest socket functions -------------------------------------------------------------------
static int g_socket(int dom, int type, int proto) {
    (void)proto;
    if (dom != 2) { glog("[net] socket(family %d) not supported, IPv4 only\n", dom); return err(B_EAFNOSUPPORT); }
    auto s = std::make_shared<VSock>();
    s->family = dom;
    s->type = type & 0xF;
    s->nonblock = (type & 04000) != 0;
    if (s->type == 1) s->conn = std::make_shared<Conn>();
    std::lock_guard<std::mutex> lk(g_mutex);
    s->fd = next_fd++;
    socks[s->fd] = s;
    return s->fd;
}
static int g_connect(int fd, u64 addr, u32) {
    auto s = get(fd);
    if (!s) return err(B_EBADF);
    s->port = (u16)(rd<u8>(addr + 2) << 8 | rd<u8>(addr + 3));
    if (s->type != 1) { s->connected = true; return 0; }   // UDP: nothing to talk to
    if (s->connected.exchange(true)) return 0;              // already connected
    std::thread(server_thread, s->conn).detach();
    if (g_trace) glog("[net] connect fd %d -> port %d\n", fd, s->port.load());
    return 0;
}
i64 vsock_write(int fd, const u8 *buf, u64 n) {
    auto s = get(fd);
    if (!s) return err(B_EBADF);
    if (!s->conn) return (i64)n;                 // UDP: dropped
    if (!s->connected) return err(B_ENOTCONN);
    {
        std::lock_guard<std::mutex> lk(s->conn->m);
        if (s->conn->server_closed) return err(B_EPIPE);
        s->conn->to_server.insert(s->conn->to_server.end(), buf, buf + n);
        s->conn->cv.notify_all();
    }
    return (i64)n;
}
i64 vsock_read(int fd, u8 *buf, u64 n) {
    auto s = get(fd);
    if (!s) return err(B_EBADF);
    if (!s->conn || !s->connected) return err(B_EAGAIN);
    std::unique_lock<std::mutex> lk(s->conn->m);
    for (;;) {
        if (!s->conn->to_client.empty()) {
            u64 k = 0;
            while (k < n && !s->conn->to_client.empty()) { buf[k++] = s->conn->to_client.front(); s->conn->to_client.pop_front(); }
            return (i64)k;
        }
        if (s->conn->server_closed) return 0;
        if (s->nonblock) return err(B_EAGAIN);
        lk.unlock();
        { std::unique_lock<std::mutex> g(g_mutex); g_wake.wait_for(g, std::chrono::milliseconds(20)); }
        lk.lock();
    }
}
int vsock_close(int fd) {
    std::shared_ptr<VSock> s;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = socks.find(fd);
        if (it == socks.end()) return err(B_EBADF);
        s = it->second;
        socks.erase(it);
    }
    if (s->conn) { std::lock_guard<std::mutex> lk(s->conn->m); s->conn->client_closed = true; s->conn->cv.notify_all(); }
    return 0;
}
int vsock_fcntl(int fd, int cmd, u64 arg) {
    auto s = get(fd);
    if (!s) return err(B_EBADF);
    if (cmd == 3) return 2 | (s->nonblock ? 04000 : 0);          // F_GETFL: O_RDWR (+O_NONBLOCK)
    if (cmd == 4) { s->nonblock = (arg & 04000) != 0; return 0; } // F_SETFL
    return 0;                                                     // F_GETFD/F_SETFD etc.
}
static i64 g_send(int fd, u64 buf, u64 n, int) { return vsock_write(fd, (const u8 *)buf, n); }
static i64 g_sendto(int fd, u64 buf, u64 n, int, u64, u32) { return vsock_write(fd, (const u8 *)buf, n); }
static i64 g_recv(int fd, u64 buf, u64 n, int flags) {
    if (flags & 2) {   // MSG_PEEK
        auto s = get(fd);
        if (!s || !s->conn || !s->connected) return err(B_EAGAIN);
        std::lock_guard<std::mutex> lk(s->conn->m);
        if (s->conn->to_client.empty()) return s->conn->server_closed ? 0 : err(B_EAGAIN);
        u64 k = std::min<u64>(n, s->conn->to_client.size());
        for (u64 i = 0; i < k; i++) wr<u8>(buf + i, s->conn->to_client[i]);
        return (i64)k;
    }
    return vsock_read(fd, (u8 *)buf, n);
}
static i64 g_recvfrom(int fd, u64 buf, u64 n, int flags, u64, u64) { return g_recv(fd, buf, n, flags); }
static int g_setsockopt(int fd, int, int, u64, u32) { return vsock_is(fd) ? 0 : err(B_EBADF); }
static int g_getsockopt(int fd, int, int, u64 val, u64 len) {
    if (!vsock_is(fd)) return err(B_EBADF);
    if (val) wr<u32>(val, 0);        // SO_ERROR = 0, and 0 for anything else
    if (len) wr<u32>(len, 4);
    return 0;
}
static void fill_sockaddr(u64 addr, u64 len, u16 port) {
    if (!addr) return;
    u8 sa[16] = {2, 0, (u8)(port >> 8), (u8)port, 127, 0, 0, 1};
    u32 n = len ? std::min<u32>(rd<u32>(len), 16) : 16;
    memcpy((void *)addr, sa, n);
    if (len) wr<u32>(len, 16);
}
static int g_getpeername(int fd, u64 addr, u64 len) { auto s = get(fd); if (!s) return err(B_EBADF); fill_sockaddr(addr, len, s->port); return 0; }
static int g_getsockname(int fd, u64 addr, u64 len) { if (!vsock_is(fd)) return err(B_EBADF); fill_sockaddr(addr, len, 50000); return 0; }
static int g_shutdown(int fd, int) {
    auto s = get(fd);
    if (!s) return err(B_EBADF);
    if (s->conn) { std::lock_guard<std::mutex> lk(s->conn->m); s->conn->client_closed = true; s->conn->cv.notify_all(); }
    return 0;
}
static int g_bind(int fd, u64, u32) { return vsock_is(fd) ? 0 : err(B_EBADF); }
static int g_notsup() { return err(95); }   // EOPNOTSUPP: listen/accept

// getaddrinfo: every name is 127.0.0.1 (bionic addrinfo: flags, family, socktype, protocol,
// addrlen, canonname@24, addr@32, next@40)
static int g_getaddrinfo(const char *node, const char *svc, u64 hints, u64 res) {
    int socktype = hints ? rd<i32>(hints + 8) : 0, family = hints ? rd<i32>(hints + 4) : 0;
    if (family == 10) { if (res) wr<u64>(res, 0); return 8; }   // IPv6 only asked: EAI_NONAME
    u16 port = svc ? (u16)atoi(svc) : 0;
    if (svc && !port) port = !strcmp(svc, "https") ? 443 : 80;
    u8 *ai = (u8 *)gcalloc(1, 48 + 16);
    wr<i32>(gptr(ai) + 4, 2);
    wr<i32>(gptr(ai) + 8, socktype ? socktype : 1);
    wr<i32>(gptr(ai) + 12, 6);
    wr<u32>(gptr(ai) + 16, 16);
    fill_sockaddr(gptr(ai) + 48, 0, port);
    wr<u64>(gptr(ai) + 32, gptr(ai) + 48);
    if (res) wr<u64>(res, gptr(ai));
    glog("[net] resolve %s -> in-process server\n", node ? node : "-");
    return 0;
}
static void g_freeaddrinfo(u64 ai) { while (ai) { u64 n = rd<u64>(ai + 40); gfree((void *)ai); ai = n; } }
static u64 g_gai_strerror(int) { return gptr("name resolution failed"); }
static u64 g_gethostbyname(const char *) { return 0; }
static int g_getnameinfo() { return 4; }

// ---- poll / select over virtual sockets (real fds: files and pipes, asked with timeout 0) -------
static int ready(int fd, bool want_in, bool want_out, bool &rin, bool &rout, bool &hup) {
    auto s = get(fd);
    rin = rout = hup = false;
    if (!s) return -1;
    rout = want_out && s->connected;
    if (s->conn && s->connected) {
        std::lock_guard<std::mutex> lk(s->conn->m);
        rin = want_in && (!s->conn->to_client.empty() || s->conn->server_closed);
        hup = s->conn->server_closed && s->conn->to_client.empty();
    }
    return 0;
}
template <class F> static int wait_until(int timeout_ms, F scan) {
    auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms < 0 ? 1000000000 : timeout_ms);
    for (;;) {
        int n = scan();
        if (n != 0 || timeout_ms == 0) return n;
        if (std::chrono::steady_clock::now() >= end) return 0;
        std::unique_lock<std::mutex> lk(g_mutex);
        g_wake.wait_for(lk, std::chrono::milliseconds(10));
    }
}
static int g_poll(u64 fds, u64 n, int timeout) {
    return wait_until(timeout, [&]() {
        int cnt = 0;
        for (u64 i = 0; i < n; i++) {
            u64 p = fds + i * 8;
            int fd = rd<i32>(p);
            short ev = rd<i16>(p + 4), rev = 0;
            if (fd >= 0) {
                bool rin, rout, hup;
                if (ready(fd, ev & 1, ev & 4, rin, rout, hup) == 0) {
                    if (rin) rev |= ev & 1;
                    if (rout) rev |= 4;
                    if (hup) rev |= 0x10;
                } else {
#ifndef _WIN32
                    struct pollfd h = {fd, ev, 0};
                    if (::poll(&h, 1, 0) > 0) rev = h.revents;
#else
                    rev = ev & 5;
#endif
                }
            }
            wr<i16>(p + 6, rev);
            if (rev) cnt++;
        }
        return cnt;
    });
}
static int g_select(int nfds, u64 rs, u64 ws, u64 es, u64 tv) {
    int timeout = tv ? (int)(rd<i64>(tv) * 1000 + rd<i64>(tv + 8) / 1000) : -1;
    std::vector<u64> r0(16), w0(16);
    for (int i = 0; i < 16; i++) { r0[i] = rs ? rd<u64>(rs + i * 8) : 0; w0[i] = ws ? rd<u64>(ws + i * 8) : 0; }
    std::vector<u64> r1(16), w1(16);
    int n = wait_until(timeout, [&]() {
        int cnt = 0;
        std::fill(r1.begin(), r1.end(), 0); std::fill(w1.begin(), w1.end(), 0);
        for (int fd = 0; fd < nfds && fd < 1024; fd++) {
            bool wi = r0[fd / 64] >> (fd % 64) & 1, wo = w0[fd / 64] >> (fd % 64) & 1;
            if (!wi && !wo) continue;
            bool rin = false, rout = false, hup = false;
            if (ready(fd, wi, wo, rin, rout, hup) != 0) { rin = wi; rout = wo; }   // real fds: always ready
            if (rin) { r1[fd / 64] |= 1ull << (fd % 64); cnt++; }
            if (rout) { w1[fd / 64] |= 1ull << (fd % 64); cnt++; }
        }
        return cnt;
    });
    for (int i = 0; i < 16; i++) {
        if (rs) wr<u64>(rs + i * 8, r1[i]);
        if (ws) wr<u64>(ws + i * 8, w1[i]);
        if (es) wr<u64>(es + i * 8, 0);
    }
    return n;
}

void register_net() {
    HOSTF("socket", g_socket); HOSTF("connect", g_connect); HOSTF("bind", g_bind);
    HOSTF("send", g_send); HOSTF("sendto", g_sendto); HOSTF("recv", g_recv); HOSTF("recvfrom", g_recvfrom);
    HOSTF("setsockopt", g_setsockopt); HOSTF("getsockopt", g_getsockopt); HOSTF("shutdown", g_shutdown);
    HOSTF("getpeername", g_getpeername); HOSTF("getsockname", g_getsockname);
    HOSTF("listen", g_notsup); HOSTF("accept", g_notsup); HOSTF("socketpair", g_notsup);
    HOSTF("getaddrinfo", g_getaddrinfo); HOSTF("freeaddrinfo", g_freeaddrinfo); HOSTF("gai_strerror", g_gai_strerror);
    HOSTF("gethostbyname", g_gethostbyname); HOSTF("getnameinfo", g_getnameinfo);
    HOSTF("poll", g_poll); HOSTF("select", g_select);
}
