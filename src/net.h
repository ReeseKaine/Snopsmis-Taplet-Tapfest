// net.h -- virtual network: the game's sockets talk to the in-process server (server.cpp).
// Nothing reaches the real network.
#pragma once
#include "host.h"
#include <map>
#include <string>
#include <vector>

extern std::string g_dlc_root;       // local DLC folder (--dlc), served at http://dlc.tsto.local/
extern std::string g_out_dir;        // --out folder (request log)

// one HTTP request/response as seen by the in-process server
struct HttpReq {
    std::string method, path, query, host;
    std::map<std::string, std::string> headers;   // names lower-case
    std::string body;
};
struct HttpResp {
    int status = 404;
    std::string type = "text/plain";
    std::map<std::string, std::string> headers;
    std::string body;
};
void server_handle(const HttpReq &req, HttpResp &resp);   // server.cpp

// virtual sockets (net.cpp); posix.cpp routes read/write/close/fcntl here first
bool vsock_is(int fd);
i64 vsock_read(int fd, u8 *buf, u64 n);
i64 vsock_write(int fd, const u8 *buf, u64 n);
int vsock_close(int fd);
int vsock_fcntl(int fd, int cmd, u64 arg);
void register_net();
