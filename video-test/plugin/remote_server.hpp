// remote_server.hpp -- the ViceTube queue page: a tiny web server on your home
// network (port 8742). Open it on your real phone or PC to search YouTube,
// build a queue and control the TV. Only answers devices on the home network.
#pragma once

#include <functional>
#include <string>

namespace vt {

struct RemoteHooks {
    // Runs a YouTube search, returns a JSON array of {"id","title","channel","dur"}.
    std::function<std::string(const std::string& q)> search;
    // A command from the page (already checked): returns a JSON reply.
    // cmd: "add" "playnow" "remove" "up" "down" "skip" "pause" "resume" "stop" "clear"
    std::function<std::string(const std::string& cmd, const std::string& body)> command;
    // The state the page shows: {"now":..,"state":"..","queue":[..]}
    std::function<std::string()> state;
    std::function<void(const std::string&)> log;
};

// Starts the server thread. Returns the port used (0 = could not start).
int remote_start(RemoteHooks hooks);
void remote_stop();
// "http://192.168.x.x:8742" (the PC's address on the home network), or "" if unknown.
std::string remote_address();
// The port the page is on, 0 if it isn't running.
int remote_port();

} // namespace vt
