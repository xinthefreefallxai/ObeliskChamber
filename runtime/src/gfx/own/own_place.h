// SPDX-License-Identifier: GPL-3.0-or-later
// Puts our finished picture (own_final.h) into the image that holds the game's finished 3D picture, before the game draws its menus on it.
#pragma once
#include <utility>
#include <vector>

#include "own_vk.h"

namespace nxrt::own {

class Place {
public:
    struct Target {
        VkImageView view = VK_NULL_HANDLE;   // in COLOR_ATTACHMENT_OPTIMAL
        VkFormat format = VK_FORMAT_UNDEFINED;
        VkExtent2D extent = {};              // the picture has this size too
        uint32_t width = 0;                  // of the part that is replaced, from the left
        bool bt2020 = false;                 // linear values with BT.2020 primaries
        float gain = 1.0f;                   // for a target with linear values
        bool linear = false;                 // the picture has linear values (Output::Encoding::Linear), else sRGB
        bool wide = false;                   // with linear: in BT.2020 (Output::wide), else BT.709
    };
    bool init(VkDevice d, uint32_t slots);
    void ahead();                            // with threads that make pipelines (own_orders.h): orders those for the usual formats of the game's picture
    void shutdown();                         // the device is idle
    // Outside a render pass. picture is in SHADER_READ_ONLY_OPTIMAL. slot as in Renderer::record. same: the slot's last call had this very
    // picture, and its commands may still be on their way. False: nothing was drawn.
    bool record(VkCommandBuffer cb, uint32_t slot, VkImageView picture, const Target& target, bool same = false);
    bool clear(VkCommandBuffer cb, const Target& target);   // black, all of it
    bool no_memory() const { return no_memory_; }   // the pipeline that the last call needed is missing for want of memory, not by the driver
    static bool holds_highlights(VkFormat target);           // values above 1 stay in it

private:
    VkPipeline pipeline(VkFormat format);

    VkDevice d_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkSampler sampler_ = VK_NULL_HANDLE;
    SlotSets sets_;
    struct Made {
        VkFormat format;
        VkPipeline pipeline;              // null: it failed
        bool no_memory;                   // for want of memory: it is tried again. Else the driver refused it
    };
    std::vector<Made> pipelines_;
    uint64_t again_ = 0;                  // so many pictures later
    bool no_memory_ = false;
};

}  // namespace nxrt::own
