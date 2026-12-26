// SPDX-License-Identifier: GPL-3.0-or-later
// Binds the renderer to nxp.graphics (nxrt/mod_nxp.h): the output size and
// kind a plugin reads. nxp.render needs no binding here: its picture values go
// through extras::set_mod_picture, which the present step already reads.
// Ported from EmblemWeave (github.com/XiONDiGiTaL/EmblemWeave, commit 2edf96c, GPL-3.0-or-later) by XiØN; adapted to this runtime.
#include <functional>

#include "nxrt/extras.h"
#include "nxrt/gfx.h"
#include "nxrt/mod_nxp.h"

namespace nxrt::gfx {
void nxp_render_bind_renderer(Renderer* renderer) {
    if (!renderer) return;
    nxrt::nxmod::nxp::graphics_bind([renderer]() {
        nxrt::nxmod::nxp::GraphicsFrame f{};
        const VkExtent2D extent = renderer->extent();
        f.width = extent.width;
        f.height = extent.height;
        switch (renderer->output_kind()) {
            case extras::OutputKind::Sdr8: f.output = nxrt::nxmod::nxp::kGraphicsOutputSdr8; break;
            case extras::OutputKind::Hdr10: f.output = nxrt::nxmod::nxp::kGraphicsOutputHdr10; break;
            case extras::OutputKind::ScRgb: f.output = nxrt::nxmod::nxp::kGraphicsOutputScrgb; break;
        }
        f.known = f.width > 0 && f.height > 0;
        return f;
    });
}

}  // namespace nxrt::gfx
