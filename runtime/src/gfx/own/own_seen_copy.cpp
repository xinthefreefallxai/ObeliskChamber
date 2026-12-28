// SPDX-License-Identifier: GPL-3.0-or-later
#include "own_seen_copy.h"

#include <cmath>
#include <utility>

#include "nxrt/config.h"
#include "nxrt/log.h"

namespace nxrt::own {
namespace {
#include "shaders/spv/seen_copy.frag.inc"
#include "shaders/spv/seen_copy.vert.inc"

constexpr const char* kTag = "own";
constexpr VkPipelineStageFlags2 kReaders = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
constexpr uint32_t kMost = SeenTiles::kMost;
constexpr uint64_t kAgain = 30;                           // frames until one asks again after most of the picture was copied

struct Head {                                             // as shaders/seen_marks.glsl has it, without the tiles
    uint32_t grid[4];
    int32_t around[4];
    float picture[4];
};
void pass_on(VkCommandBuffer cb, VkPipelineStageFlags2 from, VkAccessFlags2 wrote, VkPipelineStageFlags2 to, VkAccessFlags2 uses) {
    const VkMemoryBarrier2 b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr, from, wrote, to, uses};
    VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.memoryBarrierCount = 1;
    di.pMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cb, &di);
}
constexpr VkDeviceSize kBytes = sizeof(Head) + kMost * kMost * sizeof(uint32_t), kStep = (kBytes + 255) / 256 * 256;   // no card asks for more than 256
}  // namespace

SeenCopyTest seen_copy_test;

bool SeenCopy::init(const Shared& shared) {
    shared_ = &shared;
    if (!config_get_bool("gfx", "own_copy_where_seen", true)) return false;
    if (!shared.dev->features().fragment_stores) {
        NXLOG_I(kTag, "no writing from fragment shaders on this graphics card: the whole scene is copied for water that bends it");
        return false;
    }
    const VkDevice d = shared.dev->device();
    const auto fail = [&] {
        NXLOG_W(kTag, "the copy for water could not be prepared: the whole scene is copied for it");
        shutdown();
        return false;
    };
    constexpr VkDescriptorType kImage = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kData = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    layout_ = make_set_layout(d, {{0, kImage, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}, {1, kData, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr}});
    if (!layout_ || !sets_.init(d, layout_, {{kImage, 1}, {kData, 1}}, kSlots)) return fail();
    pipe_layout_ = make_pipeline_layout(d, {layout_});
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_ = make_sampler(d, si);
    VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qi.queryType = VK_QUERY_TYPE_OCCLUSION;
    qi.queryCount = kSlots;
    if (!pipe_layout_ || !sampler_ || vkCreateQueryPool(d, &qi, nullptr, &queries_) != VK_SUCCESS) return fail();
    if (shared.dev->create_buffer(kSlots * kStep, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, gfx::MemoryUse::GpuOnly, &marks_, "own water seen") != VK_SUCCESS)
        return fail();
    PipelineDesc pd;
    pd.name = "the copy for water";
    pd.layout = pipe_layout_;
    pd.color = kSceneFormat;
    pd.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    pd.vs = make_module(d, kSeenCopyVert, sizeof kSeenCopyVert);
    pd.fs = make_module(d, kSeenCopyFrag, sizeof kSeenCopyFrag);
    if (pd.vs && pd.fs) pipe_ = make_pipeline(d, pd);
    drop(d, pd.vs);
    drop(d, pd.fs);
    return pipe_ || fail();
}

void SeenCopy::shutdown() {
    if (!shared_) return;
    const VkDevice d = shared_->dev->device();
    drop(d, pipe_);
    drop(d, pipe_layout_);
    sets_.shutdown(d);
    drop(d, layout_);
    drop(d, sampler_);
    if (queries_) vkDestroyQueryPool(d, queries_, nullptr);
    queries_ = VK_NULL_HANDLE;
    if (marks_) shared_->dev->destroy_buffer(marks_);
    marks_ = {};
    discard();
    whole_ = false;
    again_ = 0;
    shared_ = nullptr;
}

bool SeenCopy::asks(Context& c) {
    if (!ready()) return false;
    uint32_t pixels = 0;
    if (std::exchange(used_[c.slot], false) &&
        vkGetQueryPoolResults(shared_->dev->device(), queries_, c.slot, 1, sizeof pixels, &pixels, sizeof pixels, 0) == VK_SUCCESS) {   // its commands have finished
        c.stats.behind = pixels ? Stats::Behind::Copied : Stats::Behind::Hidden;
        c.stats.behind_pixels = shared_->dev->features().occlusion_query_precise ? pixels : 0;
        whole_ = static_cast<float>(c.stats.behind_pixels) > seen_copy_test.most * shown_[c.slot];
    } else if (whole_) {
        c.stats.behind = Stats::Behind::Whole;
    }
    if (whole_) {
        if (c.number < again_) return false;
        again_ = c.number + kAgain;
    }
    return true;
}

void SeenCopy::start(Context& c, float reach) {
    vkCmdResetQueryPool(c.cb, queries_, c.slot, 1);

    const SeenTiles t(c.extent.width, c.extent.height, reach, seen_copy_test.small ? 2 : 6);
    const float shown[2] = {static_cast<float>(c.area.extent.width), static_cast<float>(c.area.extent.height)};
    const Head head = {{t.count[0], t.count[1], t.shift, 0}, {t.around[0], t.around[1], 0, 0},
                       {static_cast<float>(c.extent.width), static_cast<float>(c.extent.height), shown[0], shown[1]}};
    tiles_ = t.count[0] * t.count[1];
    shown_[c.slot] = shown[0] * shown[1];
    const VkDeviceSize at = c.slot * kStep;
    c.seen_marks = {marks_.buffer, at, kBytes};
    vkCmdUpdateBuffer(c.cb, marks_.buffer, at, sizeof head, &head);
    vkCmdFillBuffer(c.cb, marks_.buffer, at + sizeof head, tiles_ * sizeof(uint32_t), 0);
    pass_on(c.cb, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
}

void SeenCopy::copy(const Context& c, const gfx::Image& scene, const gfx::Image& to) {
    const VkDescriptorSet set = sets_[c.slot];
    const VkDescriptorImageInfo from = {sampler_, scene.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkWriteDescriptorSet w[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &from, nullptr, nullptr},
                                       {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &c.seen_marks, nullptr}};
    vkUpdateDescriptorSets(shared_->dev->device(), 2, w, 0, nullptr);
    pass_on(c.cb, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);

    constexpr VkPipelineStageFlags2 kOut = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, kFs = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    constexpr VkAccessFlags2 kWrite = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, kUse = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | kWrite;
    constexpr VkImageLayout kAttached = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, kRead = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    image_barrier(c.cb, scene.image, VK_IMAGE_ASPECT_COLOR_BIT, kAttached, kRead, kOut, kWrite, kFs, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    image_barrier(c.cb, to.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, kAttached, kReaders | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT, 0, kOut, kWrite);
    VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    ca.imageView = to.view;
    ca.imageLayout = kAttached;
    ca.loadOp = seen_copy_test.clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    ca.clearValue.color = {{1, 0, 1, 1}};
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea.extent = c.extent;
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    vkCmdBeginRendering(c.cb, &ri);
    const VkViewport all = {0, 0, static_cast<float>(c.extent.width), static_cast<float>(c.extent.height), 0, 1};
    const VkRect2D shown = {{0, 0}, c.area.extent};       // as the plain copy (Renderer::copy_behind)
    vkCmdSetViewport(c.cb, 0, 1, &all);
    vkCmdSetScissor(c.cb, 0, 1, &shown);
    vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_);
    vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_layout_, 0, 1, &set, 0, nullptr);
    vkCmdBeginQuery(c.cb, queries_, c.slot, shared_->dev->features().occlusion_query_precise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
    vkCmdDraw(c.cb, 4, tiles_, 0, 0);
    vkCmdEndQuery(c.cb, queries_, c.slot);
    used_[c.slot] = true;
    vkCmdEndRendering(c.cb);
    image_barrier(c.cb, scene.image, VK_IMAGE_ASPECT_COLOR_BIT, kRead, kAttached, kFs, 0, kOut, kUse);
    image_barrier(c.cb, to.image, VK_IMAGE_ASPECT_COLOR_BIT, kAttached, kRead, kOut, kWrite, kReaders, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
}

}  // namespace nxrt::own
