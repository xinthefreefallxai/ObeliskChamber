// SPDX-License-Identifier: GPL-3.0-or-later
// Our own renderer's last step: the linear scene becomes the picture that is shown, and the split view gets the game's half.
//
// One dispatch measures the scene's brightness (none for fixed exposure), a chain of small draws makes the bloom (four levels, from half the size down), and one
// full-screen draw does the rest: exposure, bloom, tone curve and the encoding. The settings are own::Effects (nxrt/own_effects.h). Without
// them the scene is shown as it is.
#pragma once
#include <array>
#include <chrono>

#include "own_part.h"

namespace nxrt::own {

// What the pass that shows the picture expects of it.
struct Output {
    enum class Encoding : uint32_t {
        Srgb,                             // an ordinary display's code values, 8 bits
        Linear,                           // BT.709, 1.0 is paper white and highlights go above it (extras::HdrState::scene_hdr)
        Pq,                               // SMPTE ST 2084 on BT.2020, 10 bits (HdrState::game_pq)
    };
    Encoding encoding = Encoding::Srgb;
    float peak = 0.0f;                    // Linear: the curve goes up to this value where it is above the ordinary white. 0: it ends at that
    float gain = 1.0f;                    // Linear: a factor for the finished picture (the scene's paper white over the output pass's)
    float paper_nits = 203.0f;            // Pq without Effects: nits of 1.0
    bool wide = false;                    // Linear: in BT.2020 instead, with the colours that lie outside of BT.709
};

class Final {
public:
    using Clock = std::chrono::steady_clock::time_point (*)();
    Final() = default;
    explicit Final(Clock clock) : clock_(clock) {}
    bool init(const Shared& shared);
    void shutdown(const Shared& shared);
    void try_again();                      // Part::try_again
    void ahead(const Shared& shared);       // Part::ahead
    static float brightest(const Output& out, const Effects* e);   // the brightest exposed colour that this output shows as such
    void discard() { cleared_ = prepared_ = open_ = false; }   // recorded commands did not reach the queue
    bool no_fogged(uint64_t frame, VkExtent2D size) const { return no_fogged_.waits(frame, size); }   // there was no memory for the picture that fog is laid over
    bool waits(uint64_t frame, VkExtent2D size) const { return no_picture_.waits(frame, size); }   // there was no memory for a picture of this size: record would give none
    // Before the scene is drawn: sets c.exposure, c.exposure_buffer and the fog for the parts. record does this itself when it was not done for its frame.
    // Without a record after it the frame did not happen: the next prepare goes on from the exposure before it.
    void prepare(Context& c, const Shared& shared);
    // Measures the exposure on this picture of c.area instead of on the one record gets, for things that are drawn on it in between and need the
    // exposure or must not change it. Any time after prepare and the light; sets c.exposure_buffer to this frame's. Nothing happens when c.exposure is known.
    // Without a scene only the light at one place can be measured. Once in a frame: what comes after it keeps the first result.
    void measure(Context& c, const Shared& shared, VkImageView scene);
    // scene is in SHADER_READ_ONLY_OPTIMAL, game too (null: no split; else it fills the picture outside c.area). Returns a view of the result
    // in the same layout, or null on failure. depth: the scene's, in the same layout; null: no fog. enlarged: an upscaler made it, so it is
    // sharpened as the settings say. size and area: the scene's own and the part of it that is filled, where it has fewer points than the picture.
    VkImageView record(Context& c, const Shared& shared, VkImageView scene, VkImageView game, const Output& out = {}, VkImageView depth = VK_NULL_HANDLE,
                       bool enlarged = false, VkExtent2D size = {}, VkExtent2D area = {});
    static bool wants_depth(const FrameScene& scene);     // there is fog
    static bool wants_contrast(const FrameScene& scene);  // there is local contrast: fogged is needed, also without fog, and reads Context::surface_image
    // The scene with the fog and the local contrast on it, still linear and at c.extent, for a step that changes its size before record. Fog alone is mostly
    // blended onto the scene itself, which can be drawn to then: it comes back. Else it is another picture, and the scene stays as it was. The depth fits only the scene
    // it was drawn with, so record gets none then. In SHADER_READ_ONLY_OPTIMAL, null on failure:
    // record lays the fog, which needs the depth, and the local contrast itself then, over all that was drawn meanwhile; the glows go by the light without it. depth: null where there is no fog. After measure, where the exposure is not known.
    const gfx::Image* fogged(Context& c, const Shared& shared, const gfx::Image& scene, VkImageView depth);
    // With Context::bends_later, once all is in the scene that hot air bends: the scene bent by it. It is another picture, mostly one of our own. `other` is the one
    // that fogged got: it is drawn to where our own is `scene` itself. All of them in SHADER_READ_ONLY_OPTIMAL before and after. Null on failure: nothing is bent.
    const gfx::Image* bent(Context& c, const Shared& shared, const gfx::Image& scene, const gfx::Image& other, VkImageView depth);
    // With Context::mist: the light through openings (Context::rim) over the scene that fogged gave, which is in SHADER_READ_ONLY_OPTIMAL before and after.
    void openings(Context& c, const Shared& shared, const gfx::Image& scene, VkImageView depth);
    // Sets c.contrast, where the scene has local contrast. After measure, where the exposure is not known. fogged does it itself when it was not done for its frame.
    void neighbourhood(Context& c, const Shared& shared, VkImageView scene, VkImageView depth);
    static bool wants_soft_glow(const FrameScene& scene);
    // Adds the soft glow of what is in the scene so far, which is in SHADER_READ_ONLY_OPTIMAL before and after: what is drawn later neither glows nor is
    // glowed over, and the bloom sees it. After measure, where the exposure is not known.
    void soft_glow(const Context& c, const Shared& shared, const gfx::Image& scene);
    bool plain() const { return plain_; }   // the last picture had none of the looks that few scenes have, and the shorter program drew it

private:
    bool second_picture(const Context& c, const Shared& shared);
    static constexpr VkDeviceSize kExposureBytes = 48;            // as the shaders have it
    static constexpr uint32_t kLevels = 4, kBloomDraws = kLevels + 2 * kLevels + kLevels - 1, kSmallDraws = kBloomDraws + 4;
    enum Pipe : uint32_t { kShowSrgb, kShowLinear, kShowPq, kDown, kJoin, kBlur, kBlurJoin, kSoft, kSoftOn, kFogOver, kPlainSrgb, kPlainLinear, kPlainPq, kPipes };   // kPlain*: as kShow*, without the looks of few scenes
    bool sizes(const Context& c, const Shared& shared, gfx::Image& i, NotMade& none, VkFormat format, const char* name);
    bool bloom_sizes(const Context& c, const Shared& shared);
    void copy_exposure(VkCommandBuffer cb, VkDeviceSize from, VkDeviceSize to);
    float known_exposure(Context& c, const Effects& effects, double dt);
    // The fog's number for colours that are given as they are shown, into a FogNumbers at `at` of a buffer that is read next. Only where the exposure is measured.
    void shown_into(const Context& c, VkBuffer to, VkDeviceSize at);
    const Exposure* began(const Effects& effects, double& since) const;
    void meter(Context& c, const Exposure& e, VkImageView scene, double dt, const Lighting* spot, bool hold, bool first = false);
    // One full-screen draw into a small image. index: which of the slot's kSmallDraws it is.
    void small_draw(const Context& c, uint32_t index, Pipe pipe, const gfx::Image& to, VkExtent2D area, VkImageView from, VkImageView smaller, const void* push, uint32_t bytes);
    void bloom(Context& c, const Effects& e, VkImageView scene, VkExtent2D size, VkExtent2D filled, float exposure);   // exposure 0: the measured one
    bool contrast_ready(const Shared& shared);
    bool contrast_grid(Context& c, const Shared& shared, VkImageView scene, VkImageView depth);   // the neighbourhood's brightness, into grid_[0]

    VkDevice d_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout meter_layout_ = VK_NULL_HANDLE, bloom_layout_ = VK_NULL_HANDLE, show_layout_ = VK_NULL_HANDLE, sharpen_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout meter_pipe_layout_ = VK_NULL_HANDLE, bloom_pipe_layout_ = VK_NULL_HANDLE, show_pipe_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout spot_layout_ = VK_NULL_HANDLE, sharpen_pipe_layout_ = VK_NULL_HANDLE;
    VkPipeline sharpen_[3] = {};                        // by Output::Encoding
    VkPipeline spot_ = VK_NULL_HANDLE;
    gfx::Buffer spot_data_[2 * kSlots];   // the second half: for the picture with which the game's eye began anew
    VkPipeline pipes_[kPipes] = {}, meter_ = VK_NULL_HANDLE;
    bool plain_ = false;
    VkSampler sampler_ = VK_NULL_HANDLE;
    SlotSets meter_sets_, bloom_sets_, show_sets_, fog_sets_, open_sets_, bend_sets_, sharpen_sets_;      // bloom_sets_: kSmallDraws for each slot
    gfx::Buffer uniforms_[kSlots], fog_uniforms_[kSlots], open_uniforms_[kSlots], bend_uniforms_[kSlots], fog_numbers_[kSlots], exposure_;
    gfx::Image fogged_, picture_, unsharp_, bloom_[kLevels][2];            // a level and the image its blur goes through
    gfx::Image soft_[2], grid_[2];                      // grid_: shaders/final_contrast.glsl
    gfx::Image no_cube_, no_block_;                     // black, bound where a picture has none
    FogNumbers air_;                                    // of the frame that prepare was called for last, with wants_depth
    VkDescriptorSetLayout grid_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout grid_pipe_layout_ = VK_NULL_HANDLE;
    static constexpr uint32_t kGridSteps = 3;
    VkPipeline grid_pipes_[kGridSteps] = {};            // made for the first scene that needs them, as grid_
    SlotSets grid_sets_;                                // kGridSteps for each slot
    bool grid_failed_ = false;
    float goes_to_ = 0;                                 // the exposure that the eye goes to, where known_ is on its way there. 0: they are the same
    uint64_t fogged_used_ = 0;                          // the last frame that needed fogged_
    float read_exposure_ = 0;                           // the measured one of some frames ago. 0: none yet
    bool dark_eye_ = false;                             // the fog needs fogged_ because so little light is seen
    VkFormat bloom_format_ = VK_FORMAT_UNDEFINED;
    NotMade no_picture_, no_unsharp_, no_bloom_, no_soft_, no_fogged_;
    Clock clock_ = std::chrono::steady_clock::now;
    uint64_t meter_place_ = 0;
    bool warned_meter_ = false;
    enum class Measured { Nothing, Picture, Light, Spot };    // what the last exposure came from: exposure_ holds it, or ev
    struct Adapted {
        Measured measured = Measured::Nothing;
        float ev = 0, ev_people = 0;
        double waiting = -1;                            // seconds since the first incomplete fixed reading
        bool provisional = false;                       // no history when loading began
        uint64_t view = 0;                              // Effects::view
        uint32_t starts = 0;                            // Exposure::starts
        double clock = -1;                              // Exposure::clock
        std::chrono::steady_clock::time_point last = {};
    } now_, before_;                                    // before_: as the last finished frame left it. Its part of exposure_ lies behind this
                                                        // frame's while open_ and metered_
    bool open_ = false;                                 // record has not come yet
    bool cleared_ = false;                              // exposure_ is set to zero, and the two images above are black
    bool dark_target_ = false;                     // the fixed target has no measurable light yet
    uint32_t fixed_ = 0, held_ = 0, provisional_ = 0, incomplete_ = 0;
    bool by_spot_ = false;                              // this frame is measured by the light at one place
    bool prepared_ = false;                             // for the next record, with these two
    float known_ = 0;
    uint32_t colorless_ = 0;                            // frames without the fog that has its place's colours, since the last log line
    bool metered_ = false;                              // measure ran for it
    gfx::Buffer read_[kSlots];                          // what the light at one place gave, for the log
    bool reads_[kSlots] = {};
    float asked_[kSlots][5] = {};                       // where that was, the sun share and whether it was fixed
    float told_[3] = {};                                // the EV, the sun's share and the place's height of the last line
    uint64_t told_at_ = 0;                              // its frame
    struct Eye { uint64_t frame; float measured, at, exposure; };
    static void tell_eye(const Eye& e, const char* when);
    std::array<Eye, 3> eyes_ = {};                      // the last ones that were read back, for the log at level debug
    uint64_t asked_in_[kSlots] = {};                    // the frame of asked_
    uint64_t told_anew_ = 0;                            // the frame in which the eye last started anew
    double since_ = 0;                                  // seconds since the last picture
    double dt_ = 0;
};

}  // namespace nxrt::own
