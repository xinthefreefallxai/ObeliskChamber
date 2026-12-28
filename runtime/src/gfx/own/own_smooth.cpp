// SPDX-License-Identifier: GPL-3.0-or-later
// Smooth edges and upscaling (own_smooth.h).
#include "own_smooth.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <string>
#include <utility>

#include "extras/taau.h"
#include "extras/temporal.h"
#include "nxrt/log.h"
#include "own_pipelines.h"
#include "own_sky.h"

namespace nxrt::own {
namespace {
constexpr const char* kTag = "own";
using render_status::Backend;
#include "shaders/spv/final.vert.inc"
#include "shaders/spv/motion_camera.frag.inc"
#include "shaders/spv/smooth_guides.comp.inc"
#include "shaders/spv/smooth_mask.comp.inc"
#include "shaders/spv/smooth_mask_color.comp.inc"

constexpr float kFarthest = 1e9f;         // metres: said of a depth without an end
constexpr VkImageLayout kRead = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
constexpr VkPipelineStageFlags2 kReaders = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;

float halton(uint32_t i, uint32_t base) {
    float f = 1.0f, r = 0.0f;
    for (; i; i /= base) r += static_cast<float>(i % base) * (f /= static_cast<float>(base));
    return r;
}

// Rows. The inverse of the camera's matrix, in double precision: places in the world have large numbers.
using Matrix = std::array<double, 16>;
template <class T> bool invert(const T* m, Matrix& out) {
    double a[4][8] = {};
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) a[r][c] = m[r * 4 + c];
        a[r][4 + r] = 1;
    }
    for (int c = 0; c < 4; ++c) {
        int best = c;
        for (int r = c + 1; r < 4; ++r)
            if (std::abs(a[r][c]) > std::abs(a[best][c])) best = r;
        if (!(std::abs(a[best][c]) > 1e-12)) return false;
        std::swap(a[c], a[best]);
        for (int k = 7; k >= c; --k) a[c][k] /= a[c][c];
        for (int r = 0; r < 4; ++r)
            for (int k = 7; r != c && k >= c; --k) a[r][k] -= a[r][c] * a[c][k];
    }
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) out[r * 4 + c] = a[r][4 + c];
    return true;
}

// The camera without its jitter, for the SDKs and frame generation: its place, its lens and the way from this picture's clip space to the last one's and back.
// y goes up to the picture's first row, whichever way up it is drawn. A camera without a place or a depth that is not 1 near it is not told: the motion vectors have its way in them anyway.
bool tell_camera(const Context& c, const float* still, extras::TemporalCamera& f) {
    for (float* m : {f.view_to_clip, f.clip_to_view, f.clip_to_prev_clip, f.prev_clip_to_clip})
        for (int i = 0; i < 4; ++i) m[i * 5] = 1.0f;
    FrameUniforms u;
    float previous[16];
    std::memcpy(u.clip, still, sizeof u.clip);
    std::memcpy(u.eye, c.uniforms->eye, sizeof u.eye);
    std::memcpy(previous, c.uniforms->previous, sizeof previous);
    const bool moved = std::memcmp(previous, still, sizeof previous) != 0;
    if (c.uniforms->jitter[3] > 0)
        for (int i = 4; i < 8; ++i) u.clip[i] = -u.clip[i], previous[i] = -previous[i];
    const ViewRays rays = view_rays(u);
    const auto length = [](const float* v) { return std::hypot(static_cast<double>(v[0]), static_cast<double>(v[1]), static_cast<double>(v[2])); };
    const double ahead = length(u.clip + 12);          // clip w for one metre
    if (!rays.ok || !(ahead > 1e-9)) return false;
    const double near = rays.depth_scale / (1.0 - rays.depth_offset) / ahead, far = rays.depth_offset < 0 ? -rays.depth_scale / rays.depth_offset / ahead : kFarthest;
    if (!(near > 0 && near < far)) return false;
    const double wide = length(rays.right), high = length(rays.up);
    Matrix lens = {}, unlens, back = {}, there, inverse;
    for (int r = 0; r < 4; ++r) {
        const float* row = u.clip + 4 * r;
        for (int i = 0; i < 3; ++i) {
            lens[r * 4] += row[i] * (rays.right[i] / wide);
            lens[r * 4 + 1] += row[i] * (rays.up[i] / high);
            lens[r * 4 + 2] -= row[i] * (u.clip[12 + i] / ahead);
        }
    }
    lens[11] = rays.depth_scale;                       // all others are 0 at the camera's place
    if (!invert(lens.data(), unlens)) return false;
    if (moved) {
        if (!invert(u.clip, inverse)) return false;
        for (int r = 0; r < 4; ++r)
            for (int k = 0; k < 4; ++k)
                for (int j = 0; j < 4; ++j) back[r * 4 + k] += previous[r * 4 + j] * inverse[j * 4 + k];
        if (!invert(back.data(), there)) return false;
    }
    const auto tell = [](const Matrix& m, float (&to)[16]) {
        for (int i = 0; i < 16; ++i) to[i] = static_cast<float>(m[i % 4 * 4 + i / 4]);
    };
    tell(lens, f.view_to_clip);
    tell(unlens, f.clip_to_view);
    if (moved) {
        tell(back, f.clip_to_prev_clip);
        tell(there, f.prev_clip_to_clip);
    }
    f.near_z = static_cast<float>(near);
    f.infinite_far = !(far < kFarthest);
    f.far_z = f.infinite_far ? kFarthest : static_cast<float>(far);
    f.fov_y = static_cast<float>(2 * std::atan(high * ahead));
    f.aspect = static_cast<float>(wide / high);
    for (int i = 0; i < 3; ++i) {
        f.cam_pos[i] = u.eye[i];
        f.cam_right[i] = static_cast<float>(rays.right[i] / wide);
        f.cam_up[i] = static_cast<float>(rays.up[i] / high);
        f.cam_fwd[i] = static_cast<float>(u.clip[12 + i] / ahead);
    }
    return true;
}

// The SDKs do no ordering against our work, and the built-in pass leaves it to its caller.
void everything_before(VkCommandBuffer cb) {
    VkMemoryBarrier2 b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.memoryBarrierCount = 1;
    di.pMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cb, &di);
}
void layout(VkCommandBuffer cb, const gfx::Image& i, VkImageLayout from, VkImageLayout to) {
    image_barrier(cb, i.image, VK_IMAGE_ASPECT_COLOR_BIT, from, to, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                  VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
}
constexpr VkImageUsageFlags kMotionUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
constexpr VkImageUsageFlags kWorkUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
struct MaskPush {   // shaders/smooth_mask.comp
    float size[2];
    float middle[2];
    float exposure;
    uint32_t goes_on;
};
constexpr auto kImage = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kStorage = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
bool is_sdk(Backend b) { return b == Backend::Dlss || b == Backend::Fsr3 || b == Backend::Xess; }
}  // namespace

bool Smooth::init(const Shared& shared) {
    shared_ = &shared;
    const VkDevice d = shared.dev->device();
    motion_layout_ = make_set_layout(d, {{0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                                         {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}});
    if (!motion_layout_ ||
        !motion_sets_.init(d, motion_layout_, {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1}}, kSlots))
        return false;
    const VkPushConstantRange push = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16 * sizeof(float)};
    camera_layout_ = make_pipeline_layout(d, {motion_layout_}, &push);
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_ = make_sampler(d, si);
    PipelineDesc pd;
    pd.name = "motion of the camera";
    pd.layout = camera_layout_;
    pd.vs = make_module(d, kFinalVert, sizeof kFinalVert);
    pd.fs = make_module(d, kMotionCameraFrag, sizeof kMotionCameraFrag);
    pd.color = kMotionFormat;
    if (camera_layout_ && sampler_ && pd.vs && pd.fs) camera_ = make_pipeline(d, pd);
    drop(d, pd.vs);
    drop(d, pd.fs);
    mask_layout_ = make_set_layout(d, {{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                                       {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                                       {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                                       {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                                       {4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                                       {5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}});
    const VkPushConstantRange mask_push = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(MaskPush)};
    if (mask_layout_ && mask_sets_.init(d, mask_layout_, {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}}, kSlots))
        mask_pipe_layout_ = make_pipeline_layout(d, {mask_layout_}, &mask_push);
    mask_pipe_ = create_pipeline(d, mask_pipe_layout_, LocalModule(d, kSmoothMaskComp, sizeof kSmoothMaskComp), "light that runs, for the upscalers");
    if (mask_pipe_)                       // without it each has its own pass
        mask_color_pipe_ = create_pipeline(d, mask_pipe_layout_, LocalModule(d, kSmoothMaskColorComp, sizeof kSmoothMaskColorComp), "light that runs and the colour, for the upscalers");
    if (!mask_pipe_) NXLOG_W(kTag, "no mask of the light that runs: sparks and leaves can trail with DLSS, FSR 3 and XeSS");
    if (!camera_ || shared.dev->create_buffer(16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, gfx::MemoryUse::Upload, &no_exposure_, "own smoothing: no exposure") != VK_SUCCESS ||
        !no_exposure_.mapped)
        return false;
    std::memset(no_exposure_.mapped, 0, 16);
    shared.dev->flush_buffer(no_exposure_);
    return true;
}

void Smooth::shutdown() {
    if (!shared_) return;
    gfx::Device& dev = *shared_->dev;
    const VkDevice d = dev.device();
    drop(d, camera_);
    drop(d, camera_layout_);
    drop(d, sampler_);
    drop(d, mask_pipe_);
    drop(d, mask_color_pipe_);
    drop(d, guides_pipe_);
    drop(d, guides_layout_);
    guides_failed_ = false;
    drop(d, mask_pipe_layout_);
    water_ready_ = false;
    for (SlotSets* s : {&water_sets_, &motion_sets_, &taau_sets_, &prep_sets_, &color_sets_, &mask_sets_}) s->shutdown(d);
    drop(d, motion_layout_);
    drop(d, mask_layout_);
    for (gfx::Image* i : {&mask_[0], &mask_[1], &motion_, &history_[0], &history_[1], &inputs_[0], &inputs_[1], &inputs_[2], &output_}) {
        if (*i) dev.destroy_image(*i);
        *i = {};
    }
    if (no_exposure_) dev.destroy_buffer(no_exposure_);
    no_exposure_ = {};
    no_motion_ = no_inputs_ = no_output_ = no_history_ = no_mask_ = {};
    prep_ready_ = taau_ready_ = false;
    ran_ = told_ = Backend::Unknown;
    ran_at_ = prepared_at_ = marked_at_ = mask_used_ = 0;
    mask_ready_ = mask_empty_ = false;
    last_ = {};
    shared_ = nullptr;
}

void Smooth::jitter(uint64_t frame, VkExtent2D render, VkExtent2D out, float (&px)[2]) {
    // Eight places for each pixel of the picture, as the SDKs ask for.
    const double ratio = static_cast<double>(out.width) / std::max(render.width, 1u);
    const auto phases = static_cast<uint32_t>(std::clamp(std::ceil(8.0 * ratio * ratio), 8.0, 72.0));
    const uint32_t i = static_cast<uint32_t>(frame % phases) + 1;
    px[0] = halton(i, 2) - 0.5f;
    px[1] = halton(i, 3) - 0.5f;
}

bool Smooth::waits(uint64_t frame, VkExtent2D render, VkExtent2D out, Backend upscaler) const {
    if (!extras::Taau::get(*shared_->dev)) return true;    // without it there is no smoothing of any kind until the device goes
    return no_motion_.waits(frame, render) || (no_history_.waits(frame, out) && (!is_sdk(upscaler) || told_ == upscaler));
}

bool Smooth::image(const Context& c, gfx::Image& i, NotMade& none, VkExtent2D e, VkFormat f, VkImageUsageFlags usage, const char* name) {
    if (i && i.extent.width == e.width && i.extent.height == e.height && i.format == f) return true;
    shared_->retired->push(i, c.number);
    i = {};
    if (none.waits(c.number, e)) return false;
    gfx::ImageDesc id;
    id.width = e.width;
    id.height = e.height;
    id.format = f;
    id.usage = usage;
    id.name = name;
    std::string why;
    if (shared_->dev->create_image(id, &i, &why) == VK_SUCCESS) return true;
    NXLOG_E(kTag, "%s, %ux%u: %s", name, e.width, e.height, why.c_str());
    i = {};
    return none.note(false, c.number, e);
}

bool Smooth::motion(Context& c, VkImageView depth, const float* still, const gfx::Buffer& uniforms, bool& followed, bool trails, bool water) {
    if (!water && c.reuse_water_motion) {
        followed = true;     // the early pass already followed the camera and the movers
        c.stats.water_motion_reused = true;
        bool adding = false;
        for (auto& p : c.parts) {
            if (!p->late_motion()) continue;
            if (!adding) begin_motion(c, false);
            adding = true;
            p->draw_motion(c, water_sets_[c.slot]);
        }
        if (adding) end_motion(c);
        return true;
    }
    if (!image(c, motion_, no_motion_, c.extent, kMotionFormat, kMotionUsage, "own motion")) return false;
    // This frame's clip space, with its jitter, to the last frame's. The jitter moves x and y by a share of w, which is 1 here.
    Matrix inverse;
    float back[16] = {};
    const float *previous = c.uniforms->previous, *jitter = c.uniforms->jitter;
    const bool moved = std::memcmp(previous, still, 16 * sizeof(float)) != 0;
    followed = !moved || invert(still, inverse);
    if (water && !followed) return false;
    if (moved && followed) {
        for (int r = 0; r < 4; ++r) {
            double row[4] = {};
            for (int k = 0; k < 4; ++k)
                for (int j = 0; j < 4; ++j) row[k] += previous[r * 4 + j] * inverse[j * 4 + k];
            row[3] -= row[0] * jitter[0] + row[1] * jitter[1];
            for (int k = 0; k < 4; ++k) back[r * 4 + k] = static_cast<float>(row[k]);
        }
    } else {
        for (int r = 0; r < 4; ++r) back[r * 5] = 1.0f;   // it did not move
        back[3] = -jitter[0];
        back[7] = -jitter[1];
    }
    const VkDevice d = shared_->dev->device();
    if (water && !water_ready_) {
        water_ready_ = water_sets_.init(d, motion_layout_, {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1}}, kSlots);
        if (!water_ready_) {
            water_sets_.shutdown(d);
            NXLOG_W(kTag, "no motion for water, using the current scene");
            return false;
        }
    }
    const VkDescriptorSet set = water ? water_sets_[c.slot] : motion_sets_[c.slot];
    const VkDescriptorBufferInfo bi = {uniforms.buffer, 0, sizeof(FrameUniforms)};
    const VkDescriptorImageInfo ii = {sampler_, depth, kRead};
    const VkWriteDescriptorSet w[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &bi, nullptr},
                                       {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii, nullptr, nullptr}};
    vkUpdateDescriptorSets(d, 2, w, 0, nullptr);

    begin_motion(c, true);
    vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, camera_);
    vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, camera_layout_, 0, 1, &set, 0, nullptr);
    vkCmdPushConstants(c.cb, camera_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof back, back);
    vkCmdDraw(c.cb, 3, 1, 0, 0);
    if (c.before)
        for (auto& p : c.parts)
            if (!trails || p->own_trails()) p->draw_motion(c, set);
    end_motion(c);
    return true;
}

void Smooth::motion_of_the_rest(Context& c) {
    if (!c.before) return;
    begin_motion(c, false);
    for (auto& p : c.parts)
        if (!p->own_trails()) p->draw_motion(c, motion_sets_[c.slot]);
    end_motion(c);
}

void Smooth::begin_motion(Context& c, bool anew) {
    if (anew && c.water_motion) drawn_on_again(c.cb);
    image_barrier(c.cb, motion_.image, VK_IMAGE_ASPECT_COLOR_BIT, anew ? VK_IMAGE_LAYOUT_UNDEFINED : kRead, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                  VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                  VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT);
    VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    ca.imageView = motion_.view;
    ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = anew ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea.extent = c.extent;
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    vkCmdBeginRendering(c.cb, &ri);
    const VkRect2D all = {{0, 0}, c.extent};
    vkCmdSetViewport(c.cb, 0, 1, &c.viewport);
    vkCmdSetScissor(c.cb, 0, 1, &all);
}

void Smooth::end_motion(Context& c) {
    vkCmdEndRendering(c.cb);
    image_barrier(c.cb, motion_.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, kRead,
                  VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, kReaders, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
}

void Smooth::idle(uint64_t frame) {
    constexpr uint64_t kUnused = 600;     // frames
    const auto give_back = [&](gfx::Image& i) {
        shared_->retired->push(i, frame);
    };
    if (frame - prepared_at_ > kUnused) give_back(inputs_[1]), give_back(inputs_[2]);   // the copies for frame generation
    if (frame - mask_used_ > kUnused) give_back(mask_[0]), give_back(mask_[1]);
}

bool Smooth::prepare(Context& c, VkImageView color, VkImageView depth, bool alone) {
    if (prepared_at_ == c.number) return true;
    constexpr VkFormat kFormats[3] = {VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R32_SFLOAT, VK_FORMAT_R16G16_SFLOAT};
    constexpr const char* kNames[3] = {"own upscaler colour", "own upscaler depth", "own upscaler motion"};
    const int count = alone ? 1 : 3;
    for (int i = 0; i < count; ++i)
        if (!image(c, inputs_[i], no_inputs_, c.extent, kFormats[i], kWorkUsage, kNames[i])) return false;
    for (int i = 0; i < count; ++i) layout(c.cb, inputs_[i], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    extras::TaauPrepFrame p;
    p.color = color;
    p.out_color = inputs_[0].view;
    p.in_size[0] = static_cast<float>(c.extent.width);
    p.in_size[1] = static_cast<float>(c.extent.height);
    // A set of its own: the others still name the copies of depth and motion when these go back.
    if (alone) return extras::Taau::get(*shared_->dev)->record_prep_color(c.cb, color_sets_[c.slot], p);
    p.depth = depth;
    p.motion = motion_.view;
    p.depth_layout = kRead;
    p.out_depth = inputs_[1].view;
    p.out_motion = inputs_[2].view;
    p.mv_scale[0] = p.mv_scale[1] = 1.0f;
    extras::Taau::get(*shared_->dev)->record_prep(c.cb, prep_sets_[c.slot], p);
    prepared_at_ = c.number;
    return true;
}

bool Smooth::give_guides(Context& c, VkImageView depth) {
    if (prepared_at_ == c.number) return true;
    if (!guides_pipe_ && !guides_failed_) {     // only with frame generation
        const VkDevice d = shared_->dev->device();
        guides_layout_ = make_pipeline_layout(d, {extras::Taau::get(*shared_->dev)->prep_set_layout()});
        VkShaderModule cs = guides_layout_ ? make_module(d, kSmoothGuidesComp, sizeof kSmoothGuidesComp) : VK_NULL_HANDLE;
        if (cs) guides_pipe_ = create_pipeline(d, guides_layout_, cs, "depth and motion for frame generation");
        drop(d, cs);
        if (!guides_pipe_) drop(d, guides_layout_);
        guides_failed_ = !guides_pipe_;
    }
    if (!guides_pipe_) return false;
    if (!image(c, inputs_[1], no_inputs_, c.extent, VK_FORMAT_R32_SFLOAT, kWorkUsage, "own upscaler depth") ||
        !image(c, inputs_[2], no_inputs_, c.extent, VK_FORMAT_R16G16_SFLOAT, kWorkUsage, "own upscaler motion"))
        return false;
    for (int i = 1; i < 3; ++i) layout(c.cb, inputs_[i], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    const VkDescriptorSet set = prep_sets_[c.slot];
    const VkDescriptorImageInfo images[4] = {{sampler_, depth, kRead}, {sampler_, motion_.view, kRead}, {VK_NULL_HANDLE, inputs_[1].view, VK_IMAGE_LAYOUT_GENERAL}, {VK_NULL_HANDLE, inputs_[2].view, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet w[4];
    for (uint32_t i = 0; i < 4; ++i)
        w[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, i < 2 ? i + 1 : i + 2, 0, 1, i < 2 ? kImage : kStorage, &images[i], nullptr, nullptr};
    vkUpdateDescriptorSets(shared_->dev->device(), 4, w, 0, nullptr);
    vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_COMPUTE, guides_pipe_);
    vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_COMPUTE, guides_layout_, 0, 1, &set, 0, nullptr);
    vkCmdDispatch(c.cb, (c.extent.width + 7) / 8, (c.extent.height + 7) / 8, 1);
    prepared_at_ = c.number;
    return true;
}

// always: XeSS takes one in every frame or in none, so it is given an empty one.
const gfx::Image* Smooth::mask(Context& c, VkImageView color, const float (&jitter)[2], bool fresh, bool always, bool& colored) {
    bool goes_on = !fresh && marked_at_ && marked_at_ + 1 == c.number;
    const bool any = mask_pipe_ && (c.has_running || goes_on);
    if (!any && !always) return nullptr;
    for (gfx::Image& i : mask_) {
        const VkImage was = i.image;
        if (!image(c, i, no_mask_, c.extent, VK_FORMAT_R16G16_SFLOAT, kWorkUsage, "own upscaler mask")) return nullptr;   // Streamline does not know two channels of 8 bits: DLSS went on without the mask
        if (i.image == was && mask_ready_) continue;
        goes_on = mask_empty_ = false;
        layout(c.cb, i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    }
    mask_ready_ = true;
    mask_used_ = c.number;
    if (!any) {
        if (!std::exchange(mask_empty_, true)) {
            layout(c.cb, mask_[masked_], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
            const VkClearColorValue none = {};
            const VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdClearColorImage(c.cb, mask_[masked_].image, VK_IMAGE_LAYOUT_GENERAL, &none, 1, &all);
        }
        return &mask_[masked_];
    }
    // Both passes read the whole scene, so one does the work of the two.
    const bool with_color = !colored && mask_color_pipe_;
    if (with_color) layout(c.cb, inputs_[0], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    const gfx::Image &last = mask_[masked_], &next = mask_[masked_ ^ 1];
    layout(c.cb, next, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    const VkDescriptorSet set = mask_sets_[c.slot];
    const VkDescriptorImageInfo images[4] = {{sampler_, color, kRead}, {sampler_, motion_.view, kRead}, {sampler_, last.view, VK_IMAGE_LAYOUT_GENERAL}, {VK_NULL_HANDLE, next.view, VK_IMAGE_LAYOUT_GENERAL}},
                                prepared = {VK_NULL_HANDLE, inputs_[0].view, VK_IMAGE_LAYOUT_GENERAL};
    const VkDescriptorBufferInfo exposure = {c.exposure > 0 || !c.exposure_buffer ? no_exposure_.buffer : c.exposure_buffer, 0, sizeof(float)};
    VkWriteDescriptorSet w[6];
    for (uint32_t i = 0; i < 5; ++i)
        w[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, i, 0, 1, i < 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : i == 3 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                i < 4 ? &images[i] : nullptr, i < 4 ? nullptr : &exposure, nullptr};
    w[5] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 5, 0, 1, kStorage, &prepared, nullptr, nullptr};
    vkUpdateDescriptorSets(shared_->dev->device(), with_color ? 6 : 5, w, 0, nullptr);
    const MaskPush p = {{static_cast<float>(c.extent.width), static_cast<float>(c.extent.height)}, {0.5f + mask_jitter_[0] - jitter[0], 0.5f + mask_jitter_[1] - jitter[1]}, c.exposure, goes_on ? 1u : 0u};
    std::copy_n(jitter, 2, mask_jitter_);
    vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_COMPUTE, with_color ? mask_color_pipe_ : mask_pipe_);
    vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_COMPUTE, mask_pipe_layout_, 0, 1, &set, 0, nullptr);
    vkCmdPushConstants(c.cb, mask_pipe_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
    vkCmdDispatch(c.cb, (c.extent.width + 7) / 8, (c.extent.height + 7) / 8, 1);
    masked_ ^= 1;
    mask_empty_ = false;
    if (c.has_running) marked_at_ = c.number;
    colored = colored || with_color;
    return &next;
}

bool Smooth::guides(const Context& c, const float* still, Guides& out) const {
    if (prepared_at_ != c.number || ran_at_ != c.number) return false;
    out = {inputs_[1].image, inputs_[2].image, c.extent, {}, c.stats.fresh, {}};
    extras::TemporalCamera camera;
    if (tell_camera(c, still, camera)) out.camera = camera;
    return true;
}

// DLSS, FSR 3 or XeSS. The runtime's input pass copies the colour, without what is no number. They read the scene's own depth and motion, or, where frame generation
// asks for copies of these anyway, the copies.
bool Smooth::sdk(Context& c, VkImageView color, const gfx::Image& depth, const float* still, VkExtent2D out, const Smoothing& s, const float (&jitter)[2], bool fresh, float ms) {
    gfx::Device& dev = *shared_->dev;
    constexpr int kOurs = 1;              // a history of our own: the game's upscaler may run in the same frame
    extras::TemporalBackend* sdk = s.stand_in                    ? s.stand_in
                                   : s.upscaler == Backend::Fsr3 ? extras::temporal_ffx(&dev, kOurs)
                                   : s.upscaler == Backend::Xess ? extras::temporal_xess(&dev, kOurs)
                                                                 : extras::temporal_dlss(&dev, c.extent.width == out.width && c.extent.height == out.height, kOurs);
    if (!sdk) return false;
    if (!image(c, output_, no_output_, out, VK_FORMAT_R16G16B16A16_SFLOAT, kWorkUsage, "own upscaled")) return false;
    layout(c.cb, output_, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);

    const float width = static_cast<float>(c.extent.width), height = static_cast<float>(c.extent.height);
    const bool copies = s.guides || !extras::Taau::get(dev)->make_prep_color();
    if (copies ? !prepare(c, color, depth.view) : !image(c, inputs_[0], no_inputs_, c.extent, VK_FORMAT_R16G16B16A16_SFLOAT, kWorkUsage, "own upscaler colour")) return false;   // before the mask, which they can do without
    bool colored = copies;
    const gfx::Image* const masked = mask(c, color, jitter, fresh, s.upscaler == Backend::Xess, colored);
    if (!colored && !prepare(c, color, depth.view, true)) return false;
    everything_before(c.cb);

    const auto work = [](const gfx::Image& i, VkImageLayout layout = VK_IMAGE_LAYOUT_GENERAL, VkImageUsageFlags usage = kWorkUsage) {
        extras::TemporalImage t;
        t.image = i.image;
        t.view = i.view;
        t.format = i.format;
        t.width = i.extent.width;
        t.height = i.extent.height;
        t.usage = usage;
        t.layout = layout;
        return t;
    };
    extras::TemporalFrame f;
    f.color = work(inputs_[0]);
    f.depth = copies ? work(inputs_[1]) : work(depth, kRead, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    f.motion = copies ? work(inputs_[2]) : work(motion_, kRead, kMotionUsage);
    f.output = work(output_);
    if (masked) f.mask = work(*masked);
    f.render = c.extent;
    f.out = out;
    f.jitter_px[0] = jitter[0];
    f.jitter_px[1] = jitter[1];
    f.mv_scale[0] = width;
    f.mv_scale[1] = height;
    f.reset = fresh;
    f.frame_ms = ms;
    f.sharpness = s.sharpness;
    f.aspect = width / height;
    tell_camera(c, still, f);
    if (!sdk->evaluate(c.cb, f)) return false;
    layout(c.cb, output_, VK_IMAGE_LAYOUT_GENERAL, kRead);
    return true;
}

bool Smooth::built_in(Context& c, VkImageView color, VkImageView depth, VkExtent2D out, const Smoothing& s, const float (&jitter)[2], bool fresh) {
    if (!taau_ready_) {
        extras::Taau& taau = *extras::Taau::get(*shared_->dev);
        const VkDevice d = shared_->dev->device();
        taau_sets_.shutdown(d);
        knows_white_ = taau.exposed();
        if (!(knows_white_ ? taau_sets_.init(d, taau.exposed_set_layout(), {{kImage, 5}, {kStorage, 1}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}}, kSlots)
                           : taau_sets_.init(d, taau.set_layout(), {{kImage, 5}, {kStorage, 1}}, kSlots)))
            return false;
        taau_ready_ = true;
    }
    for (gfx::Image& i : history_) {
        const VkImage was = i.image;
        if (!image(c, i, no_history_, out, VK_FORMAT_R16G16B16A16_SFLOAT, kWorkUsage, "own history")) return false;
        fresh = fresh || i.image != was;
    }
    const gfx::Image &last = history_[next_ ^ 1], &next = history_[next_];
    layout(c.cb, last, fresh ? VK_IMAGE_LAYOUT_UNDEFINED : kRead, VK_IMAGE_LAYOUT_GENERAL);
    layout(c.cb, next, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    extras::TaauFrame f;
    f.color = color;
    f.depth = depth;
    f.depth_layout = kRead;
    f.motion = motion_.view;
    f.history_in = last.view;
    f.history_out = next.view;
    f.out = out;
    f.in_size[0] = static_cast<float>(c.extent.width);
    f.in_size[1] = static_cast<float>(c.extent.height);
    f.jitter[0] = jitter[0];
    f.jitter[1] = jitter[1];
    f.mv_scale[0] = f.mv_scale[1] = 1.0f;
    f.reset = fresh;
    f.depth_inverted = true;
    f.spatial = s.upscaler == Backend::Bilinear;
    f.max_weight = s.history_weight;
    f.exposure = c.exposure;
    f.white = c.scene->effects ? std::max(c.scene->effects->tone.white, 0.01f) : 1.0f;
    f.peak = s.peak;
    if (knows_white_) f.exposure_buffer = c.exposure > 0 || !c.exposure_buffer ? no_exposure_.buffer : c.exposure_buffer;
    f.running = c.wants_running && knows_white_;
    extras::Taau::get(*shared_->dev)->record(c.cb, taau_sets_[c.slot], f);
    layout(c.cb, last, VK_IMAGE_LAYOUT_GENERAL, kRead);
    layout(c.cb, next, VK_IMAGE_LAYOUT_GENERAL, kRead);
    next_ ^= 1;
    return true;
}

VkImageView Smooth::record(Context& c, VkImageView color, const gfx::Image& depth, const float* still, VkExtent2D out, const Smoothing& s, const float (&jitter)[2], bool fresh) {
    extras::Taau* taau = extras::Taau::get(*shared_->dev);
    if (!taau) return VK_NULL_HANDLE;
    if (!prep_ready_) {
        const VkDevice d = shared_->dev->device();
        for (SlotSets* sets : {&prep_sets_, &color_sets_}) {
            sets->shutdown(d);
            if (!sets->init(d, taau->prep_set_layout(), {{kImage, 3}, {kStorage, 3}}, kSlots)) return VK_NULL_HANDLE;
        }
        prep_ready_ = true;
    }
    const auto now = std::chrono::steady_clock::now();
    const float ms = static_cast<float>(std::clamp(std::chrono::duration<double, std::milli>(now - last_).count(), 1.0, 100.0));
    last_ = now;
    // Each has a history of its own, which must be of the last frame.
    const auto goes_on = [&](Backend b) { return !fresh && ran_ == b && ran_at_ + 1 == c.number; };
    const auto done = [&](Backend b, VkImageView v) {
        c.stats.fresh = !goes_on(b);
        if (c.stats.fresh && c.stats.restart == Restart::None) c.stats.restart = Restart::Upscaler;
        c.stats.smoothed = true;
        ran_ = b;
        ran_at_ = c.number;
        if (s.guides && !give_guides(c, depth.view)) prepare(c, color, depth.view);   // the built-in one took the scene's own colour
        return v;
    };
    if (is_sdk(s.upscaler)) {
        if (sdk(c, color, depth, still, out, s, jitter, !goes_on(s.upscaler), ms)) return done(s.upscaler, output_.view);
        if (std::exchange(told_, s.upscaler) != s.upscaler)
            NXLOG_W(kTag, "%s could not run on our picture: the built-in upscaler is used", render_status::backend_name(s.upscaler));
    }
    const Backend b = s.upscaler == Backend::Bilinear ? Backend::Bilinear : Backend::Taau;
    if (!built_in(c, color, depth.view, out, s, jitter, !goes_on(b))) return VK_NULL_HANDLE;
    return done(b, history_[next_ ^ 1].view);
}

}  // namespace nxrt::own
