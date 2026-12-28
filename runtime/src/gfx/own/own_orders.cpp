// SPDX-License-Identifier: GPL-3.0-or-later
// The threads that make our pipelines, and what they still have to do (own_orders.h).
#include "own_orders.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "nvn/nvn_pipeline.h"
#include "nxrt/log.h"
#include "own_pipelines.h"
#include "own_vk.h"

namespace nxrt::own {
namespace {
constexpr const char* kTag = "own";

struct Order;
struct Kind {                             // of those with the same shaders and state: whether one of them was made
    enum : uint8_t { New, Begun, Made } at = New;
    Order* first = nullptr;               // Begun: this one
};
struct Order {
    std::function<VkPipeline()> make;
    Kind* kind = nullptr;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    Urgency urgency = Urgency::Rare;
    void* thread = nullptr;               // that makes it now
    bool raised = false;                  // the thread has more priority, as a frame waits for this one or for one that comes after it
    bool made = false;
    bool no_memory = false;               // that is why there is none
};
struct Orders {
    std::mutex mutex;                     // of all but the atomics
    std::condition_variable more;
    std::unordered_map<std::string, std::unique_ptr<Order>> all;   // until they are fetched
    std::deque<Order*> queue;             // not begun
    std::vector<std::thread> threads;
    std::map<std::string, Kind> kinds;    // filled by who orders, so that the threads need no memory
    bool ends = false;
    uint32_t made = 0, rare = 0;          // rare: threads that make what hardly any scene needs
    std::atomic<uint32_t> waiting{0};     // a frame waits for them
    std::atomic<uint64_t> asked{0}, finished{0};
};
Orders& g_orders = *new Orders;           // never destroyed: a thread that still runs in a static destructor would end the process
thread_local Urgency t_urgency = Urgency::Frame;

void work() {
    log_set_thread_name("own-pipelines");
    nvn::be::gpu::set_compile_thread_priority();
    Orders& o = g_orders;
    void* const self = nvn::be::gpu::compile_thread();
    bool boosted = false;
    std::unique_lock lk(o.mutex);
    for (;;) {
        auto next = o.queue.end();
        const auto waits = [&](const Order& w) {   // for what a frame waits for, for the first one of its kind, or for a thread that may do it
            return (w.urgency != Urgency::Frame && o.waiting.load(std::memory_order_relaxed)) || (w.kind && w.kind->at == Kind::Begun) || (w.urgency == Urgency::Rare && o.rare && o.rare + 1 >= o.threads.size());
        };
        o.more.wait(lk, [&] {
            next = o.queue.end();
            for (auto i = o.queue.begin(); i != o.queue.end(); ++i)
                if (!waits(**i) && (next == o.queue.end() || (*i)->urgency > (*next)->urgency)) next = i;
            return o.ends || next != o.queue.end();
        });
        if (o.ends) return;
        if (pipelines_pause()) {          // the file is about to be written
            lk.unlock();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            lk.lock();
            continue;
        }
        Order& mine = **next;             // it stays where it is until it is made
        const bool first = mine.kind && mine.kind->at == Kind::New;
        if (first) *mine.kind = {Kind::Begun, &mine};
        const bool rare = mine.urgency == Urgency::Rare;
        o.rare += rare;
        o.queue.erase(next);
        mine.thread = self;
        mine.raised = mine.urgency == Urgency::Frame;   // else order() does it, once a frame waits. Both with the mutex: neither undoes the other
        if (mine.raised) nvn::be::gpu::boost_compile_thread(self);
        else if (boosted) nvn::be::gpu::set_compile_thread_priority();
        lk.unlock();
        VkPipeline p = VK_NULL_HANDLE;
        (void)short_here();
        try {
            p = mine.make();
        } catch (const std::bad_alloc&) {
            no_memory(VK_ERROR_OUT_OF_HOST_MEMORY);
        } catch (const std::exception& e) {
            NXLOG_W(kTag, "a pipeline could not be made: %s", e.what());
        }
        lk.lock();
        mine.pipeline = p;
        mine.no_memory = short_here() && !p;
        mine.made = true;
        mine.thread = nullptr;
        boosted = mine.raised;
        o.finished.fetch_add(1, std::memory_order_release);
        o.rare -= rare;
        if (first) {
            *mine.kind = {Kind::Made};
            o.more.notify_all();
        }
        ++o.made;
        if (mine.urgency == Urgency::Frame && o.waiting.fetch_sub(1, std::memory_order_release) == 1) o.more.notify_all();
    }
}
}  // namespace

NoThreads no_threads_for_test = NoThreads::None;

bool start_orders(unsigned threads) {
    end_orders();
    Orders& o = g_orders;
    const std::lock_guard lk(o.mutex);
    o.ends = false;
    o.made = 0;
    try {
        while (o.threads.size() < threads) {
            if (no_threads_for_test != NoThreads::None) throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again));
            o.threads.emplace_back(work);
        }
    } catch (const std::system_error& e) {
        if (o.threads.empty()) no_memory(VK_ERROR_OUT_OF_HOST_MEMORY);   // not for good
        NXLOG_W(kTag, "%zu of %u threads for our pipelines (%s)", o.threads.size(), threads, e.what());
    }
    return !o.threads.empty();
}

bool orders_on() {
    const std::lock_guard lk(g_orders.mutex);
    return !g_orders.threads.empty();
}

void end_orders() {
    Orders& o = g_orders;
    std::vector<std::thread> threads;
    {
        const std::lock_guard lk(o.mutex);
        o.ends = true;
        o.queue.clear();
        threads.swap(o.threads);
    }
    o.more.notify_all();
    for (std::thread& t : threads) t.join();
    const std::lock_guard lk(o.mutex);
    for (auto& [key, order] : o.all)
        drop(order->device, order->pipeline);
    o.all.clear();
    o.kinds.clear();
    o.waiting = 0;
}

// None of the threads is free: the most urgent one of those in work, which a frame now waits for too. Else null. With the mutex.
static Order* in_the_way(Orders& o) {
    size_t busy = 0;
    Order* first = nullptr;
    for (auto& [key, order] : o.all) {
        if (!order->thread) continue;
        ++busy;
        if (order->raised) return nullptr;   // that one already is as fast as it can be
        if (!first || order->urgency > first->urgency) first = order.get();
    }
    return busy == o.threads.size() ? first : nullptr;
}

VkPipeline order(VkDevice d, std::string key, std::function<VkPipeline()> make, bool& later, size_t kind, const std::function<VkPipeline()>& ready) {
    Orders& o = g_orders;
    later = false;
    std::unique_lock lk(o.mutex);
    if (o.threads.empty()) {
        lk.unlock();
        return make();
    }
    auto it = o.all.find(key);
    if (it != o.all.end() && it->second->made) {
        const std::unique_ptr<Order> done = std::move(it->second);
        o.all.erase(it);
        it = o.all.end();
        // For lack of memory, and that has been forgotten since (pipelines_again): it is made again.
        if (done->pipeline || !done->no_memory) return done->pipeline;
        if (pipelines_short()) {
            no_memory(VK_ERROR_OUT_OF_HOST_MEMORY);   // short_here: for the thread that asks
            return VK_NULL_HANDLE;
        }
    }
    if (it == o.all.end() && ready && t_urgency >= Urgency::Soon) {
        lk.unlock();
        if (const VkPipeline p = ready()) return p;
        lk.lock();
        if (o.threads.empty()) {          // they ended meanwhile
            lk.unlock();
            return make();
        }
        it = o.all.find(key);             // another thread may have ordered it meanwhile
    }
    const bool fresh = it == o.all.end();
    if (fresh) {
        auto made = std::make_unique<Order>();
        made->make = std::move(make);
        made->device = d;
        made->urgency = std::min(t_urgency, Urgency::Soon);   // Frame: below, where it is counted
        if (kind) made->kind = &o.kinds.try_emplace(key.substr(0, kind)).first->second;
        Order* const mine = made.get();
        it = o.all.emplace(std::move(key), std::move(made)).first;
        try {
            o.queue.push_back(mine);
        } catch (...) {                   // out of memory: nobody would ever make it
            o.all.erase(it);
            throw;
        }
    }
    const Urgency was = std::exchange(it->second->urgency, std::max(it->second->urgency, t_urgency));
    const bool may_begin = fresh || t_urgency > was;   // a thread that does not begin those of less urgency sleeps until now
    if (!OrderAhead::on()) {
        if (was != Urgency::Frame) {
            o.waiting.fetch_add(1, std::memory_order_relaxed);
            const Order& mine = *it->second;
            Order* now = mine.thread ? it->second.get() : mine.kind ? mine.kind->first : nullptr;
            if (!now || !now->thread) now = in_the_way(o);
            if (now && now->thread && !std::exchange(now->raised, true)) nvn::be::gpu::boost_compile_thread(now->thread);
        }
        o.asked.fetch_add(1, std::memory_order_relaxed);
    }
    later = true;
    lk.unlock();
    if (may_begin) o.more.notify_one();
    return VK_NULL_HANDLE;
}

bool orders_waiting() { return g_orders.waiting.load(std::memory_order_acquire) != 0; }
uint64_t orders_made() { return g_orders.finished.load(std::memory_order_acquire); }
uint64_t orders_asked() { return g_orders.asked.load(std::memory_order_relaxed); }
void orders_look() { g_orders.finished.fetch_add(1, std::memory_order_release); }
void orders_rest() {
    Orders& o = g_orders;
    const std::lock_guard lk(o.mutex);
    for (auto& [key, order] : o.all)
        if (!order->made && order->urgency == Urgency::Frame) {
            order->urgency = Urgency::Soon;
            o.waiting.fetch_sub(1, std::memory_order_release);
        }
    o.more.notify_all();
    orders_look();
}
OrderCounts order_counts() {
    Orders& o = g_orders;
    const std::lock_guard lk(o.mutex);
    OrderCounts n;
    n.made = o.made;
    for (const auto& [key, order] : o.all) n.open += !order->made;
    return n;
}

OrderAhead::OrderAhead(Urgency urgency) : before_(std::exchange(t_urgency, urgency)) {}
OrderAhead::~OrderAhead() { t_urgency = before_; }
bool OrderAhead::on() { return t_urgency != Urgency::Frame; }
Urgency OrderAhead::urgency() { return t_urgency; }
}  // namespace nxrt::own
