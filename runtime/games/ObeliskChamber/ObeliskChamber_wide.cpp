// SPDX-License-Identifier: GPL-3.0-or-later
// Fire Emblem: Fortune's Weave: outputs wider than 16:9 ([fefw] ultrawide = auto | off). Offsets are in main of update 131072 (build
// DB93B012...; 1.2.0's in ObeliskChamber_build.h); the sites are in recomp/games/fefw/builds/<build ID>/main.sites.
//
// Credit: the camera, UI, scissor, world-marker, 2D-effect and movie sites and what to change there were found by Kompas9, whose
// MIT-licensed "Ultrawide 3440x1440 v1.1" IPS for this build (github.com/Kompas9/Switch-Game-Patches, games/Fire-Emblem-Fortunes-Weave;
// THIRD_PARTY_NOTICES.md) does it for 43:18 with code caves. Here they are host hooks on the game's own code, with every value computed from
// the output's aspect, so any width works; the IPS itself is not used or shipped. The backdrop and off-screen indicator hooks are this
// port's own.
//
// The game draws for a 16:9 screen at any output size: the 3D camera has a fixed 16:9 aspect and the UI layouts are 1920x1080 with the
// viewport the whole output, so a wider output stretches everything sideways. With k = (output w / h) / (16 / 9):
//   camera       the perspective camera's update (0xb51420): a type-0 camera whose aspect (+0x70, +0x74) is 16 : 9 gets 16k : 9, so
//                the view gets wider at the same vertical field of view.
//   UI           the 2D draw info's projection setter (0x5769d0) copies the layout's 4x4 at x0 + 0x10; a 1920x1080 ortho (1/960, +-1/540,
//                no x translation, w 1) gets 1/(960k): the layout covers the centred 16:9 part of the output, the 3D picture the rest.
//   backdrops    a picture that spans the whole 1920 layout width (dims, menu backdrops, header bars) gets x * k in the model-view its
//                Calculate (0x595740) puts in its constant buffer, so it still covers the output; a full-height one on one edge (side
//                gradients) is stretched to the output's edge there. Children and text keep theirs. Not widened: Window panes (framed
//                panels: quest windows, the world map's frame) and two pictures that are content, not backdrop: the world map's image
//                (Img00, 1480x1080 on the right edge) and the Stats / roster screen's frame (a 1920x1080 Bg directly under the layout's
//                root, its frame painted into the texture). (Not in Kompas9's patch.)
//   scissor      the scissor pane (0x5975a0) works out its rectangle in viewport pixels from the layout size, not the matrix: when the
//                draw info's x scale is ours the left edge and width are scaled by 1/k about the viewport's centre.
//   markers      world-to-screen into 1920x1080 UI units (x * 960 + 960) at 13 sites: x * k, as the camera is k times wider. The
//                off-screen indicator (0x18f3760, x * 960 against its box; not in Kompas9's patch) gets the same. The world map's spots
//                (0x156bf44) are skipped outside 0..1920 plus a margin: those bounds move out by 960 (k - 1) a side; a second test
//                (0x156c0fc, x within -100..2020), the 13 of the route drawing (x within 0..1920) and the on-screen test it calls per
//                segment (0x13834b0) get x moved toward the centre by 1/k for their compares (#156).
//   2D effects   the effect draw (0xb76680) builds its own ortho from the effect's screen size: a 16:9 one gets 1/k, and the two full-
//                target scissors of the call are cut to the centred 16:9 part (particles off the 16:9 screen stay hidden, as on the
//                console); the scissor is put back to the whole target at its end. The draw has three callers: the 3D pass's
//                (gfxa::MainPassEffect::Setup3DPass, its return address at sp + 0xf8 is kFxWorldRet) draws effects that belong to the
//                world, over units and map spots, and they keep the whole target so they show in the side bands too; the 2D pass's two
//                (gfxa::MainPass2D::SetupEffectPass, the UI's effects) stay cut to the centred 16:9 area with the UI they decorate.
//   stat chart   the unit screen's radar polygons (0x17d8e80) are built by the game from the layout's Locator panes in 1920x1080 layout pixels
//                and drawn in its own 2D primitive buffer over the whole output, not through a pane: their x gets 960 + (x - 960) / k.
//   map routes   the world / quest map's location dots (0x16bb860) and route lines (0x16bd660) are pushed into the same buffer in
//                1920x1080 layout pixels: every vertex a batch pushed gets the same x at the batch's end, so they stay on the map picture.
//   movies       the movie draw (0x1904aa0) clears the target to opaque black and draws into the centred 16:9 viewport; a midhook in
//                front of its tail-called draw draws, puts the viewport back to the whole target and returns.
// Outputs narrower than 16:9 are not widened: ObeliskChamber_res.cpp fits the output to 16:9 inside them and the window letterboxes it. Wider than
// 3840 (the game's window textures; 5120x1440) ObeliskChamber_res.cpp keeps the shape at 3840 wide and the window scales it up.
#include "ObeliskChamber_game.h"
#include "ObeliskChamber_build.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cstdlib>
#include <cmath>
#include <mutex>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "nxrt/abi.h"
#include "nxrt/config.h"
#include "nxrt/dispatch.h"
#include "nxrt/hooks.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "nxrt/tex_block_edit.h"

namespace nxrt::games::ObeliskChamber {

namespace {

constexpr const char* kTag = "fefw";

// ---- sites (module offsets) ---------------------------------------------------------------------------------------------------------
const auto& kCameraUpdate = g_build.wide.kCameraUpdate;   // after the prologue of 0xb51420: x0 = the camera
constexpr uint64_t kCamType = 0xc;                // u32: 0 = the perspective cameras the patch widens
constexpr uint64_t kCamAspect = 0x70;             // f32 x2: aspect numerator, denominator (16, 9)
const auto& kProjSet = g_build.wide.kProjSet;   // `ret` of 0x5769d0: x0 + 0x10 = the 4x4 just copied (row major)
const auto& kPictureCalc = g_build.wide.kPictureCalc;   // nn::ui2d Picture::Calculate (0x595740) after its LoadMtx: x19 = the pane, x20 = the draw info
[[maybe_unused]] const auto& kWindowCalc = g_build.wide.kWindowCalc;   // nn::ui2d Window::Calculate (0x5af080) after its LoadMtx: x20 = the pane, x19 = the draw info
constexpr uint64_t kDrawModelView = 0x80;         // in the draw info: 3x4, the model-view of the pane being calculated
constexpr uint64_t kPaneSize = 0x50;              // f32 w, h
constexpr uint64_t kPaneBase = 0x5b;              // u8: base position, bits 0-1 horizontal (0 centre, 1 left, 2 right)
constexpr uint64_t kPaneGlbMtx = 0x70;            // 3x4 row major
constexpr uint64_t kPaneParent = 0x18;            // nn::ui2d::Pane*: the parent (null at the root)
constexpr uint64_t kPaneName = 0xb0;              // char[24 + 1] (0x56fd88 compares it with "RootPane" while walking up through +0x18)
const auto& kScissor = g_build.wide.kScissor;   // in 0x5975a0: s3 viewport x, s2 viewport w, s5 left edge, s7 width; x1 = draw info
const auto& kMarkersS1 = g_build.wide.kMarkersS1;   // `fmadd s1, s1, s2, s2` (s2 = 960)
const auto& kMarkerS2 = g_build.wide.kMarkerS2;   // `fmadd s2, s2, s3, s3` (s3 = 960)
const auto& kEdgeMarker = g_build.wide.kEdgeMarker;   // `fmul s3, s2, s1` (s2 = 960) in the off-screen indicator 0x18f3760
// The world map (#156). The spot drawer 0x156b8c0 draws the place icons and calls the route drawer 0x156d680 (at 0x156cb50). Every
// position below comes from the world-to-screen helper 0xa7f080, whose x the marker hook (kMarkerS2) has already widened, so each test
// compares a widened x with bounds made for 16:9; the hooks give the tests the output's width.
//   spots   kSpotCull: x within -m..1920+m (m from the icon's size), else the spot is skipped (to 0x156bde0, the next spot);
//           kSpotCull2: after the icon position is converted again, x within -100..2020, else skipped (0x156bdc0).
//   routes  kRouteBounds: the route loop's bounds, x -50..1970 by y -50..1130, kept on the stack; a route outside is skipped.
//           kRouteXTests, three groups with the same `fcmp s0, #0.0` / 1920 shape (s0 is overwritten with y after each):
//             0x156df34, 0x156e674, 0x156f89c   the per-point loops that push the small route dots (skip that dot);
//             0x156f37c ... 0x156f504, 0x156ffbc, 0x1570a98   one per route point (10): the first on screen draws the route
//                                              (0x1570acc, the line strip); all off: the 12-point fallback below;
//             0x1383588   in 0x13834b0, called only there (0x156f2c0 ... 0x156f370, 12 points, margin 0): x within -m..1920+m.
const auto& kSpotCull = g_build.wide.kSpotCull;   // `fcmp s1, s0`: s1 / s2 = left / right bound
const auto& kSpotCull2 = g_build.wide.kSpotCull2;   // `fcmp s0, s1`: s0 = x, against -100 then 2020
const auto& kRouteXTests = g_build.wide.kRouteXTests;   // `fcmp s2, s0`, s0 = x
// bounds at sp + 0x12c (x and y low, one slot) and sp + 0x128 (x high), both stored by `str w12, [sp, #0x124]` (y high)
const auto& kRouteBounds = g_build.wide.kRouteBounds;
const auto& kFxOrtho = g_build.wide.kFxOrtho;   // in 0xb76680: x22 = the effect's screen size (s32 w, h), the ortho at sp + 0x80
const auto& kFxScissor1 = g_build.wide.kFxScissor1;   // `blr x8`: SetScissor(x0 = command wrapper, 0, 0, w, h) (vtable + 0x58)
const auto& kFxScissor2 = g_build.wide.kFxScissor2;
const auto& kFxEnd = g_build.wide.kFxEnd;   // the epilogue
const auto& kStatGraph = g_build.wide.kStatGraph;   // in 0x17d8e80 (the stat radar chart): after the 8 ring vertices are computed; sp + 0x20 = 8 x (x, y), sp + 0x10 = centre x
// world / quest map: the dots batch (0x16bb860) and the route lines batch (0x16bd660), each between the renderer's batch start (0x19ca6c0)
// and batch end (0x19ca3e0); the vertex pushes are inlined in between and the only calls are renderer state setters and vector growth
const auto& kDotsStart = g_build.wide.kDotsStart;   // `ldr x0, [x0]`: [x0] = the 2D renderer, before its batch start
const auto& kDotsEnd = g_build.wide.kDotsEnd;   // the epilogue, after every batch of the function has ended
const auto& kLinesStart = g_build.wide.kLinesStart;   // `str wzr, [x8, x9]`: x0 = the 2D renderer, before its batch start
const auto& kLinesEnd = g_build.wide.kLinesEnd;   // where every path out of the vertex loop meets, before the tail-called batch end
// the 2D renderer's primitive buffer: vertices of 40 bytes (x, y f32 at +0, in 1920x1080 layout pixels), a push takes index count + 1
// and writes the vertex only while count <= 0x3fffe
constexpr uint64_t kPrimVerts = 0x4ac0;           // vertex array pointer
constexpr uint64_t kPrimCount = 0x4b00;           // s32: the last index pushed, -1 while the frame's buffer is empty
constexpr uint32_t kPrimMaxIndex = 0x3ffff;
constexpr uint64_t kPrimStride = 40;
const auto& kMovieTarget = g_build.wide.kMovieTarget;   // in 0x1904aa0, after the target is set: [x19] = command wrapper, x20 + 0x10 = s32 w, h
const auto& kMovieDraw = g_build.wide.kMovieDraw;   // midhook: the draw is tail-called next (vtable + 0x110 with 3, 0)

// the command wrapper's virtual functions (used by 0xb76680 and 0x1904aa0)
constexpr uint64_t kVfViewport = 0x48;            // (x, y, w, h)
constexpr uint64_t kVfScissor = 0x58;             // (x, y, w, h)
constexpr uint64_t kVfClearColor = 0x90;          // (index, const float rgba[4]*)
constexpr uint64_t kVfDraw = 0x110;               // the movie's draw (3, 0)

constexpr uint32_t kInv960 = 0x3a888889;          // 1/960: a 1920 wide ortho
constexpr uint32_t kInv540 = 0x3af2b9d6;          // 1/540: 1080 high
constexpr uint32_t kOne = 0x3f800000;

enum Counter { kCCamera, kCUi, kCBackdrop, kCScissor, kCMarker, kCEdge, kCFxOrtho, kCFxScissor, kCMovie, kCStatGraph, kCMapRoutes, kCSpot,
               kCMinimap, kCGmapFx, kCUnitInfo, kCCull, kCHud, kCPopup, kCSpotInfo, kCFxWorld, kCStillPan, kCZoom, kCCount };
constexpr const char* kCounterNames[kCCount] = {"camera",     "UI projection", "full-width pane",   "list scissor", "world marker",
                                               "off-screen marker", "2D effect", "2D effect scissor", "movie", "stat chart",
                                               "map batch", "map spot", "minimap icon", "world map effect", "unit info",
                                               "small-object cull", "HUD layout", "battle popup", "spot info", "world 2D effect", "panned still", "zoomed layout"};
static_assert(kCCount == WideInfo::kCounters, "ObeliskChamber_game.h WideInfo::kCounters");

struct Wide {
    uint64_t base = 0x7100000000ull;
    bool active = false;
    int out_w = 0, out_h = 0;
    float k = 1.0f;
    float inv_k = 1.0f;
    uint32_t ui_scale = 0;          // the bits of 1/(960k) written into UI projections
    float cam_aspect_num = 16.0f;   // 9 * w / h
    std::vector<uint32_t> hooks;
    bool map_diag = false;          // [fefw] ultrawide_map_diag: log what the map batches leave unsqueezed
    std::atomic<uint64_t> count[kCCount] = {};
    std::atomic<bool> logged[kCCount] = {};
};

Wide& ws() {
    static Wide w;
    return w;
}

template <class T> T rdv(uint64_t a) {
    T v;
    std::memcpy(&v, reinterpret_cast<const void*>(a), sizeof v);
    return v;
}
template <class T> void wrv(uint64_t a, T v) { std::memcpy(reinterpret_cast<void*>(a), &v, sizeof v); }
uint32_t fbits(float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    return u;
}

// Counts a hook's work; the first time, a log line with what it did.
bool first(Counter which) {
    Wide& w = ws();
    w.count[which].fetch_add(1, std::memory_order_relaxed);
    return !w.logged[which].load(std::memory_order_relaxed) && !w.logged[which].exchange(true);
}

// The guest function in slot `slot` of the object's vtable, or 0.
uint64_t vfn(uint64_t obj, uint64_t slot) {
    if (!obj || !mem::is_mapped(obj, 8)) return 0;
    const uint64_t vt = rdv<uint64_t>(obj);
    if (!vt || !mem::is_mapped(vt + slot, 8)) return 0;
    return rdv<uint64_t>(vt + slot);
}

bool guest_ptr(uint64_t v);   // below
bool hud_zoomed(uint64_t pane);   // a pane under a layout zoomed as one piece (the HUD section)
bool root_is_backdrop_layout(uint64_t root);   // the root pane of a layout whose 1920x1080 Bg is a backdrop (the HUD section)

// Calls fn(x0..x4) on the guest thread's context and puts every register back: the site's code goes on as if nothing ran.
void call_keep(::Ctx* c, uint64_t fn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4) {
    const ::Ctx saved = *c;
    c->x[0] = a0, c->x[1] = a1, c->x[2] = a2, c->x[3] = a3, c->x[4] = a4;
    dispatch_call(c, fn);
    *c = saved;
}

// The centred part of a w wide target that a 16:9 picture covers once the target is k times wider: x and width.
void centred(int32_t w, float inv_k, int32_t* x, int32_t* cw) {
    const int32_t inner = std::clamp(static_cast<int32_t>(std::lround(w * inv_k)), 1, w);
    *x = (w - inner) / 2;
    *cw = w - 2 * *x;
}

// ---- camera ------------------------------------------------------------------------------------------------------------------------------
void hook_camera(::Ctx* c, uint64_t, void*) {
    Wide& w = ws();
    const uint64_t cam = c->x[0];
    if (rdv<uint32_t>(cam + kCamType) != 0) return;
    if (rdv<float>(cam + kCamAspect) != 16.0f || rdv<float>(cam + kCamAspect + 4) != 9.0f) return;
    wrv<float>(cam + kCamAspect, w.cam_aspect_num);
    if (first(kCCamera)) NXLOG_I(kTag, "ultrawide: camera 0x%llx aspect 16:9 -> %.3f:9", static_cast<unsigned long long>(cam), w.cam_aspect_num);
}

// ---- UI projection and the scissor pane ---------------------------------------------------------------------------------------------------
void hook_projection(::Ctx* c, uint64_t, void*) {
    Wide& w = ws();
    const uint64_t m = c->x[0] + 0x10;
    if (rdv<uint32_t>(m) != kInv960 || (rdv<uint32_t>(m + 0x14) & 0x7fffffff) != kInv540) return;
    if (rdv<uint64_t>(m + 4) != 0 || (rdv<uint32_t>(m + 0xc) & 0x7fffffff) != 0 || rdv<uint32_t>(m + 0x3c) != kOne) return;
    wrv<uint32_t>(m, w.ui_scale);
    if (first(kCUi)) NXLOG_I(kTag, "ultrawide: 1920x1080 UI projection (draw info 0x%llx): x scale 1/960 -> 1/%.1f, the UI in the centred 16:9 area",
                             static_cast<unsigned long long>(c->x[0]), 960.0 * w.k);
}

// The pane's name (nn::ui2d keeps it inline, at most 24 characters), compared with a C string.
void pane_name(uint64_t pane, char (&nm)[25]) {
    std::memset(nm, 0, sizeof nm);
    if (guest_ptr(pane)) std::memcpy(nm, reinterpret_cast<const char*>(pane + kPaneName), 24);
}

bool pane_named(uint64_t pane, const char* name) {
    if (!pane) return false;
    const char* n = reinterpret_cast<const char*>(pane + kPaneName);
    return std::strncmp(n, name, 24) == 0;
}

// Pictures that span the layout but are content, not a backdrop, so they keep their 16:9 shape (found with a test mod that logged every
// widened pane by name, size and parent on the Stats, roster, World Map and quest screens):
//   Img00, 1480x1080   the world map's image (RootPane/Right/L_Img/Img00), on the right edge
//   Bg, 1920x1080      the Stats / roster screen's frame, painted into the texture, directly under the root (RootPane or, while the layout
//                      is built, __NewRoot__); the header bar Bg under the same root is 1920x200 and stays widened
//   (not the adventure journal's: Common_GuideTopMenu's Bg under RootPane is a backdrop, a teal field with a large circle, and fills like
//   any full-screen picture; the layout is known by its root pane, noted at Build)
bool keep_16_9(uint64_t pane, float w, float h) {
    if (pane_named(pane, "Img00")) return w == 1480.0f && h == 1080.0f;
    if (pane_named(pane, "Bg") && w == 1920.0f && h == 1080.0f) {
        const uint64_t parent = rdv<uint64_t>(pane + kPaneParent);
        if (!pane_named(parent, "RootPane") && !pane_named(parent, "__NewRoot__")) return false;
        return !root_is_backdrop_layout(parent);
    }
    return false;
}

// [fefw] ultrawide_images: what a picture covering the whole 1920x1080 layout (an illustration, a loading or title screen) becomes on a wider
// output. fill (default): scaled by k in both directions about the centre, so it covers the output at its own shape (the top and bottom
// each lose (1 - 1/k) / 2 of it); fit: left at 16:9 in the centre, like the movies; stretch: x * k only (before this setting).
enum class ImageMode { Fill, Fit, Stretch };
ImageMode image_mode() {
    static const ImageMode m = [] {
        std::string v = config_get_str("fefw", "ultrawide_images", "fill");
        for (char& ch : v) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (v == "fit") return ImageMode::Fit;
        if (v == "stretch") return ImageMode::Stretch;
        if (v != "fill") NXLOG_W(kTag, "[fefw] ultrawide_images = %s is not known: fill", v.c_str());
        return ImageMode::Fill;
    }();
    return m;
}

// A picture that spans the whole 1920 wide layout (a dim, a menu backdrop) is drawn k times wider, so it covers the output: its
// Calculate copies the pane's global matrix into the draw info's model-view (LoadMtx) and from there into the pane's constant buffer; the
// model-view's x row is scaled in between. The pane's own matrix, and so its children, stay as they are. Text boxes are not pictures.
// One log line per distinct pane the edge rule looks at (vtable, size, extent; at most 32), with what it did.
void log_edge_pane(uint64_t pane, float pw, float ph, float left, float right, const char* what) {
    static std::mutex mu;
    static std::vector<uint64_t> seen;
    const uint64_t vt = rdv<uint64_t>(pane) - ws().base;
    const uint64_t key = vt * 0x9e3779b97f4a7c15ull ^ (static_cast<uint64_t>(std::lround(pw)) << 48) ^ (static_cast<uint64_t>(std::lround(ph)) << 32) ^
                         (static_cast<uint64_t>(std::lround(left + 4096.0f)) << 16) ^ static_cast<uint64_t>(std::lround(right + 4096.0f));
    {
        std::lock_guard<std::mutex> lk(mu);
        if (seen.size() >= 32 || std::find(seen.begin(), seen.end(), key) != seen.end()) return;
        seen.push_back(key);
    }
    char name[25] = {};
    std::memcpy(name, reinterpret_cast<const char*>(pane + kPaneName), 24);
    NXLOG_I(kTag, "ultrawide: edge pane '%s' (vtable 0x%llx, %.0fx%.0f, x %.0f..%.0f) %s", name, static_cast<unsigned long long>(vt), pw, ph, left, right,
            what);
}

// One log line per distinct full-screen picture (its name and its parent's; at most 32), so overlays drawn under other panes (issue #357:
// the Perch quiz's frame, zoomed by `fill` away from its orbs) can be found and kept at 16:9 in keep_16_9.
void log_full_screen(uint64_t pane, float pw, float ph) {
    thread_local uint64_t recent[8] = {};         // the pictures this thread just logged or looked up: no lock, no string, every frame
    thread_local unsigned next = 0;
    for (uint64_t r : recent)
        if (r == pane) return;
    recent[next++ & 7] = pane;
    static std::mutex mu;
    static std::vector<std::string> seen;
    char name[25] = {}, parent[25] = {};
    std::memcpy(name, reinterpret_cast<const char*>(pane + kPaneName), 24);
    const uint64_t p = rdv<uint64_t>(pane + kPaneParent);
    if (p && mem::is_mapped(p + kPaneName, 24)) std::memcpy(parent, reinterpret_cast<const char*>(p + kPaneName), 24);
    const std::string key = std::string(parent) + "/" + name;
    {
        std::lock_guard<std::mutex> lk(mu);
        if (seen.size() >= 32 || std::find(seen.begin(), seen.end(), key) != seen.end()) return;
        seen.push_back(key);
    }
    NXLOG_I(kTag, "ultrawide: full-screen picture '%s' under '%s' (%.0fx%.0f, vtable 0x%llx)", name, parent, pw, ph,
            static_cast<unsigned long long>(rdv<uint64_t>(pane) - ws().base));
}

// A full-screen picture panned or zoomed past the screen (an event still that moves) is still one: a 16:9-shaped picture, scaled the
// same in x and y, that covers the whole layout wherever its centre is. Without this a still panned more than 20 units was stretched
// sideways instead, and popped between the two as the pan crossed 20 (idea from the Super Ultrawide 32:9 mod's notes on panned stills;
// no code taken). [fefw] ultrawide_skip = stillpan leaves it out.
bool g_still_pan = false;
bool panned_full_screen(float pw, float ph, float m00, float m11, float m03, float m13) {
    if (!g_still_pan) return false;
    const float sy = std::fabs(m11), w = pw * m00, h = ph * sy;
    if (std::fabs(pw * 9.0f - ph * 16.0f) > 0.01f * pw * 9.0f || std::fabs(m00 - sy) > 0.01f * m00) return false;
    return h >= 1070.0f && std::fabs(m03) <= (w - 1920.0f) * 0.5f + 20.0f && std::fabs(m13) <= (h - 1080.0f) * 0.5f + 20.0f;
}

void widen_pane(uint64_t pane, uint64_t info) {
    Wide& w = ws();
    if (rdv<uint32_t>(info + 0x10) != w.ui_scale) return;
    const uint64_t m = pane + kPaneGlbMtx;
    const float m00 = rdv<float>(m), m01 = rdv<float>(m + 4), m03 = rdv<float>(m + 0xc), pw = rdv<float>(pane + kPaneSize);
    if (!(m00 > 0.0f) || m01 != 0.0f || !(pw > 0.0f)) return;
    const int hpos = rdv<uint8_t>(pane + kPaneBase) & 3;
    const float left = m03 + m00 * (hpos == 1 ? 0.0f : hpos == 2 ? -pw : -0.5f * pw), right = left + m00 * pw;
    // Full-width backdrops may zoom beyond both edges. A single-edge pane must
    // meet the edge, so the oversized, clipped minimap image is not stretched.
    const bool covers_width = left <= -958.0f && right >= 958.0f;
    const bool at_left = covers_width || std::fabs(left + 960.0f) <= 2.0f;
    const bool at_right = covers_width || std::fabs(right - 960.0f) <= 2.0f;
    if (!at_left && !at_right) return;
    if (keep_16_9(pane, pw, rdv<float>(pane + kPaneSize + 4)) || hud_zoomed(pane)) return;
    const uint64_t mv = info + kDrawModelView;
    // A picture covering the whole layout in both directions and centred (an illustration, a loading or title screen) keeps its shape
    // instead of being stretched sideways by k ([fefw] ultrawide_images; technique from EmblemWeave cd38152, moistman7).
    const float ph = rdv<float>(pane + kPaneSize + 4), m11 = rdv<float>(m + 0x14), m13 = rdv<float>(m + 0x1c);
    const bool centred = std::fabs(ph * m11) >= 1070.0f && std::fabs(m13) <= 20.0f && std::fabs(m03) <= 20.0f;
    const bool panned = !centred && hpos == 0 && (rdv<uint8_t>(pane + kPaneBase) & 0xc) == 0 && panned_full_screen(pw, ph, m00, m11, m03, m13);
    const bool full_screen = covers_width && (centred || panned);
    if (panned && first(kCStillPan))
        NXLOG_I(kTag, "ultrawide: panned full-screen picture (%.0fx%.0f at %.0f,%.0f, scale %.2f) kept at its shape", pw, ph, m03, m13, m00);
    if (full_screen && image_mode() != ImageMode::Stretch) {
        if (image_mode() == ImageMode::Fill) {
            for (int i = 0; i < 4; ++i) wrv<float>(mv + 4 * i, rdv<float>(mv + 4 * i) * w.k);                 // x row
            for (int i = 0; i < 4; ++i) wrv<float>(mv + 0x10 + 4 * i, rdv<float>(mv + 0x10 + 4 * i) * w.k);   // y row
        }
        log_full_screen(pane, pw, ph);
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true))
            NXLOG_I(kTag, "ultrawide: full-screen picture (vtable 0x%llx, %.0fx%.0f) %s", static_cast<unsigned long long>(rdv<uint64_t>(pane) - w.base), pw,
                    ph, image_mode() == ImageMode::Fill ? "zoomed to fill the output at its own shape" : "kept at 16:9 in the centre");
        return;
    }
    // x' = a x + b in layout units: a full-width pane scales about the centre; a full-height one on one edge reaches the output's edge there
    float a = w.k, b = 0.0f;
    if (!(at_left && at_right)) {
        if (std::fabs(ph * m11) < 1000.0f) return;
        // A picture on one edge wider than half the layout: the title screen's dark menu panel (1416 wide on the left) is a side backdrop and
        // is stretched to the output's edge with `fill` and `stretch` (#156 follow-up: it ended at the 16:9 edge, leaving the 3D scene bare
        // beside it). With `fit` it stays at 16:9, so it does not reach into the bars (risk R12, upstream 83906e5, moistman7). The world map's
        // art (Img00, 1480 wide on the right) is content and kept at 16:9 by keep_16_9 above in every mode.
        if (right - left > 960.0f && image_mode() == ImageMode::Fit) {
            log_edge_pane(pane, pw, ph, left, right, "kept at 16:9 (wide one-edge picture, ultrawide_images = fit)");
            return;
        }
        const float edge = 960.0f * w.k;
        if (at_left) a = (right + edge) / (right - left), b = right - a * right;
        else a = (right - left + (edge - right)) / (right - left), b = left - a * left;   // keeps the left edge, the right one goes to +edge
    }
    for (int i = 0; i < 3; ++i) wrv<float>(mv + 4 * i, rdv<float>(mv + 4 * i) * a);
    wrv<float>(mv + 0xc, rdv<float>(mv + 0xc) * a + b);
    if (!(at_left && at_right)) log_edge_pane(pane, pw, ph, left, right, "picture stretched to the output's edge");
    if (first(kCBackdrop))
        NXLOG_I(kTag, "ultrawide: full-width / edge pane (vtable 0x%llx, %.0fx%.0f, x %.0f..%.0f) drawn x %.0f..%.0f",
                static_cast<unsigned long long>(rdv<uint64_t>(pane) - w.base), pw, rdv<float>(pane + kPaneSize + 4), left, right, a * left + b, a * right + b);
}
void slice_before_calc(uint64_t pane);   // the Perch quiz frame (below)
void hook_picture_calc(::Ctx* c, uint64_t, void*) {
    slice_before_calc(c->x[19]);
    widen_pane(c->x[19], c->x[20]);
}
// Window::Calculate (kWindowCalc, still a site in main.sites) is no longer hooked: every full-width Window seen is a framed panel
// (RootPane/Alpha/N_Menu/Wdw 1920x568, the world map's Right/L_Map/N_Top/Map_Base) that looked stretched when widened.

void hook_scissor(::Ctx* c, uint64_t, void*) {
    Wide& w = ws();
    if (rdv<uint32_t>(c->x[1] + 0x10) != w.ui_scale) return;
    const float centre = c->v[3].f[0] + c->v[2].f[0] * 0.5f;
    const float left = c->v[5].f[0], width = c->v[7].f[0];
    c->v[5].f[0] = centre + (left - centre) * w.inv_k;
    c->v[7].f[0] = width * w.inv_k;
    if (first(kCScissor))
        NXLOG_I(kTag, "ultrawide: scissor pane x %.1f w %.1f -> x %.1f w %.1f (viewport %.0f wide)", left, width, c->v[5].f[0], c->v[7].f[0],
                c->v[2].f[0]);
}

// ---- stat radar chart ---------------------------------------------------------------------------------------------------------------------
// The unit screen's stat charts (L_BasicStatusGraph / L_BattleStatusGraph / L_GrowthRateGraph) are not a pane: the game reads the layout's
// 8 Locator panes, builds the polygon in 1920x1080 layout pixels and pushes the triangles into its own 2D primitive buffer, which is mapped
// over the whole output, so on a wide output it ended up stretched and displaced from the circle drawn by the layout. Put the x values on
// the centred 16:9 area: x' = 960 + (x - 960) / k, for the 8 ring points and the centre point.
void hook_stat_graph(::Ctx* c, uint64_t, void*) {
    Wide& w = ws();
    const uint64_t sp = c->x[31];
    auto fix = [&](uint64_t a) { wrv<float>(a, 960.0f + (rdv<float>(a) - 960.0f) * w.inv_k); };
    for (int i = 0; i < 8; ++i) fix(sp + 0x20 + 8 * i);
    fix(sp + 0x10);
    if (first(kCStatGraph)) NXLOG_I(kTag, "ultrawide: stat chart polygon x scaled by %.4f about 960", w.inv_k);
}

// ---- map routes ---------------------------------------------------------------------------------------------------------------------------
// The world / quest map's location dots and the route lines between them are written straight into the same 2D primitive buffer, in 1920x1080
// layout pixels, while the map picture is a pane drawn in the centred 16:9 area: on a wide output they spread sideways past it. Each of the
// two batches is bracketed: at its start the buffer's vertex count is noted, at its end every vertex pushed since gets x' = 960 + (x - 960) / k.
struct MapBatch {
    uint64_t renderer = 0;
    int32_t count0 = 0;   // signed: -1 when the batch is the frame's first draw (the world map's dark route outline is)
    bool open = false;
};
thread_local MapBatch t_dots, t_lines;

// [fefw] ultrawide_map_diag (debug, #66): the index ranges the map batches squeezed this frame, so the end of the dots batch can list
// what else is in the buffer (the thick dark route curves on the world map are not squeezed and their drawer is not known yet).
struct MapDiag {
    std::vector<std::pair<uint32_t, uint32_t>> ranges;   // [first, last] indices squeezed this frame, in push order
    uint32_t last_end = 0;
    uint64_t lines_renderer = 0;
    int64_t next_ms = 0;
    int reports = 0;
};
thread_local MapDiag t_diag;

void map_batch_start(MapBatch& b, uint64_t renderer) {
    b.open = false;
    if (!renderer || !mem::is_mapped(renderer + kPrimCount, 4)) return;
    b.renderer = renderer;
    b.count0 = rdv<int32_t>(renderer + kPrimCount);
    if (b.count0 < -1 || b.count0 > static_cast<int32_t>(kPrimMaxIndex)) return;
    b.open = true;
    if (ws().map_diag && (b.count0 < 0 || static_cast<uint32_t>(b.count0) < t_diag.last_end)) t_diag.ranges.clear();   // a new frame
}
void map_batch_end(MapBatch& b) {
    if (!b.open) return;
    b.open = false;
    // Indices are signed: a batch that opens the frame starts at -1 and pushes from index 0. Read as unsigned, -1 made every such batch look
    // as if the count had gone back, and it was left wide (#66: the world map's thick dark route outline, drawn first, before the white line).
    const int32_t count1 = rdv<int32_t>(b.renderer + kPrimCount);
    if (count1 <= b.count0) return;   // nothing pushed, or the count went back
    const uint32_t first_idx = static_cast<uint32_t>(b.count0 + 1);
    const uint32_t last = std::min(static_cast<uint32_t>(count1), kPrimMaxIndex);
    if (last < first_idx) return;
    const uint32_t n = last - first_idx + 1;
    const uint64_t verts = rdv<uint64_t>(b.renderer + kPrimVerts);
    const uint64_t from = verts + static_cast<uint64_t>(first_idx) * kPrimStride;
    if (!verts || !mem::is_mapped(from, static_cast<uint64_t>(n) * kPrimStride)) return;
    const float inv_k = ws().inv_k;
    for (uint64_t a = from, end = verts + (static_cast<uint64_t>(last) + 1) * kPrimStride; a < end; a += kPrimStride)
        wrv<float>(a, 960.0f + (rdv<float>(a) - 960.0f) * inv_k);
    if (first(kCMapRoutes)) NXLOG_I(kTag, "ultrawide: map batch of %u vertices: x scaled by %.4f about 960", n, inv_k);
    if (ws().map_diag) {
        t_diag.ranges.emplace_back(first_idx, last);
        t_diag.last_end = last;
    }
}

// Lists the buffer's vertices 0 .. last that no map batch squeezed this frame, as runs of consecutive indices: count, x and y range,
// the first vertex's colour word. At most once every 2 s, 12 reports in all.
void map_diag_report(uint64_t renderer) {
    MapDiag& d = t_diag;
    if (d.reports >= 12 || !renderer || !mem::is_mapped(renderer + kPrimVerts, 8)) return;
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (now < d.next_ms) return;
    d.next_ms = now + 2000;
    ++d.reports;
    const int32_t raw = rdv<int32_t>(renderer + kPrimCount);
    if (raw < 0) return;
    const uint32_t count = std::min(static_cast<uint32_t>(raw), kPrimMaxIndex);   // the last index; vertices 0 .. count
    const uint64_t verts = rdv<uint64_t>(renderer + kPrimVerts);
    if (!verts || !mem::is_mapped(verts, (static_cast<uint64_t>(count) + 1) * kPrimStride)) return;
    uint64_t squeezed = 0;
    for (const auto& r : d.ranges) squeezed += r.second - r.first + 1;
    NXLOG_I(kTag, "ultrawide map diag %d: %u vertices in the buffer (0 .. last), %zu batches squeezed (%llu vertices), lines renderer %s the dots one",
            d.reports, count + 1, d.ranges.size(), static_cast<unsigned long long>(squeezed),
            d.lines_renderer == renderer ? "is" : (d.lines_renderer ? "is not" : "not seen, so not compared with"));
    auto covered = [&](uint32_t i) {
        for (const auto& r : d.ranges)
            if (i >= r.first && i <= r.second) return true;
        return false;
    };
    int runs = 0;
    for (uint32_t i = 0; i <= count && runs < 24;) {
        if (covered(i)) { ++i; continue; }
        const uint32_t a = i;
        float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
        const uint32_t colour = rdv<uint32_t>(verts + a * kPrimStride + 0x18);
        for (; i <= count && !covered(i); ++i) {
            const float x = rdv<float>(verts + i * kPrimStride), y = rdv<float>(verts + i * kPrimStride + 4);
            x0 = std::min(x0, x); x1 = std::max(x1, x); y0 = std::min(y0, y); y1 = std::max(y1, y);
        }
        NXLOG_I(kTag, "ultrawide map diag %d: not squeezed: indices %u..%u (%u), x %.1f..%.1f, y %.1f..%.1f, colour 0x%08x", d.reports, a,
                i - 1, i - a, x0, x1, y0, y1, colour);
        ++runs;
    }
    for (const auto& r : d.ranges) {
        float x0 = 1e9f, x1 = -1e9f;
        for (uint32_t i = r.first; i <= r.second && i <= count; ++i) {
            const float x = rdv<float>(verts + i * kPrimStride);
            x0 = std::min(x0, x); x1 = std::max(x1, x);
        }
        NXLOG_I(kTag, "ultrawide map diag %d: squeezed: indices %u..%u (%u), x now %.1f..%.1f, colour 0x%08x", d.reports, r.first, r.second,
                r.second - r.first + 1, x0, x1, rdv<uint32_t>(verts + r.first * kPrimStride + 0x18));
    }
}
void hook_dots_start(::Ctx* c, uint64_t, void*) {
    map_batch_start(t_dots, mem::is_mapped(c->x[0], 8) ? rdv<uint64_t>(c->x[0]) : 0);
}
void hook_dots_end(::Ctx*, uint64_t, void*) {
    const uint64_t renderer = t_dots.renderer;
    map_batch_end(t_dots);
    if (ws().map_diag) map_diag_report(renderer);
}
void hook_lines_start(::Ctx* c, uint64_t, void*) {
    map_batch_start(t_lines, c->x[0]);
    if (ws().map_diag) t_diag.lines_renderer = c->x[0];
}
void hook_lines_end(::Ctx*, uint64_t, void*) { map_batch_end(t_lines); }

// ---- world markers ------------------------------------------------------------------------------------------------------------------------
void hook_marker_s1(::Ctx* c, uint64_t, void*) {
    c->v[1].f[0] *= ws().k;
    if (first(kCMarker)) NXLOG_I(kTag, "ultrawide: world marker x scaled by %.4f", ws().k);
}
void hook_marker_s2(::Ctx* c, uint64_t, void*) {
    c->v[2].f[0] *= ws().k;
    if (first(kCMarker)) NXLOG_I(kTag, "ultrawide: world marker x scaled by %.4f", ws().k);
}
void hook_edge_marker(::Ctx* c, uint64_t, void*) {
    c->v[1].f[0] *= ws().k;
    if (first(kCEdge)) NXLOG_I(kTag, "ultrawide: off-screen indicator x scaled by %.4f", ws().k);
}
// The world map's spots (place icons) are skipped when their screen position, already widened by the marker hook, is outside the 1920x1080
// layout plus the icon's margin: the bounds move out to the output's edges, 960 (k - 1) layout units on each side (#156).
void hook_spot_cull(::Ctx* c, uint64_t, void*) {
    const float d = 960.0f * (ws().k - 1.0f);
    c->v[1].f[0] -= d;
    c->v[2].f[0] += d;
    if (first(kCSpot)) NXLOG_I(kTag, "ultrawide: world map spots shown out to the output's edges (bounds widened by %.0f layout units a side)", d);
}
// The second test compares x (s0) with fixed bounds (-100 and 2020, loaded just before each compare): x is moved toward the centre by 1/k
// for these two compares only (s0 is not read again before it is reloaded with y).
void hook_spot_cull2(::Ctx* c, uint64_t, void*) {
    c->v[0].f[0] = 960.0f + (c->v[0].f[0] - 960.0f) / ws().k;
}
void hook_route_bounds(::Ctx* c, uint64_t, void*) {
    const uint64_t sp = c->x[31];
    if (!mem::is_mapped(sp + 0x128, 8)) return;
    const float d = 960.0f * (ws().k - 1.0f);
    const float lo = rdv<float>(sp + 0x12c), hi = rdv<float>(sp + 0x128);
    if (!(lo < 0.0f && hi > 1920.0f)) return;   // not the -50 / 1970 this build stores
    wrv<float>(sp + 0x128, hi + d);
    wrv<float>(sp + 0x12c, lo - d);   // also the y low bound (one slot for both): routes just above the screen are then kept too, harmless
    if (first(kCSpot)) NXLOG_I(kTag, "ultrawide: world map route bounds x %.0f..%.0f -> %.0f..%.0f", lo, hi, lo - d, hi + d);
}

// ---- gaps found by the Dec 2026 audit (this port's own code; cross-checked against the Super Ultrawide 32:9 mod's list of hook points, ideas only) ----------------------------------------------------------------------------------
// minimap  the world map's minimap (L_MiniMap, 0x178f340 calibration from two named spots and the panes N_Marker00/01, 0x1790c00 placement
//          of IconUnit%02d / IconSpot) projects world points through the draw info of the layout that owns it (projection at Layout + 0x110),
//          which hook_projection widened, and takes sx = (ndc.x * 0.5 + 0.5) * 1920: the ndc.x came out k times too small, so the icons
//          drifted off their places on the map. Before each `fmadd s3, s0, s2, s2` (s2 = 0.5) s0 is that ndc.x: x k gives the console value.
//          Only with the ui group on (otherwise the projection is not widened and the ndc is right).
void hook_minimap_ndc(::Ctx* c, uint64_t, void*) {
    c->v[0].f[0] *= ws().k;
    if (first(kCMinimap)) NXLOG_I(kTag, "ultrawide: world map minimap icon x scaled back by %.4f", ws().k);
}
// world map effects  five functions take a spot's screen position from the world-to-screen helper 0xa7f080 (x already widened by the
//          marker hook) and act only for 0 <= x <= 1920 (`fcmp s0, #0.0`, then `fcmp s0, s1` with s1 = 1920): the spot start / crash
//          splash / warp in / warp out effects (0x13501e0, 0x14fce60, 0x1555780, 0x1556790) and the encounter marker's position
//          (0x15754c0), so spots in the side bands got none. Before the first compare x is moved toward the centre by 1/k for the two
//          compares; s0 is overwritten with y right after (`mov s0, v0.s[1]`), and either branch target is also reached with y in s0, so
//          it does not read x. The encounter marker reads x again (0x157565c, the pane's x): it is put back before `mov s1, v0.s[1]`.
thread_local float t_fx_x = 0.0f, t_fx_squeezed = 0.0f;
void hook_gmap_fx_test(::Ctx* c, uint64_t, void*) {
    const float x = c->v[0].f[0];
    t_fx_x = x;
    t_fx_squeezed = c->v[0].f[0] = 960.0f + (x - 960.0f) * ws().inv_k;
    if (first(kCGmapFx)) NXLOG_I(kTag, "ultrawide: world map spot effects and the encounter marker tested against the output's width");
}
void hook_gmap_fx_restore(::Ctx* c, uint64_t, void*) {
    if (c->v[0].f[0] == t_fx_squeezed) c->v[0].f[0] = t_fx_x;
}
// unit info  the battle map drawer's per-unit lambda (0x80ecf0, from MapDrawer::DrawMap 0x80d6e0) refreshes a unit's on-map info box
//          (MapOnMapInfo 0x1634600) only for |x - 960| < 960 after the widened projection: `fccmp s2, s1` with s2 = |x - 960| and
//          s1 = 960 just loaded; the bound becomes 960k.
void hook_unit_info_gate(::Ctx* c, uint64_t, void*) {
    c->v[1].f[0] *= ws().k;
    if (first(kCUnitInfo)) NXLOG_I(kTag, "ultrawide: battle map unit info refreshed out to the output's edges");
}
// small-object cull  the screen-area culler (made in 0xb962a0, tested in 0x1978d50, natively in fefw_hle.cpp cull_screen_area) hides a
//          box whose projected size on a virtual 1000 x 1000 screen (s32 w, h at +0xd0, +0xd4) is under 1024 or 256 units; with the
//          wider camera a box covers 1/k of the ndc width it did, so small objects went k times sooner. Right after the setup stores
//          1000, 1000 (`str x8, [x0, #0xd0]`, three places: the setup makes a screen-area culler for three of its five passes) the width becomes 1000k, which both the lifted and native tests read.
void hook_cull_area(::Ctx* c, uint64_t, void*) {
    const uint64_t o = c->x[0];
    if (!mem::is_mapped(o + 0xd0, 8) || rdv<int32_t>(o + 0xd0) != 1000 || rdv<int32_t>(o + 0xd4) != 1000) return;
    wrv<int32_t>(o + 0xd0, static_cast<int32_t>(std::lround(1000.0 * ws().k)));
    if (first(kCCull)) NXLOG_I(kTag, "ultrawide: small-object cull screen 1000 x 1000 -> %d x 1000", rdv<int32_t>(o + 0xd0));
}

// battle popups  the damage / heal / blaze popups over units (0x18f3760; the off-screen indicator above is the same function) are clamped
//          into a box (1920 - w) / 2 either side of the centre and hidden past (w + 1920) / 2, both from s13 = 1920; their x is widened
//          (kEdgeMarker), so popups over units in the side bands were pinned to the 16:9 edge or hidden: s13 becomes 1920k.
void hook_popup_box(::Ctx* c, uint64_t, void*) {
    c->v[13].f[0] *= ws().k;
    if (first(kCPopup)) NXLOG_I(kTag, "ultrawide: battle popups clamped to the output's width (%.0f layout units)", c->v[13].f[0]);
}
// spot info  the world map's spot info (0x16924a0: pins, HP, cost) is hidden outside x -300..2220 and faded by min(|x - 960| / 960, 1), x
//          from the widened 0xa7f080: the bounds move out by 960 (k - 1), the fade's 960 becomes 960k.
void hook_spot_info_lo(::Ctx* c, uint64_t, void*) { c->v[1].f[0] -= 960.0f * (ws().k - 1.0f); }
void hook_spot_info_hi(::Ctx* c, uint64_t, void*) { c->v[1].f[0] += 960.0f * (ws().k - 1.0f); }
void hook_spot_info_fade(::Ctx* c, uint64_t, void*) {
    c->v[1].f[0] *= ws().k;
    if (first(kCSpotInfo)) NXLOG_I(kTag, "ultrawide: world map spot info shown and faded across the output's width");
}

// ---- HUD at the output's edges: [fefw] ultrawide_hud = centre (default) | edges | 21:9 ------------------------------------------------------
// The UI projection keeps every layout in the centred 16:9 area. With `edges` the HUD's pieces on the left and right of its layouts move out
// to the output's edges, d = 960 (kh - 1) layout units (kh = k; with `21:9` kh = min(k, 4/3), the edges of a centred 21:9 area); menus,
// dialogs and talk stay centred. Ideas (where to look, moving a HUD's side pieces by half the extra width) from the Super Ultrawide 32:9 mod;
// it has no licence, so no code or tables are taken: the layout list, the side rule and the hooks here are this port's own.
//   names      every game layout is set up by 0x1389280 (x0 = the ui::Layout, x2 = its name, a C string); a layout whose name is on the
//              HUD list is noted there, before its pane tree exists.
//   sides      after Build (0x1389ba8: x19 = the ui::Layout, its root pane at +0xb0) the root's children are noted; then, every 15 frames
//              until decided, each gets a side from where its visible subtree was really drawn last frame (the panes' global matrices,
//              since the game and its animations place many pieces at run time): see hud_classify. Children the game adds to the root
//              later join; panes added deeper (the battle HUD's damage popups) move with their parent or stay.
//   shift      once a frame per layout, in nn::ui2d::Layout::Calculate (0x57c5f4, before the root's Calculate; x19 = the nn::ui2d::Layout,
//              the ui::Layout's + 0x98) each moved pane's translate x becomes the game's value -/+ d and the pane is marked for a new
//              matrix (+0x58 bit 4). The game's value is taken again whenever the pane holds another than ours (an animation or the game
//              wrote it), so nothing is compounded. Children, the scissor pane, hit tests and help mode read the global matrix and follow.
//              (A hook in the matrix build itself, 0x58ea40, would run for every pane every frame.)
//   help       the help balloon's clamp (0x18d9860: its left edge against -960, its right against 960, in layout units) and the help
//              cursor's (0x18e2ea0: x between the bounds at +0x10c / +0x114) reach the moved pieces while a HUD layout is up.
//   end        the ui::Layout's destructor (0x1388fc0) forgets its panes.
// [fefw] ultrawide_hud_layouts replaces the built-in list (comma separated, for tests); [fefw] ultrawide_hud_log = N logs N census lines
// (each layout built, each root child's name, rect, origin bits and side).
const char* const kHudLayouts[] = {"Battle_UnitInfoSimple", "Battle_TerrainInfo", "Common_MiniMap",  "Battle_MiniMap_Base",
                                   "Battle_BlazeGaugeInfo", "Common_MouseGuide",  "Common_Footer",   "Hub_MiniMap",
                                   "Common_Schedule",       "Common_FirstSpotInfo", "Hub_UI",          "Battle_CmdBtl_UI",
                                   "Battle_CmdBtl_Footer",  "Common_UnitCommand",   "Title",           "Title_TopMenu"};
// Root children never moved nor opened, whatever their side: Hub_UI's N_AccessPoint holds the access point and name popups over people
// and objects, placed by the widened world-to-screen (moving them pulled them off their owners); the hub's party panel and quest tracker
// are its other root children.
const char* const kHudKeep[] = {"N_AccessPoint"};
// Root children held in place in one layout only: exploration's Battle_CmdBtl_UI keeps its destination bar (and the quest tracker by it)
// with the 3D view (Kai) and the clash's enemy panel (N_Enemy, its leader line points at the enemy in the 3D view), while the party panel
// and the other clash pieces move; its footer (Battle_CmdBtl_Footer) moves its key help buttons (L_KeyHelp*, Auto-Battle and Skip to
// Conclusion) and keeps its backdrop, wider than the screen. The title menu (Title_TopMenu) moves its menu, cursor and help (IO) and
// keeps its backdrop part (L_Bg: the dark panel, already widened to the left edge, and its circles); the title screen (Title) moves its
// version text (T_Version, right-aligned at 920) to the right edge, its centred logo and prompts stay: Title's one root child (N_IO) is
// opened by name and its centred pieces held by name, so whichever of them is drawn first (an In animation) cannot carry the rest along.
// An entry names a root child, or with `deep` a pane at any depth; `open` opens it (its children decide) instead of holding it, and the
// pieces under an opened entry are judged only at rest (they and their parents at scale 1 and full alpha, so not mid-way through an In
// animation; a piece never at rest stays centred).
struct HudHold {
    const char* layout;
    const char* pane;
    bool open = false;
    bool deep = false;
};
constexpr HudHold kHudHold[] = {{"Battle_CmdBtl_UI", "N_DestinationBar"}, {"Battle_CmdBtl_UI", "N_Enemy"}, {"Battle_CmdBtl_Footer", "L_Bg"},
                                {"Title_TopMenu", "L_Bg"},
                                {"Title", "N_IO", true},          {"Title", "N_TitleLogo", false, true},
                                {"Title", "N_KeyHelp", false, true}, {"Title", "T_Previlefe", false, true}};
// HUD layouts moved as one piece (their root pane) once any of their pieces has a side: a minimap's map art is a large picture under a
// scissor that reaches across the centre, so its pieces must not be judged one by one.
const char* const kWholeLayouts[] = {"Hub_MiniMap", "Common_MiniMap", "Battle_MiniMap_Base"};
// Layouts whose 1920x1080 Bg under the root is a backdrop that fills, not the Stats / roster frame (keep_16_9).
const char* const kBackdropBgLayouts[] = {"Common_GuideTopMenu"};
// Layouts zoomed as one piece with `[fefw] ultrawide_images = fill` (their root pane scaled by k about the centre, so a full-screen frame
// and the pieces placed in it stay together; the frame is not zoomed again by the full-screen picture rule): the Perch quiz (#357).
const char* const kZoomLayouts[] = {"Hub_PerchQuestion"};
constexpr uint64_t kLayoutRoot = 0xb0;            // ui::Layout: the root pane, after Build
constexpr uint64_t kUiToNnLayout = 0x98;          // ui::Layout: its nn::ui2d::Layout
constexpr uint64_t kPaneChildHead = 0x20;         // nn::ui2d::Pane: the child list's sentinel node; [+0x28] the first node, a node = child + 8
constexpr uint64_t kPaneTranslate = 0x30;         // f32 x, y, z
constexpr uint64_t kPaneScale = 0x48;             // f32 x, y
constexpr uint64_t kPaneFlags = 0x58;             // u8: bit 0 visible, bit 4 the global matrix is to be rebuilt

struct Hud {
    float d = 0.0f;                               // layout units a side (0: the HUD option is off)
    float zoom = 0.0f;                            // the zoom of kZoomLayouts (0: off)
    std::vector<std::string> names;
    std::atomic<int> log_left{0};
    std::atomic<int> live{0};                     // HUD layouts with moved panes
    std::atomic<int> tracked{0};                  // layouts this code looks at in Calculate
    std::atomic<uint64_t> zoom_roots[4] = {};     // root panes of zoomed layouts (for widen_pane)
    bool slice = false;                           // kZoomLayouts drawn in three slices instead of zoomed (hud_slice_layout)
    std::mutex mu;
    struct Cand {
        uint64_t pane;
        int depth;
        uint64_t parent = 0;                      // to tell a pane the game destroyed (it leaves its parent's child list)
        int side = 0;                             // -1 left, 1 right, 0 not yet known, 2 stays (opened or centred)
        float game = 0.0f, ours = 0.0f;           // the translate x the game set, and ours
        bool set = false;
        bool settle = false;                      // under a kHudHold `open` entry: judged only at rest
    };
    struct Owned {
        uint64_t layout;                          // the ui::Layout
        uint64_t root = 0;
        bool zoom = false;
        bool whole = false;                       // moved as one piece (kWholeLayouts)
        const char* only = nullptr;               // kHudHold: the layout's name there (some panes are held or opened)
        float root_game = 0.0f, root_ours = 0.0f; // its root's translate x, the game's and ours
        bool root_set = false;
        bool census = false;                      // not on a list: logged once, then dropped
        uint32_t frames = 0;
        float game_sx = 0.0f, game_sy = 0.0f, ours_sx = 0.0f, ours_sy = 0.0f;
        bool zoom_set = false;
        std::vector<Cand> cands;
        bool sided() const {
            for (const auto& c : cands)
                if (c.side == -1 || c.side == 1) return true;
            return false;
        }
    };
    std::vector<Owned> owned;
    struct Pending {
        uint64_t layout;
        bool zoom, census, whole, backdrop;
        const char* only;
    };
    std::vector<Pending> pending;                 // layouts noted at setup, before their Build
    std::atomic<uint64_t> backdrop_roots[4] = {}; // root panes of kBackdropBgLayouts
};
Hud& hd() {
    static Hud h;
    return h;
}
bool hud_log() { return hd().log_left.load(std::memory_order_relaxed) > 0 && hd().log_left.fetch_sub(1) > 0; }
void hud_counts(Hud& H) {                         // under mu
    int live = 0;
    for (const auto& o : H.owned) live += o.sided() ? 1 : 0;
    H.live.store(live, std::memory_order_relaxed);
    H.tracked.store(static_cast<int>(H.owned.size()), std::memory_order_relaxed);
}
// a pane under a zoomed layout's root (walks up at most 16 parents; only asked for full-screen and edge pictures)
bool root_is_backdrop_layout(uint64_t root) {
    for (const auto& r : hd().backdrop_roots)
        if (r.load(std::memory_order_relaxed) == root) return true;
    return false;
}
bool hud_zoomed(uint64_t pane) {
    Hud& H = hd();
    if (H.zoom <= 0.0f) return false;
    for (int i = 0; i < 16 && guest_ptr(pane); ++i, pane = rdv<uint64_t>(pane + kPaneParent))
        for (const auto& r : H.zoom_roots)
            if (r.load(std::memory_order_relaxed) == pane) return true;
    return false;
}

void hook_hud_setup(::Ctx* c, uint64_t, void*) {
    Hud& H = hd();
    const uint64_t layout = c->x[0], name = c->x[2];
    if (!guest_ptr(layout) || !name || !mem::is_mapped(name, 1)) return;
    char buf[48] = {};
    for (size_t i = 0; i + 1 < sizeof buf && mem::is_mapped(name + i, 1); ++i) {
        buf[i] = rdv<char>(name + i);
        if (!buf[i]) break;
    }
    const bool listed = H.d > 0.0f && std::find(H.names.begin(), H.names.end(), std::string(buf)) != H.names.end();
    bool zoom = false;
    if (H.zoom > 0.0f)
        for (const char* z : kZoomLayouts) zoom = zoom || std::strcmp(z, buf) == 0;
    bool whole = false, backdrop = false;
    for (const char* n : kWholeLayouts) whole = whole || (listed && std::strcmp(n, buf) == 0);
    for (const char* n : kBackdropBgLayouts) backdrop = backdrop || std::strcmp(n, buf) == 0;
    const bool census = !listed && !zoom && H.log_left.load(std::memory_order_relaxed) > 0;
    if (hud_log())
        NXLOG_I(kTag, "ultrawide_hud: layout '%s' (0x%llx) %s", buf, static_cast<unsigned long long>(layout),
                listed ? (whole ? "is HUD (one piece)" : "is HUD") : zoom ? "zoomed as one piece" : "stays");
    if (!listed && !zoom && !census && !backdrop) return;
    std::lock_guard<std::mutex> lk(H.mu);
    for (const auto& p : H.pending)
        if (p.layout == layout) return;
    const char* only = nullptr;
    for (const auto& h : kHudHold)
        if (listed && std::strcmp(h.layout, buf) == 0) only = h.layout;
    H.pending.push_back(Hud::Pending{layout, zoom, census, whole, backdrop, only});
}

// The pane is still in the parent's child list (a moved pane the game destroyed, its memory perhaps reused, is not written to).
bool hud_still_child(uint64_t parent, uint64_t pane) {
    if (!guest_ptr(parent) || rdv<uint64_t>(pane + kPaneParent) != parent) return false;
    const uint64_t head = parent + kPaneChildHead;
    uint64_t node = rdv<uint64_t>(head + 8);
    for (int n = 0; node && node != head && n < 256; ++n, node = rdv<uint64_t>(node + 8))
        if (node - 8 == pane) return true;
    return false;
}

// The game's UI fade (0x159dca0 with no pane name, used by the exploration UI and its footer) puts every root child of a layout under a
// pane named "__NewRoot__" it adds to the root (the loop at 0x159e6cc), drives that pane's translate, scale and alpha every frame
// (0x159da88), and at the end moves the children back to the root (0x159db40), leaving "__NewRoot__" there empty.
constexpr char kFadeRoot[] = "__NewRoot__";
bool hud_fade_root(const Hud::Owned& o, uint64_t pane) { return rdv<uint64_t>(pane + kPaneParent) == o.root && pane_named(pane, kFadeRoot); }

void hud_add_children(Hud::Owned& o, uint64_t parent, int depth, bool settle = false) {
    const uint64_t head = parent + kPaneChildHead;
    if (!mem::is_mapped(head, 0x10)) return;
    uint64_t node = rdv<uint64_t>(head + 8);
    for (int n = 0; node && node != head && n < 256; ++n, node = rdv<uint64_t>(node + 8)) {
        const uint64_t pane = node - 8;
        if (!guest_ptr(pane) || !mem::is_mapped(pane, 0xd0)) return;
        if (depth == 0 && parent == o.root && hud_fade_root(o, pane)) {   // the fade's pane: never moved nor opened; its children are root pieces
            bool held = false;
            for (auto& c : o.cands)
                if (c.pane == pane) held = true, c.side = 3;   // also an entry left by a destroyed piece at the same address
            if (!held) {
                Hud::Cand c{pane, 0};
                c.parent = parent;
                c.side = 3;
                o.cands.push_back(c);
            }
            hud_add_children(o, pane, 0, false);
            continue;
        }
        bool known = false;
        for (const auto& c : o.cands) known = known || c.pane == pane;
        if (!known) {
            Hud::Cand c{pane, depth};
            c.parent = parent;
            c.settle = settle;
            bool open = false;
            if (depth == 0)
                for (const char* k : kHudKeep)
                    if (pane_named(pane, k)) c.side = 3;
            if (o.only)
                for (const auto& h : kHudHold)
                    if ((depth == 0 || h.deep) && std::strcmp(h.layout, o.only) == 0 && pane_named(pane, h.pane))
                        c.side = h.open ? 2 : 3, open = h.open;
            if (depth == 0 && hud_log()) {
                char nm[25];
                pane_name(pane, nm);
                NXLOG_I(kTag, "ultrawide_hud: root child '%s' of layout 0x%llx %s", nm, static_cast<unsigned long long>(o.layout),
                        c.side == 3 ? "held in place" : open ? "opened by name" : "to be judged");
            }
            o.cands.push_back(c);
            if (open && depth < 3) hud_add_children(o, pane, depth + 1, true);
        }
    }
}

void hook_hud_built(::Ctx* c, uint64_t, void*) {
    Hud& H = hd();
    const uint64_t layout = c->x[19];
    std::lock_guard<std::mutex> lk(H.mu);
    auto it = H.pending.begin();
    while (it != H.pending.end() && it->layout != layout) ++it;
    if (it == H.pending.end()) return;
    const Hud::Pending p = *it;
    H.pending.erase(it);
    const uint64_t root = rdv<uint64_t>(layout + kLayoutRoot);
    if (!guest_ptr(root)) return;
    if (p.backdrop) {
        for (auto& r : H.backdrop_roots) {
            uint64_t z = 0;
            if (r.compare_exchange_strong(z, root)) break;
        }
        if (!p.zoom && !p.census) return;         // only noted for keep_16_9; forgotten at its destructor
    }
    Hud::Owned own{layout, root, p.zoom, p.whole};
    own.census = p.census;
    own.only = p.only;
    if (!p.zoom) hud_add_children(own, root, 0);
    if (p.zoom)
        for (auto& r : H.zoom_roots) {
            uint64_t z = 0;
            if (r.compare_exchange_strong(z, root)) break;
        }
    H.owned.push_back(std::move(own));
    hud_counts(H);
}

void slice_forget(uint64_t layout);   // the Perch quiz frame (below): its layout is going
void hook_hud_layout_dtor(::Ctx* c, uint64_t, void*) {
    Hud& H = hd();
    const uint64_t layout = c->x[0];
    std::lock_guard<std::mutex> lk(H.mu);
    if (guest_ptr(layout))
        if (const uint64_t root = rdv<uint64_t>(layout + kLayoutRoot))
            for (auto& r : H.backdrop_roots) {
                uint64_t z = root;
                r.compare_exchange_strong(z, 0);
            }
    H.pending.erase(std::remove_if(H.pending.begin(), H.pending.end(), [&](const Hud::Pending& p) { return p.layout == layout; }), H.pending.end());
    for (const auto& o : H.owned)
        if (o.layout == layout && o.zoom) {
            for (auto& r : H.zoom_roots) {
                uint64_t z = o.root;
                r.compare_exchange_strong(z, 0);
            }
            slice_forget(layout);
        }
    H.owned.erase(std::remove_if(H.owned.begin(), H.owned.end(), [&](const Hud::Owned& o) { return o.layout == layout; }), H.owned.end());
    hud_counts(H);
}

// The box, in layout units, that a pane's visible subtree was drawn in last frame (from the global matrices the game built), less dx.
// Leaves of at most 30 x 30 (null panes) are left out. Returns false when nothing visible was drawn.
struct Box {
    float l = 1e9f, r = -1e9f;
    int n = 0;
};
void hud_box(uint64_t pane, int depth, Box& b, int& budget) {
    if (--budget < 0 || !guest_ptr(pane) || !mem::is_mapped(pane, 0xd0) || !(rdv<uint8_t>(pane + kPaneFlags) & 1)) return;
    const uint64_t head = pane + kPaneChildHead;
    uint64_t node = rdv<uint64_t>(head + 8);
    const bool leaf = !node || node == head;
    const float pw = rdv<float>(pane + kPaneSize), ph = rdv<float>(pane + kPaneSize + 4);
    if (leaf && pw > 0.0f && (pw > 30.5f || ph > 30.5f)) {
        const float m00 = std::fabs(rdv<float>(pane + kPaneGlbMtx)), m03 = rdv<float>(pane + kPaneGlbMtx + 0xc);
        const int o = rdv<uint8_t>(pane + kPaneBase) & 3;
        const float left = m03 + m00 * (o == 1 ? 0.0f : o == 2 ? -pw : -0.5f * pw);
        if (std::isfinite(left) && m00 > 0.0f) {
            b.l = std::min(b.l, left);
            b.r = std::max(b.r, left + m00 * pw);
            ++b.n;
        }
    }
    if (depth > 12) return;
    for (int n = 0; node && node != head && n < 256; ++n, node = rdv<uint64_t>(node + 8)) hud_box(node - 8, depth + 1, b, budget);
}

// Sides are decided where the pieces really are on screen, not from the authored tree: the game and its animations place many of them
// at run time (the hub minimap's root children are all at x 0 after Build). Every 15 frames each root child not yet decided gets the box
// its visible subtree was drawn in: wholly left of the centre and reaching past -480 is left, the mirror right; a box across the centre
// opens the pane (its children decide, three levels); anything else stays; nothing drawn waits. Children added to the root later join;
// a moved pane that leaves its parent (destroyed) is dropped, except a root piece the game's fade moves into its "__NewRoot__" and
// back, which is followed (hook_hud_calc). A piece under that pane waits while the fade has it moved or scaled.
// The pane and its parents up to the layout's root at scale 1 and full alpha (u8 at +0x59): not mid-way through an In animation.
bool hud_at_rest(const Hud::Owned& o, uint64_t pane) {
    for (int i = 0; i < 8 && guest_ptr(pane) && pane != o.root; ++i, pane = rdv<uint64_t>(pane + kPaneParent))
        if (!mem::is_mapped(pane, 0xd0) || rdv<float>(pane + kPaneScale) != 1.0f || rdv<float>(pane + kPaneScale + 4) != 1.0f ||
            rdv<uint8_t>(pane + 0x59) != 255)
            return false;
    return true;
}

void hud_classify(Hud& H, Hud::Owned& o) {
    hud_add_children(o, o.root, 0);
    const size_t count = o.cands.size();
    for (size_t i = 0; i < count; ++i) {
        if (o.cands[i].side != 0) continue;
        const Hud::Cand c0 = o.cands[i];          // a copy: hud_add_children may grow the vector
        if (c0.depth == 0 && guest_ptr(c0.pane)) {   // under the fade's "__NewRoot__" while it is moved or scaled: not where it rests
            const uint64_t up = rdv<uint64_t>(c0.pane + kPaneParent);
            if (up != o.root && guest_ptr(up) && hud_fade_root(o, up) &&
                (rdv<float>(up + kPaneTranslate) != 0.0f || rdv<float>(up + kPaneScale) != 1.0f))
                continue;
        }
        if (c0.settle && !hud_at_rest(o, c0.pane)) continue;
        Box b;
        int budget = 512;
        hud_box(c0.pane, 0, b, budget);
        if (!b.n) {
            if (c0.depth == 0 && o.frames % 600 == 2 && hud_log()) {   // a root child still waiting: why (hidden, or nothing drawable)
                char nm[25];
                pane_name(c0.pane, nm);
                NXLOG_I(kTag, "ultrawide_hud: '%s' (layout 0x%llx) not drawn yet (visible %d)", nm, static_cast<unsigned long long>(o.layout),
                        rdv<uint8_t>(c0.pane + kPaneFlags) & 1);
            }
            continue;
        }
        const float shift = (c0.set ? c0.ours - c0.game : 0.0f) + (o.root_set ? o.root_ours - o.root_game : 0.0f);
        b.l -= shift;
        b.r -= shift;
        int side = 2;
        if (b.r <= 10.0f && b.l < -480.0f) side = -1;
        else if (b.l >= -10.0f && b.r > 480.0f) side = 1;
        const bool opened = side == 2 && b.l < 0.0f && b.r > 0.0f && c0.depth < 3;   // across the centre: its children decide
        o.cands[i].side = side;
        if (opened) hud_add_children(o, c0.pane, c0.depth + 1, c0.settle);
        const Hud::Cand& c = o.cands[i];
        if (hud_log()) {
            char nm[25];
            pane_name(c.pane, nm);
            NXLOG_I(kTag, "ultrawide_hud: %*s'%s' drawn x %.0f..%.0f (%d panes): %s", c.depth * 2, "", nm, b.l, b.r, b.n,
                    c.side < 0 ? "to the left edge" : c.side == 1 ? "to the right edge" : opened ? "opened" : "stays");
        }
        if ((c.side == -1 || c.side == 1) && first(kCHud))
            NXLOG_I(kTag, "ultrawide_hud: HUD pieces moved %.0f layout units out to the edges", H.d);
    }
}

// census (with ultrawide_hud_log): one line per root child of a layout on no list, once it has drawn, and every picture at least 1500
// layout units wide under it (name, parent, size, vtable): which layout a piece of the screen belongs to, for the lists above.
void hud_census_walk(uint64_t pane, int depth, int& budget) {
    if (--budget < 0 || !guest_ptr(pane) || !mem::is_mapped(pane, 0xd0)) return;
    const float pw = rdv<float>(pane + kPaneSize), m00 = std::fabs(rdv<float>(pane + kPaneGlbMtx));
    if (pw * m00 >= 1500.0f && hud_log()) {
        char nm[25], pn[25];
        pane_name(pane, nm);
        pane_name(rdv<uint64_t>(pane + kPaneParent), pn);
        NXLOG_I(kTag, "ultrawide_hud:   wide pane '%s' under '%s' %.0fx%.0f scale %.2f at %.0f,%.0f vtable 0x%llx visible %d", nm, pn, pw,
                rdv<float>(pane + kPaneSize + 4), m00, rdv<float>(pane + kPaneGlbMtx + 0xc), rdv<float>(pane + kPaneGlbMtx + 0x1c),
                static_cast<unsigned long long>(rdv<uint64_t>(pane) - ws().base), rdv<uint8_t>(pane + kPaneFlags) & 1);
    }
    if (depth > 12) return;
    const uint64_t head = pane + kPaneChildHead;
    uint64_t node = rdv<uint64_t>(head + 8);
    for (int n = 0; node && node != head && n < 256; ++n, node = rdv<uint64_t>(node + 8)) hud_census_walk(node - 8, depth + 1, budget);
}
bool hud_census(Hud::Owned& o) {                  // true: done (logged at its 30th frame and again at its 600th: pieces come later)
    if (o.frames != 30 && o.frames != 600) return false;
    const uint64_t head = o.root + kPaneChildHead;
    uint64_t node = rdv<uint64_t>(head + 8);
    for (int n = 0; node && node != head && n < 64; ++n, node = rdv<uint64_t>(node + 8)) {
        Box b;
        int budget = 512;
        hud_box(node - 8, 0, b, budget);
        if (b.n && hud_log()) {
            char nm[25];
            pane_name(node - 8, nm);
            NXLOG_I(kTag, "ultrawide_hud: census layout 0x%llx: '%s' drawn x %.0f..%.0f (%d panes)", static_cast<unsigned long long>(o.layout), nm,
                    b.l, b.r, b.n);
        }
    }
    int budget = 1024;
    hud_census_walk(o.root, 0, budget);
    return o.frames >= 600;
}

// ---- the Perch quiz frame in three slices ---------------------------------------------------------------------------------------------------
// With `fill` the quiz layout (kZoomLayouts) was zoomed by k as one piece, so its frame (one 2560x1440 picture 'Bg' at scale 0.75, the
// ornaments on its sides) covered the screen but lost its top and bottom (#357 follow-up: "stretched vertically"). Instead the frame is
// drawn at its own height in three slices: its left and right kSliceSide of the texture unscaled at the output's edges, the middle (open,
// the scene shows through) stretched between them; the orbs on the left ornament (N_Icon) and the key guide (L_Key) move out with the left
// slice. nn::ui2d draws a picture from a per-frame constant block (model-view at +0x40, the first texture's corner UVs at +0xe0, four
// vec4: top-left, top-right, bottom-left, bottom-right) the material's offset (+0x30) names in the draw info's ring (Calculate's 0x58bda0
// allocates it): at Calculate's end two more blocks are taken from the same ring and edited, and the pane's DrawSelf is called once more
// for each with the material pointing at it. This port's own.
constexpr float kSliceSide = 0.30f;               // of the frame's width, each side kept unscaled (the ornaments)
constexpr uint64_t kPaneMaterial = 0xd8;          // nn::ui2d::Picture: its material
constexpr uint64_t kMatBlock = 0x30;              // nn::ui2d::Material: u32, this frame's constant block offset in the ring
constexpr uint64_t kMatExtra = 0x38;              // ... the user shader's block sizes ([+0] extra bytes after 0x230), or null
constexpr uint64_t kInfoRes = 0xc8;               // the draw info's graphics resource (ring at +0x38 / +0x40 / +0x48 / +0x18)
constexpr uint64_t kInfoAlign = 0xb8;             // ... its device ([+0x68] the constant buffer alignment)
constexpr const char* kSliceMove[] = {"N_Icon", "L_Key"};
constexpr uint32_t kSliceMark = 0xffffffffu;     // put in the material's block offset before Calculate: still there after it, no block was taken
constexpr int kSliceGiveUp = 20;                  // layout Calculates without the frame found, or the Calculate-end hook never run, before zooming
constexpr int kSliceFailUp = 240;                 // frame Calculates in a row that took a block and made no slices (not 16:9 on screen, ring full)
struct Slice {
    std::mutex mu;
    std::atomic<uint64_t> hot{0};                 // = pane, read without the lock by the hooks every picture runs through
    std::atomic<bool> end_seen{false};            // the Calculate-end hook has run for some picture (it is in the lifted game code)
    uint64_t layout = 0;                          // the quiz layout this follows (one at a time; another one is zoomed)
    uint64_t pane = 0;                            // the frame ('Bg' under its root)
    uint32_t pre = 0;                             // the material's block offset before this Calculate
    bool marked = false;                          // ... and kSliceMark put there
    uint32_t mid = 0, side[2] = {};               // this frame's blocks: the game's (now the middle) and the left and right slices
    bool ready = false;                           // this frame is drawn in slices
    bool shown = false;                           // the last Calculate made slices: the orbs and key guide go out with the left one
    int misses = 0;                               // layout Calculates in a row with no frame, or before the end hook has ever run
    int fails = 0;                                // frame Calculates in a row that took a block and made no slices
    bool zoomed = false;                          // given up: the quiz zoomed as one piece (hud_apply_zoom)
    float game[2] = {}, ours[2] = {};             // kSliceMove: the translate x the game set, and ours
    uint64_t moved[2] = {};
    bool logged = false, dumped = false;
};
Slice& slc() {
    static Slice s;
    return s;
}

void slice_forget(uint64_t layout) {
    Slice& S = slc();
    std::lock_guard<std::mutex> lk(S.mu);
    if (S.layout != layout) return;
    S.hot.store(0, std::memory_order_relaxed);
    S.layout = S.pane = 0, S.marked = S.ready = S.shown = S.zoomed = false, S.misses = S.fails = 0, S.moved[0] = S.moved[1] = 0;
}

void hud_apply_zoom(Hud& H, Hud::Owned& o);   // below
// The quiz layout's Calculate (under H.mu, before its root pane's): finds the frame, and moves the orbs and key guide out with the left
// slice while the frame is drawn in slices; puts them back otherwise. Another quiz layout at the same time, a frame not found, or one
// that makes no slices for kSliceGiveUp Calculates (hooks not in the lifted game code, another layout from a mod) is zoomed as before.
// The orbs and key guide out with the left slice (out) or where the game put them, following the game's own writes (under S.mu).
void slice_place(Slice& S, bool out) {
    const float d = 960.0f * (ws().k - 1.0f);
    for (int i = 0; i < 2; ++i) {
        const uint64_t pane = S.moved[i];
        if (!guest_ptr(pane) || !mem::is_mapped(pane, 0xd0) || !pane_named(pane, kSliceMove[i])) continue;
        const float cur = rdv<float>(pane + kPaneTranslate);
        if (cur != S.ours[i]) S.game[i] = cur;
        S.ours[i] = out ? S.game[i] - d : S.game[i];
        if (cur != S.ours[i]) {
            wrv<float>(pane + kPaneTranslate, S.ours[i]);
            wrv<uint8_t>(pane + kPaneFlags, rdv<uint8_t>(pane + kPaneFlags) | 0x10);
        }
    }
}

void slice_give_up(Slice& S, const char* why) {   // under S.mu: this layout zoomed from now on, the orbs back where the game put them
    slice_place(S, false);
    S.zoomed = true, S.pane = 0, S.shown = S.ready = false;
    S.hot.store(0, std::memory_order_relaxed);
    NXLOG_W(kTag, "ultrawide: the Perch quiz's frame %s: the quiz zoomed as one piece instead", why);
}

// The quiz layout's Calculate (under H.mu, before its root pane's): finds the frame (a root child, or under the game's UI fade pane), and
// keeps the orbs and key guide where the last frame put them (the frame's Calculate end, which runs before theirs, decides each frame).
// Another quiz layout at the same time, or a frame that is not found or makes no slices (hooks not in the lifted game code, a mod's
// layout), is zoomed as before.
void hud_slice_layout(Hud& H, Hud::Owned& o) {
    Slice& S = slc();
    std::unique_lock<std::mutex> lk(S.mu);
    if (!S.layout) S.layout = o.layout;
    if (S.layout != o.layout || S.zoomed) {
        lk.unlock();
        hud_apply_zoom(H, o);
        return;
    }
    if (o.zoom_set) {                             // zoomed while another quiz layout had the slices: the game's scale back
        wrv<float>(o.root + kPaneScale, o.game_sx);
        wrv<float>(o.root + kPaneScale + 4, o.game_sy);
        wrv<uint8_t>(o.root + kPaneFlags, rdv<uint8_t>(o.root + kPaneFlags) | 0x10);
        o.zoom_set = false;
    }
    uint64_t bg = 0;
    auto scan = [&](uint64_t parent, auto& self, int depth) -> void {
        const uint64_t head = parent + kPaneChildHead;
        uint64_t node = rdv<uint64_t>(head + 8);
        for (int n = 0; node && node != head && n < 64; ++n, node = rdv<uint64_t>(node + 8)) {
            const uint64_t pane = node - 8;
            if (!guest_ptr(pane) || !mem::is_mapped(pane, 0xd0)) break;
            if (depth == 0 && hud_fade_root(o, pane)) self(pane, self, 1);
            if (pane_named(pane, "Bg")) bg = pane;
            for (int i = 0; i < 2; ++i)
                if (pane_named(pane, kSliceMove[i]) && S.moved[i] != pane) {
                    S.moved[i] = pane;
                    S.game[i] = S.ours[i] = rdv<float>(pane + kPaneTranslate);
                }
        }
    };
    scan(o.root, scan, 0);
    slice_place(S, S.shown);
    if (bg != S.pane) S.pane = bg, S.ready = false, S.hot.store(bg, std::memory_order_relaxed);
    // the end hook never runs (not in the lifted game code), or the frame is not found
    S.misses = S.end_seen.load(std::memory_order_relaxed) && bg ? 0 : S.misses + 1;
    if (S.misses >= kSliceGiveUp) slice_give_up(S, bg ? "is never calculated by the hooked code" : "is not found");
    else if (S.fails >= kSliceFailUp) slice_give_up(S, "made no slices for a while");
}

// A constant block of `size` bytes from the draw info's ring, as 0x58bda0 takes one; false when the ring is full.
bool slice_take(uint64_t res, uint64_t size, uint32_t* off) {
    const uint8_t fl = rdv<uint8_t>(res);
    uint64_t old, now, base;
    if (fl & 1) {                                 // shared by threads: the cursor and its base are behind pointers, the add atomic
        const uint64_t pc = rdv<uint64_t>(res + 0x40), pb = rdv<uint64_t>(res + 0x48);
        if (!guest_ptr(pc) || !guest_ptr(pb)) return false;
        old = __atomic_fetch_add(reinterpret_cast<uint64_t*>(pc), size, __ATOMIC_SEQ_CST);
        now = __atomic_load_n(reinterpret_cast<uint64_t*>(pc), __ATOMIC_ACQUIRE);
        base = __atomic_load_n(reinterpret_cast<uint64_t*>(pb), __ATOMIC_ACQUIRE);
    } else {
        old = rdv<uint64_t>(res + 0x40);
        now = old + size;
        wrv<uint64_t>(res + 0x40, now);
        base = rdv<uint64_t>(res + 0x48);
        if (fl & 2) {
            *off = static_cast<uint32_t>(old);
            return true;
        }
    }
    if (base + now > rdv<uint64_t>(res + 0x18)) return false;   // the game would wrap to 0 here; the slices are left out instead
    *off = static_cast<uint32_t>(old);
    return true;
}

// Picture::Calculate after its LoadMtx (hook_picture_calc): the frame's block offset before Calculate takes this frame's.
// Calculate writes the offset of the block it takes (0x58bda0); when it takes none (0x58fd20: not drawn), the mark is still there after it.
void slice_before_calc(uint64_t pane) {
    Slice& S = slc();
    // the mark only once the end hook is known to run: never left for DrawSelf to bind
    if (!hd().slice || !pane || pane != S.hot.load(std::memory_order_relaxed) || !S.end_seen.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lk(S.mu);
    if (pane != S.pane) return;
    const uint64_t mat = rdv<uint64_t>(pane + kPaneMaterial);
    if (!guest_ptr(mat)) return;
    S.pre = rdv<uint32_t>(mat + kMatBlock);
    wrv<uint32_t>(mat + kMatBlock, kSliceMark);
    S.marked = true;
    S.ready = false;
}

void hook_slice_calc_end(::Ctx* c, uint64_t, void*) {
    Slice& S = slc();
    const uint64_t pane = c->x[19], info = c->x[20];
    if (!S.end_seen.load(std::memory_order_relaxed)) S.end_seen.store(true, std::memory_order_relaxed);
    if (!hd().slice || !pane || pane != S.hot.load(std::memory_order_relaxed) || !guest_ptr(info)) return;
    std::lock_guard<std::mutex> lk(S.mu);
    if (pane != S.pane || !S.marked) return;
    S.marked = false;
    const uint64_t mat = rdv<uint64_t>(pane + kPaneMaterial), res = rdv<uint64_t>(info + kInfoRes);
    if (!guest_ptr(mat)) return;
    const uint32_t mid = rdv<uint32_t>(mat + kMatBlock);
    if (mid == kSliceMark) {                      // no block this frame (not drawn): the game's offset back
        wrv<uint32_t>(mat + kMatBlock, S.pre);
        return;
    }
    // from here every return but the last makes no slices: the orbs go back before their own Calculate (they come after the frame)
    struct Fail {
        Slice& s;
        bool ok = false;
        ~Fail() {
            if (ok) return;
            s.shown = false, ++s.fails;
            slice_place(s, false);
        }
    } fail{S};
    const uint64_t ring = guest_ptr(res) ? rdv<uint64_t>(res + 0x38) : 0;
    if (!guest_ptr(ring)) return;
    const uint64_t ext = rdv<uint64_t>(mat + kMatExtra), dev = rdv<uint64_t>(info + kInfoAlign);
    const uint64_t bytes = 0x230 + (guest_ptr(ext) ? rdv<uint32_t>(ext) : 0);
    const uint64_t align = guest_ptr(dev) ? rdv<uint64_t>(dev + 0x68) : 0;
    if (!align || (align & (align - 1)) || align > 0x10000 || bytes > 0x4000) return;
    const uint64_t size = (bytes + align - 1) & ~(align - 1);
    const uint64_t blk = ring + mid;
    // the model-view's x row maps the quad's local x; a picture turned or sheared, or not 16:9-wide on screen, is left alone
    const float m00 = rdv<float>(blk + 0x40), m01 = rdv<float>(blk + 0x44), m03 = rdv<float>(blk + 0x4c);
    const float pw = rdv<float>(pane + kPaneSize);
    const int hpos = rdv<uint8_t>(pane + kPaneBase) & 3;
    const float lx = hpos == 1 ? 0.0f : hpos == 2 ? -pw : -0.5f * pw;   // the quad's left edge, local
    const float xl = m03 + m00 * lx, xr = xl + m00 * pw;
    if (!S.dumped) {
        S.dumped = true;
        float uv[16];
        for (int i = 0; i < 16; ++i) uv[i] = rdv<float>(blk + 0xe0 + 4 * i);
        NXLOG_I(kTag, "ultrawide: Perch frame block: x row %.3f %.3f %.3f %.3f, size %.0f (base %d), drawn x %.1f..%.1f; uv0 %.3f,%.3f,%.3f,%.3f | "
                      "%.3f,%.3f,%.3f,%.3f | %.3f,%.3f,%.3f,%.3f | %.3f,%.3f,%.3f,%.3f; half size %.1f,%.1f at %.1f,%.1f",
                m00, m01, rdv<float>(blk + 0x48), m03, pw, hpos, xl, xr, uv[0], uv[1], uv[2], uv[3], uv[4], uv[5], uv[6], uv[7], uv[8], uv[9],
                uv[10], uv[11], uv[12], uv[13], uv[14], uv[15], rdv<float>(blk + 0x210), rdv<float>(blk + 0x214), rdv<float>(blk + 0x218),
                rdv<float>(blk + 0x21c));
    }
    if (!(m00 > 0.0f) || m01 != 0.0f || !(pw > 0.0f) || std::fabs(xl + 960.0f) > 4.0f || std::fabs(xr - 960.0f) > 4.0f) return;
    uint32_t off[2];
    if (!slice_take(res, size, &off[0]) || !slice_take(res, size, &off[1])) return;
    const float d = 960.0f * (ws().k - 1.0f), ws_ = xr - xl, f = kSliceSide;
    // slice: the texture's [u0, u1] drawn over [x0, x1]
    auto put = [&](uint64_t b, float u0, float u1, float x0, float x1) {
        const float a = (x1 - x0) / pw;
        wrv<float>(b + 0x40, a);
        wrv<float>(b + 0x4c, x0 - a * lx);
        float q[16];
        for (int i = 0; i < 16; ++i) q[i] = rdv<float>(blk + 0xe0 + 4 * i);   // the game's corners (the middle block is edited last)
        for (int i = 0; i < 4; ++i) {
            wrv<float>(b + 0xe0 + 4 * i, q[i] + (q[4 + i] - q[i]) * u0);                 // top-left
            wrv<float>(b + 0xf0 + 4 * i, q[i] + (q[4 + i] - q[i]) * u1);                 // top-right
            wrv<float>(b + 0x100 + 4 * i, q[8 + i] + (q[12 + i] - q[8 + i]) * u0);       // bottom-left
            wrv<float>(b + 0x110 + 4 * i, q[8 + i] + (q[12 + i] - q[8 + i]) * u1);       // bottom-right
        }
    };
    for (int i = 0; i < 2; ++i) std::memcpy(reinterpret_cast<void*>(ring + off[i]), reinterpret_cast<const void*>(blk), bytes);
    put(ring + off[0], 0.0f, f, xl - d, xl - d + f * ws_);
    put(ring + off[1], 1.0f - f, 1.0f, xr + d - f * ws_, xr + d);
    put(blk, f, 1.0f - f, xl - d + f * ws_, xr + d - f * ws_);
    S.mid = mid, S.side[0] = off[0], S.side[1] = off[1], S.ready = true, S.shown = true, S.fails = 0;
    fail.ok = true;
    slice_place(S, true);
    if (!S.logged) {
        S.logged = true;
        NXLOG_I(kTag, "ultrawide: Perch quiz frame drawn in three slices: sides %.0f%% of it unscaled at x %.0f and %.0f, the middle stretched "
                      "(ultrawide_images = fill)", 100.0 * f, xl - d, xr + d);
    }
}

// Pane::Draw's call to DrawSelf: the frame drawn once more for each side slice, then (the game's call) the middle.
void hook_slice_draw(::Ctx* c, uint64_t, void*) {
    Slice& S = slc();
    const uint64_t pane = c->x[0];
    if (!hd().slice || !pane || pane != S.hot.load(std::memory_order_relaxed)) return;
    uint32_t side[2], mid;
    uint64_t mat;
    {
        std::lock_guard<std::mutex> lk(S.mu);
        if (pane != S.pane) return;
        mat = rdv<uint64_t>(pane + kPaneMaterial);
        if (S.marked && guest_ptr(mat) && rdv<uint32_t>(mat + kMatBlock) == kSliceMark) {   // a Calculate that never reached its end
            wrv<uint32_t>(mat + kMatBlock, S.pre);
            S.marked = false;
            return;
        }
        if (!S.ready || !guest_ptr(mat) || rdv<uint32_t>(mat + kMatBlock) != S.mid) return;
        side[0] = S.side[0], side[1] = S.side[1], mid = S.mid;
    }
    const uint64_t fn = c->x[8], info = c->x[1], cmd = c->x[2];
    for (uint32_t off : side) {
        wrv<uint32_t>(mat + kMatBlock, off);
        call_keep(c, fn, pane, info, cmd, c->x[3], c->x[4]);
    }
    wrv<uint32_t>(mat + kMatBlock, mid);
}

// ---- the world map art's soft edge -----------------------------------------------------------------------------------------------------
// The world map's art (Common_Map's Img00, kept at 16:9 by keep_16_9 at the right edge) ended in a hard line against the side band: the
// picture is drawn through a mask texture (Map_MaskImg00..02, BC3, swapped by the map's animations) whose alpha gives its cloudy edges,
// and the mask is opaque up to its edge where the art ran off the 16:9 screen. Those opaque outer columns are faded here, in the mask's
// blocks as they are uploaded (nxrt/tex_block_edit.h): alpha falls to 0 over the last kFadeShare of the texture's width at an edge whose
// outermost column is opaque, on the right only (the side the art meets the band; an opaque left edge would sit inside the screen). The art then fades out however the game draws it (its masked material does not take the Pane::Draw path
// the Perch slices use). This port's own.
constexpr float kFadeShare = 120.0f / 1480.0f;    // 120 layout units of the 1480-wide art
constexpr int kBc3Unorm = 137, kBc3Srgb = 138;    // VkFormat
constexpr struct { uint32_t w, h; } kFadeMasks[] = {{1194, 672}, {894, 738}, {1700, 1080}};   // Map_MaskImg00, 01, 02
bool fade_on = false;                             // [fefw] ultrawide_map_edge = soft and no skip of `fade`
// Masks are known by format and size, and only one whose left edge is see-through and right edge opaque is faded (an opaque picture of
// the same size is left alone).

void bc3_alpha_get(const uint8_t* b, uint8_t a[16]) {
    uint8_t pal[8] = {b[0], b[1]};
    if (b[0] > b[1])
        for (int i = 1; i < 7; ++i) pal[i + 1] = static_cast<uint8_t>(((7 - i) * b[0] + i * b[1] + 3) / 7);
    else {
        for (int i = 1; i < 5; ++i) pal[i + 1] = static_cast<uint8_t>(((5 - i) * b[0] + i * b[1] + 2) / 5);
        pal[6] = 0, pal[7] = 255;
    }
    uint64_t bits = 0;
    for (int i = 0; i < 6; ++i) bits |= static_cast<uint64_t>(b[2 + i]) << (8 * i);
    for (int i = 0; i < 16; ++i) a[i] = pal[(bits >> (3 * i)) & 7];
}
void bc3_alpha_put(uint8_t* b, const uint8_t a[16]) {   // 8-value mode between the block's own lowest and highest alpha
    uint8_t lo = 255, hi = 0;
    for (int i = 0; i < 16; ++i) lo = std::min(lo, a[i]), hi = std::max(hi, a[i]);
    uint64_t bits = 0;
    if (hi == lo) {
        b[0] = hi, b[1] = lo;
    } else {
        uint8_t pal[8] = {hi, lo};
        for (int i = 1; i < 7; ++i) pal[i + 1] = static_cast<uint8_t>(((7 - i) * hi + i * lo + 3) / 7);
        for (int i = 0; i < 16; ++i) {
            int best = 0;
            for (int k = 1; k < 8; ++k)
                if (std::abs(pal[k] - a[i]) < std::abs(pal[best] - a[i])) best = k;
            bits |= static_cast<uint64_t>(best) << (3 * i);
        }
        b[0] = hi, b[1] = lo;
    }
    for (int i = 0; i < 6; ++i) b[2 + i] = static_cast<uint8_t>(bits >> (8 * i));
}

bool fade_match(const nxrt::gfx::TexBlockReq& r, void*) {
    if (r.vk_format != kBc3Unorm && r.vk_format != kBc3Srgb) return false;
    for (const auto& m : kFadeMasks)
        if (r.width == m.w && r.height == m.h) return true;
    return false;
}
bool fade_edit(const nxrt::gfx::TexBlockReq& r, uint8_t* blk, size_t size, void*) {
    const uint32_t bw = (r.width + 3) / 4, bh = (r.height + 3) / 4;
    if (size < static_cast<size_t>(bw) * bh * 16 || r.width < 64) return false;
    const uint32_t fw = std::max<uint32_t>(4, static_cast<uint32_t>(r.width * kFadeShare + 0.5f));
    {   // a mask, not an opaque picture: its left edge column has see-through texels (the clouds)
        uint8_t a[16];
        bool clear = false;
        for (uint32_t by = 0; by < bh && !clear; ++by) {
            bc3_alpha_get(blk + static_cast<size_t>(by) * bw * 16, a);
            for (uint32_t y = 0; y < 4; ++y) clear = clear || (by * 4 + y < r.height && a[y * 4] < 128);
        }
        if (!clear) return false;
    }
    bool any = false;
    for (int side = 1; side < 2; ++side) {        // the right edge only (0 would be the left)
        const uint32_t edge_x = side ? r.width - 1 : 0;
        bool opaque = true;
        uint8_t a[16];
        for (uint32_t by = 0; by < bh && opaque; ++by) {
            bc3_alpha_get(blk + (static_cast<size_t>(by) * bw + edge_x / 4) * 16, a);
            for (uint32_t y = 0; y < 4; ++y)
                if (by * 4 + y < r.height && a[y * 4 + edge_x % 4] < 250) opaque = false;
        }
        if (!opaque) continue;
        const uint32_t x0 = side ? r.width - fw : 0, x1 = side ? r.width : fw;
        for (uint32_t by = 0; by < bh; ++by)
            for (uint32_t bx = x0 / 4; bx <= (x1 - 1) / 4; ++bx) {
                uint8_t* b = blk + (static_cast<size_t>(by) * bw + bx) * 16;
                bc3_alpha_get(b, a);
                bool changed = false;
                for (uint32_t i = 0; i < 16; ++i) {
                    const uint32_t x = bx * 4 + i % 4;
                    if (x < x0 || x >= x1) continue;
                    const float e = (static_cast<float>(side ? r.width - 1 - x : x) + 0.5f) / static_cast<float>(fw);   // 0 at the edge
                    const float t = std::clamp(e, 0.0f, 1.0f), f = t * t * (3.0f - 2.0f * t);
                    const uint8_t v = static_cast<uint8_t>(a[i] * f + 0.5f);
                    changed = changed || v != a[i];
                    a[i] = v;
                }
                if (changed) bc3_alpha_put(b, a);   // blocks left as they are keep the game's own encoding
            }
        any = true;
        NXLOG_I(kTag, "ultrawide: world map art mask %ux%u: its opaque %s edge fades out over %u texels", r.width, r.height, side ? "right" : "left", fw);
    }
    return any;
}

void hud_apply_zoom(Hud& H, Hud::Owned& o) {
    const float sx = rdv<float>(o.root + kPaneScale), sy = rdv<float>(o.root + kPaneScale + 4);
    if (!(o.zoom_set && sx == o.ours_sx && sy == o.ours_sy)) o.game_sx = sx, o.game_sy = sy;
    o.ours_sx = o.game_sx * H.zoom;
    o.ours_sy = o.game_sy * H.zoom;
    o.zoom_set = true;
    if (sx != o.ours_sx || sy != o.ours_sy) {
        wrv<float>(o.root + kPaneScale, o.ours_sx);
        wrv<float>(o.root + kPaneScale + 4, o.ours_sy);
        wrv<uint8_t>(o.root + kPaneFlags, rdv<uint8_t>(o.root + kPaneFlags) | 0x10);
    }
    if (first(kCZoom)) NXLOG_I(kTag, "ultrawide: a layout zoomed as one piece by %.4f (its full-screen frame and the pieces in it together)", H.zoom);
}

void hook_hud_calc(::Ctx* c, uint64_t, void*) {
    Hud& H = hd();
    if (H.tracked.load(std::memory_order_relaxed) <= 0) return;
    const uint64_t layout = c->x[19] - kUiToNnLayout;
    std::lock_guard<std::mutex> lk(H.mu);
    for (size_t i = 0; i < H.owned.size(); ++i) {
        Hud::Owned& o = H.owned[i];
        if (o.layout != layout) continue;
        ++o.frames;
        if (o.census) {
            if (hud_census(o)) {
                H.owned.erase(H.owned.begin() + static_cast<std::ptrdiff_t>(i));
                hud_counts(H);
            }
            return;
        }
        if (o.zoom) {
            if (H.slice) hud_slice_layout(H, o);
            else hud_apply_zoom(H, o);
            return;
        }
        if (o.frames % 15 == 2) {                 // from the second frame: the first Calculate after Build has no matrices yet
            const bool was = o.sided();
            hud_classify(H, o);
            if (o.sided() != was) hud_counts(H);
        }
        if (o.whole) {
            int side = 0;
            for (const auto& m : o.cands)
                if (m.side == -1 || m.side == 1) side = side ? side : m.side;
            if (!side) return;
            const float cur = rdv<float>(o.root + kPaneTranslate);
            if (!(o.root_set && cur == o.root_ours)) o.root_game = cur;
            o.root_ours = o.root_game + static_cast<float>(side) * H.d;
            o.root_set = true;
            if (cur != o.root_ours) {
                wrv<float>(o.root + kPaneTranslate, o.root_ours);
                wrv<uint8_t>(o.root + kPaneFlags, rdv<uint8_t>(o.root + kPaneFlags) | 0x10);
            }
            return;
        }
        for (auto& m : o.cands) {
            if (m.side != -1 && m.side != 1) continue;
            if (!hud_still_child(m.parent, m.pane)) {
                // A root piece the fade moved between the root and its "__NewRoot__" is followed; anything else the game destroyed or
                // moved elsewhere is never written again.
                const uint64_t now = guest_ptr(m.pane) && mem::is_mapped(m.pane, 0xd0) ? rdv<uint64_t>(m.pane + kPaneParent) : 0;
                const bool followed = m.depth == 0 && guest_ptr(now) && mem::is_mapped(now, 0xd0) &&
                                      (now == o.root || hud_fade_root(o, now)) && hud_still_child(now, m.pane);
                if (!followed) {
                    m.side = 3;
                    continue;
                }
                m.parent = now;
            }
            const float cur = rdv<float>(m.pane + kPaneTranslate);
            if (!(m.set && cur == m.ours)) m.game = cur;
            m.ours = m.game + static_cast<float>(m.side) * H.d;
            m.set = true;
            if (cur != m.ours) {
                wrv<float>(m.pane + kPaneTranslate, m.ours);
                wrv<uint8_t>(m.pane + kPaneFlags, rdv<uint8_t>(m.pane + kPaneFlags) | 0x10);
            }
        }
        return;
    }
}

// Only while a HUD layout with moved pieces is up (menus alone keep the 16:9 bounds).
// help balloon (0x18d9860): s5 = -960 before the left test, s1 = 960 for the left push, s2 = 960 before the right test, s2 = -960 for the right push
void hook_help_lo(::Ctx* c, uint64_t, void*) {
    if (hd().live.load(std::memory_order_relaxed) > 0) c->v[5].f[0] -= hd().d;
}
void hook_help_lo_push(::Ctx* c, uint64_t, void*) {
    if (hd().live.load(std::memory_order_relaxed) > 0) c->v[1].f[0] += hd().d;
}
void hook_help_hi(::Ctx* c, uint64_t, void*) {
    if (hd().live.load(std::memory_order_relaxed) > 0) c->v[2].f[0] += hd().d;
}
void hook_help_hi_push(::Ctx* c, uint64_t, void*) {
    if (hd().live.load(std::memory_order_relaxed) > 0) c->v[2].f[0] -= hd().d;
}
// help cursor (0x18e2ea0): before `fcmp s2, s0`, s1 / s2 = its x bounds (+0x10c / +0x114)
// The game pointer (0x19c6ea0: x += the mouse's move, clamped to 0..1920 UI units, stored at +0xdc of the pointer manager) reaches d past
// each 16:9 edge, where the moved HUD pieces are, while a HUD layout with moved pieces is up (menus alone keep the game's clamp). The sum
// is kept before the clamp and stored, clamped to -d..1920 + d, after it.
thread_local int32_t t_ptr_x = 0;
void hook_ptr_sum(::Ctx* c, uint64_t, void*) { t_ptr_x = static_cast<int32_t>(c->x[9]) + static_cast<int32_t>(c->x[8]); }
void hook_ptr_store(::Ctx* c, uint64_t, void*) {
    if (hd().live.load(std::memory_order_relaxed) <= 0) return;
    const int32_t d = static_cast<int32_t>(hd().d);
    wrv<int32_t>(c->x[19] + 0xdc, std::clamp(t_ptr_x, -d, 1920 + d));
}

void hook_help_cursor(::Ctx* c, uint64_t, void*) {
    if (hd().live.load(std::memory_order_relaxed) <= 0 || !(c->v[1].f[0] < 0.0f && c->v[2].f[0] > 0.0f)) return;
    c->v[1].f[0] -= hd().d;
    c->v[2].f[0] += hd().d;
}

// [fefw] ultrawide_hud: 0 centre, else the HUD's kh
float hud_kh(float k) {
    std::string m = config_get_str("fefw", "ultrawide_hud", "centre");
    for (char& ch : m) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (m == "edges" || m == "edge") return k;
    if (m == "21:9" || m == "21x9") return std::min(k, 4.0f / 3.0f);
    if (m != "centre" && m != "center" && m != "off" && m != "0")
        NXLOG_W(kTag, "[fefw] ultrawide_hud = %s is not known: centre", m.c_str());
    return 0.0f;
}

// ---- 2D effects -----------------------------------------------------------------------------------------------------------------------------
struct FxCall {
    uint64_t sp = 0;        // the effect draw's frame (0: none of ours)
    uint64_t cmd = 0;       // the command wrapper the scissor went to
    int32_t w = 0, h = 0;   // its target, for the scissor at the end
    bool clipped = false;
    bool world = false;     // the 3D pass's call: its effects reach the output's edges
};
thread_local FxCall t_fx;
bool g_fx_world = false;    // [fefw] ultrawide_skip without fxworld, and the build knows the 3D pass's call

void hook_fx_ortho(::Ctx* c, uint64_t, void*) {
    Wide& w = ws();
    t_fx = FxCall();
    const uint64_t size = c->x[22], sp = c->x[31], m = sp + 0x80;
    const int32_t sw = rdv<int32_t>(size), sh = rdv<int32_t>(size + 4);
    if (sw <= 0 || sh <= 0 || static_cast<int64_t>(sw) * 9 != static_cast<int64_t>(sh) * 16) return;
    if (rdv<float>(m) != 2.0f / static_cast<float>(sw) || (rdv<uint32_t>(m + 0xc) & 0x7fffffff) != 0 || rdv<uint32_t>(m + 0x3c) != kOne) return;
    wrv<float>(m, rdv<float>(m) * w.inv_k);
    t_fx.sp = sp;
    t_fx.world = g_fx_world && rdv<uint64_t>(sp + 0xf8) == w.base + g_build.wide.kFxWorldRet;
    if (first(kCFxOrtho)) NXLOG_I(kTag, "ultrawide: 2D effect screen %dx%d: x scale /%.4f", sw, sh, w.k);
}

void hook_fx_scissor(::Ctx* c, uint64_t, void*) {
    if (!t_fx.sp || t_fx.sp != c->x[31]) return;
    const int32_t x = static_cast<int32_t>(c->x[1]), y = static_cast<int32_t>(c->x[2]), tw = static_cast<int32_t>(c->x[3]),
                  th = static_cast<int32_t>(c->x[4]);
    if (x != 0 || y != 0 || tw <= 0 || th <= 0) return;
    if (t_fx.world) {
        if (first(kCFxWorld)) NXLOG_I(kTag, "ultrawide: 2D effects of the 3D pass drawn to the output's edges (%dx%d target)", tw, th);
        return;
    }
    int32_t cx = 0, cw = tw;
    centred(tw, ws().inv_k, &cx, &cw);
    c->x[1] = static_cast<uint32_t>(cx);
    c->x[3] = static_cast<uint32_t>(cw);
    t_fx.cmd = c->x[0];
    t_fx.w = tw;
    t_fx.h = th;
    t_fx.clipped = true;
    if (first(kCFxScissor)) NXLOG_I(kTag, "ultrawide: 2D effect scissor on a %dx%d target: x %d w %d", tw, th, cx, cw);
}

void hook_fx_end(::Ctx* c, uint64_t, void*) {
    const FxCall f = t_fx;
    t_fx = FxCall();
    if (!f.clipped || f.sp != c->x[31]) return;
    if (const uint64_t fn = vfn(f.cmd, kVfScissor)) call_keep(c, fn, f.cmd, 0, 0, static_cast<uint32_t>(f.w), static_cast<uint32_t>(f.h));
}

// ---- movies ------------------------------------------------------------------------------------------------------------------------------------
struct MovieCall {
    uint64_t sp = 0;
    int32_t w = 0, h = 0;
};
thread_local MovieCall t_movie;

void hook_movie_target(::Ctx* c, uint64_t, void*) {
    t_movie = MovieCall();
    const uint64_t cmd = rdv<uint64_t>(c->x[19]);
    const int32_t tw = rdv<int32_t>(c->x[20] + 0x10), th = rdv<int32_t>(c->x[20] + 0x14);
    if (tw <= 0 || th <= 0 || static_cast<int64_t>(tw) * 9 <= static_cast<int64_t>(th) * 16) return;   // only a target wider than 16:9
    const uint64_t clear = vfn(cmd, kVfClearColor), viewport = vfn(cmd, kVfViewport), draw = vfn(cmd, kVfDraw);
    if (!clear || !viewport || !draw) return;
    // opaque black over the whole target (the scissor is the whole target here), from a colour below the guest's stack
    {
        const ::Ctx saved = *c;
        const uint64_t sp = (c->x[31] - 0x40) & ~0xfull;
        const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        std::memcpy(reinterpret_cast<void*>(sp), black, sizeof black);
        c->x[31] = sp;
        c->x[0] = cmd, c->x[1] = 0, c->x[2] = sp;
        dispatch_call(c, clear);
        *c = saved;
    }
    const int32_t inner = std::min(tw, static_cast<int32_t>(std::lround(th * 16.0 / 9.0)));
    const int32_t x = (tw - inner) / 2;
    call_keep(c, viewport, cmd, static_cast<uint32_t>(x), 0, static_cast<uint32_t>(inner), static_cast<uint32_t>(th));
    t_movie.sp = c->x[31];
    t_movie.w = tw;
    t_movie.h = th;
    if (first(kCMovie)) NXLOG_I(kTag, "ultrawide: movie on a %dx%d target: black bars, picture at x %d, %dx%d", tw, th, x, inner, th);
}

// Midhook in front of the tail call: the function's epilogue (0x1904c24..0x1904c4c), the draw as the tail call makes it, then the viewport
// back to the whole target; the draw's registers are what the caller gets.
int hook_movie_draw(::Ctx* c, uint64_t, void*) {
    const MovieCall mc = t_movie;
    t_movie = MovieCall();
    if (!mc.sp || mc.sp != c->x[31]) return 0;
    const uint64_t cmd = rdv<uint64_t>(c->x[19]);
    const uint64_t draw = vfn(cmd, kVfDraw), viewport = vfn(cmd, kVfViewport);
    if (!draw || !viewport) return 0;
    const uint64_t sp = c->x[31];
    c->x[20] = rdv<uint64_t>(sp + 0x50), c->x[19] = rdv<uint64_t>(sp + 0x58);
    c->x[25] = rdv<uint64_t>(sp + 0x20);
    c->x[22] = rdv<uint64_t>(sp + 0x40), c->x[21] = rdv<uint64_t>(sp + 0x48);
    c->x[24] = rdv<uint64_t>(sp + 0x30), c->x[23] = rdv<uint64_t>(sp + 0x38);
    c->x[29] = rdv<uint64_t>(sp + 0x10), c->x[30] = rdv<uint64_t>(sp + 0x18);
    c->x[31] = sp + 0x60;
    c->x[0] = cmd, c->x[1] = 3, c->x[2] = 0, c->x[3] = draw;
    dispatch_call(c, draw);
    call_keep(c, viewport, cmd, 0, 0, static_cast<uint32_t>(mc.w), static_cast<uint32_t>(mc.h));
    return 1;
}


// A guest pointer worth following: aligned, above the null page, and mapped.
bool guest_ptr(uint64_t v) { return v >= 0x10000 && (v & 7) == 0 && mem::is_mapped(v, 0x100); }

// ---- talk portrait shown wider: [fefw] portrait_full (on with ultrawide by default) -----------------------------------------------------------------
// The talk portrait is a Spine skeleton drawn into a texture that the talk layout's Face picture (580x580 layout pixels, left edge on the
// 16:9 edge) shows; on a wide output the art left of that square is cut although the screen has room. N layout pixels are added on the left:
//   capture  the wrapper's setup (0x19434a0) sizes the texture from the bounds of one region attachment (its slot is found by the name at
//            0x1b254e1): w = trunc(width * scale), the scale coming from the talk code (0x1806ce0, not from the attachment); the per-frame
//            ortho box, viewport, draw-back quad and bounds (0x1947dd0 via 0x194acc0) follow the same attachment's corners. So the region's
//            left corners are moved left by D = N * width / 580 skeleton units (580 layout pixels show the whole width), and the texture,
//            the box and the quad all grow with the same pixel scale. The edit is made in the region's getRTTI (0x1b450, called through the
//            vtable, so the function table wrap sees it) right before each read of the corners: from the setup's type test (return
//            address 0x1945218, the corners read at 0x194529c; x19 = the wrapper) and from the per-frame read 0x194acc0 (return address
//            0x194ad40; x19 = the wrapper + 0x550, its vector). The attachment belongs to the skeleton's data and may be shared, so the
//            corners are set per call: widened for a talk wrapper (its build callback at [[wrapper + 8] + 0x78], the copy 0x1032980 makes
//            of the talk parameters, has the vtable 0x214e580 that the talk code 0x1806bc0 gives it), as the game made them for any other
//            wrapper (the save-slot captures, 0x113a900). Only the setup call of a talk wrapper makes a new edit.
//   picture  the Face pane (under N_Face, 580x580; and the text log's 340x340 faces: any square picture showing a capture wider than
//            high, with a mask on map 1 and map 0 shown whole) gets size N + 580 and its left edge N further left once its texture map 0 holds a capture
//            texture (TextureInfo vtable 0x203f6b0) that much wider than high, so it never stretches an unwidened capture. All its maps
//            share one 0..1 texcoord quad, so the other maps (1: the face mask, 2: a pattern tiled 3x) get their texture SRT changed to
//            keep their size and place on the old 580 square: scale.x * s and translate.x + scale.x * (1 - s) / 2 with s = (580 + N) / 580
//            (the material setup 0x5892e0 makes u' = 0.5 + scale.x * (u - 0.5) + translate.x). The mask is clamped, so the new strip takes
//            its left column. The SRTs are kept as the game's values plus ours: when the game writes its own (an animation) they are
//            taken again, never compounded. The left edge is moved in the model-view the picture draws with, every frame.
// N is capped at the margin [fefw] ultrawide leaves on the left (960 * (k - 1) layout pixels); at 16:9 or with ultrawide off nothing is
// hooked. Within that, each portrait is widened only as far as its own art reaches (issue #313; Kai: the same natural size on any wide
// output, never to the screen's edge): the skeleton data's bounds (the box Spine exports around the setup pose, SkeletonData +0x130 x,
// +0x138 width; the Render slot's bone is the root: Bone +0x10 Skeleton, Skeleton +0x08 SkeletonData, Bone +0x08 BoneData with x at +0x3c
// and scaleX at +0x48; read from the constructors 0x16b40, 0x1cb60 and readSkeletonData 0x23dc0) are taken into the bone's own space, and
// the region grows by the art left of its square plus 4 % of the square (setup-pose bounds miss up to about 2 % of it, plus sway). Measured
// over the 346 portraits: most reach 0 to 90 layout pixels past the square, the most 707, so every one fits the 960 of 32:9 and its capture
// stays under 29 MiB of the UI's shared 64 MiB capture pool (the whole 960 made 33 MiB captures that found no room there). The picture
// grows by what its capture got (the texture's shape).
const auto& kRegionGetRtti = g_build.wide.kRegionGetRtti;   // the region attachment's getRTTI (vtable 0x1f8e3b8 + 0x10)
const auto& kSetupRttiRet = g_build.wide.kSetupRttiRet;   // its return address in the setup 0x19434a0 (x0 = the attachment, x19 = the wrapper, x24 = the slot)
const auto& kFrameRttiRet = g_build.wide.kFrameRttiRet;   // ... and in the per-frame corner read 0x194acc0 (x19 = the wrapper + 0x550)
const auto& kWrapperVt = g_build.wide.kWrapperVt;   // the capture wrapper's vtable (talk and save-slot alike)
const auto& kTalkCallbackVt = g_build.wide.kTalkCallbackVt;   // the talk build callback's vtable as its objects hold it
const auto& kCaptureInfoVt = g_build.wide.kCaptureInfoVt;   // the TextureInfo of a capture texture: u16 width, height at +0x10
constexpr uint64_t kRegionOffsets = 0x60;          // the region's 4 corners (x, y), bone-local, as 0x1bc10 reads them (count at +0x50)
constexpr uint64_t kBoneA = 0x78;                  // bone world transform a, b, worldX, c, d (0x17250 .. 0x17280)

struct Full {
    float n = 0.0f;            // layout pixels added on the left
    GuestFn rtti_orig = nullptr;
    bool wrapped = false;
    std::atomic<bool> tried{false};   // the wrap was attempted (full_try_wrap)
    uint32_t hook = 0;
    std::mutex mu;
    struct Region {
        uint64_t att;
        float from[4];         // the corners' x as the game made them
        float to[4];           // and as we set them for a talk wrapper
    };
    std::vector<Region> regions;
    std::vector<uint64_t> talk_wrappers;   // wrappers whose setup was a talk's: their frame reads no longer pass the callback test
    struct Value {             // a value the game owns that we change: the game's own and ours
        float game = 0, ours = 0;
        bool set = false;
        // the value to write now: the game's (taken again whenever the current one is not ours) with f applied
        template <class F> float next(float cur, F f) {
            if (!(set && cur == ours)) game = cur;
            ours = f(game);
            set = true;
            return ours;
        }
    };
    struct Pane {
        uint64_t pane;
        Value sx[3], ux[3];    // maps 1, 2: SRT scale.x, translate.x
        float wide = 0.0f;     // the width we gave the pane (0: none yet)
        float base = 580.0f;   // its square side (580 for the talk Face, 340 for the text log faces)
    };
    std::vector<Pane> panes;
    std::atomic<int> logged_capture{0}, logged_pane{0};
};
Full& fl() {
    static Full f;
    return f;
}

// [diag] portrait_log = N (0 = off): up to N lines on each talk capture's setup (widened or why not), each frame read whose corners were
// neither ours nor the game's, and each change of the Face pane's width (issue #313 test builds).
std::atomic<int>& plog_left() {
    static std::atomic<int> n{static_cast<int>(config_get_int("diag", "portrait_log", 0))};
    return n;
}
bool plog() { return plog_left().load(std::memory_order_relaxed) > 0 && plog_left().fetch_sub(1) > 0; }

// Sets the region's corners for a read by wrapper w: widened (the left ones moved D units further left along the bone's x axis) for a talk
// wrapper, as the game made them for any other. A new edit is made only with the slot (the setup's call).
void full_set_region(uint64_t att, uint64_t slot, uint64_t w, bool talk) {
    Full& F = fl();
    const uint64_t d = rdv<uint64_t>(att + kRegionOffsets);
    if (rdv<uint64_t>(att + 0x50) != 8 || !guest_ptr(d)) return;
    float x[4];
    for (int i = 0; i < 4; ++i) x[i] = rdv<float>(d + 8 * i);
    std::lock_guard<std::mutex> lk(F.mu);
    auto it = std::find_if(F.regions.begin(), F.regions.end(), [&](const Full::Region& e) { return e.att == att; });
    if (it != F.regions.end()) {
        const bool is_to = std::memcmp(x, it->to, sizeof x) == 0, is_from = std::memcmp(x, it->from, sizeof x) == 0;
        if (!slot && !(talk ? is_to : is_from) && plog())
            NXLOG_I(kTag, "portrait_log: frame read of region 0x%llx by %s wrapper 0x%llx found %s corners (x %.1f %.1f %.1f %.1f; ours %.1f..%.1f, game's "
                          "%.1f..%.1f)", static_cast<unsigned long long>(att), talk ? "a talk" : "another", static_cast<unsigned long long>(w),
                    is_to ? "our" : is_from ? "the game's" : "other", x[0], x[1], x[2], x[3], it->to[0], it->to[2], it->from[0], it->from[2]);
        if (slot && plog())
            NXLOG_I(kTag, "portrait_log: setup of %s wrapper 0x%llx: region 0x%llx already tracked (corners %s)", talk ? "a talk" : "another",
                    static_cast<unsigned long long>(w), static_cast<unsigned long long>(att), is_to ? "ours" : is_from ? "the game's" : "other");
        if (is_to || is_from) {
            const float* want = talk ? it->to : it->from;
            if (std::memcmp(x, want, sizeof x) != 0)
                for (int i = 0; i < 4; ++i) wrv<float>(d + 8 * i, want[i]);
            return;
        }
        it->att = 0;   // another attachment at this address: forget the old one
    }
    if (!talk || !guest_ptr(slot)) return;
    const auto skip = [&](const char* why) {
        if (plog())
            NXLOG_I(kTag, "portrait_log: talk capture 0x%llx, region 0x%llx (x %.1f %.1f %.1f %.1f): not widened: %s", static_cast<unsigned long long>(w),
                    static_cast<unsigned long long>(att), x[0], x[1], x[2], x[3], why);
    };
    const uint64_t bone = rdv<uint64_t>(slot + 0x10);
    if (!guest_ptr(bone)) return;
    const float a = rdv<float>(bone + kBoneA), b = rdv<float>(bone + kBoneA + 4), cc = rdv<float>(bone + kBoneA + 12);
    if (!(std::fabs(a) > 1e-3f) || std::fabs(b) > 1e-3f * std::fabs(a) || std::fabs(cc) > 1e-3f * std::fabs(a)) return skip("rotated bone");
    float lo = x[0], hi = x[0];
    for (float v : x) lo = std::min(lo, v), hi = std::max(hi, v);
    // the game's square can be tilted by an editor-rounding angle (0.1 degree or less: its left corners a unit or two apart): corners within
    // 0.5 % of the width of an edge count as on it
    const float eps = 0.005f * (hi - lo);
    int nlo = 0, nhi = 0;
    for (float v : x) nlo += v - lo <= eps, nhi += hi - v <= eps;
    if (nlo != 2 || nhi != 2) return skip("not an axis-aligned quad");
    const float width = (hi - lo) * std::fabs(a);   // world units
    if (!(width > 1.0f)) return;
    // the art's edge on the left of the screen, in the bone's own units, from the skeleton data's bounds (skeleton space, the root's pose)
    const uint64_t skel = rdv<uint64_t>(bone + 0x10), bd = rdv<uint64_t>(bone + 0x08);
    const uint64_t sd = guest_ptr(skel) ? rdv<uint64_t>(skel + 0x08) : 0;
    if (!guest_ptr(sd) || !guest_ptr(bd) || !mem::is_mapped(sd + 0x130, 16) || !mem::is_mapped(bd + 0x3c, 0x1c)) return skip("no skeleton data");
    // editor rounding leaves some roots at a millionth of a degree: only a real rotation or shear is left alone
    if (std::fabs(rdv<float>(bd + 0x44)) > 0.01f || std::fabs(rdv<float>(bd + 0x50)) > 0.01f) return skip("rotated or sheared root");
    const float bx = rdv<float>(sd + 0x130), bw = rdv<float>(sd + 0x138), rx = rdv<float>(bd + 0x3c), rsx = rdv<float>(bd + 0x48);
    if (!(std::fabs(rsx) > 1e-3f) || !(bw > 0.0f) || !std::isfinite(bx) || !std::isfinite(bw) || !std::isfinite(rx)) return skip("no bounds");
    const float e1 = (bx - rx) / rsx, e2 = (bx + bw - rx) / rsx;
    float gap = a > 0 ? lo - std::min(e1, e2) : std::max(e1, e2) - hi;   // art past the square's left side (screen-left)
    if (plog())
        NXLOG_I(kTag, "portrait_log: talk capture 0x%llx, region 0x%llx: bone a %.4f d %.4f, local x %.1f..%.1f, bounds x %.1f w %.1f, root x %.1f "
                      "scaleX %.4f: art edges %.1f %.1f, gap %.1f", static_cast<unsigned long long>(w), static_cast<unsigned long long>(att), a,
                rdv<float>(bone + kBoneA + 16), lo, hi, bx, bw, rx, rsx, e1, e2, gap);
    if (!(gap > 0.0f)) return skip("the art is inside the square");
    gap += 0.04f * (hi - lo);
    const float dl = std::min(gap, F.n * (hi - lo) / 580.0f);   // bone-local units
    Full::Region r{att, {}, {}};
    for (int i = 0; i < 4; ++i) {
        r.from[i] = x[i];
        r.to[i] = x[i];
        if (a > 0 && x[i] - lo <= eps) r.to[i] = x[i] - dl;    // left in the world = low local x
        if (a < 0 && hi - x[i] <= eps) r.to[i] = x[i] + dl;    // mirrored bone: high local x
    }
    for (int i = 0; i < 4; ++i) wrv<float>(d + 8 * i, r.to[i]);
    // tracked before the next read: an untracked edit would be taken as the game's own by the next setup and widened again
    auto free_it = std::find_if(F.regions.begin(), F.regions.end(), [](const Full::Region& e) { return e.att == 0; });
    if (free_it != F.regions.end()) {
        *free_it = r;
    } else {
        if (F.regions.size() >= 64) F.regions.erase(F.regions.begin());   // the oldest: its skeleton data is most likely freed
        F.regions.push_back(r);
    }
    if (F.logged_capture.fetch_add(1) < 6) {
        const float s = mem::is_mapped(w + 0x360, 4) ? rdv<float>(w + 0x360) : 0.0f;
        NXLOG_I(kTag, "portrait_full: talk capture 0x%llx: region 0x%llx %.1f units wide + %.1f on the left (%.0f layout pixels, its art), texture "
                      "about %d px wide at scale %.4f (was %d)", static_cast<unsigned long long>(w), static_cast<unsigned long long>(att), static_cast<double>(width),
                static_cast<double>(dl * std::fabs(a)), static_cast<double>(580.0f * dl / (hi - lo)), static_cast<int>((width + dl * std::fabs(a)) * s), static_cast<double>(s),
                static_cast<int>(width * s));
    }
}

void full_rtti_wrap(::Ctx* c) {
    Full& F = fl();
    const uint64_t base = ws().base;
    const uint64_t lr = c->x[30], att = c->x[0];
    const bool setup = lr == base + kSetupRttiRet;
    if ((setup || lr == base + kFrameRttiRet) && guest_ptr(att)) {
        const uint64_t w = setup ? c->x[19] : c->x[19] - 0x550;
        if (guest_ptr(w) && mem::is_mapped(w, 0x580) && rdv<uint64_t>(w) == base + kWrapperVt) {
            const uint64_t cmd = rdv<uint64_t>(w + 8);
            const uint64_t cb = guest_ptr(cmd) ? rdv<uint64_t>(cmd + 0x78) : 0;
            bool talk = guest_ptr(cb) && rdv<uint64_t>(cb) == base + kTalkCallbackVt;
            {
                // the talk test only holds during the setup (the build callback is gone by the first frame): the wrapper is remembered then,
                // and forgotten when a setup of another kind of capture reuses its address
                std::lock_guard<std::mutex> lk(F.mu);
                auto& tw = F.talk_wrappers;
                const auto at = std::find(tw.begin(), tw.end(), w);
                if (setup) {
                    if (talk) {   // to the back: the list drops its oldest, and a live wrapper is the newest one
                        if (at != tw.end()) tw.erase(at);
                        if (tw.size() >= 64) tw.erase(tw.begin());
                        tw.push_back(w);
                    } else if (at != tw.end()) {
                        tw.erase(at);
                    }
                } else if (at != tw.end()) {
                    talk = true;
                }
            }
            full_set_region(att, setup ? c->x[24] : 0, w, talk);
        }
    }
    F.rtti_orig(c);
}

// The texture size a capture's TextureInfo holds (u16 w, h at +0x10), or false.
bool capture_size(uint64_t info, int* w, int* h) {
    if (!guest_ptr(info) || rdv<uint64_t>(info) != ws().base + kCaptureInfoVt) return false;
    *w = rdv<uint16_t>(info + 0x10);
    *h = rdv<uint16_t>(info + 0x12);
    return *w > 0 && *h > 0;
}

// Wraps the region's getRTTI through the function table, once main's functions are in it (the first picture hook call, on the game's thread).
void full_try_wrap() {
    Full& F = fl();
    if (F.tried.load(std::memory_order_relaxed) || F.tried.exchange(true)) return;
    const uint64_t at = ws().base + kRegionGetRtti;
    if (!(F.rtti_orig = fn_lookup(at))) {
        NXLOG_W(kTag, "[fefw] portrait_full: the function 0x%llx is not in this build: the capture is not widened, so the picture is not either",
                static_cast<unsigned long long>(kRegionGetRtti));
        return;
    }
    fn_register(at, &full_rtti_wrap);
    F.wrapped = true;
    NXLOG_I(kTag, "portrait_full: the talk capture's region is widened through 0x%llx (function table)", static_cast<unsigned long long>(kRegionGetRtti));
}

void hook_portrait_full(::Ctx* c, uint64_t, void*) {
    Full& F = fl();
    full_try_wrap();
    const uint64_t pane = c->x[19];
    if (!pane || !mem::is_mapped(pane, 0x100)) return;
    // any square picture that shows a talk capture: the talk layout's Face (580) and the text log's faces (340, issue #313: they showed the
    // widened capture squeezed into their square). A capture is wider than high only when we widened it.
    const float pw = rdv<float>(pane + kPaneSize), ph = rdv<float>(pane + kPaneSize + 4);
    if (!(ph >= 16.0f && ph <= 2048.0f)) return;
    const uint64_t mat = rdv<uint64_t>(pane + 0xd8);
    if (!guest_ptr(mat)) return;
    const uint32_t bits = rdv<uint32_t>(mat + 0x10);
    const unsigned nmap = bits & 3, nsrt = (bits >> 2) & 3;
    const uint64_t blk = rdv<uint64_t>(mat + 0x18);
    if (nmap == 0 || !blk || !mem::is_mapped(blk, 16 * nmap + 20 * nsrt)) return;
    // widen by what the capture got (its shape: each portrait's N is its own art's), for a capture wider than high by up to N. The picture
    // must look like the talk Face: a mask on map 1, and map 0 (the capture) shown whole and unrotated (its SRT at most a V flip).
    int tw = 0, th = 0;
    const uint64_t parent = rdv<uint64_t>(pane + kPaneParent);
    const bool talk_face = pane_named(pane, "Face") && parent && mem::is_mapped(parent, 0xd0) && pane_named(parent, "N_Face");   // as in 0.3.5
    const bool have = nmap >= 2 && capture_size(rdv<uint64_t>(blk + 8), &tw, &th) && tw - th >= 3 &&
                      (talk_face || nsrt == 0 ||
                       (rdv<float>(blk + 16 * nmap) == 0.0f && rdv<float>(blk + 16 * nmap + 8) == 0.0f && rdv<float>(blk + 16 * nmap + 12) == 1.0f));
    if (!have && pw == ph) return;   // most pictures: nothing of ours, and nothing to put back (before the lock)
    const float wide_w = have ? ph * static_cast<float>(tw) / static_cast<float>(th) : ph;
    const bool want = have && wide_w <= ph * (1.0f + F.n / 580.0f) * 1.01f;
    std::lock_guard<std::mutex> lk(F.mu);
    auto it = std::find_if(F.panes.begin(), F.panes.end(), [&](const Full::Pane& e) { return e.pane == pane; });
    if (it != F.panes.end() && it->base != ph) {
        if (pw != ph) return;   // a size the game set: left alone
        *it = Full::Pane{pane, {}, {}, 0.0f, ph};   // another picture at this address: a fresh entry
    }
    if (it == F.panes.end()) {
        if (!want || pw != ph) return;
        if (F.panes.size() >= 64) F.panes.erase(F.panes.begin());   // the oldest
        F.panes.push_back(Full::Pane{pane, {}, {}, 0.0f, ph});
        it = F.panes.end() - 1;
    }
    Full::Pane& P = *it;
    if (pw != ph && pw != P.wide) return;   // a size the game set: not ours
    const float s = wide_w / ph, nw = wide_w - ph;
    // the left edge moves N to the left whatever the pane's horizontal base (bits 0-1: 0 centre, 1 left, 2 right)
    const int hpos = rdv<uint8_t>(pane + kPaneBase) & 3;
    const float shift = want ? -nw * (hpos == 1 ? 1.0f : hpos == 0 ? 0.5f : 0.0f) : 0.0f;
    P.wide = want ? wide_w : 0.0f;
    wrv<float>(pane + kPaneSize, want ? wide_w : ph);
    // the shift goes into this frame's model-view (the hook runs after LoadMtx put the pane's global matrix there), every frame, as the
    // backdrop hook does: a translation written into the pane is not picked up (its global matrix is only rebuilt when the game marks it)
    const uint64_t mv = c->x[20] + kDrawModelView;
    if (shift != 0.0f && mem::is_mapped(mv, 48)) wrv<float>(mv + 0xc, rdv<float>(mv + 0xc) + shift * rdv<float>(mv));
    // maps 1, 2 keep their size and place on the 580 square
    for (unsigned i = 1; i < nsrt && i < 3; ++i) {
        const uint64_t srt = blk + 16 * nmap + 20 * i;
        const float nsx = P.sx[i].next(rdv<float>(srt + 12), [&](float g) { return want ? g * s : g; });
        const float game_sx = P.sx[i].game;
        const float ntx = P.ux[i].next(rdv<float>(srt), [&](float g) { return want ? g + game_sx * (1.0f - s) * 0.5f : g; });
        wrv<float>(srt + 12, nsx);
        wrv<float>(srt, ntx);
    }
    if (pw != (want ? wide_w : ph) && plog())
        NXLOG_I(kTag, "portrait_log: picture 0x%llx %.0f -> %.0f (texture %dx%d)", static_cast<unsigned long long>(pane), static_cast<double>(pw),
                static_cast<double>(want ? wide_w : ph), tw, th);
    if (want && pw != wide_w && F.logged_pane.fetch_add(1) < 6)
        NXLOG_I(kTag, "portrait_full: picture 0x%llx %.0f -> %.0f wide (%.0f added on the left) for a %dx%d capture; maps 1..%u kept on the "
                      "square", static_cast<unsigned long long>(pane), static_cast<double>(ph), static_cast<double>(wide_w), static_cast<double>(nw), tw, th,
                nsrt > 1 ? nsrt - 1 : 0);
}
}  // namespace

std::string wide_mode() {
    static const std::string mode = [] {   // read at start
        std::string m = config_get_str("fefw", "ultrawide", "auto");
        for (char& ch : m) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (m == "0" || m == "false" || m == "no") m = "off";
        if (m == "1" || m == "true" || m == "yes" || m == "on") m = "auto";
        if (m != "off" && m != "auto") {
            NXLOG_W(kTag, "[fefw] ultrawide = %s is not known: auto", m.c_str());
            m = "auto";
        }
        return m;
    }();
    return mode;
}

bool wide_aspect(int w, int h) { return w > 0 && h > 0 && static_cast<double>(w) * 9.0 > static_cast<double>(h) * 16.0 * 1.01; }

void wide_install(uint64_t base, int out_w, int out_h) {
    Wide& w = ws();
    if (w.active || !wide_aspect(out_w, out_h)) return;
    w.base = base;
    w.out_w = out_w;
    w.out_h = out_h;
    w.k = static_cast<float>(static_cast<double>(out_w) * 9.0 / (static_cast<double>(out_h) * 16.0));
    w.inv_k = 1.0f / w.k;
    w.ui_scale = fbits(static_cast<float>(1.0 / (960.0 * static_cast<double>(w.k))));
    w.cam_aspect_num = static_cast<float>(9.0 * out_w / out_h);
    w.active = true;
    // [fefw] ultrawide_skip (debug): a comma-separated list of hook groups to leave out: camera, ui, backdrop, scissor, markers, fx, fxclip,
    // fxworld, stillpan, zoomlayouts, slice, fade, movie, statgraph, maproutes, minimap, gmapfx, unitinfo, cull, popup, spotinfo, hud
    std::string skip = "," + config_get_str("fefw", "ultrawide_skip", "") + ",";
    skip.erase(std::remove(skip.begin(), skip.end(), ' '), skip.end());
    auto on = [&](const char* g) { return skip.find(std::string(",") + g + ",") == std::string::npos; };
    auto add = [&](uint64_t off, InlineHookFn fn) { w.hooks.push_back(hook_add_inline(base + off, fn)); };
    if (on("camera")) add(kCameraUpdate, &hook_camera);
    if (on("ui")) add(kProjSet, &hook_projection);
    if (on("backdrop")) {
        add(kPictureCalc, &hook_picture_calc);
    }
    if (on("scissor")) add(kScissor, &hook_scissor);
    if (on("markers")) {
        for (uint64_t off : kMarkersS1) add(off, &hook_marker_s1);
        add(kMarkerS2, &hook_marker_s2);
        add(kEdgeMarker, &hook_edge_marker);
        add(kSpotCull, &hook_spot_cull);
        add(kSpotCull2, &hook_spot_cull2);
        for (uint64_t off : kRouteXTests) add(off, &hook_spot_cull2);   // the same squeeze of s0 for the two compares
        add(kRouteBounds, &hook_route_bounds);
    }
    if (on("statgraph")) add(kStatGraph, &hook_stat_graph);
    w.map_diag = config_get_bool("fefw", "ultrawide_map_diag", false);
    if (on("maproutes")) {
        add(kDotsStart, &hook_dots_start);
        add(kDotsEnd, &hook_dots_end);
        add(kLinesStart, &hook_lines_start);
        add(kLinesEnd, &hook_lines_end);
    }
    if (on("fx")) add(kFxOrtho, &hook_fx_ortho);
    g_still_pan = on("stillpan");
    g_fx_world = on("fxworld") && g_build.wide.kFxWorldRet != 0;
    if (on("fx") && on("fxclip")) {
        add(kFxScissor1, &hook_fx_scissor);
        add(kFxScissor2, &hook_fx_scissor);
        add(kFxEnd, &hook_fx_end);
    }
    if (on("movie")) {
        add(kMovieTarget, &hook_movie_target);
        w.hooks.push_back(hook_add_mid(base + kMovieDraw, &hook_movie_draw));
    }
    // the Dec 2026 audit's groups: left out on a build whose table has no address for them
    auto mapped = [&](const char* g, std::initializer_list<uint64_t> offs) {
        for (uint64_t o : offs)
            if (!o) {
                NXLOG_I(kTag, "ultrawide: the %s hooks are not mapped for this build of main: left out", g);
                return false;
            }
        return true;
    };
    const auto& gw = g_build.wide;
    if (on("minimap") && on("ui") &&
        mapped("minimap", {gw.kMinimapNdc[0], gw.kMinimapNdc[1], gw.kMinimapNdc[2], gw.kMinimapNdc[3], gw.kMinimapNdc[4], gw.kMinimapNdc[5]}))
        for (uint64_t off : gw.kMinimapNdc) add(off, &hook_minimap_ndc);
    if (on("gmapfx") && on("markers") &&
        mapped("gmapfx", {gw.kGmapFxTests[0], gw.kGmapFxTests[1], gw.kGmapFxTests[2], gw.kGmapFxTests[3], gw.kGmapFxTests[4], gw.kGmapFxRestore})) {
        for (uint64_t off : gw.kGmapFxTests) add(off, &hook_gmap_fx_test);
        add(gw.kGmapFxRestore, &hook_gmap_fx_restore);
    }
    if (on("unitinfo") && on("markers") && mapped("unitinfo", {gw.kUnitInfoGate})) add(gw.kUnitInfoGate, &hook_unit_info_gate);
    if (on("cull") && on("camera") && mapped("cull", {gw.kCullArea[0], gw.kCullArea[1], gw.kCullArea[2]}))
        for (uint64_t off : gw.kCullArea) add(off, &hook_cull_area);
    if (on("popup") && on("markers") && mapped("popup", {gw.kPopupBox})) add(gw.kPopupBox, &hook_popup_box);
    if (on("spotinfo") && on("markers") && mapped("spotinfo", {gw.kSpotInfoBounds[0], gw.kSpotInfoBounds[1], gw.kSpotInfoFade})) {
        add(gw.kSpotInfoBounds[0], &hook_spot_info_lo);
        add(gw.kSpotInfoBounds[1], &hook_spot_info_hi);
        add(gw.kSpotInfoFade, &hook_spot_info_fade);
    }
    {
        Hud& H = hd();
        const bool layouts = mapped("hud", {gw.kHudSetup, gw.kHudBuilt, gw.kHudCalc, gw.kHudLayoutDtor});
        const float kh = hud_kh(w.k);
        const bool hud = layouts && kh > 1.01f && on("hud") && on("ui") &&
                         mapped("hud", {gw.kHelpBalloon[0], gw.kHelpBalloon[1], gw.kHelpBalloon[2], gw.kHelpBalloon[3], gw.kHelpCursor,
                                        gw.kMouseClamp[0], gw.kMouseClamp[1]});
        // [fefw] ultrawide_skip = zoomlayouts: the Perch quiz's frame is zoomed alone by the full-screen picture rule, as before
        const bool zoom = layouts && on("zoomlayouts") && on("ui") && on("backdrop") && image_mode() == ImageMode::Fill;
        H.log_left = static_cast<int>(config_get_int("fefw", "ultrawide_hud_log", 0));
        if (hud) {
            H.d = 960.0f * (kh - 1.0f);
            const std::string list = config_get_str("fefw", "ultrawide_hud_layouts", "");
            if (list.empty()) {
                H.names.assign(std::begin(kHudLayouts), std::end(kHudLayouts));
            } else {
                size_t a = 0;
                while (a <= list.size()) {
                    size_t b = list.find(',', a);
                    if (b == std::string::npos) b = list.size();
                    std::string n = list.substr(a, b - a);
                    n.erase(std::remove(n.begin(), n.end(), ' '), n.end());
                    if (!n.empty()) H.names.push_back(n);
                    a = b + 1;
                }
            }
        }
        if (zoom) H.zoom = w.k;
        // [fefw] ultrawide_skip = slice: the Perch quiz zoomed whole (frame and orbs together, top and bottom cropped), as before
        // [fefw] ultrawide_perch: slice (default) or zoom (the quiz zoomed whole, as before)
        std::string perch = config_get_str("fefw", "ultrawide_perch", "slice");
        for (char& ch : perch) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (perch != "slice" && perch != "zoom") {
            NXLOG_W(kTag, "[fefw] ultrawide_perch = %s is not known: slice", perch.c_str());
            perch = "slice";
        }
        if (zoom && perch == "slice" && on("slice") && mapped("slice", {gw.kSliceCalcEnd, gw.kSliceDraw})) H.slice = true;
        // [fefw] ultrawide_skip = fade: the world map art ends in a hard line at the 16:9 edge, as before
        // [fefw] ultrawide_map_edge: soft (default) or hard (as before)
        std::string edge = config_get_str("fefw", "ultrawide_map_edge", "soft");
        for (char& ch : edge) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (edge != "soft" && edge != "hard") {
            NXLOG_W(kTag, "[fefw] ultrawide_map_edge = %s is not known: soft", edge.c_str());
            edge = "soft";
        }
        fade_on = edge == "soft" && on("fade") && on("backdrop");
        if (H.slice) {
            add(gw.kSliceCalcEnd, &hook_slice_calc_end);
            add(gw.kSliceDraw, &hook_slice_draw);
        }
        if (fade_on) {
            static const nxrt::gfx::TexBlockEditHooks hooks{&fade_match, &fade_edit, nullptr};
            nxrt::gfx::set_texture_block_edit(&hooks);
            NXLOG_I(kTag, "ultrawide: the world map art's mask fades out over its last %.0f%% at an opaque edge", 100.0 * kFadeShare);
        }
        if (layouts && (hud || zoom || on("backdrop"))) {   // also for kBackdropBgLayouts (keep_16_9), whatever the HUD and zoom options
            add(gw.kHudSetup, &hook_hud_setup);
            add(gw.kHudBuilt, &hook_hud_built);
            add(gw.kHudCalc, &hook_hud_calc);
            add(gw.kHudLayoutDtor, &hook_hud_layout_dtor);
        }
        if (hud) {
            add(gw.kHelpBalloon[0], &hook_help_lo);
            add(gw.kHelpBalloon[1], &hook_help_lo_push);
            add(gw.kHelpBalloon[2], &hook_help_hi);
            add(gw.kHelpBalloon[3], &hook_help_hi_push);
            add(gw.kHelpCursor, &hook_help_cursor);
            add(gw.kMouseClamp[0], &hook_ptr_sum);
            add(gw.kMouseClamp[1], &hook_ptr_store);
            NXLOG_I(kTag, "[fefw] ultrawide_hud: the HUD of %zu layouts at the edges of a %.3f:9 area (%.0f layout units out a side)", H.names.size(),
                    static_cast<double>(16.0f * kh), static_cast<double>(H.d));
        }
        if (zoom && !H.slice) NXLOG_I(kTag, "ultrawide: %zu layout(s) zoomed as one piece by %.4f (ultrawide_images = fill)", std::size(kZoomLayouts), w.k);
        if (H.slice) NXLOG_I(kTag, "ultrawide: the Perch quiz's frame in three slices at the output's edges (ultrawide_images = fill)");
    }
    NXLOG_I(kTag, "ultrawide: output %dx%d (%.3f:1, %.4fx 16:9): wider camera, UI / movies / 2D effects in the centred %dx%d, %zu hooks "
                  "(sites after Kompas9's ultrawide patch)",
            out_w, out_h, static_cast<double>(out_w) / out_h, w.k, static_cast<int>(std::lround(out_h * 16.0 / 9.0)), out_h, w.hooks.size());
}

void portrait_install(uint64_t base) {
    // [fefw] portrait_full: auto (default) = the whole margin left of the 16:9 picture whenever [fefw] ultrawide is active on a wide
    // output; off = never; N = at most N layout pixels
    std::string mode = config_get_str("fefw", "portrait_full", "auto");
    for (char& ch : mode) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    int want = 0;
    if (mode == "auto" || mode == "on" || mode == "true" || mode == "yes" || mode == "1") {
        want = 1 << 20;   // capped at the margin below
    } else if (mode != "off" && mode != "false" && mode != "no" && mode != "0") {
        char* end = nullptr;
        const long v = std::strtol(mode.c_str(), &end, 10);
        want = end && *end == 0 && v > 0 && v < (1 << 20) ? static_cast<int>(v) : 0;
        if (want <= 0) {
            NXLOG_W(kTag, "[fefw] portrait_full = %s is not known: auto", mode.c_str());
            want = 1 << 20;
        }
    }
    if (want > 0) {
        const Wide& w = ws();
        const int cap = w.active ? static_cast<int>(std::floor(960.0 * (static_cast<double>(w.k) - 1.0))) : 0;
        const int n = std::min(want, cap);
        if (n <= 0) {
            NXLOG_I(kTag, "[fefw] portrait_full = %s: no margin left of the 16:9 picture (%s): off", mode.c_str(),
                    w.active ? "too narrow" : "the output is 16:9 or [fefw] ultrawide is off");
        } else {
            // the function table is filled when main is loaded, after this runs: the getRTTI wrap is made by the picture hook's first call
            ws().base = base;
            fl().n = static_cast<float>(n);
            fl().hook = hook_add_inline(base + kPictureCalc, &hook_portrait_full);
            NXLOG_I(kTag, "[fefw] portrait_full = %s: talk portraits show their art left of the face square, up to %d layout pixels (the ultrawide margin is %d)",
                    mode.c_str(), n, cap);
        }
    }
}

void wide_remove() {
    Wide& w = ws();
    for (uint32_t id : w.hooks)
        if (id) hook_remove(id);
    w.hooks.clear();
    w.active = false;
    if (fade_on) nxrt::gfx::set_texture_block_edit(nullptr), fade_on = false;   // textures already faded stay so until uploaded again
    Full& F = fl();   // [fefw] portrait_full
    if (F.hook) hook_remove(F.hook), F.hook = 0;
    if (F.wrapped) fn_register(w.base + kRegionGetRtti, F.rtti_orig), F.wrapped = false;   // rtti_orig stays for a call already in the wrap
    F.tried = false;
}

WideInfo wide_info() {
    const Wide& w = ws();
    WideInfo i;
    i.active = w.active;
    i.out_w = w.out_w;
    i.out_h = w.out_h;
    i.k = w.k;
    i.ptr_reach = w.active && hd().live.load(std::memory_order_relaxed) > 0 ? hd().d : 0.0f;
    for (int n = 0; n < kCCount; ++n) {
        i.counts[n] = w.count[n].load(std::memory_order_relaxed);
        i.names[n] = kCounterNames[n];
    }
    return i;
}

}  // namespace nxrt::games::ObeliskChamber
