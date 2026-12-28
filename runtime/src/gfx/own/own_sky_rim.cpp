// SPDX-License-Identifier: GPL-3.0-or-later
// Light of the sky over the edges of far things (own_sky_rim.h).
#include "own_sky_rim.h"

#include "own_covered.h"
#include "own_orders.h"

#include <algorithm>
#include <string>

#include "nxrt/log.h"

namespace nxrt::own {
namespace {
#include "shaders/spv/final.vert.inc"
#include "shaders/spv/sky.vert.inc"
#include "shaders/spv/sky_rim.frag.inc"
#include "shaders/spv/sky_rim_blur.frag.inc"
#include "shaders/spv/sky_rim_less.frag.inc"
#include "shaders/spv/sky_rim_mark.frag.inc"
#include "shaders/spv/sky_rim_mark.vert.inc"
#include "shaders/spv/sky_rim_mask.frag.inc"
#include "shaders/spv/sky_rim_open.frag.inc"
#include "shaders/spv/sky_rim_pressed.frag.inc"

constexpr uint32_t kReads = 2 + 2 * RimPictures::kLevels;
constexpr uint32_t kLines = 720;               // what the game draws on a TV, before its upscaler. The light's reach is a number of points: with more it would be narrower
constexpr uint32_t kSmallest = 64;             // a picture with a shorter side than this has no rim: its smallest level would be nothing
constexpr uint64_t kKept = 600;                // frames
constexpr uint32_t kMaxStride = 2048;          // every Vulkan device allows it
constexpr VkPipelineStageFlags2 kDraws = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, kReaders = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;

struct MarkPush {                     // sky_rim_mark.vert and .frag
    float world[12];
    uint32_t fogged;                  // the picture has its fog already
    float foot;                       // SkyRim::foot
};
constexpr VkFormat kMaskFormat = VK_FORMAT_R8_UNORM;    // every Vulkan device draws and filters it
constexpr VkShaderStageFlags kMarkStages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
struct PressPush { float look[4], cells[2], exposure; };
struct LessPush { float part[2]; int32_t reads[2]; };

// A pass over all of `to`, which was read before and is read after it.
template<class Draw> void pass(VkCommandBuffer cb, const gfx::Image& to, bool clear, const Draw& draw) {
    image_barrier(cb, to.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, kReaders, 0, kDraws,
                  VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    ca.imageView = to.view;
    ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea.extent = {to.extent.width, to.extent.height};
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    vkCmdBeginRendering(cb, &ri);
    draw();
    vkCmdEndRendering(cb);
    image_barrier(cb, to.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, kDraws,
                  VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, kReaders, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
}
}  // namespace

bool RimPictures::init(const Shared& shared, VkDescriptorSetLayout sky_layout) {
    VkDevice d = shared.dev->device();
    constexpr VkDescriptorType kPicture = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    const VkPushConstantRange push = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(PressPush)};
    set_layout_ = make_set_layout(d, {{0, kPicture, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}});
    if (!set_layout_ || !sets_.init(d, set_layout_, {{kPicture, 1}}, kSlots * kReads)) return false;
    contrast_layout_ = make_set_layout(d, {{0, kPicture, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}, {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}});
    if (!contrast_layout_ || !contrast_sets_.init(d, contrast_layout_, {{kPicture, 1}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}}, kSlots)) return false;
    layout_ = make_pipeline_layout(d, {shared.frame_layout, set_layout_, contrast_layout_, sky_layout}, &push);
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_ = make_sampler(d, si);
    VkShaderModule ray = make_module(d, kSkyVert, sizeof kSkyVert), whole = make_module(d, kFinalVert, sizeof kFinalVert),
                   sky = make_module(d, kSkyRimFrag, sizeof kSkyRimFrag), pressed = make_module(d, kSkyRimPressedFrag, sizeof kSkyRimPressedFrag),
                   blur = make_module(d, kSkyRimBlurFrag, sizeof kSkyRimBlurFrag), less = make_module(d, kSkyRimLessFrag, sizeof kSkyRimLessFrag);
    if (layout_ && sampler_ && ray && whole && sky && pressed && blur && less) {
        PipelineDesc pd;
        pd.layout = layout_;
        pd.color = kSceneFormat;
        pd.name = "sky over far things";
        pd.vs = ray;
        pd.fs = sky;
        sky_ = make_pipeline(d, pd);
        pd.name = "sky over far things, local contrast";
        pd.fs = pressed;
        pressed_ = make_pipeline(d, pd);
        pd.vs = whole;
        pd.name = "sky over far things, blur";
        pd.fs = blur;
        blur_ = make_pipeline(d, pd);
        pd.name = "sky over far things, fewer points";
        pd.fs = less;
        less_ = make_pipeline(d, pd);
    }
    constexpr VkDescriptorType kNumbers = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    constexpr VkShaderStageFlags kFs = VK_SHADER_STAGE_FRAGMENT_BIT;
    picture_set_layout_ = make_set_layout(d, {{0, kPicture, 1, kFs, nullptr}, {1, kPicture, 1, kFs, nullptr}, {2, kNumbers, 1, kFs, nullptr}, {3, kPicture, 1, kFs, nullptr}});
    const VkPushConstantRange rows = {kMarkStages, 0, sizeof(MarkPush)};
    if (picture_set_layout_ && picture_sets_.init(d, picture_set_layout_, {{kPicture, 3}, {kNumbers, 1}}, kSlots))
        picture_layout_ = make_pipeline_layout(d, {shared.frame_layout, picture_set_layout_}, &rows);
    VkShaderModule open = make_module(d, kSkyRimOpenFrag, sizeof kSkyRimOpenFrag);
    mark_vs_ = make_module(d, kSkyRimMarkVert, sizeof kSkyRimMarkVert);
    mark_fs_ = make_module(d, kSkyRimMarkFrag, sizeof kSkyRimMarkFrag);
    mask_fs_ = make_module(d, kSkyRimMaskFrag, sizeof kSkyRimMaskFrag);
    if (picture_layout_ && whole && open) {
        PipelineDesc pd;
        pd.layout = picture_layout_;
        pd.color = kSceneFormat;
        pd.vs = whole;
        pd.name = "sky over far things, openings";
        pd.fs = open;
        open_ = make_pipeline(d, pd);
    }
    for (VkShaderModule* m : {&ray, &whole, &sky, &pressed, &blur, &less, &open}) drop(d, *m);
    return sky_ && pressed_ && blur_ && less_ && open_ && mark_vs_ && mark_fs_ && mask_fs_;
}

void RimPictures::ahead(const Shared& shared) {
    for (const bool mask : {false, true}) (void)mark_pipeline(shared, VK_FORMAT_R32G32B32_SFLOAT, false, mask);
}

VkPipeline RimPictures::mark_pipeline(const Shared& shared, VkFormat position, bool strip, bool mask) {
    for (const MarkPipeline& p : mark_pipelines_)
        if (p.position == position && p.strip == strip && p.mask == mask) return p.pipeline;
    VkFormatProperties fp = {};
    vkGetPhysicalDeviceFormatProperties(shared.dev->physical(), position, &fp);
    VkPipeline made = VK_NULL_HANDLE;
    bool later = false;
    if (position != VK_FORMAT_UNDEFINED && (fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT)) {
        const VkVertexInputBindingDescription bind = {0, 0, VK_VERTEX_INPUT_RATE_VERTEX};   // the stride is dynamic
        const VkVertexInputAttributeDescription attr = {0, 0, position, 0};
        PipelineDesc pd;
        pd.layout = picture_layout_;
        pd.name = mask ? "marks on openings, mask" : "marks on openings";
        pd.vs = mark_vs_;
        pd.fs = mask ? mask_fs_ : mark_fs_;
        pd.vertex.vertexBindingDescriptionCount = pd.vertex.vertexAttributeDescriptionCount = 1;
        pd.vertex.pVertexBindingDescriptions = &bind;
        pd.vertex.pVertexAttributeDescriptions = &attr;
        pd.dynamic_stride = true;
        pd.robust_vertices = shared.dev->features().ubo_robustness > 0;
        pd.topology = strip ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        pd.color = mask ? kMaskFormat : kSceneFormat;
        made = make_pipeline(shared.dev->device(), pd, later);
    }
    if (later) return made;
    if (!made) NXLOG_W("own", "no pipeline for marks on openings with positions of format %u: they are left out", position);
    mark_pipelines_.push_back({position, strip, mask, made});
    return made;
}

void RimPictures::marks(Context& c, const Shared& shared, bool fogged, bool mask) {
    const Scene& scene = *c.scene->world;
    MarkPush push = {{}, fogged, c.scene->effects->rim.foot};
    for (const Draw& draw : scene.openings) {
        const Geometry& g = draw.geometry;
        if (!g.index_count || !g.position.address || !g.index_address || (g.index_size != 2 && g.index_size != 4) || g.index_address % g.index_size ||
            g.position.stride > kMaxStride || draw.first_instance > scene.instances.size() || draw.instance_count > scene.instances.size() - draw.first_instance) {
            ++c.stats.dropped;
            continue;
        }
        const VkPipeline p = mark_pipeline(shared, static_cast<VkFormat>(g.position.format), g.strip, mask);
        const Range vb = p ? c.resolve(g.position.address, g.position.bytes, false) : Range{};
        const Range ib = vb.ok ? c.resolve(g.index_address, uint64_t{g.index_count} * g.index_size, true) : Range{};
        if (!ib.ok) { ++c.stats.dropped; continue; }
        const VkDeviceSize stride = g.position.stride, bytes = g.position.bytes;
        vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
        vkCmdBindVertexBuffers2(c.cb, 0, 1, &vb.buffer, &vb.offset, &bytes, &stride);
        vkCmdBindIndexBuffer(c.cb, ib.buffer, ib.offset, g.index_size == 4 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
        for (uint32_t i = 0; i < draw.instance_count; ++i) {
            std::copy_n(scene.instances[draw.first_instance + i].world, std::size(push.world), push.world);
            vkCmdPushConstants(c.cb, picture_layout_, kMarkStages, 0, sizeof push, &push);
            vkCmdDrawIndexed(c.cb, g.index_count, 1, 0, g.base_vertex, 0);
        }
    }
}

void RimPictures::shutdown(const Shared& shared) {
    VkDevice d = shared.dev->device();
    drop(d, sky_);
    drop(d, pressed_);
    drop(d, blur_);
    drop(d, less_);
    drop(d, layout_);
    drop(d, sampler_);
    sets_.shutdown(d);
    for (MarkPipeline& p : mark_pipelines_) drop(d, p.pipeline);
    mark_pipelines_.clear();
    drop(d, open_);
    drop(d, picture_layout_);
    drop(d, mark_vs_);
    drop(d, mark_fs_);
    drop(d, mask_fs_);
    picture_sets_.shutdown(d);
    drop(d, picture_set_layout_);
    drop(d, set_layout_);
    contrast_sets_.shutdown(d);
    drop(d, contrast_layout_);
    const auto destroy = [&](gfx::Image& i) {
        if (i) shared.dev->destroy_image(i);
        i = {};
    };
    destroy(half_);
    destroy(few_);
    destroy(mask_);
    for (auto* level : {&across_, &done_})
        for (gfx::Image& i : *level) destroy(i);
    made_ = {};
    none_ = {};
}

void RimPictures::drop_images(const Context& c, const Shared& shared) {
    const auto retire = [&](gfx::Image& i) {
        if (i) shared.retired->push(i, c.number);
        i = {};
    };
    made_ = {};                            // first: what follows can throw, and a set with a part missing is none
    retire(half_);
    retire(few_);
    retire(mask_);
    for (auto* level : {&across_, &done_})
        for (gfx::Image& i : *level) retire(i);
}

void RimPictures::rest(const Context& c, const Shared& shared) {
    if (made_.width && c.number - used_ > kKept) drop_images(c, shared);
}

bool RimPictures::sizes(const Context& c, const Shared& shared, bool marked) {
    const VkExtent2D e = c.extent;
    const bool as_drawn = c.scene->effects->glow_as_drawn, fewer = e.height > kLines && !as_drawn;
    const bool there = made_.width == e.width && made_.height == e.height && as_drawn_ == as_drawn;
    if (there && (mask_ || !marked)) return true;
    if (std::min(e.width, e.height) < kSmallest || none_.waits(c.number, e)) return false;
    if (!there) drop_images(c, shared);
    gfx::ImageDesc id;
    id.format = kSceneFormat;
    id.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    id.name = "own sky rim";
    std::string why;
    const auto make = [&](VkExtent2D of, uint32_t part, gfx::Image& i) {
        id.width = std::max(of.width / part, 1u);
        id.height = std::max(of.height / part, 1u);
        return shared.dev->create_image(id, &i, &why) == VK_SUCCESS;
    };
    const VkExtent2D few = fewer ? VkExtent2D{static_cast<uint32_t>((uint64_t{e.width} * kLines + e.height / 2) / e.height), kLines} : e;
    bool ok = there || (make(e, 2, half_) && (!fewer || make(few, 2, few_)));
    for (uint32_t l = 0; l < kLevels && ok && !there; ++l) ok = make(few, 4u << l, across_[l]) && make(few, 4u << l, done_[l]);
    if (ok && marked) {
        id.format = kMaskFormat;
        id.name = "own openings' mask";
        ok = make(e, 1, mask_);
    }
    if (!ok) {
        NXLOG_E("own", "no light of the sky over far things, %ux%u: %s", e.width, e.height, why.c_str());
        drop_images(c, shared);
        return none_.note(false, c.number, e);
    }
    made_ = e;
    as_drawn_ = as_drawn;
    return none_.note(true, c.number, e);
}

void RimPictures::record(Context& c, const Shared& shared, VkDescriptorSet sky, VkImageView depth, bool fogged) {
    const bool of_picture = c.scene->effects->rim.of_picture, marked = of_picture && c.scene->world && !c.scene->world->openings.empty();
    if (!sky_ || !pressed_ || !blur_ || !less_ || (of_picture && (!open_ || !c.lit || !c.fog_buffer || !c.any_cube)) || !sizes(c, shared, marked)) return;
    used_ = c.number;
    const VkImageView reads[kReads] = {depth, few_ ? few_.view : half_.view, across_[0].view, done_[0].view, across_[1].view, done_[1].view, across_[2].view, done_[2].view, across_[3].view, half_.view};
    VkDescriptorImageInfo ii[kReads];
    VkWriteDescriptorSet w[kReads];
    const auto set = [&](uint32_t i) { return sets_[c.slot * kReads + i]; };
    for (uint32_t i = 0; i < kReads; ++i) {
        ii[i] = {sampler_, reads[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        w[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set(i), 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii[i], nullptr, nullptr};
    }
    vkUpdateDescriptorSets(shared.dev->device(), kReads, w, 0, nullptr);
    const auto bind = [&](uint32_t first, VkDescriptorSet s) { vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, first, 1, &s, 0, nullptr); };

    const float width = static_cast<float>(half_.extent.width), height = static_cast<float>(half_.extent.height);
    pass(c.cb, half_, true, [&] {
        const VkViewport v = {0, c.viewport.height < 0 ? height : 0, width, c.viewport.height < 0 ? -height : height, 0, 1};
        const VkRect2D shown = {{0, 0}, {std::min((c.area.extent.width + 1) / 2, half_.extent.width), std::min((c.area.extent.height + 1) / 2, half_.extent.height)}};
        vkCmdSetViewport(c.cb, 0, 1, &v);
        vkCmdSetScissor(c.cb, 0, 1, &shown);
        if (of_picture) {
            const VkDescriptorSet s = picture_sets_[c.slot], both[2] = {c.frame_set, s};
            const VkDescriptorImageInfo pictures[3] = {{sampler_, c.lit, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, {sampler_, depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                                       {sampler_, c.fog_place ? c.fog_place : c.any_cube, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
            const VkDescriptorBufferInfo numbers = {c.fog_buffer, 0, sizeof(FogNumbers)};
            const VkWriteDescriptorSet writes[3] = {
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s, 0, 0, 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, pictures, nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s, 2, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &numbers, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s, 3, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &pictures[2], nullptr, nullptr}};
            vkUpdateDescriptorSets(shared.dev->device(), 3, writes, 0, nullptr);
            vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, picture_layout_, 0, 2, both, 0, nullptr);
            vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, open_);
            vkCmdDraw(c.cb, 3, 1, 0, 0);
            if (marked) {
                // Each point here reads the first of the four of the picture that it stands for. The marks cover it where they cover that one, as they do in
                // the mask, and not where they cover the middle of the four: else the two part at a mark's edge, and the light flickers as the camera moves.
                const VkViewport first = {0.5f * c.viewport.x + 0.25f, 0.5f * c.viewport.y + 0.25f, 0.5f * c.viewport.width, 0.5f * c.viewport.height, 0, 1};
                vkCmdSetViewport(c.cb, 0, 1, &first);
                marks(c, shared, fogged, false);
            }
            return;
        }
        const bool press = c.contrast.grid;
        if (press) {
            const VkDescriptorSet s = contrast_sets_[c.slot];
            const VkDescriptorImageInfo grid = {sampler_, c.contrast.grid, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            const VkDescriptorBufferInfo exposure = {c.contrast.exposure, 0, VK_WHOLE_SIZE};
            const VkWriteDescriptorSet writes[2] = {
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &grid, nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &exposure, nullptr}};
            vkUpdateDescriptorSets(shared.dev->device(), 2, writes, 0, nullptr);
            PressPush p = {};
            std::copy(std::begin(c.contrast.look), std::end(c.contrast.look), p.look);
            std::copy(std::begin(c.contrast.cells), std::end(c.contrast.cells), p.cells);
            p.exposure = c.exposure;
            vkCmdPushConstants(c.cb, layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof p, &p);
            bind(2, s);
        }
        vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, press ? pressed_ : sky_);
        bind(0, c.frame_set);
        bind(1, set(0));
        bind(3, sky);
        vkCmdDraw(c.cb, 3, 1, 0, 0);
    });
    if (marked) pass(c.cb, mask_, true, [&] {
        const VkViewport v = {c.viewport.x, c.viewport.y, c.viewport.width, c.viewport.height, 0, 1};
        const VkDescriptorSet both[2] = {c.frame_set, picture_sets_[c.slot]};
        vkCmdSetViewport(c.cb, 0, 1, &v);
        vkCmdSetScissor(c.cb, 0, 1, &c.area);
        vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, picture_layout_, 0, 2, both, 0, nullptr);
        marks(c, shared, fogged, true);
    });
    if (few_) pass(c.cb, few_, false, [&] {
        LessPush p;
        const uint32_t from[2] = {half_.extent.width, half_.extent.height}, to[2] = {few_.extent.width, few_.extent.height};
        for (int i = 0; i < 2; ++i) {
            const Reads r = reads_of(from[i], to[i]);
            p.reads[i] = r.count;
            p.part[i] = r.part;
        }
        const VkViewport v = {0, 0, static_cast<float>(to[0]), static_cast<float>(to[1]), 0, 1};
        const VkRect2D whole = {{0, 0}, {to[0], to[1]}};
        vkCmdSetViewport(c.cb, 0, 1, &v);
        vkCmdSetScissor(c.cb, 0, 1, &whole);
        vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, less_);
        bind(1, set(kReads - 1));
        vkCmdPushConstants(c.cb, layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof p, &p);
        vkCmdDraw(c.cb, 3, 1, 0, 0);
    });
    for (uint32_t n = 0; n < 2 * kLevels; ++n) {
        const gfx::Image& to = n % 2 ? done_[n / 2] : across_[n / 2];
        const float w1 = static_cast<float>(to.extent.width), h1 = static_cast<float>(to.extent.height);
        const float step[2] = {n % 2 ? 0 : 1 / w1, n % 2 ? 1 / h1 : 0};
        pass(c.cb, to, false, [&] {
            const VkViewport v = {0, 0, w1, h1, 0, 1};
            const VkRect2D whole = {{0, 0}, {to.extent.width, to.extent.height}};
            vkCmdSetViewport(c.cb, 0, 1, &v);
            vkCmdSetScissor(c.cb, 0, 1, &whole);
            vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, blur_);
            bind(1, set(1 + n));
            vkCmdPushConstants(c.cb, layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof step, step);
            vkCmdDraw(c.cb, 3, 1, 0, 0);
        });
    }
    for (uint32_t l = 0; l < kLevels; ++l) c.rim[l] = done_[l].view;
    if (marked) c.rim_marks = mask_.view;
}

}  // namespace nxrt::own
