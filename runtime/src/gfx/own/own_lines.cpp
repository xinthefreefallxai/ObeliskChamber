// SPDX-License-Identifier: GPL-3.0-or-later
// Our own renderer's lines inside clothes: shaders/lines.frag finds them in the two pictures of the solid scene (own_surfaces.h), into which the people's
// shader has written what it needs. It works only where a mesh with such lines can be seen. In a view without one nothing is asked for or drawn.
#include <algorithm>
#include <cmath>
#include <memory>
#include <utility>
#include <vector>

#include "nxrt/log.h"
#include "nxrt/own_characters.h"
#include "own_part.h"
#include "own_surfaces.h"

namespace nxrt::own {
namespace {
#include "shaders/spv/lines.frag.inc"
#include "shaders/spv/surfaces.vert.inc"
constexpr const char* kTag = "own";
constexpr float kUnits = 1080;            // in the picture's height
constexpr float kFarthest = 4;            // units from a line to the cloth that makes it (lines.frag)

struct LinesPush {                        // as shaders/lines.frag has it
    Rays rays;
    float right[4], up[4];
    int32_t last[4];
};
static_assert(sizeof(LinesPush) == 96);

class LinesPart final : public Part {
public:
    const char* name() const override { return "lines"; }
    bool in_scene(Stage) const override { return false; }
    bool init(const Shared& shared) override;
    void shutdown() override;
    void prepare(Context& c) override;
    bool wants_edges(const Context&) const override { return !areas_.empty(); }
    void draw_edges(Context& c) override;

private:
    const Shared* shared_ = nullptr;
    VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline pipe_ = VK_NULL_HANDLE;
    VkSampler nearest_ = VK_NULL_HANDLE;
    SlotSets sets_;
    LinesPush push_ = {};
    std::vector<VkRect2D> areas_;         // of this frame, none meets another
    bool told_ = false;                   // logged
};

bool LinesPart::init(const Shared& shared) {
    shared_ = &shared;
    const VkDevice d = shared.dev->device();
    constexpr VkDescriptorType kImage = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    constexpr VkShaderStageFlags kFs = VK_SHADER_STAGE_FRAGMENT_BIT;
    set_layout_ = make_set_layout(d, {{0, kImage, 1, kFs, nullptr}, {1, kImage, 1, kFs, nullptr}, {2, kImage, 1, kFs, nullptr}});
    if (!set_layout_ || !sets_.init(d, set_layout_, {{kImage, 3}}, kSlots)) return false;
    const VkPushConstantRange push = {kFs, 0, sizeof(LinesPush)};
    layout_ = make_pipeline_layout(d, {set_layout_}, &push);
    nearest_ = make_sampler(d, {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO});
    VkShaderModule vs = make_module(d, kSurfacesVert, sizeof kSurfacesVert), fs = make_module(d, kLinesFrag, sizeof kLinesFrag);
    if (layout_ && nearest_ && vs && fs) {
        VkPipelineColorBlendAttachmentState over = {VK_TRUE, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_OP_ADD, VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE,
                                                    VK_BLEND_OP_ADD, VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT};
        PipelineDesc pd;
        pd.name = "lines inside clothes";
        pd.layout = layout_;
        pd.vs = vs;
        pd.fs = fs;
        pd.color = kSceneFormat;
        pd.blend = &over;
        pipe_ = make_pipeline(d, pd);
    }
    drop(d, vs);
    drop(d, fs);
    return pipe_ != VK_NULL_HANDLE;
}

void LinesPart::shutdown() {
    if (!shared_) return;
    const VkDevice d = shared_->dev->device();
    drop(d, pipe_);
    drop(d, layout_);
    drop(d, nearest_);
    sets_.shutdown(d);
    drop(d, set_layout_);
    areas_.clear();
    shared_ = nullptr;
}

void LinesPart::prepare(Context& c) {
    areas_.clear();
    const Characters* people = c.scene->characters.get();
    if (!people || !c.area.extent.width || !c.area.extent.height) return;
    const float unit = static_cast<float>(c.extent.height) / kUnits;
    const auto more = static_cast<int32_t>(std::ceil(kFarthest * unit)) + 1;
    const int32_t end[2] = {c.area.offset.x + static_cast<int32_t>(c.area.extent.width), c.area.offset.y + static_cast<int32_t>(c.area.extent.height)};
    for (const CharacterMesh& m : people->meshes) {
        if (!(m.line > 0) || m.blended || m.outline || m.mask_only || m.fine_only || m.scenery) continue;
        const VkRect2D r = figure_rect(c, m);
        if (!r.extent.width || !r.extent.height) continue;
        const int32_t x = std::max(r.offset.x - more, c.area.offset.x), y = std::max(r.offset.y - more, c.area.offset.y),
                      right = std::min(r.offset.x + static_cast<int32_t>(r.extent.width) + more, end[0]), bottom = std::min(r.offset.y + static_cast<int32_t>(r.extent.height) + more, end[1]);
        if (right > x && bottom > y) cover_figure(areas_, {{x, y}, {static_cast<uint32_t>(right - x), static_cast<uint32_t>(bottom - y)}});
    }
    if (areas_.empty()) return;
    push_ = {};
    if (!rays_of(c, push_.rays)) {
        areas_.clear();
        return;
    }
    // The view's own axes. A lens that is moved to the side has a little of the way ahead in its rows.
    const float *clip = c.uniforms->clip, *ahead = clip + 12;
    const float far = ahead[0] * ahead[0] + ahead[1] * ahead[1] + ahead[2] * ahead[2];
    for (int axis = 0; axis < 2; ++axis) {
        const float* row = clip + 4 * axis;
        float* to = axis ? push_.up : push_.right;
        const float along = (row[0] * ahead[0] + row[1] * ahead[1] + row[2] * ahead[2]) / far;
        for (int i = 0; i < 3; ++i) to[i] = row[i] - along * ahead[i];
        const float size = std::sqrt(to[0] * to[0] + to[1] * to[1] + to[2] * to[2]);
        for (int i = 0; i < 3; ++i) to[i] /= size;
    }
    push_.right[3] = unit;
    push_.up[3] = std::clamp(people->fading_lines, 0.0f, 1.0f);
    push_.last[0] = end[0] - 1;
    push_.last[1] = end[1] - 1;
    push_.last[2] = c.uniforms->jitter[3] > 0;
}

void LinesPart::draw_edges(Context& c) {
    if (areas_.empty() || !c.surface_image || !c.shares_image || !c.depth) return;
    const VkDescriptorSet set = sets_[c.slot];
    const VkImageView views[3] = {c.depth, c.surface_image, c.shares_image};
    VkDescriptorImageInfo images[3];
    VkWriteDescriptorSet writes[3];
    for (uint32_t i = 0; i < 3; ++i) {
        images[i] = {nearest_, views[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, i, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &images[i], nullptr, nullptr};
    }
    vkUpdateDescriptorSets(shared_->dev->device(), 3, writes, 0, nullptr);
    vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_);
    vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 1, &set, 0, nullptr);
    vkCmdPushConstants(c.cb, layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof push_, &push_);
    for (const VkRect2D& area : areas_) {
        vkCmdSetScissor(c.cb, 0, 1, &area);
        vkCmdDraw(c.cb, 3, 1, 0, 0);
    }
    vkCmdSetScissor(c.cb, 0, 1, &c.area);
    if (!std::exchange(told_, true)) NXLOG_I(kTag, "lines inside clothes: drawn");
}
}  // namespace

std::unique_ptr<Part> make_lines_part() { return std::make_unique<LinesPart>(); }
}  // namespace nxrt::own
