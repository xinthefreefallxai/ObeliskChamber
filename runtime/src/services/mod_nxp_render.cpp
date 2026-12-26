// SPDX-License-Identifier: GPL-3.0-or-later
// nxp.render v1: host-owned frame effects. A plugin sets parameters; this
// runtime owns the pass, the resources and the ordering. Contract in
// nxrt/mod_nxp.h and Trinity's include/nxp/nxp.h.
//
// This runtime has no scene grade before the tone map, so only the picture
// controls are offered (kRenderCapPicture): contrast, saturation, black level and
// gamma go to the present step's picture pass (extras::set_mod_picture), which
// already runs for the player's own picture controls. No new GPU work and no new
// resource lifetime; with no mod grade set the frame is untouched. Exposure,
// shadows and highlights have no pass here, so set_grade refuses them away from
// neutral, as the contract asks for a capability not advertised.
// Ported from EmblemWeave (github.com/XiONDiGiTaL/EmblemWeave, commit 2edf96c, GPL-3.0-or-later) by XiØN; adapted to this runtime.
#include "nxrt/mod_nxp.h"

#include <cmath>
#include <functional>
#include <mutex>
#include <utility>

#include "nxrt/extras.h"
#include "nxrt/log.h"

namespace nxrt::nxmod::nxp {
namespace {

constexpr const char* kTag = "nxmod";

std::mutex g_mu;
RenderGrade g_grade{};   // the last accepted parameters
bool g_active = false;   // a grade is applied; false leaves the frame alone
GradeSink g_sink;        // optional listener (tests); called under g_mu

bool within(float value, float lo, float hi) { return std::isfinite(value) && value >= lo && value <= hi; }

// The neutral grade, used by clear_grade() and by an `enabled = 0` call: the
// parameters are remembered but the frame is not touched.
RenderGrade neutral() {
    RenderGrade g{};
    g.size = kRenderGradeSize;
    g.version = kVersion;
    g.contrast = 1.0f;
    g.saturation = 1.0f;
    g.shadows = 1.0f;
    g.highlights = 1.0f;
    g.gamma = 1.0f;
    g.enabled = 0;
    return g;
}

// The picture pass reads the mod's four values in place of the player's picture
// controls while a grade is active (extras::picture_live); the player's
// colour-blind filter stays as it is.
void apply_locked() {
    const RenderGrade g = g_active ? g_grade : neutral();
    extras::set_mod_picture(g_active, g.contrast, g.saturation, g.black, g.gamma);
    if (g_sink) g_sink(g_active, g);
}

int table_frame_info(RenderFrameInfo* out) {
    // Nothing is bound to a renderer here, so this host cannot describe a frame:
    // it says so rather than filling members with guesses.
    (void)out;
    return 0;
}

int table_set_grade(const RenderGrade* grade) {
    if (!grade || grade->version != kVersion || grade->size < kRenderGradeShortSize) {
        NXLOG_W(kTag, "nxp.render: set_grade rejected, bad argument or size");
        return 0;
    }
    const bool full = grade->size >= kRenderGradeSize;
    if (!within(grade->exposure, -2.0f, 2.0f) || !within(grade->contrast, 0.5f, 1.5f) ||
        !within(grade->saturation, 0.0f, 2.0f) || !within(grade->shadows, 0.5f, 1.5f) ||
        !within(grade->highlights, 0.5f, 1.5f)) {
        NXLOG_W(kTag, "nxp.render: set_grade rejected, a value is out of range");
        return 0;
    }
    float gamma = 1.0f;
    float black = 0.0f;
    if (full) {
        gamma = grade->gamma;
        black = grade->black;
        if (!within(gamma, 0.5f, 2.0f) || !within(black, -0.5f, 0.25f)) {
            NXLOG_W(kTag, "nxp.render: set_grade rejected, an output control is out of range");
            return 0;
        }
    }

    // Trinity's contract (include/nxp/nxp.h, nxp.render): a capability this host does not advertise makes set_grade answer 0.
    // Exposure, shadows and highlights are the scene grade, which this runtime does not have, so only their neutral values pass.
    constexpr float kEps = 1e-4f;   // a slider's or float maths' near-neutral value still counts as neutral
    if (std::fabs(grade->exposure) > kEps || std::fabs(grade->shadows - 1.0f) > kEps || std::fabs(grade->highlights - 1.0f) > kEps) {
        NXLOG_W(kTag, "nxp.render: set_grade rejected, exposure/shadows/highlights are not served here (picture controls only)");
        return 0;
    }

    std::lock_guard<std::mutex> lk(g_mu);
    g_grade = neutral();
    g_grade.exposure = grade->exposure;
    g_grade.contrast = grade->contrast;
    g_grade.saturation = grade->saturation;
    g_grade.shadows = grade->shadows;
    g_grade.highlights = grade->highlights;
    g_grade.gamma = gamma;
    g_grade.black = black;
    g_grade.enabled = (!full || grade->enabled != 0) ? 1 : 0;
    // An enabled grade replaces the player's picture controls even when its values are neutral: a mod may want a flat picture.
    g_active = g_grade.enabled != 0;
    apply_locked();
    return 1;
}

void table_clear_grade() {
    std::lock_guard<std::mutex> lk(g_mu);
    g_grade = neutral();
    g_active = false;
    apply_locked();
}

uint32_t table_capabilities() { return kRenderCapPicture; }   // no scene grade in this runtime (header comment)

RenderTable g_table{};

}  // namespace

uint32_t render_capabilities() { return table_capabilities(); }

int render_frame_info(RenderFrameInfo* out) { return table_frame_info(out); }

int render_set_grade(const RenderGrade* grade) { return table_set_grade(grade); }

void render_clear_grade() { table_clear_grade(); }

const RenderTable* render_table() {
    static const bool ready = [] {
        g_table.size = kRenderSize;
        g_table.version = kVersion;
        g_table.capabilities = &table_capabilities;
        g_table.frame_info = &table_frame_info;
        g_table.set_grade = &table_set_grade;
        g_table.clear_grade = &table_clear_grade;
        return true;
    }();
    (void)ready;
    return &g_table;
}

void render_bind(GradeSink sink) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_sink = std::move(sink);
    if (g_sink) g_sink(g_active, g_active ? g_grade : neutral());
}

void render_reset_for_tests() {
    std::lock_guard<std::mutex> lk(g_mu);
    g_grade = neutral();
    g_active = false;
    g_sink = nullptr;
}

}  // namespace nxrt::nxmod::nxp
