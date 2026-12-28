// SPDX-License-Identifier: GPL-3.0-or-later
// What our renderer needs of a graphics card (own_card.h).
#include "own_card.h"

#include <algorithm>

#include "own_part.h"
#include "own_textures.h"

namespace nxrt::own {
namespace {
struct Need {
    const char* what;
    bool (*met)(const Card&);
};
// Not in here, because every card with Vulkan 1.3 has it: shaders that turn a pixel into a helper (shaderDemoteToHelperInvocation), 128 bytes of push constants,
// four colour attachments, the depth images of 16 bits and all that we do with the usual colour formats (RGBA16F, RGBA8, RG8, R8, RG16F, R16F, R32F, R32UI).
// Where a part has another way without a feature it asks for that itself (fragment stores, dual source blending, a depth clamp, a filter for D16 and others).
constexpr Need kNeeds[] = {
    {"a table of 1024 textures that shaders index freely (descriptorIndexing, runtimeDescriptorArray, descriptors for a stage)",
     [](const Card& c) { return c.can.runtimeDescriptorArray && table_size(c.limits, c.after, c.can).textures; }},
    {"storage images of one and two channels (shaderStorageImageExtendedFormats)", [](const Card& c) { return c.has.shaderStorageImageExtendedFormats == VK_TRUE; }},
    {"5 descriptor sets at once (maxBoundDescriptorSets)", [](const Card& c) { return c.limits.maxBoundDescriptorSets >= kMostSets; }},
    {"9 storage buffers for a stage (maxPerStageDescriptorStorageBuffers)", [](const Card& c) { return c.limits.maxPerStageDescriptorStorageBuffers >= kMostStorageBuffers; }},
    {"48 textures with samplers for a stage beside that table (maxPerStageDescriptorSamplers, maxPerStageDescriptorSampledImages)",
     [](const Card& c) { return std::min(c.limits.maxPerStageDescriptorSamplers, c.limits.maxPerStageDescriptorSampledImages) >= kMostTextures; }},
    {"11 storage buffers and colours together for a fragment shader (maxFragmentCombinedOutputResources)",
     [](const Card& c) { return c.limits.maxFragmentCombinedOutputResources >= kMostWritten; }},
    {"work groups of 256 (maxComputeWorkGroupInvocations)", [](const Card& c) { return c.limits.maxComputeWorkGroupInvocations >= kMostInGroup; }},
    {"depth of 32 bits to draw into and to read (D32_SFLOAT)", [](const Card& c) {
        constexpr VkFormatFeatureFlags kBoth = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        return (c.depth & kBoth) == kBoth;
    }},
};
}  // namespace

void (*card_for_test)(Card&) = nullptr;

Card card_of(VkPhysicalDevice card) {
    Card c;
    VkPhysicalDeviceFeatures2 f = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &c.can};
    vkGetPhysicalDeviceFeatures2(card, &f);
    c.has = f.features;
    VkPhysicalDeviceProperties2 p = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &c.after};
    vkGetPhysicalDeviceProperties2(card, &p);
    c.limits = p.properties.limits;
    VkFormatProperties d;
    vkGetPhysicalDeviceFormatProperties(card, kDepthFormat, &d);
    c.depth = d.optimalTilingFeatures;
    c.can.pNext = c.after.pNext = nullptr;
    if (card_for_test) card_for_test(c);
    return c;
}

std::string card_lacks(const Card& card) {
    std::string all;
    for (const Need& n : kNeeds)
        if (!n.met(card)) all += (all.empty() ? "" : "; ") + std::string(n.what);
    return all;
}

}  // namespace nxrt::own
