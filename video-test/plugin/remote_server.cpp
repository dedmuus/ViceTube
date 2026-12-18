// remote_server.cpp -- see remote_server.hpp.
#include "remote_server.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#endif

#include <atomic>
#include <cstdio>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

namespace vt {

namespace {

const char kPage[] =
#include "remote_page.inc"
    ;

RemoteHooks g_hooks;
std::thread g_thread;
std::atomic<bool> g_run{false};
std::mutex g_addr_mu;
std::string g_addr;
int g_port = 0;

std::string url_decode(const std::string& s)
{
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '+') o += ' ';
        else if (s[i] == '%' && i + 2 < s.size()) {
            char h[3] = {s[i + 1], s[i + 2], 0};
            o += (char)strtol(h, nullptr, 16);
            i += 2;
        } else o += s[i];
    }
    return o;
}

#ifdef _WIN32
// Home network or this PC only.
bool private_peer(const sockaddr_in& a)
{
    const unsigned char* b = reinterpret_cast<const unsigned char*>(&a.sin_addr.s_addr);
    if (b[0] == 127 || b[0] == 10) return true;
    if (b[0] == 192 && b[1] == 168) return true;
    if (b[0] == 172 && b[1] >= 16 && b[1] <= 31) return true;
    if (b[0] == 169 && b[1] == 254) return true;
    return false;
}

std::string lan_ip()
{
    char host[256] = {};
    if (gethostname(host, sizeof host) != 0) return {};
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_INET;
    if (getaddrinfo(host, nullptr, &hints, &res) != 0) return {};
    std::string best;
    for (addrinfo* p = res; p; p = p->ai_next) {
        auto* sa = reinterpret_cast<sockaddr_in*>(p->ai_addr);
        const unsigned char* b = reinterpret_cast<const unsigned char*>(&sa->sin_addr.s_addr);
        char buf[32];
        std::snprintf(buf, sizeof buf, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
        bool home = (b[0] == 192 && b[1] == 168) || b[0] == 10 || (b[0] == 172 && b[1] >= 16 && b[1] <= 31);
        if (home && (best.empty() || b[0] == 192)) best = buf;
    }
    freeaddrinfo(res);
    return best;
}

void send_all(SOCKET s, const std::string& d)
{
    size_t off = 0;
    while (off < d.size()) {
        int n = send(s, d.data() + off, (int)(d.size() - off), 0);
        if (n <= 0) return;
        off += (size_t)n;
    }
}

void reply(SOCKET s, int code, const char* type, const std::string& body)
{
    const char* text = code == 200 ? "OK" : code == 204 ? "No Content" : code == 403 ? "Forbidden" : code == 404 ? "Not Found" : "Bad Request";
    std::string h = "HTTP/1.1 " + std::to_string(code) + " " + text + "\r\nContent-Type: " + type +
                    "\r\nContent-Length: " + std::to_string(body.size()) +
                    "\r\nCache-Control: no-store\r\nConnection: close\r\n"
                    // the browser extension calls this from youtube.com
                    "Access-Control-Allow-Origin: *\r\nAccess-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
                    "Access-Control-Allow-Headers: Content-Type\r\nAccess-Control-Allow-Private-Network: true\r\n\r\n";
    send_all(s, h + body);
}

void handle(SOCKET c)
{
    DWORD to = 4000;
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&to), sizeof to);
    std::string req;
    char buf[4096];
    size_t head_end = std::string::npos;
    while (req.size() < 16384) {
        int n = recv(c, buf, sizeof buf, 0);
        if (n <= 0) break;
        req.append(buf, (size_t)n);
        head_end = req.find("\r\n\r\n");
        if (head_end != std::string::npos) {
            size_t cl = 0;
            auto p = req.find("Content-Length:");
            if (p == std::string::npos) p = req.find("content-length:");
            if (p != std::string::npos && p < head_end) cl = (size_t)std::atoi(req.c_str() + p + 15);
            if (cl > 8192) { reply(c, 400, "text/plain", "too big"); return; }
            if (req.size() >= head_end + 4 + cl) break;
        }
    }
    if (head_end == std::string::npos) return;
    size_t sp1 = req.find(' '), sp2 = req.find(' ', sp1 + 1);
    if (sp1 == std::string::npos || sp2 == std::string::npos) { reply(c, 400, "text/plain", "bad"); return; }
    std::string method = req.substr(0, sp1);
    std::string target = req.substr(sp1 + 1, sp2 - sp1 - 1);
    std::string body = req.substr(head_end + 4);
    std::string path = target, query;
    auto qm = target.find('?');
    if (qm != std::string::npos) { path = target.substr(0, qm); query = target.substr(qm + 1); }

    if (method == "OPTIONS") { reply(c, 204, "text/plain", ""); return; }
    if (method == "GET" && (path == "/" || path == "/index.html")) {
        reply(c, 200, "text/html; charset=utf-8", kPage);
        return;
    }
    if (method == "GET" && path == "/api/state") {
        reply(c, 200, "application/json", g_hooks.state ? g_hooks.state() : "{}");
        return;
    }
    if (method == "GET" && path == "/api/search") {
        std::string q;
        auto p = query.find("q=");
        if (p != std::string::npos) q = url_decode(query.substr(p + 2, query.find('&', p) - (p + 2)));
        std::string items = g_hooks.search ? g_hooks.search(q) : "{\"items\":[]}";
        reply(c, 200, "application/json", items);
        return;
    }
    if (method == "POST" && path.rfind("/api/", 0) == 0) {
        // only our own page, YouTube (the extension's buttons) and browser extensions may send commands
        std::string lower = req.substr(0, head_end);
        for (auto& ch : lower) ch = (char)tolower((unsigned char)ch);
        auto op = lower.find("\norigin:");
        if (op != std::string::npos) {
            size_t a = op + 8;
            while (a < lower.size() && lower[a] == ' ') ++a;
            std::string origin = lower.substr(a, lower.find("\r", a) - a);
            bool ok = origin.rfind("chrome-extension://", 0) == 0 || origin.rfind("moz-extension://", 0) == 0 ||
                      origin == "https://www.youtube.com" || origin == "https://m.youtube.com" ||
                      origin == "https://music.youtube.com" ||
                      (origin.rfind("http://", 0) == 0 && origin.size() > 5 &&
                       origin.substr(origin.size() - 5) == ":" + std::to_string(g_port));
            if (!ok) { reply(c, 403, "text/plain", "not allowed"); return; }
        }
        std::string cmd = path.substr(5);
        reply(c, 200, "application/json", g_hooks.command ? g_hooks.command(cmd, body) : "{}");
        return;
    }
    reply(c, 404, "text/plain", "not found");
}

void serve(SOCKET ls)
{
    while (g_run) {
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(ls, &rd);
        timeval tv{0, 250000};
        if (select(0, &rd, nullptr, nullptr, &tv) <= 0) continue;
        sockaddr_in peer{};
        int pl = sizeof peer;
        SOCKET c = accept(ls, reinterpret_cast<sockaddr*>(&peer), &pl);
        if (c == INVALID_SOCKET) continue;
        if (!private_peer(peer)) {
            closesocket(c);
            continue;
        }
        // one request at a time is plenty; a search can take a few seconds, so give it its own thread
        std::thread([c] { handle(c); shutdown(c, SD_BOTH); closesocket(c); }).detach();
    }
    closesocket(ls);
    WSACleanup();
}
#endif

} // namespace

int remote_start(RemoteHooks hooks)
{
#ifdef _WIN32
    if (g_run) return g_port;
    g_hooks = std::move(hooks);
    WSADATA wd;
    if (WSAStartup(MAKEWORD(2, 2), &wd) != 0) return 0;
    SOCKET ls = INVALID_SOCKET;
    int port = 0;
    for (int p = 8742; p < 8752 && ls == INVALID_SOCKET; ++p) {
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) break;
        BOOL excl = TRUE;
        setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof excl);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons((u_short)p);
        a.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0 && listen(s, 8) == 0) {
            ls = s;
            port = p;
        } else {
            closesocket(s);
        }
    }
    if (ls == INVALID_SOCKET) { WSACleanup(); return 0; }
    g_port = port;
    {
        std::string ip = lan_ip();
        std::lock_guard<std::mutex> lk(g_addr_mu);
        g_addr = "http://" + (ip.empty() ? std::string("localhost") : ip) + ":" + std::to_string(port);
    }
    g_run = true;
    g_thread = std::thread(serve, ls);
    return port;
#else
    (void)hooks;
    return 0;
#endif
}

void remote_stop()
{
    if (!g_run.exchange(false)) return;
    if (g_thread.joinable()) g_thread.join();
}

int remote_port() { return g_run ? g_port : 0; }

std::string remote_address()
{
    std::lock_guard<std::mutex> lk(g_addr_mu);
    return g_addr;
}

} // namespace vt
