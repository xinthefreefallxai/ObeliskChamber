// SPDX-License-Identifier: GPL-3.0-or-later
// The focus blur (own_focus.h).
#include "own_focus.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

#include "nxrt/log.h"
#include "own_pipelines.h"
#include "own_sky.h"

namespace nxrt::own {
namespace {
#include "shaders/spv/final.vert.inc"
#include "shaders/spv/focus_blur.comp.inc"
#include "shaders/spv/focus_half.comp.inc"
#include "shaders/spv/focus_show.frag.inc"
#include "shaders/spv/focus_soft.comp.inc"
#include "shaders/spv/focus_tiles.comp.inc"

constexpr VkImageLayout kRead = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, kGeneral = VK_IMAGE_LAYOUT_GENERAL;
constexpr VkPipelineStageFlags2 kFs = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, kCs = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
constexpr VkFormat kColor = VK_FORMAT_R16G16B16A16_SFLOAT, kSoft = VK_FORMAT_R16_SFLOAT;
constexpr uint32_t kGroup = 8;            // the compute shaders' local size, and a square's points of the half size each way
constexpr uint32_t kAcross = 64;          // squares in a row of groups, as in focus_list.glsl
constexpr uint32_t kSmaller = 4;          // levels of small_, the first is a quarter of the picture's size
constexpr uint32_t kCarried = 48;         // so many points of the half size beyond the drawn part get the picture of its edge: three of the last level's
constexpr float kSeen = 0.02f;             // as in focus_blur.comp
constexpr float kWide = 0.1f;             // above this softness small_ is used. Below it the blur is at most a tenth of its largest, and the
                                          // game too reads next to nothing from its smaller levels

struct SoftPush {
    float size, distance, depth_scale, depth_offset;
    float shake[2];                       // where the scene is moved in this frame
    float part[2];                        // of the picture, that is drawn
    float keep, apart;
    uint32_t across;
};
struct TilesPush {
    float to_soft[2];                     // points of the scene in one of the half size
    int32_t size[2], soft_size[2];
    uint32_t first, soft_across;
    float behind, before;
    uint32_t dense;
};
struct HalfPush {
    float texel[2];                       // one over the half-size picture
    float limit[2];                       // the last place whose neighbours all hold a picture
    float exposure, measured;
    uint32_t whole;
};
struct BlurPush {
    float texel[2], limit[2];
    float step[2];                        // the largest blur's radius
    float front, levels;
};
struct ShowPush {
    float to_soft[2], half_texel[2], limit[2];   // what turns places in the picture to places in the half-size one, whose last place is limit
    uint32_t first;                       // where the squares' marks start
    int32_t across, down;                 // squares
};

VkExtent2D half_of(VkExtent2D e) { return {std::max((e.width + 1) / 2, 1u), std::max((e.height + 1) / 2, 1u)}; }
void barrier(VkCommandBuffer cb, const gfx::Image& i, uint32_t level, uint32_t levels, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 src_stage,
             VkAccessFlags2 src_access, VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access) {
    VkImageMemoryBarrier2 b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = src_stage;
    b.srcAccessMask = src_access;
    b.dstStageMask = dst_stage;
    b.dstAccessMask = dst_access;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = i.image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, level, levels, 0, 1};
    VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.imageMemoryBarrierCount = 1;
    di.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cb, &di);
}
void write_start(VkCommandBuffer cb, const gfx::Image& i) {
    barrier(cb, i, 0, 1, VK_IMAGE_LAYOUT_UNDEFINED, kGeneral, kCs | kFs | VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0, kCs, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
}
void write_end(VkCommandBuffer cb, const gfx::Image& i) {   // it stays in GENERAL
    barrier(cb, i, 0, 1, kGeneral, kGeneral, kCs, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, kCs | kFs | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT);
}
void memory(VkCommandBuffer cb, VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access, VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access) {
    VkMemoryBarrier2 b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr, src_stage, src_access, dst_stage, dst_access};
    VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.memoryBarrierCount = 1;
    di.pMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cb, &di);
}
uint32_t groups_of(uint32_t points) { return (points + kGroup - 1) / kGroup; }
// One binding after the other, from 0: first the sampled pictures, then the ones to write, then buffers.
struct Sampled { VkImageView view; VkSampler sampler; VkImageLayout layout; };
void write_set(VkDevice d, VkDescriptorSet set, std::initializer_list<Sampled> sampled, std::initializer_list<VkImageView> storage, std::initializer_list<VkBuffer> data = {}) {
    VkDescriptorImageInfo infos[8];
    VkDescriptorBufferInfo buffers[8];
    VkWriteDescriptorSet w[8];
    uint32_t n = 0;
    const auto add = [&](VkDescriptorType type) {
        w[n] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, n, 0, 1, type, &infos[n], nullptr, nullptr};
        ++n;
    };
    for (const Sampled& s : sampled) {
        infos[n] = {s.sampler, s.view, s.layout};
        add(VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
    }
    for (const VkImageView v : storage) {
        infos[n] = {VK_NULL_HANDLE, v, kGeneral};
        add(VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
    }
    for (const VkBuffer b : data) {
        buffers[n] = {b, 0, VK_WHOLE_SIZE};
        add(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
        w[n - 1].pImageInfo = nullptr;
        w[n - 1].pBufferInfo = &buffers[n - 1];
    }
    vkUpdateDescriptorSets(d, n, w, 0, nullptr);
}
void drop_image(gfx::Device& dev, gfx::Image& i) {
    if (i) dev.destroy_image(i);
    i = {};
}
}  // namespace

// What lies behind the focus never gets softer than the lens's size. Below kSeen that shows nowhere, but what is nearer may still.
bool Focus::wanted(const FrameScene& scene) {
    return scene.effects && (scene.effects->lens.size > kSeen || (scene.effects->lens.front && scene.effects->lens.size > 0.0f));
}

bool Focus::init(const Shared& shared) {
    shared_ = &shared;
    const VkDevice d = shared.dev->device();
    constexpr VkDescriptorType kImage = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kStorage = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, kData = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    constexpr VkShaderStageFlags kC = VK_SHADER_STAGE_COMPUTE_BIT, kF = VK_SHADER_STAGE_FRAGMENT_BIT;
    // Bindings in the order of write_set: so many sampled pictures, written ones, buffers.
    constexpr uint32_t kBindings[kPipes][3] = {{3, 1, 1}, {0, 0, 2}, {2, 1, 2}, {2, 1, 1}};
    constexpr uint32_t kPush[kPipes] = {sizeof(SoftPush), sizeof(TilesPush), sizeof(HalfPush), sizeof(BlurPush)};
    for (uint32_t i = 0; i < kPipes; ++i) {
        std::vector<VkDescriptorSetLayoutBinding> bindings;
        std::vector<VkDescriptorPoolSize> sizes;
        const auto add = [&](VkDescriptorType type, uint32_t count) {
            for (uint32_t k = 0; k < count; ++k) bindings.push_back({static_cast<uint32_t>(bindings.size()), type, 1, kC, nullptr});
            if (count) sizes.push_back({type, count});
        };
        add(kImage, kBindings[i][0]);
        add(kStorage, kBindings[i][1]);
        add(kData, kBindings[i][2]);
        layouts_[i] = make_set_layout(d, bindings);
        const VkPushConstantRange push = {kC, 0, kPush[i]};
        if (!layouts_[i] || !sets_[i].init(d, layouts_[i], sizes, kSlots)) return false;
        pipe_layouts_[i] = make_pipeline_layout(d, {layouts_[i]}, &push);
        if (!pipe_layouts_[i]) return false;
    }
    show_layout_ = make_set_layout(d, {{0, kImage, 1, kF, nullptr}, {1, kImage, 1, kF, nullptr}, {2, kData, 1, kF, nullptr}});
    if (!show_layout_ || !show_sets_.init(d, show_layout_, {{kImage, 2}, {kData, 1}}, kSlots)) return false;
    const VkPushConstantRange show_push = {kF, 0, sizeof(ShowPush)};
    show_pipe_layout_ = make_pipeline_layout(d, {show_layout_}, &show_push);
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    nearest_ = make_sampler(d, si);
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    si.maxLod = VK_LOD_CLAMP_NONE;
    linear_ = make_sampler(d, si);
    if (!show_pipe_layout_ || !nearest_ || !linear_ ||
        shared.dev->create_buffer(16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, gfx::MemoryUse::GpuOnly, &no_exposure_, "own focus: no exposure") != VK_SUCCESS)
        return false;
    VkShaderModule code[kPipes] = {make_module(d, kFocusSoftComp, sizeof kFocusSoftComp), make_module(d, kFocusTilesComp, sizeof kFocusTilesComp),
                                   make_module(d, kFocusHalfComp, sizeof kFocusHalfComp), make_module(d, kFocusBlurComp, sizeof kFocusBlurComp)};
    bool ok = true;
    for (uint32_t i = 0; i < kPipes; ++i) {
        ok = ok && (pipes_[i] = create_pipeline(d, pipe_layouts_[i], code[i], i == kSoften ? "focus blur, soften" : i == kTiles ? "focus blur, tiles" : i == kHalf ? "focus blur, half" : "focus blur"));
        drop(d, code[i]);
    }
    PipelineDesc pd;
    pd.name = "focus blur, show";
    pd.layout = show_pipe_layout_;
    pd.vs = make_module(d, kFinalVert, sizeof kFinalVert);
    pd.fs = make_module(d, kFocusShowFrag, sizeof kFocusShowFrag);
    pd.color = kColor;
    if (ok && pd.vs && pd.fs) show_ = make_pipeline(d, pd);
    drop(d, pd.vs);
    drop(d, pd.fs);
    return show_ != VK_NULL_HANDLE;
}

void Focus::shutdown() {
    if (!shared_) return;
    gfx::Device& dev = *shared_->dev;
    const VkDevice d = dev.device();
    for (VkPipeline& p : pipes_) drop(d, p);
    drop(d, show_);
    for (VkPipelineLayout& l : pipe_layouts_) drop(d, l);
    drop(d, show_pipe_layout_);
    drop(d, linear_);
    drop(d, nearest_);
    show_sets_.shutdown(d);
    drop(d, show_layout_);
    for (uint32_t i = 0; i < kPipes; ++i) {
        sets_[i].shutdown(d);
        drop(d, layouts_[i]);
    }
    for (gfx::Buffer* b : {&no_exposure_, &marks_, &list_}) {
        if (*b) dev.destroy_buffer(*b);
        *b = {};
    }
    for (gfx::Image* i : {&half_, &small_, &soft_[0], &soft_[1], &blurred_}) drop_image(dev, *i);
    ran_at_ = 0;
    failed_at_ = 0;
    shared_ = nullptr;
}

void Focus::idle(uint64_t frame) {
    if (half_ && frame - ran_at_ >= Targets::kFreeAfter) drop_images(frame);
}

void Focus::drop_images(uint64_t frame) {
    for (gfx::Image* i : {&half_, &small_, &soft_[0], &soft_[1], &blurred_}) {
        shared_->retired->push(*i, frame);
        *i = {};
    }
    for (gfx::Buffer* b : {&marks_, &list_}) {
        shared_->retired->push(*b, frame);
        *b = {};
    }
    ran_at_ = 0;
}

bool Focus::images(const Context& c, VkExtent2D scene, bool wide) {
    const VkExtent2D whole = c.extent, half = half_of(whole), quarter = half_of(half);
    if (failed_at_ && failed_.width == whole.width && failed_.height == whole.height && c.number - failed_at_ < Targets::kAgainAfter) return false;   // not again each frame
    constexpr VkImageUsageFlags kWork = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    const auto make = [&](gfx::Image& i, VkExtent2D e, VkFormat f, VkImageUsageFlags usage, uint32_t levels, const char* name) {
        if (i && i.extent.width == e.width && i.extent.height == e.height) return true;
        shared_->retired->push(i, c.number);
        i = {};
        ran_at_ = 0;                      // what was kept is gone
        gfx::ImageDesc id;
        id.width = e.width;
        id.height = e.height;
        id.format = f;
        id.usage = usage;
        id.mip_levels = levels;
        id.name = name;
        std::string why;
        if (shared_->dev->create_image(id, &i, &why) == VK_SUCCESS) return true;
        NXLOG_E("own", "%s, %ux%u: %s", name, e.width, e.height, why.c_str());
        i = {};
        return false;
    };
    const auto hold = [&](gfx::Buffer& b, VkDeviceSize bytes, VkBufferUsageFlags usage, const char* name) {
        if (b && b.size == bytes) return true;
        shared_->retired->push(b, c.number);
        b = {};
        if (shared_->dev->create_buffer(bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | usage, gfx::MemoryUse::GpuOnly, &b, name) == VK_SUCCESS) return true;
        NXLOG_E("own", "%s: no memory", name);
        b = {};
        return false;
    };
    const VkDeviceSize squares = VkDeviceSize{groups_of(half.width)} * groups_of(half.height), groups = VkDeviceSize{groups_of(scene.width)} * groups_of(scene.height);
    uint32_t levels = 1;
    while (levels < kSmaller && std::min(quarter.width, quarter.height) >> levels) ++levels;
    const bool ok = make(half_, half, kColor, kWork | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, 1, "own focus: half size") &&
                    make(soft_[0], scene, kSoft, kWork, 1, "own focus: softness") && make(soft_[1], scene, kSoft, kWork, 1, "own focus: softness") &&
                    make(blurred_, half, kColor, kWork, 1, "own focus: blurred") &&
                    (!wide || make(small_, quarter, kColor, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, levels,
                                   "own focus: smaller sizes")) &&
                    hold(marks_, 4 * (groups + squares), 0, "own focus: soft squares") &&
                    hold(list_, 4 * (4 + squares), VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, "own focus: list of soft squares");
    failed_ = whole;
    failed_at_ = ok ? 0 : c.number;
    if (!ok) drop_images(c.number);       // the others are of no use alone
    return ok;
}

void Focus::smaller(VkCommandBuffer cb) {
    constexpr VkPipelineStageFlags2 kCopy = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    const uint32_t levels = small_.mip_levels;
    barrier(cb, small_, 0, levels, VK_IMAGE_LAYOUT_UNDEFINED, kGeneral, kCs, 0, kCopy, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    for (uint32_t l = 0; l < levels; ++l) {
        const gfx::Image& from = l ? small_ : half_;
        VkImageBlit r = {};
        r.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l ? l - 1 : 0, 0, 1};
        r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, 1};
        const auto end = [](const gfx::Image& i, uint32_t level) {
            return VkOffset3D{static_cast<int32_t>(std::max(i.extent.width >> level, 1u)), static_cast<int32_t>(std::max(i.extent.height >> level, 1u)), 1};
        };
        r.srcOffsets[1] = end(from, r.srcSubresource.mipLevel);
        r.dstOffsets[1] = end(small_, l);
        vkCmdBlitImage(cb, from.image, kGeneral, small_.image, kGeneral, 1, &r, VK_FILTER_LINEAR);
        const bool last = l + 1 == levels;
        barrier(cb, small_, last ? 0 : l, last ? levels : 1, kGeneral, kGeneral, kCopy, VK_ACCESS_2_TRANSFER_WRITE_BIT, last ? kCs : kCopy,
                last ? VK_ACCESS_2_SHADER_SAMPLED_READ_BIT : VK_ACCESS_2_TRANSFER_READ_BIT);
    }
}

VkImageView Focus::record(Context& c, VkImageView picture, VkImageView depth, VkExtent2D scene, VkImageView motion, bool on, const float (&shake)[2]) {
    if (!wanted(*c.scene) || !c.area.extent.width || !c.area.extent.height) {
        idle(c.number);
        return picture;
    }
    const Lens& lens = c.scene->effects->lens;
    const ViewRays rays = view_rays(*c.uniforms);
    const bool wide = lens.front || lens.size > kWide;
    if (!rays.ok || std::abs(rays.depth_scale) < 1e-12f || !images(c, scene, wide)) return picture;
    const gfx::Image* out = shared_->targets->take(*shared_, c.number, c.extent, picture);
    if (!out) {                           // the rest is of no use without it, and not tried again each frame
        failed_ = c.extent;
        failed_at_ = c.number;
        drop_images(c.number);
        return picture;
    }
    const VkDevice d = shared_->dev->device();
    const VkExtent2D half = half_of(c.extent), area = {std::min((c.area.extent.width + 1) / 2, half.width), std::min((c.area.extent.height + 1) / 2, half.height)};
    const auto part = [](uint32_t a, uint32_t b) { return static_cast<float>(a) / static_cast<float>(b); };
    const float to_soft[2] = {0.5f * part(c.extent.width, half.width), 0.5f * part(c.extent.height, half.height)};
    const gfx::Image &soft = soft_[next_], &last = soft_[next_ ^ 1];
    const bool steady = motion && on && ran_at_ && ran_at_ + 1 == c.number;

    SoftPush p = {};
    p.size = lens.size;
    p.distance = lens.distance;
    p.depth_scale = 1.0f / rays.depth_scale;
    p.depth_offset = rays.depth_offset;
    std::copy_n(shake, 2, p.shake);
    p.part[0] = part(c.area.extent.width, c.extent.width);
    p.part[1] = part(c.area.extent.height, c.extent.height);
    p.keep = steady ? 1.0f : 0.0f;
    // Without the near side a softness that is off by this changes the blurred picture's share by 0.0125 at most (smoothstep from 0.02 to 0.08). With it
    // the next step takes the larger one of far and near, where the smallest difference can change the side. Without it that only shows at the edge of
    // something near, and there the neighbours differ by more, but for single points at its corners.
    p.apart = dense || lens.front ? -1.0f : 0.0005f;
    p.across = groups_of(scene.width);
    const VkExtent2D seen = {std::min((scene.width * c.area.extent.width + c.extent.width - 1) / c.extent.width, scene.width),
                             std::min((scene.height * c.area.extent.height + c.extent.height - 1) / c.extent.height, scene.height)};
    // 1/72 of a 16:9 picture's width, and the same on a wider one, which shows more to the sides but nothing larger.
    const float radius = static_cast<float>(half.height) * (16.0f / 9.0f / 72.0f);
    TilesPush t = {};
    t.to_soft[0] = 2.0f * part(scene.width, c.extent.width);
    t.to_soft[1] = 2.0f * part(scene.height, c.extent.height);
    t.size[0] = static_cast<int32_t>(groups_of(area.width));
    t.size[1] = static_cast<int32_t>(groups_of(area.height));
    t.soft_size[0] = static_cast<int32_t>(groups_of(seen.width));
    t.soft_size[1] = static_cast<int32_t>(groups_of(seen.height));
    t.first = p.across * groups_of(scene.height);
    t.soft_across = p.across;
    // The last step reads points up to three away from a soft one, and a small blur its own ring. The near side is soft as far around as the largest blur goes.
    t.behind = std::max(3.0f, wide ? 0.0f : std::ceil(kWide * radius) + 1.0f);
    t.dense = dense;
    t.before = lens.front ? std::ceil(radius) + 4.0f : 0.0f;
    HalfPush h = {};
    h.texel[0] = 2.0f / static_cast<float>(c.extent.width);
    h.texel[1] = 2.0f / static_cast<float>(c.extent.height);
    h.limit[0] = (static_cast<float>(c.area.extent.width) - 1.0f) / static_cast<float>(c.extent.width);
    h.limit[1] = (static_cast<float>(c.area.extent.height) - 1.0f) / static_cast<float>(c.extent.height);
    h.exposure = c.exposure > 0 ? c.exposure : c.exposure_buffer ? 1.0f : 0.0f;
    h.measured = !(c.exposure > 0) && c.exposure_buffer ? 1.0f : 0.0f;
    h.whole = wide;
    if (!steady) write_start(c.cb, last);     // it is bound, though not read
    write_start(c.cb, soft);
    write_start(c.cb, half_);
    write_start(c.cb, blurred_);
    constexpr uint32_t kNone[4] = {kAcross, 0, 1, 0};
    memory(c.cb, kCs | kFs | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT, 0, kCs | VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
    vkCmdUpdateBuffer(c.cb, list_.buffer, 0, sizeof kNone, kNone);
    const auto set = [&](Pipe pipe) { return sets_[pipe][c.slot]; };
    write_set(d, set(kSoften), {{depth, nearest_, kRead}, {motion ? motion : picture, nearest_, kRead}, {last.view, linear_, kGeneral}}, {soft.view}, {marks_.buffer});
    write_set(d, set(kTiles), {}, {}, {marks_.buffer, list_.buffer});
    write_set(d, set(kHalf), {{picture, linear_, kRead}, {soft.view, linear_, kGeneral}}, {half_.view}, {h.measured != 0.0f ? c.exposure_buffer : no_exposure_.buffer, list_.buffer});
    write_set(d, set(kBlur), {{half_.view, linear_, kGeneral}, {wide ? small_.view : half_.view, linear_, kGeneral}}, {blurred_.view}, {list_.buffer});
    const auto bind = [&](Pipe pipe, const auto& push) {
        const VkDescriptorSet s = set(pipe);
        vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipes_[pipe]);
        vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_layouts_[pipe], 0, 1, &s, 0, nullptr);
        vkCmdPushConstants(c.cb, pipe_layouts_[pipe], VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
    };
    bind(kSoften, p);
    vkCmdDispatch(c.cb, groups_of(seen.width), groups_of(seen.height), 1);
    write_end(c.cb, soft);
    memory(c.cb, kCs | VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT, kCs,
           VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    bind(kTiles, t);
    vkCmdDispatch(c.cb, groups_of(static_cast<uint32_t>(t.size[0])), groups_of(static_cast<uint32_t>(t.size[1])), 1);
    memory(c.cb, kCs, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, kCs | kFs | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
    bind(kHalf, h);
    // The smaller levels are made of the whole image. Beyond the drawn part the shader goes on with the edge, so nothing else gets into them near it.
    if (wide) vkCmdDispatch(c.cb, groups_of(std::min(area.width + kCarried, half.width)), groups_of(std::min(area.height + kCarried, half.height)), 1);
    else vkCmdDispatchIndirect(c.cb, list_.buffer, 0);
    write_end(c.cb, half_);
    if (wide) smaller(c.cb);

    BlurPush b = {};
    b.texel[0] = 1.0f / static_cast<float>(half.width);
    b.texel[1] = 1.0f / static_cast<float>(half.height);
    b.limit[0] = (static_cast<float>(area.width) - 0.5f) * b.texel[0];
    b.limit[1] = (static_cast<float>(area.height) - 0.5f) * b.texel[1];
    b.step[0] = radius * b.texel[0];
    b.step[1] = radius * b.texel[1];
    b.front = lens.front ? 1.0f : 0.0f;
    // At 4K the largest blur reads four levels down, where a point is as wide as the rings are apart. A smaller picture's rings are closer.
    b.levels = wide ? std::clamp(static_cast<float>(kSmaller) + std::log2(static_cast<float>(half.height) / 1080.0f), 0.0f, static_cast<float>(small_.mip_levels)) : -1.0f;
    bind(kBlur, b);
    vkCmdDispatchIndirect(c.cb, list_.buffer, 0);
    barrier(c.cb, blurred_, 0, 1, kGeneral, kRead, kCs, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, kFs, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);

    ShowPush s = {};
    std::copy_n(to_soft, 2, s.to_soft);
    s.half_texel[0] = 0.5f * b.texel[0];
    s.half_texel[1] = 0.5f * b.texel[1];
    std::copy_n(b.limit, 2, s.limit);
    s.first = t.first;
    s.across = t.size[0];
    s.down = t.size[1];
    const VkDescriptorSet show_set = show_sets_[c.slot];
    write_set(d, show_set, {{picture, nearest_, kRead}, {blurred_.view, linear_, kRead}}, {}, {marks_.buffer});
    image_barrier(c.cb, out->image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0,
                  VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    ca.imageView = out->view;
    ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = c.area;
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    vkCmdBeginRendering(c.cb, &ri);
    const VkViewport viewport = {0, 0, static_cast<float>(c.extent.width), static_cast<float>(c.extent.height), 0, 1};
    vkCmdSetViewport(c.cb, 0, 1, &viewport);
    vkCmdSetScissor(c.cb, 0, 1, &c.area);
    vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, show_);
    vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, show_pipe_layout_, 0, 1, &show_set, 0, nullptr);
    vkCmdPushConstants(c.cb, show_pipe_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof s, &s);
    vkCmdDraw(c.cb, 3, 1, 0, 0);
    vkCmdEndRendering(c.cb);
    image_barrier(c.cb, out->image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, kRead, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                  VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, kFs | kCs, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    next_ ^= 1;
    ran_at_ = c.number;
    if (c.number - told_ >= 300 || !told_) {
        told_ = c.number;
        NXLOG_I("own", "focus blur: sharp at %.2f m, things far away %.3f of the largest blur, the near side %s, %s", lens.distance, std::min(lens.size, 1.0f),
                lens.front ? "too" : "stays sharp", steady ? "steadied" : "anew");
    }
    return out->view;
}

}  // namespace nxrt::own
