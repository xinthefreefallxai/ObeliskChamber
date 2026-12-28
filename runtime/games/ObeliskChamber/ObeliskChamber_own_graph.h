// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] own_renderer: what one run of the game's render graph draws, and whether our picture may take the place of its scene.
//
// Nothing here goes by where a pass stands, how many there are or which graph it is. A graph says itself which of its images and buffers a pass uses:
// each pass's node lists what it makes and what it uses, the graph has a table of them with the first and last pass that needs each, and the node holds
// pointers to the ones that the pass was given. So for any graph this follows what the scene's passes make, and finds who else uses it. When that is a
// pass we do not know to be harmless, or one whose lists cannot be read whole, the game has a use for its scene that we cannot serve, and it is drawn.
//
// What is said about a kind of pass below was read in its code, all branches of it, not seen in one place of the game.
#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>

#include "ObeliskChamber_own_reader.h"

namespace nxrt::games::ObeliskChamber::own_graph {
using own_read::Addr;
using own_read::kMain;

enum class Kind : uint8_t {
    Other,      // anything else, known or not: it always runs. If it uses what the scene makes, the scene has to be the game's
    Scene,      // makes the 3D scene and nothing else. Its commands may be left out
    Draws,      // the same, and it need not even be called: it binds, sorts and draws, and writes no object that another pass, a later frame or a reader
                // of ours uses. (own::PassHabit is the alarm if that is wrong)
    Into,       // draws over the scene's picture or measures it. It always runs. Where it uses what the scene makes, what it makes belongs to the scene too
    Sync,       // uses a fence and no image. Its node has no closure, so what follows its few fields is not its own
};
struct PassKind {
    Own::Pass pass;
    Kind kind;
    uint32_t Own::*body = nullptr;                       // Closure for a shared method. Null matches all remaining cases.
};
// Keep the clears, the particle update and the blur that a menu may carry into a later frame.
// This is about running a pass only. What sets a pass up while the graph is built (SetupSkyPass, SetupFogPass, SetupHeightFogPass and all the others) must
// always run, and a node and its switch (bit 0 of byte 84) must stay as the game made them: our readers find by the nodes whether there is a sky, a fog, a
// height fog, bloom, an exposure and a colour table (_own_effects.cpp), characters in each pass (_own_characters.cpp), the sun's shadows (_own_sun.h) and the
// boxes of light (_own_surroundings.cpp), and copy settings out of them. A node that is missing or off switches that part of our picture off.
inline constexpr PassKind kPassKinds[] = {
    {Own::TaskLightCulling, Kind::Scene},  // the lights' culling. It also writes where the lamps' grid lies,
                                                                                                         // near plane, slices and counts, for who draws after it. Nobody has
                                                                                                         // read yet that no cursor, bar or 2D effect on our picture binds that,
                                                                                                         // so it is always called; what it takes is next to nothing
    {Own::TaskShadow, Kind::Draws}, {Own::SetupMainShadowPassInput, Kind::Scene}, {Own::SetupMainShadowPassInput2, Kind::Scene}, {Own::TaskLocalShadow, Kind::Scene},  // shadows
    {Own::TaskCharaShadow, Kind::Draws}, {Own::TaskCharaSelfShadow, Kind::Draws},
    {Own::TaskDepth, Kind::Scene},  // depth. Our reader is called in it
    {Own::TaskGBuffer, Kind::Draws}, {Own::TaskEffectDecal, Kind::Scene}, {Own::TaskDecal, Kind::Draws},  // surfaces, decals
    {Own::TaskSSAO, Kind::Draws}, {Own::TaskContactShadow, Kind::Scene}, {Own::TaskCapsuleAO, Kind::Draws},  // occlusion, contact shadows
    {Own::TaskDeferredLit, Kind::Draws}, {Own::TaskExposure_Comp, Kind::Scene},  // light, exposure put on
    {Own::TaskSkyComp, Kind::Scene}, {Own::TaskSkyBlur, Kind::Draws}, {Own::TaskFog, Kind::Scene}, {Own::TaskHeightFog, Kind::Scene}, {Own::TaskMeshFog, Kind::Draws},  // sky and fog
    {Own::TaskCharaSceneBuffers, Kind::Scene}, {Own::TaskCharaDepth, Kind::Draws}, {Own::TaskCharacter, Kind::Draws}, {Own::TaskCharaOutline, Kind::Draws}, {Own::TaskCharaMask, Kind::Scene},  // characters
    {Own::TaskPostCharaOutline, Kind::Scene}, {Own::TaskCharaTransparent, Kind::Draws}, {Own::TaskPostCharaRimlight, Kind::Scene}, {Own::TaskCharaDiffusion, Kind::Scene}, {Own::TaskCharaSilhouette, Kind::Scene},
    {Own::TaskForward_Depth, Kind::Draws}, {Own::TaskSSR, Kind::Scene}, {Own::TaskForward_Base, Kind::Scene}, {Own::SetupForwardPassInput, Kind::Scene},  // see-through things; reflections and the forward pass keep a history
    // Only two closures just draw. The other users of this method fill constants.
    // The decal pass refreshes the depth copy first and the particle update runs separately.
    {Own::TaskEffect, Kind::Draws, &Own::kEffectFirst}, {Own::TaskEffect, Kind::Draws, &Own::kEffectSecond}, {Own::TaskEffect, Kind::Scene},
    {Own::TaskEffect_PreSetupPass, Kind::Scene}, {Own::TaskModelEffect, Kind::Scene}, {Own::TaskEffect_CompOffscreen, Kind::Scene},
    {Own::TaskMirage, Kind::Scene}, {Own::TaskDiffusion, Kind::Scene}, {Own::TaskMotionBlur, Kind::Scene}, {Own::TaskTimeSlip, Kind::Scene}, {Own::TaskRadialBlur, Kind::Scene},  // effects on the picture
    {Own::TaskPainting, Kind::Scene}, {Own::TaskLensFlareSystem, Kind::Scene},
    {Own::TaskSightMapRender, Kind::Scene},  // hidden ground
    {Own::TaskDoF_CalcCoC, Kind::Scene}, {Own::TaskDoFTemporalFilter, Kind::Scene}, {Own::TaskDoF_Composite, Kind::Scene},  // focus (it sets the picture size of the passes after it)
    {Own::TaskBloom_Generate, Kind::Draws}, {Own::TaskBloom_Composite, Kind::Scene},  // bloom
    {Own::TaskGradationFilter, Kind::Scene}, {Own::TaskColorGrading_BuildLut, Kind::Scene}, {Own::TaskColorGrading_Apply, Kind::Scene},  // colour
    {Own::TaskDLSS, Kind::Scene}, {Own::SetupDepthUpscalePassInput, Kind::Scene}, {Own::Task3DFinal, Kind::Scene}, {Own::TaskSharpness, Kind::Scene},  // the upscaler, the depth in its size for the focus and the next two; the tone curve, sharpening
    {Own::Task3DUI, Kind::Into}, {Own::TaskPrimitive, Kind::Into}, {Own::TaskEffect2D, Kind::Into},  // 3D user interface, shapes, 2D effects (in the scene or in the 2D layer)
    // The map mask adds objects with a special material against the scene depth. In six battles none had it,
    // so this pass alone need not keep the game's scene. map_people checks for exceptions.
    {Own::TaskObjectRender, Kind::Into},
    {Own::TaskExposure_SpotLighting, Kind::Into}, {Own::TaskExposure_Calc, Kind::Into},  // exposure: it goes on from frame to frame. Ours has its own
    {Own::FenceSyncPassNode, Kind::Sync}, {Own::WaitSyncPassNode, Kind::Sync},
};
inline uint32_t code(Own::Pass pass) { return own_addresses().pass[pass]; }

struct PassName { const char* name; };
inline constexpr PassName kPassNames[] = {
#define OC_PASS(symbol, name, old_pc, new_pc) {name},
#include "ObeliskChamber_graphpasses.inc"
#undef OC_PASS
};
// The index in kPassNames, its size for a pass that nobody has looked at yet.
inline size_t name_index(uint32_t pass, const Own& t = own_addresses()) {
    const auto& codes = t.pass;
    return static_cast<size_t>(std::find(std::begin(codes), std::end(codes), pass) - std::begin(codes));
}
inline const char* pass_name(uint32_t pass) {
    const size_t i = name_index(pass);
    return i < std::size(kPassNames) ? kPassNames[i].name : "a pass that is not known";
}

// A pass's inputs lie in its node from kFirstInput on, then its outputs, then the 32 bytes and the pointer of its closure. The code of every pass begins
// alike: its sixth instruction (add x10, x0, #offset) says where the outputs begin, its eighth (ldr x0, [x0, #offset]) where the closure's pointer is.
// The gap between the outputs and the closure is never cleared and often holds a pointer from another frame, so nothing is read past the inputs.
inline constexpr uint64_t kFirstInput = 88, kClosure = 32, kFindsOutputs = 20, kLoadsClosure = 28, kFarthest = 0x800;
inline constexpr uint64_t kMakes = 32, kUses = 56;   // the node's lists: begin and end of an array of pointers
inline constexpr size_t kMostPasses = 192, kMostResources = 512, kMostUses = 512;

// The index in kPassKinds, its size for Kind::Other. body: called only for an address that several passes share.
template<class Body> size_t kind_index(uint32_t pass, Body body, const Own& t = own_addresses()) {
    size_t i = 0;
    for (uint32_t b = 0; i < std::size(kPassKinds); ++i) {
        const PassKind& p = kPassKinds[i];
        if (t.pass[p.pass] != pass) continue;
        if (!p.body) break;
        if (!b) b = body();
        if (t.*p.body == b) break;
    }
    return i;
}
// Without the closure's code: passes at one address differ in Scene and Draws only.
inline Kind kind_of(uint32_t pass, const Own& t = own_addresses()) {
    const size_t k = kind_index(pass, [] { return 1u; }, t);
    return k < std::size(kPassKinds) ? kPassKinds[k].kind : Kind::Other;
}
inline uint32_t offset(Addr code) { return code > kMain && code - kMain <= UINT32_MAX ? static_cast<uint32_t>(code - kMain) : 0; }   // 0: not the game's code

// Where in a node of this pass the pointer to its closure lies. 0: its code does not begin as we know it.
inline uint64_t closure_at(own_read::Reader& r, uint32_t pass) {
    const uint32_t load = r.get<uint32_t>(kMain + pass, kLoadsClosure);
    const uint64_t at = uint64_t{load >> 10 & 0xfff} * 8;
    return r.ok && (load & 0xffc003ff) == 0xf9400000 && at >= kFirstInput + kClosure && at <= kFarthest ? at : 0;
}
// The code that a node's closure calls, from main. 1: not found.
inline uint32_t closure_body(Addr node, uint32_t pass) {
    own_read::Reader r;
    const uint64_t at = closure_at(r, pass);
    const uint32_t body = at ? offset(r.ptr(r.ptr(r.ptr(node, at), 0), 0x30)) : 0;
    return r.ok && body ? body : 1;
}

// The shapes come in groups, one pass for each. The first two lie under the cursors and what is in the air, the next one over both.
inline constexpr int32_t kFirstOver = 2;
inline int32_t shapes_group(Addr node, const Own& t = own_addresses()) {     // -1: not found
    own_read::Reader r;
    const uint64_t at = closure_at(r, t.pass[Own::TaskPrimitive]);
    const int32_t group = at ? r.get<int32_t>(r.ptr(node, at), 8) : -1;
    return r.ok ? group : -1;
}

// How many things the map mask is about to draw. Everything visible stands in one list: rows in pieces of 256, and pointers to more rows. A row belongs to one
// look and may be switched off. -1: cannot be read.
inline int32_t map_people(Addr node, const Own& t = own_addresses()) {
    constexpr uint64_t kRow = 80, kPiece = 24, kLook = 60, kState = 64;
    constexpr uint32_t kInPiece = 256, kMostRows = 65536;
    own_read::Reader r;
    const uint64_t at = closure_at(r, t.pass[Own::TaskObjectRender]);
    if (!at) return -1;
    const Addr list = r.ptr(r.ptr(r.ptr(node, at), 8), 40), more = r.ptr(list, 24), end = r.ptr(list, 32);
    const uint32_t look = r.get<uint32_t>(node, kFirstInput + 24), count = r.get<uint32_t>(list, 72);
    if (!r.ok || count > kMostRows || (end - more) % 8 || end - more > kMostRows * 8) return -1;
    int32_t n = 0;
    const auto look_at = [&](Addr row) { n += r.get<uint32_t>(row, kLook) == look && !(r.get<uint8_t>(row, kState) & 0x10); };
    const Addr pieces = count ? r.ptr(r.ptr(list, 0), 0) : 0;
    for (uint32_t i = 0; i < count && r.ok; ++i) look_at(r.ptr(pieces, i / kInPiece * kPiece) + i % kInPiece * kRow);
    for (Addr p = more; p < end && r.ok; p += 8) look_at(r.ptr(p, 0));
    return r.ok ? n : -1;
}

struct Plan {
    enum class Why : uint8_t {
        Ours,          // nothing speaks against it
        // Against our picture (it may not go in, and the scene may not go):
        NoScene,       // no 3D scene, or no place for a picture of it: nothing to do
        NotReadable,
        NotFollowed,   // what the pass uses could not be read whole: it may work on the finished picture, and no change in it would be seen
        Views,         // more than one view in one graph: we have the scene of one
        AfterFinished, // the pass comes between the finished picture and the place for ours
        HiddenGround,  // it hides ground, and ours does not
        // Against leaving out the scene:
        Used,          // the pass uses what the scene makes
        UsesNothing,   // it makes the scene, and seems to use nothing: what else does is not known
        // Found while it runs:
        Changed,
    };
    bool may_cover = false;                  // a pass that hides ground is switched off, and could still be switched on
    bool several_covers = false;             // more than one enabled, even if some other test also rejects the graph
    // Two questions with an answer each: may our picture take the place of the finished one, and does nobody else need the game's scene?
    Why picture = Why::NotReadable, scene = Why::Ours;
    uint32_t after = 0, user = 0;            // the pass that speaks against each
    uint32_t views = 0;                      // depth passes that run
    bool held = false;                       // with NoScene: it shows the picture that the game kept of its last scene, and hides no ground on it
    Addr hidden = 0;                         // the node of the pass that hides ground, when one runs and only one
    Addr depth = 0;                          // the node of the last depth pass that runs
    std::array<uint64_t, 2> seen = {};       // bits: the passes that run, by their index in kPassNames
    std::array<uint32_t, 4> unknown = {};    // and the first of those that are not there
    bool replaces() const { return picture == Why::Ours; }
    bool leaves_out() const { return replaces() && scene == Why::Ours; }
    void keep_hidden() {
        held = false;
        picture = Why::HiddenGround;
        after = code(Own::TaskSightMapRender);
    }
    // Ours hides the same ground in this frame, if drawing it succeeds. The game's scene is drawn all the same: it is what is shown when it does not.
    void covered() {
        if (picture != Why::HiddenGround || !hidden) return;
        picture = Why::Ours;
        after = 0;
        if (scene != Why::Ours) return;
        scene = Why::Used;
        user = code(Own::TaskSightMapRender);
    }
    // f(why, pass) for each thing that speaks against ours. only_one: no other view in this frame. leave_out: the game's scene is to go too.
    template<class F> void reasons(bool only_one, bool leave_out, F f) const {
        if (!only_one && picture != Why::Views) f(Why::Views, 0u);
        if (picture != Why::Ours) f(picture, after);
        if (leave_out && scene != Why::Ours && picture != Why::NoScene && picture != Why::NotReadable) f(scene, user);
    }
};
static_assert(std::size(kPassNames) <= 128);

// What plan() found in a graph, to be compared with what runs. Large: made once for a thread that needs it.
class Look {
public:
    struct Step { Addr node = 0; uint32_t pass = 0; uint64_t uses = 0; bool in_scene = false; };   // pass 0: switched off. in_scene: uses what the scene makes
    size_t passes() const { return count_; }
    bool runs(size_t n) const { return n < count_ && steps_[n].pass; }
    bool in_scene(size_t n) const { return runs(n) && steps_[n].in_scene; }   // of Kind::Into: whether it draws there, and not into the 2D layer
    // A run that is over after this many passes went to its end. Any other one was given up on the way.
    bool complete(size_t next) const { return next == count_; }
    // The n-th pass is about to be called: whether it is the one that was looked at, and uses the same.
    bool same(size_t n, Addr node, uint32_t pass, const Own& t = own_addresses()) {
        if (!runs(n) || steps_[n].node != node || steps_[n].pass != pass) return false;
        const Kind kind = kind_of(pass, t);
        if (kind == Kind::Sync) return true;
        uint64_t sum = kNothing;
        const bool whole = follow(node, pass, static_cast<int32_t>(n), [&](Entry& e) { sum = mix(sum, e.at); });
        return whole && sum == steps_[n].uses;   // what cannot be read is not the same
    }

private:
    friend Plan plan(Addr graph, Look& look);
    // An image or buffer. made: by the scene. shown: a pass that writes the finished picture has it.
    // from: the pass it was first seen at (0 for what the graph's table has). A pass before that can hold a pointer to a thing that only a later one
    // lists: that is not counted when the graph is looked at, so it must not count when the pass runs.
    struct Entry { Addr at = 0; int32_t first = 0, last = 0, from = 0; bool made = false, shown = false; };
    static constexpr size_t kSize = kMostResources * 4, kFull = kSize / 2;
    static constexpr uint64_t kNothing = 0xcbf29ce484222325;
    static uint64_t mix(uint64_t sum, uint64_t v) { return (sum ^ v) * 0x100000001b3 | 1; }
    static size_t slot(Addr a) { return static_cast<size_t>((a >> 4) ^ (a >> 13) ^ (a >> 22)) & (kSize - 1); }

    void clear() { table_.fill({}); used_ = 0; count_ = 0; }
    bool add(Addr at, int32_t first, int32_t last, int32_t from = 0) {
        if (used_ >= kFull) return false;
        size_t i = slot(at);
        while (table_[i].at) i = (i + 1) & (kSize - 1);
        table_[i] = {at, first, last, from};
        ++used_;
        return true;
    }
    template<class F> bool each(Addr at, int32_t pass, F f) {   // one address can stand for several, one after the other
        bool any = false;
        for (size_t i = slot(at); table_[i].at; i = (i + 1) & (kSize - 1))
            if (table_[i].at == at && table_[i].from <= pass && table_[i].first <= pass && pass <= table_[i].last) { f(table_[i]); any = true; }
        return any;
    }
    bool has(Addr at) const {
        size_t i = slot(at);
        while (table_[i].at && table_[i].at != at) i = (i + 1) & (kSize - 1);
        return table_[i].at != 0;
    }
    // Everything the pass makes or uses, by its lists and by the pointers in its inputs. False: not all of it could be read.
    template<class F> bool follow(Addr node, uint32_t pass, int32_t n, F f) {
        own_read::Reader r;
        for (const uint64_t of : {kMakes, kUses}) {
            const Addr from = r.ptr(node, of), to = r.ptr(node, of + 8);
            if (!r.ok || to < from || (to - from) % 8 || to - from > kMostUses * 8 || (to > from && (from % 8 || !r.span(from, to - from)))) return false;
            for (Addr at = from; at < to; at += 8) {
                const Addr v = word(at);
                if (!v) return false;
                if (each(v, n, f)) continue;
                // In the table, but not for this pass: the lists and the table contradict each other, so who made it is not known. Not in the table at all:
                // it is not the graph's own and outlives it.
                if (has(v) || !add(v, 0, INT32_MAX, n) || !each(v, n, f)) return false;
            }
        }
        const uint64_t end = closure_at(r, pass);
        if (!end || !r.span(node, end + 8)) return false;
        const uint32_t add = r.get<uint32_t>(kMain + pass, kFindsOutputs);
        const uint64_t outputs = add >> 10 & 0xfff;
        if (!r.ok || (add & 0xffc003ff) != 0x9100000a || outputs < kFirstInput - 7 || outputs > end - kClosure) return false;
        for (uint64_t at = kFirstInput; at + 8 <= outputs; at += 8) each(word(node + at), n, f);
        return true;
    }
    static Addr word(Addr at) {                        // of what was asked for already
        Addr v;
        std::memcpy(&v, reinterpret_cast<const void*>(at), sizeof v);
        return v;
    }

    std::array<Entry, kSize> table_;
    std::array<Step, kMostPasses> steps_;
    size_t used_ = 0, count_ = 0;
};

inline Plan plan(Addr graph, Look& look) {
    using Why = Plan::Why;
    using Entry = Look::Entry;
    const Own& t = own_addresses();
    look.clear();
    Plan p;
    own_read::Reader r;
    const Addr nodes = r.ptr(graph, 48), nodes_end = r.ptr(graph, 56), list = r.ptr(graph, 72), list_end = r.ptr(graph, 80);
    if (!r.ok || nodes_end < nodes || (nodes_end - nodes) % 8 || nodes_end - nodes > kMostPasses * 8) return p;
    if (list_end < list || (list_end - list) % 16 || list_end - list >= kMostResources * 16) return p;
    if (nodes == nodes_end) { p.picture = Why::NoScene; return p; }
    const int32_t count = static_cast<int32_t>((nodes_end - nodes) / 8);
    struct Row { Addr at; int32_t first, last; };
    for (Addr at = list; at < list_end; at += 16) {   // the game makes a row with the pass that makes the thing, and moves the end on
        const Row row = r.get<Row>(at, 0);
        if (!r.ok || !row.at || row.first < 0 || row.last < row.first || row.last >= count || !look.add(row.at, row.first, row.last)) return p;
    }

    uint32_t curves = 0, covers = 0;
    bool finished = false, place = false, blurs = false;
    const auto against = [](Why& why, uint32_t& by, Why now, uint32_t pass) {
        if (why == Why::Ours) { why = now; by = pass; }
    };
    Why between = Why::Ours, unread = Why::Ours;
    uint32_t unread_at = 0;
    for (int32_t n = 0; n < count; ++n) {
        Look::Step& step = look.steps_[n] = {};
        look.count_ = n + 1;
        const Addr node = step.node = r.ptr(nodes, static_cast<Addr>(n) * 8);
        const bool on = r.get<uint8_t>(node, 84) & 1;   // switched off: the graph skips it
        if (!r.ok) return p;
        if (!on) {
            own_read::Reader off;
            const uint32_t pass = offset(off.ptr(off.ptr(node, 0), 24));
            p.may_cover |= !off.ok || pass == t.pass[Own::TaskSightMapRender];
            continue;
        }
        const uint32_t pass = offset(r.ptr(r.ptr(node, 0), 24));
        if (!r.ok || !pass) return p;
        step.pass = pass;
        const size_t name = name_index(pass, t);
        if (name < std::size(kPassNames)) p.seen[name / 64] |= uint64_t{1} << name % 64;
        else if (const auto free = std::find_if(p.unknown.begin(), p.unknown.end(), [&](uint32_t u) { return !u || u == pass; }); free != p.unknown.end()) *free = pass;
        const Kind kind = kind_of(pass, t);
        const bool makes = kind == Kind::Scene || kind == Kind::Draws;
        p.views += pass == t.pass[Own::TaskDepth];
        if (pass == t.pass[Own::TaskDepth]) p.depth = node;
        curves += pass == t.pass[Own::Task3DFinal];
        // A held menu uses the blur of the whole picture and runs no scene.
        blurs |= pass == t.pass[Own::TaskGaussianBlur];
        // Only replace a battle that hides ground if we cover the same squares in this frame.
        if (pass == t.pass[Own::TaskSightMapRender]) p.hidden = covers++ ? 0 : node;
        p.several_covers = covers > 1;
        const bool finishes = pass == t.pass[Own::Task3DFinal] || pass == t.pass[Own::TaskSharpness];
        finished |= finishes;
        place |= finished && (pass == t.pass[Own::SetupCapturePass] || pass == t.pass[Own::Task2DFinal]);
        if (kind == Kind::Sync) continue;

        bool any = false, of_scene = false, of_shown = false;
        uint64_t sum = Look::kNothing;
        std::array<Entry*, 64> met;                    // an entry stays where it is in the table
        size_t meets = 0;
        const bool whole = look.follow(node, pass, n, [&](Entry& e) {
            any = true;
            of_scene |= e.made;
            of_shown |= e.shown;
            sum = Look::mix(sum, e.at);
            if (meets < met.size()) met[meets] = &e;
            ++meets;
        });
        const auto all = [&](bool Entry::* what) {     // of the pass. Rarely there are more than were noted
            if (meets > met.size()) look.follow(node, pass, n, [&](Entry& e) { e.*what = true; });
            else for (size_t i = 0; i < meets; ++i) met[i]->*what = true;
        };
        step.uses = whole ? sum : 0;
        step.in_scene = of_scene;
        if ((pass == t.pass[Own::TaskDepth] || finishes) && !any) return p;   // these always have some: the graph is not what we take it for
        if (!whole) against(unread, unread_at, Why::NotFollowed, pass);
        if (makes && !any) against(p.scene, p.user, Why::UsesNothing, pass);
        if (finished && !place && !finishes && (of_shown || (kind == Kind::Other && (any || name == std::size(kPassNames)))))
            against(between, p.after, Why::AfterFinished, pass);
        if (finishes) {
            all(&Entry::shown);                        // the finished picture is not the scene's: ours takes its place
        } else if (kind == Kind::Other) {
            if (of_scene) against(p.scene, p.user, Why::Used, pass);
        } else if (makes || (kind == Kind::Into && of_scene)) {
            all(&Entry::made);
        }
    }
    p.held = !p.views && !covers && curves == 1 && place && blurs && between == Why::Ours && unread == Why::Ours;
    if (!p.views || !curves || !place) p.picture = Why::NoScene;
    else if (p.views > 1 || curves > 1) p.picture = Why::Views;
    else p.picture = between;
    if (unread != Why::Ours && p.replaces()) {
        p.picture = unread;
        p.after = unread_at;
    }
    if (covers && p.replaces()) {
        p.picture = Why::HiddenGround;
        p.after = t.pass[Own::TaskSightMapRender];
    }
    return p;
}

// Whether a picture that the game holds may be ours: only when the last scene before it had our picture. After one that stayed the game's, for the ground
// that it hides or for any other reason, our last picture is of an older scene, and shows what may be hidden since.
class LastScene {
public:
    // What could not be read may have been a scene.
    void ran(const Plan& p, bool ours) { if (p.views || p.picture == Plan::Why::NotReadable) ours_.store(ours, std::memory_order_relaxed); }
    void given_back() { ours_.store(false, std::memory_order_relaxed); }   // a scene, or a held picture: the game changed it while it ran
    bool holds(const Plan& p) const { return p.held && ours_.load(std::memory_order_relaxed); }
private:
    std::atomic<bool> ours_{false};
};

// Since which of the game's frames its scenes go on from each other: the last cut, new place or other view. A picture of ours from before that is no help
// when ours fails.
class Stretch {
public:
    // The next scene begins, in this frame. view 0: it could not be read, so there may have been a cut, and none can be told from the next one either.
    uint32_t goes_on(Addr view, bool anew, uint32_t frame) {
        if (!view || anew || view_.exchange(view, std::memory_order_relaxed) != view) {
            view_.store(view, std::memory_order_relaxed);
            since_.store(frame, std::memory_order_relaxed);
        }
        return since_.load(std::memory_order_relaxed);
    }
private:
    std::atomic<Addr> view_{0};
    std::atomic<uint32_t> since_{0};
};

// Where a view's camera stands, how it is turned and its lens, as the scene block has them: the first three rows of the way from the world into the view, and
// what the projection puts on its first two rows. The upscaler's jitter is in it, far below any of the limits.
struct CameraPose {
    float rows[12] = {};
    float lens[4] = {};                                    // width, height, and how far each looks aside
    bool read = false;
    // So far from the other one that it may well be another camera. The limits are a choice: a fast camera in few pictures a second can go over them, and starts
    // anew then, as with any cut.
    bool leaps_from(const CameraPose& o) const {
        constexpr float kFar = 0.5f, kTurned = 2.9696f /* 1 + 2 cos of ten degrees */, kZoom = 1.1f, kAside = 0.1f;
        if (!read || !o.read) return true;
        float gone = 0;
        for (int axis = 0; axis < 3; ++axis) {
            const auto at = [axis](const CameraPose& p) { return -(p.rows[axis] * p.rows[3] + p.rows[4 + axis] * p.rows[7] + p.rows[8 + axis] * p.rows[11]); };
            gone += (at(*this) - at(o)) * (at(*this) - at(o));
        }
        if (!(gone <= kFar * kFar)) return true;
        float turned = 0;                                  // the trace of the turn from one to the other, about whichever axis: a roll counts too
        for (int i = 0; i < 12; i += 4) turned += rows[i] * o.rows[i] + rows[i + 1] * o.rows[i + 1] + rows[i + 2] * o.rows[i + 2];
        if (!(turned >= kTurned)) return true;
        for (int i = 0; i < 2; ++i) {
            if (!std::isnormal(lens[i]) || !std::isnormal(o.lens[i])) return true;
            const float by = lens[i] / o.lens[i];
            if (!(by <= kZoom && by * kZoom >= 1) || !(std::abs(lens[2 + i] - o.lens[2 + i]) <= kAside)) return true;
        }
        return false;
    }
};

// The game says "another camera" to leave out the motion blur of one picture. Where a camera hangs on something that sets its place anew all the time (exams,
// people to look at, a camera led along a line) it says so in every picture, though it is one camera that goes on. So of such a row only the first is a cut, and
// each where the camera leaps, that comes after a frame nobody saw, or whose camera is not known. In doubt it is a cut. One within the limits of leaps_from cannot
// be told from a camera that goes on.
class CameraCuts {
public:
    enum class Is : uint8_t { None, Cut, Goes };          // Goes: said again, and the camera of the frame before goes on
    // Of a picture that is only asked about. The same answer as note gives, before it and after it.
    Is ask(Addr view, bool said, uint32_t frame, const CameraPose& camera) {
        std::lock_guard<std::mutex> lk(mu_);
        return answer(find(view), said, frame, camera);
    }
    // Of a picture that is read, in the order of the frames. A frame that is read twice gets the same answer twice.
    Is note(Addr view, bool said, uint32_t frame, const CameraPose& camera) {
        std::lock_guard<std::mutex> lk(mu_);
        Of* o = find(view);
        const Is is = answer(o, said, frame, camera);
        if (!o) o = &views_[next_++ % views_.size()];
        else if (o->frame == frame && o->said && !said) return is;
        *o = {view, frame, is, said, camera};
        return is;
    }
private:
    struct Of { Addr view = 0; uint32_t frame = 0; Is is = Is::None; bool said = false; CameraPose camera; };
    static Is answer(const Of* o, bool said, uint32_t frame, const CameraPose& camera) {
        if (!said) return Is::None;
        if (!o || !o->said || frame - o->frame > 1 || camera.leaps_from(o->camera)) return Is::Cut;
        return o->frame == frame ? o->is : Is::Goes;
    }
    Of* find(Addr view) {
        const auto at = std::ranges::find(views_, view, &Of::view);
        return view && at != views_.end() ? &*at : nullptr;
    }
    std::mutex mu_;
    std::array<Of, 4> views_ = {};
    uint32_t next_ = 0;
};

// The game has one render graph a frame, with one view: its main render task owns the only call that runs a graph, and it is one task with one scene
// at a time. Should that be different somewhere, it is not known which view is the main one, and all are the game's: the one that was already recorded
// is taken back (own::refuse), and for a while none is ours, so that a view that comes only now and then does not make the picture change.
class ViewsPerFrame {
public:
    static constexpr uint32_t kWait = 300;
    // A graph with this many views runs. True: it is the only one.
    bool only_one(uint32_t frame, uint32_t views) {
        if (frame != frame_ || !any_) now_ = 0;
        frame_ = frame;
        any_ = true;
        now_ += views;
        if (now_ > 1) { several_ = true; since_ = frame; }
        else if (several_ && frame - since_ >= kWait) several_ = false;
        return !several_;
    }
private:
    uint32_t frame_ = 0, now_ = 0, since_ = 0;
    bool any_ = false, several_ = false;
};

}  // namespace nxrt::games::ObeliskChamber::own_graph
