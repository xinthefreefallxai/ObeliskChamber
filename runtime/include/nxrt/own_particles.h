// SPDX-License-Identifier: GPL-3.0-or-later
// Our own renderer's particles (fire, smoke, water, magic, weather, stars) as plain data (own_effects.h). An emitter throws out particles of
// one kind; what a kind looks like never changes, so readers keep and share it. Where a particle is and how it looks follows from its age: the
// renderer works that out (own_particles.cpp, shaders/particle_life.glsl).
#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

namespace nxrt::own {

// Values over a particle's life: xyz, and at w the time they are for, 0 to 1. The first `keys` count.
using ParticleCurve = std::array<std::array<float, 4>, 8>;

// How the finished particle meets what is behind it.
// Screen: adds less the brighter the picture is there. Whole: over, with a colour that is multiplied by the alpha already.
enum class ParticleBlend : uint32_t { Over, Add, Subtract, Screen, Multiply, Whole };
// Which way it faces. The Velocity kinds have their y axis along the way they move.
enum class ParticleFacing : uint32_t {
    Screen,            // the picture's plane
    Camera,            // the camera's place. On the picture: 100 before its middle
    UprightCamera,     // y stays up
    PlaneXY, PlaneXZ,  // of the emitter's own axes
    Velocity,          // and turned to where the camera looks from
    VelocityPlane,     // and lying flat, its face to the emitter's y
    Upright,           // y stays up, x is the picture's
};
enum class ParticleTurn : uint32_t { None, X, Y, Z, Yzx, Xyz, Zxy };   // the axes it turns about, and in which order
enum class ParticleWave : uint32_t { None, Sine, Saw, Square };
enum class ParticleColor : uint32_t { First, Texture, Between, TextureAndSecond };   // color 0; times the texture; the texture leads from color 1 to 0; plus color 1
// Of the texture's alpha t and alpha 0 and 1, a and b: t a; t a b; 2 (t + a - 1); (t - a) b; 4 (t - a), up to 1, times b. The last three eat it away from
// where the texture is thin.
enum class ParticleAlpha : uint32_t { First, Both, Sum, Over, OverSharply };
enum class ParticleMix : uint32_t { Multiply, Add, Subtract };
enum class ParticleInput : uint32_t { Own, One, Inverse, Other, OtherInverse };   // of a texture or of a mesh's own colour. Other: alpha as the colour, or red as the alpha
// Against the scene's depth, in the order of VkCompareOp: when it is seen. Nearer to the camera, as far away, ...
enum class ParticleTest : uint32_t { Never, Nearer, Same, NearerOrSame, Farther, NotSame, FartherOrSame, Always };
enum class ParticleOrder : uint8_t { AsTheyAre, NewestFirst, FarthestFirst, OldestFirst };   // of an emitter's particles among themselves
// The passes that effects are drawn in, one wholly after the other.
enum class ParticlePass : uint8_t { Early, Normal, Cursor, Late };

// One of a kind's textures: which cell of it is shown, and how it moves over the particle.
struct ParticlePicture {
    enum : uint32_t { kFit = 1, kClamp = 2, kLoop = 4, kRandom = 8, kRandomStart = 16, kFlipX = 32, kFlipY = 64,
                     kSquare = 128,    // its colour, not its alpha, times itself
                     kOnShape = 256,   // on a mesh or a square that is cut to its picture: there it turns the other way than on a plain square or a band
                     kMirrored = 512,  // laid on by where the surface throws the way from the eye, as the inside of a ball seen in it: ice, glass, water
                     kBySizeX = 1024, kBySizeY = 2048 };   // on a shape: a larger particle shows more of it, not a larger picture
    uint32_t number = 0;                  // the renderer's
    uint32_t flags = 0;                   // how the pattern goes on: over the life, up to the last, around, or one for each particle
    uint32_t patterns = 0;                // entries of `order`, 0: always cell 0
    float period = 1.0f;                  // time that each is shown
    int32_t order[32] = {};               // cells
    float shift_speed[2] = {}, shift[2] = {};
    float shift_random[2] = {}, scale_speed[2] = {};
    float scale[2] = {1, 1}, scale_random[2] = {};
    float turn_speed = 0, turn = 0, turn_random = 0;
    float spread = 1;                     // the random number for kRandom is a particle's own (the first, second or third, as the texture) times this, without the whole part
    float size[2] = {1, 1}, cells[2] = {1, 1};   // the part of the texture that one repeat covers times its columns and rows, and these
};

// As shaders/particle_life.glsl has it (std430).
struct ParticleLook {
    enum : uint32_t {
        kLit = 1,                         // it reflects light, else its colour is light as the picture shows it (after the exposure)
        kEffectColor = 2,                 // times Particles::effect_color
        kSoft = 4, kAngleFade = 8,        // each pixel for itself
        kNearFade = 16, kFarFade = 32,    // the whole particle by how far its middle is in front of the camera
        kWaveAlpha = 64, kWaveSize = 128,
        kFlipTurnX = 256, kFlipTurnY = 512, kFlipTurnZ = 1024,   // half the particles turn the other way
        kDistort = 2048,                  // texture 0 only moves texture 1. Without a texture 1 it is shown itself, from -1 to 1
        kSameRandom = 4096,               // textures 1 and 2 move with the same random numbers as texture 0
        kTowardsCamera = 8192,            // offset moves it, else only its depth
        kSolid = 16384,                   // where the alpha test lets it be seen, nothing behind it is. Without such a test that is all of its shape, also where
                                          // its alpha is 0
        kNormalMap = 32768,               // texture 1 has no colours: it bends the normal. With kLit and kDistort it is texture 2, and 1 has the colours
        kBend = 65536,                    // it shows the picture behind it from another place, which texture 0 and `distort` say. That picture takes
                                          // texture 0's part in the colour, and nothing does in the alpha
        kBendAll = 131072,                // that place is as far away as the alphas of all textures say, else only texture 0's
        kBendScreen = 262144,             // and as far on the screen from near and from afar
        kCornerAngleFade = 524288,        // kAngleFade worked out at the corners
        kCornerSoft = 1048576,            // each corner fades with how much of a circle around it, corner_soft[1] wide, is free. corner_soft[0]: how much nearer
                                          // it is taken for
        kSameSize = 2097152,              // for kTowardsCamera: it looks as large as before
        kSmallNear = 4194304,             // it shrinks where it is nearer than size_at[0]
        kLargeFar = 8388608,              // it looks as large from beyond size_at[1] as from there
        kFlat = 16777216,                 // it is seen only where it is nearer than `gap` to what is behind or before it
        kLamp = 33554432,                 // it shines by itself, but darker where its normal, bent by texture 1, turns away from a lamp high above the
                                          // world's middle
        kLampFixed = 67108864,            // for kLamp: that normal is texture 1's own and the lamp in front of the picture, high up
        kTwoTone = 134217728,             // times `tint` where the normal points up and `low` where it points down
        kFocusPick = 268435456,           // its textures hold three grey pictures for how soft the lens makes it: red sharp, green, blue very soft
        kNearSide = 536870912,            // seen from outside, only the half of the emitter's surroundings that is towards the camera shows it. `near_side`
        kSceneColors = 1073741824,        // its colours are in the scene's primaries already
    };
    ParticleCurve color[2] = {}, alpha[2] = {}, size = {}, param = {};
    uint32_t keys[8] = {};                // of each in this order. 0: it is 1, 1: it does not change
    float repeat[8] = {};                 // times after which these start again, 0: they last for the life
    float repeat_random[8] = {};          // how much of it a particle can be ahead
    ParticlePicture picture[3];
    // Of `more`. The first ones are for kLit.
    enum : uint32_t {
        kSunShadow = 1,                   // shadows, clouds and the colour of shaded places. Without it the sun reaches it everywhere
        kShadowTwice = 2,                 // with it: shadow and clouds are those of its corners, spread over it, and times themselves
        kRooms = 4,                       // the light from all around is that of the room it is in, else that of the whole place
        kLamps = 8,
        kMirrorsSun = 16, kMirrorsAround = 32,
        kRound = 64,                      // it shines by itself, but is darker where it turns away from up and south. A square counts as a ball for that, upside down
        // Its textures.
        kLevelPick = 128,                 // the smallest level of each is the sharp one, the largest how the lens makes it soft. It also grows by that
        kFlow = 256,                      // for kLit: textures 0 and 1 slide along texture 2, twice, and fade into each other without an end. The alpha is
                                          // texture 0's where texture 2 is read, and texture 1's when that has no normals
        kPatternFlow = 512,               // from each cell of texture 0 to the next, moved along texture 2 (which goes from -1 to 1) so that nothing jumps
        // Light in the lens: gone by as much as something covers a square around the sun or the moon (own::Sky), whose middle lies there.
        kSunFlare = 1024, kMoonFlare = 2048,
        // It is seen where something stands before it, and drawn before the others of its pass. kSoft then measures from that. Its test is Farther or
        // FartherOrSame.
        kThroughWalls = 4096,
        kSecondColor = 8192,              // the second colour takes the place of the first
        kNotPeople = 16384,               // not where a person is seen
        kEvenSun = 32768,                 // for kLit: the sun reaches it from every side alike
        kFog = 65536,                     // for kLit: the scene's fog is on it. The others have none, as in the game
        kOnLand = 131072,                 // for kLit: it takes part in the light of land that has one of its own (own::LandLight)
        kOwnDepth = 262144,               // its depth is `depth`, wherever it is
        kSeenFarther = 524288,            // for the depth test and the soft edge it is a ninth farther away than it is
        kOffsetBySize = 1048576,          // `offset` counts in its own widths
        kTakesLight = 2097152,            // its colour can be less than nothing, which takes light from what is behind it. Else that is nothing
        kTellsMotion = 4194304,           // the smoothing goes by its own way since the last picture (that of its emitter), not by what is behind it
    };
    uint32_t flags = 0;
    ParticleBlend blend = ParticleBlend::Over;
    ParticleFacing facing = ParticleFacing::Screen;
    ParticleTurn turn = ParticleTurn::None;
    ParticleTest test = ParticleTest::NearerOrSame;   // the pipeline's, no shader reads it
    uint32_t side = 0;                    // 0: both, 1: front, 2: back
    uint32_t pictures = 0;                // a bit for each texture it has
    uint32_t alpha_test = 7;              // compare operation as VkCompareOp, 7: always
    ParticleColor color_from = ParticleColor::Texture;
    ParticleAlpha alpha_from = ParticleAlpha::First;
    ParticleMix color_mix[3] = {};        // of texture 1, texture 2 and the mesh's colour with what comes before them
    ParticleMix alpha_mix[3] = {};
    ParticleInput color_input[3] = {}, alpha_input[3] = {};
    ParticleWave wave = ParticleWave::None;
    float wave_amount = 0, wave_period = 1, wave_phase = 0, wave_random = 0;
    float alpha_limit = 0;                // for alpha_test
    float offset = 0;                     // towards the camera
    float centre[2] = {};                 // moves the shape off its middle, 1: by half its size
    float color_scale = 1;
    float distort[2] = {};                // for kDistort and kBend, times param
    float soft = 1;                       // way behind it over which it fades in
    float angle_fade[2] = {0, 1}, near_fade[2] = {0, 1}, far_fade[2] = {0, 1};
    float turn_drag = 1;
    float turn_random[3] = {}, through = 0;   // how much of the sun's light goes through it, for those that reflect light
    float turn_speed[3] = {}, through_power = 1;   // how close to the sun's direction one has to look
    float turn_speed_random[3] = {}, through_bend = 0;   // how much the normal turns that direction
    float tint[3] = {1, 1, 1};            // for kLit and kTwoTone, times its colour
    float stretch = 0;                    // it is drawn out along its way by this many times the way of a unit of time
    float size_at[2] = {1, 1}, corner_soft[2] = {}, gap = 0, low[3] = {1, 1, 1};
    float near_side = 1;                  // for kNearSide: the seam between the halves is this many half degrees wide
    uint32_t more = 0;
    float shadow = 1;                     // for kSunShadow, how much of it there is
    float metal = 0, roughness = 1;       // for kLit
    float flow = 0;                       // for kFlow and kPatternFlow, how far
    float flow_speed = 0, flow_normal = 1, flow_shape = 1;   // for kFlow: hundredths of a round a second, how strongly texture 1 bends, how abruptly one
                                          // fades into the other
    uint32_t by_chance = 0;               // a bit for each of the curves above: a particle has one of its keys all its life, which one says random[0]
    float wave_high[4] = {0, 1, 0, 0};    // for kWaveSize, the height's wave_amount, wave_period, wave_phase and wave_random. The width and the depth have those above
    float near_from = 1;                  // for kNearSide: from this far away on the other half is wholly gone. Nearer, some of it is left
    ParticleInput shape_color = ParticleInput::Own, shape_alpha = ParticleInput::Own;   // what of the mesh's own colour is joined
    float depth = 0;                      // for kOwnDepth: 1 before everything, 0 behind all that has a depth
    float cut[4] = {-0.5f, -0.5f, 0.5f, 0.5f};   // what is drawn of a square: from its left lower to its right upper corner. The textures lie as on the whole one
};
static_assert(!(ParticleLook::kOwnDepth & ParticleLook::kOnLand), "each bit of ParticleLook::more has one meaning, here and in particle_life.glsl");
static_assert(sizeof(ParticlePicture) == 224 && sizeof(ParticleLook) == 6 * 128 + 3 * 32 + 3 * 224 + 352);

// How the bands of a kind stand. way: the band's direction, axis: ParticleBand::axis, side: BandPoint::side.
enum class BandFacing : uint32_t {
    Picture,                              // as wide in the picture as can be, for the direction that the camera looks in
    Eye,                                  // the same for where each point is seen from. By `side`, a smoother direction
    Axis,                                 // across the way and the axis
    AxisAcross,                           // along the axis
    Flat,                                 // along `side`, but turned to the camera the more, the more it would be seen from its edge
    Side,                                 // along `side`
};
struct BandLook {
    BandFacing facing = BandFacing::Picture;
    bool cross = false;                   // it is drawn a second time, at right angles to the first. For Picture and Side: in the same place
    float alpha[2] = {1, 1}, width[2] = {1, 1};   // factors at its newest end and at its oldest
};

// What moves a kind's particles besides their pull and drag. A step does them in this order. "Its space" is the emitter's axes, or those that a
// particle has from its birth.
struct ParticleForces {
    enum : uint32_t { kSway = 1, kKicks = 2, kDrift = 4, kMagnet = 8, kDraw = 16, kSpin = 32, kSwirl = 64, kGround = 128 };
    uint32_t which = 0;
    enum class Follow : uint8_t { Emitter, Nothing, EmitterPlace };   // what its space goes along with after its birth. EmitterPlace: but it does not turn
    Follow follow = Follow::Emitter;
    bool world_pull = false;                  // ParticleKind::pull is along the world's axes
    // kSway: to and fro by four waves, each particle at another point of them, or all at nearly the same.
    struct { float amount[3] = {}, period = 1, part[4] = {4, 3, 2, 1.5f}, length[4] = {0.6f, 0.42f, 0.23f, 0.15f}; bool together = false; float speed = 0, spread = 0; } sway;
    struct { float amount[3] = {}; int32_t every = 0; } kicks;   // a push at each age that is a multiple of `every`
    struct { float way[3] = {}; bool world = false; } drift;     // always so far in a unit of time
    struct { float place[3] = {}, power = 0; bool on[3] = {}, stays = false; } magnet;   // its speed becomes the way to that place. stays: it is the emitter's
                                              // now, also for those that do not follow it
    struct { float place[3] = {}, part = 0; bool stays = false; } draw;   // it goes that part of the way there
    struct { float angle = 0, outwards = 0; uint32_t axis = 0; } spin;    // around an axis of its space
    struct { float amount[3] = {}, scale = 1, speed[3] = {}, start = 0; bool any_start = false, world = false; } swirl;   // speeds from a table in space
    struct { float height = 0, bounce = 0, friction = 0; bool world = false, ends = false; } ground;   // it ends there, or comes back up
    std::shared_ptr<const std::vector<uint32_t>> table;   // for kSwirl: 32 x 32 x 32 speeds, x the fastest, a byte for each axis from the lowest: 0 to 255 is -0.5 to 0.5
};

// How a kind of Particles::marks changes what it lies on. The numbers are as the game has them, no colour is turned. Those that no bit asks for are 0.
// How much it covers is not said here: it is the alpha that the look's textures and colours give, as for every particle.
// Its textures lie in its box as it is: their shift, scale and turn (ParticlePicture) count for nothing.
struct ParticleMark {
    enum : uint32_t {
        kNormalMap = 1,                   // texture 1 (red and green, from -1 to 1) gives the normal: `normal` times what the mark covers says how strongly
        kSlope = 2,                       // only where the surface's normal points up by `slope` at least
        kColorStays = 4,                  // the surface keeps its colour. The mark's normal and glow still go on it
        kNormalAdds = 8,                  // for kNormalMap: the mark's normal is added to the surface's, else it takes its place
        kRelief = 16,                     // it has a depth, which texture 2's red says
        kGlowAsShown = 32,                // its glow goes by the exposure: times 2^(glow_strength - 3 + the measured stops) / 10000, else glow_strength / 100
    };
    uint32_t bits = 0;                    // also those that have no name here
    float glow[3] = {}, glow_strength = 0;
    float slope = 0;
    float metal = 0, smoothness = 0;      // the game works them out, but its picture does not take them
    float normal = 0;
    float relief = 0, relief_steps[2] = {};   // how deep, and in how many steps: seen from above, seen flat
};

struct ParticleKind {
    ParticleLook look;
    ParticleMark mark;                    // only of Particles::marks
    BandLook band;                        // of an emitter's bands
    uint64_t map[3] = {};                 // the textures, as in own_materials.h
    ParticleOrder order = ParticleOrder::AsTheyAre;
    bool writes_depth = false;            // it hides what comes after it and is farther away. Such ones come the nearest first, not the farthest
    bool moves = false;                   // the renderer moves its particles, else they are where Particle::place says
    float pull[3] = {};                   // gravity, along the axes that a particle's place is along, or with world_pull along the world's
    bool world_pull = false;              // for `moves`: own_particle_way.h turns it for each particle
    float drag = 1;                       // the part of its speed that a particle keeps in a unit of time. 0: it goes once by its speed and stays
    std::shared_ptr<const ParticleForces> forces;   // for the emitters with a ParticleMove
    std::shared_ptr<const ParticleKind> copy_of;    // for one that is drawn a second time in another way, made anew for each picture
};

// A particle's shape, plain triangles. A particle without one is a square from -0.5 to 0.5.
struct ParticleMesh {
    struct Vertex {
        float place[3], normal[3], uv[2];
        uint8_t color[4];
        int8_t tangent[4] = {};           // 127: 1. w: the side of the third axis. 0: it has none, and its own right and up take their place
    };
    std::vector<Vertex> triangles;
    float radius = 0;                     // of the farthest vertex
};

struct Particle {
    float place[3], life;                 // along the emitter's axes; times are in the emitter's unit
    float velocity[3], born;              // without ParticleKind::moves: its last way, for those that face or stretch along it. For a stretch, that in a unit of time
    float size[3], momentum;              // momentum: factor for its way
    float random[4];
    float turn[3];
    uint32_t axes;                        // its own ones in Particles::axes. kNoAxes: the emitter's
};
inline constexpr uint32_t kNoAxes = 0xffffffffu;
using ParticleAxes = std::array<float, 12>;   // rows of an object-to-world matrix
using ParticleTint = std::array<float, 4>;    // from its birth on, on its first colour and alpha: what the particle that set it free looked like then

// An emitter's particles that go on from frame to frame, as no formula says where they are. The reader makes one for each emitter and gives it with
// every frame. All but `taken` belongs to the renderer's thread, which moves them (own_particle_motion.h),
// or to the thread that places the particles for it meanwhile ([gfx] own_particles_beside).
struct MovedParticles {
    std::atomic<uint32_t> taken{0};       // of those born so far, so many are here
    std::vector<Particle> particles;      // with holes: the dead. `axes` has no meaning
    std::vector<std::array<float, 4>> ways;   // of the last step, in a unit of time
    std::vector<ParticleAxes> axes;       // from their birth. Empty: the emitter's
    std::vector<ParticleTint> tints;      // empty: none has one
    float time = 0;                       // that they are moved to
};
struct ParticleBirth {
    Particle particle;
    ParticleAxes axes;
    ParticleTint tint = {1, 1, 1, 1};
    float way[3] = {};                    // its last, in a unit of time: its speed where it has not moved yet
    uint32_t number = 0;                  // so many of the emitter's were born before it
    uint32_t at = 0;                      // its place in MovedParticles::particles
    float from = 0;                       // the time that its place is for: that of its birth, or a later one
};
struct ParticleMove {                     // one for each MovedParticles
    std::shared_ptr<MovedParticles> particles;
    uint32_t kind = 0;                    // in Particles::kinds: its pull, drag and forces
    float time = 0, step = 0;             // the last step: when it began and how long it is
    uint32_t born = 0;                    // so far
    uint32_t first = 0, count = 0;        // in Particles::births: the living that MovedParticles did not have yet, in the order of their birth
    ParticleAxes axes = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};   // the emitter's
    ParticleAxes turn = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};   // the same of length 1 and without a place
    bool tinted = false;                  // its births have a tint
};
inline constexpr uint32_t kNoMove = 0xffffffffu;

inline constexpr uint32_t kSquareParticle = 0xffffffffu, kNoTints = 0xffffffffu;

// What an effect's emitters have in common. The effects of a pass are drawn one after the other: those with the higher priority first, among those with
// the same the farthest first.
struct ParticleSet {
    float place[3] = {};                  // in the world
    uint8_t priority = 128;
};

// A band that a particle draws behind itself, or that joins an emitter's particles, as the game has worked it out: points with a middle and a width.
// It can outlive its particle.
struct BandPoint {
    float place[3], width;                // in the world
    float way[3], number;                 // the direction to the newer end, of any length, and how many points are nearer to it
    float side[3], unused = 0;            // see BandFacing
    float along[3], unused2 = 0;          // where the three textures are read, along the band. Across it is 0 at one edge and 1 at the other
};
struct ParticleBand {
    uint32_t first = 0, count = 0;        // in Particles::band_points
    float color[2][4] = {{1, 1, 1, 1}, {1, 1, 1, 1}};   // what the look's curves and scale have made of it. The emitter's comes on top
    float random[4] = {};
    float axis[3] = {};
    float age = 0, life = 1;
};

struct ParticleEmitter {
    uint32_t kind = 0;                    // in Particles::kinds
    uint32_t mesh = kSquareParticle;      // in Particles::meshes, or without one
    uint32_t first = 0, count = 0;        // in Particles::particles
    uint32_t first_tint = kNoTints;       // in Particles::tints, one for each of its particles in their order
    uint32_t move = kNoMove;              // in Particles::moves: its particles are there instead
    uint32_t first_band = 0, bands = 0;   // in Particles::bands. An emitter has one or the other
    uint32_t set = 0;                     // in Particles::sets. Without one it is as far away as its axes' origin
    ParticlePass pass = ParticlePass::Normal;
    float time = 0, step = 0;             // now, and how much of it the particles' places are behind
    float color[2][4] = {{1, 1, 1, 1}, {1, 1, 1, 1}};
    float fade = 1;                       // the last factor of the alpha
    float fades_near = 0;                 // 0 to 1: how much of it goes when it is close to the camera (Scene::near_fade)
    float size[3] = {1, 1, 1};
    float pull[3] = {};                   // for ParticleKind::world_pull, along its axes: what pulls those of its particles that have no axes of their own
    ParticleAxes axes = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    uint64_t name = 0;                    // the same in every frame, for ParticleLook::kTellsMotion. 0: nobody knows which one it was in the last
    bool on_screen = false;               // its axes do not lead to the world but to the picture: x to the right and y up from its middle, which is 1080
                                          // high, and 1920 wide at 16:9. It comes after the others of its pass
};

struct Particles {
    std::vector<std::shared_ptr<const ParticleKind>> kinds;
    std::vector<std::shared_ptr<const ParticleMesh>> meshes;
    std::vector<ParticleSet> sets;
    std::vector<ParticleEmitter> emitters;   // those of a set side by side, in the order they are drawn. The sets are not sorted
    std::vector<ParticleEmitter> marks;      // those whose particles lie on the ground and the walls instead: burns, cracks, circles. Listed like
                                             // the emitters: who draws them sorts the sets. They share the other lists with the emitters
    std::vector<Particle> particles;         // there can be more than the emitters use
    std::vector<ParticleAxes> axes;
    std::vector<ParticleTint> tints;
    std::vector<ParticleMove> moves;
    std::vector<ParticleBirth> births;
    std::vector<ParticleBand> bands;
    std::vector<BandPoint> band_points;
    float effect_color[3] = {1, 1, 1};
    float flare_wide[2] = {24.0f / 1600, 84.0f / 1600};   // kSunFlare, kMoonFlare: how much of the picture's width is looked at
    float flare = 1;                         // both are that strong
    uint32_t left_out = 0;                   // sets, emitters and kinds that the game may draw and that are not here: not read, too many, or of a sort that ours
                                             // does not draw. What the game hides itself is not counted
};

}  // namespace nxrt::own
