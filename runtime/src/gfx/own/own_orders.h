// SPDX-License-Identifier: GPL-3.0-or-later
// Pipelines that are made by threads of ours, so that nobody who draws waits for the driver. Who needs one asks for it in each frame until it is
// there, and a frame that lacks one is not shown: the game's picture is up meanwhile (Renderer::waits).
#pragma once
#include <volk.h>

#include <cstdint>
#include <functional>
#include <string>

namespace nxrt::own {

// From here to end_orders pipelines are made by `threads` threads. False: there is not one. Without it each is made where it is asked for.
bool start_orders(unsigned threads);
bool orders_on();                         // threads make them
// None is begun any more, the ones in work are waited for, and what nobody has fetched goes. Before anything that `make` uses goes.
void end_orders();

// The pipeline `key` stands for, made by `make` on another thread. later: it is not ready, ask again. Else it is the caller's, and null means that it
// failed. make may throw. kind: so many characters of the key say what shaders and state it has, without the vertex formats. The first one of a kind is
// made alone: the next ones cost the driver little then, and at the same time each would cost as much. 0: it is a kind of its own, or the driver is not like
// that (formats_come_free). ready: asked once on this thread before it is ordered, if something on the screen needs it. Makes it only if that takes no time
// (ready_pipeline), else null.
VkPipeline order(VkDevice d, std::string key, std::function<VkPipeline()> make, bool& later, size_t kind = 0, const std::function<VkPipeline()>& ready = {});

enum class NoThreads { None, Orders, All };
extern NoThreads no_threads_for_test;     // Orders: start_orders gets none. All: nor does the start of our renderer
bool orders_waiting();                    // a frame asked for one that is still not made
uint64_t orders_asked();                  // how often a frame was told "later" so far
// A scene is about to be tried although a frame waits for some: it asks for all it needs, also where it had an answer before (orders_made).
void orders_look();
// It lacked none of them, so nothing on the screen waits for those that are open: they are made as Soon ones, until a frame asks again.
void orders_rest();
struct OrderCounts {
    uint32_t made = 0, open = 0;          // since start_orders; not made yet
};
OrderCounts order_counts();
uint64_t orders_made();                   // goes up with each one made. As long as it stays the same, asking again for something gives the same answer

// In this order they are made, and while a frame waits for one nothing else is begun: several at a time cost the driver up to twice as long each. Rare: hardly any scene needs it, and with several threads one of them stays free of these. Soon: something else stands in for
// it on the screen. Frame: a frame waits for it.
enum class Urgency : uint8_t { Rare, Usual, Soon, Frame };

// While it lives this thread asks in advance: no frame waits for it.
class OrderAhead {
public:
    explicit OrderAhead(Urgency urgency = Urgency::Usual);
    ~OrderAhead();
    OrderAhead(const OrderAhead&) = delete;
    OrderAhead& operator=(const OrderAhead&) = delete;
    static bool on();
    static Urgency urgency();             // of what this thread asks for

private:
    Urgency before_;
};
}  // namespace nxrt::own
