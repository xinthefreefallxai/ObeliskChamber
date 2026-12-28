// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] own_step_log: which steps the game builds its pictures from, and when that changes.
//
// The game plans every picture anew: a list of steps (render graph passes) that runs from the first to the last one. Which steps are in it depends on the place and on its
// settings, and nothing else says it. Before ours can take the place of the plan it has to be known which plans there are, so this names every plan once, says when
// another one comes and counts. A picture that goes on as the last one costs reading the list and nothing else.
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <string>
#include <vector>

#include "ObeliskChamber_own_graph.h"

namespace nxrt::games::ObeliskChamber::own_steps {
using own_read::Addr;
using own_read::kMain;

enum class Scene : uint8_t { None, Drawn, Held };   // no 3D scene; one; the picture of the last one, which a menu keeps
// What the game says about a picture as a whole. mirrors: the size of the reflections (0 a quarter to 3 full, per side).
struct Marks {
    Scene scene = Scene::None;
    bool upscaler = false, depth_first = false, earlier = false, first = false, people_first = false, sun = false, people_sun = false;
    uint8_t kind = 0;                        // the kind of view (5: talks and the character maker, 7: cutscenes)
    int32_t mirrors = 0;
    bool operator==(const Marks&) const = default;
};
struct Step {
    uint32_t pass = 0, part = 0;             // from main. part: which one of several with the same pass
    bool operator==(const Step&) const = default;
};
struct Picture {
    Marks marks;
    Addr place = 0;                          // the settings of its scene: another scene, another address
    uint32_t resources = 0;                  // images and buffers that the plan makes
    size_t count = 0;
    std::array<Step, own_graph::kMostPasses> steps;
    bool same_steps(const std::vector<Step>& o) const { return o.size() == count && std::equal(o.begin(), o.end(), steps.begin()); }
};


// The plan as it stands when it begins to run. argument: what the game gives to every step, 0 without a scene. False: it could not be read.
inline bool read(Addr graph, Addr argument, Picture& out) {
    own_read::Reader r;
    const Addr nodes = r.ptr(graph, 48), nodes_end = r.ptr(graph, 56), list = r.ptr(graph, 72), list_end = r.ptr(graph, 80);
    if (!r.ok || nodes_end < nodes || (nodes_end - nodes) % 8 || nodes_end - nodes > own_graph::kMostPasses * 8 || list_end < list) return false;
    out.count = 0;
    out.resources = static_cast<uint32_t>((list_end - list) / 16);
    out.marks = {};
    out.place = 0;
    for (Addr at = nodes; at < nodes_end; at += 8) {
        const Addr node = r.ptr(at, 0);
        if (!(r.get<uint8_t>(node, 84) & 1) && r.ok) continue;   // switched off
        Step s = {own_graph::offset(r.ptr(r.ptr(node, 0), 24))};
        if (!r.ok || !s.pass) return false;
        if (s.pass == own_graph::code(Own::TaskPrimitive)) s.part = static_cast<uint32_t>(own_graph::shapes_group(node));
        else if (s.pass == own_graph::code(Own::TaskEffect)) s.part = own_graph::closure_body(node, s.pass);
        out.steps[out.count++] = s;
    }
    if (!argument) return true;
    Marks& m = out.marks;
    const auto flags = r.get<std::array<uint8_t, 11>>(argument, 116);
    m.scene = flags[9] & 1 ? Scene::Held : Scene::Drawn;
    m.upscaler = !(flags[0] & 1);
    m.depth_first = flags[1] & 1;
    m.earlier = flags[3] & 1;
    m.first = flags[4] & 1;
    m.people_first = flags[5] & 1;
    m.sun = flags[7] & 1;
    m.people_sun = flags[8] & 1;
    m.mirrors = r.get<int32_t>(argument, 112);
    m.kind = static_cast<uint8_t>(r.get<uint32_t>(kMain, own_addresses().kViewKind));
    out.place = r.ptr(argument, 0);
    return r.ok;
}

inline std::string name(const Step& s) {
    char text[32];
    std::string n;
    if (own_graph::name_index(s.pass) < std::size(own_graph::kPassNames)) {
        n = own_graph::pass_name(s.pass);
    } else {
        std::snprintf(text, sizeof text, "main+0x%x", s.pass);
        n = text;
    }
    if (s.pass == own_graph::code(Own::TaskPrimitive)) std::snprintf(text, sizeof text, " %d", static_cast<int32_t>(s.part));
    else if (s.pass == own_graph::code(Own::TaskEffect)) std::snprintf(text, sizeof text, " %x", s.part);
    else return n;
    return n + text;
}

// say(text): one line for the log. Not for several threads at a time.
class Log {
public:
    static constexpr size_t kMostPlans = 200, kLine = 900;
    static constexpr uint32_t kSumEvery = 3600, kWindow = 600, kMostChanges = 30;   // in pictures: how often the sums come; at most so many lines of changes in a window
    static constexpr uint32_t kLongSoft = 300;   // the menus seen so far hold their picture after 12 to 90

    template<class Say> void add(const Picture& p, Say say) {
        ++pictures_;
        if (pictures_ % kWindow == 0) {
            if (untold_) line(say, "steps: %u more changes in %u pictures", untold_, kWindow);
            told_ = untold_ = 0;
        }
        const bool goes_on = now_ < plans_.size() && p.same_steps(plans_[now_].steps);
        if (!goes_on || !(p.marks == marks_) || p.place != place_) change(p, goes_on, say);
        if (now_ < plans_.size()) ++plans_[now_].pictures;
        else ++others_;
        if (!goes_on) softens_ = std::any_of(p.steps.begin(), p.steps.begin() + static_cast<ptrdiff_t>(p.count), [](const Step& s) { return s.pass == own_graph::code(Own::TaskGaussianBlur); });
        soften(p.marks.scene, say);
        resources_ = std::max(resources_, p.resources);
        if (pictures_ % kSumEvery == 0) sum(say);
    }
    template<class Say> void unreadable(Say say) {
        ++pictures_;
        if (const uint32_t n = ++unread_; n == 1 || n % kSumEvery == 0) line(say, "steps: a plan could not be read (%u times)", n);
    }
    // How often each plan was used, and each step that is not in every picture of a scene.
    template<class Say> void sum(Say say) {
        std::vector<std::pair<Step, uint64_t>> times;
        std::string plans, steps;
        uint64_t scenes = 0;
        for (size_t i = 0; i < plans_.size(); ++i) {
            const Plan& p = plans_[i];
            plans += (i ? ", " : "") + std::to_string(i + 1) + ": " + std::to_string(p.pictures);
            if (p.scene != Scene::Drawn) continue;
            scenes += p.pictures;
            for (size_t k = 0; k < p.steps.size(); ++k) {
                if (std::find(p.steps.begin(), p.steps.begin() + static_cast<ptrdiff_t>(k), p.steps[k]) != p.steps.begin() + static_cast<ptrdiff_t>(k)) continue;
                const auto t = std::find_if(times.begin(), times.end(), [&](const auto& x) { return x.first == p.steps[k]; });
                if (t == times.end()) times.push_back({p.steps[k], p.pictures});
                else t->second += p.pictures;
            }
        }
        line(say, "steps: %u pictures so far, %u not readable, %u of plans past the first %zu, at most %u images and buffers in one", pictures_, unread_, others_, kMostPlans, resources_);
        list(say, "steps: pictures of each plan: ", plans);
        std::sort(times.begin(), times.end(), [](const auto& a, const auto& b) { return a.second < b.second; });
        for (const auto& [step, n] : times)
            if (n < scenes) steps += (steps.empty() ? "" : ", ") + name(step) + ": " + std::to_string(n);
        if (softened_) line(say, "steps: %u times the whole scene was softened, as behind a menu: %u times it was held then, %u pictures of a scene were drawn meanwhile, at most %u in one time", softened_, held_,
                            soft_pictures_, longest_soft_);
        if (!steps.empty()) list(say, "steps: of " + std::to_string(scenes) + " pictures with a scene, these are in some only: ", steps);
    }

private:
    struct Plan {
        std::vector<Step> steps;
        Scene scene;
        uint64_t pictures = 0;
    };
    template<class Say, class... A> static void line(Say& say, const char* format, A... a) {
        char text[400];
        std::snprintf(text, sizeof text, format, a...);
        say(std::string(text));
    }
    // A long list in several lines, cut between two entries.
    template<class Say> static void list(Say& say, const std::string& head, const std::string& all) {
        for (size_t from = 0; from < all.size();) {
            size_t to = all.size();
            if (to - from > kLine) to = all.rfind(", ", from + kLine) + 2;   // an entry is far shorter than a line
            say(head + all.substr(from, to - from));
            from = to;
        }
    }
    // Behind a menu the game softens its scene, and after a while it holds the picture and draws no scene until the menu closes. The held picture is made by the step
    // that softens: when that does not run, nothing fails, but the game goes on drawing a whole scene behind every menu.
    template<class Say> void soften(Scene scene, Say& say) {
        if (scene == Scene::Drawn && softens_) {
            softened_ += !soft_;
            ++soft_pictures_;
            longest_soft_ = std::max(longest_soft_, ++soft_);
            if (soft_ == kLongSoft) line(say, "steps: the whole scene has been softened for %u pictures and is still drawn: no picture of it is held", soft_);
            return;
        }
        if (!soft_) return;
        held_ += scene == Scene::Held;
        line(say, "steps: the whole scene was softened for %u pictures, then %s", soft_, scene == Scene::Held ? "its picture was held" : "no more; none was held");
        soft_ = 0;
    }
    template<class Say> void change(const Picture& p, bool goes_on, Say& say) {
        const size_t before = now_;
        bool made = false;
        if (!goes_on) {
            now_ = static_cast<size_t>(std::find_if(plans_.begin(), plans_.end(), [&](const Plan& x) { return p.same_steps(x.steps); }) - plans_.begin());
            if (now_ == plans_.size() && now_ < kMostPlans) {
                plans_.push_back({{p.steps.begin(), p.steps.begin() + static_cast<ptrdiff_t>(p.count)}, p.marks.scene});
                made = true;
            }
        }
        marks_ = p.marks;
        place_ = p.place;
        if (!made && ++told_ > kMostChanges) { ++untold_; return; }   // a new plan is always told: there are not many
        const Marks& m = p.marks;
        size_t place = 0;
        if (p.place) {
            const auto at = std::find(places_.begin(), places_.end(), p.place);
            place = static_cast<size_t>(at - places_.begin()) + 1;
            if (at == places_.end() && places_.size() < kMostPlans) places_.push_back(p.place);
        }
        std::string text = "steps: picture " + std::to_string(pictures_) + ": plan " + (now_ < plans_.size() ? std::to_string(now_ + 1) : "?") + (made ? " (new)" : "");
        text += ", " + std::to_string(p.count) + " steps, " + std::to_string(p.resources) + " images and buffers, ";
        text += m.scene == Scene::None ? "no scene" : m.scene == Scene::Held ? "held picture" : "scene";
        if (m.scene != Scene::None) {
            text += ", settings " + std::to_string(place) + ", kind " + std::to_string(m.kind) + ", mirrors " + std::to_string(m.mirrors);
            if (m.first) text += ", first picture";
            if (!m.earlier) text += ", nothing earlier to use";
            if (m.people_first) text += ", people before the light";
            if (!m.upscaler) text += ", no upscaler";
            if (!m.depth_first) text += ", no depth pass";
            if (!m.sun) text += ", no sun map";
            if (!m.people_sun) text += ", no sun map of people";
        }
        say(text);
        if (!made) return;
        std::string all;
        if (before < plans_.size() && before != now_) {
            const auto missing = [&](const std::vector<Step>& of, std::vector<Step> in) {   // steps of the one that the other does not have, or not as often
                std::string out;
                for (const Step& s : of) {
                    const auto at = std::find(in.begin(), in.end(), s);
                    if (at != in.end()) { in.erase(at); continue; }
                    out += (out.empty() ? "" : ", ") + name(s);
                }
                return out;
            };
            const std::string more = missing(plans_[now_].steps, plans_[before].steps), less = missing(plans_[before].steps, plans_[now_].steps);
            const std::string head = "steps: plan " + std::to_string(now_ + 1) + " against plan " + std::to_string(before + 1);
            if (!more.empty()) list(say, head + ", more: ", more);
            if (!less.empty()) list(say, head + ", less: ", less);
            if (more.empty() && less.empty()) say(head + ": the same steps in another order");
        }
        for (const Step& s : plans_[now_].steps) all += (all.empty() ? "" : ", ") + name(s);
        list(say, "steps: plan " + std::to_string(now_ + 1) + ": ", all);
    }

    std::vector<Plan> plans_;
    std::vector<Addr> places_;
    size_t now_ = kMostPlans + 1;            // the last picture's plan. Past the end: none, or one that is not kept
    Marks marks_;
    Addr place_ = 0;
    uint32_t pictures_ = 0, unread_ = 0, others_ = 0, resources_ = 0, told_ = 0, untold_ = 0;
    bool softens_ = false;                   // the last plan has the step
    uint32_t soft_ = 0, softened_ = 0, held_ = 0, soft_pictures_ = 0, longest_soft_ = 0;
};

}  // namespace nxrt::games::ObeliskChamber::own_steps
