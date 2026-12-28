// SPDX-License-Identifier: GPL-3.0-or-later
// Our own renderer's crowds (nxrt/own_crowd.h): one instanced draw of flat pictures for each. The people stay where they are, so each crowd is uploaded
// once and kept. shaders/crowd.vert turns the pictures and picks their cells.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>
#include <vector>

#include "nxrt/log.h"
#include "own_part.h"
#include "own_textures.h"

namespace nxrt::own {
namespace {
#include "shaders/spv/crowd.frag.inc"
#include "shaders/spv/crowd_surfaces.frag.inc"
#include "shaders/spv/crowd.vert.inc"
constexpr const char* kTag = "own";
constexpr uint64_t kCrowdAge = 600;                    // frames that an unused one is kept for

// As shaders/crowd.vert has it.
struct Push {
    float size[2], pivot[2], cells[2], pictures, first, moment;
};

class CrowdPart final : public Part {
public:
    const char* name() const override { return "crowd"; }
    bool init(const Shared& shared) override;
    void shutdown() override;
    void prepare(Context& c) override;
    void draw(Context& c, Stage stage) override;
    bool in_scene(Stage s) const override { return s == Stage::Solid; }

private:
    struct Held {
        uint64_t stamp = 0;
        gfx::Buffer people;
        uint64_t used = 0;                             // the last frame with it
    };
    const Held* hold(Context& c, const Crowd& crowd);
    void left_out(Context& c, const Crowd& crowd, const char* why);
    struct Run {
        Push push;
        uint32_t set, count;
    };

    const Shared* shared_ = nullptr;
    VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline pipe_ = VK_NULL_HANDLE, shaded_ = VK_NULL_HANDLE;   // the second writes the surface images too (Context::surfaces)
    SlotSets sets_;
    std::vector<Held> held_;
    std::vector<Run> runs_;                            // this frame's
    bool told_ = false;                                // logged
    LongMissing missing_;                              // the crowds that left_out has told
};

bool CrowdPart::init(const Shared& shared) {
    shared_ = &shared;
    VkDevice d = shared.dev->device();
    constexpr VkDescriptorType kStorage = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kPicture = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    set_layout_ = make_set_layout(d, {{0, kStorage, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr}, {1, kPicture, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                                      {2, kPicture, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}});
    if (!set_layout_ || !sets_.init(d, set_layout_, {{kStorage, 1}, {kPicture, 2}}, kSlots * kMostCrowds)) return false;
    const VkPushConstantRange push = {VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(Push)};
    layout_ = part_layout(shared, set_layout_, &push);
    VkShaderModule vs = make_module(d, kCrowdVert, sizeof kCrowdVert), fs = make_module(d, kCrowdFrag, sizeof kCrowdFrag),
                   surfaces = shared.surfaces ? make_module(d, kCrowdSurfacesFrag, sizeof kCrowdSurfacesFrag) : VK_NULL_HANDLE;
    if (layout_ && vs && fs) {
        PipelineDesc pd;
        pd.name = "crowd";
        pd.layout = layout_;
        pd.vs = vs;
        pd.fs = fs;
        pd.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
        pd.color = kSceneFormat;
        pd.depth = kDepthFormat;
        pd.depth_test = pd.depth_write = true;
        pipe_ = make_pipeline(d, pd);
        pd.name = "crowd, with surfaces";
        pd.fs = surfaces;
        pd.surfaces = true;
        if (surfaces) shaded_ = make_pipeline(d, pd);
    }
    drop(d, vs);
    drop(d, fs);
    drop(d, surfaces);
    return pipe_ != VK_NULL_HANDLE;
}

void CrowdPart::shutdown() {
    if (!shared_) return;
    VkDevice d = shared_->dev->device();
    drop(d, pipe_);
    drop(d, shaded_);
    drop(d, layout_);
    sets_.shutdown(d);
    drop(d, set_layout_);
    for (Held& h : held_) shared_->dev->destroy_buffer(h.people);
    held_.clear();
    runs_.clear();
    shared_ = nullptr;
}

// The crowd's people on the graphics card, null: there is no memory for them.
const CrowdPart::Held* CrowdPart::hold(Context& c, const Crowd& crowd) {
    const auto it = std::ranges::find(held_, crowd.stamp, &Held::stamp);
    if (it != held_.end()) {
        it->used = c.number;
        return &*it;
    }
    Held h = {crowd.stamp, {}, c.number};
    const size_t bytes = crowd.people->size() * sizeof(CrowdPerson);
    if (shared_->dev->create_buffer(bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, gfx::MemoryUse::Upload, &h.people, "own crowd") != VK_SUCCESS || !h.people.mapped) {
        if (h.people) shared_->dev->destroy_buffer(h.people);
        if (!std::exchange(told_, true)) NXLOG_W(kTag, "no memory for a crowd of %zu: it is left out", crowd.people->size());
        return nullptr;
    }
    std::memcpy(h.people.mapped, crowd.people->data(), bytes);
    shared_->dev->flush_buffer(h.people);
    return &held_.emplace_back(h);
}

// Told once for each crowd that stays away. One whose picture is only late is not told.
void CrowdPart::left_out(Context& c, const Crowd& crowd, const char* why) {
    const auto people = static_cast<uint32_t>(crowd.people->size());
    c.stats.dropped += people;
    if (missing_.tell(crowd.stamp, static_cast<uint32_t>(c.number)))
        NXLOG_W(kTag, "a crowd of %u is not drawn: %s (pictures 0x%05llx and 0x%05llx)%s", people, why, static_cast<unsigned long long>(crowd.color & 0xfffff),
                static_cast<unsigned long long>(crowd.normal & 0xfffff), missing_.full() ? ". More are not named" : "");
}

void CrowdPart::prepare(Context& c) {
    runs_.clear();
    uint32_t people = 0;
    for (const Crowd& crowd : c.scene->world->crowds) {
        if (!crowd.people || crowd.people->empty() || !crowd.columns || !crowd.rows || !crowd.pictures || !c.texture) continue;
        if (runs_.size() == kMostCrowds || crowd.people->size() > kMostPeople) {
            left_out(c, crowd, "there are too many");
            continue;
        }
        const Picture color = c.texture(crowd.color), normal = c.texture(crowd.normal);
        if (!color.layers || !color.sampler || !normal.layers || !normal.sampler) {
            ++c.stats.textures_missing;
            const auto stays_away = [](const Picture& p) { return !p.view && !p.layers && !p.volume; };
            left_out(c, crowd, stays_away(color) || stays_away(normal) ? "a picture is not there" : "a picture has no layers or no sampler");
            continue;
        }
        const Held* h = hold(c, crowd);
        if (!h) {
            c.stats.dropped += static_cast<uint32_t>(crowd.people->size());   // hold has told it
            continue;
        }
        const auto n = static_cast<uint32_t>(runs_.size()), count = static_cast<uint32_t>(crowd.people->size());
        const VkDescriptorSet set = sets_[c.slot * kMostCrowds + n];
        const VkDescriptorBufferInfo list = {h->people.buffer, 0, VK_WHOLE_SIZE};
        const VkDescriptorImageInfo images[2] = {{color.sampler, color.layers, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                                 {normal.sampler, normal.layers, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
        VkWriteDescriptorSet w[3];
        for (uint32_t i = 0; i < 3; ++i)
            w[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, i, 0, 1, i ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                    i ? &images[i - 1] : nullptr, i ? nullptr : &list, nullptr};
        vkUpdateDescriptorSets(shared_->dev->device(), 3, w, 0, nullptr);
        // The clock runs for hours: whole rounds are taken off where there are digits enough for it.
        const double moment = std::fmod(double{c.scene->world->time} * 60 * crowd.speed, static_cast<double>(crowd.pictures));
        runs_.push_back({{{crowd.size[0], crowd.size[1]}, {crowd.pivot[0], crowd.pivot[1]}, {static_cast<float>(crowd.columns), static_cast<float>(crowd.rows)},
                          static_cast<float>(crowd.pictures), static_cast<float>(crowd.first_picture), static_cast<float>(moment)},
                         c.slot * kMostCrowds + n, count});
        people += count;
    }
    for (Held& h : held_)
        if (c.number - h.used > kCrowdAge) shared_->retired->push(h.people, c.number);
    std::erase_if(held_, [](const Held& h) { return !h.people; });
    if (!runs_.empty() && shared_->surfaces && !shaded_) c.surfaces_failed = true;   // whether this view has surface images is not known yet
    if (!runs_.empty() && c.number % 600 == 1) NXLOG_I(kTag, "crowds: %u people in %zu draws", people, runs_.size());
}

void CrowdPart::draw(Context& c, Stage stage) {
    if (stage != Stage::Solid || runs_.empty()) return;
    const VkPipeline pipe = c.surfaces ? shaded_ : pipe_;
    if (!pipe) {                          // the renderer draws the solids again without surfaces
        c.surfaces_failed = true;
        for (const Run& r : runs_) c.stats.dropped += r.count;
        return;
    }
    bind_shared(c, *shared_, layout_);
    vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    for (const Run& r : runs_) {
        const VkDescriptorSet set = sets_[r.set];
        vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 3, 1, &set, 0, nullptr);
        vkCmdPushConstants(c.cb, layout_, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof r.push, &r.push);
        vkCmdDraw(c.cb, 4, r.count, 0, 0);
        ++c.stats.draws;
        c.stats.instances += r.count;
        c.stats.seen += r.count;
    }
}
}  // namespace

std::unique_ptr<Part> make_crowd_part() { return std::make_unique<CrowdPart>(); }

}  // namespace nxrt::own
