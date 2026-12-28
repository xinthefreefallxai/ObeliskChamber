// SPDX-License-Identifier: GPL-3.0-or-later
// The blurs of movement (own_blurs.h).
#include "own_blurs.h"

#include <algorithm>
#include <cmath>
#include <new>
#include <utility>

#include "nxrt/log.h"
#include "nxrt/own_color.h"
#include "own_sky.h"

namespace nxrt::own {
namespace {
#include "shaders/spv/blur_moving.frag.inc"
#include "shaders/spv/blur_people.frag.inc"
#include "shaders/spv/blur_soften.frag.inc"
#include "shaders/spv/blur_streaks.frag.inc"
#include "shaders/spv/blur_time_back.frag.inc"
#include "shaders/spv/final.vert.inc"

constexpr VkImageLayout kRead = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
constexpr VkPipelineStageFlags2 kReaders = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
constexpr uint32_t kMostPoints = 64;

struct MovingPush {                       // as shaders/blur_moving.frag has it
    int32_t last[2];                      // the last pixel that holds a picture
    float size[2];
    float share;                          // the trail's part of the way of this frame
    uint32_t points, frame;
};
struct BackPush {                         // as shaders/blur_time_back.frag has it
    float dark[4], bright[4], tint[4];
    float waves[2], size[2];
    uint32_t people;
};
enum : uint32_t { kUnknown, kKnown, kLate };   // BackPush::people
struct PeoplePush {                       // as shaders/blur_people.frag has it
    float step[2], limit[2];
    float contrast, exposure, amount;
    uint32_t kind;
};
struct StreaksPush {                      // as shaders/blur_streaks.frag has it
    float center[2], limit[2], size[2];
    float part, spacing;
    uint32_t least, most;
};
// The game goes 100 pixels of its picture for a strength of 1 and a whole width of distance. Its largest picture is 2560 wide, and there the same
// strength looks as here at any size.
constexpr float kPull = 100.0f / 2560;
constexpr float kSpacing = 3;             // pixels between the points of a streak, while kMostStreak, or the game's own number, are enough for that
constexpr uint32_t kMostStreak = 32;
struct SoftenPush {                       // as shaders/blur_soften.frag has it
    float step[2], limit[2];
    float fall;
    uint32_t pairs;
};
// The game's bell has 13 points a step apart, and it goes over the picture several times. Bells one after the other are one whose variance is the
// sum, so it is drawn once. The step is in pixels of its picture, 1440 lines at most: with more, ours is a share
// of the picture. With Effects::glow_as_drawn it stays in pixels.
constexpr float kBell = 3.98f;            // the variance of the 13 points, in steps
constexpr float kLines = 1440;
constexpr uint32_t kMostPairs = 20;
// Of the bell, in pixels of a picture so many lines high. 0: too little to see.
float variance_of(const Effects& e, uint32_t lines) {
    const Soften& s = e.soften;
    const float step = e.glow_as_drawn ? s.radius : s.radius * static_cast<float>(lines) / kLines, v = kBell * step * step * static_cast<float>(s.repeats);
    return v > 0.05f ? v : 0.0f;
}
bool pulls(const Streaks& s) { return s.strength > 0 && s.points >= 2; }
}  // namespace

bool Blurs::trails(const FrameScene& scene) {
    return scene.effects && scene.effects->shutter.open > 0 && scene.effects->shutter.points >= 2 && !(scene.world && scene.world->unblurred);
}
bool Blurs::glows(const FrameScene& scene) { return scene.effects && scene.effects->people_glow.amount > 0; }
bool Blurs::needs_people(const FrameScene& scene) { return scene.effects && scene.effects->time_back.progress > 0; }
bool Blurs::wanted(const FrameScene& scene, VkExtent2D out) {
    return needs_people(scene) || (scene.effects && (pulls(scene.effects->streaks) || variance_of(*scene.effects, out.height) > 0));
}

bool Blurs::make(Step& s, const uint32_t* code, size_t size, VkShaderModule vs, bool add) {
    const VkDevice d = shared_->dev->device();
    PipelineDesc pd;
    pd.name = "a blur over the picture";
    pd.layout = pipe_layout_;
    pd.vs = vs;
    pd.fs = make_module(d, code, size);
    pd.color = kSceneFormat;
    VkPipelineColorBlendAttachmentState more = {VK_TRUE, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_ADD, VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_ADD,
                                                VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT};
    if (add) pd.blend = &more;
    if (vs && pd.fs) s.pipe = make_pipeline(d, pd);
    drop(d, pd.fs);
    return s.pipe && s.sets.init(d, layout_, {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kImages}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}}, kSlots);
}

bool Blurs::init(const Shared& shared) {
    shared_ = &shared;
    const VkDevice d = shared.dev->device();
    constexpr VkDescriptorType kImage = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    constexpr VkShaderStageFlags kFs = VK_SHADER_STAGE_FRAGMENT_BIT;
    layout_ = make_set_layout(d, {{0, kImage, 1, kFs, nullptr}, {1, kImage, 1, kFs, nullptr}, {2, kImage, 1, kFs, nullptr},
                                  {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, kFs, nullptr}});   // written by the step that has it
    if (!layout_) return false;
    const VkPushConstantRange push = {kFs, 0, kPushSize};
    pipe_layout_ = make_pipeline_layout(d, {layout_}, &push);
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    nearest_ = make_sampler(d, si);
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    linear_ = make_sampler(d, si);
    if (!pipe_layout_ || !nearest_ || !linear_) return false;
    if (shared.dev->create_buffer(16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, gfx::MemoryUse::GpuOnly, &no_exposure_, "own blurs: no exposure") != VK_SUCCESS) return false;
    VkShaderModule vs = make_module(d, kFinalVert, sizeof kFinalVert);
    bool ok = make(moving_, kBlurMovingFrag, sizeof kBlurMovingFrag, vs) && make(back_, kBlurTimeBackFrag, sizeof kBlurTimeBackFrag, vs) &&
              make(back_late_, kBlurTimeBackFrag, sizeof kBlurTimeBackFrag, vs) &&
              make(streaks_, kBlurStreaksFrag, sizeof kBlurStreaksFrag, vs) &&
              make(across_, kBlurSoftenFrag, sizeof kBlurSoftenFrag, vs) && make(down_, kBlurSoftenFrag, sizeof kBlurSoftenFrag, vs);
    for (uint32_t i = 0; i < 4; ++i) ok = ok && make(people_[i], kBlurPeopleFrag, sizeof kBlurPeopleFrag, vs, i == 3);
    drop(d, vs);
    return ok;
}

void Blurs::shutdown() {
    if (!shared_) return;
    gfx::Device& dev = *shared_->dev;
    const VkDevice d = dev.device();
    for (Step* s : {&moving_, &back_, &back_late_, &streaks_, &across_, &down_, &people_[0], &people_[1], &people_[2], &people_[3]}) {
        drop(d, s->pipe);
        s->sets.shutdown(d);
        *s = {};
    }
    drop(d, pipe_layout_);
    drop(d, linear_);
    drop(d, nearest_);
    drop(d, layout_);
    if (no_exposure_) dev.destroy_buffer(no_exposure_);
    no_exposure_ = {};
    for (gfx::Image& i : half_) {
        if (i) dev.destroy_image(i);
        i = {};
    }
    half_used_ = half_failed_ = 0;
    told_ = 0;
    turned_ = false;
    pulled_ = softened_ = false;
    shared_ = nullptr;
}

void Blurs::pass(const Context& c, Step& s, const gfx::Image& to, VkExtent2D area, bool over, std::initializer_list<VkImageView> images, const void* push) {
    const VkDescriptorSet set = s.sets[c.slot];
    VkDescriptorImageInfo infos[kImages];
    VkWriteDescriptorSet w[kImages];
    for (uint32_t i = 0; i < kImages; ++i) {      // what a step has no use for is the first one again
        infos[i] = {i ? nearest_ : linear_, i < images.size() ? images.begin()[i] : *images.begin(), kRead};
        w[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, i, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &infos[i], nullptr, nullptr};
    }
    vkUpdateDescriptorSets(shared_->dev->device(), kImages, w, 0, nullptr);
    image_barrier(c.cb, to.image, VK_IMAGE_ASPECT_COLOR_BIT, over ? kRead : VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0,
                  VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | (over ? VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT : 0));
    VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    ca.imageView = to.view;
    ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = over ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea.extent = area;
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    vkCmdBeginRendering(c.cb, &ri);
    const VkViewport viewport = {0, 0, static_cast<float>(to.extent.width), static_cast<float>(to.extent.height), 0, 1};
    vkCmdSetViewport(c.cb, 0, 1, &viewport);
    vkCmdSetScissor(c.cb, 0, 1, &ri.renderArea);
    vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s.pipe);
    vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_layout_, 0, 1, &set, 0, nullptr);
    vkCmdPushConstants(c.cb, pipe_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, kPushSize, push);
    vkCmdDraw(c.cb, 3, 1, 0, 0);
    vkCmdEndRendering(c.cb);
    image_barrier(c.cb, to.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, kRead, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                  VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, kReaders, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
}

const gfx::Image* Blurs::draw(Context& c, Step& s, std::initializer_list<VkImageView> images, const void* push, VkImageView also) {
    const gfx::Image* out = shared_->targets->take(*shared_, c.number, c.extent, *images.begin(), also);
    if (!out) return nullptr;
    pass(c, s, *out, c.area.extent, false, images, push);
    return out;
}

const gfx::Image* Blurs::moving(Context& c, const gfx::Image* picture, VkImageView depth, VkImageView motion) {
    if (!trails(*c.scene) || !c.area.extent.width || !c.area.extent.height) return picture;
    const Shutter& shutter = c.scene->effects->shutter;
    alignas(16) uint8_t push[kPushSize] = {};
    static_assert(sizeof(MovingPush) <= kPushSize);
    auto& p = *new (push) MovingPush;
    p.last[0] = static_cast<int32_t>(c.area.extent.width) - 1;
    p.last[1] = static_cast<int32_t>(c.area.extent.height) - 1;
    p.size[0] = static_cast<float>(c.extent.width);
    p.size[1] = static_cast<float>(c.extent.height);
    p.share = shutter.open / std::clamp(shutter.frame, 0.001f, 0.25f);
    p.points = std::min(shutter.points, kMostPoints);
    p.frame = static_cast<uint32_t>(c.number % 64);
    const gfx::Image* out = draw(c, moving_, {picture->view, depth, motion}, push);
    if (c.number - told_ >= 300 || !told_) {
        told_ = c.number;
        NXLOG_I("own", "motion blur: the way of 1/%.0f s from %u points, a frame of %.1f ms", 1 / shutter.open, p.points, shutter.frame * 1000);
    }
    return out ? out : picture;
}

const gfx::Image* Blurs::time_back(Context& c, const gfx::Image* picture) {
    const bool on = needs_people(*c.scene) && c.area.extent.width && c.area.extent.height;
    if (!std::exchange(turned_, on) && on) NXLOG_I("own", "time is turned back: people known %d", c.surface_image ? 1 : 0);
    return on ? turn(c, back_, picture, c.surface_image ? kKnown : kUnknown) : picture;
}

const gfx::Image* Blurs::time_back_late(Context& c, const gfx::Image* picture, VkImageView scene) {
    return needs_people(*c.scene) && c.area.extent.width && c.area.extent.height ? turn(c, back_late_, picture, kLate, scene) : picture;
}

const gfx::Image* Blurs::turn(Context& c, Step& s, const gfx::Image* picture, uint32_t people, VkImageView also) {
    const TimeBack& t = c.scene->effects->time_back;
    const ToneCurve& tone = c.scene->effects->tone;
    const auto dark = tone.wide ? turned(kBt709ToBt2020, t.dark) : t.dark, bright = tone.wide ? turned(kBt709ToBt2020, t.bright) : t.bright,
               tint = tone.wide ? turned(kBt709ToBt2020, t.tint) : t.tint;
    alignas(16) uint8_t push[kPushSize] = {};
    static_assert(sizeof(BackPush) <= kPushSize);
    auto& p = *new (push) BackPush;
    p.bright[3] = std::max(tone.white, 0.01f);
    for (int i = 0; i < 3; ++i) {
        p.dark[i] = dark[i] / p.bright[3];     // the two are light as the exposure leaves it, and the shader reckons in shares of white
        p.bright[i] = bright[i] / p.bright[3];
        p.tint[i] = 1 + (tint[i] - 1) * t.tint_share;
    }
    p.dark[3] = t.wash;
    const bool measured = !(c.exposure > 0) && c.exposure_buffer;
    p.tint[3] = measured ? 0.0f : surface_exposure(c);
    p.size[0] = static_cast<float>(c.extent.width);
    p.size[1] = static_cast<float>(c.extent.height);
    // Each wave ends as far beyond the corner as its edge needs, and a little more (the game's way).
    const float corner = 0.5f * std::hypot(p.size[0] / p.size[1], 1.0f), whole = t.parts[0] + t.parts[1] + t.parts[2], now = std::min(t.progress, 1.0f) * whole,
                rest = t.parts[0] + t.parts[1];
    p.waves[0] = (corner + 1.0f) * (t.parts[0] > 0 ? std::min(now / t.parts[0], 1.0f) : 1.0f);
    p.waves[1] = now > rest ? (corner + 0.5f) * std::min((now - rest) / t.parts[2], 1.0f) : 0.0f;
    p.people = people;
    bind_exposure(c, s, measured);
    const gfx::Image* out = draw(c, s, {picture->view, people == kKnown ? c.surface_image : picture->view}, push, also);
    return out ? out : picture;
}

void Blurs::bind_exposure(Context& c, Step& s, bool measured) {
    const VkDescriptorBufferInfo bi = {measured ? c.exposure_buffer : no_exposure_.buffer, 0, VK_WHOLE_SIZE};
    const VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s.sets[c.slot], 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &bi, nullptr};
    vkUpdateDescriptorSets(shared_->dev->device(), 1, &w, 0, nullptr);
}

void Blurs::people_glow(Context& c, const gfx::Image& scene) {
    if (!glows(*c.scene) || !c.surface_image || !c.area.extent.width || !c.area.extent.height) {
        if (half_[0] && c.number - half_used_ >= Targets::kFreeAfter)
            for (gfx::Image& i : half_) {
                shared_->retired->push(i, c.number);
                i = {};
            }
        return;
    }
    const VkExtent2D half = {std::max(c.extent.width / 2, 1u), std::max(c.extent.height / 2, 1u)},
                     area = {std::min((c.area.extent.width + 1) / 2, half.width), std::min((c.area.extent.height + 1) / 2, half.height)};
    if (!half_[1] || half_[0].extent.width != half.width || half_[0].extent.height != half.height) {
        if (half_failed_ && c.number - half_failed_ < Targets::kAgainAfter) return;
        for (gfx::Image& i : half_) shared_->retired->push(i, c.number);
        bool ok = true;
        for (gfx::Image& i : half_) {
            gfx::ImageDesc id;
            id.width = half.width;
            id.height = half.height;
            id.format = kSceneFormat;
            id.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
            id.name = "own glow over people";
            ok = ok && shared_->dev->create_image(id, &i) == VK_SUCCESS;
        }
        half_failed_ = ok ? 0 : c.number;
        if (!ok) {
            NXLOG_W("own", "no memory for the soft glow over people: left out");
            for (gfx::Image& i : half_) {
                shared_->retired->push(i, c.number);
                i = {};
            }
            return;
        }
        NXLOG_I("own", "soft glow over people: %.2f with contrast %.2f", c.scene->effects->people_glow.amount, c.scene->effects->people_glow.contrast);
    }
    half_used_ = c.number;
    const SoftGlow& glow = c.scene->effects->people_glow;
    const bool measured = !(c.exposure > 0) && c.exposure_buffer;
    alignas(16) uint8_t push[kPushSize] = {};
    static_assert(sizeof(PeoplePush) <= kPushSize);
    auto& p = *new (push) PeoplePush;
    p.contrast = std::max(glow.contrast, 1e-3f);
    p.exposure = measured ? 0.0f : surface_exposure(c);
    p.amount = glow.amount;
    for (uint32_t i = 0; i < 4; ++i) {            // by the curve, across, down, over people
        const gfx::Image &from = i ? half_[(i - 1) % 2] : scene, &to = i < 3 ? half_[i % 2] : scene;
        const VkExtent2D filled = i ? area : c.area.extent;
        p.limit[0] = (static_cast<float>(filled.width) - 0.5f) / static_cast<float>(from.extent.width);
        p.limit[1] = (static_cast<float>(filled.height) - 0.5f) / static_cast<float>(from.extent.height);
        p.step[0] = i == 1 ? 1 / static_cast<float>(half.width) : 0;
        p.step[1] = i == 2 ? 1 / static_cast<float>(half.height) : 0;
        p.kind = (i + 1) / 2;
        bind_exposure(c, people_[i], measured);
        pass(c, people_[i], to, i < 3 ? area : c.area.extent, i == 3, {from.view, c.surface_image}, push);
    }
}

VkImageView Blurs::streaks(Context& c, VkImageView picture) {
    const Streaks streaks = c.scene->effects ? c.scene->effects->streaks : Streaks{};
    if (!pulls(streaks) || !c.area.extent.width || !c.area.extent.height) {
        pulled_ = false;
        return picture;
    }
    alignas(16) uint8_t push[kPushSize] = {};
    static_assert(sizeof(StreaksPush) <= kPushSize);
    auto& p = *new (push) StreaksPush;
    p.center[0] = streaks.center[0];
    p.center[1] = c.viewport.height < 0 ? streaks.center[1] : 1 - streaks.center[1];   // the picture's first row is its top or its bottom
    p.size[0] = static_cast<float>(c.extent.width);
    p.size[1] = static_cast<float>(c.extent.height);
    p.limit[0] = (static_cast<float>(c.area.extent.width) - 0.5f) / p.size[0];
    p.limit[1] = (static_cast<float>(c.area.extent.height) - 0.5f) / p.size[1];
    p.least = std::min(streaks.points, kMostPoints);
    p.most = std::max(p.least, kMostStreak);
    p.part = streaks.strength * kPull * static_cast<float>(streaks.points - 1) / static_cast<float>(streaks.points);   // above 1 it goes on beyond the point
    p.spacing = kSpacing;
    const gfx::Image* out = draw(c, streaks_, {picture}, push);
    if (!std::exchange(pulled_, true))
        NXLOG_I("own", "streaks: strength %.2f, %u points, towards %.2f %.2f", streaks.strength, streaks.points, streaks.center[0], streaks.center[1]);
    return out ? out->view : picture;
}

VkImageView Blurs::soften(Context& c, VkImageView picture) {
    const Soften soft = c.scene->effects ? c.scene->effects->soften : Soften{};
    const float variance = c.scene->effects ? variance_of(*c.scene->effects, c.extent.height) : 0.0f;
    if (!(variance > 0) || !c.area.extent.width || !c.area.extent.height) {
        softened_ = false;
        return picture;
    }
    if (!std::exchange(softened_, true)) NXLOG_I("own", "a soft picture: radius %.2f, %u times", soft.radius, soft.repeats);
    alignas(16) uint8_t push[kPushSize] = {};
    static_assert(sizeof(SoftenPush) <= kPushSize);
    auto& p = *new (push) SoftenPush;
    const float size[2] = {static_cast<float>(c.extent.width), static_cast<float>(c.extent.height)};
    p.limit[0] = (static_cast<float>(c.area.extent.width) - 0.5f) / size[0];
    p.limit[1] = (static_cast<float>(c.area.extent.height) - 0.5f) / size[1];
    p.fall = 0.5f / variance;
    p.pairs = std::clamp(static_cast<uint32_t>(std::ceil(1.5f * std::sqrt(variance))), 1u, kMostPairs);   // three times the deviation
    p.step[0] = 1 / size[0];
    const gfx::Image* out = draw(c, across_, {picture}, push);
    if (!out) return picture;
    p.step[0] = 0;
    p.step[1] = 1 / size[1];
    out = draw(c, down_, {out->view}, push);
    return out ? out->view : picture;
}

}  // namespace nxrt::own
