# Compiles the output pass shaders (GLSL below) with glslc (Vulkan SDK), validates each with spirv-val, and writes
# src/gfx/extras/extras_shaders.inc (uint32 arrays). The .inc is committed, so building the runtime does not need the SDK.
# Run: python -I scripts/gen_extras_shaders.py   (exit 1 and no .inc written if any shader fails to compile or validate)
#
# The output pass encodes the game's final picture for the swapchain (sRGB, HDR10 or scRGB) and optionally upscales it with
# AMD FidelityFX FSR 1 (EASU then RCAS, MIT, headers in third_party/ffx_fsr1, the SDK v1.1.4 copy; see its README.txt).
# The layouts (push constants and descriptors) are documented in the header comment that this script writes into the .inc.
import os, shutil, struct, subprocess, sys, tempfile

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
glslc = r"C:\VulkanSDK\1.4.363.0\Bin\glslc.exe"
spirv_val = r"C:\VulkanSDK\1.4.363.0\Bin\spirv-val.exe"
fsr_inc = os.path.join(root, "third_party", "ffx_fsr1")
out_path = os.path.join(root, "src", "gfx", "extras", "extras_shaders.inc")

# Vertex shader: the same full-screen triangle as scripts/gen_present_shaders.py (VERT there).
OUT_VERT = r"""#version 450
// Full-screen triangle. v_dst is the destination position in [0,1]^2 (0,0 top left, as the image rows run).
layout(location = 0) out vec2 v_dst;
void main() {
    vec2 p = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
    v_dst = p;
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
"""

# Output encode: present.frag of gen_present_shaders.py plus the fourth push constant p (the mode and the nit levels).
OUT_ENCODE_FRAG = r"""#version 450
layout(location = 0) in vec2 v_dst;
layout(location = 0) out vec4 o_color;
layout(set = 0, binding = 0) uniform sampler2D u_src;
layout(set = 0, binding = 1, std430) readonly buffer FlashState { float flash_gain; } u_flash;   // kFlashLimitComp's output (cb.w)
layout(push_constant) uniform PushConstants {
    vec4 pic;    // the picture rectangle in destination UV: origin xy, size zw (0,0,1,1 when the picture fills the target)
    vec4 crop;   // the source crop in texels: origin xy, size zw
    vec4 src;    // xy: the whole source size in texels, z: 1 = flip the picture vertically
    vec4 p;      // x: mode (0 copy, 1 linear to sRGB, 2 linear to HDR10, 3 linear to scRGB), y: paper white nits, z: peak nits,
                 // w: 1 = apply the picture controls in adj
    vec4 adj;    // picture controls: x contrast, y saturation, z black level, w gamma (neutral 1, 1, 0, 1)
    vec4 g;      // x: the SDR display gamma for HDR output ([hdr] sdr_gamma; 0 = the sRGB curve, unchanged), y: the scene gain G of this
                 // frame (paper white / output white, 1 without [hdr] ui_nits), z: gamut expansion 0..1 ([hdr] gamut_expand; 0 = off),
                 // w: dither step = one code value of the target (1/1023 for 10-bit, 1/255 for 8-bit; 0 = no dither)
    vec4 cb;     // colour-blind filter ([picture] colour_blind): x type (0 off, 1 protanopia, 2 deuteranopia, 3 tritanopia), y strength 0..1,
                 // z: 1 = the source is the game's own PQ picture (BT.2020, [hdr] mode = native), filtered on its decoded light,
                 // w: 1 = scale the light by u_flash.flash_gain ([picture] flash_reduce, kFlashLimitComp ran this frame)
} pc;

// Colour-blind filter on linear BT.709 RGB: daltonization (Fidaner, Lin and Ozguven, "Analysis of Color Blindness", 2005; technique only).
// The picture is simulated as the player sees it, with the full-severity matrices of Machado, Oliveira and Fernandes ("A Physiologically-
// based Model for Simulation of Color Vision Deficiency", IEEE TVCG 2009, published numbers). The part they cannot see (original -
// simulated) is moved into channels they can: red's error into green and blue for protanopia and deuteranopia, blue's into red and green
// for tritanopia (the tritan mirror of Fidaner's shift is our own choice, not from the paper); scaled by strength. Greys and white stay as
// they are.
vec3 colour_shift(vec3 rgb, mat3 sim, int t) {
    vec3 err = rgb - sim * rgb;
    vec3 shift = t < 3 ? vec3(0.0, 0.7 * err.r + err.g, 0.7 * err.r + err.b) : vec3(err.r + 0.7 * err.b, err.g + 0.7 * err.b, 0.0);
    return shift * clamp(pc.cb.y, 0.0, 1.0);
}
mat3 colour_sim(int t) {   // rows as in the paper; mat3(a, b, c) takes columns, so transposed
    if (t == 1) return transpose(mat3(vec3(0.152286, 1.052583, -0.204868), vec3(0.114503, 0.786281, 0.099216), vec3(-0.003882, -0.048116, 1.051998)));
    if (t == 2) return transpose(mat3(vec3(0.367322, 0.860646, -0.227968), vec3(0.280085, 0.672501, 0.047413), vec3(-0.011820, 0.042940, 0.968881)));
    return transpose(mat3(vec3(1.255528, -0.076749, -0.178779), vec3(-0.078411, 0.930809, 0.147602), vec3(0.004733, 0.691367, 0.303900)));
}
vec3 colour_assist(vec3 rgb) {
    int t = int(pc.cb.x + 0.5);
    if (t < 1 || t > 3) return rgb;
    mat3 sim = colour_sim(t);
    return max(rgb + colour_shift(rgb, sim, t), vec3(0.0));
}

// IEC 61966-2-1 sRGB EOTF (encoded to linear) of clamp(x, 0, 1).
vec3 srgb_eotf_cb(vec3 x) {
    x = clamp(x, 0.0, 1.0);
    vec3 lo = x / 12.92;
    vec3 hi = pow((x + 0.055) / 1.055, vec3(2.4));
    return vec3(x.r <= 0.04045 ? lo.r : hi.r, x.g <= 0.04045 ? lo.g : hi.g, x.b <= 0.04045 ? lo.b : hi.b);
}

// Picture controls on a display-encoded signal (0..1 in SDR; above 1 for HDR highlights): black level, contrast around mid grey, saturation
// around the Rec. 709 luma of the signal, then gamma. White (1.0) stays where it is for the black level and the gamma.
vec3 picture(vec3 c) {
    float b = pc.adj.z;
    c = b < 0.0 ? (c + b) / (1.0 + b) : b + c * (1.0 - b);
    c = (c - 0.5) * pc.adj.x + 0.5;
    float l = dot(c, vec3(0.2126, 0.7152, 0.0722));
    c = vec3(l) + (c - vec3(l)) * pc.adj.y;
    return pow(max(c, vec3(0.0)), vec3(1.0 / pc.adj.w));
}

// IEC 61966-2-1 sRGB OETF of clamp(x, 0, 1).
vec3 srgb_oetf(vec3 x) {
    x = clamp(x, 0.0, 1.0);
    vec3 lo = x * 12.92;
    vec3 hi = 1.055 * pow(x, vec3(1.0 / 2.4)) - 0.055;
    return vec3(x.r <= 0.0031308 ? lo.r : hi.r, x.g <= 0.0031308 ? lo.g : hi.g, x.b <= 0.0031308 ? lo.b : hi.b);
}

// SMPTE ST 2084 (PQ) inverse EOTF: nits in [0, 10000] to the 0..1 signal.
const float PQ_M1 = 2610.0 / 16384.0;
const float PQ_M2 = 2523.0 / 4096.0 * 128.0;
const float PQ_C1 = 3424.0 / 4096.0;
const float PQ_C2 = 2413.0 / 4096.0 * 32.0;
const float PQ_C3 = 2392.0 / 4096.0 * 32.0;
vec3 pq_encode(vec3 nits) {
    vec3 y = clamp(nits / 10000.0, 0.0, 1.0);
    vec3 ym = pow(y, vec3(PQ_M1));
    return pow((vec3(PQ_C1) + PQ_C2 * ym) / (vec3(1.0) + PQ_C3 * ym), vec3(PQ_M2));
}

// SMPTE ST 2084 (PQ) EOTF: the 0..1 signal to nits.
vec3 pq_decode(vec3 e) {
    vec3 p = pow(clamp(e, 0.0, 1.0), vec3(1.0 / PQ_M2));
    return 10000.0 * pow(max(p - vec3(PQ_C1), vec3(0.0)) / (vec3(PQ_C2) - PQ_C3 * p), vec3(1.0 / PQ_M1));
}

// The colour-blind filter on the game's own PQ picture (BT.2020): decoded to light, the shift worked out on BT.709 primaries (the
// matrices' space) and added back in BT.2020, so colours past BT.709 the filter does not move are kept. The filter is linear, so
// working in nits instead of 0..1 changes nothing.
vec3 colour_assist_pq(vec3 pq) {
    int t = int(pc.cb.x + 0.5);
    if (t < 1 || t > 3) return pq;
    vec3 n = pq_decode(pq);
    vec3 l709 = vec3(dot(vec3(1.660491, -0.587641, -0.072850), n),
                     dot(vec3(-0.124550, 1.132900, -0.008349), n),
                     dot(vec3(-0.018151, -0.100579, 1.118730), n));
    vec3 d = colour_shift(l709, colour_sim(t), t);
    vec3 d2020 = vec3(dot(vec3(0.6274, 0.3293, 0.0433), d), dot(vec3(0.0691, 0.9195, 0.0114), d), dot(vec3(0.0164, 0.0880, 0.8956), d));
    return pq_encode(max(n + d2020, vec3(0.0)));
}

// HDR output: the game's colour targets decode with the sRGB curve, but on the console its picture is shown by a TV, which displays the
// SDR signal on a power curve (about 2.2). Re-decode each channel's SDR range with that power so shadows sit where the console puts them
// (the sRGB curve lifts the darkest shades several times over). x / G is the game's own 0..1 signal; above 1 (the HDR highlights) it is
// left alone, and 1 maps to 1 so paper white does not move.
vec3 display_gamma(vec3 rgb) {
    float gam = pc.g.x, G = max(pc.g.y, 1e-4);
    if (gam <= 0.0) return rgb;
    vec3 x = abs(rgb) / G;   // a negative channel (a colour outside BT.709, [hdr] wide_gamut) is re-decoded by its size and keeps its sign
    vec3 d = sign(rgb) * G * pow(srgb_oetf(x), vec3(gam));
    return vec3(x.r <= 1.0 ? d.r : rgb.r, x.g <= 1.0 ? d.g : rgb.g, x.b <= 1.0 ? d.b : rgb.b);
}

// BT.709 -> BT.2020, optionally with gamut expansion: saturated colours are partly re-read as if their primaries were DCI-P3 (a wider
// gamut with the same D65 white), so they reach past BT.709; near-neutral colours (greys, skin, most UI) are left alone, and the
// BT.2020 luminance is kept so nothing gets brighter or darker. amount 0 is the exact conversion (the console's colours).
vec3 to_bt2020(vec3 rgb, float amount) {
    vec3 exact = vec3(dot(vec3(0.6274, 0.3293, 0.0433), rgb),
                      dot(vec3(0.0691, 0.9195, 0.0114), rgb),
                      dot(vec3(0.0164, 0.0880, 0.8956), rgb));
    if (amount <= 0.0) return exact;
    vec3 c = max(rgb, vec3(0.0));
    float mx = max(c.r, max(c.g, c.b)), mn = min(c.r, min(c.g, c.b));
    float sat = mx > 1e-6 ? (mx - mn) / mx : 0.0;
    float w = amount * smoothstep(0.2, 0.8, sat);
    if (w <= 0.0) return exact;
    vec3 wide = vec3(dot(vec3(0.753833, 0.198597, 0.047570), c),
                     dot(vec3(0.045744, 0.941777, 0.012479), c),
                     dot(vec3(-0.001210, 0.017601, 0.983608), c));
    const vec3 Y2020 = vec3(0.2627, 0.6780, 0.0593);
    float ye = dot(Y2020, exact), yw = dot(Y2020, wide);
    if (yw > 1e-6) wide *= ye / yw;
    return mix(exact, max(wide, vec3(0.0)), w);
}

// Triangular-PDF noise of +-1 code value from the pixel position (a fixed pattern, so a still picture does not shimmer): breaks the
// visible steps of a smooth gradient into fine grain once the signal is quantised to the target's 10 (or 8) bits.
vec3 dither(vec3 c, float step) {
    vec2 p = floor(gl_FragCoord.xy);
    float a = fract(sin(dot(p, vec2(12.9898, 78.233))) * 43758.5453);
    float b = fract(sin(dot(p, vec2(39.3468, 11.1353))) * 24634.6345);
    return c + (a + b - 1.0) * step;
}

void main() {
    vec2 local = (v_dst - pc.pic.xy) / pc.pic.zw;
    if (any(lessThan(local, vec2(0.0))) || any(greaterThan(local, vec2(1.0)))) {
        o_color = vec4(0.0, 0.0, 0.0, 1.0);   // letterbox bar (black in every mode)
        return;
    }
    if (pc.src.z > 0.5) local.y = 1.0 - local.y;   // flip: a window with the lower-left origin mode is presented upside down otherwise
    // texel-space position inside the crop; clamped to the crop's texel centres so a linear filter never reads outside it
    vec2 texel = pc.crop.xy + local * pc.crop.zw;
    texel = clamp(texel, pc.crop.xy + 0.5, pc.crop.xy + pc.crop.zw - 0.5);
    vec3 rgb = textureLod(u_src, texel / pc.src.xy, 0.0).rgb;

    int mode = int(pc.p.x + 0.5);
    bool adjust = pc.p.w > 0.5;
    if (mode >= 2) rgb = display_gamma(rgb);
    if (pc.cb.x > 0.5 && pc.cb.z > 0.5) rgb = colour_assist_pq(rgb);   // the game's own PQ picture, copied (mode 0)
    else if (adjust && pc.cb.x > 0.5) rgb = mode == 0 ? srgb_oetf(colour_assist(srgb_eotf_cb(rgb))) : colour_assist(rgb);   // mode 0: sRGB bytes
    if (pc.cb.w > 0.5) {   // bright-flash limiter: the frame's light scaled down while flashes repeat (kFlashLimitComp)
        float fg = clamp(u_flash.flash_gain, 0.0, 1.0);
        if (fg < 0.9999) {
            if (mode == 0 && pc.cb.z > 0.5) rgb = pq_encode(pq_decode(rgb) * fg);
            else if (mode == 0) rgb = srgb_oetf(srgb_eotf_cb(rgb) * fg);
            else rgb *= fg;
        }
    }
    if (adjust && mode >= 2) rgb = pow(picture(pow(max(rgb, vec3(0.0)), vec3(1.0 / 2.2))), vec3(2.2));   // HDR: on a 2.2 power curve
    vec3 outc;
    if (mode == 1) {
        outc = srgb_oetf(rgb);
        if (adjust) outc = clamp(picture(outc), 0.0, 1.0);
    } else if (mode == 2) {
        // scene-linear BT.709 with 1.0 = paper white -> BT.2020 -> nits, limited to the peak, then PQ
        vec3 r2020 = to_bt2020(rgb, pc.g.z);
        vec3 nits = clamp(min(r2020 * pc.p.y, vec3(pc.p.z)), 0.0, 10000.0);
        outc = pq_encode(nits);
    } else if (mode == 3) {
        if (pc.g.z > 0.0) {   // expanded colours go past BT.709: back to scRGB's BT.709 primaries (negative components carry them)
            vec3 r2020 = to_bt2020(rgb, pc.g.z);
            rgb = vec3(dot(vec3(1.660491, -0.587641, -0.072850), r2020),
                       dot(vec3(-0.124550, 1.132900, -0.008349), r2020),
                       dot(vec3(-0.018151, -0.100579, 1.118730), r2020));
        }
        outc = min(rgb * pc.p.y, vec3(pc.p.z)) / 80.0;   // scRGB: 1.0 = 80 nits, limited to the peak like HDR10
    } else {
        outc = rgb;                  // mode 0 (and any other value): the texel unchanged
        if (adjust) outc = clamp(picture(outc), 0.0, 1.0);
    }
    if (pc.g.w > 0.0 && (mode == 1 || mode == 2)) outc = clamp(dither(outc, pc.g.w), 0.0, 1.0);
    o_color = vec4(outc, 1.0);
}
"""

# Overlay composite: the ImGui overlay (rendered into an RGBA8 UNORM image, premultiplied alpha, 1.0 = UI white) drawn on top of an HDR
# swapchain image. UI white maps to paper white; the colours are encoded like kOutEncodeFrag modes 2 and 3.
OVERLAY_COMPOSITE_FRAG = r"""#version 450
layout(location = 0) in vec2 v_dst;
layout(location = 0) out vec4 o_color;
layout(set = 0, binding = 0) uniform sampler2D u_ui;
layout(push_constant) uniform PushConstants {
    vec4 p;      // x: mode (2 HDR10, 3 scRGB), y: paper white nits, z: peak nits
} pc;

// IEC 61966-2-1 sRGB EOTF (encoded to linear) of clamp(x, 0, 1).
vec3 srgb_eotf(vec3 x) {
    x = clamp(x, 0.0, 1.0);
    vec3 lo = x / 12.92;
    vec3 hi = pow((x + 0.055) / 1.055, vec3(2.4));
    return vec3(x.r <= 0.04045 ? lo.r : hi.r, x.g <= 0.04045 ? lo.g : hi.g, x.b <= 0.04045 ? lo.b : hi.b);
}

// SMPTE ST 2084 (PQ) inverse EOTF: nits in [0, 10000] to the 0..1 signal.
const float PQ_M1 = 2610.0 / 16384.0;
const float PQ_M2 = 2523.0 / 4096.0 * 128.0;
const float PQ_C1 = 3424.0 / 4096.0;
const float PQ_C2 = 2413.0 / 4096.0 * 32.0;
const float PQ_C3 = 2392.0 / 4096.0 * 32.0;
vec3 pq_encode(vec3 nits) {
    vec3 y = clamp(nits / 10000.0, 0.0, 1.0);
    vec3 ym = pow(y, vec3(PQ_M1));
    return pow((vec3(PQ_C1) + PQ_C2 * ym) / (vec3(1.0) + PQ_C3 * ym), vec3(PQ_M2));
}

void main() {
    vec4 texel = texture(u_ui, v_dst);
    float a = texel.a;
    if (a <= 0.0) {
        o_color = vec4(0.0);   // nothing drawn here: the blend leaves the swapchain image unchanged
        return;
    }
    vec3 straight = clamp(texel.rgb / a, 0.0, 1.0);
    vec3 lin = srgb_eotf(straight);   // scene-linear, 1.0 = paper white
    int mode = int(pc.p.x + 0.5);
    vec3 outc;
    if (mode == 2) {
        // BT.709 to BT.2020 -> nits, limited to the peak, then PQ
        vec3 r2020 = vec3(dot(vec3(0.6274, 0.3293, 0.0433), lin),
                          dot(vec3(0.0691, 0.9195, 0.0114), lin),
                          dot(vec3(0.0164, 0.0880, 0.8956), lin));
        vec3 nits = clamp(min(r2020 * pc.p.y, vec3(pc.p.z)), 0.0, 10000.0);
        outc = pq_encode(nits);
    } else if (mode == 3) {
        outc = lin * pc.p.y / 80.0;   // scRGB: 1.0 = 80 nits, not clamped
    } else {
        outc = lin;                   // any other value: scene-linear, unencoded
    }
    o_color = vec4(outc, a);
}
"""

# The SDK headers are read as GPU GLSL with 32-bit maths (FFX_HALF 0). FSR_RCAS_DENOISE is deliberately not defined.
FSR_COMMON_DEFINES = """#extension GL_GOOGLE_include_directive : require
#define FFX_GPU 1
#define FFX_GLSL 1
#define FFX_HALF 0
"""

# FSR 1 EASU, driven the way the SDK's ffx_fsr1_easu.h drives it (64 invocations, 16x16 tile, four pixels each).
FSR_EASU_COMP = "#version 450\n" + FSR_COMMON_DEFINES + r"""#include "ffx_core.h"
#define FFX_FSR_EASU_FLOAT 1

layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;
layout(set = 0, binding = 0) uniform sampler2D u_src;                       // linear filter, clamp to edge
layout(set = 0, binding = 1, rgba16f) writeonly uniform image2D u_dst;
layout(push_constant) uniform PushConstants {
    uvec4 con0;   // fsr1_easu_consts() output, in this order
    uvec4 con1;
    uvec4 con2;
    uvec4 con3;
    vec4 opt;     // x: 1 = scene-linear HDR input (compress/expand), 0 = [0,1] input; y, z: output width, height; w: pre-scale k of the compression (0 = 1)
} pc;

bool linear_in() { return pc.opt.x > 0.5; }

// Perceptual compression for scene-linear input: c = k*x / (1 + k*x) with k = opt.w (0 means 1), so FSR sees values in [0, 1).
float prescale() { return pc.opt.w > 0.0 ? pc.opt.w : 1.0; }

vec4 compress4(vec4 x) {
    x = max(x, vec4(0.0)) * prescale();
    return x / (vec4(1.0) + x);
}

// Undo the compression after EASU: x = c / (1 - c) / k, with c clamped to [0, 0.999].
vec3 expand3(vec3 c) {
    c = clamp(c, vec3(0.0), vec3(0.999));
    return c / (vec3(1.0) - c) / prescale();
}

// The fetch callbacks of the SDK's ffx_fsr1_callbacks_glsl.h, on this pass's bindings.
FfxFloat32x4 FsrEasuRF(FfxFloat32x2 p) { vec4 r = textureGather(u_src, p, 0); return linear_in() ? compress4(r) : r; }
FfxFloat32x4 FsrEasuGF(FfxFloat32x2 p) { vec4 r = textureGather(u_src, p, 1); return linear_in() ? compress4(r) : r; }
FfxFloat32x4 FsrEasuBF(FfxFloat32x2 p) { vec4 r = textureGather(u_src, p, 2); return linear_in() ? compress4(r) : r; }

#include "fsr1/ffx_fsr1.h"

void CurrFilter(uvec2 pos) {
    if (any(greaterThanEqual(pos, uvec2(pc.opt.yz)))) return;   // outside the output
    vec3 c;
    ffxFsrEasuFloat(c, pos, pc.con0, pc.con1, pc.con2, pc.con3);
    if (linear_in()) c = expand3(c);
    imageStore(u_dst, ivec2(pos), vec4(c, 1.0));
}

void main() {
    // Remap the 64 invocations to a PS-like 8x8 swizzle, then four pixels per invocation: a 16x16 tile.
    uvec2 gxy = ffxRemapForQuad(gl_LocalInvocationID.x) + uvec2(gl_WorkGroupID.x << 4u, gl_WorkGroupID.y << 4u);
    CurrFilter(gxy);
    gxy.x += 8u;
    CurrFilter(gxy);
    gxy.y += 8u;
    CurrFilter(gxy);
    gxy.x -= 8u;
    CurrFilter(gxy);
}
"""

# FSR 1 RCAS on the EASU output, no denoise. The input is read with texelFetch from a sampled image (no sampler).
FSR_RCAS_COMP = "#version 450\n" + "#extension GL_EXT_samplerless_texture_functions : require\n" + FSR_COMMON_DEFINES + r"""#include "ffx_core.h"
#define FSR_RCAS_F 1

layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;
layout(set = 0, binding = 0) uniform texture2D u_src;                       // the EASU output, read with texelFetch
layout(set = 0, binding = 1, rgba16f) writeonly uniform image2D u_dst;
layout(push_constant) uniform PushConstants {
    uvec4 con;    // fsr1_rcas_consts() output
    vec4 opt;     // x: 1 = scene-linear HDR (compress/expand), 0 = [0,1]; y, z: output width, height; w: pre-scale k (0 = 1)
} pc;

bool linear_in() { return pc.opt.x > 0.5; }

float prescale() { return pc.opt.w > 0.0 ? pc.opt.w : 1.0; }

vec4 compress4(vec4 x) {
    x = max(x, vec4(0.0)) * prescale();
    return x / (vec4(1.0) + x);
}

vec3 expand3(vec3 c) {
    c = clamp(c, vec3(0.0), vec3(0.999));
    return c / (vec3(1.0) - c) / prescale();
}

// Input callbacks of the SDK's RCAS: reads are clamped to the output, so the 3x3 neighbourhood stays inside the image.
FfxFloat32x4 FsrRcasLoadF(FfxInt32x2 p) {
    vec4 t = texelFetch(u_src, clamp(p, ivec2(0), ivec2(pc.opt.yz) - 1), 0);
    return linear_in() ? compress4(t) : t;
}
void FsrRcasInputF(inout FfxFloat32 r, inout FfxFloat32 g, inout FfxFloat32 b) {}

#include "fsr1/ffx_fsr1.h"

void CurrFilter(uvec2 pos) {
    if (any(greaterThanEqual(pos, uvec2(pc.opt.yz)))) return;   // outside the output
    vec3 c;
    FsrRcasF(c.r, c.g, c.b, pos, pc.con);
    if (linear_in()) c = expand3(c);
    imageStore(u_dst, ivec2(pos), vec4(c, 1.0));
}

void main() {
    uvec2 gxy = ffxRemapForQuad(gl_LocalInvocationID.x) + uvec2(gl_WorkGroupID.x << 4u, gl_WorkGroupID.y << 4u);
    CurrFilter(gxy);
    gxy.x += 8u;
    CurrFilter(gxy);
    gxy.y += 8u;
    CurrFilter(gxy);
    gxy.x -= 8u;
    CurrFilter(gxy);
}
"""

# (C name, source file name, GLSL text, stage note for the header comment)
# Bright-flash limiter ([picture] flash_reduce): one workgroup of 16 x 9 invocations, one per screen tile. Each averages the light of
# 8 x 8 points of its tile of the source crop; invocation 0 then updates the state and writes the gain the encode pass applies.
# Our own design, following the flash definition of WCAG 2.3.1 and Xbox Accessibility Guideline 118: a flash is an opposing pair of
# changes of 10% or more of full-white luminance (darker side below 0.8) over at least about 20% of the screen; more than three a
# second fails. Per tile the state keeps m, the recent minimum of its light (it falls at once and rises at 1.0 a second). A frame
# where 20% of the tiles sit 0.1 or more above their m starts a flash event (counted once, on the way up); the count decays with a
# 1 s time constant. Once the count reaches the limit (push p.z: 1.5 for "on", so a second event within about a second; 0 for
# "strong", which always limits), the gain is chosen so that no more than 20% of the tiles show more than m + 0.08 (under the 0.1
# of a flash). The gain falls at once and recovers at 0.5 a second, so the recovery is never a flash of its own.
FLASH_LIMIT_COMP = r"""#version 450
layout(local_size_x = 16, local_size_y = 9) in;
layout(set = 0, binding = 0) uniform sampler2D u_src;
layout(set = 0, binding = 1, std430) buffer FlashState {
    float gain;      // what the encode pass applies (1 = unchanged)
    float count;     // flash events, decaying with a 1 s time constant
    float above;     // 1 while the last frame was over the area limit (events count on the way up)
    float pad;
    float m[144];    // per tile: recent minimum of the light (relative: 1.0 = full SDR white / paper white)
} st;
layout(push_constant) uniform PushConstants {
    vec4 crop;   // the source crop in texels: origin xy, size zw
    vec4 src;    // xy: the whole source size in texels, z: mode as in kOutEncodeFrag, w: 1 = PQ source
    vec4 p;      // x: seconds since the last update, y: paper white nits (PQ source), z: event count that starts limiting, w: 1 = restart (keep the gain), 2 = first
} pc;
shared float s_l[144];

vec3 eotf_srgb(vec3 x) {
    x = clamp(x, 0.0, 1.0);
    vec3 lo = x / 12.92;
    vec3 hi = pow((x + 0.055) / 1.055, vec3(2.4));
    return vec3(x.r <= 0.04045 ? lo.r : hi.r, x.g <= 0.04045 ? lo.g : hi.g, x.b <= 0.04045 ? lo.b : hi.b);
}
vec3 eotf_pq(vec3 e) {
    const float m1 = 2610.0 / 16384.0, m2 = 2523.0 / 4096.0 * 128.0;
    const float c1 = 3424.0 / 4096.0, c2 = 2413.0 / 4096.0 * 32.0, c3 = 2392.0 / 4096.0 * 32.0;
    vec3 q = pow(clamp(e, 0.0, 1.0), vec3(1.0 / m2));
    return 10000.0 * pow(max(q - vec3(c1), vec3(0.0)) / (vec3(c2) - c3 * q), vec3(1.0 / m1));
}

void main() {
    uint i = gl_LocalInvocationID.y * 16u + gl_LocalInvocationID.x;
    int mode = int(pc.src.z + 0.5);
    bool pq = mode == 0 && pc.src.w > 0.5;
    vec2 tile = pc.crop.zw / vec2(16.0, 9.0);
    vec2 o = pc.crop.xy + vec2(gl_LocalInvocationID.xy) * tile;
    vec3 w = pq ? vec3(0.2627, 0.6780, 0.0593) : vec3(0.2126, 0.7152, 0.0722);   // luminance weights: BT.2020 for PQ, else BT.709
    float sum = 0.0;
    for (int y = 0; y < 8; ++y) {
        for (int x = 0; x < 8; ++x) {
            vec2 t = o + (vec2(x, y) + 0.5) * tile / 8.0;
            vec3 c = textureLod(u_src, t / pc.src.xy, 0.0).rgb;
            vec3 l;
            if (pq) l = eotf_pq(c) / max(pc.p.y, 1.0);    // light, 1.0 = paper white
            else if (mode == 0) l = eotf_srgb(c);        // sRGB-encoded bytes
            else l = max(c, vec3(0.0));                  // scene-linear, 1.0 = paper white
            float y = dot(l, w);
            if (isnan(y) || isinf(y) || y < 0.0) y = isinf(y) && y > 0.0 ? 4.0 : 0.0;   // a NaN or inf in a float source: no NaN in the state
            sum += min(y, 4.0);
        }
    }
    s_l[i] = sum / 64.0;
    barrier();
    if (i != 0u) return;

    float dt = clamp(pc.p.x, 0.0, 0.25);
    bool fresh = pc.p.w > 1.5 || !(st.gain >= 0.0 && st.gain <= 1.0);   // first frame (the buffer holds nothing yet)
    if (fresh || pc.p.w > 0.5) {   // also a new source or a pause: measure from this frame; a dimmed picture keeps its gain and comes back slowly
        for (int k = 0; k < 144; ++k) st.m[k] = s_l[k];
        st.gain = fresh ? 1.0 : min(1.0, st.gain + 0.5 * dt);
        st.count = 0.0;
        st.above = 0.0;
        return;
    }
    // a flash event: 20% of the tiles (29 of 144) 0.1 or more above their recent minimum, the darker side below 0.8
    int risen = 0;
    for (int k = 0; k < 144; ++k)
        if (s_l[k] - st.m[k] >= 0.1 && st.m[k] < 0.8) ++risen;
    bool over = risen >= 29;
    float count = st.count * exp(-dt);
    if (over && st.above < 0.5) count += 1.0;
    st.above = over ? 1.0 : 0.0;
    st.count = count;
    // limiting: the gain that keeps all but 20% of the tiles at or under m + 0.08, i.e. the 29th smallest per-tile gain
    float target = 1.0;
    if (count >= pc.p.z) {
        float g[144];
        for (int k = 0; k < 144; ++k) {
            float allowed = st.m[k] + 0.08;
            g[k] = (st.m[k] >= 0.8 || s_l[k] <= allowed) ? 1.0 : allowed / s_l[k];
        }
        for (int a = 1; a < 144; ++a) {   // insertion sort of 144 values, once a frame
            float v = g[a];
            int b = a - 1;
            while (b >= 0 && g[b] > v) { g[b + 1] = g[b]; --b; }
            g[b + 1] = v;
        }
        target = clamp(g[28], 0.05, 1.0);
    }
    st.gain = min(target, st.gain + 0.5 * dt);   // down at once, up at 0.5 a second
    for (int k = 0; k < 144; ++k) st.m[k] = min(s_l[k], st.m[k] + dt);   // recent minimum: falls at once, rises at 1.0 a second
}
"""

SHADERS = [
    ("kOutVert", "out_encode.vert", OUT_VERT),
    ("kOutEncodeFrag", "out_encode.frag", OUT_ENCODE_FRAG),
    ("kOverlayCompositeFrag", "overlay_composite.frag", OVERLAY_COMPOSITE_FRAG),
    ("kFsrEasuComp", "fsr_easu.comp", FSR_EASU_COMP),
    ("kFsrRcasComp", "fsr_rcas.comp", FSR_RCAS_COMP),
    ("kFlashLimitComp", "flash_limit.comp", FLASH_LIMIT_COMP),
]

HEADER = """// GENERATED by scripts/gen_extras_shaders.py: do not edit
// SPIR-V for the output pass, compiled with glslc -O --target-env=vulkan1.3 from the GLSL in scripts/gen_extras_shaders.py and
// checked with spirv-val --target-env vulkan1.3. FSR 1 headers: third_party/ffx_fsr1 (AMD FidelityFX SDK v1.1.4, MIT).
// All shaders use descriptor set 0. Push constants are std430 (vec4/uvec4 blocks, 16-byte aligned; offsets are in bytes).
//
// kOutVert: vertex shader, full-screen triangle, drawn with 3 vertices and no vertex input. No descriptors, no push
//   constants. Output location 0: vec2 v_dst (destination position in [0,1]^2, row 0 at the top). Used with kOutEncodeFrag and
//   kOverlayCompositeFrag.
//
// kOutEncodeFrag: fragment shader for a graphics pipeline that writes the swapchain (or the frame image).
//   Descriptors: set 0, binding 1, STORAGE_BUFFER (float flash_gain, read only), fragment stage: kFlashLimitComp's state,
//   read only when cb.w = 1.
//   Descriptors: set 0, binding 0, COMBINED_IMAGE_SAMPLER (sampler2D u_src), fragment stage. The source is a linear-filtered
//     game picture; the same sampler setup as the present pass.
//   Push constants: 112 bytes, VK_SHADER_STAGE_FRAGMENT_BIT.
//     offset 0   vec4 pic   picture rectangle in destination UV: x, y, w, h (0, 0, 1, 1 when the picture fills the target)
//     offset 16  vec4 crop  source crop in texels: x, y, w, h
//     offset 32  vec4 src   x, y: whole source size in texels; z: 1 = flip the picture vertically, 0 = no flip
//     offset 48  vec4 p     x: mode, read as int(x + 0.5):
//                             0 = copy, the texel unchanged (as present.frag)
//                             1 = scene-linear to sRGB (IEC 61966-2-1 OETF of clamp(rgb, 0, 1)), for an 8-bit UNORM swapchain
//                             2 = scene-linear to HDR10: 1.0 = paper white, BT.709 to BT.2020, nits = min(rgb * y, z) per
//                                 channel (negatives to 0), ST 2084 PQ signal, for an A2B10G10R10 swapchain
//                             3 = scene-linear to scRGB: min(rgb * y, z) / 80 (z = peak nits), for a float16 swapchain with
//                                 VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT
//                             any other value = copy
//                           y: paper white in nits (used by modes 2 and 3); z: peak luminance in nits (mode 2 limit);
//                           w: 1 = apply the picture controls of adj, 0 = the plain encode above
//     offset 64  vec4 adj   picture controls, x contrast, y saturation, z black level b, w gamma g, on the display-encoded signal c
//                           (modes 0 and 1: the output signal, clamped to [0,1] after; modes 2 and 3: rgb^(1/2.2) before the encode,
//                           ^2.2 after): c = b < 0 ? (c + b) / (1 + b) : b + c (1 - b); c = (c - 0.5) x + 0.5;
//                           c = l + (c - l) y with l the Rec. 709 luma of c; c = max(c, 0)^(1/g)
//     offset 80  vec4 g     x: modes 2 and 3, the SDR display gamma ([hdr] sdr_gamma): each channel at or below paper white is
//                             re-decoded with this power instead of the sRGB curve (0 = unchanged); y: scene gain (1);
//                             z: gamut expansion (0 = the exact BT.709 to BT.2020 conversion); w: dither step (0 = off).
//                             By moistman7 in fefw-recomp (27d07ad, GPL-3.0); this runtime sets only x.
//     offset 96  vec4 cb    colour-blind filter: x type (0 off, 1 protanopia, 2 deuteranopia, 3 tritanopia), y strength, z PQ source,
//                           w: 1 = apply the flash limiter's gain (binding 1)
//                           0..1; on linear RGB (mode 0: sRGB-decoded first, encoded again after), before the picture controls:
//                           daltonization (Fidaner, Lin and Ozguven 2005) with the Machado et al. 2009 simulation matrices,
//                           rgb += strength * shift(rgb - simulated(rgb)).
//   Output: location 0, vec4, alpha always 1. Letterbox bars are (0, 0, 0, 1) in every mode.
//
// kOverlayCompositeFrag: fragment shader that draws the ImGui overlay on an HDR swapchain image. Used with kOutVert.
//   The overlay was rendered into an RGBA8 UNORM image (cleared to 0), so its texels are premultiplied: (rgb * a, a).
//   Descriptors: set 0, binding 0, COMBINED_IMAGE_SAMPLER (sampler2D u_ui), fragment stage. The image has the swapchain's size
//     and is read at v_dst with a linear sampler, clamp to edge (the texel centres, so no scaling).
//   Push constants: 16 bytes, VK_SHADER_STAGE_FRAGMENT_BIT.
//     offset 0   vec4 p     x: mode, read as int(x + 0.5): 2 = HDR10 (BT.709 to BT.2020, nits = min(rgb * y, z), ST 2084 PQ),
//                             3 = scRGB (rgb * y / 80, no clamp), any other value = scene-linear, unencoded.
//                           y: paper white nits (UI white, the sRGB value 1.0, maps to this); z: peak nits (mode 2 limit); w: unused.
//   Output: location 0, vec4 (encoded rgb of the un-premultiplied colour, a = the overlay's alpha). Texels with alpha 0 output
//     (0, 0, 0, 0). Blended with SRC_ALPHA / ONE_MINUS_SRC_ALPHA on the swapchain.
//
// kFsrEasuComp: compute shader, FSR 1 EASU (FP32 path). Local size 64 x 1 x 1. Each 16 x 16 output tile is one workgroup:
//   the 64 invocations each write four output pixels. Dispatch: ceil(out_w / 16) x ceil(out_h / 16) x 1. Pixels at or past
//   out_w / out_h are skipped inside the shader, so the dispatch may overshoot.
//   Descriptors: set 0, binding 0, COMBINED_IMAGE_SAMPLER (sampler2D u_src), compute stage. Use clamp-to-edge addressing.
//     textureGather returns the four texels around each point, so the filter setting does not affect the result.
//   set 0, binding 1, STORAGE_IMAGE (image2D u_dst, rgba16f, writeonly), compute stage. The output, out_w x out_h.
//   Push constants: 80 bytes, VK_SHADER_STAGE_COMPUTE_BIT.
//     offset 0   uvec4 con0   } the four words of fsr1_easu_consts() (src/gfx/extras/fsr1_consts.h), in this order
//     offset 16  uvec4 con1   }
//     offset 32  uvec4 con2   }
//     offset 48  uvec4 con3   }
//     offset 64  vec4 opt     x: perceptual flag. 0 = input is an sRGB-style [0,1] picture, used as is.
//                               1 = input is scene-linear HDR (1.0 = paper white, may exceed 1): each fetched texel is
//                               compressed c = x / (1 + x) (x clamped to >= 0) before EASU, and each result is expanded
//                               x = c / (1 - c) (c clamped to [0, 0.999]) after it. The output image then holds linear HDR.
//                             y: output width in pixels; z: output height in pixels; w: pre-scale k of the compression (0 = 1).
//
// kFsrRcasComp: compute shader, FSR 1 RCAS (FP32, sharpening without denoise). Local size 64 x 1 x 1, same tile and dispatch
//   as EASU. It reads the EASU output (the intermediate image, out_w x out_h) and writes the final image.
//   Descriptors: set 0, binding 0, SAMPLED_IMAGE (texture2D u_src), compute stage. Read with texelFetch, so no sampler is
//     bound for it. Reads outside the image are clamped to the edge.
//   set 0, binding 1, STORAGE_IMAGE (image2D u_dst, rgba16f, writeonly), compute stage.
//   Push constants: 32 bytes, VK_SHADER_STAGE_COMPUTE_BIT.
//     offset 0   uvec4 con  the four words of fsr1_rcas_consts() (src/gfx/extras/fsr1_consts.h)
//     offset 16  vec4 opt   x: perceptual flag, same meaning as EASU's (1 = scene-linear: compress before RCAS, expand after);
//                           y: output width; z: output height; w: pre-scale k (0 = 1).
//
// kFlashLimitComp: compute shader, the bright-flash limiter ([picture] flash_reduce). Local size 16 x 9 x 1, dispatch 1 x 1 x 1
//   (one invocation per screen tile). Reads the same source as kOutEncodeFrag and updates the state buffer kOutEncodeFrag reads;
//   record it before that frame's encode, with a compute-write to fragment-read barrier on the buffer.
//   Descriptors: set 0, binding 0, COMBINED_IMAGE_SAMPLER (sampler2D u_src), compute stage. Clamp-to-edge.
//   set 0, binding 1, STORAGE_BUFFER (4 + 144 floats: gain, count, above, pad, per-tile minimum), compute stage.
//   Push constants: 48 bytes, VK_SHADER_STAGE_COMPUTE_BIT.
//     offset 0   vec4 crop  the source crop in texels: origin xy, size zw
//     offset 16  vec4 src   xy: the whole source size, z: mode as in kOutEncodeFrag, w: 1 = PQ source
//     offset 32  vec4 p     x: seconds since the last update, y: paper white nits (PQ source), z: event count that starts limiting,
//                           w: 1 = restart the state from this frame (the gain kept), 2 = first frame
"""


def hex_words(words, name):
    lines = ["static const uint32_t %s[] = {\n" % name]
    for i in range(0, len(words), 8):
        lines.append("    " + ", ".join("0x%08x" % w for w in words[i:i + 8]) + ",\n")
    lines.append("};\n")
    return "".join(lines)


def compile_glsl(src_name, text, tmp):
    src = os.path.join(tmp, src_name)
    with open(src, "w", newline="\n") as f:
        f.write(text)
    res = subprocess.run([glslc, "-O", "--target-env=vulkan1.3", "-I", fsr_inc, "-o", "-", src], capture_output=True)
    if res.returncode != 0:
        sys.stderr.write("glslc failed on %s:\n%s" % (src_name, res.stderr.decode(errors="replace")))
        sys.exit(1)
    if res.stderr:
        sys.stderr.write("glslc warnings on %s:\n%s" % (src_name, res.stderr.decode(errors="replace")))
    return res.stdout


def validate(spv, name, tmp):
    path = os.path.join(tmp, name + ".spv")
    with open(path, "wb") as f:
        f.write(spv)
    res = subprocess.run([spirv_val, "--target-env", "vulkan1.3", path], capture_output=True, text=True)
    return res.returncode == 0, (res.stdout + res.stderr).strip()


def main():
    body = [HEADER]
    rows = []
    failed = False
    with tempfile.TemporaryDirectory() as tmp:
        for cname, src_name, text in SHADERS:
            spv = compile_glsl(src_name, text, tmp)
            if len(spv) % 4:
                sys.stderr.write("%s: SPIR-V size is not a multiple of 4\n" % cname)
                sys.exit(1)
            ok, msg = validate(spv, cname, tmp)
            words = to_words(spv)
            rows.append((cname, len(words), "PASS" if ok else "FAIL"))
            if not ok:
                failed = True
                sys.stderr.write("spirv-val failed on %s:\n%s\n" % (cname, msg))
            body.append("\n" + hex_words(words, cname))
    print("%-16s %10s  %s" % ("name", "words", "spirv-val"))
    for name, n, verdict in rows:
        print("%-16s %10d  %s" % (name, n, verdict))
    if failed:
        print("FAILED: extras_shaders.inc not written")
        sys.exit(1)
    with open(out_path, "w", newline="\n") as f:
        f.write("".join(body))
    print("wrote %s" % out_path)


def to_words(spv):
    return struct.unpack("<%dI" % (len(spv) // 4), spv)


if __name__ == "__main__":
    main()
