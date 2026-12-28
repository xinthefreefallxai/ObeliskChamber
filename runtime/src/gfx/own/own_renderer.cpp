// SPDX-License-Identifier: GPL-3.0-or-later
// Our own renderer (own_renderer.h): the frame's targets, the camera, and the order in which the parts run.
#include "own_renderer.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <exception>
#include <functional>
#include <optional>
#include <string>
#include <utility>

#include "nxrt/config.h"
#include "nxrt/log.h"
#include "own_orders.h"
#include "nxrt/own_effects.h"
#include "own_pipelines.h"

namespace nxrt::own {
namespace {
constexpr const char* kTag = "own";
constexpr auto kLookAgain = std::chrono::milliseconds(500);   // while a scene waits for its pipelines: one is tried, up to the first that it lacks. A guess
constexpr VkPipelineStageFlags2 kReaders = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;   // of the finished targets
constexpr VkPipelineStageFlags2 kDepthReaders = kReaders | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT;   // particles look at its corners
constexpr float kSky[4] = {0.267f, 0.428f, 0.647f, 1.0f};   // linear, until the sky is drawn

// Takes a move of the picture in clip space out of a world-to-clip matrix, or puts it in.
void move_picture(float* clip, float x, float y) {
    for (int i = 0; i < 4; ++i) {
        clip[i] += x * clip[12 + i];
        clip[4 + i] += y * clip[12 + i];
    }
}

// The camera's place: the point whose clip x, y and w are 0 (three planes that meet there). False for a view without one (parallel rays).
bool camera_place(const float* m, float out[3]) {
    const float *a = m, *b = m + 4, *c = m + 12;
    const double bc[3] = {double(b[1]) * c[2] - double(b[2]) * c[1], double(b[2]) * c[0] - double(b[0]) * c[2], double(b[0]) * c[1] - double(b[1]) * c[0]};
    const double ca[3] = {double(c[1]) * a[2] - double(c[2]) * a[1], double(c[2]) * a[0] - double(c[0]) * a[2], double(c[0]) * a[1] - double(c[1]) * a[0]};
    const double ab[3] = {double(a[1]) * b[2] - double(a[2]) * b[1], double(a[2]) * b[0] - double(a[0]) * b[2], double(a[0]) * b[1] - double(a[1]) * b[0]};
    const double det = a[0] * bc[0] + a[1] * bc[1] + a[2] * bc[2];
    if (std::abs(det) < 1e-12) return false;
    for (int i = 0; i < 3; ++i) out[i] = static_cast<float>(-(a[3] * bc[i] + b[3] * ca[i] + c[3] * ab[i]) / det);
    return true;
}

// What is far away in the middle of this picture was not in the last one, so at least half of this one is new. Some of the game's cameras jump
// without telling. A camera without perspective has no such middle.
bool looks_away(const float* now, const float* last) {
    const float *a = now, *b = now + 4;    // the way on which clip x and y stay 0: not the camera's axis when the lens is shifted
    const double ahead[3] = {double(a[1]) * b[2] - double(a[2]) * b[1], double(a[2]) * b[0] - double(a[0]) * b[2], double(a[0]) * b[1] - double(a[1]) * b[0]};
    const auto along = [&](const float* row) { return row[0] * ahead[0] + row[1] * ahead[1] + row[2] * ahead[2]; };
    const double front = along(now + 12);
    if (front == 0) return false;
    const double w = front < 0 ? -along(last + 12) : along(last + 12);
    return !(std::abs(along(last)) <= w && std::abs(along(last + 4)) <= w);
}

// Others drew on our images, in a way that is not known here.
void after_others(VkCommandBuffer cb) {
    VkMemoryBarrier2 b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.memoryBarrierCount = 1;
    di.pMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cb, &di);
}
}  // namespace

void bind_shared(Context& c, const Shared& shared, VkPipelineLayout layout) {
    const VkDescriptorSet textures = shared.textures->set(c), light = shared.lighting->set(c);
    vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &c.frame_set, 0, nullptr);
    if (textures) vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 1, 1, &textures, 0, nullptr);
    vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 2, 1, &light, 0, nullptr);
}

VkImageView Shared::cube(uint64_t handle) const {
    if (!handle) return VK_NULL_HANDLE;
    const VkImageView ours = cubes ? cubes->view(handle) : VK_NULL_HANDLE;
    return ours ? ours : probe ? probe(handle) : VK_NULL_HANDLE;
}

VkPipelineLayout part_layout(const Shared& shared, VkDescriptorSetLayout own, const VkPushConstantRange* push) {
    std::vector<VkDescriptorSetLayout> sets = {shared.frame_layout, shared.textures->layout(), shared.lighting->layout()};
    if (own) sets.push_back(own);
    return make_pipeline_layout(shared.dev->device(), sets, push);
}

bool Renderer::init(gfx::Device& dev, ResolveProbe probe, VkImageView (*flat)(uint64_t)) {
    if (ready_) return true;
    shared_.dev = &dev;
    shared_.probe = probe;
    shared_.flat = flat;
    barriers_for(dev);
    if (!pipelines_open()) open_pipelines(dev, "");
    const PipelineCounts before = pipeline_counts();
    const uint32_t failed = failed_parts();
    const uint64_t refusals = dev.memory_refusals();
    pipelines_again();
    try {
        ready_ = start();
    } catch (const std::exception& e) {   // mostly out of memory: what was made so far goes, and it is not half used later
        NXLOG_E(kTag, "%s", e.what());
        no_memory(e);
    }
    if (dev.memory_refusals() != refusals) no_memory(VK_ERROR_OUT_OF_DEVICE_MEMORY);   // for a picture or a buffer
    if (pipelines_short() && ++short_starts_ < 4 && ready_) {   // what is missing would be missing for good. After three times without it
        NXLOG_W(kTag, "no memory for all that is ours: the renderer starts later");
        ready_ = false;
    }
    if (pipelines_stopped()) ready_ = false;   // parts that were still to start only seem to have failed
    if (!ready_) {
        const bool later = pipelines_short() || pipelines_stopped();
        shutdown();
        if (later) set_failed_parts(failed);
        return false;
    }
    pipelines_again();
    short_starts_ = 0;                    // the next one, with another back end, has its tries again
    const PipelineCounts now = pipeline_counts();
    NXLOG_I(kTag, "started with %u pipelines in %.1f ms, %u of them out of our cache, %u took 1 ms or more", now.made - before.made, now.ms - before.ms, now.kept - before.kept, now.slow - before.slow);
    if (now.unsaid != before.unsaid) NXLOG_I(kTag, "the driver does not say of %u pipelines whether our cache had them", now.unsaid - before.unsaid);
    return true;
}

bool Renderer::start() {
    gfx::Device& dev = *shared_.dev;
    shared_.textures = &textures_;
    shared_.lighting = &lighting_;
    shared_.retired = &retired_;
    shared_.targets = &targets_;
    VkDevice d = dev.device();
    auto fail = [&](const char* what) {
        NXLOG_E(kTag, "%s failed: the own renderer is off", what);
        return false;
    };
    shared_.frame_layout = make_set_layout(d, {{0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_ALL, nullptr}});
    if (!shared_.frame_layout || !frame_sets_.init(d, shared_.frame_layout, {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1}}, kSlots)) return fail("the frame's set");
    for (uint32_t i = 0; i < kSlots; ++i) {
        gfx::Buffer& b = frame_uniforms_[i];
        if (dev.create_buffer(sizeof(FrameUniforms), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, gfx::MemoryUse::Upload, &b, "own frame") != VK_SUCCESS || !b.mapped)
            return fail("the frame's buffer");
        const VkDescriptorBufferInfo bi = {b.buffer, 0, VK_WHOLE_SIZE};
        VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = frame_sets_[i];
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        w.pBufferInfo = &bi;
        vkUpdateDescriptorSets(d, 1, &w, 0, nullptr);
    }
    if (!dev.features().ubo_robustness)
        NXLOG_W(kTag, "this card has no guard for vertices that are read beyond the end of a mesh. The game's own meshes have no such index");
    if (!textures_.init(shared_)) return false;     // it has said why
    if (!lighting_.init(shared_)) return fail("lighting");
    if (!final_.init(shared_)) return fail("the final picture");
    if (cubes_.init(shared_)) shared_.cubes = &cubes_;
    seen_copy_.init(shared_);
    // Prebuild the solid variants before any part can request a person mask partway through play.
    // No extra formats on the ordinary pipelines and no images until the first request.
    if (config_get_str("gfx", "own_surface_view", "").empty()) {
        shared_.surfaces = surfaces_.init(shared_);
        if (!shared_.surfaces) {
            NXLOG_E(kTag, "surfaces could not start: no screen shadows or people mask");
            part_failed("surfaces");
        }
    }
    can_smooth_ = part_enabled("smooth") && smooth_.init(shared_);
    if (can_smooth_) shared_.motion_layout = smooth_.motion_layout();
    else if (part_enabled("smooth")) NXLOG_E(kTag, "smoothing could not start: the edges stay hard");
    can_overlay_ = overlay_.init(shared_);
    if (!can_overlay_) return fail("the picture for late effects");
    can_focus_ = part_enabled("smooth") && focus_.init(shared_);
    if (!can_focus_ && part_enabled("smooth")) NXLOG_E(kTag, "the focus blur could not start: all stays sharp");
    can_blur_ = part_enabled("smooth") && blurs_.init(shared_);
    if (!can_blur_ && part_enabled("smooth")) NXLOG_E(kTag, "the blurs of movement could not start: they are left out");
    for (auto make : {make_world_part, make_characters_part, make_lines_part, make_crowd_part, make_effects_part, make_particles_part, make_cover_part}) {
        std::unique_ptr<Part> p = make();
        if (!part_enabled(p->name())) continue;
        parts_.push_back(std::move(p));       // first, so that a throwing init is cleaned up with the others
        if (!parts_.back()->init(shared_)) {
            // It draws things of the scene, and a picture without them is worse than the game's. Not so the cover: without it the game draws those battles.
            if (parts_.back()->name() != std::string_view("cover")) return fail(parts_.back()->name());
            NXLOG_E(kTag, "the %s part could not start: it is left out", parts_.back()->name());
            part_failed(parts_.back()->name());
            parts_.back()->shutdown();
            parts_.pop_back();
        }
    }
    for (auto& p : std::exchange(more_, {})) {
        parts_.push_back(std::move(p));
        if (!parts_.back()->init(shared_)) return fail(parts_.back()->name());
    }
    shared_.surfaces = shared_.surfaces && !part_unavailable("surfaces");
    return true;
}

void Renderer::shutdown() {
    ready_ = false;
    end_orders();
    if (!shared_.dev) return;
    gfx::Device& dev = *shared_.dev;
    open_.reset();
    between_ = {};
    waits_ = false;
    shown_ = false;
    without_marks_ = 0;
    others_ = false;
    for (auto& p : parts_) p->shutdown();
    parts_.clear();
    final_.shutdown(shared_);
    smooth_.shutdown();
    surfaces_.shutdown();
    focus_.shutdown();
    blurs_.shutdown();
    overlay_.shutdown();
    can_smooth_ = can_focus_ = can_blur_ = can_overlay_ = surfaces_later_ = false;
    again_at_ = tried_again_ = 0;
    in_vain_ = 0;
    last_ = {};
    lost_ = Restart::First;
    guides_ = {};
    cubes_.shutdown();
    lighting_.shutdown(shared_);
    textures_.shutdown(shared_);
    targets_.shutdown(dev);
    retired_.all(dev);
    for (gfx::Buffer& b : frame_uniforms_) {
        if (b) dev.destroy_buffer(b);
        b = {};
    }
    frame_sets_.shutdown(dev.device());
    seen_copy_.shutdown();
    drop(dev.device(), shared_.frame_layout);
    close_pipelines();
    if (color_) dev.destroy_image(color_);
    if (depth_) dev.destroy_image(depth_);
    color_ = depth_ = {};
    no_targets_ = no_behind_ = no_behind_depth_ = no_late_depth_ = {};   // the next start asks for them at once
    if (behind_color_) dev.destroy_image(behind_color_);
    if (behind_depth_) dev.destroy_image(behind_depth_);
    if (late_depth_) dev.destroy_image(late_depth_);
    if (marks_) dev.destroy_image(marks_);
    if (before_marks_) dev.destroy_image(before_marks_);
    behind_color_ = behind_depth_ = late_depth_ = marks_ = before_marks_ = {};
    shared_ = {};
}

void Renderer::try_again() {
    pipelines_again();
    again_at_ = 0;
    for (auto& p : parts_) p->try_again();
    final_.try_again();
    smooth_.try_again();
    if (std::exchange(surfaces_later_, false)) shared_.surfaces = !part_unavailable("surfaces");
}

void Renderer::ahead() {
    const OrderAhead usual;
    for (const Round round : {Round::Main, Round::Small})
        for (auto& p : parts_) p->ahead(round);
    final_.ahead(shared_);
}

void Renderer::discard() {
    lighting_.discard();
    cubes_.discard();
    final_.discard();
    seen_copy_.discard();
    smooth_.discard();
    for (auto& p : parts_) p->discard();
    lost_ = open_ || last_.moved ? Restart::Dropped : Restart::First;
    open_.reset();
    others_ = between_.color != nullptr;  // our barrier may be among them
    last_ = {};                           // the smoothing starts anew
}

bool Renderer::targets(VkExtent2D extent) {
    if (color_ && depth_ && color_.extent.width == extent.width && color_.extent.height == extent.height && !shared_.dev->picture_withdrawn("own scene colour")) return true;
    retired_.push(color_, frame_);
    retired_.push(depth_, frame_);
    color_ = depth_ = {};
    if (no_targets_.waits(frame_, extent)) return false;
    gfx::ImageDesc id;
    id.width = extent.width;
    id.height = extent.height;
    id.format = kSceneFormat;
    id.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    id.name = "own scene colour";
    std::string why;
    if (shared_.dev->create_image(id, &color_, &why) != VK_SUCCESS) {
        NXLOG_E(kTag, "%ux%u colour target: %s. The game's picture stays for a while", extent.width, extent.height, why.c_str());
        color_ = {};
        return no_targets_.note(false, frame_, extent);
    }
    id.format = kDepthFormat;
    id.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    id.name = "own scene depth";
    if (shared_.dev->create_image(id, &depth_, &why) != VK_SUCCESS) {
        NXLOG_E(kTag, "%ux%u depth target: %s. The game's picture stays for a while", extent.width, extent.height, why.c_str());
        retired_.push(color_, frame_);    // meanwhile others can have its memory
        color_ = depth_ = {};
        return no_targets_.note(false, frame_, extent);
    }
    return no_targets_.note(true, frame_, extent);
}

bool Renderer::behind_targets(VkExtent2D extent, bool color, bool depth, bool late) {
    gfx::ImageDesc id;
    id.width = extent.width;
    id.height = extent.height;
    const auto ready = [&](gfx::Image& image, uint64_t& used, NotMade& failed, VkFormat format, const char* name) {
        used = frame_;
        if (image && image.extent.width == extent.width && image.extent.height == extent.height) return true;
        retired_.push(image, frame_);
        image = {};
        const bool before = failed.at && failed.size.width == extent.width && failed.size.height == extent.height;
        if (failed.waits(frame_, extent)) return false;   // not again each frame
        id.format = format;
        id.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        if (format == kDepthFormat) id.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        else if (seen_copy_.ready()) id.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        id.name = name;
        std::string why;
        if (shared_.dev->create_image(id, &image, &why) == VK_SUCCESS) {
            failed = {};
            return true;
        }
        if (!failed.at) NXLOG_E(kTag, "%s, %ux%u: %s. Until there is memory optional effects are left out and water missing a required copy keeps the game's picture", name, extent.width, extent.height, why.c_str());
        image = {};
        // At a new size the memory of the old pictures comes back a few frames later. That is waited for, then longer.
        failed = {frame_, extent, before ? kPipelineRetry : kSlots + 1};
        return false;
    };
    return (!color || ready(behind_color_, behind_used_, no_behind_, kSceneFormat, "own scene behind")) && (!depth || ready(behind_depth_, behind_depth_used_, no_behind_depth_, kDepthFormat, "own depth behind")) &&
           (!late || ready(late_depth_, late_depth_used_, no_late_depth_, kDepthFormat, "own depth behind the later stages"));
}

bool Renderer::marks_targets(VkExtent2D extent) {
    marks_used_ = frame_;
    if (marks_ && before_marks_ && marks_.extent.width == extent.width && marks_.extent.height == extent.height) return true;
    gfx::ImageDesc id;
    id.width = extent.width;
    id.height = extent.height;
    id.format = marks_format(shared_.dev->physical());
    id.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    for (gfx::Image* i : {&marks_, &before_marks_}) {
        retired_.push(*i, frame_);
        *i = {};
    }
    for (gfx::Image* i : {&marks_, &before_marks_}) {
        id.name = i == &marks_ ? "own scene for the game's marks" : "own scene before the game's marks";
        std::string why;
        if (shared_.dev->create_image(id, i, &why) == VK_SUCCESS) continue;
        if (!std::exchange(no_marks_, true)) NXLOG_E(kTag, "%s, %ux%u: %s. Where the game draws marks its own picture is shown until there is memory", id.name, extent.width, extent.height, why.c_str());
        *i = {};
        retired_.push(marks_, frame_);
        return false;
    }
    no_marks_ = false;
    return true;
}

// Between two passes: the scene's colour (not null), its depth into depth_to (not null) or both as they are now, for what is drawn over it. They are
// attachments before and after. air: shaders read them before and after.
void Renderer::copy_behind(Context& c, const gfx::Image* color, const gfx::Image* depth_to, bool air) {
    constexpr VkPipelineStageFlags2 kDepth = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
    constexpr VkAccessFlags2 kDepthUse = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    constexpr VkAccessFlags2 kColorUse = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    struct Copy {
        VkImage from, to;
        VkImageAspectFlags aspect;
        VkImageLayout attached;
        VkPipelineStageFlags2 stage;
        VkAccessFlags2 use;
    };
    Copy both[2];
    uint32_t count = 0;
    if (color)
        both[count++] = {color->image, behind_color_.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                         VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, kColorUse};
    if (depth_to) both[count++] = {depth_.image, depth_to->image, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, kDepth, kDepthUse};
    const std::span<const Copy> copies(both, count);
    constexpr VkPipelineStageFlags2 kCopy = VK_PIPELINE_STAGE_2_COPY_BIT;
    for (const Copy& i : copies) {
        image_barrier(c.cb, i.from, i.aspect, air ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : i.attached, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                      air ? kReaders : i.stage, air ? 0 : i.use, kCopy, VK_ACCESS_2_TRANSFER_READ_BIT);
        // The last use of a copy: read by shaders, or the depth written by Stage::MarksOver, in this frame or an earlier one.
        image_barrier(c.cb, i.to, i.aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kReaders | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | i.stage,
                      i.aspect == VK_IMAGE_ASPECT_DEPTH_BIT ? VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT : 0, kCopy, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    }
    for (const Copy& i : copies) {
        VkImageCopy region = {};
        region.srcSubresource = region.dstSubresource = {i.aspect, 0, 0, 1};
        // Depth is copied whole: not every device can copy a part of it.
        const VkExtent2D part = i.aspect == VK_IMAGE_ASPECT_DEPTH_BIT ? c.extent : c.area.extent;
        region.extent = {part.width, part.height, 1};
        vkCmdCopyImage(c.cb, i.from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, i.to, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    }
    for (const Copy& i : copies) {
        if (air)
            image_barrier(c.cb, i.from, i.aspect, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, kCopy, 0,
                          kDepthReaders, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        else
            image_barrier(c.cb, i.from, i.aspect, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, i.attached, kCopy, 0, i.stage, i.use);
        image_barrier(c.cb, i.to, i.aspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, kCopy, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                      kDepthReaders, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }
    c.behind_color = color ? behind_color_.view : VK_NULL_HANDLE;
    c.behind_depth = depth_to ? depth_to->view : VK_NULL_HANDLE;
}

// None: the game had this picture's camera one frame after the last one we drew, so nothing is missing in between and it is the same view.
Restart Renderer::restart(const Last& now, bool pause) const {
    const auto same = [](VkExtent2D a, VkExtent2D b) { return a.width == b.width && a.height == b.height; };
    if (!last_.scene.world || last_.number + 1 != now.number) return lost_;
    if (last_.top_first != now.top_first || !same(last_.render, now.render) || !same(last_.out, now.out) || !same(last_.area, now.area)) return Restart::Size;
    if (last_.working != now.working) return Restart::Colors;
    const Scene& s = *now.scene.world;
    const SceneMarks marks = now.scene.marks();
    if (marks.anew) return Restart::Anew;
    if (marks.cut) return Restart::Cut;       // the game goes on smoothing here. Two cameras have nothing in common, so we don't
    if (pause) return Restart::Pause;
    if (s.has_previous && std::memcmp(s.previous_view_projection, last_.scene.world->view_projection, sizeof s.view_projection)) return Restart::View;
    return looks_away(now.still, last_.still) ? Restart::Away : Restart::None;
}

static void keep_covered_scene(const Sight& sight) {
    if (!sight.battle || !sight.battle->refused.exchange(true))
        NXLOG_W(kTag, "could not finish a scene with hidden ground, keeping the game's picture for this battle");
}

// Something in the scene has no pipeline, as it was refused, or there was no memory for it. Ours is not shown while that is in view. A battle with hidden
// ground stays with the game's picture for good after the first. Memory can be there again in the next frame.
bool Renderer::refused(const Open& open) {
    if (!open.c.refused && !open.c.no_memory) return false;
    refused_ = true;
    no_memory_ = open.c.no_memory;
    by_driver_ = open.c.refused == kByDriver;
    if (const auto& sight = open.now.scene.world->sight; sight && open.c.refused) keep_covered_scene(*sight);
    return true;
}

VkImageView Renderer::record(VkCommandBuffer cb, uint32_t slot, const FrameScene& scene, VkExtent2D extent, bool top_first, VkImageView game,
                             Resolve resolve, ResolveTexture texture, const Output& out, const Smoothing& smoothing) {
    return begin(cb, slot, scene, extent, top_first, game, resolve, texture, smoothing, false, false) ? finish(open_->c.cb, out) : VK_NULL_HANDLE;
}

const Between* Renderer::scene(VkCommandBuffer cb, uint32_t slot, const FrameScene& scene, VkExtent2D extent, bool top_first, VkImageView game,
                               Resolve resolve, ResolveTexture texture, const Smoothing& smoothing, bool hold_air) {
    if (!begin(cb, slot, scene, extent, top_first, game, resolve, texture, smoothing, true, hold_air)) return nullptr;
    Open& o = *open_;
    final_.measure(o.c, shared_, o.color->view);
    const auto half = [](uint32_t size) { return static_cast<float>(size) * 0.5f; };
    const float* theirs = o.now.scene.world->jitter;
    // Before the others draw: it follows the depth of our own things.
    if (o.moves) o.motion = smooth_.motion(o.c, o.c.ground_depth, o.now.still, frame_uniforms_[o.c.slot], o.followed, o.trails);
    if (lacks() || refused(o)) {
        open_.reset();
        return nullptr;
    }
    others_ = true;
    between_ = {o.color, o.ground, o.motion ? &smooth_.motion_image() : nullptr,
                can_blur_ && o.c.surface_image && Blurs::needs_people(scene) ? &surfaces_.surface_picture() : nullptr,
                o.c.surface_image ? &surfaces_.surface_picture() : nullptr, o.c.area, o.c.exposure, o.c.exposure_buffer, {o.jitter[0], o.jitter[1]},
                {theirs[0] * half(depth_.extent.width), theirs[1] * half(depth_.extent.height) * o.uniforms.jitter[3]}, top_first};
    if (hold_air && marks_targets({o.color->extent.width, o.color->extent.height})) between_.marks = &marks_, between_.before_marks = &before_marks_;
    return &between_;
}

bool Renderer::begin(VkCommandBuffer cb, uint32_t slot, const FrameScene& scene, VkExtent2D extent, bool top_first, VkImageView game, Resolve resolve,
                     ResolveTexture texture, const Smoothing& smoothing, bool between, bool hold_air) {
    guides_ = {};
    kept_ = true;
    refused_ = by_driver_ = looks_ = no_memory_ = false;
    if (const uint64_t asked = orders_asked(); asked != asked_) {
        asked_ = asked;
        lighting_.discard();              // the last one lacked something: sun maps without all that throws a shadow. The eye goes on as if it had not been there
        lost_ = open_ || last_.moved ? Restart::Dropped : Restart::First;
        last_ = {};
    }
    (void)others_are_through(cb);
    if (open_) {                          // the last one was not finished
        open_.reset();
        last_ = {};
        lost_ = Restart::Unfinished;
    }
    // The scene and its textures can fail even before the cover part gets a chance to draw.
    struct CoverCheck {
        Renderer& own;
        const Sight* pending;
        int before = std::uncaught_exceptions();   // one costs this frame, not the cover of the whole battle: a part that the queue refuses, say
        void loading() {
            if (pending && pending->battle && pending->battle->retry_loading(pending->frame, SightBattle::Clock::now(), SightBattle::Side::Replay)) {
                if (!pending->battle->warned.exchange(true)) NXLOG_W(kTag, "hidden ground: waiting for scene inputs, keeping the game's picture");
                pending = nullptr;
            }
        }
        ~CoverCheck() { if (pending && std::uncaught_exceptions() == before && !own.lacks() && !own.no_memory_) keep_covered_scene(*pending); }
    } cover_check{*this, scene.world ? scene.world->sight.get() : nullptr};
    if ((waits_ = orders_waiting())) {     // the scene may have changed to one that needs none of them
        const auto now = std::chrono::steady_clock::now();
        if (now < look_at_) return false;
        look_at_ = now + kLookAgain;
        waits_ = false;
        looks_ = true;
        orders_look();
    }
    if (cover_check.pending && !scene.world->things()) {
        cover_check.pending = nullptr;   // a loading graph does not spend a retry
        return false;
    }
    if (!ready_ || !resolve || !scene.world || !scene.world->shows() || !extent.width || !extent.height) return false;
    ++frame_;
    retired_.collect(*shared_.dev, frame_, kSlots);
    if (pipelines_short()) {
        if (!again_at_) {
            in_vain_ = tried_again_ && frame_ - tried_again_ < kPipelineRetry ? std::min(in_vain_ + 1, 5u) : 0;
            again_at_ = frame_ + (kPipelineRetry << in_vain_);
        }
        if (frame_ >= again_at_) {
            try_again();
            tried_again_ = frame_;
        }
    }
    const bool smooth = can_smooth_ && smoothing.upscaler != render_status::Backend::Unknown, moves = smooth || (can_smooth_ && can_blur_ && Blurs::trails(scene));
    const VkExtent2D render = smooth && smoothing.render.width && smoothing.render.height
                                  ? VkExtent2D{std::min(smoothing.render.width, extent.width), std::min(smoothing.render.height, extent.height)}
                                  : extent;
    if (final_.waits(frame_, extent) || !targets(render)) {   // no memory for the pictures
        no_memory_ = true;
        return false;
    }
    auto open = std::make_unique<Open>();

    // The game's jitter goes: ours fits the size we draw at, and without smoothing the picture has to stand still.
    FrameUniforms& u = open->uniforms;
    static_assert(sizeof u.clip == sizeof scene.world->view_projection);
    std::memcpy(u.clip, scene.world->view_projection, sizeof u.clip);
    move_picture(u.clip, -scene.world->jitter[0], -scene.world->jitter[1]);
    camera_place(u.clip, u.eye);
    Last& now = open->now = {scene, {}, render, extent, {game ? render.width / 2 : render.width, render.height}, top_first, frame_};
    lighting_.select_light(now.scene, frame_);
    std::memcpy(now.still, u.clip, sizeof now.still);
    std::copy_n(u.eye, 3, now.eye);
    if (scene.effects) now.working = to_working(scene.effects->tone);   // without the picture's settings Final turns nothing back
    const Restart gap = restart(now, smoothing.pause), why = !moves ? Restart::None : last_.moved ? gap : lost_;
    lost_ = Restart::First;
    const bool on = moves && why == Restart::None;
    const bool water = scene.world->surfaces.reflection.enabled() && !scene.world->water_draws.empty();
    const bool follow_water = water && can_smooth_ && gap == Restart::None && scene.world->view_id && scene.world->view_id == last_.scene.world->view_id;
    std::memcpy(u.previous, on || (!moves && follow_water) ? last_.still : now.still, sizeof u.previous);
    const float width = static_cast<float>(render.width), height = static_cast<float>(render.height);
    float (&jitter)[2] = open->jitter;
    u.jitter[3] = top_first ? -1.0f : 1.0f;
    if (smooth && !smooth_.waits(frame_, render, extent, smoothing.upscaler)) {   // without smoothing the picture has to stand still
        Smooth::jitter(frame_, render, extent, jitter);
        u.jitter[0] = 2.0f * jitter[0] / width;
        u.jitter[1] = 2.0f * jitter[1] / height * u.jitter[3];
        if (smoothing.upscaler != render_status::Backend::Bilinear)
            u.jitter[2] = std::log2(width / static_cast<float>(extent.width));   // textures as sharp as the finished picture shows them
        move_picture(u.clip, u.jitter[0], u.jitter[1]);
    }
    u.screen[0] = width;
    u.screen[1] = height;
    u.screen[2] = 1.0f / width;
    u.screen[3] = 1.0f / height;
    u.eye[3] = scene.world->width ? width / static_cast<float>(scene.world->width) : 1.0f;
    for (int i = 0; i < 9; ++i) u.working[i / 3 * 4 + i % 3] = now.working[i];

    Context& c = open->c;
    c.cb = cb;
    c.slot = slot % kSlots;
    c.number = frame_;
    c.scene = &now.scene;
    c.uniforms = &u;
    c.frame_set = frame_sets_[c.slot];
    c.motion = moves;
    c.may_lack_marks = shown_;
    c.temporal = smooth && smoothing.upscaler != render_status::Backend::Bilinear;
    c.stats.restart = why;
    if (on) c.stats.step = std::hypot(now.eye[0] - last_.eye[0], now.eye[1] - last_.eye[1], now.eye[2] - last_.eye[2]);
    c.before = on ? &last_.scene : nullptr;
    c.wants_running = on && c.temporal;
    c.eye_before = on ? last_.eye : nullptr;
    c.previous_camera = gap == Restart::None ? last_.still : nullptr;
    c.extent = render;
    // Clip space y is up. The first row is the top of the picture or its bottom, as in the picture it replaces.
    c.viewport = {0, top_first ? height : 0, width, top_first ? -height : height, 0, 1};
    c.area.extent = now.area;
    lookups_.begin();
    c.resolve = {resolve, &lookups_};
    c.texture = texture;
    c.parts = parts_;
    VkRenderingAttachmentInfo colors[3] = {};
    const bool shadows = shared_.surfaces && part_enabled("surfaces");
    if (!shadows && !warned_marks_ && scene.effects && scene.effects->particles && !scene.effects->particles->marks.empty()) {
        NXLOG_W(kTag, "surfaces disabled or unavailable: projected marks are not drawn");
        warned_marks_ = true;
    }
    SurfaceSettings settings;
    if (shadows) {
        settings = scene.world->surfaces;
        if (settings.contact.opacity > 0 && (!now.scene.light || !Surfaces::has_caster(now.scene))) settings.contact.opacity = 0;
        u.working[11] = 1.0f + settings.contact.opacity;
        u.working[3] = settings.corners.direct;
        u.working[7] = settings.corners.tint;
    }
    if (shared_.cubes) cubes_.prepare(c, now.working, now.scene.light ? lighting_.dome(c, *now.scene.light) : VK_NULL_HANDLE);
    final_.prepare(c, shared_);
    c.beside = &open->beside;
    for (auto& p : parts_) p->prepare_beside(c);
    textures_.prepare(c);
    if (now.scene.light && now.scene.light->land.mask) c.land_mask = textures_.texture(c, now.scene.light->land.mask);
    for (auto& p : parts_) p->prepare(c);
    if (c.waiting_for_pattern) {
        cover_check.loading();
        last_ = {};
        return false;
    }
    bool late_edges = false;
    if (shared_.surfaces) {
        const bool edges = std::any_of(parts_.begin(), parts_.end(), [&](const auto& p) { return p->wants_edges(c); });
        const bool people = between || edges || (can_blur_ && (Blurs::needs_people(scene) || Blurs::glows(scene))) || Final::wants_contrast(scene) ||
                            std::any_of(parts_.begin(), parts_.end(), [&](const auto& p) { return p->wants_people(c); });
        c.surfaces = surfaces_.prepare(c, settings, colors + 1, people, shadows);
        late_edges = edges && !scene.world->early_edges;
        if (c.surfaces && shadows && !surfaces_.shadows()) {
            // A rejected projection still gets a mask. Keep capsule shading in the solid pass.
            u.working[11] = 0;
        }
    }
    std::memcpy(frame_uniforms_[c.slot].mapped, &u, sizeof u);
    shared_.dev->flush_buffer(frame_uniforms_[c.slot]);
    // Tried while a frame waits (looks_), and it lacks something: the rest of it is not drawn for nothing. What else it needs is asked for when nothing is waited for.
    if ((looks_ && lacks()) || !textures_.finish(c)) {
        refused_ = no_memory_ = c.no_memory;
        last_ = {};
        return false;
    }
    const auto plain_solids = [&] {
        NXLOG_W(kTag, "a pipeline could not write the surface images: no screen shadows, people mask or projected marks");
        warned_marks_ = true;
        if (pipelines_short()) surfaces_later_ = true;   // try_again
        else part_failed("surfaces");
        shared_.surfaces = c.surfaces = false;
        surfaces_.retire(c);
        c.surfaces_failed = false;
    };
    if (c.surfaces && c.surfaces_failed && !lacks()) plain_solids();   // where one is not ready yet the scene is not shown
    for (auto& p : parts_) p->before_scene(c);
    lighting_.prepare(c);
    if (looks_ && lacks()) {
        last_ = {};
        return false;
    }
    const auto part_ends = [&](Early where) {
        cut(c, where);
        cb = c.cb;
    };
    final_.measure(c, shared_, VK_NULL_HANDLE);      // before the first draw: glow, people and the finished picture go by one exposure
    part_ends(Prepared);
    float reach = -1;
    for (const auto& p : parts_) reach = std::max(reach, p->reads_behind_color());
    const bool wants_behind = c.area.extent.width && std::any_of(parts_.begin(), parts_.end(), [](const auto& p) { return p->wants_behind(); }),
               behind = wants_behind && behind_targets(render, reach >= 0, true),
               // Only the ordinary water copies are mandatory. A flat sheet can fall back to its cubes.
               prepared_water = behind && water && !c.no_memory && std::any_of(parts_.begin(), parts_.end(), [&](const auto& p) { return p->prepare_water(c); }),
               follow = prepared_water && follow_water && c.water_follows && (!moves || on),
               reflect = prepared_water && (follow || reach >= 0 || behind_targets(render, true, false)),
               behind_color = behind && (reach >= 0 || (reflect && !follow)),
               air_behind = c.area.extent.width && std::any_of(parts_.begin(), parts_.end(), [](const auto& p) { return p->wants_air_behind(); }) && behind_targets(render, true, false),
               early_writes = c.area.extent.width && std::any_of(parts_.begin(), parts_.end(), [](const auto& p) { return p->writes_depth(Stage::AirEarly); }) && behind_targets(render, false, false, true),
               air_writes = c.area.extent.width && std::any_of(parts_.begin(), parts_.end(), [](const auto& p) { return p->writes_depth(Stage::Air); }) && behind_targets(render, false, false, true),
               marks_write = c.area.extent.width && std::any_of(parts_.begin(), parts_.end(), [](const auto& p) { return p->writes_depth(Stage::MarksOver); }) && behind_targets(render, false, false, true);
    if (wants_behind && !behind) c.no_memory = true;   // a lake or a sea would be missing
    if (behind_color_ && frame_ - behind_used_ > 600) retired_.push(behind_color_, frame_);
    if (behind_depth_ && frame_ - behind_depth_used_ > 600) retired_.push(behind_depth_, frame_);
    if (late_depth_ && frame_ - late_depth_used_ > 600) retired_.push(late_depth_, frame_);
    if (can_smooth_) smooth_.idle(frame_);
    if (marks_ && frame_ - marks_used_ > 600)
        for (gfx::Image* i : {&marks_, &before_marks_}) retired_.push(*i, frame_);

    constexpr VkPipelineStageFlags2 kDepthStages = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
    constexpr VkAccessFlags2 kDepthAccess = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    image_barrier(cb, color_.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                  kReaders | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,   // by a frame that ended early nobody has read it
                  VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    image_barrier(cb, depth_.image, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                  kDepthStages | kReaders, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, kDepthStages, kDepthAccess);
    VkRenderingAttachmentInfo& ca = colors[0];
    ca.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    VkRenderingAttachmentInfo da = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    ca.imageView = color_.view;
    ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    std::memcpy(ca.clearValue.color.float32, kSky, sizeof kSky);
    da.imageView = depth_.view;
    da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
    da.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    const auto wants = [&](Stage s) { return c.area.extent.width && std::any_of(parts_.begin(), parts_.end(), [&](const auto& p) { return p->wants(s, c); }); };
    const bool mist = wants(Stage::Mist), pulse = wants(Stage::Pulse), cover = mist || pulse || wants(Stage::Cover) || wants(Stage::Figures), marks = wants(Stage::Marks), figures_late = wants(Stage::FiguresLate), marks_late = wants(Stage::MarksLate);
    const bool cloth = c.area.extent.width && std::any_of(parts_.begin(), parts_.end(), [&](auto& p) { return p->in_cloth(c); }), swung = c.area.extent.width && std::any_of(parts_.begin(), parts_.end(), [&](auto& p) { return p->in_swung(c); }),
               on_top = cloth || cover || marks || figures_late || swung || marks_late;
    const bool early = c.area.extent.width && std::any_of(parts_.begin(), parts_.end(), [&](auto& p) { return p->in_air_early(c); });
    const bool fog = Final::wants_depth(scene), air = c.area.extent.width && std::any_of(parts_.begin(), parts_.end(), [&](auto& p) { return p->in_air(c); }),
               over = c.area.extent.width && std::any_of(parts_.begin(), parts_.end(), [&](auto& p) { return p->in_marks_over(c); }),
               late = can_overlay_ && c.area.extent.width && std::any_of(parts_.begin(), parts_.end(), [&](auto& p) { return p->in_overlay(c); }),
               soft = (can_focus_ && Focus::wanted(scene)) || (can_blur_ && Blurs::wanted(scene, extent)), keep_depth = reflect || fog || moves || early || air || over || late || between || soft || on_top;
    // The game has two depths: with water and what effects write, and without both, for marks, the lens and the upscaler. So neither hides the other. Here they
    // part with the first see-through thing, or with the first mark that something in the air comes after. Without memory for that they share one.
    const bool apart = (((marks || between) && (air || over)) || (marks_late && over)) && (behind || behind_targets(render, false, true));
    const VkAttachmentStoreOp last_depth = keep_depth ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
    da.storeOp = (behind || c.surfaces) ? VK_ATTACHMENT_STORE_OP_STORE : last_depth;
    da.clearValue.depthStencil = {0.0f, 0};
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea.extent = render;
    ri.layerCount = 1;
    ri.colorAttachmentCount = c.surfaces ? 3 : 1;
    ri.pColorAttachments = colors;
    ri.pDepthAttachment = &da;
    bool ask = behind_color && (!reflect || follow) && seen_copy_.asks(c);   // whether the graphics card finds out where it is seen
    if (ask) seen_copy_.start(c, reach);
    const Stats prepared = c.stats;
    vkCmdBeginRendering(cb, &ri);
    if (c.area.extent.width) {
        const auto parts = [&](Stage stage) {
            for (auto& p : parts_) {
                if (!p->in_scene(stage)) continue;
                vkCmdSetViewport(cb, 0, 1, &c.viewport);
                vkCmdSetScissor(cb, 0, 1, &c.area);
                p->draw(c, stage);
            }
        };
        const auto given_up = [&] { return lacks() ? looks_ : c.refused || c.no_memory; };   // it is not shown. One that lacks something goes on to ask for the rest, but for looks_
        const gfx::Image* ground = &depth_;     // the depth without people
        const auto draw = [&](Stage stage) {
            parts(stage);
            if (stage != Stage::Solid) return;
            // The corners of the scenery are looked for without the people in front of it. Without memory for that, what they hide has no corners.
            ground = &depth_;
            if (c.surfaces && !c.surfaces_failed && surfaces_.corners() && !given_up() && std::any_of(parts_.begin(), parts_.end(), [&](const auto& p) { return p->in_people(c); })) {
                vkCmdEndRendering(cb);
                ground = surfaces_.ground(c, depth_);
                const VkMemoryBarrier2 goes_on = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | kDepthStages,
                                                  VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | kDepthStages,
                                                  VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | kDepthAccess};
                VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                di.memoryBarrierCount = 1;
                di.pMemoryBarriers = &goes_on;
                vkCmdPipelineBarrier2(cb, &di);
                for (VkRenderingAttachmentInfo* i : {&colors[0], &colors[1], &colors[2], &da}) i->loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                vkCmdBeginRendering(cb, &ri);
            }
            parts(Stage::People);
            if (!(c.surfaces && c.surfaces_failed) && !given_up()) parts(Stage::SolidLit);   // else all of it comes again, or none
        };
        for (const Stage stage : {Stage::Solid, Stage::Sky, Stage::Transparent}) {
            const bool split_sky = behind || (c.surfaces && late_edges);
            if ((stage == Stage::Sky && c.surfaces) || (stage == Stage::Transparent && split_sky)) {
                vkCmdEndRendering(cb);
                if (stage == Stage::Sky) {
                    surfaces_.apply(c, color_, depth_, scene.world->early_edges, ground);
                    part_ends(Solids);
                } else {
                    if (c.surfaces && late_edges) surfaces_.late_edges(c, color_, depth_);
                    if (behind) copy_behind(c, behind_color && !ask ? &color_ : nullptr, &behind_depth_, false);
                    if (reflect && !given_up()) {
                        c.stats.water_full_copy = behind_color && !ask;
                        // Rays can land far outside the tiles seen through water. Motion here follows solid
                        // objects only. The later motion pass can reuse their transforms with its own depth.
                        if (can_smooth_) {
                            c.motion = true;
                            if (!moves && follow_water) {
                                c.before = &last_.scene;
                                c.eye_before = last_.eye;
                            }
                            for (auto& p : parts_) p->look_for_motion(c);
                            if (c.before && follow) {
                                bool followed = false;
                                const auto movers = c.stats.movers, swaying = c.stats.swaying;
                                // Only the reflection needs these movers without smoothing or trails.
                                // Use camera motion until a new vertex format is ready.
                                std::optional<OrderAhead> ahead;
                                if (!moves) ahead.emplace(Urgency::Soon);
                                if (smooth_.motion(c, c.behind_depth, now.still, frame_uniforms_[c.slot], followed, false, true))
                                    c.water_motion = smooth_.motion_view();
                                c.reuse_water_motion = c.water_motion && moves && !marks && !marks_late &&
                                    !(cloth && (wants(Stage::ClothDepth) || wants(Stage::ClothLines))) && !(can_blur_ && on && Blurs::trails(scene));
                                if (!c.reuse_water_motion) {
                                    c.stats.movers = movers;
                                    c.stats.swaying = swaying;
                                }
                            }
                            c.motion = moves;
                            if (!moves) {
                                c.before = nullptr;
                                c.eye_before = nullptr;
                            }
                        }
                        // A singular camera or missing motion memory can still invalidate the prediction.
                        if (follow && !c.water_motion && !c.behind_color && behind_targets(render, true, false)) {
                            copy_behind(c, &color_, nullptr, false);
                            c.behind_depth = behind_depth_.view;
                            c.stats.water_full_copy = true;
                            ask = false;
                        }
                        for (auto& p : parts_) p->trace_water(c);
                    }
                    if (!behind_color && !(c.surfaces && late_edges))      // else what reads the colour in between has waited for it: the next pass loads it
                        image_barrier(cb, color_.image, VK_IMAGE_ASPECT_COLOR_BIT, ca.imageLayout, ca.imageLayout, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                      VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                      VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
                    if (ask) {
                        seen_copy_.copy(c, color_, behind_color_);
                        c.behind_color = behind_color_.view;
                    }
                }
                ri.colorAttachmentCount = 1;
                ca.loadOp = da.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                da.storeOp = stage == Stage::Sky && split_sky ? VK_ATTACHMENT_STORE_OP_STORE : last_depth;
                vkCmdBeginRendering(cb, &ri);
            }
            if (given_up()) continue;
            draw(stage);
            if (stage == Stage::Sky && ask) {
                vkCmdSetViewport(cb, 0, 1, &c.viewport);
                vkCmdSetScissor(cb, 0, 1, &c.area);
                for (auto& p : parts_)
                    if (p->reads_behind_color() >= 0 && !seen_copy_test.nothing_seen) ask = p->draw_seen(c) && ask;
            }
            if (stage == Stage::Solid && c.surfaces && c.surfaces_failed && !lacks()) {
                // A world layout was first seen in this draw. Retry solids immediately with one cleared target.
                vkCmdEndRendering(cb);
                plain_solids();
                c.stats = prepared;
                ri.colorAttachmentCount = 1;
                ca.loadOp = da.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                image_barrier(cb, color_.image, VK_IMAGE_ASPECT_COLOR_BIT, ca.imageLayout, ca.imageLayout,
                              VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                              VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
                image_barrier(cb, depth_.image, VK_IMAGE_ASPECT_DEPTH_BIT, da.imageLayout, da.imageLayout,
                              kDepthStages, kDepthAccess, kDepthStages, kDepthAccess);
                vkCmdBeginRendering(cb, &ri);
                draw(stage);
            }
        }
    }
    vkCmdEndRendering(cb);
    image_barrier(cb, color_.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                  VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, kReaders,
                  VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    if (keep_depth)
        image_barrier(cb, depth_.image, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                      kDepthStages, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, kDepthReaders, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);

    if (water && !c.stats.water_rays && (c.no_memory || (prepared_water && !reflect)))
        for (auto& p : parts_) p->water_shortage(c);
    if (lacks() ? looks_ : refused(*open)) {
        if (!lacks()) cover_check.pending = nullptr;   // refused() has counted it
        last_ = {};
        return false;
    }
    // The place is nothing but a backdrop, water or fog in a mesh, and none of it could be drawn (its texture is not there): people in front of our
    // plain sky are not it. A view that has no such thing at all (Scene::open) is what it is, unless nothing is left of what there is to be seen in it.
    const auto nothing_drawn = [&] {
        lacks();                          // then that is why, and it is told so
        if (scene.world->things() ? !scene.world->draws.empty() || c.stats.see_through : c.stats.seen || !(c.stats.dropped || scene.world->lacking)) return false;
        last_ = {};
        return true;
    };
    if (!mist && nothing_drawn()) return false;
    if (reflect && can_smooth_ && scene.world->view_id)
        for (auto& p : parts_) p->keep_water(c, color_.view, depth_.view);

    if (can_blur_) {
        if (c.exposure_later && c.surface_image && Blurs::glows(scene)) final_.measure(c, shared_, color_.view);    // it needs this picture's exposure, and does not count in it
        blurs_.people_glow(c, color_);
    }
    c.lit = color_.view;
    c.mist = mist;
    // With see-through things in the view: from before them, as water has written since. It is the same whether marks and effects are there or not.
    c.ground_depth = !keep_depth ? VK_NULL_HANDLE : behind ? behind_depth_.view : depth_.view;
    c.scene_depth = keep_depth ? depth_.view : VK_NULL_HANDLE;
    const bool contrast = Final::wants_contrast(scene) && c.area.extent.width;
    // What moves with the scene must be in it before hot air bends it: laid over it afterwards, it stays where it is, and the edges before it do not.
    // The copy for what bends the picture itself is from before the hot air, as in the game.
    c.bends_later = scene.effects && scene.effects->haze.amount != 0 && c.area.extent.width && (mist || cloth || early || air_behind);
    if (contrast) {
        final_.measure(c, shared_, color_.view);
        final_.neighbourhood(c, shared_, color_.view, fog ? depth_.view : VK_NULL_HANDLE);
    }
    if (keep_depth && c.area.extent.width)
        for (auto& p : parts_) p->after_scene(c, depth_.view);
    // The fog goes on first: the depth fits only the scene as it was drawn. Where a step fails the scene is shown as it is.
    const bool glows = Final::wants_soft_glow(scene) && c.area.extent.width;
    const bool fog_first = contrast || (fog && (moves || early || air || over || late || between || soft || on_top || glows));
    // Where the exposure is not known: what follows is drawn by this picture's, in each frame, and none of it counts. The fog does not either, as in the game.
    if (fog_first || glows || scene.world->sight || on_top || early || air || over || late || between) final_.measure(c, shared_, color_.view);
    const gfx::Image* fogged = fog_first ? final_.fogged(c, shared_, color_, fog ? depth_.view : VK_NULL_HANDLE) : nullptr;
    std::reference_wrapper<const gfx::Image> whole = fogged ? *fogged : color_;
    if (!fogged) c.bends_later = false;                  // then the last step does it
    const auto bend = [&] {
        if (!c.bends_later) return;
        if (const gfx::Image* bent = final_.bent(c, shared_, whole, color_, depth_.view)) whole = *bent;
    };
    if (fog && !fogged) c.fog_buffer = VK_NULL_HANDLE;   // nothing takes fog of its own then: the last step lays it over all
    bool ground_apart = behind;
    // The light through the mouth of a cave is that of the opening with the sheet of fog in it, and lies over both. In other scenes this records nothing.
    const auto openings = [&] {
        if (!mist || !fogged || !scene.effects || !scene.effects->rim.of_picture) return;
        c.lit = whole.get().view;
        for (auto& p : parts_) p->after_mist(c, depth_.view);
        final_.openings(c, shared_, whole, depth_.view);
    };
    // The soft glow is that of what is there with the cover, and lies under the shapes behind walls.
    const auto shapes = [&] {
        if (!glows) return;
        final_.soft_glow(c, shared_, whole);
        if (wants(Stage::Figures)) draw_stages(c, whole, {Stage::Figures}, nullptr);
    };
    // The corners of some smoke look up the sun's shadow. What made the maps and the clouds has only waited for the pixels' readers so far.
    const auto corners_look = [](const std::shared_ptr<const ParticleKind>& k) { return k && k->look.flags & ParticleLook::kLit && k->look.more & ParticleLook::kShadowTwice; };
    if (scene.effects && scene.effects->particles && std::ranges::any_of(scene.effects->particles->kinds, corners_look)) {
        VkMemoryBarrier2 corners = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        corners.srcStageMask = kReaders;
        corners.dstStageMask = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT;
        corners.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        VkDependencyInfo dep = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.memoryBarrierCount = 1;
        dep.pMemoryBarriers = &corners;
        vkCmdPipelineBarrier2(cb, &dep);
    }
    if (cloth || early || air_behind) {
        if (mist) draw_stages(c, whole, {Stage::Mist}, nullptr);
        if (cloth) {
            if (wants(Stage::ClothDepth)) {
                draw_stages(c, whole, {Stage::ClothDepth}, &depth_);
                if (behind) draw_stages(c, whole, {Stage::ClothDepth}, &behind_depth_);
            }
            draw_over(c, whole, Stage::Cloth, &Part::in_cloth, false, false, false, false);
            // The lines around them hide marks, and nothing in the air. Without memory for that they are left out.
            if (wants(Stage::ClothLines) && (behind || behind_targets(render, false, true))) {
                if (!behind) copy_behind(c, nullptr, &behind_depth_, true);
                ground_apart = true;
                c.ground_depth = behind_depth_.view;
                draw_stages(c, whole, {Stage::ClothLines}, &behind_depth_);
            }
        }
        openings();
        if (air_behind) copy_behind(c, &whole.get(), nullptr, true);   // once, and here: what bends the picture shows no cover and no marks, whenever it is drawn
        if (early) draw_over(c, whole, Stage::AirEarly, &Part::in_air_early, air_behind, early_writes, false, air || over);
        bend();
        if (glows && (pulse || wants(Stage::Cover))) draw_stages(c, whole, {Stage::Pulse, Stage::Cover}, nullptr);
        if (!glows && (pulse || wants(Stage::Cover) || wants(Stage::Figures))) draw_stages(c, whole, {Stage::Pulse, Stage::Cover, Stage::Figures}, nullptr);
    } else if (cover) {
        const bool apart_from_mist = mist && scene.effects && (scene.effects->rim.of_picture || c.bends_later);
        if (apart_from_mist) {
            draw_stages(c, whole, {Stage::Mist}, nullptr);
            openings();
            bend();
            if (glows && (pulse || wants(Stage::Cover))) draw_stages(c, whole, {Stage::Pulse, Stage::Cover}, nullptr);
            if (!glows && (pulse || wants(Stage::Cover) || wants(Stage::Figures))) draw_stages(c, whole, {Stage::Pulse, Stage::Cover, Stage::Figures}, nullptr);
        } else if (glows) draw_stages(c, whole, {Stage::Mist, Stage::Pulse, Stage::Cover}, nullptr);
        else draw_stages(c, whole, {Stage::Mist, Stage::Pulse, Stage::Cover, Stage::Figures}, nullptr);
    }
    shapes();
    if (mist && nothing_drawn()) return false;
    if (scene.world->sight && (!c.stats.hidden_ground || (fog && !fogged))) {
        // The cover asks a picture of the surfaces where people are, and one for the fog lies under it.
        no_memory_ = c.stats.hidden_ground ? final_.no_fogged(frame_, render) : scene.world->sight->mask && shared_.surfaces && surfaces_.no_memory();
        last_ = {};
        return false;
    }
    if (cover_check.pending && !lacks() && !c.refused && !c.no_memory) cover_check.pending->battle->shown.store(true);
    cover_check.pending = nullptr;
    if (apart && !ground_apart) copy_behind(c, nullptr, &behind_depth_, true);
    if (apart) c.ground_depth = behind_depth_.view;
    open->ground = c.ground_depth == behind_depth_.view && c.ground_depth ? &behind_depth_ : &depth_;
    if (marks) draw_stages(c, whole, {Stage::Marks}, open->ground);
    open->smoothing = smoothing;
    open->game = game;
    open->color = &whole.get();
    open->air = air;
    open->figures_late = figures_late;
    open->swung = swung;
    open->marks_late = marks_late;
    open->fog_later = fog && !fogged;
    open->smooth = smooth;
    open->moves = moves;
    open->marks_over = over;
    open->marks_write = marks_write;
    open->overlay = late;
    open->behind = air_behind;
    open->air_wrote = early && early_writes;
    open->air_writes = air_writes;
    open->on = on;
    open->trails = can_blur_ && on && Blurs::trails(scene);
    if (!hold_air) draw_air(*open);
    cut(c, Whole);
    // It records nothing: with the scene handed over in parts the graphics card draws meanwhile.
    if (c.motion && !reflect)
        for (auto& p : parts_) p->look_for_motion(c);
    open_ = std::move(open);
    return true;
}

// What is in the air, with the outlines under it and the marks over it. Outside a render pass, the scene and its depth in SHADER_READ_ONLY_OPTIMAL before and after.
void Renderer::draw_air(Open& open) {
    if (std::exchange(open.figures_late, false)) draw_stages(open.c, *open.color, {Stage::FiguresLate}, nullptr);
    if (std::exchange(open.swung, false)) draw_over(open.c, *open.color, Stage::Swung, &Part::in_swung, false, false, false, false, open.ground);
    if (std::exchange(open.air, false)) {
        draw_over(open.c, *open.color, Stage::Air, &Part::in_air, open.behind, open.air_writes, open.air_wrote, open.marks_over);
        open.air_wrote = open.air_wrote || open.air_writes;
    }
    if (std::exchange(open.marks_late, false)) draw_stages(open.c, *open.color, {Stage::MarksLate}, open.ground);
}

// Others may have drawn since we did: what they wrote is waited for, and what lies where may have changed with what they recorded. False: nobody did.
bool Renderer::others_are_through(VkCommandBuffer cb) {
    if (!std::exchange(others_, false)) return false;
    after_others(cb);
    lookups_.begin();
    return true;
}

void Renderer::air(VkCommandBuffer cb) {
    if (!open_ || !(open_->figures_late || open_->swung || open_->air || open_->marks_late)) return;
    (void)others_are_through(cb);
    open_->c.cb = cb;
    draw_air(*open_);
    others_ = true;
}

// One pass on a finished scene for the parts that want these stages. The scene and the depth are in SHADER_READ_ONLY_OPTIMAL before and after.
// depth: the one of what is solid, as an attachment. Null: none, and the shaders may read the scene's. In Stage::ClothLines they may read that too. In
// Stage::ClothDepth, without water, it is the scene's own.
void Renderer::draw_stages(Context& c, const gfx::Image& scene, std::initializer_list<Stage> stages, const gfx::Image* depth) {
    constexpr VkImageLayout kRead = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, kColor = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, kTested = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
    constexpr VkPipelineStageFlags2 kWrites = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                    kTests = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
    image_barrier(c.cb, scene.image, VK_IMAGE_ASPECT_COLOR_BIT, kRead, kColor, kReaders, 0, kWrites,
                  VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    if (depth)
        image_barrier(c.cb, depth->image, VK_IMAGE_ASPECT_DEPTH_BIT, kRead, kTested, kDepthReaders, 0, kTests,
                      VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
    VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}, da = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    ca.imageView = scene.view;
    ca.imageLayout = kColor;
    da.imageView = depth ? depth->view : VK_NULL_HANDLE;
    da.imageLayout = kTested;
    ca.loadOp = da.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    ca.storeOp = da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea.extent = c.extent;
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    ri.pDepthAttachment = depth ? &da : nullptr;
    const bool readable = !depth || *stages.begin() == Stage::ClothLines;   // whose attachment is always the other depth
    c.depth = readable ? depth_.view : VK_NULL_HANDLE;
    c.depth_layout = readable ? kRead : VK_IMAGE_LAYOUT_UNDEFINED;
    const VkImageView ground = c.ground_depth;
    if (depth) c.ground_depth = VK_NULL_HANDLE;   // the attachment, which nobody may read now
    vkCmdBeginRendering(c.cb, &ri);
    for (const Stage stage : stages) {
        for (auto& p : parts_) {
            if (!p->wants(stage, c)) continue;
            vkCmdSetViewport(c.cb, 0, 1, &c.viewport);
            vkCmdSetScissor(c.cb, 0, 1, &c.area);
            p->draw(c, stage);
        }
    }
    vkCmdEndRendering(c.cb);
    c.depth = VK_NULL_HANDLE;
    c.ground_depth = ground;
    image_barrier(c.cb, scene.image, VK_IMAGE_ASPECT_COLOR_BIT, kColor, kRead, kWrites, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, kReaders, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    if (depth)
        image_barrier(c.cb, depth->image, VK_IMAGE_ASPECT_DEPTH_BIT, kTested, kRead, kTests, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, kDepthReaders,
                      VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
}

// Draws on a finished scene. It and the depth are in SHADER_READ_ONLY_OPTIMAL before and after. behind: c.behind_color is the copy made before Stage::AirEarly.
// writes: the depth is written, but only in a copy: what follows needs the scene's own, which the shaders read meanwhile.
// goes_on: with the copy that an earlier stage of this frame has written, so that stage hides this one too. kept: a later one goes on with this one's.
// ground: the depth to test and to read in place of the scene's own, for one that writes none.
void Renderer::draw_over(Context& c, const gfx::Image& scene, Stage stage, bool (Part::*wanted)(const Context&) const, bool behind, bool writes, bool goes_on, bool kept, const gfx::Image* ground) {
    constexpr VkImageLayout kRead = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, kWrite = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
    constexpr VkPipelineStageFlags2 kTests = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                                    kShaders = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    constexpr VkAccessFlags2 kDepthWrite = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, kDepthUse = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | kDepthWrite;
    const bool copied = writes && !goes_on, apart = writes || goes_on;   // the attachment is the copy
    const gfx::Image& tested = ground ? *ground : depth_;
    const VkImageLayout attached = apart ? kWrite : VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL;
    if (copied) copy_behind(c, nullptr, &late_depth_, true);
    c.behind_color = behind ? behind_color_.view : VK_NULL_HANDLE;
    c.behind_depth = VK_NULL_HANDLE;
    if (!apart)
        image_barrier(c.cb, tested.image, VK_IMAGE_ASPECT_DEPTH_BIT, kRead, attached, kReaders, 0, kTests | kShaders,
                      VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    if (copied) {
        image_barrier(c.cb, late_depth_.image, VK_IMAGE_ASPECT_DEPTH_BIT, kRead, kWrite, kShaders, 0, kTests, kDepthUse);
    } else if (goes_on) {
        image_barrier(c.cb, depth_.image, VK_IMAGE_ASPECT_DEPTH_BIT, kRead, kRead, kDepthReaders, 0, kShaders, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        image_barrier(c.cb, late_depth_.image, VK_IMAGE_ASPECT_DEPTH_BIT, kWrite, kWrite, kTests, kDepthWrite, kTests, kDepthUse);
    }
    image_barrier(c.cb, scene.image, VK_IMAGE_ASPECT_COLOR_BIT, kRead, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, kReaders, 0,
                  VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}, da = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    ca.imageView = scene.view;
    ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = da.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    da.imageView = apart ? late_depth_.view : tested.view;
    da.imageLayout = attached;
    da.storeOp = !apart ? VK_ATTACHMENT_STORE_OP_NONE : kept ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea.extent = c.extent;
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    ri.pDepthAttachment = &da;
    c.depth = tested.view;
    c.depth_layout = apart ? kRead : attached;
    c.depth_writes = writes;
    c.to_scene[0] = 1 / static_cast<float>(c.extent.width);
    c.to_scene[1] = 1 / static_cast<float>(c.extent.height);
    c.to_scene[2] = c.to_scene[3] = 0;
    vkCmdBeginRendering(c.cb, &ri);
    for (auto& p : parts_) {
        if (!((*p).*wanted)(c)) continue;
        vkCmdSetViewport(c.cb, 0, 1, &c.viewport);
        vkCmdSetScissor(c.cb, 0, 1, &c.area);
        p->draw(c, stage);
    }
    vkCmdEndRendering(c.cb);
    c.depth = c.behind_color = c.behind_depth = VK_NULL_HANDLE;
    c.depth_writes = false;
    if (!apart)
        image_barrier(c.cb, tested.image, VK_IMAGE_ASPECT_DEPTH_BIT, attached, kRead, kTests | kShaders, 0, kDepthReaders, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    image_barrier(c.cb, scene.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, kRead, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                  VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, kReaders, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
}

bool Renderer::lacks() {
    if (!waits_ && orders_asked() != asked_) {
        waits_ = true;
        look_at_ = std::chrono::steady_clock::now() + kLookAgain;
    }
    return waits_;
}

VkImageView Renderer::finish(VkCommandBuffer cb, const Output& out) {
    const std::unique_ptr<Open> open = std::move(open_);
    if (!open) return VK_NULL_HANDLE;
    kept_ = false;
    const VkExtent2D render = open->now.render, extent = open->now.out;
    const bool top_first = open->now.top_first;
    const VkImageView game = open->game;
    Context& c = open->c;
    c.cb = cb;
    const bool others = others_are_through(cb);
    draw_air(*open);
    const gfx::Image* scene = open->color;
    VkImageView depth = open->fog_later ? depth_.view : VK_NULL_HANDLE;
    VkImageView picture = VK_NULL_HANDLE;
    bool on = open->on, smoothed_now = false, motion = false;
    if (open->moves) {
        motion = open->motion || smooth_.motion(c, c.ground_depth, open->now.still, frame_uniforms_[c.slot], open->followed, open->trails);
        if (on && !open->followed) {
            on = false;
            c.stats.restart = Restart::Camera;
        }
        // As in the game before the upscaler, so that it gets the trails too, and without one as well. Not across a cut, and not while nothing at all moves.
        if (open->trails && motion && on && (others || c.stats.movers || std::memcmp(c.uniforms->previous, open->now.still, sizeof open->now.still)))   // movers: people so far
            scene = blurs_.moving(c, scene, c.ground_depth, smooth_.motion_view());
        // What others drew in between keeps its motion where it wrote its depth. Below water too: this depth has the marks there as well.
        if (open->trails && motion && open->smooth) smooth_.motion_of_the_rest(c);
    }
    if (can_blur_) scene = blurs_.time_back(c, scene);
    if (open->marks_over) draw_over(c, *scene, Stage::MarksOver, &Part::in_marks_over, false, open->marks_write, open->air_wrote);
    picture = scene->view;
    if (open->smooth) {
        open->smoothing.peak = Final::brightest(out, c.scene->effects.get());
        const VkImageView smoothed = motion ? smooth_.record(c, scene->view, *open->ground, open->now.still, extent, open->smoothing, open->jitter, !on) : VK_NULL_HANDLE;
        if (smoothed) picture = smoothed;
        if (smoothed && smooth_.guides(c, open->now.still, guides_)) std::copy_n(open->jitter, 2, guides_.jitter);
        if (smoothed || render.width != extent.width || render.height != extent.height) depth = VK_NULL_HANDLE;
        smoothed_now = smoothed != VK_NULL_HANDLE;
    }
    stats_ = c.stats;
    Context f = c;                        // the finished picture's size
    f.before = nullptr;
    f.extent = extent;
    f.area.extent = {game ? extent.width / 2 : extent.width, extent.height};
    f.viewport = {0, top_first ? static_cast<float>(extent.height) : 0, static_cast<float>(extent.width),
                  top_first ? -static_cast<float>(extent.height) : static_cast<float>(extent.height), 0, 1};
    const float shake[2] = {smoothed_now ? open->jitter[0] / static_cast<float>(render.width) : 0, smoothed_now ? open->jitter[1] / static_cast<float>(render.height) : 0};
    // It works at the picture's size. A smaller scene that could not be smoothed is only enlarged by the last step.
    const bool whole = smoothed_now || (render.width == extent.width && render.height == extent.height);
    const VkImageView small = whole ? VK_NULL_HANDLE : picture;   // until something below gives one of the picture's size
    if (can_focus_ && whole) picture = focus_.record(f, picture, c.ground_depth, {render.width, render.height}, smoothed_now ? smooth_.motion_view() : VK_NULL_HANDLE, on, shake);
    Context s;                            // the late effects' picture
    if (open->overlay && overlay_.begin(f, c.ground_depth, c.scene_depth, shake, s)) {
        s.behind_color = open->behind ? behind_color_.view : VK_NULL_HANDLE;
        for (auto& p : parts_) {
            if (!p->in_overlay(s)) continue;
            vkCmdSetViewport(cb, 0, 1, &s.viewport);
            vkCmdSetScissor(cb, 0, 1, &s.area);
            p->draw(s, Stage::Overlay);
        }
        const gfx::Image* over = overlay_.end(f);
        if (can_blur_) over = blurs_.time_back_late(s, over, picture);
        picture = overlay_.lay(f, *over, picture);
        c.lacks_marks = c.lacks_marks || s.lacks_marks;
        stats_ = s.stats;
    } else {
        overlay_.idle(c.number);
    }
    if (can_blur_) picture = blurs_.streaks(f, picture);
    if (can_blur_) picture = blurs_.soften(f, picture);
    targets_.end(shared_, c.number);
    if (lacks() || refused(*open)) {
        kept_ = true;
        last_ = {};
        return VK_NULL_HANDLE;
    }
    const VkImageView finished = final_.record(f, shared_, picture, game, out, depth, smoothed_now, picture == small ? render : extent,
                                                picture == small ? open->now.area : f.area.extent);
    if (finished && looks_) orders_rest();
    if (finished && !std::exchange(shown_, true) && orders_on()) {
        const OrderAhead rare(Urgency::Rare);
        for (auto& p : parts_) p->ahead(Round::Rest);
    }
    stats_.without_marks = open->c.lacks_marks;
    if (open->c.lacks_marks) {
        without_marks_until_ = std::chrono::steady_clock::now();
        if (!without_marks_++) {
            without_marks_since_ = without_marks_until_;
            NXLOG_I(kTag, "marks on the ground or shadows from lamps are left out while their pipeline is made");
        }
    } else if (without_marks_) {
        NXLOG_I(kTag, "marks on the ground or shadows from lamps were left out in %u pictures, the last one %.0f ms after the first", std::exchange(without_marks_, 0),
                std::chrono::duration<double, std::milli>(without_marks_until_ - without_marks_since_).count());
    }
    last_ = std::move(open->now);         // the context is done with both
    last_.moved = motion;
    if (!finished) no_memory_ = final_.waits(f.number, f.extent);
    if (!finished && !no_memory_ && last_.scene.world && last_.scene.world->sight) keep_covered_scene(*last_.scene.world->sight);
    return finished;
}

}  // namespace nxrt::own
