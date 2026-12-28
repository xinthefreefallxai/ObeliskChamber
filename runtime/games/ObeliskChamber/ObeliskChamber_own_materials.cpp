// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] own_renderer, the game's side: reads the look of a mesh (nxrt/own_materials.h) from its material object.
//
// A material object holds its textures, samplers and numbers in three plain arrays. Which entry is what is written in its definition, which
// many materials share: two hash tables by name. The names' hashes are used here. A definition's tables are read once, and every frame that uses
// them compares each of their entries, for another definition can come to the same address.
//
// A material that was read before is kept together with the bytes it was made from. Each frame those bytes are compared with the game's, and
// only a material that changed is read again: animated numbers and swapped textures show at once. Nearly all of that time is waiting for memory
// that the game has not touched lately, so own_materials_begin goes through the last frame's materials in one pass and asks for the memory ahead.
#include <xmmintrin.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <deque>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "ObeliskChamber_own_reader.h"
#include "nxrt/log.h"

namespace nxrt::games::ObeliskChamber::own_read {
namespace {
constexpr const char* kTag = "own";
constexpr uint32_t kMaxTextures = 64, kMaxNumbers = 1024, kMaxNodes = 256;
constexpr uint32_t kMaterialBytes = 416, kDefinitionBytes = 296;
constexpr uint32_t kMaxKnown = 4096;                   // materials that are kept from frame to frame. A scene has some hundreds
constexpr uint32_t kLists = 4;                         // lists that one frame can fill: the world's and the characters'

// What a material reads, by the hash of its name in the definition's tables.
enum TextureRole {
    kColor0, kColor1, kColor2, kColorDetail, kMaskLayers, kMaskDetail,
    kSurface0, kSurface1, kSurface2, kNormal0, kNormal1, kNormal2, kNormalDetail, kNormalFine, kGlowMask,
    kRamp, kDye, kBrow, kHair, kEye, kIris, kCurrent, kEyeDetail, kEmission,
    kColorMap, kColor3, kNormal3, kPattern, kGroundColor, kGroundHeight, kGroundNormal, kFilmNoise, kLights0, kLights1,
    kPlaces, kPictureTurns, kMovedColor, kLookup, kScar, kScarNormal, kTattoo, kScarBoth, kTattooAlways, kTextureRoles,
    kMulti = kSurface0                    // one name in the game, which means something else for people
};
constexpr uint32_t kTextureHash[kTextureRoles] = {0xee205ba5, 0x258e988b, 0xbc87c931, 0x34aef3a7, 0xe8f2e52c, 0xead4a4b0, 0x04506c01, 0xf4df8f4d,
                                                  0x6dd6def7, 0x26296dd2, 0xeb277522, 0x722e2498, 0xb0b3fcc8, 0xc9d091ef, 0x09543ea2,
                                                  0x8903ddf4, 0xc06202d8, 0x72ccb7cd, 0x2f489702, 0xe7e483ed, 0xf2296e50, 0x7caa1dec, 0x699deac6, 0xb1c155ee,
                                                  0x3db95839, 0xcb80f9a7, 0x0529140e, 0x32de4709, 0x2d40d346, 0xf2e1e039, 0xf13939d2, 0x3c68b92d, 0x46862ca9, 0x2c9072d7,
                                                  0x7f3283a5, 0x540bd51c, 0xe2bd81f4, 0x98a3eb1d, 0xba76a176, 0x241a450a, 0x34895ef0, 0xca536159, 0x25ddef06};
enum NumberRole {
    kScaleU0, kScaleV0, kScaleU1, kScaleV1, kScaleU2, kScaleV2, kScaleUDetail, kScaleVDetail, kAdded, kAddedAmount, kOcclusionPower,
    kNormalScale0, kNormalScale1, kNormalScale2, kNormalScaleDetail, kNormalScaleFine, kSurfaceU, kSurfaceV,
    kGlow, kGlowUnit, kGlowStops, kGlowAmount, kGlowAlbedo,
    kTint, kDyeR, kDyeG, kDyeB, kFaceA, kFaceB, kAmountA, kAmountB, kIrisColor, kEyeWhite, kGaze, kEyeScale, kPupilScale,
    kOutlineColor, kOutlineAmount, kRampRow, kOutlineWidth, kLine,
    kDrift, kSpeed1, kSpeed2, kShare1, kShare2, kWay1, kWay2, kBend, kTurns, kSmoothness, kSpecular, kDeep, kDepthRate, kDepthLook, kShoreRate, kShoreLook,
    kRefraction, kRefractionMix, kGlint, kSkyMirror, kFogColor, kFogReach, kFogPower, kFogPowerTop, kFogChange,
    kRightGaze, kLeftGaze, kShadeTint, kHighlight, kHighlightStops, kRootStrength, kTipStrength,
    kRimBlend, kRimScale, kCoverage, kFade, kDissolve, kRadial,
    kFlash, kEyeGlow, kEyeGlowAlpha, kEdgeColor, kEdgeWidth, kTiling, kCenter, kRadius, kFalloff,
    kRootY, kRimPattern, kRimOverride, kActed, kPulse, kLow, kPeriod,
    kScaleU3, kScaleV3, kNormalScale3, kPlaceSize, kPlaceBegin, kTiled, kTilingOwn, kTileSize, kSlopeFrom, kSlopeUp, kSlopeAround, kTintWhole, kTintPart,
    kGlowSecond, kPatternSpeed, kGroundRate, kGroundRateNormal, kGroundSize, kGroundMiddle,
    kWind, kWaveSize, kWaveBeside, kLeafHeight, kLeafDelay, kWaveSpeed, kLeafLean, kFlutterSpeed, kFlutterShare, kGivesWay,
    kWaveColor, kWaveLean, kGustSpeed, kGustClose, kGustWide, kGustTurned, kFarBegin, kFarEnd, kFarSize, kGoneNear, kWholeNear,
    kFilm, kFilmFade, kFilmWaves, kFilmLess, kFilmThick, kFilmRed, kFilmGreen, kFilmBlue, kNoise, kNoiseFactor, kNoiseMore, kNoiseRepeat, kNoiseShift,
    kReflectance, kIndoors, kPersonIndoors, kHead, kCorners, kWhole, kFadesNear, kPictureLevel, kThrough, kNoShapes, kPeopleIn,
    kLeastSun, kLeastDay, kEvenDay, kShoreGlint, kShoreFade, kLights, kLightsLost, kLightsLevel, kLightsFrom, kLightsU, kLightsV,
    kMoment, kMomentSpeed, kMoments, kPlacesFrom, kPlacesTo, kFineLookup, kPlainMetal, kPlainSmooth,
    kFootPair, kFootAmount, kSelfShadow, kScarColor, kTattooColor, kGrainSize, kGrainShare, kWeaveLow, kWeaveHigh, kThreads, kDenserEdge, kDenserShine,
    kDepth, kDepthMore, kStepsOver, kStepsAlong, kNumberRoles
};
// The hash of a number's name is libc++'s std::hash of a string. For names of 4 to 8 letters that one is not CityHash64 as published: it shifts the first
// four letters in 32 bits, and the upper three bits are lost.
constexpr uint64_t kNumberHash[kNumberRoles] = {
    0x93c08c16237e2e2d, 0xe7bfc02793e901e5, 0xbb8e50e65e9c7afd, 0xaf24c2264ae149e4, 0xfca82f3cb6a355b2, 0x4109dc3a6ee53ec,
    0xbb01ccc8f8467436, 0x6988cbddaf05934d, 0xeb74e787d0ff05c4, 0x5758b4832ee7d65f, 0xafd8f75772ec69a8,
    0x37278afb6dd58dc8, 0x13191dc759b99fc4, 0xb65a2df8ca73514e, 0x635e9ce46fc193d7, 0xa4e8f128a174a4ba, 0xd27f451670c3c44b, 0x4e04e03da5f891ee,
    0x8ac03226e406f0a1, 0x5d012073b7ac52f6, 0xa71adb92b02e3440, 0x5210dbf4b73ac931, 0xd310bee9faed2cbd,
    0x58a078ccb3dc3456, 0x8eab6f66c87130ad, 0x6a2814e90441cce1, 0x329f0233f43af4d9, 0xe5e92ed5fe58ee2a, 0x107d5de690e6878a,
    0x9d9a7259389bda7a, 0x876c1cc1819bbba7, 0xe0b2bd326e6743cb, 0xddda5f1e78fc84fc, 0xa445dd44208745ba, 0x04fb8872cf136792, 0x7a633f7c6b5cdd64,
    0x3388f5e28be3f70a, 0x34f9ecc0664642b0, 0x4c531929198fbb2c, 0x7acc511dd5038cd6, 0xcea152d967cdd123,
    0xb16513d3556d05b3, 0xdba4d0fee61a9a00, 0xe405de0d86b0cb66, 0x361fd94d142e4f28, 0x31a3bf85551414ca, 0x92c81a8937a4b32c, 0x8e581d38a20e1b44,
    0x36ee215229315091, 0xd873e326221925a5, 0x6185587277d20ab3, 0x7a4871fb49068e93, 0x0d64d6ed198ac559, 0xd55fc9bf08dbb855, 0x9edc2e66482a524c,
    0x651243bd17f95f36, 0x7a0849538850e053, 0x5b39bc589857736f, 0x5bf0e246c8fdd00d, 0xa39ac8d21e1f793b, 0xf1b9cbced7654c01,
    0x82565bf5d1491fea, 0x64ade7dfae7b3eda, 0xbdc9995a7bab22e2, 0x4bfb8ab9790919d9, 0xc69c68e875fc8354,
    0x192e0a2712a69a2e, 0x81a12049b43c716a, 0x3e301c42b9899682, 0xf8629d1d948ca760, 0xfaa3dca178671f5e,
    0x700541fb0a5f7e85, 0xceab6d1edcb6852c,
    0xac69eb092bd793b6, 0x3aee7362798a7dff, 0x0a2e40d08bd0d2c8, 0x459fa7660ce1f10c, 0x461f6a2ccc9636aa, 0xf8e168c3de21d938,
    0x6421383d99debbe2, 0x368c2e69510d1d63, 0x23b949a23ad32976, 0xb9472da5c7728c6c, 0x152e499ffcd8f9df,
    0x760b12ffd5bcd9c7, 0xe4d8fc30861a6edd, 0x327df5a9842f3ace, 0x8dea47449be6b65b,
    0xcbb8928bd663f905, 0x6e24f2ec536fc9cb, 0x2df4be9a23e9a93e, 0x2a462633c7566101, 0xed8aa8605b8a65b8, 0xfd575993a04adbad, 0x58cda29bf69c5539,
    0x3a9ee2d33d41e19b, 0x720f448291250002, 0xbe973571df6c5abb, 0x87065a733ab3bb3a, 0x988ca0462da8a124, 0xffbc48584c9901e2, 0x3c8c7a15cc264849,
    0x5a4917860d996ff6, 0x6b63d465d6bbcbbc, 0xad13947967d4aa2a, 0xba2c69680a888231, 0x24d7d28718b9db18, 0xbff2ace3c4609192,
    0x003096cb533455a5, 0xd4c5834cffc7e63a, 0x83212e7e3bd78310, 0x908cd9d52c5bbb32, 0xa391f86a60063df5, 0x78d4884c15fb22ba,
    0xc0cf4e495a37ead9, 0x95536583fa90c276, 0x56e256343f18f60c, 0x1c05c24223b46e88, 0x521b71b909ef8792, 0x169fbf21573db46f, 0x76686812d4b004db,
    0x49d3736c85f746de, 0xa38c6d5fdddc37d5, 0x4c4484f02172a432, 0xaeb88873b6c3397a, 0x63f62413f2996e90, 0xbb8ccccb6d46be40, 0xbd9916b3406daaac, 0xa0da5812d14ebe53,
    0x71f0fe768a4aad5a, 0x702af71a1a764baa, 0x8b9d31987e0b576c, 0x8429c0704d925857, 0x3329387530a687f8, 0x3419a55d3b6d4aef,
    0x48c8ad650e1f1793, 0x0ce0cda62ad34c92, 0x5a9677295d423ede, 0x4f6a8807474ed05a, 0x3b5b0877272145ac, 0x8c1433f7f77a9956, 0x06a4ea319ec3b958,
    0xe79bf4e0e8e68159, 0xc6d74c651961cf94, 0xe8d5d52203794c2a, 0x29441e996d4f680b, 0xedeecb82dbf3e569, 0x02cf6fc83fbfe39b,
    0xed5ac032cfec6f17, 0x0ef0e0679f10a1f0, 0x4b7ca09e930d5bb7, 0x0efc872c2956429b, 0x7e6e5e7d56f3a2c9, 0x3ff758cbecc8897a, 0x38d1c773bf594b4c, 0xe2b1f4970a369feb,
    0x9d9c3511fb0fefa6, 0x013c4626a3f24897, 0x4e351b3052d00cc3,
    0x2a7ef559af5cbaf3, 0x9c6f6fc7f623b23b, 0xf2da7fb9ffb54aa5, 0xd075bae471a94a90, 0x1786b3c896351b68, 0x6c96523762b5d0d6, 0xc606760da5f87097,
    0x97e7e26669399f22, 0xf85062d4d60e6563, 0xdbf0c5f52d34a9cc, 0x3797e3c6263b100d,
    0x58e2c72d70f1a8fb, 0x089e8298f2a89611, 0x9fcb8301910cc752, 0x4688dbf70f242380, 0x63ee4f8e402717a2, 0xeab2f6082a8afffc, 0x8f071ed20034f320, 0x70315d2dbaf8217b,
    0x782936163a4d7dcc, 0xd7710daa32fc26d9, 0xff927b20e8713606, 0x8c1a55731eeac5cb, 0x5fd8a1fe2debe44c, 0x75215dcc41d844e8, 0x5e89b6b1cf0a84a5,
    0xbc79721717fa5692, 0xd8d34f4f2f1b79db, 0xab78efc59ea584b7, 0x7ca5a7fc5c271dea, 0x902910007b4836f3,
    0x2c01c023af93936b, 0x79c8828d1f3db6fa, 0x7c4eba38358269ef, 0xcff4ad287ff58ae9};

// The other textures and numbers of the game's materials, by the hash of their name, with what our picture lacks without them. A name that is neither here
// nor above is one that we have never met (note_names). Null: it does not change the look.
struct Unused { uint64_t name; const char* lacks; };
constexpr const char *kViews = "things that turn their views to the camera",
                     *kPeople = "some details of people";
constexpr Unused kUnused[] = {
    {0xa066dca17baa9243, nullptr},         // how far people push grass aside: 1 in every file of the game
    {0x73b63c1c8936d81c, nullptr}, {0x5c55d59d96772086, nullptr},   // of what pictures move: how it comes and goes in dots, and the ranges of
    {0x93855163e7028b59, nullptr}, {0x1baa218b39984f33, nullptr},   // smoothness and metal. No file of the game sets any of them
    {0xd5e5516bc0c603d5, nullptr}, {0x5425de4f9895c8cf, nullptr},
    {0xe46368897a213342, nullptr},         // a glow that no shader reads, and a shift of the uv that no file sets
    {0x18dd916755b776b6, nullptr}, {0xb9d5d9f565feaad0, nullptr},
    {0x3189b2aa130222c1, nullptr},         // how dark deep bumps make each other: 0 in the only file that has them
    {0xee21e39065a04378, kViews}, {0x08da8c4c7e394d27, kViews}, {0x8c2093f6a22cd89d, kViews}, {0xdf1f3bf963782d7e, kViews},
    {0xc4a894b2c0827bee, kViews}, {0x93e461b6cd8cde1e, kViews}, {0xb6ff8bdb432ee961, kViews},
    {0x49c8990cc8cf364f, kPeople}, {0x855938bb054b9ad, nullptr},  // no eye program reads the scroll speed
    {0x7c22f7be6e070843, kPeople}, {0xa9489db34be2514b, kPeople}, {0x5c75c8b67a08c7c8, kPeople}, {0x825f7112be996e23, kPeople},
    {0xcc21520d, nullptr},                // the separate normal map is disabled in the skin and face programs
    {0x9bae9ce9, nullptr}};               // of a scar whose one picture holds both: no program reads a second one

// Options, by the FNV-1a hash of their name's 16 bytes: the normal turns round on back faces.
constexpr uint64_t kBackTurns = 0x1bc05784aa5233d4;

// Every material names one of the game's looks, and a look stands for a kind of material and some switches of its shader. These are all of
// the game's looks for water and for fog in a mesh, by the hash of their name, and the one that shows a picture instead of a surface. Nothing else in
// the world is drawn after the solid things.
struct ClearKind {
    uint64_t look;
    own::ClearLook::Kind kind;
    bool more;                             // fog: it has a second power, for where it is thick. Water: it mirrors twice
    bool far_fog = false;                  // own::ClearLook::far_fog
};
constexpr ClearKind kClearKinds[] = {
    {0x938ab4b2f4fb10d0, own::ClearLook::Kind::Water, false},   {0xd912dd32233ac532, own::ClearLook::Kind::Water, true},
    {0x98858fa73c3e6432, own::ClearLook::Kind::BentWater, true},   // if the game marks it: shows_ground()
    {0x7a19439ab1278b3c, own::ClearLook::Kind::Fog, false},
    {0x958574d3bdac88e1, own::ClearLook::Kind::Fog, false, true}, {0x28776bf5e4c09fe4, own::ClearLook::Kind::Fog, true},
    {0x23b808a4b4009b09, own::ClearLook::Kind::Fog, true, true}, {0x57c6cd0e4fb43ce2, own::ClearLook::Kind::FogBox, false},
    {0x51e76144bce522a3, own::ClearLook::Kind::FogBox, false, true}, {0xbd31b539d4e8cfc2, own::ClearLook::Kind::FogBox, true},
    {0xace66bf500a2b503, own::ClearLook::Kind::FogBox, true, true}, {0xf8fe90f395402622, own::ClearLook::Kind::Picture, false}};
const ClearKind* clear_kind(uint64_t look) {
    const auto i = std::ranges::find(kClearKinds, look, &ClearKind::look);
    return i == std::end(kClearKinds) ? nullptr : i;
}

// All of the game's looks for solid things of the world. A material's textures and numbers tell most of what it is, the look tells the rest.
constexpr uint64_t kWallsInOnePiece = 0xc0b4deb8622acf3d;
constexpr uint64_t kSoft = 0xf4c0515e6386b5a9, kSoftMixed = 0xdc2d4a34dabe9b82, kPieces = 0x4961c855fe088160, kMelted = 0x6539d4b0670bd3b7;
constexpr uint64_t kPlain = 0x8dcf8319f42bd64c;      // one colour texture with a tint for all of it
constexpr uint64_t kStencil = 0x5d04af0b8b27e4ed;    // black plates with holes, which only shape the light that falls through
constexpr uint64_t kFarGrass = 0xce63c7d942aebdec;   // the look of ground cover's far version: cards that turn to the camera
struct SolidLook {
    uint64_t look;
    own::Blend detail;                     // for a material with a detail mask: how the mask is used
    bool tiled;                            // the repeats of its layers are hidden
    const char* lacks;                     // what our picture does not have of it, null: nothing that we know of
};
constexpr SolidLook kSolidLooks[] = {
    {0x53a526d5c80c3e28, own::Blend::None, false, nullptr},   {0x9892f56db196aec9, own::Blend::None, true, nullptr},
    {kWallsInOnePiece, own::Blend::None, false, nullptr},   {0xc89e4d2c890368ce, own::Blend::None, false, nullptr},
    {0x81ab5d0d57edf2d8, own::Blend::None, false, nullptr},   {0x1c50f3b9bd4d3259, own::Blend::None, true, nullptr},
    {0x185dbef6f84b544b, own::Blend::None, false, nullptr},   {0xf359ee3b948f48fe, own::Blend::None, true, nullptr},
    {0x8daa1db5187d4ad4, own::Blend::Detail, false, nullptr}, {0x6daef9ab1db88fb3, own::Blend::Pair, false, nullptr},
    {0xfff3b6f5995e6e1d, own::Blend::Slope, false, nullptr},  {0x6768abba3ecb6d44, own::Blend::Tint, false, nullptr},
    {0xa5c085b4bb73d1b5, own::Blend::None, false, nullptr},   {0x5e7f35fb85d3e86b, own::Blend::None, false, nullptr},
    {0xad0efe131adf820a, own::Blend::Tint, false, nullptr},   {0xfb3c99aab52ab6ab, own::Blend::None, false, nullptr},
    {0x26ecc8a3ce0d1c8e, own::Blend::None, false, nullptr},   {0x741f5fdb22732593, own::Blend::None, true, nullptr},
    {0xef3b788fe726687d, own::Blend::None, false, nullptr},   {0xd64e257e17c4bba0, own::Blend::None, false, nullptr},
    {0x310242825565f001, own::Blend::None, false, nullptr},   {0xaa42a41f30eb46b7, own::Blend::None, false, nullptr},
    {0x6b182662f406a655, own::Blend::None, false, nullptr},   {kFarGrass, own::Blend::None, false, nullptr},
    {0xfe7da24769d259b3, own::Blend::None, false, nullptr},
    {kPlain, own::Blend::None, false, nullptr},             {kStencil, own::Blend::None, false, nullptr},
    {kSoft, own::Blend::None, false, nullptr},              {kPieces, own::Blend::None, false, nullptr},
    {kMelted, own::Blend::None, false, nullptr},            {kSoftMixed, own::Blend::None, false, "the mixing of two moments"},
    {0x451363df8bd04c09, own::Blend::None, false, nullptr},
    {0x382f133abc7e7716, own::Blend::None, false, "its views from all sides"}};
const SolidLook* solid_look(uint64_t look) {
    const auto i = std::ranges::find(kSolidLooks, look, &SolidLook::look);
    return i == std::end(kSolidLooks) ? nullptr : i;
}

// The looks of things whose whole movement is stored in pictures.
own::Sway by_pictures(uint64_t look) {
    return look == kSoft || look == kSoftMixed ? own::Sway::Soft : look == kPieces ? own::Sway::Pieces : look == kMelted ? own::Sway::Melted : own::Sway::None;
}
// The present row of such pictures, as an addition to the uv's height. The steps are those of the game's shaders: with others the last moment of a movement
// can become the first one. At the very start they show the last row.
float picture_row(float moment, float speed, float moments) {
    const float row = 1.0f / moments, at = row * moment * speed;
    return std::fma(std::ceil((at - std::floor(at)) * moments), row, -row);
}

// An entry of one of a definition's tables, as the game has it.
struct Entry {
    Addr at, next;
    uint64_t name;                        // its hash
    int32_t index;
    bool operator==(const Entry&) const = default;
};
Entry read_entry(Reader& r, Addr at, bool texture) {
    if (texture) {
        const auto b = r.get<std::array<uint64_t, 4>>(at, 0);
        return {at, b[0], static_cast<uint32_t>(b[2]), static_cast<int32_t>(b[3])};
    }
    const auto b = r.get<std::array<uint64_t, 6>>(at, 0);
    return {at, b[0], b[1], static_cast<int32_t>(b[5] >> 32)};
}

constexpr uint64_t kMattedHair = 0x351bd627ff4e6402;   // the name of a definition, as definition_name gives it

// Where a definition's materials keep each of them. -1: they do not have it.
struct Places {
    uint32_t signature = 0;               // of the names of its textures
    std::array<uint64_t, 4> tables = {};  // the two tables' first entries and sizes
    std::vector<Entry> entries;           // of both tables, everything below comes from them
    uint32_t back_turns = 0;              // the options' numbers for materials without one of their own
    std::array<int32_t, kTextureRoles> texture;
    std::array<int32_t, kNumberRoles> number;
    uint32_t checked = 0;                 // the frame in which the game still had these tables
    uint32_t version = 0;                 // counts what it was
    bool crowd = false;
    bool matted = false;                  // hair with grains. Plain hair has the same numbers and no shader of it reads them
};

// The parts of a material object that say what it looks like, as the game has them.
struct Object {
    Addr definition, resource, numbers, numbers_end, textures, textures_end, samplers, samplers_end;
    uint32_t cull;                        // 0: both sides are drawn
    uint32_t blend;                       // 0: it is not blended
    uint8_t cut_out;
    std::array<uint8_t, 24> look;         // a string
    bool operator==(const Object&) const = default;
};

// Where a pass was in its material's list, and an option of it in the pass's, when they were last looked for. They are looked for there first, and what is
// there is read from the game each time. The addresses are never read: they are only asked for early (Materials::ahead).
struct Found {
    uint8_t pass = 0, option = 0;
    Addr slot = 0, object = 0;            // the pass's entry in the list, 0: never found; and the pass
};

struct Known {
    Addr address = 0;
    Object object = {};
    std::vector<uint8_t> source;          // copies of the numbers, the textures and the samplers, one after the other
    std::array<std::pair<Addr, uint64_t>, kTextureRoles + 1> pictures;   // the NVNtexture objects in use, and the runtime's object behind each
    uint32_t picture_count = 0;
    const Places* places = nullptr;
    uint32_t places_version = 0;
    uint32_t back_turns = 0;              // the option as it was read, for a two-sided material
    bool has_ground = false, on_ground = false;   // the material has a ground with a size, and the option as it was read for one that has
    int64_t moment_at = -1;               // the number that is the present moment of a thing that pictures move, -1: it is none
    float moment_speed = 1, moments = 1;
    bool may_fade = false, dotted = false;        // it has the numbers for it, and the option as it was read then
    bool person = false;                  // a part of somebody
    uint64_t program = 0;                 // look_program as it was then, for a person
    Found ground_at, dots_at, person_at, bends_at, depth_at;
    float left = 1;                       // own_material_left
    bool noted = false, partly = false;   // note_look has seen it, and what it said
    bool read = false;                    // `material` is what the bytes above say
    const char* failed = "";              // what could not be read of it
    uint32_t checked = 0, asked = 0;      // the last frames that compared it and that wanted it
    std::array<uint32_t, kLists> listed = {}, index = {};   // the last frame that put it into each list, and where
    own::Material material;
    own::CharacterColors colors;           // for a list of characters, with the colour texture that hair and eyes have instead (0: the material's)
    uint64_t character_color = 0;
    own::ClearLook clear;                  // only for a look of clear_kind
};

using Clock = std::chrono::steady_clock;
uint64_t ns_since(Clock::time_point t) { return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t).count()); }

class Materials {
public:
    void begin();
    uint32_t add(Addr address, std::vector<own::Material>& out, std::vector<own::CharacterColors>* colors);
    bool clear_look(Addr address, own::ClearLook& out);
    bool sheet_look(Addr address, own::LightSheet& to);
    float left(Addr address);
    CasterLook caster(Reader& r, Addr material, int32_t pass);
    bool receives_self(Addr material);
    uint64_t take_ns() { return std::exchange(ns_, 0); }
    uint32_t partly() const { return partly_; }

private:
    Known& known(Addr address);
    const Places* places_of(Reader& r, Addr definition);
    bool unchanged(Known& k);
    bool load(Reader& r, Known& k);
    bool refresh(Known& k);
    void ahead(size_t place);

    static constexpr size_t kFar = 12, kNear = 6;      // so many materials before they are wanted our copies are asked for, and the game's
    uint32_t frame_ = 1;
    std::array<const void*, kLists> lists_ = {};
    std::deque<Known> known_;
    std::vector<std::pair<Addr, uint32_t>> table_;     // by address, open addressing; at most half full, empty until the first use
    std::vector<uint32_t> last_, now_;                 // in known_: the previous frame's and this frame's
    std::unordered_map<Addr, Places> places_;
    std::array<Entry, 2 * kMaxNodes> entries_;         // of a definition that is being read. A vector's memory would be lost when a read is cut short
    uint64_t ns_ = 0;
    uint32_t partly_ = 0;                              // of this frame's materials
};

bool read_object(Reader& r, Addr material, Object& o) {
    if (!r.span(material, kMaterialBytes)) return false;
    const auto copy = [&](auto& to, uint32_t offset) { std::memcpy(&to, reinterpret_cast<const void*>(material + offset), sizeof to); };
    copy(o.definition, 8);
    copy(o.resource, 16);
    copy(o.numbers, 24);
    copy(o.numbers_end, 32);
    copy(o.textures, 80);
    copy(o.textures_end, 88);
    copy(o.samplers, 104);
    copy(o.samplers_end, 112);
    copy(o.blend, 400);
    copy(o.cull, 404);
    copy(o.cut_out, 408);
    copy(o.look, 352);
    o.cut_out &= 1;
    return true;
}

// The runtime's object behind an NVNtexture, 0: it is not one now.
uint64_t picture_host(Reader& r, Addr object) {
    const auto header = r.get<nvn::be::GuestHeader>(object, 0);
    return r.ok && header.magic == nvn::be::kGuestMagic && header.kind == static_cast<uint32_t>(nvn::be::Texture::kKind) ? reinterpret_cast<uint64_t>(header.host) : 0;
}

// An option's number in a list of pointers to {name, number}. The list lies at `at` in an object.
uint32_t option(Reader& r, Addr object, uint32_t at, uint64_t name, uint32_t otherwise) {
    const Addr first = r.ptr(object, at), end = r.ptr(object, at + 8);
    if (!r.ok || end < first || (end - first) / 8 > kMaxNodes) { r.ok = false; return otherwise; }
    for (Addr a = first; a < end && r.ok; a += 8) {
        const auto entry = r.get<std::array<uint8_t, 20>>(r.ptr(a, 0), 0);
        uint64_t hash = 0xcbf29ce484222325;
        for (int i = 0; i < 16; ++i) hash = (hash ^ entry[i]) * 0x100000001b3;
        if (r.ok && hash == name) std::memcpy(&otherwise, &entry[16], sizeof otherwise);
    }
    return otherwise;
}

// The hash of a definition's name, 0: it cannot be read.
uint64_t definition_name(Addr definition, bool* crowd = nullptr) {
    Reader r;
    const Addr name = r.ptr(definition, 0);
    char text[65]{};
    uint64_t hash = 0xcbf29ce484222325;
    for (uint32_t i = 0; i < 64; ++i) {
        const auto c = r.get<uint8_t>(name, i);
        if (!c) break;
        text[i] = static_cast<char>(c);
        hash = (hash ^ c) * 0x100000001b3;
    }
    if (crowd) *crowd = r.ok && std::string_view(text).ends_with("_Mob");
    return r.ok ? hash : 0;
}

// Names the textures and numbers of a definition that we do not use, each once in the log. A new one can be a whole layer of a material.
std::atomic<uint32_t> g_unmet{0};
void note_names(uint64_t definition, const Entry* entries, size_t numbers, size_t count) {
    static std::mutex mutex;
    static std::unordered_set<uint64_t> unmet;
    static std::array<bool, std::size(kUnused)> told = {};
    static bool full = false;
    constexpr size_t kMostUnmet = 1024;
    char text[8 * 28 + 1];
    size_t length = 0;
    const auto d = static_cast<unsigned long long>(definition);
    const auto say = [&] {
        if (length) NXLOG_W(kTag, "materials of 0x%016llx have textures or numbers that we have never met and leave out:%s", d, text);
        length = 0;
    };
    const std::lock_guard lock(mutex);
    for (size_t i = 0; i < count; ++i) {
        const uint64_t name = entries[i].name;
        const bool texture = i >= numbers;
        if (texture ? std::ranges::find(kTextureHash, name) != std::end(kTextureHash) : std::ranges::find(kNumberHash, name) != std::end(kNumberHash)) continue;
        const auto known = std::ranges::find(kUnused, name, &Unused::name);
        if (known != std::end(kUnused)) {
            if (!known->lacks || told[known - kUnused]) continue;
            for (size_t j = 0; j < told.size(); ++j) told[j] |= kUnused[j].lacks == known->lacks;
            NXLOG_I(kTag, "not in our picture yet: %s (first met in materials of 0x%016llx)", known->lacks, d);
            continue;
        }
        const uint64_t key = (name ^ definition * 0x9e3779b97f4a7c15) + texture;
        if (unmet.contains(key)) continue;
        ++g_unmet;
        if (unmet.size() == kMostUnmet) {
            if (!full) NXLOG_W(kTag, "more than %zu textures and numbers of materials that we have never met: the others are only counted, each time that they are met", kMostUnmet);
            full = true;
            continue;
        }
        unmet.insert(key);
        length += static_cast<size_t>(std::snprintf(text + length, sizeof text - length, texture ? " texture 0x%08llx" : " 0x%016llx", static_cast<unsigned long long>(name)));
        if (length + 28 > sizeof text) say();
    }
    say();
}


const Places* Materials::places_of(Reader& r, Addr definition) {
    const auto it = places_.find(definition);
    if (it != places_.end() && it->second.checked == frame_) return &it->second;
    if (!r.span(definition, kDefinitionBytes)) return nullptr;
    // A table: buckets, bucket count, first node, size.
    const std::array<uint64_t, 4> tables = {r.ptr(definition, 184), r.ptr(definition, 192), r.ptr(definition, 280), r.ptr(definition, 288)};
    if (!r.ok) return nullptr;
    const uint32_t back_turns = option(r, definition, 80, kBackTurns, 0);
    if (!r.ok) return nullptr;
    // The crowd and named forms can have identical parameter tables.
    const bool check_name = it != places_.end() && it->second.number[kFlash] >= 0;
    bool crowd = false;
    const uint64_t checked_name = check_name ? definition_name(definition, &crowd) : 0;
    if (it != places_.end() && it->second.tables == tables && it->second.back_turns == back_turns &&
        (!check_name || (it->second.crowd == crowd && it->second.matted == (checked_name == kMattedHair)))) {
        const std::vector<Entry>& e = it->second.entries;
        constexpr size_t kAhead = 8;
        size_t i = 0;
        for (Reader now; i < e.size(); ++i) {
            if (i + kAhead < e.size()) _mm_prefetch(reinterpret_cast<const char*>(e[i + kAhead].at), _MM_HINT_T0);
            if (read_entry(now, e[i].at, i >= tables[1]) != e[i] || !now.ok) break;
        }
        if (i == e.size()) {
            it->second.checked = frame_;
            return &it->second;
        }
    }
    Places p;
    p.tables = tables;
    p.back_turns = back_turns;
    p.texture.fill(-1);
    p.number.fill(-1);
    // A table that is being made or is damaged has another number of nodes than it says. It is not kept, so the next frame tries again.
    if (tables[1] > kMaxNodes || tables[3] > kMaxNodes) { r.ok = false; return nullptr; }
    size_t found = 0;
    for (const bool texture : {false, true}) {
        const uint64_t size = tables[texture ? 3 : 1];
        uint64_t count = 0;
        for (Addr n = tables[texture ? 2 : 0]; n && r.ok && ++count <= size;) {
            const Entry e = read_entry(r, n, texture);
            entries_[found++] = e;
            n = e.next;
            if (texture) {
                p.signature ^= static_cast<uint32_t>(e.name);
                for (int i = 0; i < kTextureRoles; ++i)
                    if (e.name == kTextureHash[i]) p.texture[i] = e.index;
            } else {
                for (int i = 0; i < kNumberRoles; ++i)
                    if (e.name == kNumberHash[i]) p.number[i] = e.index;
            }
        }
        if (count != size) r.ok = false;
    }
    if (!r.ok) return nullptr;
    const uint64_t name = check_name ? checked_name : definition_name(definition, &crowd);
    p.crowd = crowd;
    p.matted = name == kMattedHair;
    // Nothing of the game's is read from here on.
    note_names(name, entries_.data(), tables[1], found);
    p.entries.assign(entries_.begin(), entries_.begin() + found);
    p.checked = frame_;
    p.version = it != places_.end() ? it->second.version + 1 : 1;
    return &(places_[definition] = std::move(p));
}

// The options: the material's own, or its kind's.
uint32_t turns(Reader& r, const Object& o, const Places& p) { return option(r, o.resource, 56, kBackTurns, p.back_turns); }

// The number of the pass that gives a material its look: things have the first, people the fourth and not the first, water neither.
constexpr int32_t kLookOfThing = 0, kLookOfPerson = 3, kLookOfWater = 11;
constexpr uint64_t kDots = 0x175fb2bc61032a8f;   // the option for the holes of what fades
struct Range { Addr first, end; };
struct Slot { Addr pass; uint64_t unused; int32_t number; uint8_t unused_too, on; uint16_t rest; };
static_assert(sizeof(Slot) == 24);
// That pass, 0: there is none. If two had one number, the one that was found stays.
Addr look_pass(Reader& r, Addr material, int32_t wanted, Found& found) {
    constexpr uint32_t kMaxPasses = 32;
    const auto list = r.get<Range>(material, 264);
    const Addr count = (list.end - list.first) / sizeof(Slot);   // by number: an end that is not one could be the last address there is
    if (!r.ok || list.end < list.first || count > kMaxPasses) return 0;
    const auto is_at = [&](Addr i) {
        const Slot s = r.get<Slot>(list.first, i * sizeof(Slot));
        if (!r.ok || s.number != wanted) return false;
        found = {static_cast<uint8_t>(i), found.option, list.first + i * sizeof(Slot), s.pass};
        return true;
    };
    if (found.slot && found.pass < count && is_at(found.pass)) return found.object;
    for (Addr i = 0; i < count && r.ok; ++i)
        if (is_at(i)) return found.object;
    return 0;
}

// The value of an option of that pass, -1: it has none. The game sets these while it runs.
int32_t pass_choice(Reader& r, Addr material, uint64_t name, Found& found, int32_t wanted = kLookOfThing) {
    constexpr uint32_t kMaxOptions = 32;
    struct Option { uint64_t name; int32_t value; uint32_t unused; };
    static_assert(sizeof(Option) == 16);
    const Addr pass = look_pass(r, material, wanted, found);
    if (!pass) return -1;
    const auto values = r.get<Range>(pass, 176), options = r.get<Range>(pass, 224);
    const Addr count = (options.end - options.first) / sizeof(Option);
    if (!r.ok || options.end < options.first || count > kMaxOptions || values.end < values.first) return -1;
    const auto at = [&](Addr i) { return r.get<Option>(options.first, i * sizeof(Option)); };
    const auto value = [&](const Option& o) {
        if (!r.ok || o.value < 0 || static_cast<uint64_t>(o.value) >= (values.end - values.first) / 8) return -1;
        const auto v = r.get<int32_t>(values.first, static_cast<Addr>(o.value) * 8);
        return r.ok ? v : -1;
    };
    if (found.option < count)
        if (const Option o = at(found.option); !r.ok || o.name == name) return value(o);
    for (Addr i = 0; i < count; ++i) {
        const Option o = at(i);
        if (!r.ok) return -1;
        if (o.name != name) continue;
        found.option = static_cast<uint8_t>(i);
        return value(o);
    }
    return -1;
}

// Whether that option is 1.
bool pass_option(Reader& r, Addr material, uint64_t name, Found& found, int32_t wanted = kLookOfThing) {
    return pass_choice(r, material, name, found, wanted) == 1;
}

// The shader program that the pass of a person has now. An option chooses another one, and changes neither a number nor a texture of the material. 0: not known.
uint64_t look_program(Reader& r, Addr material, Found& found) {
    const Addr pass = look_pass(r, material, kLookOfPerson, found);
    const auto program = pass ? r.get<uint64_t>(pass, 136) : 0;
    return r.ok ? program : 0;
}

// Whether the game draws the solid thing with holes. The two numbers for it are no sign, a material that the game never touched has them too.
// It is there only while it is not whole, so it is read only for a material with such numbers.
bool dotted(Reader& r, Addr material, Found& found) { return pass_option(r, material, kDots, found); }

// Whether the ground's look climbs up the thing. A place with ground pictures switches it on for each of its things as it loads, but for those
// whose file says no: a file that says nothing means yes. Without such a place the ground has no size, and there is nothing to read.
bool stands_on_ground(Reader& r, Addr material, Found& found) { return pass_option(r, material, 0xd0b0340a9a22b57b, found); }

// Whether a person has scars and tattoos, for a kind of skin that can have them.
bool scarred(Reader& r, Addr material, Found& found) { return pass_option(r, material, 0x238d19b154bcf1ce, found, kLookOfPerson); }

// Which special figure a person is (own::CharacterColors::special). All materials of such a figure say so.
uint32_t special_figure(Reader& r, Addr material, Found& found) {
    const int32_t kind = pass_choice(r, material, 0x1512dd3d8b77140d, found, kLookOfPerson);
    return kind > 0 && kind <= 3 ? static_cast<uint32_t>(kind) : 0;
}

// Whether water shows the ground through its waves. Its look alone does not say so: the game turns this on as a model loads, and only for one that is marked
// as water. The others are drawn like the look that mirrors twice.
bool shows_ground(Reader& r, Addr material, Found& found) { return pass_option(r, material, 0x4f2d0e7ffb47a559, found, kLookOfWater); }

// Whether water is in the depth that is made of see-through things. A material can turn off the pass for it, and is seen all the same.
bool in_depth(Reader& r, Addr material, Found& found) {
    constexpr int32_t kDepthOfWater = 21;
    if (!look_pass(r, material, kDepthOfWater, found)) return true;
    const Slot s = r.get<Slot>(found.slot, 0);
    return !r.ok || s.on != 0;
}

// One of these on its own: what cannot be read of it does not end the reading of the material.
template <class F> auto apart(F f, Addr material, Found& found) {
    Reader r;
    return f(r, material, found);
}

// The game still has the bytes that the material was made from.
bool Materials::unchanged(Known& k) {
    Reader r;
    Object o;
    if (!k.read || !read_object(r, k.address, o) || o != k.object) return false;
    const Places* p = places_of(r, o.definition);
    if (!p || p != k.places || p->version != k.places_version) return false;
    if (o.cull != 2 && turns(r, o, *p) != k.back_turns) return false;
    if (k.has_ground && stands_on_ground(r, k.address, k.ground_at) != k.on_ground) return false;
    if (k.may_fade && dotted(r, k.address, k.dots_at) != k.dotted) return false;
    if (k.person && look_program(r, k.address, k.person_at) != k.program) return false;
    if (!r.ok) return false;
    // Each spectator of an arena has a clock of its own in its material. When that is all that changed, nothing has to be read again.
    float moment = 0;
    if (k.moment_at >= 0) {
        moment = r.get<float>(o.numbers, static_cast<Addr>(k.moment_at) * 4);
        if (!r.ok || !std::isfinite(moment)) return false;
        std::memcpy(k.source.data() + k.moment_at * 4, &moment, sizeof moment);
    }
    const uint8_t* copy = k.source.data();
    const auto same = [&](Addr at, Addr end) {
        const uint64_t bytes = end - at;
        if (!bytes) return true;
        if (!r.span(at, bytes) || std::memcmp(copy, reinterpret_cast<const void*>(at), bytes)) return false;
        copy += bytes;
        return true;
    };
    if (!same(o.numbers, o.numbers_end) || !same(o.textures, o.textures_end) || !same(o.samplers, o.samplers_end)) return false;
    for (uint32_t i = 0; i < k.picture_count; ++i)
        if (picture_host(r, k.pictures[i].first) != k.pictures[i].second) return false;
    if (k.moment_at >= 0) k.material.extra[0] = picture_row(moment, k.moment_speed, k.moments);
    return r.ok;
}

bool Materials::load(Reader& r, Known& k) {
    k.picture_count = 0;
    k.noted = k.has_ground = k.on_ground = false;
    k.moment_at = -1;
    k.colors = {};
    k.character_color = 0;
    Object& o = k.object;
    k.failed = "its object";
    if (!read_object(r, k.address, o)) return false;
    k.failed = "its definition";
    const Places* p = k.places = places_of(r, o.definition);
    if (!p) return false;
    k.places_version = p->version;
    k.failed = "the bounds of its lists";
    const uint64_t number_count = (o.numbers_end - o.numbers) / 4, texture_count = (o.textures_end - o.textures) / 16;
    if (o.numbers_end < o.numbers || o.textures_end < o.textures || o.samplers_end < o.samplers || number_count > kMaxNumbers ||
        texture_count > kMaxTextures || (o.samplers_end - o.samplers) / 8 < texture_count || (o.samplers_end - o.samplers) / 8 > kMaxTextures)
        return r.ok = false;
    k.failed = "its lists";
    // Everything below is taken from the copy, so what is kept is what was used.
    k.source.clear();
    const auto take = [&](Addr at, Addr end) {
        const size_t start = k.source.size();
        if (at != end && r.span(at, end - at)) {
            k.source.resize(start + (end - at));
            std::memcpy(k.source.data() + start, reinterpret_cast<const void*>(at), end - at);
        }
        return start;
    };
    const size_t numbers = take(o.numbers, o.numbers_end), textures = take(o.textures, o.textures_end), samplers = take(o.samplers, o.samplers_end);
    if (!r.ok) return false;
    k.failed = "its options or textures";
    const auto from = [&]<class T>(size_t offset, T) {
        T v;
        std::memcpy(&v, k.source.data() + offset, sizeof v);
        return v;
    };
    const auto handle = [&](TextureRole role) -> uint64_t {
        const auto i = static_cast<uint32_t>(p->texture[role]);
        if (i >= texture_count) return 0;
        const auto object = from(textures + size_t{i} * 16, Addr{});
        const auto texture = from(textures + size_t{i} * 16 + 8, uint32_t{}), sampler = from(samplers + size_t{i} * 8, uint32_t{});
        if (!object || texture > 0xfffff || sampler > 0xfff) return 0;   // more than a handle holds
        const uint64_t host = picture_host(r, object);
        if (!r.ok) return 0;
        k.pictures[k.picture_count++] = {object, host};
        if (!host) return 0;
        const uint64_t h = nvn::be::make_texture_handle(texture, sampler) | uint64_t{own::texture_tag(host)} << 32;
        if (own_texture_seen) own_texture_seen(h, object);
        return h;
    };
    const auto number = [&](NumberRole role, float otherwise, uint32_t component = 0) {
        const uint64_t i = p->number[role] < 0 ? number_count : static_cast<uint64_t>(p->number[role]) + component;
        const float v = i < number_count ? from(numbers + i * 4, float{}) : otherwise;
        return std::isfinite(v) ? v : otherwise;
    };
    own::Material m;
    m.id = short_id(k.address);
    const auto layer = [&](int n, TextureRole color, NumberRole u, NumberRole v, TextureRole normal, NumberRole normal_scale) {
        own::MaterialLayer& l = m.layers[n];
        l.color = handle(color);
        l.uv_scale[0] = number(u, 1);
        l.uv_scale[1] = number(v, 1);
        l.normal = handle(normal);
        l.normal_scale = number(normal_scale, 1);
    };
    m.cut_out = o.cut_out;
    m.two_sided = o.cull != 2;   // 2: back faces are left out
    if (m.two_sided) {
        k.back_turns = turns(r, o, *p);
        m.back_turns = k.back_turns != 0;
        m.back_turns_z = k.back_turns == 2;
    }
    const uint64_t look_name = string_hash(o.look);
    const SolidLook* solid = solid_look(look_name);
    layer(0, p->texture[kColor0] < 0 ? kColorMap : kColor0, kScaleU0, kScaleV0, kNormal0, kNormalScale0);
    m.layers[0].surface = handle(kSurface0);
    if (p->texture[kMaskDetail] >= 0) {
        const bool layered = p->texture[kColor1] >= 0;
        m.blend = !layered ? own::Blend::Tint : solid && solid->detail != own::Blend::None ? solid->detail : own::Blend::Detail;
        m.mask = handle(kMaskDetail);
        m.surface_scale[0] = number(kSurfaceU, m.layers[0].uv_scale[0]);
        m.surface_scale[1] = number(kSurfaceV, m.layers[0].uv_scale[1]);
        if (m.blend == own::Blend::Tint) {
            m.mask_at_uv = !layered;
            for (uint32_t i = 0; i < 3; ++i) m.added[i] = number(layered ? kTintPart : kTintWhole, 1, i);
            if (!m.mask) m.blend = own::Blend::None;      // the tint without a mask is for all of it
        } else {
            layer(1, kColor1, kScaleU1, kScaleV1, kNormal1, kNormalScale1);
            if (m.blend != own::Blend::Pair) layer(2, kColorDetail, kScaleUDetail, kScaleVDetail, kNormalDetail, kNormalScaleDetail);
            for (uint32_t i = 0; i < 3; ++i) m.added[i] = number(kAdded, 0, i) * number(kAddedAmount, 0);
            m.occlusion_power = number(kOcclusionPower, 1);
            m.detail_normal = handle(kNormalFine);
            m.detail_normal_scale = number(kNormalScaleFine, 1);
        }
        if (m.blend == own::Blend::Slope) {
            constexpr float kDegree = 0.0174532925f;
            const float up = number(kSlopeUp, 0) * kDegree, around = number(kSlopeAround, 0) * kDegree;
            m.extra[0] = std::cos(around) * std::cos(up);
            m.extra[1] = std::sin(up);
            m.extra[2] = std::sin(around) * std::cos(up);
            m.extra[3] = number(kSlopeFrom, 0);
        }
    } else if (p->texture[kColor3] >= 0) {
        m.blend = own::Blend::Terrain;
        m.mask = handle(kMaskLayers);
        m.mask_at_uv = true;
        layer(1, kColor1, kScaleU1, kScaleV1, kNormal1, kNormalScale1);
        layer(2, kColor2, kScaleU2, kScaleV2, kNormal2, kNormalScale2);
        layer(3, kColor3, kScaleU3, kScaleV3, kNormal3, kNormalScale3);
        for (uint32_t i = 0; i < 2; ++i) {
            const float size = number(kPlaceSize, 1, i * 2);
            m.extra[i] = size == 0 ? 1 : size;
            m.extra[i + 2] = number(kPlaceBegin, 0, i * 2);
        }
    } else if (p->texture[kColor2] >= 0) {
        m.mask = handle(kMaskLayers);
        m.blend = p->texture[kMaskLayers] >= 0 ? own::Blend::Mask : own::Blend::Vertex;
        layer(1, kColor1, kScaleU1, kScaleV1, kNormal1, kNormalScale1);
        layer(2, kColor2, kScaleU2, kScaleV2, kNormal2, kNormalScale2);
        m.layers[1].surface = handle(kSurface1);
        m.layers[2].surface = handle(kSurface2);
        if (p->number[kDepth] >= 0 && m.layers[0].surface) {
            m.deep = true;
            m.extra[0] = number(kDepth, 0);
            m.extra[1] = number(kDepthMore, 0);
            m.extra[2] = number(kStepsOver, 8);
            m.extra[3] = number(kStepsAlong, 16);
        }
    }
    if (solid && solid->tiled) {
        for (uint32_t i = 0; i < own::kMaxLayers; ++i)
            if (p->number[kTiled] < 0 ? i == 0 : number(kTiled, 0, i) > 0.5f) m.tiled |= 1u << i;
        const bool own_net = number(kTilingOwn, 0) > 0.5f;
        for (int i = 0; i < 2; ++i) m.tiling[i] = own_net ? number(kTileSize, 1) : m.layers[0].uv_scale[i];
    }
    if (look_name == kPlain || look_name == kStencil) {
        m.blend = own::Blend::Tint;
        for (uint32_t i = 0; i < 3; ++i) m.added[i] = look_name == kPlain ? number(kTintWhole, 1, i) : 0;
        for (int i = 0; i < 2; ++i) m.surface_scale[i] = m.layers[0].uv_scale[i];
    }
    // The wind. Which of the three it is shows in the numbers that the material has.
    const auto extra = [&](uint32_t to, NumberRole role, uint32_t count = 1, float otherwise = 0) {
        for (uint32_t i = 0; i < count; ++i) m.extra[to + i] = number(role, otherwise, i);
    };
    if (const own::Sway moved = by_pictures(look_name); moved != own::Sway::None) {
        m.sway = moved;
        m.layers[1].color = handle(kPlaces);
        m.layers[2].color = handle(kPictureTurns);
        m.layers[3].color = handle(kMovedColor);
        m.layers[1].normal = moved == own::Sway::Melted ? handle(kLookup) : 0;
        k.moment_speed = number(kMomentSpeed, 1);
        k.moments = std::max(number(kMoments, 30), 1.0f);
        if (const int32_t i = p->number[kMoment]; i >= 0 && static_cast<uint64_t>(i) < number_count) k.moment_at = i;
        m.extra[0] = picture_row(number(kMoment, 0), k.moment_speed, k.moments);
        m.extra[1] = number(kPlacesFrom, 0);
        m.extra[2] = number(kPlacesTo, 1) - m.extra[1];
        m.extra[3] = 1.0f / (number(kFineLookup, 0) > 0 ? 2048.0f : 255.0f);
        extra(4, kTintWhole, 3, 1);
        extra(8, kPlainMetal);
        m.extra[9] = std::max(1.0f - number(kPlainSmooth, 1), 0.045f);
    } else if (p->number[kWaveColor] >= 0) {
        m.sway = own::Sway::Grass;
        m.cut_out = true;          // every one of its shaders cuts, and the material's flag does not say so
        extra(0, kWaveColor, 3, 1);
        extra(3, kWaveSpeed);
        extra(4, kWaveSize);
        extra(5, kWaveLean);
        extra(6, kGustSpeed);
        extra(7, kGustClose);
        extra(8, kGustWide);
        extra(9, kGustTurned);
        extra(10, kFarBegin);
        extra(11, kFarEnd);
        extra(12, kFarSize, 1, 1);
        m.extra[13] = look_name == kFarGrass ? 1.0f : 0.0f;
        m.extra[14] = 0.5f + number(kGoneNear, 0);   // the game's shaders add this half metre
        m.extra[15] = 0.5f + number(kWholeNear, 1);
    } else if (p->number[kWind] >= 0 && p->number[kLeafHeight] >= 0) {
        m.sway = own::Sway::Leaf;
        extra(0, kLeafHeight);
        extra(1, kLeafDelay);
        extra(2, kWaveSpeed);
        extra(3, kLeafLean);
        extra(4, kFlutterSpeed);
        extra(5, kFlutterShare, 2);
        extra(7, kWind);
        extra(8, kGivesWay, 1, 1);
    } else if (p->number[kWind] >= 0 && p->number[kWaveSize] >= 0) {
        m.sway = own::Sway::Cloth;
        extra(0, kWind);
        extra(1, kWaveSize, 3);
        extra(4, kWaveBeside);
    }
    // The kinds without these numbers have a half in their shaders, but grass is outdoors.
    m.reflectance = number(kReflectance, 0.5f);
    if (look_name == kStencil) {
        m.cut_out = m.cut_by_red = true;   // as in its shaders, the material's flag does not say so
        m.reflectance = 0;
    }
    // The game changes these two in a thing's own material while it is near the line from the camera to the one that the camera looks at, or comes and
    // goes. Solid things get holes, and only when an option says so. Water has no such option, it gets thinner.
    const float whole = std::clamp(number(kWhole, 1), 0.0f, 1.0f), fades_near = std::clamp(number(kFadesNear, 0), 0.0f, 1.0f);
    k.may_fade = !clear_kind(look_name) && (whole < 1 || fades_near > 0);
    k.dotted = k.may_fade && apart(dotted, k.address, k.dots_at);
    k.left = std::clamp(number(kFade, 1), 0.0f, 1.0f);
    if (k.dotted) {
        m.whole = whole;
        m.fades_near = fades_near;
    }
    // The game's rule. It asks for the first number also where the option for the holes is off, and not for what is only near the camera.
    m.no_shapes = whole < 1 || m.sway == own::Sway::Grass || number(kNoShapes, 0) > 0.5f;
    // People have a number of their own. The game sets it in every frame, by the place where they stand.
    m.indoors = number(kIndoors, std::clamp(number(kPersonIndoors, m.sway == own::Sway::Grass ? 0.0f : 0.5f), 0.0f, 1.0f));
    // Walls in one piece, inside and outside: the mesh says it, unless the material is clearly on one side.
    m.indoors_in_mesh = look_name == kWallsInOnePiece && std::abs(m.indoors - 0.5f) < 0.1f;
    // Only leaves have this number. Their shader compares it with a half.
    m.no_corners = number(kCorners, 1) < 0.5f;
    // Of the three thin kinds only plain cloth lets less of the sun through in a shadow. Leaves and cloth with a tint for all of it do not ask.
    m.through = std::clamp(number(kThrough, 0), 0.0f, 1.0f);
    m.through_shaded = p->number[kTintWhole] < 0 && p->number[kCorners] < 0;
    m.casts = p->number[kCorners] >= 0 ? own::Casts::Leaves : m.sway == own::Sway::Grass ? own::Casts::Grass : own::Casts::Nothing;
    if (p->number[kFilm] >= 0 && number(kFilm, 0) > 0) {
        m.thin_film = true;
        m.pattern = handle(kFilmNoise);
        constexpr NumberRole numbers[] = {kFilm, kFilmFade, kFilmWaves, kFilmThick, kFilmLess, kFilmRed, kFilmGreen, kFilmBlue,
                                          kNoise, kNoiseFactor, kNoiseMore, kNoiseRepeat, kNoiseShift};
        for (uint32_t i = 0; i < std::size(numbers); ++i) extra(i, numbers[i]);
    }
    if (p->texture[kGroundColor] >= 0 && (m.ground.color = handle(kGroundColor))) {
        m.ground.height = handle(kGroundHeight);
        if (m.sway != own::Sway::Grass) m.ground.normal = handle(kGroundNormal);   // grass keeps its own
        m.ground.rate[0] = number(kGroundRate, 0);
        m.ground.rate[1] = number(kGroundRateNormal, 0);
        for (uint32_t i = 0; i < 2; ++i) {
            m.ground.size[i] = number(kGroundSize, 0, i);
            m.ground.middle[i] = number(kGroundMiddle, 0, i);
        }
        k.has_ground = m.ground.size[0] != 0 && m.ground.size[1] != 0;
        k.on_ground = k.has_ground && apart(stands_on_ground, k.address, k.ground_at);
        if (!k.on_ground) m.ground = {};
    }
    // The strength is a power of two or a hundredth of an amount, times a colour's fourth number. Zero for nearly every material.
    // The scene is pi times as bright as the game's, which divides a surface's colour by pi before it lights it. An amount of light has to follow.
    constexpr float kPi = 3.14159265f;
    const float unit = number(kGlowUnit, 0) == 0 ? std::exp2(number(kGlowStops, 0)) : number(kGlowAmount, 0) * 0.01f * kPi;
    const float strength = number(kGlow, 0, 3) * unit;
    // Stops are of the picture as it is shown. All of the map's kinds that have the two units mean that by them.
    m.glow_as_shown = p->number[kGlowUnit] >= 0 && number(kGlowUnit, 0) == 0 && number(kGlow, 0, 3) > 0;
    if (p->number[kGlowSecond] >= 0) {     // two colours that a moving pattern mixes. The fourth number is the pattern's
        if (unit > 0 && std::isfinite(unit)) {
            m.pattern = handle(kPattern);
            m.glow_mask = handle(kGlowMask);
            for (uint32_t i = 0; i < 3; ++i) {
                m.glow[i] = number(kGlow, 0, i) * unit;
                m.extra[i] = number(kGlowSecond, 0, i) * unit;
            }
            m.extra[3] = m.glow_mask ? number(kGlow, 0, 3) : 0;
            // This kind repeats twice by its first numbers: once for each corner, and once more where it reads its pictures.
            float* const once = m.layers[0].uv_scale;
            m.extra[4] = once[0] * number(kScaleU1, 1);
            m.extra[5] = once[1] * number(kScaleV1, 1);
            for (int i = 0; i < 2; ++i) once[i] *= once[i];
            extra(6, kPatternSpeed);
        }
    } else if (strength > 0 && std::isfinite(strength)) {
        m.glow_mask = handle(kGlowMask);
        for (uint32_t i = 0; i < 3 && (m.glow_mask || p->texture[kGlowMask] < 0); ++i) m.glow[i] = number(kGlow, 0, i) * strength;
        m.glow_albedo = number(kGlowAlbedo, 0);
    }
    // The ramp distinguishes character definitions from ordinary bending scenery. The hair and eye
    // definitions have no base colour texture. Their colour comes from the material's numbers.
    k.colors.two_sided = m.two_sided;
    k.colors.signature = p->signature;
    using Kind = own::CharacterColors::Kind;
    using Feature = own::CharacterColors::Feature;
    k.person = p->texture[kRamp] >= 0 && p->number[kTint] >= 0;
    if (k.person) {
        k.program = apart(look_program, k.address, k.person_at);   // before the options: when they change meanwhile the next frame reads them again
        own::CharacterColors& c = k.colors;
        const auto rgb = [&](float* dst, NumberRole role) {
            for (uint32_t i = 0; i < 3; ++i) dst[i] = number(role, 1, i);
        };
        // Every kind of person has the numbers of a glow, but only the programs of cloth read them, below. A few heads have an amount left in them.
        std::fill_n(m.glow, 3, 0.0f);
        rgb(c.tint, kTint);
        if (p->number[kHead] >= 0) {
            rgb(c.head, kHead);
            c.head[3] = 1;
        }
        c.crowd = p->crowd;
        // The crowd programs declare BlinkingRatio but never read it.
        if (!p->crowd) c.flash = number(kFlash, 1);
        c.special = apart(special_figure, k.address, k.person_at);
        c.root_y = number(kRootY, 0);
        c.rim[0] = number(kRimPattern, 0);
        c.rim[1] = number(kRimOverride, 0);
        c.rim[2] = number(kActed, 0);
        c.rim_scale = number(kRimScale, 1);
        c.rim[3] = number(kRimBlend, 0) * c.rim_scale;
        // People change their level of detail at once, in the game too.
        c.coverage = number(kCoverage, 1);
        if (number(kDissolve, 0) > 0) {
            c.features |= Feature::Dissolve;
            c.dissolve[0] = number(kDissolve, 0);
            c.dissolve[1] = number(kTiling, 1);
            c.dissolve[2] = number(kTiling, 1, 1);
            c.radial = number(kRadial, 0);
            c.dissolve[3] = number(kFalloff, 0.1f);
            rgb(c.edge, kEdgeColor);
            c.edge[3] = number(kEdgeWidth, 1);
            rgb(c.sphere, kCenter);
            c.sphere[3] = number(kRadius, 0);
        }
        if (p->texture[kDye] >= 0 && p->number[kFaceA] >= 0) {
            c.features |= Feature::BodyArt;
            c.markings = handle(kDye);
            rgb(c.dyes[0], kDyeR);
            rgb(c.dyes[1], kDyeG);
            rgb(c.dyes[2], kDyeB);
        }
        // Scars and tattoos. One kind of skin has them only while an option of its passes is on, two others always. The face without them has the
        // same names, but its program reads none of them.
        const bool switched = p->texture[kScar] >= 0 && apart(scarred, k.address, k.person_at);
        if (switched || look_name == 0xca6040564ef023c5 || look_name == 0x10d14fcfcfe94409) {
            c.scar = handle(switched ? kScar : kScarBoth);
            c.scar_normal = switched ? handle(kScarNormal) : 0;
            if (switched && !c.scar_normal) c.scar = 0;     // the mask alone would be taken for a picture that holds both
            c.tattoo = handle(switched ? kTattoo : kTattooAlways);
            rgb(c.scar_color, kScarColor);
            rgb(c.tattoo_color, kTattooColor);
        }
        for (uint32_t i = 0; i < 3; ++i) c.outline[i] = number(kOutlineColor, 0, i);
        c.outline[3] = number(kOutlineAmount, c.outline[3]);
        c.outline_width = number(kOutlineWidth, 1);
        if (p->texture[kHair] >= 0) {
            c.kind = Kind::Hair;
            k.character_color = m.layers[0].surface;
            c.mask = handle(kHair);
            c.detail[3] = c.rim[3];
            rgb(c.colors[0], kDyeR);
            rgb(c.colors[1], kDyeG);
            c.colors[0][3] = number(kTipStrength, 0);
            c.colors[1][3] = number(kRootStrength, 0);
            rgb(c.colors[2], kHighlight);
            c.colors[2][3] = number(kHighlightStops, 0);
            rgb(c.detail, kShadeTint);
            const float share = p->matted ? std::clamp(number(kGrainShare, 0), 0.0f, 1.0f) : 0;
            const float grains = 100 * std::exp2(number(kGrainSize, 0));
            if (share > 0 && std::isfinite(grains)) {
                c.hair_noise[0] = grains;
                c.hair_noise[1] = share;
            }
        } else if (p->texture[kEye] >= 0) {
            c.kind = Kind::Eye;
            if (p->texture[kEyeDetail] >= 0) {
                c.features |= Feature::ExtraEye;
                c.eye_detail = handle(kEyeDetail);
            }
            const float alpha = number(kEyeGlowAlpha, 0);
            if (alpha > 0) {
                const float power = alpha * std::exp2(number(kEyeGlow, 0) - 3);
                if (std::isfinite(power)) c.eye_glow = power;
            }
            k.character_color = handle(kEye);
            c.mask = handle(kIris);
            rgb(c.colors[0], kIrisColor);
            rgb(c.colors[1], kEyeWhite);
            c.colors[0][3] = number(kIrisColor, 1, 3);
            for (uint32_t i = 0; i < 2; ++i) {
                c.detail[i] = number(kRightGaze, 0, i);
                c.detail[i + 2] = number(kLeftGaze, 0, i);
            }
            c.colors[2][0] = number(kGaze, 0);
            c.colors[2][1] = number(kGaze, 0, 1);
            c.colors[2][2] = number(kEyeScale, 1);
            c.colors[2][3] = number(kPupilScale, 1);
        } else if (p->texture[kBrow] >= 0) {
            c.kind = Kind::Face;
            c.mask = m.layers[0].surface;
            c.feature_ramp = handle(kBrow);
            rgb(c.detail, kShadeTint);
            rgb(c.colors[0], kFaceA);
            rgb(c.colors[1], kFaceB);
            c.colors[0][3] = number(kAmountA, 0);
            c.colors[1][3] = number(kAmountB, 0);
        } else if (p->number[kDissolve] >= 0 || (p->texture[kDye] >= 0 && p->number[kFaceA] < 0)) {
            // The undyed and emissive variants have the same surface and dissolve controls.
            c.kind = Kind::Cloth;
            c.features |= Feature::VolumeRamp;
            c.volume = handle(kRamp);
            // The game keeps this number up to date with the distance, and at zero where nothing gets such lines.
            const float line = 2.2f * number(kLine, 0);
            if (line > 0 && std::isfinite(line)) c.line = line;
            if (const float turn = number(kThreads, 90) * 0.017453293f; std::isfinite(turn)) {
                c.threads[0] = 0.9f * std::cos(turn);
                c.threads[1] = 0.9f * std::sin(turn);
            }
            c.denser[0] = number(kDenserEdge, 0);
            c.denser[1] = number(kDenserShine, 0);
            if (!p->crowd && p->number[kWeaveLow] >= 0) {   // the crowd has the numbers too, but no shader of it reads them
                c.features |= Feature::Woven;
                c.weave[0] = number(kWeaveLow, 0);
                c.weave[1] = number(kWeaveHigh, 1);
            }
            if (!p->crowd && p->texture[kEmission] >= 0 && number(kGlow, 0, 3) > 0) {
                m.glow_mask = handle(kEmission);
                c.pulse[0] = number(kPulse, 0);
                c.pulse[1] = number(kLow, 0);
                c.pulse[2] = number(kGlowAmount, 0);
                c.pulse[3] = number(kPeriod, 0);
                const float power = number(kGlow, 0, 3) * std::exp2(number(kGlowAmount, 0) - 3);
                for (uint32_t i = 0; i < 3; ++i)
                    m.glow[i] = m.glow_mask && std::isfinite(power) ? number(kGlow, 0, i) * power : 0;
            }
            c.mask = handle(kDye);
            rgb(c.colors[0], kDyeR);
            rgb(c.colors[1], kDyeG);
            rgb(c.colors[2], kDyeB);
        } else if (p->number[kRampRow] >= 0) {
            c.kind = Kind::Skin;
            rgb(c.colors[1], kFaceB);
            c.colors[1][3] = number(kAmountB, 0);
        } else if (p->number[kShadeTint] >= 0 && p->texture[kMulti] >= 0) {
            c.kind = Kind::Brow;
            c.mask = m.layers[0].surface;
            rgb(c.detail, kShadeTint);
        } else c.kind = Kind::Unknown;
        if ((c.kind == Kind::Skin || c.kind == Kind::Cloth) && c.head[3] > 0) {
            c.detail[0] = number(kFootPair, 0);
            c.detail[1] = number(kFootPair, 0, 1) - c.detail[0];
            if (c.detail[1] > 0) c.detail[2] = number(kFootAmount, 0);
        }
        // The crowd's programs for these four have no acted grey. Those for its faces, hair and see-through cloth do.
        c.keeps_color = p->crowd && (c.kind == Kind::Skin || c.kind == Kind::Cloth || c.kind == Kind::Eye || c.kind == Kind::Brow);
        // Clothing has a volume ramp. The other character ramps are ordinary 2D textures.
        if (c.kind == Kind::Eye) c.feature_ramp = handle(kRamp);
        else if (c.kind != Kind::Cloth) c.ramp = handle(kRamp);
        if (c.kind == Kind::Skin || c.kind == Kind::Face) c.colors[2][3] = number(kRampRow, 0);
        if ((c.kind == Kind::Eye && (!c.mask || !c.feature_ramp)) || (c.kind == Kind::Face && !c.feature_ramp) ||
            (c.kind != Kind::Cloth && c.kind != Kind::Eye && !c.ramp) ||
            ((c.kind == Kind::Hair || c.kind == Kind::Eye) ? !k.character_color : !m.layers[0].color))
            c.features |= Feature::Missing;
    } else if (p->texture[kRamp] >= 0 || p->texture[kColor0] < 0) k.colors.kind = Kind::Unknown;
    else if (!m.layers[0].color) k.colors.features |= Feature::Missing;
    if (const ClearKind* kind = clear_kind(look_name)) {
        own::ClearLook& c = k.clear = {};
        c.kind = kind->kind;
        c.far_fog = kind->far_fog;
        const auto fill = [&](float* to, uint32_t count, NumberRole role) {
            for (uint32_t i = 0; i < count; ++i) to[i] = number(role, to[i], i);
        };
        const auto curve = [&](float (&to)[3], NumberRole rate, NumberRole look) {
            to[0] = number(rate, 0);
            fill(to + 1, 2, look);
        };
        if (c.kind < own::ClearLook::Kind::Fog) {
            fill(c.shallow, 4, kTint);
            fill(c.deep, 4, kDeep);
            c.waves = m.layers[0].normal;
            c.current = handle(kCurrent);
            c.bump = m.layers[0].normal_scale;
            constexpr NumberRole repeats[3][2] = {{kScaleU0, kScaleV0}, {kScaleU1, kScaleV1}, {kScaleU2, kScaleV2}};
            for (int i = 0; i < 3; ++i)
                for (int j = 0; j < 2; ++j) c.repeat[i][j] = number(repeats[i][j], 1);
            c.speed[0] = number(kDrift, 0);
            c.speed[1] = number(kSpeed1, 0);
            c.speed[2] = number(kSpeed2, 0);
            fill(c.way[0], 2, kWay1);
            fill(c.way[1], 2, kWay2);
            c.share[0] = number(kShare1, 0);
            c.share[1] = number(kShare2, 0);
            c.bend = number(kBend, 0);
            c.turns = number(kTurns, 1);
            c.smoothness = number(kSmoothness, 1);
            c.specular = number(kSpecular, 0.5f);
            c.indoors = m.indoors;
            c.whole = whole;
            c.fades_near = fades_near;
            curve(c.depth, kDepthRate, kDepthLook);
            curve(c.shore, kShoreRate, kShoreLook);
            c.refraction = number(kRefraction, 0);
            c.behind = number(kRefractionMix, 0);
            c.shore_more = number(kRefractionMix, 0, 1);
            c.replaces = k.object.blend == 0;
            c.people = std::clamp(number(kPeopleIn, 1), 0.0f, 100.0f);
            fill(c.glint, 2, kGlint);
            c.sheen = kind->more;          // the look without it does not read the next four
            if (c.sheen) {
                c.sky_mirror = number(kSkyMirror, 1);
                c.even_day = number(kEvenDay, 0);
                c.least_day = number(kLeastDay, 0);
                c.shore_fade = number(kShoreFade, 0);
            }
            c.least_sun = number(kLeastSun, 0);
            c.shore_glint = number(kShoreGlint, 0);
            c.patterns[0] = handle(kLights0);
            c.patterns[1] = handle(kLights1);
            c.pattern = number(kLights, 0);
            c.pattern_lost = number(kLightsLost, 0);
            c.pattern_level = number(kLightsLevel, 0);
            fill(c.pattern_from, 2, kLightsFrom);
            c.pattern_repeat[0] = number(kLightsU, 1);
            c.pattern_repeat[1] = number(kLightsV, 1);
        } else if (c.kind == own::ClearLook::Kind::Picture) {
            c.picture = m.layers[0].color;
            // Its number is an exposure value: twice the light for each step, in hundredths. A number that is not one must not flood the picture.
            c.level = 0.01f * std::exp2(std::clamp(number(kPictureLevel, 0), -32.0f, 32.0f));
        } else {
            fill(c.shallow, 4, kFogColor);
            c.fog[0] = std::max(number(kFogReach, 1), 1e-3f);
            c.fog[1] = number(kFogPower, 1);
            c.fog[2] = kind->more ? number(kFogPowerTop, 1) : c.fog[1];
            c.fog[3] = kind->more ? number(kFogChange, 1) : 1;
        }
    }
    k.material = m;
    return r.ok;
}

// True: a material of the solid world that our picture does not show as the game does. Each case is named in the log once.
bool note_look(const Known& k) {
    const uint64_t look = string_hash(k.object.look);
    if (clear_kind(look)) return false;
    const SolidLook* solid = solid_look(look);
    const char* what = !solid ? "is not one that we know: its textures tell how it is drawn" : solid->lacks;
    const bool bare = !k.material.layers[0].color && k.material.sway != own::Sway::Melted;
    if (!what && !bare) return false;
    static std::mutex mutex;
    static std::unordered_set<uint64_t> named;
    const uint64_t definition = own_material_kind(k.address).definition;
    const std::lock_guard lock(mutex);
    if (named.size() >= 128 || !named.insert((look ^ definition * 0x9e3779b97f4a7c15) + bare).second) return true;
    const auto l = static_cast<unsigned long long>(look), d = static_cast<unsigned long long>(definition);
    if (bare) NXLOG_W(kTag, "material look 0x%016llx of 0x%016llx has no colour texture (%s): it gets a plain colour", l, d,
                      k.places->texture[kColor0] < 0 && k.places->texture[kColorMap] < 0 ? "its kind has none that we know" : "it is not set");
    if (what) NXLOG_W(kTag, "material look 0x%016llx of 0x%016llx %s%s", l, d, solid ? "is drawn without " : "", what);
    return true;
}

// Brings a material up to date with the game. False: it cannot be read. A read can also end in the middle and never come back here
// (own_read::guarded), so `read` is false while the material changes, and both it and `checked` are set last.
bool Materials::refresh(Known& k) {
    if (!unchanged(k)) {
        k.read = false;
        Reader r;
        k.read = load(r, k);
    }
    k.checked = frame_;
    return k.read;
}

// A material that is wanted cannot be read.
void note_failure(const Known& k) {
    static std::atomic<uint32_t> failed{0};
    if (const uint32_t n = ++failed; n <= 4 || n % 10000 == 0) {
        const MaterialKind kind = own_material_kind(k.address);
        NXLOG_W(kTag, "a material could not be read (%u times): %s, look 0x%016llx of 0x%016llx. It gets a plain colour", n, k.failed,
                static_cast<unsigned long long>(kind.look), static_cast<unsigned long long>(kind.definition));
    }
}

// Scenes ask for nearly the same materials in nearly the same order, so what the last frame asked for at this place and further on is on its way when this one
// comes to it. Nothing is read of it before it is asked for: the game may have given back what this scene does not use. A pointer that is wrong by now only
// wastes its own request.
void Materials::ahead(size_t place) {
    const auto ask = [](Addr at, Addr end) {
        for (Addr a = at & ~Addr{63}; a < end; a += 64) _mm_prefetch(reinterpret_cast<const char*>(a), _MM_HINT_T0);   // never faults
    };
    if (place < last_.size()) {
        const Known& k = known_[last_[place]];
        ask(reinterpret_cast<Addr>(&k), reinterpret_cast<Addr>(&k) + offsetof(Known, material));
    }
    if (place < kFar - kNear || place - (kFar - kNear) >= last_.size()) return;
    const Known& k = known_[last_[place - (kFar - kNear)]];
    if (!k.read) return;
    ask(k.address + 8, k.address + 120);
    ask(k.address + 352, k.address + 409);
    if (k.object.cull != 2) ask(k.object.resource + 56, k.object.resource + 72);
    if (k.person) {
        ask(k.address + 264, k.address + 280);
        ask(k.person_at.slot, k.person_at.slot + sizeof(Slot));
        ask(k.person_at.object + 136, k.person_at.object + 144);
    }
    ask(k.object.numbers, k.object.numbers_end);
    ask(k.object.textures, k.object.textures_end);
    ask(k.object.samplers, k.object.samplers_end);
    ask(reinterpret_cast<Addr>(k.source.data()), reinterpret_cast<Addr>(k.source.data() + k.source.size()));
    for (uint32_t n = 0; n < k.picture_count; ++n) ask(k.pictures[n].first, k.pictures[n].first + 1);
}

void Materials::begin() {
    const auto start = Clock::now();
    ++frame_;
    partly_ = 0;
    lists_ = {};
    if (known_.size() >= kMaxKnown || places_.size() >= kMaxKnown) {
        known_.clear();
        places_.clear();
        table_.clear();
        now_.clear();
    }
    std::swap(last_, now_);
    now_.clear();
    for (size_t i = 0; i < kFar; ++i) ahead(i);
    ns_ += ns_since(start);
}

Known& Materials::known(Addr address) {
    if (table_.empty()) table_.assign(size_t{kMaxKnown} * 4, {0, 0});
    const size_t mask = table_.size() - 1;
    size_t i = (address >> 4) * 0x9e3779b97f4a7c15ull >> 40 & mask;
    while (table_[i].first && table_[i].first != address) i = (i + 1) & mask;
    if (!table_[i].first) {
        known_.emplace_back().address = address;                                 // first: there may be no memory for it, and the table would keep a wrong number
        table_[i] = {address, static_cast<uint32_t>(known_.size() - 1)};
    }
    Known& k = known_[table_[i].second];
    if (k.asked != frame_) {
        ahead(now_.size() + kFar);
        now_.push_back(table_[i].second);
        k.asked = frame_;
    }
    return k;
}

uint32_t Materials::add(Addr address, std::vector<own::Material>& out, std::vector<own::CharacterColors>* colors) {
    uint32_t list = 0;
    while (list < kLists && lists_[list] && lists_[list] != &out) ++list;
    if (!address || list == kLists || known_.size() >= 2 * kMaxKnown) return own::kNoMaterial;   // far above any scene
    lists_[list] = &out;
    Known& k = known(address);
    if (k.listed[list] == frame_) return k.index[list];
    if (k.checked != frame_) {
        const auto start = Clock::now();
        refresh(k);
        ns_ += ns_since(start);
    }
    k.listed[list] = frame_;
    k.index[list] = k.read ? static_cast<uint32_t>(out.size()) : own::kNoMaterial;
    if (!k.read) note_failure(k);
    if (k.read) {
        if (!colors && !k.noted) {
            k.noted = true;
            k.partly = note_look(k);
        }
        partly_ += !colors && k.partly;
        out.push_back(k.material);
        if (colors) {
            colors->push_back(k.colors);
            if (k.character_color) out.back().layers[0].color = k.character_color;
        }
    }
    return k.index[list];
}

// For a material that this frame added. False: we do not know how it is drawn.
bool Materials::clear_look(Addr address, own::ClearLook& out) {
    Known& k = known(address);
    if (!k.read || k.checked != frame_ || !clear_kind(string_hash(k.object.look))) return false;
    out = k.clear;
    if (out.kind == own::ClearLook::Kind::BentWater && !apart(shows_ground, address, k.bends_at)) out.kind = own::ClearLook::Kind::Water;
    if (out.kind == own::ClearLook::Kind::Water || out.kind == own::ClearLook::Kind::BentWater) {
        // The game's depth pass leaves water out where it has less than a hundredth of its colour. One that stays as clear as at the shore, however deep it
        // is, does so everywhere. For all others that is a line at the shore, where the cover ends as well.
        const bool clear = out.shallow[3] < 0.01f && out.depth[0] <= 0;
        out.in_depth = !clear && apart(in_depth, address, k.depth_at);
    }
    return true;
}

// Its colour is the texture's times the tint, 2 to the power of a number as bright. The game writes both numbers each frame, as it fades.
// A visible shape has already loaded this frame's material. Read the
// receiver switch from its saved numbers only when the view has fine maps.
bool Materials::receives_self(Addr address) {
    if (!address || known_.size() >= 2 * kMaxKnown) return false;
    const Known& k = known(address);
    if (k.checked != frame_ || !k.read || !k.places) return false;
    const auto word = k.places->number[kSelfShadow];
    if (word < 0 || uint64_t(word) >= (k.object.numbers_end - k.object.numbers) / 4) return false;
    float enabled;
    std::memcpy(&enabled, k.source.data() + size_t(word) * 4, sizeof enabled);
    return enabled > 0.5f;
}

bool Materials::sheet_look(Addr address, own::LightSheet& to) {
    constexpr uint64_t kShining = 0xa597c6f5b28354ae;
    constexpr uint32_t kBlend = 400, kAdds = 2;
    if (!address || known_.size() >= 2 * kMaxKnown) return false;
    Known& k = known(address);
    if (k.checked != frame_) refresh(k);
    Reader r;
    if (!k.read || string_hash(k.object.look) != kShining || r.get<uint32_t>(address, kBlend) != kAdds || !k.material.layers[0].color) return false;
    const Places& p = *k.places;
    const uint64_t count = (k.object.numbers_end - k.object.numbers) / 4;
    const auto number = [&](NumberRole role, uint32_t component) {
        const uint64_t i = p.number[role] < 0 ? count : static_cast<uint64_t>(p.number[role]) + component;
        float v = std::numeric_limits<float>::quiet_NaN();
        if (i < count) std::memcpy(&v, k.source.data() + i * 4, sizeof v);   // the numbers come first in it
        return v;
    };
    const float strength = std::exp2(number(kGlowAmount, 0));
    for (uint32_t i = 0; i < 4; ++i) {
        to.color[i] = number(kTint, i) * (i < 3 ? strength : 1.0f);
        if (!(std::abs(to.color[i]) < 1e6f)) return false;
    }
    to.picture = k.material.layers[0].color;
    return true;
}

CasterLook Materials::caster(Reader& row, Addr material, int32_t pass) {
    CasterLook look;
    Object o;
    if (!material || !read_object(row, material, o)) return look;
    Reader r;
    look.shaped = o.cut_out || by_pictures(string_hash(o.look)) != own::Sway::None;
    const Places* p = places_of(r, o.definition);
    if (!r.ok || !p) return look;
    look.shaped = look.shaped || p->number[kWind] >= 0;   // cloth and leaves have it
    // For each kind of pass the game says whether the dots of the picture count there. The things of a place that give way to the camera and people who walk keep
    // a whole shadow, all others lose it as they go. The number for what is close to the camera changes nothing here: what the maps are drawn with does not
    // hold the camera's place.
    const int32_t at = p->number[kWhole] >= 0 ? p->number[kWhole] : p->number[kCoverage];
    if (at < 0 || static_cast<uint64_t>(at) >= (o.numbers_end - o.numbers) / 4) return look;
    const float left = r.get<float>(o.numbers, static_cast<Addr>(at) * 4);
    Found found;
    if (r.ok && left < 1 && pass_option(r, material, kDots, found, pass)) look.left = std::max(left, 0.0f);
    return look;
}

// A shadow can ask for a material that nothing in the picture has.
float Materials::left(Addr address) {
    if (!address || known_.size() >= 2 * kMaxKnown) return 1.0f;
    Known& k = known(address);
    if (k.checked != frame_) refresh(k);
    return k.read ? k.left : 1.0f;
}

thread_local Materials t_materials;
}  // namespace

void (*own_texture_seen)(uint64_t handle, Addr texture) = nullptr;
void (*own_wrap_seen)(uint64_t handle, uint8_t across, uint8_t down) = nullptr;

void own_materials_begin() { t_materials.begin(); }
bool own_receives_self(Addr material) { return t_materials.receives_self(material); }

uint32_t own_material(Addr material, std::vector<own::Material>& out, std::vector<own::CharacterColors>* colors) {
    return t_materials.add(material, out, colors);
}
bool own_light_sheet_look(Addr material, own::LightSheet& to) { return t_materials.sheet_look(material, to); }
bool own_clear_look(Addr material, own::ClearLook& out) { return t_materials.clear_look(material, out); }
CasterLook own_caster_look(Reader& r, Addr material, int32_t pass) { return t_materials.caster(r, material, pass); }
float own_material_left(Addr material) { return t_materials.left(material); }
MaterialKind own_material_kind(Addr material) {
    Reader r;
    const auto look = r.get<std::array<uint8_t, 24>>(material, 352);
    const Addr definition = r.ptr(material, 8);
    return {string_hash(look), r.ok ? definition_name(definition) : 0};
}
uint32_t own_materials_unmet() { return g_unmet; }
uint32_t own_materials_partly() { return t_materials.partly(); }
uint64_t own_materials_ns() { return t_materials.take_ns(); }

}  // namespace nxrt::games::ObeliskChamber::own_read
