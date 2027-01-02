// SPDX-License-Identifier: GPL-3.0-or-later
// Small Vulkan helpers for our own renderer's parts (own_vk.h).
#include "own_vk.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <iterator>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <type_traits>
#include <unordered_map>

#include "nvn/nvn_pipeline.h"
#include "nxrt/config.h"
#include "own_orders.h"
#include "own_pipelines.h"
#include "vk_gauges.h"

namespace nxrt::own {

static std::atomic<bool> g_waits_for_all{false};
void barriers_for(const gfx::Device& dev) { g_waits_for_all = dev.properties().vendorID == 0x8086; }

void drawn_on_again(VkCommandBuffer cb) {
    if (!g_waits_for_all.load(std::memory_order_relaxed)) return;
    VkMemoryBarrier2 all = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                            VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.memoryBarrierCount = 1;
    di.pMemoryBarriers = &all;
    vkCmdPipelineBarrier2(cb, &di);
}

void image_barrier(VkCommandBuffer cb, VkImage image, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 src_stage,
                   VkAccessFlags2 src_access, VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access, uint32_t layers) {
    VkImageMemoryBarrier2 b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = src_stage;
    b.srcAccessMask = src_access;
    b.dstStageMask = dst_stage;
    b.dstAccessMask = dst_access;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {aspect, 0, 1, 0, layers};
    VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.imageMemoryBarrierCount = 1;
    di.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cb, &di);
    const bool was_read = from == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL || from == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    const bool drawn_on = to == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL || to == VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
    if (was_read && drawn_on) drawn_on_again(cb);
}

void (*module_for_test)(const uint32_t* code, size_t bytes) = nullptr;

VkShaderModule make_module(VkDevice d, const uint32_t* code, size_t bytes) {
    if (module_for_test) module_for_test(code, bytes);
    VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = bytes;
    mi.pCode = code;
    std::vector<uint32_t> salted;
    if (const std::string salt = config_get_str("gfx", "own_spirv_salt", ""); !salt.empty()) {
        salted = nvn::be::gpu::salted_spirv(code, bytes / 4, salt);
        mi.codeSize = salted.size() * 4;
        mi.pCode = salted.data();
    }
    VkShaderModule m = VK_NULL_HANDLE;
    if (const VkResult r = vkCreateShaderModule(d, &mi, nullptr, &m); r != VK_SUCCESS) return not_made("a shader", r, true), VK_NULL_HANDLE;
    vk_gauge_shader_modules().add(1);
    return m;
}

namespace {
constexpr VkShaderStageFlagBits kStages[] = {VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT, VK_SHADER_STAGE_COMPUTE_BIT};
std::mutex g_uses_mutex;                  // of both
StageUse g_most;
std::unordered_map<VkDescriptorSetLayout, std::array<StageUse, std::size(kStages)>> g_uses;   // of each set layout there is
}  // namespace

StageUse most_in_a_stage() {
    const std::lock_guard lk(g_uses_mutex);
    return g_most;
}
void forget_most() {
    const std::lock_guard lk(g_uses_mutex);
    g_most = {};
}

VkDescriptorSetLayout make_set_layout(VkDevice d, const std::vector<VkDescriptorSetLayoutBinding>& bindings, const void* next,
                                      VkDescriptorSetLayoutCreateFlags flags, VkResult* why, bool* supported) {
    VkDescriptorSetLayoutCreateInfo i = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, next, flags};
    i.bindingCount = static_cast<uint32_t>(bindings.size());
    i.pBindings = bindings.data();
    if (supported) {
        VkDescriptorSetLayoutSupport support = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_SUPPORT};
        vkGetDescriptorSetLayoutSupport(d, &i, &support);
        *supported = support.supported;
        if (!*supported) return VK_NULL_HANDLE;
    }
    VkDescriptorSetLayout l = VK_NULL_HANDLE;
    const VkResult r = vkCreateDescriptorSetLayout(d, &i, nullptr, &l);
    if (why) *why = r;
    if (r != VK_SUCCESS) return not_made("a layout of descriptors", r), VK_NULL_HANDLE;
    vk_gauge_descriptor_set_layouts().add(1);
    std::array<StageUse, std::size(kStages)> uses{};
    const bool more = flags & VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
    for (const VkDescriptorSetLayoutBinding& b : bindings)
        for (size_t s = 0; s < std::size(kStages); ++s) {
            if (!(b.stageFlags & kStages[s])) continue;
            const bool both = b.descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            if (!more && (both || b.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER)) uses[s].samplers += b.descriptorCount;
            if (!more && (both || b.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE)) uses[s].textures += b.descriptorCount;
            if (b.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || b.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC) uses[s].buffers += b.descriptorCount;
            if (b.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) uses[s].images += b.descriptorCount;
            if (b.descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || b.descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) uses[s].uniforms += b.descriptorCount;
        }
    const std::lock_guard lk(g_uses_mutex);
    g_uses[l] = uses;
    return l;
}

VkPipelineLayout make_pipeline_layout(VkDevice d, const std::vector<VkDescriptorSetLayout>& sets, const VkPushConstantRange* push) {
    VkPipelineLayoutCreateInfo i = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    i.setLayoutCount = static_cast<uint32_t>(sets.size());
    i.pSetLayouts = sets.data();
    i.pushConstantRangeCount = push ? 1 : 0;
    i.pPushConstantRanges = push;
    VkPipelineLayout l = VK_NULL_HANDLE;
    if (const VkResult r = vkCreatePipelineLayout(d, &i, nullptr, &l); r != VK_SUCCESS) return not_made("a pipeline layout", r), VK_NULL_HANDLE;
    vk_gauge_pipeline_layouts().add(1);
    const std::lock_guard lk(g_uses_mutex);
    StageUse& most = g_most;
    for (size_t s = 0; s < std::size(kStages); ++s) {
        StageUse all;
        for (const VkDescriptorSetLayout set : sets)
            if (const auto it = g_uses.find(set); it != g_uses.end()) {
                all.samplers += it->second[s].samplers;
                all.textures += it->second[s].textures;
                all.buffers += it->second[s].buffers;
                all.images += it->second[s].images;
                all.uniforms += it->second[s].uniforms;
            }
        most = {std::max(most.samplers, all.samplers), std::max(most.textures, all.textures), std::max(most.buffers, all.buffers), std::max(most.images, all.images),
                std::max(most.uniforms, all.uniforms), std::max(most.sets, static_cast<uint32_t>(sets.size()))};
    }
    return l;
}

VkSampler make_sampler(VkDevice d, const VkSamplerCreateInfo& info) {
    VkSampler s = VK_NULL_HANDLE;
    if (const VkResult r = vkCreateSampler(d, &info, nullptr, &s); r != VK_SUCCESS) return not_made("a sampler", r), VK_NULL_HANDLE;
    vk_gauge_samplers().add(1);
    return s;
}

bool make_view(VkDevice d, const VkImageViewCreateInfo& info, VkImageView* view) {
    const VkResult r = vkCreateImageView(d, &info, nullptr, view);
    if (r != VK_SUCCESS) not_made("a view of an image", r);
    return r == VK_SUCCESS;
}

void drop(VkDevice d, VkShaderModule& m) {
    if (m) { vkDestroyShaderModule(d, m, nullptr); vk_gauge_shader_modules().sub(1); }
    m = VK_NULL_HANDLE;
}
void drop(VkDevice d, VkDescriptorSetLayout& l) {
    if (l) {
        {
            const std::lock_guard lk(g_uses_mutex);   // before it goes: another may get the same handle
            g_uses.erase(l);
        }
        vkDestroyDescriptorSetLayout(d, l, nullptr);
        vk_gauge_descriptor_set_layouts().sub(1);
    }
    l = VK_NULL_HANDLE;
}
void drop(VkDevice d, VkPipelineLayout& l) {
    if (l) { vkDestroyPipelineLayout(d, l, nullptr); vk_gauge_pipeline_layouts().sub(1); }
    l = VK_NULL_HANDLE;
}
void drop(VkDevice d, VkPipeline& p) {
    if (p) { vkDestroyPipeline(d, p, nullptr); vk_gauge_pipelines().sub(1); }
    p = VK_NULL_HANDLE;
}
void drop(VkDevice d, VkSampler& s) {
    if (s) { vkDestroySampler(d, s, nullptr); vk_gauge_samplers().sub(1); }
    s = VK_NULL_HANDLE;
}

bool SlotSets::init(VkDevice d, VkDescriptorSetLayout layout, const std::vector<VkDescriptorPoolSize>& per_set, uint32_t count,
                    VkDescriptorPoolCreateFlags flags, VkResult* why) {
    std::vector<VkDescriptorPoolSize> sizes = per_set;
    for (VkDescriptorPoolSize& s : sizes) s.descriptorCount *= count;
    VkDescriptorPoolCreateInfo pi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pi.flags = flags;
    pi.maxSets = count;
    pi.poolSizeCount = static_cast<uint32_t>(sizes.size());
    pi.pPoolSizes = sizes.data();
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkResult r = vkCreateDescriptorPool(d, &pi, nullptr, &pool);
    if (why) *why = r;
    if (r != VK_SUCCESS) return not_made("a pool of descriptors", r), false;
    pool_ = pool;
    vk_gauge_descriptor_pools().add(1);
    const std::vector<VkDescriptorSetLayout> layouts(count, layout);
    std::vector<VkDescriptorSet> sets(count);
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = pool_;
    ai.descriptorSetCount = count;
    ai.pSetLayouts = layouts.data();
    r = vkAllocateDescriptorSets(d, &ai, sets.data());
    if (why) *why = r;
    if (r != VK_SUCCESS) return not_made("sets of descriptors", r), false;
    vk_gauge_descriptor_sets().add(count);
    sets_ = std::move(sets);
    return true;
}

void SlotSets::shutdown(VkDevice d) {
    vk_gauge_descriptor_sets().sub(static_cast<int64_t>(sets_.size()));   // freed with the pool
    sets_.clear();
    if (pool_) { vkDestroyDescriptorPool(d, pool_, nullptr); vk_gauge_descriptor_pools().sub(1); }
    pool_ = VK_NULL_HANDLE;
}

namespace {
VkPipeline build(VkDevice d, const PipelineDesc& desc, bool only_ready) {
    VkPipelineShaderStageCreateInfo stages[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = desc.vs;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = desc.fs;
    stages[0].pName = stages[1].pName = "main";
    const uint32_t on[] = {desc.projected, desc.one_layer ? 1u : desc.common ? 2u : 0u, desc.lamp_shadows, desc.plain, desc.figure};
    const VkSpecializationMapEntry options[] = {{0, 0, sizeof on[0]}, {1, sizeof on[0], sizeof on[0]}, {2, 2 * sizeof on[0], sizeof on[0]}, {3, 3 * sizeof on[0], sizeof on[0]},
                                                {4, 4 * sizeof on[0], sizeof on[0]}};
    const VkSpecializationInfo special{5, options, sizeof on, on};
    if (desc.projected || desc.one_layer || desc.common || desc.lamp_shadows || desc.plain || desc.figure) stages[1].pSpecializationInfo = &special;
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = desc.topology;
    ia.primitiveRestartEnable = desc.topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.depthClampEnable = desc.depth_clamp;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = desc.cull;
    rs.frontFace = desc.front;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    ds.depthTestEnable = desc.depth_test;
    ds.depthWriteEnable = desc.depth_write;
    ds.depthCompareOp = desc.compare;
    VkPipelineColorBlendAttachmentState plain = {};
    if (!desc.no_color) plain.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    const VkPipelineColorBlendAttachmentState larger = {VK_TRUE, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_ADD,
                                                        VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_MAX, VK_COLOR_COMPONENT_A_BIT};
    const VkPipelineColorBlendAttachmentState blends[] = {desc.blend ? *desc.blend : plain, desc.over_surfaces ? larger : plain, plain};
    const VkFormat formats[] = {desc.color, desc.twice ? desc.color : VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM};
    const uint32_t colors = desc.color == VK_FORMAT_UNDEFINED ? 0 : desc.surfaces ? 3 : desc.twice ? 2 : 1;
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = colors;
    cb.pAttachments = blends;
    VkDynamicState dyn[9] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount = 2;
    if (desc.dynamic_stride) dyn[dy.dynamicStateCount++] = VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE;
    if (desc.dynamic_rate) dyn[dy.dynamicStateCount++] = VK_DYNAMIC_STATE_FRAGMENT_SHADING_RATE_KHR;
    if (desc.dynamic_depth)
        for (const VkDynamicState s : {VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP}) dyn[dy.dynamicStateCount++] = s;
    if (desc.dynamic_faces) {
        dyn[dy.dynamicStateCount++] = VK_DYNAMIC_STATE_CULL_MODE;
        dyn[dy.dynamicStateCount++] = VK_DYNAMIC_STATE_FRONT_FACE;
    }
    dy.pDynamicStates = dyn;
    VkPipelineRenderingCreateInfo pri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    pri.colorAttachmentCount = colors;
    pri.pColorAttachmentFormats = formats;
    pri.depthAttachmentFormat = desc.depth;
    // The game's vertex data is read as it is: an index beyond it must not reach other memory.
    VkPipelineRobustnessCreateInfo robust = {VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO};
    robust.vertexInputs = VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS;
    if (desc.robust_vertices) pri.pNext = &robust;
    VkGraphicsPipelineCreateInfo gpi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &pri};
    gpi.stageCount = desc.fs ? 2 : 1;
    gpi.pStages = stages;
    gpi.pVertexInputState = &desc.vertex;
    gpi.pInputAssemblyState = &ia;
    gpi.pViewportState = &vp;
    gpi.pRasterizationState = &rs;
    gpi.pMultisampleState = &ms;
    gpi.pDepthStencilState = &ds;
    gpi.pColorBlendState = &cb;
    gpi.pDynamicState = &dy;
    gpi.layout = desc.layout;
    return only_ready ? ready_pipeline(d, gpi, desc.name) : create_pipeline(d, gpi, desc.name);
}
}  // namespace

VkPipeline make_pipeline(VkDevice d, const PipelineDesc& desc) { return build(d, desc, false); }

VkPipeline make_pipeline(VkDevice d, const PipelineDesc& desc, bool& later) {
    struct Copy {
        PipelineDesc desc;
        std::vector<VkVertexInputBindingDescription> bindings;
        std::vector<VkVertexInputAttributeDescription> attributes;
        VkPipelineColorBlendAttachmentState blend = {};
    };
    const auto copy = std::make_shared<Copy>();
    PipelineDesc& c = copy->desc = desc;
    copy->bindings.assign(desc.vertex.pVertexBindingDescriptions, desc.vertex.pVertexBindingDescriptions + desc.vertex.vertexBindingDescriptionCount);
    copy->attributes.assign(desc.vertex.pVertexAttributeDescriptions, desc.vertex.pVertexAttributeDescriptions + desc.vertex.vertexAttributeDescriptionCount);
    c.vertex.pVertexBindingDescriptions = copy->bindings.data();
    c.vertex.pVertexAttributeDescriptions = copy->attributes.data();
    if (desc.blend) {
        copy->blend = *desc.blend;
        c.blend = &copy->blend;
    }
    std::string key;                      // all that tells two of them apart
    const auto add = [&](const auto& v) {
        static_assert(std::is_trivially_copyable_v<std::remove_cvref_t<decltype(v)>>);
        key.append(reinterpret_cast<const char*>(&v), sizeof v);
    };
    add(desc.layout), add(desc.vs), add(desc.fs), add(desc.cull), add(desc.front), add(desc.color), add(desc.depth), add(desc.compare);
    for (const bool b : {desc.dynamic_faces, desc.dynamic_depth, desc.dynamic_stride, desc.dynamic_rate, desc.robust_vertices, desc.depth_test, desc.depth_write, desc.depth_clamp,
                         desc.surfaces, desc.over_surfaces, desc.projected, desc.one_layer, desc.common, desc.lamp_shadows, desc.plain, desc.no_color, desc.blend != nullptr})
        add(b);
    add(desc.figure);
    add(copy->blend);
    const size_t kind = formats_come_free() ? key.size() : 0;   // from here on only how the vertices are read
    add(desc.topology);
    add(desc.vertex.vertexBindingDescriptionCount);
    for (const auto& v : copy->bindings) add(v);
    for (const auto& v : copy->attributes) add(v);
    return order(d, std::move(key), [d, copy] { return build(d, copy->desc, false); }, later, kind, [d, copy] { return build(d, copy->desc, true); });
}

int retired_throws_for_test = 0;

void Retired::room() {
    if (retired_throws_for_test > 0 && !--retired_throws_for_test) throw std::bad_alloc();
    if (items_.size() == items_.capacity()) items_.reserve(std::max<size_t>(2 * items_.size(), 64));
}

void Retired::collect(gfx::Device& dev, uint64_t frame, uint32_t slots) {
    std::erase_if(items_, [&](Item& r) {
        if (frame - r.at <= slots) return false;
        if (r.image) { dev.destroy_image(r.image); ++returned_; }
        if (r.buffer) dev.destroy_buffer(r.buffer);
        return true;
    });
}

void Retired::all(gfx::Device& dev) {
    for (Item& r : items_) {
        if (r.image) { dev.destroy_image(r.image); ++returned_; }
        if (r.buffer) dev.destroy_buffer(r.buffer);
    }
    items_.clear();
}

}  // namespace nxrt::own
