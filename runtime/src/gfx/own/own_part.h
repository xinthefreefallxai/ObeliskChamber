// SPDX-License-Identifier: GPL-3.0-or-later
// What our own renderer (own_renderer.h) and its parts share. A part draws one kind of thing: the world, the characters, the effects. Each
// lives in files of its own, reads its own piece of the FrameScene and can be switched off by name ([gfx] own_renderer_parts).
//
// Descriptor sets, the same for every pipeline of a part:
//   0  the frame: camera and size (shaders/frame.glsl)
//   1  the textures (own_textures.h)
//   2  the light (own_lighting.h, shaders/lighting.glsl)
//   3  the part's own
// A part makes its pipeline layouts with part_layout and calls bind_shared with one of them at the start of its draw. Layouts with different
// push constants are not compatible: bind again after a change.
#pragma once
#include <volk.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "nxrt/gfx.h"
#include "nxrt/own_color.h"
#include "nxrt/own_scene.h"
#include "own_lookups.h"
#include "own_orders.h"
#include "own_targets.h"
#include "own_vk.h"

namespace nxrt::own {

class Textures;
class Lighting;
class LightCubeMaker;
class Part;
class Beside;
struct LampReach;
struct WorldBox;

inline constexpr uint32_t kSlots = 4;     // more than there are frames in flight (3)
inline constexpr VkFormat kShadowFormat = VK_FORMAT_D16_UNORM;
// What the game draws its marks on: no alpha and nothing below 0, as its own scene. A dark copy of a mark that is laid on with a strength over 1 ends at black
// there; below 0 the ground would shine through what comes over it.
inline constexpr VkFormat kMarksFormat = VK_FORMAT_B10G11R11_UFLOAT_PACK32;
VkFormat marks_format(VkPhysicalDevice card);   // it, or kSceneFormat where the card cannot draw into it, blend there and read it (own_marks.cpp)
extern bool no_small_marks_for_test;      // as on such a card, from the next start on
inline constexpr VkFormat kSceneFormat = VK_FORMAT_R16G16B16A16_SFLOAT, kDepthFormat = VK_FORMAT_D32_SFLOAT;   // the scene's colour is linear

// One of the game's textures with its sampler, in SHADER_READ_ONLY_OPTIMAL. view null: it cannot be read now, for example because it is not
// uploaded yet.
struct Picture {
    VkImageView view = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    uint64_t stamp = 0;                   // tells a new view from an old one that had the same Vulkan handle
    uint64_t content = 0;                 // generation of the texels, including writes in place
    VkImageView volume = VK_NULL_HANDLE;  // only for sampler3D. The 2D table sees a null view for these.
    VkImageView layers = VK_NULL_HANDLE;  // only of a texture with layers, for sampler2DArray. `view` is then its first one
};
// The picture behind a texture handle with its tag (Material in own_materials.h).
using ResolveTexture = Picture (*)(uint64_t handle);

// Why a smoothed picture did not go on from the last one (own_smooth.h).
enum class Restart : uint8_t {
    None,
    First,       // no smoothed picture before it
    Dropped,     // the last one's commands never ran
    Size,        // another size or way up
    Cut,         // the game says so
    Pause,       // pictures without ours came in between
    View,        // the camera this view had last is not the one we drew last
    Away,        // it looks where the last one did not
    Camera,      // a camera that cannot be followed
    Upscaler,    // another upscaler
    Unfinished,  // Renderer::finish did not come for the last one
    Colors,      // the display mode changed, and with it the primaries the scene is reckoned in
    Anew,        // the game has no earlier pictures of this view
    Count
};

struct Stats {
    uint32_t draws = 0;                   // draw calls
    uint32_t instances = 0;               // objects drawn by them
    uint32_t vertex_binds = 0;
    uint32_t see_through = 0;             // of the draws: see-through things of the world
    uint32_t water_rays = 0;              // water meshes drawn into the reflection
    VkExtent2D water_size = {};
    bool water_history = false;
    bool water_motion_reused = false;
    bool water_full_copy = false;
    uint32_t bent = 0;                    // likewise: water that shows the scene behind it bent
    uint32_t dropped = 0;                 // scene draws whose data or format could not be used. Those that only cast a shadow: shadow_dropped
    uint32_t seen = 0;                    // people, people of a crowd, particles and a sky that is not black, of what is ready to be drawn
    uint32_t materials = 0, textures = 0; // in use this frame
    uint32_t textures_missing = 0;        // textures that could not be read this frame
    uint32_t shadow_maps = 0;             // static sun maps redrawn this frame
    uint32_t shadow_copies = 0;           // static maps copied to live maps
    uint32_t shadow_draws = 0, shadow_dropped = 0;
    uint32_t personal_maps = 0, personal_draws = 0;  // subset of shadow_draws that shade only the individual figure
    uint64_t world_shadow_triangles = 0;
    uint32_t movers = 0;                  // things drawn once more for their motion
    bool hidden_ground = false;           // covered the unseen battle cells in this view
    uint32_t projected_marks = 0;         // visible boxes of burns, footprints and similar effects
    uint32_t running_draws = 0;           // of effects that write how much of their light runs (shaders/running.glsl)
    uint32_t marked_batches = 0;         // of the scenery, drawn with the marks in their shader
    uint32_t common_people = 0;          // batches of people drawn by a program for one kind without the looks that few have
    uint32_t lamp_batches = 0;           // and with the shadows from lamps as well: they count in both
    uint32_t common_batches = 0;          // of the scenery, drawn by the program for materials with layers but without the looks that few have
    uint32_t one_layer_batches = 0;       // of the scenery, drawn by the program for materials with one layer and nothing else
    uint32_t plain_draws = 0;             // of effects that only shine, by the short shader
    uint32_t lamps_with_shadows = 0, lamp_draws = 0;   // lamps with somebody near (own_lamp_shadows.h), and what is drawn into their maps
    uint32_t lamp_sides = 0, lamps_everywhere = 0;     // the sides drawn, and lamps whose shadows can lie on everything in their reach
    uint32_t mark_pipelines = 0;         // new solid pipelines for projected marks that this frame got
    bool without_marks = false;           // they are left out while their pipeline is made
    uint32_t swaying = 0;                 // likewise: those that the wind moves
    uint32_t beside = 0;                  // parts that the thread that reads has prepared
    bool smoothed = false, fresh = false; // the last step ran (own_smooth.h), and it had no earlier picture to go on from
    Restart restart = Restart::None;      // why
    enum class Behind : uint8_t { Unknown, Copied, Hidden, Whole } behind = Behind::Unknown;   // the copy for water that bends the picture in the frame that had this slot before (own_seen_copy.h). Whole: it was asked for nowhere, because most of the last one was seen
    uint32_t behind_pixels = 0;           // of it. 0 also where the graphics card does not count them
    float step = 0;                       // how far the camera went since the last picture, when this one goes on from it
};

// As shaders/frame.glsl has it.
struct FrameUniforms {
    float clip[16];
    float eye[4];
    float screen[4];
    float previous[16];
    float jitter[4];
    float working[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};   // rows of to_working (own_color.h), w: direct rate, tint, 1 + contact opacity (0 for mask only)
};

using ResolveProbe = VkImageView (*)(uint64_t handle);   // a sampled diffuse cube in SHADER_READ_ONLY_OPTIMAL

// Lives as long as the renderer.
struct Shared {
    gfx::Device* dev = nullptr;
    VkDescriptorSetLayout frame_layout = VK_NULL_HANDLE;
    VkDescriptorSetLayout motion_layout = VK_NULL_HANDLE;   // set 0 of draw_motion: the frame, and the scene's depth at binding 1
    Textures* textures = nullptr;
    Lighting* lighting = nullptr;
    Retired* retired = nullptr;
    Targets* targets = nullptr;           // for the steps after the scene
    ResolveProbe probe = nullptr;         // the game's own. Ask cube()
    const LightCubeMaker* cubes = nullptr;   // null: none of ours
    VkImageView (*flat)(uint64_t) = nullptr;   // tagged 2D image without a sampler, in SHADER_READ_ONLY_OPTIMAL
    bool surfaces = false;                // make the solid pipelines that also write surface data
    VkExtent2D scene_shading_rate = {1, 1};   // for the colour of opaque scenery only
    VkImageView cube(uint64_t handle) const;   // a light cube, ours where there is one (own_light_cubes.h), in SHADER_READ_ONLY_OPTIMAL. Null: there is none
};

// The scene's fog, as shaders/fog.glsl reads it.
constexpr uint32_t kFogRows = 64;
constexpr float kFogCorner = 0.5f / 256;     // where far_curve's rows begin, as fog_far_layer has it
struct FogNumbers {
    float eye[4] = {};
    uint32_t kind[4] = {};
    float away[4] = {}, far_look[4] = {}, far_origin[4] = {};
    float height[4] = {}, height_far[4] = {}, height_look[4] = {};
    float box_middle[4] = {}, box_half[4] = {}, box_slope[4] = {}, box_color[4] = {}, shown[4] = {};
    float far_ramp[kFogRows][4] = {}, far_curve[kFogRows][4] = {}, height_ramp[kFogRows][4] = {}, height_curve[32] = {};
};

// One frame.
struct MarkBuffer;
struct Context {
    VkCommandBuffer cb = VK_NULL_HANDLE;
    uint32_t slot = 0;                    // below kSlots; the slot's earlier commands have finished
    uint64_t number = 0;                  // counts frames, for Retired
    const FrameScene* scene = nullptr;
    const FrameUniforms* uniforms = nullptr;
    // TAA, DLSS, FSR or XeSS puts this picture together from several jittered frames,
    // so textures can be sampled more sharply than with plain enlargement.
    bool temporal = false;
    bool motion = false;                  // draw_motion comes after the scene: remember where things are
    const FrameScene* before = nullptr;   // the scene of the frame before, whose picture this one goes on from. Null: there is none
    const float* eye_before = nullptr;    // with it: that frame's FrameUniforms::eye
    // The last picture's camera, 16 floats: rows, world to clip space, without jitter. For a part that keeps a picture of its own from frame to
    // frame, with or without smoothing. Null: this picture does not go on from the last one (Renderer::restart), and what was kept is worthless.
    const float* previous_camera = nullptr;
    bool wants_running = false;           // the picture is put together from several: effects write how much of their light runs (shaders/running.glsl)
    bool has_running = false;             // set by a part in prepare: one of its effects does
    VkDescriptorSet frame_set = VK_NULL_HANDLE;
    VkExtent2D extent = {};
    VkViewport viewport = {};             // turns the picture the right way up; clip space y is always up
    VkRect2D area = {};                   // the part of the picture that is shown
    Lookup resolve;
    ResolveTexture texture = nullptr;     // may be null: no textures
    std::span<const std::unique_ptr<Part>> parts;
    // In the transparent stage, when a part wanted them: copies of the scene as it was before that stage, in SHADER_READ_ONLY_OPTIMAL. In Stage::AirEarly,
    // Air and Overlay only the colour, as it was before AirEarly for all three: with the fog, without effects, cover and marks, as in the game.
    // In the transparent stage the colour is null where no part asked for it, and holds nothing of use further from what draw_seen draws than
    // reads_behind_color says.
    VkImageView behind_color = VK_NULL_HANDLE, behind_depth = VK_NULL_HANDLE;
    bool reuse_water_motion = false;       // the same solid depth under the water and under the smoothed scene
    bool water_follows = false;            // the previous reflection can supply colour if motion is available
    VkImageView water_motion = VK_NULL_HANDLE;   // solid motion before water, also tells later draws their motion buffers are ready
    VkDescriptorBufferInfo seen_marks = {};   // in draw_seen: what shaders/seen_mark.frag writes
    // In draw_edges, Stage::Mist, Cloth, AirEarly, Cover, Figures, Air and the later ones without a depth attachment of their own: the scene's depth before that
    // stage, for shaders, and the layout it is in. In ClothLines too.
    VkImageView depth = VK_NULL_HANDLE;
    const gfx::Buffer* mark_buffer = nullptr;
    uint32_t land_mask = 0;               // the number of Light::land's picture in the table of textures, 0: no such land, or not there yet
    const MarkBuffer* mark_boxes = nullptr;   // what mark_buffer holds
    const LampReach* lamp_reach = nullptr;    // from Lighting::prepare on: where shadows from lamps can be. Null: nowhere
    VkImageLayout depth_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    bool depth_writes = false;            // it can be written there
    float to_scene[4] = {};               // there: gl_FragCoord.xy times the first two plus the last two is the place in depth and behind_color, from 0 to 1
    // After the transparent stage, where the scene's depth is kept, in SHADER_READ_ONLY_OPTIMAL: how far away what is solid is, without the water
    // in front of it. With no see-through thing of the world in the view it is the scene's own depth. See-through people are in it where they write depth. What goes by the ground reads this (motion, smoothing, blurs, low fog where
    // the place wants that), what goes by the surface or is hidden by it reads the scene's.
    // From Stage::Marks on it has their depth too, which the scene's has only where the two are one. Null in ClothDepth, ClothLines,
    // Marks and MarksLate: it is their attachment. In Cloth, AirEarly, Swung, Air and MarksOver it can be the scene's depth itself: where it is the same view as depth, it is in depth_layout.
    VkImageView ground_depth = VK_NULL_HANDLE;
    // Kept with it and in the same layout: the scene's own, with the water. draw_motion goes by it for what is in the air, which was tested against it.
    VkImageView scene_depth = VK_NULL_HANDLE;
    // Shader read only for fragment shaders from draw_edges through finish, null without a surface pass.
    // Use texelFetch at scene resolution. Filtering breaks both the flags and the packed line colour.
    // Alpha >= 0.5 marks a person. Red byte bit 0 hides silhouettes. On people B and A hold line data
    // and shares_image holds the line colour. Only scenery has shadow losses and light shares.
    VkImageView surface_image = VK_NULL_HANDLE, shares_image = VK_NULL_HANDLE;
    const gfx::Image* shares = nullptr;   // the same picture: after draw_edges nobody but Stage::Pulse reads it. The people write there who has no such light
    bool waiting_for_pattern = false;
    Beside* beside = nullptr;             // in prepare_beside: for one thing that another thread does meanwhile. Null: there is none
    // What the last step multiplies the scene with, for things whose light the game gives as it is shown. 0: it is measured on the GPU, and
    // exposure_buffer has it as its first float: the last frame's, and this one's from Stage::Mist on. Neither: not known yet.
    float exposure = 0;
    float exposure_aim = 0;               // what `exposure` is on its way to while the eye gets used to the place, for a glow in stops. Measured: `relative` in the buffer
    VkBuffer exposure_buffer = VK_NULL_HANDLE;
    VkBuffer exposure_later = VK_NULL_HANDLE;   // set where it is not known yet: has this frame's from Stage::Mist on, for the parts that draw there or later. exposure_buffer is set to it then
    float people = 1;                     // what the light on people is multiplied with on top of it. Measured: the buffer's fourth float, where 0 is 1
    VkImageView rim[4] = {};              // for the last step, from after_scene: the sky softened in four sizes (own_sky_rim.h). Null: none
    VkImageView rim_marks = VK_NULL_HANDLE;   // with SkyRim::of_picture, where there are marks on openings: how much of c.rim does not get there. 1: on a mark
    VkImageView lit = VK_NULL_HANDLE;     // in after_scene: the scene without its fog, in SHADER_READ_ONLY_OPTIMAL. In after_mist: with it and with the sheets of fog
    bool mist = false;                    // from after_scene on: sheets of fog are drawn over the scene, and after_mist comes
    bool bends_later = false;             // hot air bends the finished scene with the sheets of fog, the cloth and Stage::AirEarly in it, and not while the fog is laid
    // From after_scene on, the local contrast of this picture for shaders/final_contrast.glsl. What is drawn beside the scene and laid over it later needs it
    // for itself. No grid: there is none.
    struct {
        VkImageView grid = VK_NULL_HANDLE;
        VkBuffer exposure = VK_NULL_HANDLE;   // read where Context::exposure is 0
        float look[4] = {}, cells[2] = {};    // as contrast_factor has them. look[3] is 1
        bool in_scene = false;                // the scene has it already. Else the last step lays it on
    } contrast;
    // The scene's fog for things that are drawn after it was laid over the solid ones: a uniform buffer with FogNumbers and the cube it can take its
    // colours from, for shaders/fog.glsl. Set before the parts' prepare. No buffer: no fog. No cube: bind any.
    VkBuffer fog_buffer = VK_NULL_HANDLE;
    VkImageView fog_place = VK_NULL_HANDLE;
    VkImageView any_cube = VK_NULL_HANDLE;    // a black one, to bind where there is none
    bool shadow_retry = false;            // draw_shadow sets this after a transient failure to resolve static geometry
    bool surfaces = false;                // this view needs the extra attachments in Stage::Solid, People and SolidLit
    bool surfaces_failed = false;         // a mesh needs the plain solid pass
    VkDescriptorSet people_light = VK_NULL_HANDLE;  // light before adding people to the near sun maps
    Stats stats;
    bool warm_marks = false;
    bool warm_lamps = false;              // there are lamps in the view that people could throw shadows from
    bool may_lack_marks = false;          // our picture has been up: marks can stay out while their pipeline is made, instead of the whole picture
    bool lacks_marks = false;             // they did in this one
    Refused refused = kNotRefused;        // a thing of the scene cannot be drawn, as its pipeline failed. The game's picture stays, ours would have a hole
    bool no_memory = false;               // the same, but for want of memory that the next frames may have

    // The variants with marks are ordered for all that can receive some, before there is one: no frame waits for them until a mark is there. Those that have
    // the shadows from lamps as well are ordered where lamps are. Which of the two something is drawn with costs the card each pixel of it.
    // The one for what this view writes, if there are marks in it and it is made. Handles that somebody else owns are kept beside the plain pipelines: null is one
    // that failed, nothing one that is not there yet. make(surfaces) gives the same. now: it is needed in this picture. The one for the other attachments is asked for as well, long before it is needed.
    template<class Make>
    VkPipeline mark_pipeline(std::optional<VkPipeline>& active, std::optional<VkPipeline>& other, bool now, Urgency early, Make make) {
        if (!active) {
            std::optional<OrderAhead> ahead;   // no frame without marks waits for it, and none once the marks can stay out for a moment
            if (!now || may_lack_marks) ahead.emplace(now ? Urgency::Soon : early);
            active = make(surfaces);
            if (active) ++stats.mark_pipelines;
            else if (now && ahead) lacks_marks = true;
        }
        if (!other) {
            const OrderAhead ahead(early);
            other = make(!surfaces);
            if (other) ++stats.mark_pipelines;
        }
        return now && active ? *active : VK_NULL_HANDLE;
    }
};

// Returned per cascade after every part has prepared. A part can contribute to both passes.
struct ShadowCasters {
    uint64_t still = 0;                   // zero: none. Change when the static casters change, independent of draw order
    bool moving = false;                  // draw into each live map every frame
    bool people = false;                  // moving character casters, drawn after the world
};

// Inside a depth-only pass with reversed Z, clear 0, GREATER. Viewport and scissor are set.
struct ShadowView {
    // Cache budget. The culling test works in the original projection.
    // Extra storage outside the fitted square, including the near
    // edge of views that skip the first split. Keep the texel pitch.
    static constexpr float padding() { return 1.1875f; }
    const float* clip;                    // three rows of four floats, world to clip, W = 1
    VkFormat depth;
    uint32_t cascade;                     // 0 nearest
    uint32_t size;                        // square map, positive viewport height
    bool moving;                          // false: cached static pass, true: moving casters only
    bool depth_clamp;                     // use for PipelineDesc::depth_clamp to keep casters beyond the near plane
    bool people = false;
    uint32_t person = 0;                  // one plus the actor slot, only for an individual shadow map
};

constexpr VkFormat kLampFormat = VK_FORMAT_D16_UNORM;        // of the maps for lamps: over a reach of 10 m a step is 0.15 mm
// One side of the space around a lamp, or what a spot shines on, seen from the lamp. Inside a depth-only pass with clear 1, LESS_OR_EQUAL. What is
// written is how far away it is, as a share of the lamp's reach. Viewport and scissor are set.
struct LampView {
    float rows[12];                       // three rows of four floats, world to x, y (down) and w
    float lamp[4];                        // its place, and one over its reach
    uint32_t number;                      // in Characters::lamps
    VkFormat depth;
    bool mirrored;                        // the picture is a mirror's
};

// Air comes after the fog, over the finished scene, for the parts whose in_air is true. The scene's depth is attached, but can only be tested unless a
// part asked to write it. What is written is gone after the stage: the motion, the upscaler and the blurs get what lies behind, as in the game.
// AirEarly is the same before what hides ground, the outlines and the marks: all of them lie on it. What it writes into the depth hides what is in Air.
// MarksOver is the same later on: after the shutter's blur, before the smoothing, for in_marks_over. What is drawn there never smears. It is hidden by what
// wrote depth in AirEarly and Air.
// Solid is everything that hides what is behind it, SolidLit the colour of those that Solid only gave their depth. What is drawn in Solid writes depth.
// At exactly the same depth SolidLit comes over what has its colour from Solid.
// Others lie on the finished scene, after the fog, each only when a part wants it (wants). Air is between the last two, AirEarly after ClothLines.
//   Mist, Pulse, Cover, Figures   fog in a mesh, the light that marks units, what hides ground, the outlines of people behind things: without a depth
//                      attachment, one pass unless something comes after Mist. So that light lies over what is in Mist, Cloth and AirEarly
//   ClothDepth, Cloth, ClothLines   see-through people, on the fog in a mesh and under all else. Few of them write depth: ClothDepth draws those into the
//                      scene's and into the ground's, without colour. Cloth has the colours, tested against the scene's depth, which the shaders read as
//                      in Air (in_cloth). ClothLines has the lines around them, tested against the ground's depth and written there
//   Marks, MarksLate   marks on the ground and over heads, under and over what is in the air: the depth of what is solid is an attachment
//                      (kDepthFormat). What they write into it is there for each other, the lens and the upscaler, and hides nothing in the air
//   FiguresLate        outlines of people that lie over the marks as well, as on the world map. Like Figures, in a pass of its own just before Swung
//   Swung              the light behind swung weapons, for in_swung: just below what is in the air, but hidden by the marks before it and not by water. The depth
//                      of what is solid is attached and can only be tested. It is Context::depth there too
// Overlay comes last, on a smaller picture that is laid over the finished one (own_overlay.h), for in_overlay. Its alpha is the part of what is behind
// that stays: it starts at 1.
enum class Stage { Solid, People, SolidLit, Sky, Transparent, Mist, ClothDepth, Cloth, ClothLines, AirEarly, Pulse, Cover, Figures, Marks, FiguresLate, Swung, Air, MarksLate, MarksOver, Overlay };

// Main: what takes long and every scene with people in it needs. Small: the rest of what most scenes need. Rest: rare, asked for after the first picture.
enum class Round : uint8_t { Main, Small, Rest };

class Part {
public:
    virtual ~Part() = default;
    virtual const char* name() const = 0;                 // as in [gfx] own_renderer_parts
    virtual bool init(const Shared& shared) = 0;          // false: this part stays off, the others go on. shutdown is called either way
    virtual void shutdown() = 0;                          // the device is idle
    virtual void ahead(Round round) {}                    // orders pipelines before anybody asks (own_orders.h). Each round once after init, in this order
    virtual void try_again() {}                           // pipelines that could not be made are forgotten: their next use makes them (own_pipelines.h)
    virtual void discard() {}                             // the last recorded commands did not reach the queue: what they made is not there
    // Before the first part's prepare, for work that Context::beside can do while the others prepare. Until this part has finished it, that work alone
    // touches what it needs of the part. It must not ask for textures or materials, retire anything or write the Context.
    virtual void prepare_beside(Context&) {}
    virtual void prepare(Context&) {}                     // before the scene's render pass: uploads, compute work, passes of its own
    virtual bool in_people(const Context&) const { return false; }  // after prepare: Stage::People, who hide the scenery and take no part in its corners. A crowd is scenery
    virtual bool wants_people(const Context&) const { return false; }  // after prepare: read surface_image this frame
    // An edge draw requests both surface images. After Sky (before it in early views), before Transparent.
    // Colour loaded, depth sampled without a depth attachment. The viewport has positive height and covers area.
    virtual bool wants_edges(const Context&) const { return false; }
    virtual void draw_edges(Context&) {}
    // After every part's prepare, when this frame's textures can be read, and before the light is prepared: passes of its own with the game's
    // textures, outside a render pass. Bind sets 0 and 1 for it, not set 2 (so no bind_shared), which is still written after this. No uploads that
    // ask for textures or materials any more, and in the Context only what this part gives to others may change.
    virtual void before_scene(Context&) {}
    virtual bool wants_behind() const { return false; }   // after prepare: this frame's see-through things need Context::behind_depth
    // Likewise, and behind_color too: how far from its own place a pixel reads it, as a share of the picture's width and of its height. Below 0: not at all.
    // Only with wants_behind.
    virtual float reads_behind_color() const { return -1; }
    // With that, in the pass before the transparent stage: draws what will read behind_color there once more with shaders/seen_mark.frag, tested against
    // the depth, without writing any and with the very same places on the picture. The colour is copied only around what is seen of it (own_seen_copy.h).
    // False: not all of it could be drawn, so everything is copied.
    virtual bool draw_seen(Context&) { return false; }
    // Reflections trace through the solid picture, then retain the forward picture for the next view.
    virtual bool prepare_water(Context&) { return false; }   // after the mandatory copies have memory
    virtual void water_shortage(const Context&) {}
    virtual void trace_water(Context&) {}
    virtual void keep_water(Context&, VkImageView, VkImageView) {}
    virtual bool wants_air_behind() const { return false; }   // likewise for Stage::AirEarly, Air and Overlay
    virtual bool in_overlay(const Context&) const { return false; }   // and for Stage::Overlay
    virtual bool writes_depth(Stage) const { return false; }   // after prepare: for Stage::AirEarly, Air and MarksOver
    virtual ShadowCasters shadow_casters(const Context&) const { return {}; }
    virtual ShadowCasters shadow_casters(const Context& c, const ShadowView&) const { return shadow_casters(c); }
    virtual void draw_shadow(Context&, const ShadowView&) {} // only for maps being refreshed, bind own resources, do not sample set 2
    // For a lamp of Characters::lamps: adds a box around each thing that throws a shadow from it. One that holds nothing says that its place is not known.
    virtual void lamp_casters(const Context&, uint32_t /*lamp*/, std::vector<WorldBox>&) const {}
    virtual void draw_lamp(Context&, const LampView&) {}  // bind own resources, do not sample set 2
    virtual void draw(Context&, Stage) {}                 // inside it, once per stage; viewport and scissor are set
    // Whether draw does anything at all, in any frame, in one of the scene's own stages: Solid, People, SolidLit, Sky or Transparent. Else it is not called there.
    virtual bool in_scene(Stage) const { return true; }
    virtual void after_mist(Context&, VkImageView /*depth*/) {}    // the same after Stage::Mist and people's see-through cloth, with Context::mist only
    virtual void after_scene(Context&, VkImageView /*depth*/) {}   // after its pass, when its depth is kept: passes of its own before the fog. depth: in SHADER_READ_ONLY_OPTIMAL
    virtual bool wants(Stage, const Context&) const { return false; }   // asked after prepare, for the stages that lie on the finished scene, but for Cloth and the ones in the air
    virtual bool in_cloth(const Context&) const { return false; }   // likewise for Stage::Cloth
    virtual bool in_air(const Context&) const { return false; }   // asked after prepare: draw(Stage::Air) is wanted this frame
    virtual bool in_air_early(const Context&) const { return false; }   // likewise for Stage::AirEarly
    virtual bool in_swung(const Context&) const { return false; }   // likewise for Stage::Swung
    virtual bool in_marks_over(const Context&) const { return false; }   // likewise for Stage::MarksOver
    // Once for every scene that was drawn whole, when c.motion is set, and before draw_motion: finds what moved by itself since c.before. Not in prepare, as
    // nothing that is drawn before needs it and the graphics card has nothing to do until the first draws are given to it.
    virtual void look_for_motion(Context&) {}
    // After the scene, when c.motion is set: draws what moved by itself since c.before, with shaders/motion.frag (own_motion.h). Everything
    // else has the camera's motion already.
    virtual void draw_motion(Context&, VkDescriptorSet /*motion_layout*/) {}
    // The motion blur follows what draw_motion draws. Else it sees the camera's motion alone there, as the game does for all of the solid world.
    // When the solid motion is still current, add only things drawn since the water.
    virtual bool late_motion() const { return false; }
    virtual bool own_trails() const { return false; }
};

// Whether a place has light that few places have, a rectangle that shines or land in a light of its own. Programs without rare looks do not know it.
inline bool has_rare_light(const Light* light) {
    return light && (light->land.mask || std::any_of(light->local.begin(), light->local.end(), [](const LocalLight& l) { return l.kind == LocalKind::Rectangle; }));
}

// own_characters.cpp. The part of the picture that a mesh of a person can be in, and one more of them for areas that never meet.
struct CharacterMesh;
VkRect2D figure_rect(const Context& c, const CharacterMesh& mesh);
void cover_figure(std::vector<VkRect2D>& areas, VkRect2D box);
// Sets 0 to 2 for a layout made with part_layout.
void bind_shared(Context& c, const Shared& shared, VkPipelineLayout layout);
VkPipelineLayout part_layout(const Shared& shared, VkDescriptorSetLayout own, const VkPushConstantRange* push = nullptr);

std::unique_ptr<Part> make_world_part();          // own_world.cpp
std::unique_ptr<Part> make_characters_part();     // own_characters.cpp
std::unique_ptr<Part> make_crowd_part();          // own_crowd.cpp
std::unique_ptr<Part> make_lines_part();          // own_lines.cpp
std::unique_ptr<Part> make_effects_part();        // own_effects.cpp
std::unique_ptr<Part> make_particles_part();      // own_particles.cpp
std::unique_ptr<Part> make_cover_part();          // own_hidden.cpp

}  // namespace nxrt::own
