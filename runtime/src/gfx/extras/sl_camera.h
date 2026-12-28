// SPDX-License-Identifier: GPL-3.0-or-later
// The camera in Streamline's words, for DLSS (temporal_dlss.cpp) and DLSS-G (framegen.cpp).
#pragma once
#include "extras/temporal.h"

#include "../../../third_party/nvidia_streamline/include/sl.h"
#include "../../../third_party/nvidia_streamline/include/sl_consts.h"

namespace nxrt::extras {

inline void sl_camera(const TemporalCamera& f, sl::Constants& c) {
    const auto mat = [](const float* cm) {   // column-major column-vector matrix -> Streamline's row-major row-vector matrix (the same 16 floats)
        sl::float4x4 m;
        for (int i = 0; i < 4; ++i) m.row[i] = sl::float4(cm[i * 4 + 0], cm[i * 4 + 1], cm[i * 4 + 2], cm[i * 4 + 3]);
        return m;
    };
    constexpr float kIdentity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    c.cameraViewToClip = mat(f.view_to_clip);
    c.clipToCameraView = mat(f.clip_to_view);
    c.clipToLensClip = mat(kIdentity);
    c.clipToPrevClip = mat(f.clip_to_prev_clip);
    c.prevClipToClip = mat(f.prev_clip_to_clip);
    c.cameraPinholeOffset = sl::float2(0.0f, 0.0f);
    c.cameraPos = sl::float3(f.cam_pos[0], f.cam_pos[1], f.cam_pos[2]);
    c.cameraUp = sl::float3(f.cam_up[0], f.cam_up[1], f.cam_up[2]);
    c.cameraRight = sl::float3(f.cam_right[0], f.cam_right[1], f.cam_right[2]);
    c.cameraFwd = sl::float3(f.cam_fwd[0], f.cam_fwd[1], f.cam_fwd[2]);
    c.cameraNear = f.near_z;
    c.cameraFar = f.far_z;
    c.cameraFOV = f.fov_y;
    c.cameraAspectRatio = f.aspect;
}

}  // namespace nxrt::extras
