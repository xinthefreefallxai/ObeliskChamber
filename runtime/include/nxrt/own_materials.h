// SPDX-License-Identifier: GPL-3.0-or-later
// Our own renderer's materials, as plain data (own_scene.h). Shared by the world and the characters.
#pragma once
#include <cstdint>

namespace nxrt::own {

inline constexpr uint32_t kNoMaterial = 0xffffffffu;

// How the layers of a surface are put together.
enum class Blend : uint32_t {
    None,                                 // the first layer only
    Vertex,                               // by the mesh's second uv attribute: x is the second layer's share, y the third's, the first has the rest.
                                          // z counts as a share too but belongs to no layer: it darkens. A sum above 1 is scaled down to 1
    Mask,                                 // by the mask texture at the second uv: x, y and z are the shares of the three layers
    Detail,                               // by the mask texture at the second uv: z fades to the second layer, then w to the third. x adds
                                          // `added`, y is the light that reaches the surface
    Pair,                                 // Detail with two layers. The first one's `surface` has the second one's values in z and w
    Slope,                                // Detail, and the second layer lies on what faces the way of extra[0] to [2]: from extra[3] on
    Terrain,                              // by the mask texture at the uv: x, y and z are the shares of three layers, the fourth has the rest. A colour
                                          // texture's alpha says how rough it is. The uv come from the place in the mesh's own space: extra[0] and
                                          // [1] are the size in x and z, extra[2] and [3] where it begins
    Tint,                                 // one layer. The mask's x is how much `added` tints it; without a mask it does so all over
};
inline constexpr int kMaxLayers = 4;

// What casts short shadows close to where things touch. In the game only leaves and grass do.
enum class Casts : uint32_t { Nothing, Leaves, Grass };

// What moves a surface: the wind, or pictures that hold a whole animation. The numbers are in Material::extra.
// Wind: the mesh's second uv attribute says in x how loose it hangs.
// Pictures: each row is one moment, each column a vertex or a piece of the mesh, and the second uv attribute says which. layers[1].color has the places,
// [2].color the turns and [3].color colours, 0: white. extra: the present row, as an addition to the uv's y; what the places' 0 is, and the
// step from there to 1; Melted: how much the finer half of a number in the lookup picture counts; from [4] on a colour for all of it, and from
// [8] on for Melted how metallic it is and how rough.
enum class Sway : uint32_t {
    None,
    Cloth,                                // strength, how far along the normal, how far along the wind, waves in a metre; how far beside a vertex its
                                          // normal is taken from (0: it stays)
    Leaf,                                 // the height where it begins, delay with the height, speed, lean; the flutter's speed, its share across and
                                          // up, strength; how far people push it aside
    Grass,                                // the colour and speed of its waves; how far it leans, a constant lean, the speed of the gusts that colour
                                          // it, how close they are; how wide, 1: turned round, the distances where it begins and ends to change its
                                          // size; the size it has then; 1: it is a card that turns to the camera; how far from
                                          // the camera nothing of it is left, and where all of it is
    Soft,                                 // pictures: each vertex moves away from its place in the mesh
    Pieces,                               // each piece moves and turns as a whole, round Geometry::pivot
    Melted,                               // the mesh has no places. layers[1].normal says where in the pictures each vertex's are. No textures
};
inline constexpr bool by_pictures(Sway s) { return s >= Sway::Soft; }

// Which texture object a handle meant when the scene was read: the game can give its number to another one before the picture is drawn.
// host: the address of the runtime's object. The tag is only compared, and never 0.
inline constexpr uint32_t texture_tag(uint64_t host) { const auto t = static_cast<uint32_t>(host >> 4); return t ? t : 1; }

// Textures are given as the game's texture handles, with texture_tag in the upper 32 bits (0: none). A colour texture's view decodes sRGB.
struct MaterialLayer {
    uint64_t color = 0;
    float uv_scale[2] = {1, 1};
    uint64_t normal = 0;                  // x and y of the normal in tangent space, 0 to 1 for -1 to 1
    float normal_scale = 1;               // of its x and y
    uint64_t surface = 0;                 // x: how metallic, y: how smooth
    bool operator==(const MaterialLayer&) const = default;
};

// The look that a surface takes from the ground near it: three textures of the place seen from above.
struct Ground {
    uint64_t color = 0, normal = 0;       // color 0: it does not. The normal is in the world, 0 to 1 for -1 to 1
    uint64_t height = 0;                  // x: of the ground in the world
    float size[2] = {1, 1}, middle[2] = {};   // of the place, in the world's x and z
    float rate[2] = {};                   // how fast the colour and the normal end with the height above the ground, per metre
    bool operator==(const Ground&) const = default;
};

// What a surface looks like.
struct Material {
    uint32_t id = 0;                      // stable while the material lives
    Blend blend = Blend::None;
    bool cut_out = false;                 // nothing where the first layer's alpha is below one half
    bool cut_by_red = false;              // with cut_out: where its red is
    MaterialLayer layers[kMaxLayers];
    uint32_t tiled = 0;                   // a bit for each layer that must not show its repeats: its texture is moved about, corner by corner of a net
    float tiling[2] = {1, 1};             // the net has two corners in one of these
    uint64_t mask = 0;
    bool mask_at_uv = false;              // it lies at the uv, not at the second uv
    float added[3] = {};                  // Blend::Detail, Pair, Slope and Tint: linear colour
    float occlusion_power = 1;            // Blend::Detail, Pair and Slope, like the next four
    bool two_sided = true;                // false: only front faces are drawn, which run counter-clockwise
    bool back_turns = true;               // seen from the back, the normal points the other way. Not so for leaves lit as one round crown
    bool back_turns_z = false;            // with back_turns: only the world's z of the mesh's normal does
    float surface_scale[2] = {1, 1};      // not Pair, but Tint: the first layer's `surface` is the only one and repeats by this instead of uv_scale
    uint64_t detail_normal = 0;           // bumps on top of the layers', at the second uv
    float detail_normal_scale = 1;
    float glow[3] = {};                   // light of its own, linear colour with the strength in it
    bool glow_as_shown = false;           // it is what the exposed scene shows, however bright that is around it: a lamp is as bright by day as by night.
                                          // 1 is own::kGlowShown there, before the exposure's own curve
    uint64_t glow_mask = 0;               // x: where it glows, 0: all over. At the uv, or at the second uv for Blend::Mask, Detail, Pair, Slope and
                                          // Tint. Blend::None repeats it like its colour, but not on a thin film
    float glow_albedo = 0;                // 0 to 1: how much the surface's colour tints the glow
    uint64_t pattern = 0;                 // x: a pattern that climbs the surface and mixes the glow with a second one: extra[0] to [2], [3] is the
                                          // pattern's strength, [4] and [5] its repeats, [6] its speed
    bool thin_film = false;               // colours that change with the angle it is seen from, like oil on water. `pattern` is then the noise in them,
                                          // extra: how much, power of its fading where the colours are pale, distance of the colours' waves, thickness;
                                          // what is taken off the thickness, red, green, blue; the noise's share, factor, addition, repeats; how far
                                          // it moves with the angle
    Ground ground;
    float reflectance = 0;                // of what is not metal: it mirrors 0.16 times the square of this straight on
    float indoors = 0.5f;                 // 0 to 1: Surroundings::Box::weight
    bool indoors_in_mesh = false;         // the mesh's second uv attribute has it in x instead, for buildings in one piece
    bool no_corners = false;              // corners and gaps do not get darker on it, for thin leaves
    Casts casts = Casts::Nothing;
    bool no_shapes = false;               // people behind it do not show through it as coloured shapes
    float through = 0;                    // 0 to 1: how much of the sun comes through it, for cloth and leaves. The mesh's second uv attribute has in y how thin
                                          // it is there
    bool through_shaded = true;           // a shadow takes some of that, as with plain cloth
    float whole = 1;                      // of the surface is there. Below 1 it goes in a pattern of dots, all of it at 0
    float fades_near = 0;                 // 0 to 1: how much it does so close to the camera (Scene::near_fade)
    Sway sway = Sway::None;
    bool deep = false;                    // the first layer has real depth: z of its surface texture is a height, 1 at the top, and it is seen where the way of the
                                          // eye goes into it. extra: how deep it is, in its uv; what is added to the height; how many steps the
                                          // game takes, looking straight on and along the surface
    float extra[16] = {};                 // what only one kind has: Blend::Slope, Blend::Terrain, `pattern`, `thin_film`, `deep` and each Sway. None has two
    bool operator==(const Material&) const = default;
};

// What a see-through surface of the world has besides its Material.
struct ClearLook {
    enum class Kind : uint32_t {
        Water,                            // its colour over the ground
        BentWater,                        // the ground is seen through its waves
        Fog,                              // thicker with the way from the mesh to what lies behind it
        FogBox,                           // in a box: by the height in it, 0 to 1 upwards, at what lies behind it
        Picture,                          // a window onto a picture that fills the screen and stays when the camera turns. It hides what is behind it
    };
    uint32_t material = kNoMaterial;      // in the scene's materials
    Kind kind = Kind::Water;
    float shallow[4] = {0, 0, 0, 1};      // Water: linear colour and its share, in shallow water and in deep. Fog: its colour as it is shown, and at most how much of it
    float deep[4] = {0, 0, 0, 1};
    bool far_fog = false;                 // Fog, FogBox: the scene's fog by distance lies on it too, as far as it is itself away
    float fog[4] = {1, 1, 1, 1};          // reach (Fog only), the power where it is thin and where it is thick, and the power of the change between them
    // Water. Its waves are three copies of one normal map: the first drifts with a current, the others go straight.
    bool in_depth = true;                 // what comes after it finds it in the depth, and not the ground
    uint64_t waves = 0;                   // as MaterialLayer::normal
    uint64_t current = 0;                 // x and y: the way of the current, 0 to 1 for -1 to 1, at the second uv
    float bump = 1;                       // of the waves' x and y
    float repeat[3][2] = {{1, 1}, {1, 1}, {1, 1}};
    float speed[3] = {};                  // in hundredths of the texture's size in a second
    float way[2][2] = {}, share[2] = {};  // of the second and the third
    float bend = 0;                       // how far the current takes the first
    float turns = 1;                      // of the change between its two copies
    float smoothness = 1, specular = 0.5f;
    float indoors = 0.5f;                 // Material::indoors
    float whole = 1, fades_near = 0;      // as in Material, but the water gets clearer and no holes
    float depth[3] = {0, 1, 1};           // how colour goes by the water's thickness: factor, its share where one looks along the surface, power
    float shore[3] = {1, 1, 1};           // the same for how much the ground is covered
    float shore_more = 0;                 // adds to the cover where it changes
    bool replaces = false;                // it is not blended: where it is drawn nothing stays of what was there, but for the ground that it bends itself
    float refraction = 0;                 // how far the waves move what is seen through them, as a share of the picture
    float behind = 0;                     // how much the thickness goes by what is seen there
    float people = 1;                     // a power for how little one sees through it, where people are in it or behind it
    float glint[2] = {1, 1};              // the sun's reflection: strength where one looks straight at the surface, power
    float sky_mirror = 1;                 // of all that it mirrors but the sun
    bool sheen = false;                   // a second mirroring by the smooth surface, sharp at the shore and wide where the ground is covered. The next three
                                          // are only for water that has it
    float even_day = 0;                   // the sun lights the waves with this much contrast, however high it stands
    float least_day = 0;                  // the least of the sun's light on a wave that is turned away from it
    float shore_fade = 0;                 // how much less it mirrors where the ground shows through
    float least_sun = 0;                  // of the sun's light in shadow
    float shore_glint = 0;                // the sun's reflection by the cover, as a power. 0: the same everywhere
    uint64_t patterns[2] = {};            // the light that the waves gather on the ground: two pictures of it, which are added
    float pattern = 0;                    // its strength
    float pattern_lost = 0;               // what the water takes of it
    float pattern_level = 0;              // how much more blurred it is for each unit of depth
    float pattern_from[2] = {0, 1};       // the depth where it begins, and how fast it gets stronger
    float pattern_repeat[2] = {1, 1};
    uint64_t picture = 0;                 // Picture: as MaterialLayer::color
    float level = 1;                      // of its light, in the units of the sun's
    bool operator==(const ClearLook&) const = default;
};

}  // namespace nxrt::own
