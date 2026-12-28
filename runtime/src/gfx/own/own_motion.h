// SPDX-License-Identifier: GPL-3.0-or-later
// How our own renderer's parts find and draw what moved by itself since the last frame (Part::draw_motion). The camera's own motion and the
// picture that comes out of it are in own_smooth.h.
#pragma once
#include <algorithm>
#include <array>
#include <map>
#include <span>
#include <vector>

#include "own_part.h"

namespace nxrt::own {

// Values by a key that is not 0, for one frame: cleared and filled again each frame without a new allocation.
template <class T>
class ByKey {
public:
    void clear(size_t expected) {
        size_t n = 64;
        while (n < expected * 2) n *= 2;
        if (slots_.size() < n) slots_.assign(n, {});
        else std::fill(slots_.begin(), slots_.end(), Slot{});
        used_ = 0;
    }
    // The key's value, made on first use. Null when there are more keys than clear was told.
    T* add(uint64_t key, bool* fresh = nullptr) {
        Slot* s = find_slot(key);
        if (!s) return nullptr;
        if (fresh) *fresh = !s->key;
        if (!s->key) {
            if (++used_ > slots_.size() * 3 / 4) return nullptr;
            s->key = key;
        }
        return &s->value;
    }
    size_t size() const { return used_; }
    template <class F> void each_key(F&& f) const {
        for (const Slot& s : slots_)
            if (s.key) f(s.key);
    }
    const T* find(uint64_t key) const {
        const Slot* s = const_cast<ByKey*>(this)->find_slot(key);
        return s && s->key ? &s->value : nullptr;
    }

private:
    struct Slot {
        uint64_t key = 0;
        T value = {};
    };
    Slot* find_slot(uint64_t key) {
        if (slots_.empty() || !key) return nullptr;
        const size_t mask = slots_.size() - 1;
        size_t i = static_cast<size_t>((key * 0x9e3779b97f4a7c15ull) >> 32) & mask;
        for (size_t n = 0; n <= mask; ++n, i = (i + 1) & mask)
            if (!slots_[i].key || slots_[i].key == key) return &slots_[i];
        return nullptr;
    }
    std::vector<Slot> slots_;
    size_t used_ = 0;
};

// Draws meshes with shaders/motion.frag and a vertex shader of the part's: set 0 is Shared::motion_layout, set 1 has the part's storage
// buffers, gl_InstanceIndex is the thing's number: things are counted through the items in order, unless an item says otherwise.
class Movers {
public:
    static constexpr uint32_t kStreams = 5, kNext = UINT32_MAX;
    struct Item {
        const Geometry* geometry;
        const Attribute* streams[kStreams];   // the vertex shader's locations
        uint32_t count = 1;               // things of this shape
        uint32_t first = kNext;           // the number of the first of them
        VkCullModeFlags cull = VK_CULL_MODE_NONE;   // this and the next only with init's one_sided
        bool clockwise = false;           // Faces::set
    };
    // absent: the format that stands in for a stream a mesh does not have, one for each stream the shader reads. fs: in the place of motion.frag.
    // name: PipelineDesc::name. one_sided: Item::cull counts.
    bool init(const Shared& shared, const uint32_t* vs, size_t bytes, std::span<const VkFormat> absent, uint32_t buffers, const uint32_t* fs = nullptr,
              size_t fs_bytes = 0, const char* name = "motion of things", bool one_sided = false);
    void shutdown();
    // This frame's memory, visible to the GPU. Null: there is none.
    void* memory(const Context& c, VkDeviceSize bytes);
    // Buffer `binding` of set 1: a part of memory(), or of `other`.
    void buffer(const Context& c, uint32_t binding, VkDeviceSize offset, VkDeviceSize bytes, const gfx::Buffer* other = nullptr);
    uint32_t draw(Context& c, VkDescriptorSet motion, std::span<const Item> items);   // how many things were drawn
    void try_again() { std::erase_if(pipelines_, [](const auto& p) { return !p.second; }); }   // Part::try_again
    void ahead();                         // Part::ahead

private:
    struct Key {
        std::array<uint32_t, kStreams> formats = {};
        bool strip = false;
        auto operator<=>(const Key&) const = default;
    };
    VkPipeline pipeline(const Key& key);

    const Shared* shared_ = nullptr;
    const char* name_ = "";
    bool one_sided_ = false;
    VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkShaderModule vs_ = VK_NULL_HANDLE, fs_ = VK_NULL_HANDLE;
    SlotSets sets_;
    gfx::Buffer memory_[kSlots], zero_;
    std::vector<VkFormat> absent_;
    std::map<Key, VkPipeline> pipelines_;
};

}  // namespace nxrt::own
