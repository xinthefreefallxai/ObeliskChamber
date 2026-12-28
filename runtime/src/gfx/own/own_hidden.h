// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "own_sight_history.h"
#include "own_part.h"

namespace nxrt::own {
class HiddenGround final : public Part {
public:
    const char* name() const override { return "cover"; }
    bool init(const Shared& shared) override { return create(shared); }
    void shutdown() override;
    void discard() override { history_.clear(); }
    void prepare(Context& c) override;
    bool wants_people(const Context& c) const override { return c.scene->world->sight && c.scene->world->sight->mask; }
    bool wants(Stage stage, const Context& c) const override { return stage == Stage::Cover && c.scene->world->sight; }
    void draw(Context& c, Stage stage) override;
    bool in_scene(Stage) const override { return false; }
private:
    struct Data {
        float grid[4], level[4], colour[4], control[4];
        float middle[4], right[4], up[4];
        SightHistory::Expanded field;
    };
    const Shared* shared_ = nullptr;
    VkDescriptorSetLayout layout_ = VK_NULL_HANDLE;
    VkPipelineLayout pipeline_layout_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    VkSampler nearest_ = VK_NULL_HANDLE, repeat_ = VK_NULL_HANDLE;
    SlotSets sets_;
    gfx::Buffer buffers_[kSlots];
    SightHistory history_;
    VkImageView pattern_ = VK_NULL_HANDLE;
    bool create(const Shared& shared);
    bool fill(Data& data, const Context& c, const Sight& view);
};
} // namespace nxrt::own
