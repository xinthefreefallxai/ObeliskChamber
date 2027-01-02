// SPDX-License-Identifier: GPL-3.0-or-later
// Our own renderer: draws an own::FrameScene (nxrt/own_scene.h) straight to Vulkan. No NVN command is made or read for it.
//
// It owns the scene's targets and runs the parts (own_part.h) in a fixed order: each part prepares, then all draw into one render pass (solid,
// sky, transparent), then own_smooth.h smooths and enlarges the scene and the last step (own_final.h) makes the picture that is shown.
#pragma once
#include <chrono>
#include <initializer_list>
#include <memory>
#include <vector>

#include "nxrt/own_reading.h"
#include "own_final.h"
#include "own_blurs.h"
#include "own_focus.h"
#include "own_light_cubes.h"
#include "own_lighting.h"
#include "own_overlay.h"
#include "own_part.h"
#include "own_seen_copy.h"
#include "own_smooth.h"
#include "own_surfaces.h"
#include "own_textures.h"

namespace nxrt::own {

// Our scene between Renderer::scene and Renderer::finish, for others to draw on. They leave both images in this layout and need no barrier after
// their work. What they draw has no motion of its own: only the camera's, for the depth that is there at the end.
struct Between {
    const gfx::Image* color = nullptr;    // linear light. Can be a colour attachment and sampled
    const gfx::Image* depth = nullptr;    // reversed: 1 at the camera, 0 far away. Can be a depth attachment and sampled
    // Where a point was in the last picture minus where it is, as a share of the picture's size, rows down (RG16F). What is drawn in between and moves by
    // itself writes its own. Can be a colour attachment and sampled. Null: nobody needs it.
    const gfx::Image* motion = nullptr;
    // While time is turned back: a texel of 0, 0, 0 and 64 of 255 says that what is there keeps its own colour (blur_time_back.frag). RGBA8, else as motion.
    // Of the rest only alpha is still used, for the people.
    const gfx::Image* numbers = nullptr;
    const gfx::Image* people = nullptr;   // alpha from 0.5: a person who is not see-through. Only to be sampled, before anything is drawn. Null: not known
    static constexpr VkImageLayout kLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;   // of all of them
    VkRect2D area = {};                   // the part of both that is shown
    // What the last step multiplies the colours with. It is settled here: what is drawn in between does not change it. 0: it was measured on the GPU,
    // and is the first float of exposure_buffer, ready for fragment and compute shaders.
    float exposure = 0;
    VkBuffer exposure_buffer = VK_NULL_HANDLE;
    // The scene is moved by `jitter`, in pixels of these images, x to the right and y with the rows. The game's own camera moves things by
    // game_jitter instead, so a viewport for that camera has to go jitter - game_jitter further to fit.
    float jitter[2] = {}, game_jitter[2] = {};
    bool top_first = false;               // the first row is the top of the picture, in both
    // Two of the size of color, for others to draw on and to compare with (own_marks.h). Only with hold_air. Null: there is no memory for them, and each
    // call tries again. Colour attachments and sampled. Nobody keeps what they hold, in whatever layout.
    const gfx::Image *marks = nullptr, *before_marks = nullptr;
};

class Renderer {
public:
    Renderer() = default;
    explicit Renderer(Final::Clock clock) : final_(clock) {}  // deterministic timing in exposure tests
    ~Renderer() { shutdown(); }
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    bool init(gfx::Device& dev, ResolveProbe probe = nullptr, VkImageView (*flat)(uint64_t) = nullptr);          // false on a Vulkan error (logged)
    void add(std::unique_ptr<Part> part) { more_.push_back(std::move(part)); }   // before init: a part besides our own, drawn after them. For tests
    void shutdown();                      // the device must be idle
    // Where a frame's recording may be handed to the card while the rest is recorded: with nothing but the preparations and the sun's maps in it, with
    // the solid things and what lies on their surfaces, and with the scene (with hold_air, before what is in the air). From then on none of the memory that those commands use is written.
    // What they load and do not use can be: Instance::mover, which is found after the scene (Part::look_for_motion).
    enum Early : uint32_t { Prepared = 1, Solids = 2, Whole = 4 };
    // split: outside a render pass, hands over what was recorded and returns the command buffer to go on with (or the same one).
    void hand_over(VkCommandBuffer (*split)(), uint32_t early) { split_ = split, early_ = split ? early : 0; }
    // With a slot just taken, check all earlier users except that slot (already proven). kSlots checks every slot.
    void completion_check(bool (*done)(uint32_t)) { done_ = done; }
    void collect_finished(uint32_t taken = kSlots) {
        if (!retired_.empty() && done_ && done_(taken)) retired_.all(*shared_.dev);
    }
    bool initialised() const { return ready_; }
    // A supported single-sample rate, set on the render thread before scene or record.
    void set_scene_shading_rate(VkExtent2D rate) { shared_.scene_shading_rate = rate; }

    // Records the scene into cb, outside a render pass. slot (below kSlots) goes round: its earlier commands have finished. game (optional) is
    // the game's picture of the same size, in SHADER_READ_ONLY_OPTIMAL. With it the right half shows that picture. Returns a view of the
    // result in SHADER_READ_ONLY_OPTIMAL, or null when nothing was drawn. top_first: the first row is the top of the picture.
    // out: how the picture is encoded (own_final.h). smoothing: the size the scene is drawn at and the upscaler (own_smooth.h).
    VkImageView record(VkCommandBuffer cb, uint32_t slot, const FrameScene& scene, VkExtent2D extent, bool top_first, VkImageView game, Resolve resolve,
                       ResolveTexture texture = nullptr, const Output& out = {}, const Smoothing& smoothing = {});
    // The same in two calls, so that others can draw on the scene in between: scene does all up to and with the fog and what is in the air, finish
    // the rest. They may go into two command buffers of a frame, in this order (scene may go on in another one itself: hand_over), both outside a render pass, and nothing bound has to
    // stay. The slot is in use until the commands of both have finished, and game and the addresses behind the scene stay good until finish. What
    // scene returns is good until then too. Null: nothing was drawn, and finish gives null. A scene without its finish is dropped by the next one
    // (which needs a slot of its own).
    const Between* scene(VkCommandBuffer cb, uint32_t slot, const FrameScene& scene, VkExtent2D extent, bool top_first, VkImageView game, Resolve resolve,
                         ResolveTexture texture = nullptr, const Smoothing& smoothing = {}, bool hold_air = false);
    // With hold_air, scene leaves out the outlines under what is in the air, what is in the air and the marks over it, so that others can draw below them. air draws them, over what they drew and by the depth as it
    // is then, outside a render pass and once. After it others can draw on the scene again. finish does it when nobody did.
    void air(VkCommandBuffer cb);
    VkImageView finish(VkCommandBuffer cb, const Output& out = {});
    // A scene was not drawn, or not to its end, because threads of ours still make pipelines for it (own_orders.h). Until they have, record and scene give
    // nothing at once, and then the scene shows whether it needs more of them.
    bool waits() const { return waits_; }
    bool refused() const { return refused_; }   // the last scene was not shown because the driver refused a pipeline that it needs, or the memory
    bool short_of_memory() const { return no_memory_; }   // it was the memory
    bool refused_by_driver() const { return by_driver_; }   // a pipeline that it needs, and more memory would not help
    bool kept() const { return kept_; }   // record or scene gave nothing and left the finished picture of the time before as it was
    void ahead();                         // after init, with threads that make pipelines: orders those that most scenes need. The rest follow after the first picture
    void discard();                       // recorded commands did not reach the queue. A scene without its finish is dropped
    const Stats& stats() const { return stats_; }
    VkExtent2D render_size() const { return last_.render; }   // after clamping and any fallback to drawing at output size
    const LightCubeMaker& cubes() const { return cubes_; }
    render_status::Backend upscaler() const { return smooth_.ran(); }   // that made the last smoothed picture
    const Guides* guides() const { return guides_.depth ? &guides_ : nullptr; }   // of the last picture, when Smoothing::guides asked for them

private:
    bool targets(VkExtent2D extent, uint32_t slot);
    bool (*done_)(uint32_t) = nullptr;
    bool marks_targets(VkExtent2D extent);
    bool behind_targets(VkExtent2D extent, bool color, bool depth, bool late = false);
    bool lacks();                         // a pipeline that this scene needs is not ready
    void copy_behind(Context& c, const gfx::Image* color, const gfx::Image* depth_to, bool air);
    void draw_over(Context& c, const gfx::Image& scene, Stage stage, bool (Part::*wanted)(const Context&) const, bool behind, bool writes, bool goes_on = false, bool kept = false, const gfx::Image* ground = nullptr);
    void draw_stages(Context& c, const gfx::Image& scene, std::initializer_list<Stage> stages, const gfx::Image* depth);

    bool start();
    void try_again();                     // after a failure for lack of memory (own_pipelines.h)
    struct Last;
    struct Open;
    bool refused(const Open& open);       // it needs a pipeline that could not be made, or memory that is not there
    bool begin(VkCommandBuffer cb, uint32_t slot, const FrameScene& scene, VkExtent2D extent, bool top_first, VkImageView game, Resolve resolve,
               ResolveTexture texture, const Smoothing& smoothing, bool between, bool hold_air);
    void draw_air(Open& open);
    void cut(Context& c, Early at) { if (early_ & at) c.cb = split_(); }
    Restart restart(const Last& now, bool pause) const;

    VkCommandBuffer (*split_)() = nullptr;
    uint32_t early_ = 0;                  // Early
    Shared shared_;
    bool ready_ = false;
    Textures textures_;
    Lighting lighting_;
    LightCubeMaker cubes_;
    Smooth smooth_;
    Surfaces surfaces_;
    bool can_smooth_ = false;
    Focus focus_;
    bool can_focus_ = false;
    Blurs blurs_;
    Overlay overlay_;
    bool can_overlay_ = false;
    bool can_blur_ = false;
    bool warned_marks_ = false;
    Final final_;
    SeenCopy seen_copy_;                  // ready only where the graphics card can do it
    Retired retired_;
    Targets targets_;
    std::vector<std::unique_ptr<Part>> parts_, more_;
    SlotSets frame_sets_;
    gfx::Buffer frame_uniforms_[kSlots];
    gfx::Image color_, depth_;
    gfx::Image behind_color_, behind_depth_;   // Context::behind_color, only while see-through things are in the view. The depth is Context::ground_depth too,
                                               // also while marks and what is in the air must not hide each other
    gfx::Image late_depth_;               // the later stages' copy of the depth, only while one of them writes it. The other copy still counts then
    gfx::Image marks_, before_marks_;     // Between's
    uint64_t marks_used_ = 0;
    bool no_marks_ = false;               // there was no memory for them, and the log says so
    uint64_t behind_used_ = 0, behind_depth_used_ = 0, late_depth_used_ = 0;
    PictureRetry no_targets_;
    NotMade no_behind_, no_behind_depth_, no_late_depth_;   // the frame where there was no memory for it, 0: none, and its size
    uint64_t frame_ = 0;
    uint64_t again_at_ = 0;               // the frame of try_again. 0: nothing failed
    uint64_t tried_again_ = 0;            // the frame of the last one. 0: none
    uint32_t in_vain_ = 0;                // how many in a row found no memory either: each time the wait is twice as long
    uint32_t short_starts_ = 0;           // how often there was no memory for the start
    bool surfaces_later_ = false;         // they are off until try_again
    bool kept_ = false;
    bool waits_ = false, refused_ = false, by_driver_ = false;
    bool no_memory_ = false;              // the last scene had too little of it and was not shown. The next may have it
    bool looks_ = false;                  // the scene is tried although a frame waits for a pipeline
    std::chrono::steady_clock::time_point look_at_{};   // not before
    uint64_t asked_ = 0;                  // orders_asked when the last scene began
    bool shown_ = false;                  // one of our pictures was finished
    uint32_t without_marks_ = 0;          // pictures in a row that lacked marks, since:
    std::chrono::steady_clock::time_point without_marks_since_, without_marks_until_;
    // The last frame.
    struct Last {
        FrameScene scene;                 // world is null: there was none
        float still[16] = {};             // its camera without jitter
        VkExtent2D render = {}, out = {}, area = {};
        bool top_first = false;
        uint64_t number = 0;
        float eye[3] = {};
        ColorMatrix working = kNoChange;  // what its stored colours went through (own_color.h)
        bool moved = false;               // it had a motion target
    } last_;
    Restart lost_ = Restart::First;       // why there is none, or none with a motion target
    // A scene that waits for its finish. The context points into it and into last_.
    struct Open {
        Last now;
        FrameUniforms uniforms = {};
        Context c;
        Smoothing smoothing;
        VkImageView game = VK_NULL_HANDLE;
        const gfx::Image* color = nullptr;   // with the fog and what is in the air
        const gfx::Image* ground = nullptr;  // Context::ground_depth. Marks test and write it
        bool fog_later = false;           // the last step puts the fog on
        bool air = false, air_writes = false;   // what is in the air is still to be drawn, and writes depth
        bool air_wrote = false;           // Stage::AirEarly or Air was drawn and did: late_depth_ is this frame's, and hides the later ones and MarksOver
        bool figures_late = false;        // the outlines just below what is in the air
        bool swung = false;               // the light behind weapons, between the two
        bool marks_late = false;          // and the marks over it
        bool smooth = false;              // an upscaler gets it
        bool moves = false, on = false;   // the motion target is wanted; it goes on from the last frame
        bool motion = false, followed = true;   // it was made before others drew on the scene; the camera could be followed
        bool trails = false;              // the motion blur has something to do, so the motion target starts without what only the upscaler wants
        bool marks_over = false;          // a part has something for Stage::MarksOver
        bool marks_write = false;         // that writes depth
        bool overlay = false, behind = false;   // a part has something for Stage::Overlay. behind_color_ is this frame's
        float jitter[2] = {};             // pixels, rows down
        Beside beside;                    // the last: it reads what is above, and goes first
    };
    std::unique_ptr<Open> open_;
    Lookups lookups_;
    Between between_;
    bool others_are_through(VkCommandBuffer cb);
    bool others_ = false;                 // others may have drawn on our images since our last barrier for that
    Stats stats_;
    Guides guides_;
};

// The world's things that are drawn in two steps (own_world.cpp) stand elsewhere in the first one: a second later and in half the wind.
extern bool world_steps_differ_for_test;
// The particles are given to the thread that reads however few they are and whatever [gfx] own_particles_beside says, and it does begin.
extern bool particles_beside_for_test;

}  // namespace nxrt::own
