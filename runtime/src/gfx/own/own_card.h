// SPDX-License-Identifier: GPL-3.0-or-later
// What our renderer needs of a graphics card beyond what Vulkan 1.3 promises of every one, in one table. It is asked before anything of ours is made: a call
// with something that the card does not have need not fail, it may do anything.
#pragma once
#include <volk.h>

#include <cstdint>
#include <string>

namespace nxrt::own {

struct Card {
    VkPhysicalDeviceLimits limits = {};
    VkPhysicalDeviceVulkan12Properties after = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};   // the limits of sets that are written after binding
    VkPhysicalDeviceFeatures has = {};
    VkPhysicalDeviceVulkan12Features can = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkFormatFeatureFlags depth = 0;       // of kDepthFormat
};
Card card_of(VkPhysicalDevice card);      // the device is made with every core feature that its card has
std::string card_lacks(const Card& card); // the names of what is missing. Empty: ours can run on it
extern void (*card_for_test)(Card&);      // changes what the card is said to have

// The most that our pipeline layouts and shaders have (test_own_materials.cpp counts them). kMostTextures: beside the table, with some to spare.
inline constexpr uint32_t kMostSets = 5, kMostStorageBuffers = 9, kMostStorageImages = 4, kMostUniformBuffers = 12, kMostTextures = 48, kMostWritten = 11, kMostInGroup = 256;

}  // namespace nxrt::own
