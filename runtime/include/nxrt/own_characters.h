// SPDX-License-Identifier: GPL-3.0-or-later
// Our own renderer's characters and other meshes that bend with their bones, as plain data (own_scene.h).
#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#include "nxrt/own_geometry.h"
#include "nxrt/own_materials.h"

namespace nxrt::own {

struct Bone {
    float row[3][4];      // model vertex to world, including the translation
    bool operator==(const Bone&) const = default;
};
static_assert(sizeof(Bone) == 48);

struct Skin {
    Geometry geometry;
    Attribute joints, weights, edge;
    bool operator==(const Skin&) const = default;
};

// One instance in the vertex shader. Several parts of a model can share the same matrices.
struct Pose {
    uint32_t first = 0, count = 0;    // in Characters::bones
    uint32_t influences = 0;          // 0: use the shape's one transform, 1: joint x, 2..4: weighted joints
    uint32_t material = 0;
    bool operator==(const Pose&) const = default;
};
static_assert(sizeof(Pose) == 16);

// Filled only for the view with a silhouette pass. Five sides, with a fill
// and a line for each. RGB is in exposed working units.
struct FigureStyle {
    std::array<std::array<float, 4>, 5> fill{}, line{};
    float strength = 0, scale = 0;
    uint32_t mode = 0;
    bool operator==(const FigureStyle&) const = default;
};

// What of a shape one of its bones moves, as the shape stands before it is bent.
struct BoneBox {
    uint32_t bone = 0;                    // from Pose::first on
    Bounds bounds;
    bool operator==(const BoneBox&) const = default;
};
// Of all its bones, or null. With them the place of a bent shape is known closely (world_box). They follow from its vertices and each thread that reads
// has its own, so two shapes do not differ by them.
struct BoneBoxes {
    std::shared_ptr<const std::vector<BoneBox>> list;
    bool operator==(const BoneBoxes&) const { return true; }
};

struct CharacterMesh {
    Skin skin;
    Pose pose;
    uint32_t material_index = kNoMaterial;
    bool blended = false, outline = false;
    bool depth_first = false;  // blended: the game draws it into the depth before its colour. The others write none
    uint8_t figure = 0;        // side in the mask. Bit 6 selects a marked figure on the world map
    uint8_t visible_side = 0;
    bool mask_only = false;
    uint32_t figure_order = 0;
    uint8_t weight_location = 0;   // excludes a collision with the outline attribute
    float depth = 0;       // reversed depth, for blended parts
    uint64_t id = 0;       // of what its matrices belong to: the same in every frame. 0: not known
    Bounds bounds;
    BoneBoxes bone_boxes;
    uint32_t person = 0;     // one plus the slot this part casts into, zero for no map
    uint8_t receiver = 0;    // a material can receive without casting and vice versa
    bool fine_only = false;  // hidden stand-in, absent from colour and sun
    uint8_t sun_maps = 0;      // nonzero only on shapes supplied for the sun. One bit per game list, independent of our maps
    uint8_t lamp_maps = 0;     // likewise for the lamps: one bit per entry of Characters::lamps
    bool stand_in() const { return sun_maps || lamp_maps; }   // casts shadows, never seen itself
    bool scenery = false;   // animated world surface, rendered with bones but uses the world maps
    uint32_t dots = 0;      // of scenery that changes its level of detail, as in Draw. Of a shape for the sun: shadow_dots
    float height_scale = 1; // length of the vertical axis of this shape, independent of the shared material
    float line = 0;         // width of the lines inside clothes (own_lines.cpp) in 1/1080 of the picture's height, before the vertices' own share. 0: none
    bool operator==(const CharacterMesh&) const = default;
};

// Per material, alongside the common surface. Colours and mask weights are linear.
struct CharacterColors {
    enum class Kind : uint32_t { Plain, Skin, Cloth, Face, Hair, Eye, Brow, Unknown };
    Kind kind = Kind::Plain;
    uint32_t signature = 0;    // order-independent hash of the definition's texture roles, for diagnostics
    enum Feature : uint32_t { ExtraEye = 1, BodyArt = 2, Dissolve = 4, Missing = 8, VolumeRamp = 16, Woven = 32 };
    uint32_t features = 0;
    uint64_t volume = 0, markings = 0, eye_detail = 0;
    float dyes[3][3] = {};
    uint64_t scar = 0, scar_normal = 0, tattoo = 0;   // without scar_normal the scar's picture holds its normal in rg, its share and depth in ba
    float scar_color[3] = {}, tattoo_color[3] = {};
    float flash = 1, eye_glow = 0;
    uint32_t special = 0;       // 1: a violet glow toward the edges, 2: the whole figure is made of blue light, 3: a pale blue glow
    float weave[2] = {};        // of woven cloth: how much of its colour is left at the darkest and the brightest of Characters::cloth_grain
    float threads[2] = {};      // of cloth: the way of its threads along the two axes of its mesh, times how far its highlight is laid across them
    bool crowd = false;         // a crowd's: its cloth has another highlight, and its solid parts keep the ordinary light on land that has its own (LandLight)
    float denser[2] = {};       // of see-through cloth: how much less it lets through toward its edge, and where it mirrors a bright place
    float hair_noise[2] = {};   // of matted hair: grains per metre and how far they darken it
    float head[4] = {};        // head joint in world space, w = present
    float rim_scale = 1;      // width of the edge lit by the sky and sun
    float rim[4] = {};          // pattern, game override, acted blend, amount
    bool keeps_color = false;   // solid parts whose colour stays when their unit has acted: skin, cloth, eyes and brows of a crowd
    float pulse[4] = {};        // depth, low and high stops, period
    float dissolve[4] = {};     // threshold, horizontal and vertical noise tiling, radial falloff
    float radial = 0;          // blend from even to radial dissolve, independent of the range
    float edge[4] = {};         // linear colour and width
    float sphere[4] = {};       // centre and radius
    float root_y = 0;
    float coverage = 1;         // object and LOD fades
    float tint[3] = {1, 1, 1};
    uint64_t mask = 0, ramp = 0, feature_ramp = 0;
    float detail[4] = {};       // eye offsets, face/hair tint, or height at the feet, range and strength
    bool two_sided = true;
    float outline_width = 1;
    float line = 0;             // CharacterMesh::line of all that has this material
    float outline[4] = {0, 0, 0, 0.8f};       // colour and mix amount
    float colors[3][4] = {};    // dyes, face tints with their strengths, or eye colours and offsets
    bool operator==(const CharacterColors&) const = default;
};

// One per view, packed as vec4 rows ahead of the material extras. With no
// settings use the scene's lighting (also for synthetic scenes).
struct CharacterLight {
    using Row = std::array<float, 4>;
    Row main{};              // direction towards the sun, no lower than the scene allows. 1: skin and cloth take the sun where it stands
    Row key{};               // alternate direction, forced outside
    Row key_color{};         // tinted gain (mode 1) or absolute light (2), mode
    Row scales{};            // main intensity without the sun's weight, saturation, ambient saturation, bounce
    Row actor{};             // light following the camera, mode
    Row offset{0, 0, 0, 1};  // actor direction offset, paper white, the sun's weight, which dims it on all but faces
    Row rim{};               // strength, range, front share, offset
    Row near_color{};        // colour and share in shadow
    Row far_color{};
    Row distance{};          // near, inverse range, power, metal limit
    Row shade{};             // area, softness, enabled, settings valid
    Row lamps{};             // behind-face weight, transition start and width, limit
    bool operator==(const CharacterLight&) const = default;
};
static_assert(sizeof(CharacterLight) == 12 * 16);

// A lamp that throws shadows of the people near it, as the game has picked it for this view. It is found among the view's lights by its place and reach.
inline constexpr uint32_t kMaxLampShadows = 8;
struct LampShadow {
    float position[3] = {}, reach = 0;
    bool spot = false;
    bool operator==(const LampShadow&) const = default;
};
struct LampFilter {                       // how soft their edges are
    bool turned = false;                  // points that turn from pixel to pixel, else the eight corners of a texel
    uint32_t points = 8;                  // 8 or 16 where they turn
    float radius = 3;                     // in texels
    bool operator==(const LampFilter&) const = default;
};

struct Characters {
    std::vector<LampShadow> lamps;        // only those with somebody near. At most kMaxLampShadows
    LampFilter lamp_filter;
    uint32_t lamp_shapes = 0;             // of the meshes: simple shapes that only lamps have
    CharacterLight light;
    bool actor_pass = false, sun_lists = false;     // even an empty set replaces the camera's character casters
    bool sun_unreadable = false;
    uint32_t first_sun_color = UINT32_MAX;
    uint32_t fine_shapes = 0, multiple_levels = 0;
    uint32_t sun_rows[5] = {};
    uint32_t sun_shapes = 0, without_shape = 0;
    uint32_t missing_example = 0;
    std::vector<Material> materials;
    std::vector<CharacterColors> colors;
    std::vector<CharacterMesh> meshes;
    std::vector<Bone> bones;
    FigureStyle figures;
    uint32_t mask_shapes = 0, mask_rows = 0;
    // The reader reuses a palette by its source address within this scene only.
    struct Palette { uint32_t first, count; };
    std::unordered_map<uint64_t, Palette> palettes;
    float shadow_strength = 1, sun_weight = 1, time = 0, rim_gain = 0;
    float acted_share = 0;                 // how far units that have acted turn grey in this view: 1 from above, 0 close up
    // Seen from above, outlines lie this much farther away than close up, in metres: lines between parts that nearly touch are hidden then.
    float outlines_back() const { return 0.05f * (acted_share > 0 ? acted_share < 1 ? acted_share : 1.0f : 0.0f); }
    float fading_lines = 1;     // 1: a line inside clothes that is less than two units wide gets fainter, 0: it does not, as from above
    bool has_settings = false;
    enum class LightIssue : uint8_t { None, View, Blocks, Modes, Values, ShadePower };
    LightIssue light_issue = LightIssue::None;
    uint32_t main_mode = 0, actor_mode = 0;
    uint64_t shade_tint = 0;
    uint64_t dissolve_noise = 0;
    uint64_t cloth_grain = 0;    // one picture for all woven cloth
    std::vector<uint64_t> unknown_types;   // unhandled callbacks, once per vtable
    uint32_t objects = 0, unsupported = 0, invalid = 0;   // character pass only, world rows are counted by Scene
    uint32_t in_shadow_lists = 0;         // of the last two: from what is read for the sun's and the lamps' shadows. It need not be in the view
};

}  // namespace nxrt::own
