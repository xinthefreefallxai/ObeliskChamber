// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] own_renderer, the game's side: reads the particles of the game's effect system (update 131072) into own::Particles.
//
// The system keeps its running effects ("sets") in groups. A group belongs to a scene and names the views it is shown in, and a view has a mask of the
// groups it shows: the walk here is the one the game's own effect pass makes. A set has emitters, an emitter its particles' values in plain
// arrays and a block of settings that never changes. That block becomes an own::ParticleKind once and is kept.
//
// What cannot be drawn yet, or only roughly, is counted and named in the log once for each kind of it.
//
// This runs on the game's main thread for every frame, so what an emitter's particles have in common is looked at once for its kind, arrays are
// checked and copied as a whole, and the lists that are filled are used again.
#include <immintrin.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <list>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "ObeliskChamber_own_reader.h"
#include "nxrt/log.h"
#include "nxrt/own_trace.h"

namespace nxrt::games::ObeliskChamber::own_read {
namespace {
constexpr const char* kTag = "own";
constexpr uint32_t kGroups = 31;                       // that the passes of the 3D scene look at
constexpr uint32_t kMaxSets = 4096, kMaxEmitters = 9216 /* the game's own limit */, kMaxParticles = 1u << 17, kMaxCapacity = 1u << 16;
constexpr uint64_t kListsTogether = 1 << 20;           // the widest that was seen in four saved scenes is 86 KiB
constexpr uint32_t kSetBytes = 624, kEmitterBytes = 0x840, kBlockBytes = 2700, kListsNow = 192, kLists = 200, kListsBytes = 88;
constexpr uint32_t kMaxSlots = 1u << 18;               // places for particles, most of them empty, that one read looks at. A full scene has 24,000
constexpr uint32_t kMaxTriangles = 1u << 16;

Asked g_asked;                                         // under g_mutex, as all reading here
// As the usual one, but it remembers for one reading which blocks of memory may be read. The graphics card moves particles too, so most of what is read here
// lies near something that it writes, where a question is slow.
class Reader : public own_read::Reader {
public:
    bool span(Addr at, uint64_t bytes) {
        if (snapshot_span) return own_read::Reader::span(at, bytes);
        ok = ok && at && bytes && at <= UINT64_MAX - bytes &&
             (mem::RecordingPages::current().confirmed(at, bytes) || g_asked.holds(at, bytes, Asked::changes(), mem::recording_readable) || mem::recording_readable(at, bytes));
        return ok;
    }
    template<class T> T get(Addr base, uint64_t offset) {
        T v{};
        const Addr at = base + offset;
        if (base && at >= base && at % alignof(T) == 0 && span(at, sizeof(T))) std::memcpy(&v, reinterpret_cast<const void*>(at), sizeof(T));
        else ok = false;
        return v;
    }
    Addr ptr(Addr base, uint64_t offset) { return get<Addr>(base, offset); }
};
// The draw stage of an emitter says in which pass it is drawn. 3 are the marks, which have a list of their own.
constexpr own::ParticlePass kPasses[5] = {own::ParticlePass::Normal, own::ParticlePass::Cursor, own::ParticlePass::Early, own::ParticlePass::Early, own::ParticlePass::Late};
constexpr uint32_t kOnScreen = 17;                     // on the picture that the menus lie on, last of all effects that a person can be before
constexpr uint32_t kSceneStages = 0x1f | 1u << kOnScreen;   // a bit for each draw stage that is ours. The others from 16 on belong to the menus and the screen

// ---- The settings block: rows of four numbers, then single bytes ----
enum Row : uint32_t {
    kFlags = 5, kKeyCounts = 6, kKeyCounts2 = 7, kRepeat = 8, kRepeatSize = 9, kRepeatRandom2 = 10, kPull = 11, kDrag = 12, kCentre = 13, kWaveRow = 14, kWaveStart = 15,
    kDistortRow = 16, kPattern0 = 17, kPattern1 = 26, kPattern2 = 35, kPlace0 = 44, kColorScale = 59, kColor0 = 60, kAlpha0 = 68, kColor1 = 76, kAlpha1 = 84, kAngle = 92,
    kNearFar = 93, kGapRow = 94, kSoftRow = 95, kSizeKeys = 96, kParamKeys = 104, kTurnRandom = 113, kTurnSpeed = 114, kTurnSpeedRandom = 115, kSizeAt = 116
};
enum Byte : uint32_t {
    kStage = 1892,
    kShown = 1872, kOrder = 1873, kMotion = 1874, kFollow = 1875, kWorldPull = 2033,
    kOutAlpha = 1877, kOutSize = 1878, kInAlpha = 1883, kInSize = 1884,   // what an emitter's two fades do
    kBlendOn = 2200, kDepthOn = 2201, kDepthTest = 2202, kDepthWrite = 2203, kAlphaOn = 2204, kAlphaTest = 2205, kBlend = 2206, kSide = 2207, kAlphaLimit = 2208,
    kCurveKind = 2460 /* four, for each color and then each alpha */, kFacing = 2218, kOffsetBySize = 2229, kSeenFarther = 2230, kTurnKind = 2219, kOffsetKind = 2220, kTurns = 2224 /* three, for each axis */, kMeshId = 2248, kCutId = 2256 /* the shape of a square that is cut to its picture */, kColorFrom = 2296, kAlphaFrom = 2297, kColorMix = 2298, kAlphaMix = 2301, kColorInput = 2304,
    kBirthColor = 2012, kBirthAlpha = 2014, kAlphaInput = 2307, kShapeInput = 2310 /* of the mesh's own colour, then of its alpha */, kShader = 2312, kBendAll = 2313, kBendScreen = 2314, kCustom = 2340, kMaterialBits = 2344, kSwitches = 2352, kWrap = 2552 /* two bytes, and every 32 bytes from there, for each texture */, kSquare = 2567, kMirrored = 2555, kBySize = 2565 /* two bytes, across and down */ /* the same */, kSoftOn = 2452, kAngleOn = 2453, kNearOn = 2454, kFarOn = 2455, kFlat = 2456, kSmallNear = 2520, kLargeFar = 2521, kStretch = 2522, kWaveAlpha = 2532, kWaveSize = 2533, kWaveHigh = 2534
};
constexpr uint32_t kFoam = 271;                        // kMaterialBits of the only one with kCustom 2 that reflects light
constexpr uint8_t kConstant = 0, kOverLife = 2, kOneByChance = 3;   // of kCurveKind. The last one only for the colors
constexpr uint32_t kStars = 2;                         // of kSwitches
constexpr uint32_t kTwoTone = 4, kNearSide = 0x80, kFlatBehind = 0x400, kTellsMotion = 0x800, kLitNearSide = 0x400, kLitEvenly = 0x200, kLitFog = 0x100, kLitOnLand = 0x800;   // of kMaterialBits, the last three for kCustom 3, the others for 1
constexpr uint32_t kOwnDepth = 0x20;                  // the same, of kCustom 4
constexpr uint32_t kNeverNear = 0x100, kLitNeverNear = 0x1000;   // they stay though what they hang on gives way to the camera
// Those that are drawn as they ask. 0x200 changes nothing.
constexpr uint32_t kPlainBits = 0xff7, kLitBits = 0x1fff;
// Bands: what draws them instead of an emitter's particles, as i32(resource + 816) says. Its settings are at u64(resource + 824), after a head with the
// letters EP01, EP02 or EP03.
constexpr int32_t kJoined = 1, kSmooth = 2, kDrifting = 3;   // one band through all particles, and two kinds with one behind each particle
constexpr uint64_t kNone = ~uint64_t{0};
constexpr uint32_t kPictureIds = 72;                   // of an emitter's resource: the names of its three textures
constexpr uint32_t kBandKind = 816, kBandSettings = 824, kBandVertex = 80;
constexpr uint32_t kMaxBands = 1024, kMaxBandPoints = 1u << 16, kMaxBandWalk = 4096;
constexpr uint32_t kFlare = 5, kMark = 6;              // of kCustom: light in the lens, and what lies on something behind it
struct Block {
    std::array<uint8_t, kBlockBytes> bytes;
    template<class T = uint8_t> T at(uint32_t offset) const {
        T v;
        std::memcpy(&v, bytes.data() + offset, sizeof v);
        return v;
    }
    float number(uint32_t row, uint32_t column) const { return at<float>(row * 16 + column * 4); }
    uint32_t bits(uint32_t row, uint32_t column) const { return at<uint32_t>(row * 16 + column * 4); }
    std::string name() const {
        const char* p = reinterpret_cast<const char*>(bytes.data()) + 16;
        std::string s(p, strnlen(p, 64));
        std::erase_if(s, [](char c) { return c < 32 || c > 126; });
        return s;
    }
};

// Without one of these bytes nothing turns, also not by the angle it was born with.
bool turns(const uint8_t* block) { return block[kTurnKind] && (block[kTurns] || block[kTurns + 1] || block[kTurns + 2]); }

// Whether its y axis points along its way.
bool along_way(const uint8_t* block) { return block[kFacing] == 5 || block[kFacing] == 6 || block[kFacing] == 8 || block[kFacing] == 9; }

// ---- What we cannot do ----
// value: the game's number for it. Named once for each value, with the first effect that has it.
enum class Odd : uint32_t { Shader, Look, Trail, Motion, Forces, Follow, Blend, Facing, Turn, Offset, ColorFrom, AlphaFrom, Mix, Input, Soft, Angle, Switches, Wave, Swing, Material, Mesh, Texture, View, Limit, Number, Section, Flow, Drag, Curve, Count };
constexpr const char* kOdd[] = {"left out: shader type", "drawn as light, look",
                                "left out: a band of an unknown sort", "stands still: way of moving", "left to the game's GPU work: way of following and forces", "goes with its emitter: way of following", "drawn as added light: blend", "drawn towards the camera: facing",
                                "turned in the usual order: rotation", "at its own depth: offset", "colour times texture: colour from", "texture times first alpha: alpha from", "multiplied: textures joined by",
                                "taken as it is: texture input", "hard edge: soft kind", "seen from all sides: fade by angle", "drawn without: switches", "wave of no known form", "do we read it right? its size swings to nothing: amount in hundredths",
                                "drawn without what it asks for: bits", "left out: mesh", "left out: texture", "left out: a view of another type, table", "left out: more than",
                                "left out: a setting that is no number, at", "drawn without: section of kind", "left out: without a picture that its flow needs, look",
                                "left out: slowed by less than nothing, which gives no place in the game either", "does not change: color or alpha of kind"};
static_assert(std::size(kOdd) == static_cast<size_t>(Odd::Count));
std::atomic<uint32_t> g_odd[static_cast<size_t>(Odd::Count)];
void odd(Odd what, uint64_t value, const std::string& set, const std::string& emitter) {
    ++g_odd[static_cast<size_t>(what)];
    static std::mutex mutex;
    static std::vector<std::pair<Odd, uint64_t>> named;
    std::lock_guard<std::mutex> lk(mutex);
    if (named.size() >= 256 || std::find(named.begin(), named.end(), std::pair{what, value}) != named.end()) return;
    named.emplace_back(what, value);
    NXLOG_W(kTag, "particles: %s 0x%llx (first: %s / %s)", kOdd[static_cast<size_t>(what)], static_cast<unsigned long long>(value), set.c_str(), emitter.c_str());
}

// ---- A kind ----
// Whether a colour of the look has a key below 0.
bool below_nothing(const own::ParticleLook& l, uint32_t which) {
    const auto& keys = l.color[which];
    return std::any_of(keys.begin(), keys.begin() + l.keys[which], [](const auto& key) { return key[0] < 0 || key[1] < 0 || key[2] < 0; });
}
using Numbers = std::array<float, 15>;                 // what an emitter's look of its own takes besides its settings
struct Maker {
    const Block& b;
    const std::string &set, &emitter;
    own::ParticleKind& kind;
    bool drawn = true;

    template<class E> E pick(uint32_t offset, uint32_t count, Odd what, E otherwise) {
        const uint8_t v = b.at(offset);
        if (v < count) return static_cast<E>(v);
        odd(what, v, set, emitter);
        return otherwise;
    }
    void curve(own::ParticleCurve& to, uint32_t which, uint32_t row, uint32_t keys) {
        kind.look.keys[which] = std::clamp(keys, 1u, 8u);
        for (uint32_t i = 0; i < 8; ++i)
            for (uint32_t j = 0; j < 4; ++j) to[i][j] = i < kind.look.keys[which] ? b.number(row + i, j) : 0.0f;
    }
    // A color or an alpha. One that does not change is the first key, whatever is behind it and however many keys it is said to have.
    void light(own::ParticleCurve& to, uint32_t which, uint32_t row, uint32_t keys) {
        const uint8_t how = b.at(kCurveKind + which);
        const bool chance = how == kOneByChance && which < 2;
        if (how != kConstant && how != kOverLife && !chance) odd(Odd::Curve, how, set, emitter);
        curve(to, which, row, how == kOverLife || chance ? keys : 1);
        if (chance) kind.look.by_chance |= 1u << which;
    }
    void repeat(uint32_t which, float time, float random) {
        kind.look.repeat[which] = time > 0 ? time : 0;
        kind.look.repeat_random[which] = random;
    }
    void picture(uint32_t k, bool on_shape, bool band) {
        static constexpr uint32_t kPattern[3] = {kPattern0, kPattern1, kPattern2};
        static constexpr uint32_t kStart[3] = {1u << 25, 1u << 26, 1u << 27}, kFlipX[3] = {1u << 19, 1u << 21, 1u << 23}, kFlipY[3] = {1u << 20, 1u << 22, 1u << 24};
        // Texture 2's bits follow the others' order; none was seen in use.
        const uint32_t flags = b.bits(kFlags, 0), how = flags >> (4 + 4 * k) & 15, p = kPattern[k], r = kPlace0 + 5 * k;
        using P = own::ParticlePicture;
        P& to = kind.look.picture[k];
        const bool by_size = on_shape && b.at<uint32_t>(kStage) != kOnScreen;   // no emitter on the picture has it, and there a size is in other units
        to.flags = (how & 1 ? P::kFit : 0) | (how & 2 ? P::kClamp : 0) | (how & 4 ? P::kLoop : 0) | (how & 8 ? P::kRandom : 0) | (flags & kStart[k] ? P::kRandomStart : 0) |
                   (flags & kFlipX[k] ? P::kFlipX : 0) | (flags & kFlipY[k] ? P::kFlipY : 0) | (b.at(kSquare + 32 * k) ? P::kSquare : 0) |
                   (on_shape ? P::kOnShape : 0) | (b.at(kMirrored + 32 * k) ? P::kMirrored : 0) |
                   (by_size && b.at(kBySize + 32 * k) ? P::kBySizeX : 0) | (by_size && b.at(kBySize + 1 + 32 * k) ? P::kBySizeY : 0);
        const float patterns = b.number(p, 0);
        to.patterns = patterns >= 1 && patterns <= 32 ? static_cast<uint32_t>(patterns) : 0;
        to.period = std::max(std::trunc(b.number(p, 1)), 1.0f);
        for (uint32_t i = 0; i < 32; ++i) to.order[i] = std::clamp(b.at<int32_t>((p + 1) * 16 + i * 4), 0, 0xffff);
        for (uint32_t i = 0; i < 2; ++i) {
            to.shift_speed[i] = b.number(r, i);
            to.shift[i] = b.number(r, 2 + i);
            to.shift_random[i] = b.number(r + 1, i);
            to.scale_speed[i] = b.number(r + 1, 2 + i);
            to.scale[i] = b.number(r + 2, i);
            to.scale_random[i] = b.number(r + 2, 2 + i);
            to.size[i] = b.number(r + 4, i);
            to.cells[i] = std::max(std::trunc(b.number(r + 4, 2 + i)), 1.0f);
        }
        to.turn_speed = b.number(r + 3, 0);
        to.turn = b.number(r + 3, 1);
        to.turn_random = b.number(r + 3, 2);
        if (band) {                                    // two rules are its own
            to.shift_speed[0] = -to.shift_speed[0];
            if (to.flags & P::kFit) {                  // to a hundred units of time, however long it lives
                to.flags = (to.flags & ~(P::kFit | P::kRandomStart)) | P::kLoop;
                to.period = 100.0f / static_cast<float>(std::max(to.patterns, 1u));
            }
        }
        static constexpr float kSpread[3] = {7.3454900f, 1.2345600f, 5.8392701f};
        to.spread = b.bits(kFlags, 1) & 1 ? 1.0f : kSpread[k];
    }

    // material: how one that reflects light does so. Its tint, how much of a metal it is, how smooth, the light that goes through it: how much, its
    // power and how much the normal turns it, how much of a shadow there is on it. At 13 and 14 its near side. Or, of one that shines by itself, its colours
    // where its normal points up and down, and at 9 its near side. Of one on the picture, at 6 its depth. Of a mark, what own::ParticleMark has, in that order. pictures: a bit for each texture that it has.
    void make(const Numbers& material, uint32_t pictures, bool band) {
        using L = own::ParticleLook;
        L& l = kind.look;
        const uint8_t shader = b.at(kShader);
        const auto custom = b.at<uint32_t>(kCustom), bits = b.at<uint32_t>(kMaterialBits);
        if (shader > 2) return leave(Odd::Shader, shader);
        if (custom != kMark && custom > 3 && custom != kFlare && !(custom == 4 && b.at<uint32_t>(kStage) == kOnScreen)) odd(Odd::Look, custom, set, emitter);

        light(l.color[0], 0, kColor0, b.bits(kKeyCounts, 0));
        light(l.color[1], 1, kColor1, b.bits(kKeyCounts, 2));
        light(l.alpha[0], 2, kAlpha0, b.bits(kKeyCounts, 1));
        light(l.alpha[1], 3, kAlpha1, b.bits(kKeyCounts, 3));
        curve(l.size, 4, kSizeKeys, b.bits(kKeyCounts2, 0));
        curve(l.param, 5, kParamKeys, b.bits(kKeyCounts2, 1));
        repeat(0, b.number(kRepeat, 0), b.number(kRepeatSize, 1));
        repeat(1, b.number(kRepeat, 2), b.number(kRepeatSize, 3));
        repeat(2, b.number(kRepeat, 1), b.number(kRepeatSize, 2));
        repeat(3, b.number(kRepeat, 3), b.number(kRepeatRandom2, 0));
        repeat(4, b.number(kRepeatSize, 0), b.number(kRepeatRandom2, 1));
        for (uint32_t k = 0; k < 3; ++k) picture(k, !band && (b.at<uint64_t>(kMeshId) != kNone || b.at<uint64_t>(kCutId) != kNone), band);

        const uint32_t flags = b.bits(kFlags, 0), switches = b.at<uint32_t>(kSwitches);
        const auto set_flag = [&](bool on, uint32_t flag) { l.flags |= on ? flag : 0; };
        set_flag(custom == 3, L::kLit);
        if (custom == 3) {
            for (int i = 0; i < 3; ++i) l.tint[i] = material[i];
            l.metal = material[3];
            l.roughness = std::max(1 - material[4], 0.045f);
            l.shadow = material[8];
            l.more = (bits & 16 ? L::kSunShadow : 0) | ((bits & 24) == 24 ? L::kShadowTwice : 0) | (bits & 32 ? L::kRooms : 0) | (bits & 128 ? L::kLamps : 0) |
                     (bits & 2 ? 0 : L::kMirrorsSun) | (bits & 4 ? 0 : L::kMirrorsAround) | (bits & kLitOnLand ? L::kOnLand : 0);
            l.through = material[5];
            l.through_power = material[6];
            l.through_bend = material[7];
            set_flag(shader != 1 && bits & 1, L::kNormalMap);           // texture 1, or 2 where texture 0 moves texture 1
            set_flag(bits & kLitNearSide, L::kNearSide);
            l.near_from = material[13];
            l.near_side = material[14];
            if (bits & 0x40) {                                          // white water and lava
                if (shader || (pictures & 5) != 5) return leave(Odd::Flow, custom);   // its inputs say white
                l.more |= L::kFlow;
                l.flow_speed = material[9];
                l.flow = material[10];
                l.flow_normal = material[11];
                l.flow_shape = material[12];
            }
            if (bits & kLitEvenly) {                                    // no other light than an even sun and what is around, whatever else it asks for
                l.more = (l.more & (L::kRooms | L::kFlow)) | L::kEvenSun;
                l.through = 0;
            }
            if (bits & kLitFog) l.more |= L::kFog;
            if (bits & ~kLitBits) odd(Odd::Material, bits & ~kLitBits, set, emitter);
        }
        if (custom == 1) {
            set_flag(bits & 2, L::kLamp);
            set_flag((bits & 2) && (bits & 16), L::kLampFixed);
            set_flag((bits & 2) && shader != 2, L::kNormalMap);        // those that move texture 1 by texture 0 show it too
            set_flag(bits & kTwoTone, L::kTwoTone);
            for (int i = 0; i < 3 && (bits & kTwoTone); ++i) {
                l.tint[i] = material[i];
                l.low[i] = material[3 + i];
            }
            set_flag(bits & 32, L::kFocusPick);
            set_flag(bits & kNearSide, L::kNearSide);
            l.near_from = l.near_side = material[9];
            l.more = (bits & 1 ? L::kRound : 0) | (bits & 64 ? L::kLevelPick : 0) | (bits & kTellsMotion ? L::kTellsMotion : 0);
            if (bits & ~kPlainBits) odd(Odd::Material, bits & ~kPlainBits, set, emitter);
        }
        // An explosion or the foam on a beach. Those that bend the picture are of this look too, but have nothing that flows.
        if (custom == 2 && shader == 0) {
            if ((pictures & 5) != 5) return leave(Odd::Flow, custom);
            l.more = L::kPatternFlow;
            l.flow = material[4];
            if (bits == kFoam) {
                l.flags |= L::kLit | (pictures & 2 ? L::kNormalMap : 0);
                l.more |= L::kSunShadow | L::kMirrorsAround;
                l.metal = material[5];
                l.roughness = std::max(1 - material[6], 0.045f);
                l.through = material[7];
                l.through_power = material[8];
                l.through_bend = material[9];
            } else if (bits) {
                odd(Odd::Material, bits, set, emitter);
            }
        } else if (custom == 2 && shader != 1) {
            odd(Odd::Look, custom, set, emitter);
        }
        if (custom == kMark) {
            own::ParticleMark& m = kind.mark;
            m.bits = bits;
            for (int i = 0; i < 3; ++i) m.glow[i] = material[i];
            m.glow_strength = material[3];
            m.slope = material[4];
            m.metal = material[5];
            m.smoothness = material[6];
            m.normal = material[7];
            if (bits & m.kRelief) {
                m.relief = material[8];
                m.relief_steps[0] = material[9];
                m.relief_steps[1] = material[10];
            }
            if (bits & ~63u) odd(Odd::Material, bits & ~63u, set, emitter);
        }
        if (custom == kFlare) l.more = set.find("Moon") != std::string::npos ? L::kMoonFlare : L::kSunFlare;
        set_flag(switches & 4, L::kEffectColor);
        if (switches & ~(4u | kStars | 1u)) odd(Odd::Switches, switches & ~7u, set, emitter);   // 1 changes nothing in what is drawn
        set_flag(b.at(kSoftOn) == 1, L::kCornerSoft);
        set_flag(b.at(kSoftOn) == 2, L::kSoft);
        if (b.at(kSoftOn) > 2) odd(Odd::Soft, b.at(kSoftOn), set, emitter);
        set_flag(b.at(kAngleOn) == 1, L::kCornerAngleFade);
        set_flag(b.at(kAngleOn) == 2, L::kAngleFade);
        if (b.at(kAngleOn) > 2) odd(Odd::Angle, b.at(kAngleOn), set, emitter);
        set_flag(b.at(kNearOn) == 1, L::kNearFade);
        set_flag(b.at(kFarOn) == 1, L::kFarFade);
        set_flag(b.at(kFlat), L::kFlat);
        set_flag(b.at(kSmallNear), L::kSmallNear);
        set_flag(b.at(kLargeFar), L::kLargeFar);
        l.stretch = b.at(kStretch) ? b.number(kSoftRow, 0) : 0.0f;
        l.gap = b.number(kGapRow, 0);
        set_flag(b.at(kWaveAlpha), L::kWaveAlpha);
        set_flag(b.at(kWaveSize), L::kWaveSize);
        set_flag(flags & 1u << 16, L::kFlipTurnX);
        set_flag(flags & 1u << 17, L::kFlipTurnY);
        set_flag(flags & 1u << 18, L::kFlipTurnZ);
        set_flag(shader == 2, L::kDistort);
        set_flag(shader == 1, L::kBend);
        set_flag(shader == 1 && b.at(kBendAll), L::kBendAll);
        set_flag(shader == 1 && b.at(kBendScreen), L::kBendScreen);
        set_flag(b.bits(kFlags, 1) & 1, L::kSameRandom);
        l.soft = b.number(kSoftRow, 1);
        for (int i = 0; i < 2; ++i) {
            l.angle_fade[i] = b.number(kAngle, 2 + i);
            l.corner_soft[i] = b.number(kAngle, i);
            l.size_at[i] = b.number(kSizeAt, i);
            l.near_fade[i] = b.number(kNearFar, i);
            l.far_fade[i] = b.number(kNearFar, 2 + i);
            l.centre[i] = b.number(kCentre, i);
            l.distort[i] = b.number(kDistortRow, i);
        }
        l.color_scale = b.number(kColorScale, 0);
        l.wave = flags & 1 ? own::ParticleWave::Sine : flags & 2 ? own::ParticleWave::Saw : flags & 4 ? own::ParticleWave::Square : own::ParticleWave::None;
        if (l.wave == own::ParticleWave::None && (b.at(kWaveAlpha) || b.at(kWaveSize))) odd(Odd::Wave, flags & 15, set, emitter);
        l.wave_amount = b.number(kWaveRow, 0);
        l.wave_period = b.number(kWaveRow, 2);
        l.wave_random = b.number(kWaveStart, 0);
        l.wave_phase = b.number(kWaveStart, 2);
        // The height has numbers of its own only where a byte says so. Else they are what nobody set, and would make it swing between all and nothing.
        const bool own_high = b.at(kWaveHigh) != 0;
        l.wave_high[0] = b.number(kWaveRow, own_high ? 1 : 0);
        l.wave_high[1] = b.number(kWaveRow, own_high ? 3 : 2);
        l.wave_high[2] = b.number(kWaveStart, own_high ? 3 : 2);
        l.wave_high[3] = b.number(kWaveStart, own_high ? 1 : 0);
        // No effect of the game does this (looked at in 655 that swing). A number read from a wrong place does, and in a still picture it cannot be seen.
        for (const float amount : {l.wave_amount, l.wave_high[0]})
            if (b.at(kWaveSize) && l.wave != own::ParticleWave::None && amount > 0.95f && (l.wave != own::ParticleWave::Square || amount < 1.05f))
                odd(Odd::Swing, static_cast<uint64_t>(std::min(amount, 1e6f) * 100 + 0.5f), set, emitter);

        using B = own::ParticleBlend;
        static constexpr B kBlends[6] = {B::Over, B::Add, B::Subtract, B::Multiply, B::Screen, B::Whole};
        const uint8_t blend = b.at(kBlend);
        l.blend = !b.at(kBlendOn) ? B::Over : blend < 6 ? kBlends[blend] : B::Add;
        if (blend > 5) odd(Odd::Blend, blend, set, emitter);
        set_flag(!b.at(kBlendOn), L::kSolid);
        l.test = b.at(kDepthOn) ? static_cast<own::ParticleTest>(b.at(kDepthTest) & 7) : own::ParticleTest::Always;
        kind.writes_depth = b.at(kDepthOn) && b.at(kDepthWrite);
        kind.order = static_cast<own::ParticleOrder>(b.at(kOrder) & 3);
        l.alpha_test = b.at(kAlphaOn) ? std::min<uint32_t>(b.at(kAlphaTest), 7) : 7;
        l.alpha_limit = b.at<float>(kAlphaLimit);
        l.side = std::min<uint32_t>(b.at(kSide), 2);
        using F = own::ParticleFacing;
        static constexpr F kFacings[10] = {F::Screen, F::Camera, F::UprightCamera, F::PlaneXY, F::PlaneXZ, F::Velocity, F::VelocityPlane, F::Upright, F::Velocity, F::VelocityPlane};
        const uint8_t facing = b.at(kFacing);
        l.facing = facing < 10 ? kFacings[facing] : F::Screen;
        if (facing > 7) odd(Odd::Facing, facing, set, emitter);
        l.turn = turns(b.bytes.data()) ? pick(kTurnKind, 7, Odd::Turn, own::ParticleTurn::Yzx) : own::ParticleTurn::None;
        const uint8_t offset = b.at(kOffsetKind);
        l.offset = offset != 2 ? b.number(kCentre, 2) : 0;
        set_flag(offset == 1 || offset == 3, L::kTowardsCamera);
        set_flag(offset == 3, L::kSameSize);
        if (b.at(kSeenFarther)) l.more |= L::kSeenFarther;
        if (offset == 0 && !band && b.at(kOffsetBySize)) l.more |= L::kOffsetBySize;
        if (offset > 3) odd(Odd::Offset, offset, set, emitter);
        for (int i = 0; i < 3; ++i) {
            l.turn_random[i] = b.number(kTurnRandom, i);
            l.turn_speed[i] = b.number(kTurnSpeed, i);
            l.turn_speed_random[i] = b.number(kTurnSpeedRandom, i);
        }
        l.turn_drag = b.number(kTurnSpeed, 3);

        l.color_from = l.more & L::kFlow ? own::ParticleColor::Texture : pick(kColorFrom, 4, Odd::ColorFrom, own::ParticleColor::Texture);
        l.alpha_from = pick(kAlphaFrom, 5, Odd::AlphaFrom, own::ParticleAlpha::First);
        const bool shape = !band && b.at<uint64_t>(kMeshId) != kNone && !(l.more & L::kFlow);   // a mesh without colours is white, which counts too
        for (uint32_t i = 0; i < 4; ++i) {             // the three textures and the mesh
            using I = own::ParticleInput;
            // The game's order for an alpha: itself, red, 1, and the two turned around.
            static constexpr I kAlphas[5] = {I::Own, I::Other, I::One, I::Inverse, I::OtherInverse};
            const uint32_t color_at = i < 3 ? kColorInput + i : kShapeInput, alpha_at = i < 3 ? kAlphaInput + i : kShapeInput + 1;
            if (i == 3 && !shape) break;
            (i < 3 ? l.color_input[i] : l.shape_color) = pick(color_at, 5, Odd::Input, I::Own);
            const uint8_t a = b.at(alpha_at);
            if (a > 4) odd(Odd::Input, a, set, emitter);
            (i < 3 ? l.alpha_input[i] : l.shape_alpha) = a < 5 ? kAlphas[a] : I::Own;
        }
        for (uint32_t i = 0; i < 3; ++i) {
            const bool used = i < 2 || shape;
            l.color_mix[i] = used ? pick(kColorMix + i, 3, Odd::Mix, own::ParticleMix::Multiply) : own::ParticleMix::Multiply;
            l.alpha_mix[i] = used ? pick(kAlphaMix + i, 3, Odd::Mix, own::ParticleMix::Multiply) : own::ParticleMix::Multiply;
        }

        // Less than nothing: a picture that is shown from -1 to 1, a colour that was set so, or one taken from another.
        const bool uses = l.color_from != own::ParticleColor::First;   // the pictures' colours
        bool takes = (uses && shader == 2 && (pictures & 3) == 1) || below_nothing(l, 0) || (l.color_from >= own::ParticleColor::Between && below_nothing(l, 1)) || l.color_mix[2] == own::ParticleMix::Subtract;
        takes = takes || (uses && shader == 1 && l.color_from == own::ParticleColor::Between);   // the picture behind can be brighter than 1
        for (uint32_t i = 0; i < 2; ++i)               // added ones can lead further than from one colour to the other
            takes = takes || (uses && pictures >> (i + 1) & 1 && (l.color_mix[i] == own::ParticleMix::Subtract || (l.color_mix[i] == own::ParticleMix::Add && l.color_from == own::ParticleColor::Between)));
        if (takes) l.more |= L::kTakesLight;

        if (custom == 0 || custom == 4) l.flags |= L::kSceneColors;
        if (b.at<uint32_t>(kStage) == kOnScreen) {     // lengths in the world mean nothing to it
            if (custom == 4 && bits & kOwnDepth) {
                l.more |= L::kOwnDepth;
                l.depth = material[6];
            } else {
                l.test = own::ParticleTest::Always;
            }
            kind.writes_depth = false;
            l.offset = 0;
            l.flags &= ~(L::kSoft | L::kCornerSoft | L::kFlat | L::kTowardsCamera | L::kSameSize | L::kSmallNear | L::kLargeFar | L::kNearFade | L::kFarFade);
            if (l.facing == F::UprightCamera) l.facing = F::Screen;   // no effect of the game does that
        }

        // 0 and 2: something else moves them, and their places are the new ones.
        const uint8_t motion = b.at(kMotion);
        kind.moves = motion == 1;
        if (motion > 2) odd(Odd::Motion, motion, set, emitter);
        if (b.at(kFollow) > 2) odd(Odd::Follow, b.at(kFollow), set, emitter);
        for (int i = 0; i < 3; ++i) kind.pull[i] = b.number(kPull, i) * b.number(kPull, 3);
        kind.world_pull = kind.moves && b.at(kWorldPull);
        kind.drag = b.number(kDrag, 0);

        // No whole number in a look is large enough to have all of these bits.
        const auto endless = [](uint32_t bits) { return (bits & 0x7f800000) == 0x7f800000; };
        std::array<uint32_t, sizeof(own::ParticleLook) / 4> words;
        std::memcpy(words.data(), &kind.look, sizeof words);
        const auto bad = std::find_if(words.begin(), words.end(), endless);
        if (bad != words.end()) leave(Odd::Number, static_cast<uint64_t>(bad - words.begin()));
        for (const float v : {kind.pull[0], kind.pull[1], kind.pull[2], kind.drag})
            if (!std::isfinite(v)) leave(Odd::Number, words.size());
        if (kind.moves && kind.drag < 0) leave(Odd::Drag, std::bit_cast<uint32_t>(kind.drag));
    }
    void leave(Odd what, uint64_t value) {
        odd(what, value, set, emitter);
        drawn = false;
    }
};

// Whether an emitter's look takes numbers of its own.
bool has_numbers(const Block& block) {
    const auto custom = block.at<uint32_t>(kCustom);
    return custom == 2 || custom == 3 || custom == kMark || (custom == 1 && block.at<uint32_t>(kMaterialBits) & (kTwoTone | kNearSide)) ||
           (custom == 4 && block.at<uint32_t>(kMaterialBits) & kOwnDepth);
}
// The numbers of a look of its own that an emitter's resource leads to: only those that its bits ask for. The others can be anything.
bool read_material(Reader& r, const Block& block, Addr resource, Numbers& to) {
    to = {1, 1, 1, 0, 0, 0, 1, 0, 1, 1, 0, 0, 0, 1, 1};
    const auto custom = block.at<uint32_t>(kCustom), bits = block.at<uint32_t>(kMaterialBits);
    const Addr at = r.ptr(resource, 768);
    const auto take = [&](uint32_t first, uint32_t count, float most, float least = 0) {
        const Addr from = at + 4 * first;
        r.ok = r.ok && at && at % 4 == 0;
        if (!r.span(from, 4 * count)) return;          // one check for all of them: this runs with each read
        std::memcpy(&to[first], reinterpret_cast<const void*>(from), 4 * count);
        for (uint32_t i = first; i < first + count; ++i) r.ok = r.ok && to[i] >= least && to[i] <= most;
    };
    if (custom == 3) {
        take(0, 8, 100);
        if (bits & 16) take(8, 1, 100);
        if (bits & 64) take(9, 4, 1000, -1000);
        if (bits & kLitNearSide) take(13, 2, 1000);
    } else if (custom == 2) {
        take(4, 1, 100, -100);
        if (bits == kFoam) take(5, 5, 100);
    } else if (custom == 1) {
        if (bits & kTwoTone) take(0, 6, 100);
        if (bits & kNearSide) take(9, 1, 1000);
    } else if (custom == 4) {
        if (bits & kOwnDepth) take(6, 1, 1);
    } else if (custom == kMark) {
        using M = own::ParticleMark;
        take(0, 3, 1000);
        take(3, 1, 1000, -1000);
        take(5, 2, 100);
        if (bits & M::kSlope) take(4, 1, 1, -1);
        if (bits & M::kNormalMap) take(7, 1, 100, -100);
        if (bits & M::kRelief) take(8, 3, 1000);
    }
    return r.ptr(resource, 768) == at && r.ok;      // the game has not turned to others meanwhile
}

// ---- What is kept ----
// What tells one mesh from another. The memory of one that was given back can hold a new one.
struct MeshSource {
    uint64_t id;                                       // the name of it that an emitter's settings have
    std::array<uint8_t, 144> description, vertices;
    std::array<uint8_t, 64> shape;
    bool operator==(const MeshSource&) const = default;
};
struct Kept {
    Addr resource = 0;                                 // the emitter's
    int32_t band_kind = 0;                             // as the resource says it
    std::array<uint64_t, 3> ids = {};                  // of its textures, as the resource names them. One can come after the emitter
    Addr textures[3] = {};                             // the texture objects, 0: none
    uint64_t maps[3] = {};                             // the textures' handles at the last look
    std::shared_ptr<const own::ParticleKind> kind;     // null: it is not drawn
    std::shared_ptr<const own::ParticleMesh> mesh;     // and where it was read
    Addr mesh_at = 0;                                  // 0: it asks for one that is not there yet. Until then it is a square, as in the game
    bool asks_for_shape = false;                       // for a mesh, or for what its square is cut to
    MeshSource mesh_source = {};
    Numbers material = {};                             // the game can change them where they are, or turn to others
    uint64_t used = 0;                                 // the last read that needed it
    uint64_t looked = 0;                               // the last read that compared it with the game's, and what came out
    bool holds = false;
    bool stars = false;                                // it shows as much as the stars of the sky do
    bool mark = false;                                 // its particles go to the marks
    bool walls = false, flat = false;                  // it is seen through walls, and its second colour is for that
    uint8_t motion = 0, follow = 0;
    bool ours() const { return kind && kind->forces && !mark; }   // ours can move its particles
    uint64_t again = 0;                                // the read that tries it again as something of it was not loaded, 0: it is as it is
    uint32_t tries = 0;
    uint64_t listed = 0;                               // the read whose list of kinds and meshes has it, and where
    uint32_t kind_number = 0, mesh_number = own::kSquareParticle;
    std::unique_ptr<Block> block;
    std::string set, emitter;
    std::list<Addr>::iterator place;                   // in g_order
};
struct KeptMesh {
    MeshSource source;
    std::shared_ptr<const own::ParticleMesh> mesh;
    uint64_t used = 0;
    size_t bytes() const { return mesh->triangles.size() * sizeof(own::ParticleMesh::Vertex); }
};
// An emitter as it is read. The block's address leads to its kind.
struct Raw {
    Addr set, block, resource;
    Addr at;                                           // itself
    uint32_t resource_number;
    Kept* kept;                                        // null: its kind is new or has changed
    Addr moves;                                        // the emitter, when ours moves its particles
    uint32_t capacity;                                 // for that, the places that it may have
    bool dark = false;                                 // one of its particles took a colour below nothing from what made it
    own::ParticleEmitter e;
};
std::mutex g_mutex;                                    // of all below. Graphs can start on more than one thread
std::unordered_map<Addr, Kept> g_kinds;                // at most kMostKinds
std::list<Addr> g_order;                               // of g_kinds: the one that was not needed for longest is the first
std::unordered_map<Addr, KeptMesh> g_meshes;
size_t g_mesh_bytes = 0;                               // of g_meshes
std::vector<Raw> g_raw;
std::vector<std::shared_ptr<own::Particles>> g_lists;  // that are filled in turn
uint64_t g_time = 0;                                   // counts reads
constexpr uint64_t kForget = 1800, kForgetFull = 60;   // reads. The second while there are too many
constexpr size_t kMostMeshBytes = 64u << 20, kMostKinds = 2048, kMostLists = 16;

// Everything that a read met, so that a list that leads back into itself ends.
class Met {
public:
    void start() { ++read_; }
    bool again(Addr a) {                               // also when it is full, which the limits for sets and emitters do not let happen
        for (uint32_t i = static_cast<uint32_t>(a * 0x9e3779b97f4a7c15 >> 49), n = 0; n < kSize; i = (i + 1) % kSize, ++n) {
            Entry& e = entries_[i];
            if (e.read != read_) {
                e = {a, read_};
                return false;
            }
            if (e.at == a) return true;
        }
        return true;
    }
private:
    static constexpr uint32_t kSize = 1u << 15;
    static_assert(kSize > 2 * (kMaxSets + kMaxEmitters));
    struct Entry { Addr at; uint64_t read; };
    std::vector<Entry> entries_ = std::vector<Entry>(kSize);
    uint64_t read_ = 0;
} g_met;

// std::trunc of a number that is above 0, without the call: from 2^23 on a float has no part behind the point.
float whole(float v) { return v < 8388608.0f ? static_cast<float>(static_cast<int32_t>(v)) : v; }

// As Reader::span for an array of more than one page: it asks for all of them at once where it can.
bool array_span(Reader& r, Addr at, uint64_t bytes) {
    if (r.ok && !snapshot_span && mem::RecordingPages::current().committed_span(at, bytes)) return true;
    return r.span(at, bytes);
}

template<class T> T value(const uint8_t* bytes, uint32_t offset) {
    T v;
    std::memcpy(&v, bytes + offset, sizeof v);
    return v;
}
constexpr uint32_t kTextureHeader = 0xb0, kTextureId = 0x90;

// The handle of a texture that a resource holds, 0: it is another one now.
uint64_t texture_handle(Reader& r, Addr object, uint64_t id, Addr sampler) {
    const Addr header = object - kTextureHeader;
    const auto h = r.get<nvn::be::GuestHeader>(object, 0);
    const auto s = r.get<uint32_t>(sampler, 40);
    if (!r.ok || r.get<uint32_t>(header, 0) != 0x49545242 || r.get<uint64_t>(header, kTextureId) != id || h.magic != nvn::be::kGuestMagic ||
        h.kind != static_cast<uint32_t>(nvn::be::Texture::kKind) || !h.host || id > 0xfffff || s > 0xfff) return 0;
    return nvn::be::make_texture_handle(static_cast<uint32_t>(id), s) | uint64_t{own::texture_tag(reinterpret_cast<uint64_t>(h.host))} << 32;
}

struct Walk {
    uint32_t sets = 0, emitters = 0, failed = 0, dropped = 0, moved_by_gpu = 0, left = 0;
    uint32_t slots = 0, particles = 0, no_number = 0;
    uint32_t hidden = 0;                               // emitters that the game does not draw in the scene either
    bool ours = false;                                 // ours moves what the game's GPU work would
    uint32_t hidden_sets = 0;
    uint32_t children = 0;                             // emitters that belong to another's particles
    Addr odd_view = 0;
    float walls = 0;                                   // the alpha of what is seen through walls. 0: nothing is
    uint32_t flat = 0;                                 // some of that has one colour. 1: but not over people. 2: also where nothing stands before it
    uint32_t views = 0;                                // the bits of the view that is drawn, as sets and emitters say for which views they are
    float color[3] = {1, 1, 1}, stars = 1;
    float whole = 1, fades_near = 0;                   // of the set that is read: it hangs on something that gives way to the camera
};

bool mesh_source(Reader& r, Addr mesh, MeshSource& to) {
    const auto part = [&](Addr at, auto& bytes) {
        if (array_span(r, at, bytes.size())) std::memcpy(bytes.data(), reinterpret_cast<const void*>(at), bytes.size());
    };
    part(mesh, to.description);
    part(r.ptr(mesh, 24), to.vertices);
    part(r.ptr(mesh, 40), to.shape);
    return r.ok;
}

void needed(Kept& k) {
    if (k.used == g_time) return;
    k.used = g_time;
    g_order.splice(g_order.end(), g_order, k.place);
}

// What was left out since the last line of the log as one of its values is no number, or far too large: which value, of what, and how often. Under
// g_mutex.
struct Numberless {
    Addr block;
    const char* value;
    uint32_t part, bits;                               // which of its numbers, and the first one that was seen there
    uint32_t count;
    std::string of;                                    // empty: not known yet. What is seen for the first time is only kept after it has been read
};
std::vector<Numberless> g_numberless;
uint32_t g_more_numberless = 0;                        // those that found no place there
std::string name_of(Addr block) {
    const auto kind = g_kinds.find(block);
    return kind != g_kinds.end() ? kind->second.set + " / " + kind->second.emitter : std::string();
}
// `limit`: what each of the numbers has to stay below.
void numberless(Walk& walk, Addr block, const char* value, std::span<const float> numbers, float limit = std::numeric_limits<float>::infinity()) {
    ++walk.no_number;
    auto at = std::find_if(numbers.begin(), numbers.end(), [&](float v) { return !(std::abs(v) < limit); });
    if (at == numbers.end()) at = std::max_element(numbers.begin(), numbers.end(), [](float a, float b) { return std::abs(a) < std::abs(b); });   // only all of them together
    const uint32_t part = static_cast<uint32_t>(at - numbers.begin());
    const auto it = std::find_if(g_numberless.begin(), g_numberless.end(), [&](const Numberless& n) { return n.block == block && n.value == value && n.part == part; });
    if (it != g_numberless.end()) {
        ++it->count;
        if (it->of.empty()) it->of = name_of(block);
    } else if (g_numberless.size() < 16) {
        g_numberless.push_back({block, value, part, std::bit_cast<uint32_t>(*at), 1, name_of(block)});
    } else {
        ++g_more_numberless;
    }
}

uint32_t g_new_numbers = 0;                            // kinds made anew because their numbers had changed, since the last line of the log

// Whether what is kept of a kind is still what the game has. All of its emitters share the answer. The settings hardly ever change while they stay at
// their place: each read compares the start, with their name and switches, what their textures lie on, and one of the other parts in turn.
bool still(Kept& k, Addr block, Addr resource) {
    if (k.looked == g_time) return k.holds && k.resource == resource;
    k.looked = g_time;
    k.holds = false;
    if (k.resource != resource || (k.again && (g_time >= k.again || k.used + 1 < g_time))) return false;   // or it was gone for a while: this can be another at its place
    Reader r;
    if (!array_span(r, block, kBlockBytes)) return false;
    constexpr uint32_t kStart = 192, kPart = 256, kParts = (kBlockBytes - kStart + kPart - 1) / kPart;
    const uint32_t from = kStart + static_cast<uint32_t>(g_time % kParts) * kPart;
    const auto *now = reinterpret_cast<const uint8_t*>(block), *then = k.block->bytes.data();
    static_assert(kCutId == kMeshId + 8);
    if (std::memcmp(now, then, kStart) || std::memcmp(now + kMeshId, then + kMeshId, 16) || std::memcmp(now + from, then + from, std::min(kPart, kBlockBytes - from))) return false;
    if (r.get<int32_t>(resource, kBandKind) != k.band_kind) return false;
    if (r.get<std::array<uint64_t, 3>>(resource, kPictureIds) != k.ids) return false;
    for (uint32_t i = 0; i < 3 && k.kind; ++i)
        if (k.textures[i] && !(k.maps[i] = texture_handle(r, k.textures[i], k.ids[i], r.ptr(resource, 96 + 8 * i)))) return false;
    if (k.asks_for_shape && r.ptr(resource, 120) != k.mesh_at) return false;
    if (k.mesh) {
        MeshSource source = {k.mesh_source.id};
        if (!mesh_source(r, k.mesh_at, source) || !(source == k.mesh_source)) return false;
    }
    if (has_numbers(*k.block)) {
        Numbers now;
        if (!read_material(r, *k.block, resource, now)) return false;
        if (now != k.material) {
            ++g_new_numbers;
            return false;
        }
    }
    return k.holds = r.ok;
}

// The vertices of a band that the game has made for this frame, two for each point: one for each of its edges. We need one of the two.
bool band_points(Addr block, Addr vertices, uint32_t count, int32_t kind, own::Particles& out, own::ParticleBand& band, Walk& walk) {
    const uint32_t points = count / 2;
    if (points < 2) return true;
    if (out.band_points.size() + points > kMaxBandPoints || out.bands.size() >= kMaxBands) {
        ++walk.dropped;
        return true;
    }
    Reader r;
    if (!array_span(r, vertices, uint64_t{count} * kBandVertex)) return false;
    const auto* from = reinterpret_cast<const uint8_t*>(vertices);
    band.first = static_cast<uint32_t>(out.band_points.size());
    band.count = points;
    std::copy_n(value<std::array<float, 3>>(from, kind == kDrifting ? 64 : 32).data(), 3, band.axis);
    float sum = 0;                                     // also not a number, if one is none
    for (const float v : band.random) sum += std::abs(v);
    for (const auto& c : band.color)
        for (const float v : c) sum += std::abs(v);
    for (const float v : band.axis) sum += std::abs(v);
    sum += std::abs(band.age) + std::abs(band.life);
    std::array<float, 16> odd = {};                    // the first point that has something else than a usual number
    bool points_odd = false;
    for (uint32_t i = 0; i < points; ++i, from += 2 * kBandVertex) {
        auto f = value<std::array<float, 16>>(from, 0);
        // What no band of this kind has. The game may not write it: then it is left from whatever had the memory before, and can be anything.
        if (kind == kDrifting) f[11] = f[15] = 0;
        else std::fill(f.begin() + 12, f.end(), 0.0f);
        float point = 0;
        for (const float v : f) point += std::abs(v);
        if (!(point < 1e12f) && !points_odd) {
            points_odd = true;
            odd = f;
        }
        sum += point;
        own::BandPoint p = {{f[0], f[1], f[2]}, std::abs(f[3]), {f[4], f[5], f[6]}, kind == kDrifting ? f[7] : f[11], {f[8], f[9], f[10]}, 0, {f[7], f[7], f[7]}, 0};
        if (kind == kDrifting) std::copy_n(f.data() + 12, 3, p.along);
        out.band_points.push_back(p);
    }
    if (sum < 1e12f) {
        out.bands.push_back(band);
    } else {
        out.band_points.resize(band.first);
        if (points_odd) {
            numberless(walk, block, "a band's point", odd, 1e12f);
        } else {
            std::vector<float> all = {band.age, band.life};
            all.insert(all.end(), std::begin(band.axis), std::end(band.axis));
            all.insert(all.end(), std::begin(band.random), std::end(band.random));
            for (const auto& c : band.color) all.insert(all.end(), std::begin(c), std::end(c));
            numberless(walk, block, "a band (age, life, axis, chance, color)", all, 1e12f);
        }
    }
    return true;
}

// The bands of an emitter. They stay for a while after its particles.
bool read_bands(const uint8_t* e, const uint8_t* settings, int32_t kind, own::Particles& out, own::ParticleEmitter& to, Walk& walk) {
    to.first_band = static_cast<uint32_t>(out.bands.size());
    const Addr made = value<Addr>(e, 1048);
    if (!made) return true;
    Reader r;
    if (!array_span(r, made, 60)) return false;
    const auto* m = reinterpret_cast<const uint8_t*>(made);
    const bool joined = kind == kJoined;
    if (!m[joined ? 32 : 16]) return true;             // there are no vertices yet
    const auto buffer = value<uint32_t>(m, joined ? 40 : 56);
    if (buffer > 2) return false;
    const Addr vertices = value<Addr>(e, 1960 + 0x50 + 8 * buffer);
    if (!vertices) return true;
    if (joined) {
        const auto count = value<uint32_t>(m, 36);
        if (count > 2 * kMaxBandPoints) return false;
        own::ParticleBand band;
        std::memcpy(band.random, m + 16, sizeof band.random);
        band.age = to.time + to.step;
        band.life = static_cast<float>(value<int32_t>(settings, 2232));
        if (!band_points(value<Addr>(e, 160), vertices, count, kind, out, band, walk)) return false;
        to.bands = static_cast<uint32_t>(out.bands.size()) - to.first_band;
        return true;
    }
    const auto room = value<uint32_t>(m, 32), places = value<uint32_t>(m, 40);
    if (room > 2 * kMaxBandPoints || places > kMaxBandWalk) return false;
    const bool drifting = kind == kDrifting;
    const uint32_t bytes = drifting ? 160 : 144;
    const auto add = [&](Addr at) {
        if (!array_span(r, at, bytes)) return false;
        const auto* b = reinterpret_cast<const uint8_t*>(at);
        const auto count = value<uint32_t>(b, 120), place = value<uint32_t>(b, drifting ? 124 : 116);
        if (count < 4) return true;
        if (count > room || place >= places) return false;
        own::ParticleBand band;
        std::memcpy(band.color, b, sizeof band.color);
        std::memcpy(band.random, b + 32, sizeof band.random);
        band.age = value<float>(b, drifting ? 128 : 124);
        band.life = value<float>(b, drifting ? 132 : 128);
        return band_points(value<Addr>(e, 160), vertices + uint64_t{place} * room * kBandVertex, count, kind, out, band, walk);
    };
    const uint32_t rows = std::min(value<uint32_t>(e, 560), kMaxBandWalk);
    if (const Addr list = value<Addr>(e, 176); list && rows) {
        if (!array_span(r, list, uint64_t{rows} * 32)) return false;
        for (uint32_t i = 0; i < rows; ++i) {
            const Addr at = value<Addr>(reinterpret_cast<const uint8_t*>(list), 32 * i + 24);
            if (!at) continue;
            const bool used = drifting ? r.get<uint8_t>(at, 144) == 1 : r.get<uint8_t>(at, 132) == 1;
            if (!r.ok) return false;
            if (used && r.get<int32_t>(at, 112) >= 1 && !add(at)) return false;
        }
    }
    uint32_t steps = 0;
    for (Addr at = value<Addr>(m, 24); at; at = r.ptr(at, 104)) {   // those whose particle is gone
        if (++steps > kMaxBandWalk) return false;
        if (r.get<int32_t>(at, 112) >= 1 && !add(at)) return false;
        if (!r.ok) return false;
    }
    to.bands = static_cast<uint32_t>(out.bands.size()) - to.first_band;
    return r.ok;
}

// How old a particle is, by its emitter's clock. One that is born now can be a little off, as that clock was taken back by one step.
inline float age_of(const own::ParticleEmitter& e, float born) {
    const float age = e.time - born;
    return age < 0 && age > -0.01f * e.step ? 0 : age;
}

// One emitter's particles. False: something could not be read.
bool read_emitter(Addr emitter, Addr set, uint32_t resource_number, const float (&set_scale)[3], own::Particles& out, Walk& walk) {
    Reader r;
    if (!array_span(r, emitter, kEmitterBytes)) return false;
    const auto* e = reinterpret_cast<const uint8_t*>(emitter);
    const auto stage = value<uint32_t>(e, 1024);
    if (!e[2] || !(value<uint32_t>(e, 64) & walk.views) || stage >= 32 || !(kSceneStages >> stage & 1)) {   // off, or for others
        ++walk.hidden;
        return true;
    }
    Raw raw = {};
    raw.set = set;
    raw.at = emitter;
    raw.resource_number = resource_number;
    raw.block = value<Addr>(e, 160);
    raw.resource = value<Addr>(e, 568);
    if (r.ptr(raw.resource, 16) != raw.block || !raw.block || !r.ok) return false;
    const auto it = g_kinds.find(raw.block);
    raw.kept = it != g_kinds.end() && still(it->second, raw.block, raw.resource) ? &it->second : nullptr;
    uint8_t motion, follow;
    if (raw.kept) {
        needed(*raw.kept);
        motion = raw.kept->motion;
        follow = raw.kept->follow;
    } else {
        if (!array_span(r, raw.block, kBlockBytes)) return false;
        const auto* block = reinterpret_cast<const uint8_t*>(raw.block);
        motion = block[kMotion];
        follow = block[kFollow];
    }
    // Only what it sets free or the lamp it carries is wanted. Its own particles live, but nothing says how they look.
    const auto* settings = reinterpret_cast<const uint8_t*>(raw.block);
    if (!settings[kShown]) {
        ++walk.hidden;
        return true;
    }

    own::ParticleEmitter& to = raw.e;
    to.name = emitter;
    to.on_screen = value<uint32_t>(e, 1024) == kOnScreen;
    to.pass = to.on_screen ? own::ParticlePass::Normal : kPasses[std::min(value<uint32_t>(e, 1024), 4u)];
    to.set = static_cast<uint32_t>(out.sets.size()) - 1;
    to.step = value<float>(e, 76);
    to.time = value<float>(e, 68) - to.step;           // its clock has gone on since it was made ready for the picture
    const auto* s = reinterpret_cast<const uint8_t*>(set);
    const float out_by = value<float>(e, 112), in_by = value<float>(e, 116);
    to.fade = value<float>(s, 268) * (settings[kOutAlpha] ? out_by : 1.0f) * (settings[kInAlpha] ? in_by : 1.0f);
    if (!e[0]) {                                       // what its particles set free does not give way
        const auto look = value<uint32_t>(settings, kCustom), bits = value<uint32_t>(settings, kMaterialBits);
        if ((look == 1 && !(bits & kNeverNear)) || (look == 3 && !(bits & kLitNeverNear))) {
            to.fade *= walk.whole;
            to.fades_near = walk.fades_near;
            if (!(walk.whole > 0)) {                   // also what does not look at its alpha
                ++walk.hidden;
                return true;
            }
        }
    }
    if (!(std::abs(to.fade) < 1e6f)) return false;
    const bool by_alpha = settings[kBlendOn] && settings[kBlend] < 3;
    const float size_by = (settings[kOutSize] ? out_by : 1.0f) * (settings[kInSize] ? in_by : 1.0f);
    if (!(out_by > 0) || (by_alpha && !(to.fade > 0)) || !(size_by > 0)) {   // faded away
        ++walk.hidden;
        return true;
    }
    for (int c = 0; c < 2; ++c) {
        for (int i = 0; i < 3; ++i) to.color[c][i] = value<float>(e, 1572 + 12 * c + 4 * i) * value<float>(e, 1056 + 16 * c + 4 * i) * value<float>(s, 256 + 4 * i);
        to.color[c][3] = value<float>(e, 1620 + 12 * c) * value<float>(e, 1068 + 16 * c);
        for (const float v : to.color[c])
            if (!(std::abs(v) < 1e6f)) return false;
    }
    const bool first = settings[2014] && settings[2018], second = settings[2015] && settings[2019];
    if (e[0] && (first || second)) {                   // a child whose alpha goes with that of what made it
        const Addr parent = value<Addr>(e, 1352);
        if (!parent || !array_span(r, parent, kEmitterBytes)) return false;
        const auto* from = reinterpret_cast<const uint8_t*>(parent);
        const Addr by = value<Addr>(from, 160);
        if (!by || !array_span(r, by, kBlockBytes)) return false;
        const auto* theirs = reinterpret_cast<const uint8_t*>(by);
        if (first) to.color[0][3] *= value<float>(from, 1620);
        if (second) to.color[1][3] *= value<float>(from, 1632);
        to.fade *= (theirs[kOutAlpha] ? value<float>(from, 112) : 1.0f) * (theirs[kInAlpha] ? value<float>(from, 116) : 1.0f);
        if (!(std::abs(to.color[0][3]) < 1e6f && std::abs(to.color[1][3]) < 1e6f && std::abs(to.fade) < 1e6f)) return false;
    }
    for (int i = 0; i < 3; ++i) to.size[i] = set_scale[i] * size_by;
    for (const float v : to.size)
        if (!(std::abs(v) < 1e6f)) return false;
    for (int row = 0; row < 3; ++row)
        for (int column = 0; column < 4; ++column) to.axes[4 * row + column] = value<float>(e, 832 + 16 * column + 4 * row);
    for (const float v : to.axes)
        if (!(std::abs(v) < 1e7f)) return false;
    if (motion == 1 && settings[kWorldPull] && follow != 1 && follow != 2) {   // those have their own axes
        // Turned by the emitter's second matrix, which has no scale of its own. The game divides the sum down a column by the length of the row with the
        // same number. That is a plain turn as long as nothing above the emitter is stretched, and we do as it does where something is.
        for (int i = 0; i < 3; ++i) {
            float sum = 0, square = 0;
            for (int j = 0; j < 3; ++j) {
                const float across = value<float>(e, 896 + 16 * j + 4 * i);
                square += across * across;
                sum += value<float>(e, 896 + 16 * i + 4 * j) * value<float>(settings, 16 * kPull + 4 * j);
            }
            if (!(square < 1e14f)) return false;
            to.pull[i] = square > 0 ? sum * value<float>(settings, 16 * kPull + 12) / std::sqrt(square) : 0.0f;
            if (!(std::abs(to.pull[i]) < 1e7f)) return false;
        }
    }
    to.first = walk.particles;
    const bool unknown = raw.kept && !raw.kept->kind;  // ours cannot draw it. The view lacks something only if it has any
    if (const auto kind = r.get<int32_t>(raw.resource, kBandKind); kind >= kJoined && kind <= kDrifting) {
        const size_t bands = out.bands.size(), points = out.band_points.size();
        if (!r.ok || motion || !read_bands(e, settings, kind, out, to, walk)) {   // the game makes none where its GPU work moves the particles
            out.bands.resize(bands);
            out.band_points.resize(points);
            to.bands = 0;
            return r.ok && motion;
        }
        if (unknown) {
            walk.left += to.bands != 0;
            out.bands.resize(bands);
            out.band_points.resize(points);
            return true;
        }
        if (to.bands || !raw.kept) g_raw.push_back(raw);
        return true;
    }

    // The game draws as many places as were in use at once so far. What is after them is left from whatever had the memory before.
    const auto places = value<uint32_t>(e, 560);
    const auto capacity = static_cast<uint32_t>(std::clamp<int64_t>(value<int32_t>(e, 40), 0, places));
    if (!capacity) {
        if (motion == 2 && walk.ours) own_move_starts(emitter);
        return true;
    }
    if (capacity > kMaxCapacity || !(std::abs(to.time) < 1e9f) || !(to.step >= 0 && to.step < 1e4f)) return false;
    using Four = std::array<float, 4>;
    // The game has up to three sets of these lists and fills them in turns where the processor moves the particles. It says which one is this picture's.
    const Addr turn_of = value<Addr>(e, kListsNow) - emitter - kLists;
    const uint32_t lists = turn_of == kListsBytes || turn_of == 2 * kListsBytes ? static_cast<uint32_t>(turn_of) : 0;
    const bool turned_too = turns(settings), along = along_way(settings), by_way = own_by_way(settings), tinted = own_tinted(e, settings);
    const uint64_t bytes = uint64_t{capacity} * sizeof(Four);
    // Each address is taken once: the game can fill the emitter anew meanwhile, and what is read has to be what was asked for.
    std::array<Addr, 11> addresses;                    // of the lists from 200 to 280
    std::memcpy(addresses.data(), e + lists + kLists, sizeof addresses);
    const auto address = [&](uint32_t offset) { return addresses[(offset - kLists) / 8]; };
    // The game has all lists of an emitter in one small piece of memory. To ask for the whole piece costs what one list costs, and where it can be read
    // so can they. Where it cannot, or they are far apart, each is asked for.
    Addr from = ~Addr{0}, last = 0;
    const auto wanted = [&](uint32_t offset) {
        from = std::min(from, address(offset));
        last = std::max(last, address(offset));
    };
    for (const uint32_t offset : {200u, 208u, 224u, 232u}) wanted(offset);
    if (turned_too) wanted(240);
    if (by_way && motion != 1) wanted(216);
    if (follow == 1 || follow == 2)
        for (const uint32_t offset : {264u, 272u, 280u}) wanted(offset);
    if (tinted) wanted(248);
    Reader piece;
    const bool together = r.ok && from && last - from < kListsTogether && array_span(piece, from, last - from + bytes);
    const auto list = [&](uint32_t offset) {
        const Addr a = address(offset);
        const bool inside = together && a >= from && a <= last;
        return a % 4 == 0 && (inside || array_span(r, a, bytes)) ? reinterpret_cast<const Four*>(a) : nullptr;
    };
    const Four *place = list(200), *velocity = list(208), *size = list(224), *random = list(232);
    if (!place || !velocity || !size || !random) return false;
    if (unknown) {
        for (uint32_t i = 0; i < capacity; ++i)
            if (const float age = age_of(to, velocity[i][3]); age >= 0 && age < place[i][3] && age < whole(place[i][3])) {
                ++walk.left;
                break;
            }
        return true;
    }
    const Four* turn = turned_too ? list(240) : nullptr;
    if (turned_too && !turn) return false;
    // Those that stretch or face along their way need it as it was, with all that moves them: some are carried along without any speed of their own. It is the
    // last one that was one, so that what comes to rest keeps it. Those that we move have it from there.
    const Four* gone = by_way && motion != 1 ? list(216) : nullptr;
    if (by_way && motion != 1 && !gone) return false;
    const Four* rows[3] = {};
    if (follow == 1 || follow == 2)
        for (int i = 0; i < 3; ++i)
            if (!(rows[i] = list(264 + 8 * i))) return false;
    // Colour and alpha at once: the one that is not asked for is 1 there. The game has such a list for the second colour too, but nothing it draws reads it.
    const Four* tint = tinted ? list(248) : nullptr;
    if (tinted && !tint) return false;
    if (walk.particles >= kMaxParticles || capacity > kMaxSlots - walk.slots) {
        ++walk.dropped;
        return true;
    }
    walk.slots += capacity;
    if (motion == 2 && walk.ours && !to.on_screen && (raw.kept ? raw.kept->ours() : value<uint32_t>(settings, kCustom) != kMark)) {
        raw.moves = emitter;
        raw.capacity = capacity;
        g_raw.push_back(raw);
        return true;
    }
    // The list is made once for the most that these can be, and stays that long.
    const uint32_t room = std::min(walk.particles + capacity, kMaxParticles);
    if (out.particles.size() < room) out.particles.resize(std::max<size_t>(room, std::min<size_t>(out.particles.size() * 3 / 2 + 1024, kMaxParticles)));
    own::Particle* const all = out.particles.data();
    static_assert(offsetof(own::Particle, velocity) == 16 && offsetof(own::Particle, size) == 32 && offsetof(own::Particle, random) == 48 && offsetof(own::Particle, turn) == 64 &&
                  offsetof(own::Particle, axes) == 76 && sizeof(own::Particle) == 80);
    const __m128 letters = _mm_castsi128_ps(_mm_set1_epi32(0x7fffffff)), most = _mm_set1_ps(3.402823466e+38f);
    const auto finite = [&](__m128 v) { return _mm_cmple_ps(_mm_and_ps(v, letters), most); };
    if (tint) to.first_tint = static_cast<uint32_t>(out.tints.size());
    uint32_t n = walk.particles;
    for (uint32_t i = 0; i < capacity; ++i) {
        const float age = age_of(to, velocity[i][3]);
        if (!(age >= 0 && age < place[i][3])) continue;    // empty, as most are
        const float life = whole(place[i][3]);
        if (!(age < life)) continue;
        if (n == room) {
            ++walk.dropped;
            break;
        }
        __m128 way = _mm_loadu_ps(velocity[i].data());
        const __m128 at = _mm_loadu_ps(place[i].data()), large = _mm_loadu_ps(size[i].data()), any = _mm_loadu_ps(random[i].data()),
                     turned = turn ? _mm_loadu_ps(turn[i].data()) : _mm_setzero_ps();
        __m128 good = _mm_and_ps(_mm_and_ps(finite(at), finite(way)), _mm_and_ps(finite(large), finite(any)));
        if (tint) good = _mm_and_ps(good, finite(_mm_loadu_ps(tint[i].data())));
        if (_mm_movemask_ps(good) != 15 || (_mm_movemask_ps(finite(turned)) & 7) != 7) {
            const auto look = [&](const char* name, const Four& v, uint32_t numbers = 4) {
                if (std::all_of(v.begin(), v.begin() + numbers, [](float x) { return std::isfinite(x); })) return false;
                numberless(walk, raw.block, name, std::span(v).first(numbers));
                return true;
            };
            if (!(look("place and life", place[i]) || look("way and birth", velocity[i]) || look("size and momentum", size[i]) || look("chance", random[i]) || (turn && look("turn", turn[i], 3)) || (tint && look("tint", tint[i])))) ++walk.no_number;   // the game has just written it anew
            continue;
        }
        if (gone) {
            const Four &g = gone[i], &v = velocity[i];
            const float size_of = std::hypot(g[0], g[1], g[2]);
            float by = motion == 0 && to.step > 0 ? 1 / to.step : 1.0f;   // in a unit of time
            if (settings[kStretch] && !(to.step > 0))  // time stands still. One without a speed of its own still faces where it led to
                by = size_of > 0 ? std::max(std::hypot(v[0], v[1], v[2]) * (motion == 0 ? size[i][3] : 1.0f), along ? 1e-3f : 0.0f) / size_of : 0.0f;
            way = _mm_setr_ps(g[0] * by, g[1] * by, g[2] * by, v[3]);
            if (_mm_movemask_ps(finite(way)) != 15) {
                Four gone_by;
                _mm_storeu_ps(gone_by.data(), way);
                numberless(walk, raw.block, "way it has gone", gone_by);
                continue;
            }
        }
        own::Particle& p = all[n];
        _mm_storeu_ps(p.place, at);
        p.life = life;
        _mm_storeu_ps(p.velocity, way);                // and when it was born
        p.born = std::min(p.born, to.time);
        _mm_storeu_ps(p.size, large);                  // and its momentum
        if (gone || motion == 2) p.momentum = 1;       // it is in the way they have gone. The graphics card's are not slowed by it
        _mm_storeu_ps(p.random, any);
        _mm_storeu_ps(p.turn, turned);
        p.axes = own::kNoAxes;
        if (rows[0]) {
            own::ParticleAxes a;
            for (int row = 0; row < 3; ++row) {
                std::copy_n(rows[row][i].data(), 4, a.data() + 4 * row);
                if (follow == 2) a[4 * row + 3] = to.axes[4 * row + 3];   // only the direction it was born with
            }
            if (!std::all_of(a.begin(), a.end(), [](float v) { return std::abs(v) < 1e7f; })) {
                numberless(walk, raw.block, "axes", a, 1e7f);
                continue;
            }
            p.axes = static_cast<uint32_t>(out.axes.size());
            out.axes.push_back(a);
        }
        if (tint) {
            out.tints.push_back(tint[i]);
            raw.dark = raw.dark || tint[i][0] < 0 || tint[i][1] < 0 || tint[i][2] < 0;
        }
        ++n;
    }
    to.count = n - to.first;
    walk.particles = n;
    walk.moved_by_gpu += motion == 2 && to.count;
    if (to.count || !raw.kept) g_raw.push_back(raw);
    return true;
}

// The groups that a view shows, as the game's effect pass finds them.
uint32_t shown_groups(Addr manager, Addr view, Walk& walk) {
    Reader r;
    const Addr table = r.ptr(view, 0);
    if (!r.ok) {
        walk.failed += view != 0;
        return 0;
    }
    if (table != kMain + own_addresses().kViewTable) {                         // its mask can be elsewhere
        walk.odd_view = table;
        return 0;
    }
    const auto mask = r.get<uint64_t>(view, 0x168);
    const Addr lists = r.ptr(manager, 296), begin = r.ptr(lists - 24, 0), end = r.ptr(lists - 16, 0);
    if (!r.ok || end < begin) {
        ++walk.failed;
        return 0;
    }
    uint32_t shown = 0;
    for (uint32_t g = 0; g < kGroups && begin + 8 * g < end; ++g) {
        if (!(mask >> g & 1)) continue;
        Reader s;
        const Addr group = s.ptr(begin, 8 * g);
        const Addr scene = s.ok && group ? s.ptr(group, 8) : 0;
        if (s.ok && !scene) continue;                  // there is none
        const Addr views = s.ptr(group, 24), views_end = s.ptr(group, 32);
        const auto count = s.get<int32_t>(scene, 0);
        const Addr entries = s.ptr(scene, 112);
        for (uint32_t i = 0; s.ok && i < 64 && views + 4 * i < views_end; ++i) {
            const auto n = s.get<int32_t>(views, 4 * i);
            if (n < 0 || n >= count || s.ptr(entries, 48 * static_cast<uint64_t>(n)) != view) continue;
            shown |= 1u << g;
            break;
        }
        walk.failed += !s.ok;
    }
    return shown;
}

// One set and its emitters. next: the one after it, once that is known. False: this is none.
bool read_set(Addr set, own::Particles& out, Walk& walk, Addr& next) {
    Reader l;
    if (g_met.again(set) || !array_span(l, set, kSetBytes)) return false;
    const auto* s = reinterpret_cast<const uint8_t*>(set);
    next = value<Addr>(s, 464);
    if (!s[11] || !s[12] || value<int32_t>(s, 380) < 1) return true;
    if (!(value<uint32_t>(s, 72) & walk.views) || !(value<uint32_t>(s, 560) & kSceneStages)) {   // for others, or none of its emitters is in the scene
        ++walk.hidden_sets;
        return true;
    }
    ++walk.sets;
    const float size[3] = {value<float>(s, 320), value<float>(s, 324), value<float>(s, 328)};
    const auto number = value<uint32_t>(s, 48);
    own::ParticleSet& place = out.sets.emplace_back();
    for (int i = 0; i < 3; ++i)
        if (const float v = value<float>(s, 144 + 4 * i); std::abs(v) < 1e7f) place.place[i] = v;
    place.priority = s[16];
    // What the game has set for this frame. Only a few effects have it: the others' block says no, or there is none.
    walk.whole = 1;
    walk.fades_near = 0;
    if (const Addr owner = value<Addr>(s, 448)) {
        Reader o;
        const bool on = o.get<uint8_t>(owner, 445) == 1 && o.get<uint8_t>(owner, 432) != 0;
        const float whole = on ? o.get<float>(owner, 436) : 1, goes = on ? o.get<float>(owner, 440) : 0;
        if (o.ok && whole >= 0 && whole <= 1 && goes >= 0 && goes <= 1) {
            walk.whole = whole;
            walk.fades_near = goes;
        }
    }
    Reader m;                                  // the other sets do not need this one's list
    const auto read = [&](Addr e) {            // false: this list ends here
        if (walk.emitters >= kMaxEmitters || walk.particles >= kMaxParticles) {
            ++walk.dropped;
            return false;
        }
        if (g_met.again(e)) return m.ok = false;
        ++walk.emitters;
        const size_t axes = out.axes.size();
        if (read_emitter(e, set, number, size, out, walk)) return true;
        out.axes.resize(axes);
        ++walk.failed;
        return true;
    };
    // Emitters that an emitter's particles set free: up to 16 kinds, each with a list, drawn right before it or after it, also when it is
    // hidden itself. The game does not draw what these set free in their turn.
    const auto children = [&](Addr e, bool before) {
        const auto kinds = std::min(m.get<uint32_t>(m.ptr(e, 568), 136), 16u);
        for (uint32_t i = 0; i < kinds && m.ok; ++i) {
            Addr c = m.ptr(e, 1088 + 8 * i);
            if (!c || (m.get<uint8_t>(m.ptr(c, 160), 2017) != 0) != before) continue;
            for (; c && m.ok && read(c); c = m.ptr(c, 128)) ++walk.children;
        }
    };
    for (Addr e = value<Addr>(s, 336); e; e = m.ptr(e, 128)) {
        const bool parent = m.get<uint8_t>(e, 4) != 0;
        if (parent) children(e, true);
        if (!m.ok || !read(e)) break;
        if (parent) children(e, false);
    }
    if (!m.ok) ++walk.failed;
    return true;
}

void read_system(Addr argument, Addr settings, own::Particles& out, Walk& walk) {
    Reader r;
    const Addr manager = r.ptr(kMain + own_addresses().kManager, 0), system = r.ptr(manager, 96), view = r.ptr(argument, 128);
    if (r.get<Addr>(system, 0) != kMain + own_addresses().kSystemTable || !r.ok) {
        ++walk.failed;
        return;
    }
    // The colour that some effects take from the time of day, and how much the stars show.
    Reader s;
    const Addr p = s.ptr(settings, 264);
    const auto color = s.get<std::array<float, 4>>(p, s.get<uint8_t>(p, 208) ? 192 : 256);
    const float strength = s.get<float>(p, s.get<uint8_t>(p, 312) ? 308 : 344), stars = s.get<float>(p, s.get<uint8_t>(p, 96) ? 92 : 128);
    bool sane = s.ok && strength >= 0 && strength < 1e5f && stars >= 0 && stars <= 100;
    for (int i = 0; i < 3; ++i) sane = sane && color[i] >= 0 && color[i] < 1e5f;
    if (sane) {
        for (int i = 0; i < 3; ++i) walk.color[i] = color[i] * strength;
        walk.stars = stars;
    } else {
        ++walk.failed;
    }
    // The passes of the scene draw with the first of the system's views.
    const auto views = r.get<int32_t>(system, 8);
    walk.views = views > 0 ? r.get<uint32_t>(r.ptr(system, 16), 0) : 0;
    const bool off = r.get<uint8_t>(manager, 313) != 0;   // the game draws no effects now
    if (!r.ok) {
        ++walk.failed;
        return;
    }
    if (off) return;
    // In battles from above and with the sense in dungeons people are seen through walls, and a few effects with them.
    Reader w;
    const Addr outlines = w.ptr(settings, 232);
    const float walls = w.get<float>(outlines, w.get<uint8_t>(outlines, 2184) ? 2180 : 2216);
    const auto mode = w.get<uint32_t>(outlines, w.get<uint8_t>(outlines, 2344) ? 2340 : 2376);
    if (w.ok && walls > 0 && walls <= 100) {
        walk.walls = walls;
        walk.flat = mode < 2 ? mode + 1 : 0;
    }
    // Light in the lens: how much of the picture is looked at for what hides it (in pixels of one 1600 wide), and whether this place has a sun.
    Reader f;
    const auto at = [&](Addr of, uint32_t own_value) { return f.get<uint8_t>(of, own_value - 32) ? own_value - 36 : own_value; };   // or another that is set over it
    const Addr lens = f.ptr(settings, 272), place = f.ptr(settings, 0);
    const int32_t wide[2] = {f.get<int32_t>(lens, at(lens, 360)), f.get<int32_t>(lens, at(lens, 440))};
    const float sun = f.get<float>(place, at(place, 128));
    const bool known = f.ok && wide[0] > 0 && wide[0] <= 200 && wide[1] > 0 && wide[1] <= 200 && sun >= 0 && sun <= 100;
    out.flare_wide[0] = static_cast<float>(known ? wide[0] : 24) / 1600;
    out.flare_wide[1] = static_cast<float>(known ? wide[1] : 84) / 1600;
    out.flare = known ? sun : 1;
    const uint32_t groups = shown_groups(manager, view, walk);
    uint32_t seen = 0;
    for (uint32_t g = 0; g < kGroups; ++g) {
        if (!(groups >> g & 1)) continue;
        Reader l;
        Addr next = 0;
        for (Addr set = l.ptr(system, 176 + 8 * g); l.ok && set && seen < kMaxSets; set = next, ++seen) {
            next = 0;
            const Walk before = walk;
            const size_t raws = g_raw.size(), sets = out.sets.size(), axes = out.axes.size(), tints = out.tints.size(), bands = out.bands.size(), points = out.band_points.size();
            bool is_one = false;
            if (guarded([&] { is_one = read_set(set, out, walk, next); })) {
                l.ok = is_one;
                continue;
            }
            // The game gave some of its memory back meanwhile. The other sets do not go with it.
            walk = before;
            ++walk.failed;
            g_raw.resize(raws);
            out.sets.resize(sets);
            out.axes.resize(axes);
            out.tints.resize(tints);
            out.bands.resize(bands);
            out.band_points.resize(points);
        }
        if (!l.ok) ++walk.failed;
    }
    if (seen >= kMaxSets) ++walk.dropped;
}

// ---- What a new kind needs besides its block ----
struct Found {
    Block block;
    char set[64];
    int32_t band_said;                                 // as the resource says it
    int32_t band_kind;                                 // 0: it has no bands. -1: not as we know them
    bool walls;                                        // it is seen through them
    own::BandLook band;
    std::shared_ptr<const own::ParticleForces> forces;
    std::array<uint64_t, 3> ids;
    Addr objects[3];
    uint64_t maps[3];
    Numbers material;
    bool asks_for_shape;
    Addr mesh;                                         // the game's structure for it, 0: a square, for good or as long as its mesh is not there
    float cut[4];                                      // ParticleLook::cut
};
// The texture object with an id, in one of a system's resources.
Addr find_texture(Addr resource, uint64_t id) {
    Reader r;
    const auto count = r.get<uint32_t>(resource, 160);
    const Addr pictures = r.ptr(resource, 168);
    if (!r.ok || !pictures || count > 4096) return 0;
    const Addr list = r.ptr(pictures, 40);
    for (uint32_t i = 0; r.ok && i < count; ++i) {
        const Addr header = r.ptr(list, 8 * i);
        if (r.get<uint64_t>(header, kTextureId) == id && r.ok) return header + kTextureHeader;
    }
    return 0;
}
// What a square is cut to: a rectangle of four corners. All of it where there is none, or nothing that we know.
void read_cut(Addr shape, float (&cut)[4]) {
    const own::ParticleLook whole;
    std::copy_n(whole.cut, 4, cut);
    if (!shape) return;
    Reader r;
    constexpr uint32_t kCorners = 4, kCorner = 64;     // its place comes first, then a normal, a colour and where its textures lie, which its place says too
    const Addr corners = r.ptr(shape, 56);
    if (r.get<uint32_t>(shape, 16) != kCorners || r.get<uint64_t>(shape, 32) != kCorner || !array_span(r, corners, kCorners * kCorner)) return;
    float low[2] = {1, 1}, high[2] = {-1, -1};
    for (uint32_t i = 0; i < kCorners; ++i)
        for (uint32_t j = 0; j < 2; ++j) {
            const float at = r.get<float>(corners, i * kCorner + 4 * j);
            if (!r.ok || !(std::abs(at) <= 1)) return;
            low[j] = std::min(low[j], at);
            high[j] = std::max(high[j], at);
        }
    if (!(low[0] < high[0] && low[1] < high[1])) return;
    for (uint32_t j = 0; j < 2; ++j) cut[j] = low[j], cut[2 + j] = high[j];
}
bool find(const Raw& raw, Found& f) {
    Reader r;
    if (!r.span(raw.block, kBlockBytes)) return false;
    std::memcpy(f.block.bytes.data(), reinterpret_cast<const void*>(raw.block), kBlockBytes);
    const Addr name = r.ptr(r.ptr(raw.set, 568), 16);
    for (uint32_t i = 0; i + 1 < sizeof f.set && r.ok; ++i)
        if (!(f.set[i] = r.get<char>(name, 16 + i))) break;
    r = {};                                            // a name is not needed
    Reader w;
    f.walls = (w.get<uint8_t>(w.ptr(raw.resource, 792), 0) & 2) && w.ok;
    f.band_said = f.band_kind = r.get<int32_t>(raw.resource, kBandKind);
    if (f.band_kind >= kJoined && f.band_kind <= kDrifting) {
        Reader s;
        const Addr settings = s.ptr(raw.resource, kBandSettings);
        const bool there = settings >= 32 && s.get<std::array<char, 4>>(settings - 32, 0) == std::array<char, 4>{'E', 'P', '0', static_cast<char>('0' + f.band_kind)};
        // Where the alpha at its newest end is. The oldest's follows it. Only one kind has another width at each end.
        const uint32_t alpha = f.band_kind == kJoined ? 24 : f.band_kind == kSmooth ? 28 : 32;
        const auto facing = s.get<uint32_t>(settings, 0);
        using F = own::BandFacing;
        f.band = {facing == 0 ? f.band_kind == kDrifting ? F::Eye : F::Picture : facing == 1 ? F::Axis : facing == 2 ? F::AxisAcross : F::Flat, s.get<int32_t>(settings, 8) != 0,
                  {s.get<float>(settings, alpha), s.get<float>(settings, alpha + 4)}, {1, 1}};
        if (f.band_kind == kDrifting)
            for (uint32_t i = 0; i < 2; ++i) f.band.width[i] = s.get<float>(settings, 92 + 4 * i);
        bool good = there && s.ok && facing <= (f.band_kind == kDrifting ? 3u : 2u);
        for (uint32_t i = 0; i < 2; ++i) good = good && std::abs(f.band.alpha[i]) < 1e3f && std::abs(f.band.width[i]) < 1e3f;
        if (!good) f.band_kind = -1;
    }
    const Addr system = r.ptr(r.ptr(kMain + own_addresses().kManager, 0), 96), resources = r.ptr(system, 152);
    const auto count = r.get<uint32_t>(system, 100);
    if (!r.ok || raw.resource_number >= count) return false;
    f.ids = r.get<std::array<uint64_t, 3>>(raw.resource, kPictureIds);
    for (uint32_t k = 0; k < 3; ++k) {
        if (f.ids[k] == kNone) continue;
        const Addr sampler = r.ptr(raw.resource, 96 + 8 * k);
        for (const uint32_t n : {raw.resource_number, 0u})
            if (!f.objects[k]) f.objects[k] = find_texture(r.ptr(resources, 8 * n), f.ids[k]);
        Reader t;
        if (f.objects[k]) f.maps[k] = texture_handle(t, f.objects[k], f.ids[k], sampler);
    }
    if (!read_material(r, f.block, raw.resource, f.material)) return false;
    if (f.block.at(kMotion) == 2) {
        Reader m;
        f.forces = own_forces(m, raw.resource, f.block.at(kFollow), f.block.at(kWorldPull));
    }
    const bool bands = f.band_kind >= kJoined && f.band_kind <= kDrifting;
    const bool mesh = f.block.at<uint64_t>(kMeshId) != kNone;
    f.asks_for_shape = !bands && (mesh || f.block.at<uint64_t>(kCutId) != kNone);
    if (f.asks_for_shape) f.mesh = r.ptr(raw.resource, 120);
    read_cut(mesh ? 0 : f.mesh, f.cut);                // whose mesh is not there yet is all of a square until then
    return r.ok;
}

float half(uint16_t h) {
    const int e = h >> 10 & 31, m = h & 1023;
    const float v = e == 31 ? 0.0f : e ? std::ldexp(static_cast<float>(m + 1024), e - 25) : std::ldexp(static_cast<float>(m), -24);
    return h >> 15 ? -v : v;
}
// One vertex value. False: a format we do not know.
uint32_t format_bytes(uint32_t f) {
    switch (f) {
    case 0x1805: return 12;
    case 0x1505: case 0x1705: return 8;
    case 0x1905: return 16;
    case 0xe02: case 0xb02: case 0xb01: case 0x1201: case 0x1202: case 0x1205: return 4;
    case 0x901: case 0x902: return 2;
    default: return 0;
    }
}
void decode(uint32_t f, const uint8_t* p, float (&o)[4]) {
    const auto u16 = [&](int i) { return value<uint16_t>(p, 2 * i); };
    const auto signed_unit = [](int v, float top) { return std::max(static_cast<float>(v) / top, -1.0f); };
    switch (f) {
    case 0x1705: case 0x1805: case 0x1905: for (int i = 0; i < static_cast<int>(f >> 8) - 0x15; ++i) o[i] = value<float>(p, 4 * i); break;
    case 0x1505: for (int i = 0; i < 4; ++i) o[i] = half(u16(i)); break;
    case 0x1205: for (int i = 0; i < 2; ++i) o[i] = half(u16(i)); break;
    case 0xe02:
        for (int i = 0; i < 3; ++i) o[i] = signed_unit(static_cast<int32_t>(value<uint32_t>(p, 0) << (22 - 10 * i)) >> 22, 511);
        o[3] = signed_unit(static_cast<int32_t>(value<uint32_t>(p, 0)) >> 30, 1);   // a tangent's side
        break;
    case 0xb02: for (int i = 0; i < 4; ++i) o[i] = signed_unit(static_cast<int8_t>(p[i]), 127); break;
    case 0xb01: for (int i = 0; i < 4; ++i) o[i] = p[i] / 255.0f; break;
    case 0x901: for (int i = 0; i < 2; ++i) o[i] = p[i] / 255.0f; break;
    case 0x902: for (int i = 0; i < 2; ++i) o[i] = signed_unit(static_cast<int8_t>(p[i]), 127); break;
    case 0x1201: for (int i = 0; i < 2; ++i) o[i] = u16(i) / 65535.0f; break;
    case 0x1202: for (int i = 0; i < 2; ++i) o[i] = signed_unit(static_cast<int16_t>(u16(i)), 32767); break;
    default: break;
    }
}
// A mesh becomes plain triangles. why: the number that says what is wrong with it.
bool read_mesh(Addr mesh, own::ParticleMesh& out, uint64_t& why) {
    Reader r;
    enum { kPlace, kNormalOf, kTangentOf, kColorOf, kUvOf, kValues };
    const Addr vertices = r.ptr(mesh, 24), shape = r.ptr(mesh, 40), indices = r.ptr(mesh, 48);
    why = r.get<uint32_t>(vertices, 0);
    if (!r.ok || why != 0x58545646) return false;      // "FVTX". The other sort of mesh has plain arrays there
    const auto formats = r.get<std::array<uint32_t, kValues>>(mesh, 64), buffers = r.get<std::array<uint32_t, kValues>>(mesh, 84);
    const auto offsets = r.get<std::array<uint64_t, kValues>>(mesh, 104);
    const auto kind = r.get<uint32_t>(shape, 36), index_format = r.get<uint32_t>(shape, 40), index_count = r.get<uint32_t>(shape, 44);
    const auto count = r.get<uint32_t>(vertices, 80);
    const auto buffer_count = r.get<uint8_t>(vertices, 77);
    why = uint64_t{kind} << 8 | index_format;
    if (!r.ok || kind != 3 || index_format > 2 || !index_count || index_count % 3 || index_count > 3 * kMaxTriangles || !count || count > 1u << 20 || !buffer_count || buffer_count > 8) return false;
    const uint32_t index_bytes = 1u << index_format;
    if (!array_span(r, indices, uint64_t{index_count} * index_bytes)) return false;
    Addr at[8] = {};
    uint32_t stride[8] = {}, bytes[8] = {};
    Addr next = indices - r.get<uint32_t>(shape, 32) + r.get<uint32_t>(vertices, 72);
    const Addr sizes = r.ptr(vertices, 48), strides = r.ptr(vertices, 56);
    const auto asked = r.get<uint16_t>(vertices, 86);
    const Addr step = asked ? asked : 8;               // each buffer's size is rounded up to it, and the next one follows. Most meshes with two ask for 256
    for (uint32_t i = 0; i < buffer_count; ++i) {
        const auto size = r.get<uint32_t>(sizes, 16 * i);
        stride[i] = r.get<uint32_t>(strides, 16 * i);
        at[i] = next;
        if (!r.ok || stride[i] > 256 || !array_span(r, at[i], size)) return false;
        bytes[i] = size;
        next += (size + step - 1) & (0 - step);
    }
    const uint8_t* from[kValues] = {};
    for (uint32_t v = 0; v < kValues; ++v) {
        // A value that the mesh does not have repeats the place's description.
        if (v && formats[v] == formats[0] && offsets[v] == offsets[0] && buffers[v] == buffers[0]) continue;
        const uint32_t size = format_bytes(formats[v]), b = buffers[v];
        why = formats[v];
        // Its bytes lie within a vertex, and those of the last vertex within the buffer.
        if (!size || b >= buffer_count || size > stride[b] || offsets[v] > stride[b] - size || bytes[b] < size + offsets[v] || (count - 1ull) * stride[b] > bytes[b] - size - offsets[v]) {
            if (v == kTangentOf) continue;             // as if it had none
            return false;
        }
        from[v] = reinterpret_cast<const uint8_t*>(at[buffers[v]] + offsets[v]);
    }
    out.triangles.resize(index_count);
    for (uint32_t i = 0; i < index_count; ++i) {
        const auto* p = reinterpret_cast<const uint8_t*>(indices) + size_t{i} * index_bytes;
        const uint32_t n = index_bytes == 1 ? *p : index_bytes == 2 ? value<uint16_t>(p, 0) : value<uint32_t>(p, 0);
        why = n;
        if (n >= count) return false;
        float v[kValues][4] = {{}, {0, 0, 1, 0}, {}, {1, 1, 1, 1}, {}};
        for (uint32_t k = 0; k < kValues; ++k)
            if (from[k]) decode(formats[k], from[k] + size_t{n} * stride[buffers[k]], v[k]);
        for (uint32_t k = 0; k < kValues; ++k)
            for (const float x : v[k])
                if (!(std::abs(x) < 1e6f)) {
                    why = formats[k];
                    return false;
                }
        auto& to = out.triangles[i];
        std::copy_n(v[kPlace], 3, to.place);
        std::copy_n(v[kNormalOf], 3, to.normal);
        std::copy_n(v[kUvOf], 2, to.uv);
        for (int k = 0; k < 4; ++k) to.tangent[k] = static_cast<int8_t>(std::lround(std::clamp(v[kTangentOf][k], -1.0f, 1.0f) * 127));
        for (int k = 0; k < 4; ++k) to.color[k] = static_cast<uint8_t>(std::clamp(v[kColorOf][k], 0.0f, 1.0f) * 255 + 0.5f);
        const float far = std::sqrt(to.place[0] * to.place[0] + to.place[1] * to.place[1] + to.place[2] * to.place[2]);
        if (!(far < 1e6f)) return false;
        out.radius = std::max(out.radius, far);
    }
    return true;
}

// Null: it could not be read.
std::shared_ptr<const own::ParticleMesh> mesh_of(Addr mesh, MeshSource& source, uint64_t& why) {
    bool ok = false;
    if (!guarded([&] {
            Reader r;
            ok = mesh_source(r, mesh, source);
        }) || !ok) return nullptr;
    const auto it = g_meshes.find(mesh);
    if (it != g_meshes.end() && it->second.source == source) {
        it->second.used = g_time;
        return it->second.mesh;
    }
    auto made = std::make_shared<own::ParticleMesh>();
    ok = false;
    if (!guarded([&] { ok = read_mesh(mesh, *made, why); }) || !ok) return nullptr;
    KeptMesh k = {source, made, g_time};
    const size_t before = it != g_meshes.end() ? it->second.bytes() : 0;
    if (g_mesh_bytes - before + k.bytes() > kMostMeshBytes) {   // until others are forgotten
        why = kMostMeshBytes;
        return nullptr;
    }
    const size_t bytes = k.bytes();
    g_meshes[mesh] = std::move(k);                         // first: there may be no memory for it
    g_mesh_bytes += bytes - before;
    return made;
}

void forget_first_kind() {
    g_kinds.erase(g_order.front());
    g_order.pop_front();
}

// Null: this frame it could not be read, or this frame alone has too many, and it is tried again.
Kept* keep(const Raw& raw) {
    const auto old = g_kinds.find(raw.block);
    // Another emitter of this kind was here before in this read.
    if (old != g_kinds.end() && old->second.looked == g_time && old->second.holds && old->second.resource == raw.resource) return &old->second;
    // Those that this read needs stay: its emitters point to them.
    const bool full = old == g_kinds.end() && g_kinds.size() >= kMostKinds;
    if (full && g_kinds.find(g_order.front())->second.used == g_time) return nullptr;
    const uint32_t faults_before = faults();
    auto f = std::make_unique<Found>();
    bool ok = false;
    if (!guarded([&] { ok = find(raw, *f); }) || !ok) {
        if (old != g_kinds.end()) old->second.resource = 0;   // what was kept is not what the game has now
        return nullptr;
    }
    Kept k;
    k.block = std::make_unique<Block>(f->block);
    k.resource = raw.resource;
    k.band_kind = f->band_said;
    k.ids = f->ids;
    k.used = k.looked = g_time;
    k.holds = true;
    k.set.assign(f->set, strnlen(f->set, sizeof f->set));
    std::erase_if(k.set, [](char c) { return c < 32 || c > 126; });
    k.emitter = k.block->name();
    if (k.set.empty() && k.block->at<uint32_t>(kCustom) == kFlare) return nullptr;   // only its name says which light it is of
    k.stars = k.block->at<uint32_t>(kSwitches) & kStars;   // by day their effect goes on, but its shaders are given how much they show
    k.mark = k.block->at<uint32_t>(kCustom) == kMark;
    k.material = f->material;
    k.walls = f->walls;
    k.flat = k.block->at<uint32_t>(kCustom) == 1 && k.block->at<uint32_t>(kMaterialBits) & kFlatBehind;
    k.motion = k.block->at(kMotion);
    k.follow = k.block->at(kFollow);
    auto kind = std::make_shared<own::ParticleKind>();
    Maker maker{*k.block, k.set, k.emitter, *kind};
    bool loaded = true;                                // loaded: all of it that can be drawn is there
    if (f->band_kind < 0) {
        maker.leave(Odd::Trail, 0);
        loaded = false;                                // its settings can come later too
    }
    if (f->band_kind > kDrifting) odd(Odd::Section, static_cast<uint64_t>(f->band_kind), k.set, k.emitter);
    kind->band = f->band;
    k.asks_for_shape = f->asks_for_shape;
    k.mesh_at = f->mesh;
    std::copy_n(f->cut, 4, kind->look.cut);
    if (maker.drawn && f->mesh && k.block->at<uint64_t>(kMeshId) != kNone) {
        uint64_t why = 0;
        k.mesh = mesh_of(f->mesh, k.mesh_source = {f->block.at<uint64_t>(kMeshId)}, why);
        if (!k.mesh) {
            maker.leave(Odd::Mesh, why);
            loaded = false;
        }
    }
    if (k.motion == 2 && !(kind->forces = own_forces_with_table(std::move(f->forces)))) odd(Odd::Forces, k.follow, k.set, k.emitter);
    if (maker.drawn) maker.make(f->material, (f->ids[0] != kNone ? 1u : 0u) | (f->ids[1] != kNone ? 2u : 0u) | (f->ids[2] != kNone ? 4u : 0u),
                                 f->band_kind >= kJoined && f->band_kind <= kDrifting);
    for (uint32_t i = 0; i < 3 && maker.drawn; ++i) {
        if (f->ids[i] == kNone) continue;
        if (!f->maps[i]) {
            maker.leave(Odd::Texture, f->ids[i]);
            loaded = false;
            break;
        }
        k.textures[i] = f->objects[i];
        k.maps[i] = kind->map[i] = f->maps[i];
        kind->look.pictures |= 1u << i;
    }
    if (maker.drawn) {
        k.kind = std::move(kind);
    } else {
        k.mesh = nullptr;
        if (!loaded && faults() != faults_before) {    // a read that was cut short says nothing about the effect: the next one looks anew
            if (old != g_kinds.end()) old->second.resource = 0;
            return nullptr;
        }
        if (!loaded) {                                 // an effect can start before all of it is there. Soon again, and then less and less often
            const Kept* before = old != g_kinds.end() ? &old->second : nullptr;
            const bool same = before && before->again && before->resource == raw.resource && before->used + 1 >= g_time && before->ids == k.ids && before->block->bytes == k.block->bytes;
            k.tries = same ? std::min(before->tries + 1, 6u) : 0;
            k.again = g_time + (15ull << k.tries);
        }
    }
    if (old != g_kinds.end()) {
        k.place = old->second.place;
        g_order.splice(g_order.end(), g_order, k.place);
        return &(old->second = std::move(k));
    }
    if (full) forget_first_kind();
    std::list<Addr> next(1, raw.block);                // there may be no memory for it in the map: then the order must not have it either
    k.place = next.begin();
    Kept& to = g_kinds.try_emplace(raw.block, std::move(k)).first->second;
    g_order.splice(g_order.end(), next);
    return &to;
}

// Lists to fill. Their memory is large: to get it new for each frame would take longer than the reading.
std::shared_ptr<own::Particles> empty_lists() {
    const auto clear = [](own::Particles& p) {
        p.kinds.clear();
        p.sets.clear();
        p.meshes.clear();
        p.emitters.clear();
        p.marks.clear();
        p.axes.clear();
        p.tints.clear();
        p.moves.clear();
        p.births.clear();
        p.bands.clear();
        p.band_points.clear();
    };
    std::shared_ptr<own::Particles> to;
    for (const auto& p : g_lists) {
        if (p.use_count() != 1) continue;
        std::atomic_thread_fence(std::memory_order_acquire);   // the renderer's thread was the last to look at it
        clear(*p);                                     // so that those that rest hold no meshes
        if (!to) to = p;
    }
    if (to) return to;
    to = std::make_shared<own::Particles>();
    if (g_lists.size() < kMostLists) g_lists.push_back(to);
    return to;
}

// Forgets what was not used for long, at most one of each in a read: a large mesh takes a while to give back.
void forget() {
    const bool crowded = g_mesh_bytes > kMostMeshBytes / 2;
    const uint64_t reads = crowded ? kForgetFull : kForget;
    if (!g_order.empty() && g_time - g_kinds.find(g_order.front())->second.used > reads) forget_first_kind();
    if (g_time % 8) return;
    auto found = g_meshes.end();
    for (auto it = g_meshes.begin(); it != g_meshes.end(); ++it)
        if (g_time - it->second.used > reads && it->second.mesh.use_count() == 1 && (found == g_meshes.end() || it->second.used < found->second.used)) found = it;
    if (found == g_meshes.end()) return;
    g_mesh_bytes -= found->second.bytes();
    g_meshes.erase(found);
}

// How long the reads take.
struct Spent {
    uint64_t sum = 0, most = 0;
    uint32_t reads = 0;
    void add(uint64_t ns) {
        sum += ns;
        most = std::max(most, ns);
        ++reads;
    }
} g_spent;
uint64_t now_ns() { return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); }

// ---- [gfx] own_effects_trace ----
// One particle of each emitter is followed from read to read. It keeps its random numbers for as long as it lives.
struct Followed { std::array<float, 4> random; uint64_t read; };
std::unordered_map<Addr, Followed> g_followed;         // under g_mutex

void trace_emitter(uint64_t read, uint64_t at_ns, const Raw& raw, const Kept& k, const own::Particles& out) {
    const own::ParticleEmitter& to = raw.e;
    const auto* e = reinterpret_cast<const uint8_t*>(raw.at);
    const own::Particle* p = nullptr;
    uint32_t place = 0;
    if (to.count) {
        const own::Particle* const all = out.particles.data() + to.first;
        const auto same = [&](const std::array<float, 4>& r) {
            for (uint32_t i = 0; i < to.count; ++i)
                if (!std::memcmp(all[i].random, r.data(), sizeof r)) return i;
            return to.count;
        };
        const auto it = g_followed.find(raw.at);
        place = it != g_followed.end() && it->second.read + 2 > read ? same(it->second.random) : to.count;
        if (place == to.count) {                       // the one that has the longest to live
            place = 0;
            for (uint32_t i = 1; i < to.count; ++i)
                if (all[i].born + all[i].life > all[place].born + all[place].life) place = i;
        }
        p = all + place;
        Followed& f = g_followed[raw.at];
        std::memcpy(f.random.data(), p->random, sizeof f.random);
        f.read = read;
    }
    char head[1024];
    std::snprintf(head, sizeof head, "E,%llu,%llu,%p,%llx,%s,%s,%u,%u,%u,%u,%u,%.6f,%.6f,%.6f,%.6f,%u,%.6f,%.6f,%u,%llx,%u", static_cast<unsigned long long>(read), static_cast<unsigned long long>(at_ns),
                  static_cast<const void*>(&out), static_cast<unsigned long long>(raw.at), k.set.c_str(), k.emitter.c_str(), static_cast<uint32_t>(to.pass), k.motion, k.follow, k.kind->look.flags, static_cast<uint32_t>(k.kind->look.facing),
                  value<float>(e, 68), value<float>(e, 72), value<float>(e, 76), value<float>(e, 80), value<uint32_t>(e, 48), to.time, to.step, to.count,
                  static_cast<unsigned long long>(value<Addr>(e, kListsNow) - raw.at), place);
    std::string row = head;
    const auto add = [&](const float* v, int n) {
        for (int i = 0; i < n; ++i) {
            std::snprintf(head, sizeof head, ",%.6g", v[i]);
            row += head;
        }
    };
    static const own::Particle kNone = {};
    if (!p) p = &kNone;
    add(p->place, 3);
    add(&p->life, 1);
    add(p->velocity, 3);
    add(&p->born, 1);
    add(p->size, 3);
    add(p->random, 1);
    add(p->turn, 3);
    add(to.axes.data(), 12);
    float theirs[12];                                  // the matrix that the game's own numbers for the GPU are made of
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 4; ++c) theirs[4 * r + c] = value<float>(e, 896 + 16 * c + 4 * r);
    add(theirs, 12);
    add(to.color[0], 4);
    add(&to.fade, 1);
    add(to.size, 3);
    // How large its swing makes it, wide and high. The shader works that out for itself (particle_life.glsl), so no other number here shows it.
    const own::ParticleLook& l = k.kind->look;
    const auto swing = [&](float amount, float period, float phase, float by_random) {
        if (!(l.flags & own::ParticleLook::kWaveSize)) return 1.0f;
        const float x = p->random[0] * by_random + (to.time - p->born + phase) / std::max(period, 1e-3f), part = x - std::floor(x);
        const float share = l.wave == own::ParticleWave::Sine ? std::cos(6.2831853f * x) * 0.5f + 0.5f : l.wave == own::ParticleWave::Saw ? part : l.wave == own::ParticleWave::Square && part < 0.5f ? 1.0f : 0.0f;
        return std::abs(1 - share * amount);
    };
    const float swings[2] = {swing(l.wave_amount, l.wave_period, l.wave_phase, l.wave_random), swing(l.wave_high[0], l.wave_high[1], l.wave_high[2], l.wave_high[3])};
    add(swings, 2);
    if (p->axes != own::kNoAxes && p->axes < out.axes.size()) add(out.axes[p->axes].data(), 12);
    own::trace_row(row);
}
}  // namespace

bool own_by_way(const uint8_t* block) { return block[kStretch] || along_way(block); }
bool own_tinted(const uint8_t* emitter, const uint8_t* block) { return emitter[0] && (block[kBirthColor] || block[kBirthAlpha]); }
size_t own_particle_kinds_kept() {
    std::lock_guard<std::mutex> lk(g_mutex);
    return g_kinds.size() == g_order.size() ? g_kinds.size() : ~size_t{0};
}

std::shared_ptr<const own::Particles> own_read_particles(Addr argument, Addr settings) {
    static std::atomic<uint32_t> reads{0}, failed{0}, dropped{0}, no_number{0};
    const uint64_t start = now_ns();
    Walk walk;
    std::lock_guard<std::mutex> lk(g_mutex);
    ++g_time;
    g_met.start();
    g_asked.start();
    g_raw.clear();
    const uint64_t traced = own::trace_read(), traced_at = traced ? own::trace_now() : 0;
    walk.ours = own_moves_begin();
    const std::shared_ptr<own::Particles> out = empty_lists();
    if (!guarded([&] { read_system(argument, settings, *out, walk); })) {
        ++failed;
        return nullptr;
    }
    std::copy_n(walk.color, 3, out->effect_color);
    out->left_out = 0;
    uint32_t particles = 0;
    for (Raw& raw : g_raw) {
        Kept* k = raw.kept ? raw.kept : keep(raw);
        if (!k || !k->kind) {
            walk.left += raw.e.count || raw.e.bands || raw.moves;
            continue;
        }
        if (!std::equal(k->maps, k->maps + 3, k->kind->map)) {   // its textures were loaded again
            auto kind = std::make_shared<own::ParticleKind>(*k->kind);
            std::copy_n(k->maps, 3, kind->map);
            k->kind = std::move(kind);
        }
        if (own_texture_seen)
            for (int i = 0; i < 3; ++i)
                if (k->textures[i]) own_texture_seen(k->kind->map[i], k->textures[i]);
        if (own_wrap_seen)
            for (int i = 0; i < 3; ++i)
                if (k->textures[i]) own_wrap_seen(k->kind->map[i], k->block->bytes[kWrap + 32 * i], k->block->bytes[kWrap + 1 + 32 * i]);
        if (raw.moves && !k->ours()) {                 // a new kind that ours cannot move. The next read takes it as the game has it
            ++out->left_out;
            continue;
        }
        if (!raw.e.count && !raw.e.bands && !raw.moves) continue;
        if (k->stars && walk.stars != 1) {
            raw.e.color[0][3] *= walk.stars;
            if (!(raw.e.color[0][3] > 0)) continue;
        }
        if (k->listed != g_time) {
            k->listed = g_time;
            k->kind_number = static_cast<uint32_t>(out->kinds.size());
            out->kinds.push_back(k->kind);
            k->mesh_number = k->mesh ? static_cast<uint32_t>(out->meshes.size()) : own::kSquareParticle;
            if (k->mesh) out->meshes.push_back(k->mesh);
        }
        raw.e.kind = k->kind_number;
        raw.e.mesh = k->mesh_number;
        if (raw.moves) {
            if (!own_move(raw.moves, raw.capacity, raw.e.kind, raw.e.axes, *out, raw.e.move, &raw.dark)) ++walk.failed;
            if (raw.e.move == own::kNoMove) continue;
        }
        particles += raw.e.count;
        const uint32_t flat = k->flat ? walk.flat : 0;
        const auto another = [&](uint32_t more, bool hidden) {   // rare
            auto kind = std::make_shared<own::ParticleKind>(*k->kind);
            kind->copy_of = k->kind;
            kind->look.more |= more;
            if (more & own::ParticleLook::kSecondColor && below_nothing(kind->look, 1)) kind->look.more |= own::ParticleLook::kTakesLight;
            if (hidden) {
                kind->look.test = own::ParticleTest::FartherOrSame;
                kind->writes_depth = false;
            }
            out->kinds.push_back(std::move(kind));
            return static_cast<uint32_t>(out->kinds.size() - 1);
        };
        using L = own::ParticleLook;
        if (walk.walls > 0 && k->walls && !k->mark && !raw.e.on_screen && (raw.e.pass == own::ParticlePass::Normal || raw.e.pass == own::ParticlePass::Cursor)) {
            own::ParticleEmitter& hidden = out->emitters.emplace_back(raw.e);
            hidden.kind = another(L::kThroughWalls | (raw.dark ? L::kTakesLight : 0) | (flat ? L::kSecondColor : 0) | (flat == 1 ? L::kNotPeople : 0), true);
            if (flat) hidden.fade *= walk.walls;
        }
        const uint32_t more = (flat == 2 ? L::kSecondColor : 0) | (raw.dark ? L::kTakesLight & ~k->kind->look.more : 0);
        if (more) raw.e.kind = another(more, false);
        (k->mark ? out->marks : out->emitters).push_back(raw.e);
        if (traced && own::trace_open()) guarded([&] { trace_emitter(traced, traced_at, raw, *k, *out); });
    }
    forget();
    const size_t moved = own_moves_end();
    if (walk.odd_view) odd(Odd::View, walk.odd_view > kMain ? walk.odd_view - kMain : walk.odd_view, "-", "-");
    if (walk.dropped) odd(Odd::Limit, kMaxParticles, "-", "-");
    failed += walk.failed;
    dropped += walk.dropped;
    out->left_out += walk.failed + walk.dropped + walk.left + (walk.odd_view != 0);
    no_number += walk.no_number;
    g_spent.add(now_ns() - start);
    if (const uint32_t n = ++reads; n == 1 || n % 300 == 0) {
        uint32_t rough = 0;
        for (const auto& o : g_odd) rough += o.load();
        NXLOG_I(kTag,
                "particles: read %u times in %.3f ms on average, %.3f at most; now %u sets, %u emitters (%u belong to others' particles) with room for %u, %zu drawn with %u particles and %zu bands of %zu kinds (%u emitters moved by "
                "the game's GPU work, %zu by ours with %zu births in the last frame and %llu steps of the game left out), %u left out, %u and %u whole sets hidden by the game; %zu kinds, %zu meshes with %.1f MB kept; effect colour %.2f %.2f %.2f, stars %.2f; failed reads %u, over a limit %u, without a "
                "number %u, kinds with something not or roughly done %u, kinds made anew since the last such line because their numbers changed %u",
                n, static_cast<double>(g_spent.sum) * 1e-6 / g_spent.reads, static_cast<double>(g_spent.most) * 1e-6, walk.sets, walk.emitters, walk.children, walk.slots, out->emitters.size(), particles, out->bands.size(),
                out->kinds.size(), walk.moved_by_gpu, moved, out->births.size(), static_cast<unsigned long long>(own_moves_left_out()), walk.left, walk.hidden, walk.hidden_sets, g_kinds.size(), g_meshes.size(), static_cast<double>(g_mesh_bytes) / (1 << 20), walk.color[0], walk.color[1], walk.color[2],
                walk.stars, failed.load(), dropped.load(), no_number.load(), rough, g_new_numbers);
        for (Numberless& o : g_numberless) {
            if (o.of.empty()) o.of = name_of(o.block);
            NXLOG_I(kTag, "particles: %u without a number since the last such line: %s, number %u, first 0x%08x, of %s", o.count, o.value, o.part, o.bits, o.of.empty() ? "one not kept" : o.of.c_str());
        }
        if (g_more_numberless) NXLOG_I(kTag, "particles: %u more without a number, of others than these", g_more_numberless);
        g_numberless.clear();
        g_more_numberless = 0;
        g_spent = {};
        g_new_numbers = 0;
    }
    return out;
}

}  // namespace nxrt::games::ObeliskChamber::own_read
