// SPDX-License-Identifier: GPL-3.0-or-later
// nxp.capture v1: request ids, path validation and status around the renderer's
// existing presented-frame PNG writer. Contract in nxrt/mod_nxp.h.
//
// One request is in the renderer at a time (request_screenshot has a single path
// slot); the rest wait in a queue and start when the previous write finishes. The
// sink is always called without the lock held, so it may complete synchronously.
// Ported from EmblemWeave (github.com/XiONDiGiTaL/EmblemWeave, commit 2edf96c, GPL-3.0-or-later) by XiØN; adapted to this runtime.
#include "nxrt/mod_nxp.h"

#include <algorithm>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>

#include "nxrt/log.h"

namespace nxrt::nxmod::nxp {
namespace {

constexpr const char* kTag = "nxmod";
constexpr std::size_t kMaxPathBytes = 4096;
constexpr std::size_t kMaxRemembered = 128;

struct Request {
    uint32_t id = 0;
    std::string path;
};

struct Entry {
    int state = kCapturePending;
    std::string error;
};

std::mutex g_mu;
CaptureSink g_sink;
std::deque<Request> g_waiting;
Request g_current;
bool g_in_flight = false;
std::map<uint32_t, Entry> g_entries;
uint32_t g_next_id = 1;

void pump();

bool ends_with_png(const std::string& path) {
    if (path.size() < 4) return false;
    std::string tail = path.substr(path.size() - 4);
    std::transform(tail.begin(), tail.end(), tail.begin(), [](unsigned char c) { return static_cast<char>(c | 0x20); });
    return tail == ".png";
}

void prune_locked() {
    while (g_entries.size() > kMaxRemembered) {
        auto victim = g_entries.end();
        for (auto it = g_entries.begin(); it != g_entries.end(); ++it) {
            if (it->second.state == kCapturePending) continue;
            victim = it;
            break;
        }
        if (victim == g_entries.end()) return;
        g_entries.erase(victim);
    }
}

void fail_locked(uint32_t id, const char* why) {
    const auto it = g_entries.find(id);
    if (it == g_entries.end()) return;
    it->second.state = kCaptureFailed;
    it->second.error = why;
}

CaptureDone make_done(uint32_t id) {
    return [id](bool ok) {
        {
            std::lock_guard<std::mutex> lk(g_mu);
            const auto it = g_entries.find(id);
            if (it == g_entries.end() || it->second.state != kCapturePending) return;
            it->second.state = ok ? kCaptureWritten : kCaptureFailed;
            if (!ok) it->second.error = "the PNG write failed";
            if (g_in_flight && g_current.id == id) {
                g_in_flight = false;
                g_current = Request{};
            }
            prune_locked();
        }
        pump();   // start the next waiting request; never under the lock
    };
}

// Starts waiting requests until one is accepted by the sink or the queue is empty.
void pump() {
    for (;;) {
        Request next;
        CaptureDone done;
        CaptureSink sink;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            if (!g_sink || g_in_flight || g_waiting.empty()) return;
            next = g_waiting.front();
            g_waiting.pop_front();
            g_current = next;
            g_in_flight = true;
            done = make_done(next.id);
            sink = g_sink;
        }
        if (sink(next.path, done)) return;
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_in_flight || g_current.id != next.id) return;   // the sink already completed it
        g_in_flight = false;
        g_current = Request{};
        fail_locked(next.id, "the host could not queue the capture");
    }
}

uint32_t table_request(const char* utf8_path) { return capture_request(utf8_path); }
int table_status(uint32_t id) { return capture_status(id); }

CaptureTable g_table{};

}  // namespace

bool capture_valid_path(const char* utf8_path) {
    if (!utf8_path || !*utf8_path) return false;
    if (std::strlen(utf8_path) > kMaxPathBytes) return false;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(utf8_path); *p; ++p)
        if (*p < 0x20 || *p == 0x7f) return false;
    if (!ends_with_png(utf8_path)) return false;
    const std::string path(utf8_path);
    std::size_t at = 0;
    while (at <= path.size()) {
        const std::size_t sep = path.find_first_of("/\\", at);
        const std::string part = path.substr(at, sep == std::string::npos ? std::string::npos : sep - at);
        if (part == "..") return false;
        if (sep == std::string::npos) break;
        at = sep + 1;
    }
    return true;
}

void capture_bind(CaptureSink sink) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_sink = std::move(sink);
    }
    pump();
}

void capture_unbind() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_in_flight) fail_locked(g_current.id, "the host stopped capturing");
    for (const Request& r : g_waiting) fail_locked(r.id, "the host stopped capturing");
    g_waiting.clear();
    g_in_flight = false;
    g_current = Request{};
    g_sink = nullptr;
}

const CaptureTable* capture_table() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_sink) return nullptr;
    g_table.size = sizeof(CaptureTable);
    g_table.version = kVersion;
    g_table.request_png = &table_request;
    g_table.status = &table_status;
    return &g_table;
}

uint32_t capture_request(const char* utf8_path) {
    if (!capture_valid_path(utf8_path)) {
        NXLOG_W(kTag, "nxp.capture: path rejected");
        return 0;
    }
    const std::string path(utf8_path);
    uint32_t id = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_sink) return 0;   // no renderer bound: the interface is not advertised
        do {
            id = g_next_id++;
        } while (id == 0 || g_entries.count(id) != 0);
        g_entries[id] = Entry{};
        prune_locked();
        g_waiting.push_back(Request{id, path});
    }
    pump();
    return id;
}

int capture_status(uint32_t id) {
    std::lock_guard<std::mutex> lk(g_mu);
    const auto it = g_entries.find(id);
    return it == g_entries.end() ? kCaptureUnknown : it->second.state;
}

std::string capture_error(uint32_t id) {
    std::lock_guard<std::mutex> lk(g_mu);
    const auto it = g_entries.find(id);
    return it == g_entries.end() ? std::string() : it->second.error;
}

void capture_reset_for_tests() {
    std::lock_guard<std::mutex> lk(g_mu);
    g_sink = nullptr;
    g_waiting.clear();
    g_entries.clear();
    g_in_flight = false;
    g_current = Request{};
    g_next_id = 1;
}

}  // namespace nxrt::nxmod::nxp
