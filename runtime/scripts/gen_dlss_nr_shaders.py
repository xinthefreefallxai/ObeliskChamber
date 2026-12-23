# Compiles the compute shaders of the DLSS 5 pass (src/gfx/nvn/nvn_dlss_nr.h) with glslang and writes src/gfx/nvn/dlss_nr_shaders.inc (uint32
# arrays). The .inc is committed, so building the runtime does not need a shader compiler.
# Run: python -I scripts/gen_dlss_nr_shaders.py   (exit 1 and no .inc written if a shader fails to compile or validate)
# glslang: the GLSLANG environment variable, else glslang / glslangValidator on PATH. spirv-val (SPIRV_VAL or PATH) is run when it is found.
#
# PREPARE and COMPOSITE are ported from Longshot (MagicBeanDev, GPL-3.0-or-later): gpu/vk/shaders/dlss_nr_inputs.comp, dlss_nr_hdr_proxy.comp
# and dlss_nr_composite.comp. Its composition is the Bloodborne PC port's (PMWork's dlssnr.hlsl), after the OptiScaler DLSS-NR fork's
# (github.com/Dagherbou/OptiScaler_DLSSNR, GPL-3.0); the colour strength's blend follows RenoDX's DLSS 5 addon (clshortfuse, MIT); the OkLab
# constants are Bjorn Ottosson's published ones. New here: METER and its exposure, since this game's scene is not yet exposed when DLSS has
# run (most of it is near 0.001), and the composite writing the upscaler's picture in place.
import os, shutil, subprocess, sys, tempfile

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
out_path = os.path.join(root, "src", "gfx", "nvn", "dlss_nr_shaders.inc")

COMMON = r"""
layout(push_constant) uniform Push {
    ivec2 full;       // the upscaler's picture
    ivec2 size;       // the model's working size
    ivec2 render;     // the depth and motion images
    float detail;
    float color;
    float guard;
    float exposure;   // stops
    float blend;      // METER: how much of the new exposure is taken
    uint flags;
} pc;
const uint kReset = 1u, kDepthInverted = 2u;
const vec3 Y = vec3(0.2126, 0.7152, 0.0722);
vec3 safe_color(vec3 c) { return clamp(mix(c, vec3(0.0), isnan(c)), vec3(0.0), vec3(65000.0)); }
"""

# The exposure the model's picture gets: 0.18 over the picture's mean light (the mean of its logarithm over a 40 x 40 grid), eased over time.
METER = r"""
#version 450
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0) uniform sampler2D u_picture;
layout(set = 0, binding = 6, r32f) uniform image2D io_exposure;
""" + COMMON + r"""
shared float s_sum[64];
shared float s_count[64];
void main() {
    float sum = 0.0, count = 0.0;
    for (int i = 0; i < 25; ++i) {
        ivec2 cell = ivec2(gl_LocalInvocationID.xy) * 5 + ivec2(i % 5, i / 5);
        ivec2 t = min(cell * pc.full / 40 + pc.full / 80, pc.full - 1);
        float l = dot(safe_color(texelFetch(u_picture, t, 0).rgb), Y);
        if (l > 1e-7) {   // black bars and a black screen say nothing about the light
            sum += log2(l);
            count += 1.0;
        }
    }
    s_sum[gl_LocalInvocationIndex] = sum;
    s_count[gl_LocalInvocationIndex] = count;
    barrier();
    if (gl_LocalInvocationIndex != 0u) return;
    sum = 0.0;
    count = 0.0;
    for (int i = 0; i < 64; ++i) {
        sum += s_sum[i];
        count += s_count[i];
    }
    bool reset = (pc.flags & kReset) != 0u;
    float before = reset ? 0.0 : imageLoad(io_exposure, ivec2(0)).r;
    float k = before > 0.0 ? before : 1.0;
    if (count >= 16.0) {
        k = clamp(0.18 * exp2(pc.exposure - sum / count), 1e-4, 1e6);
        if (before > 0.0) k = exp2(mix(log2(before), log2(k), pc.blend));
    }
    imageStore(io_exposure, ivec2(0), vec4(k));
}
"""

# The model's inputs at its working size: the exposed picture, its highlights folded under 1, as a square root; depth with 0 near; motion in
# pixels of that size.
PREPARE = r"""
#version 450
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0) uniform sampler2D u_picture;
layout(set = 0, binding = 1) uniform sampler2D u_depth;
layout(set = 0, binding = 2) uniform sampler2D u_motion;
layout(set = 0, binding = 3) uniform sampler2D u_exposure;
layout(set = 0, binding = 6, rgba16f) writeonly uniform image2D o_color;
layout(set = 0, binding = 7, r32f) writeonly uniform image2D o_depth;
layout(set = 0, binding = 8, rg16f) writeonly uniform image2D o_motion;
""" + COMMON + r"""
vec3 pixel(ivec2 p) { return safe_color(texelFetch(u_picture, clamp(p, ivec2(0), pc.full - 1), 0).rgb); }
void main() {
    ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    if (any(greaterThanEqual(p, pc.size))) return;
    vec2 uv = (vec2(p) + 0.5) / vec2(pc.size);
    vec3 c;
    if (pc.size == pc.full) c = pixel(p);
    else {
        vec2 q = uv * vec2(pc.full) - 0.5;
        ivec2 b = ivec2(floor(q));
        vec2 t = fract(q);
        c = mix(mix(pixel(b), pixel(b + ivec2(1, 0)), t.x), mix(pixel(b + ivec2(0, 1)), pixel(b + ivec2(1, 1)), t.x), t.y);
    }
    vec3 h = c * texelFetch(u_exposure, ivec2(0), 0).r;
    imageStore(o_color, p, vec4(sqrt(h / (1.0 + max(h.r, max(h.g, h.b)))), 1.0));
    ivec2 r = min(ivec2(uv * vec2(pc.render)), pc.render - 1);
    float d = texelFetch(u_depth, r, 0).r;
    imageStore(o_depth, p, vec4((pc.flags & kDepthInverted) != 0u ? 1.0 - d : d));
    imageStore(o_motion, p, vec4(texelFetch(u_motion, r, 0).rg * vec2(pc.size), 0.0, 0.0));   // from fractions of the picture
}
"""

# The model's change put onto the upscaler's picture, in place: only the difference is added, so what the model leaves alone stays as it was and
# highlights never pass through the 0..1 range.
COMPOSITE = r"""
#version 450
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 3) uniform sampler2D u_exposure;
layout(set = 0, binding = 4) uniform sampler2D u_before;   // what the model was given
layout(set = 0, binding = 5) uniform sampler2D u_after;    // what it made of it
layout(set = 0, binding = 6, rgba16f) uniform image2D io_picture;
""" + COMMON + r"""
vec3 sample_low(sampler2D tex, ivec2 dst) {
    if (pc.size == pc.full) return texelFetch(tex, dst, 0).rgb;
    vec2 q = (vec2(dst) + 0.5) * vec2(pc.size) / vec2(pc.full) - 0.5;
    ivec2 b = ivec2(floor(q)), hi = pc.size - 1;
    vec2 t = fract(q);
    return mix(mix(texelFetch(tex, clamp(b, ivec2(0), hi), 0).rgb, texelFetch(tex, clamp(b + ivec2(1, 0), ivec2(0), hi), 0).rgb, t.x),
               mix(texelFetch(tex, clamp(b + ivec2(0, 1), ivec2(0), hi), 0).rgb, texelFetch(tex, clamp(b + ivec2(1, 1), ivec2(0), hi), 0).rgb, t.x), t.y);
}
vec3 cbrt_signed(vec3 v) { return sign(v) * pow(abs(v), vec3(1.0 / 3.0)); }
vec3 to_oklab(vec3 c) {
    const mat3 rgb_to_lms = mat3(0.4122214708, 0.2119034982, 0.0883024619, 0.5363325363, 0.6806995451, 0.2817188376, 0.0514459929, 0.1073969566, 0.6299787005);
    const mat3 lms_to_lab = mat3(0.2104542553, 1.9779984951, 0.0259040371, 0.7936177850, -2.4285922050, 0.7827717662, -0.0040720468, 0.4505937099, -0.8086757660);
    return lms_to_lab * cbrt_signed(rgb_to_lms * c);
}
vec3 from_oklab(vec3 lab) {
    const mat3 lab_to_lms = mat3(1.0, 1.0, 1.0, 0.3963377774, -0.1055613458, -0.0894841775, 0.2158037573, -0.0638541728, -1.2914855480);
    const mat3 lms_to_rgb = mat3(4.0767416621, -1.2684380046, -0.0041960863, -3.3077115913, 2.6097574011, -0.7034186147, 0.2309699292, -0.3413193965, 1.7076147010);
    vec3 lms = lab_to_lms * lab;
    return lms_to_rgb * (lms * lms * lms);
}
void main() {
    ivec2 dst = ivec2(gl_GlobalInvocationID.xy);
    if (any(greaterThanEqual(dst, pc.full))) return;
    vec3 a = max(sample_low(u_before, dst), vec3(0.0)), b = clamp(safe_color(sample_low(u_after, dst)), 0.0, 1.0);
    vec3 al = a * a, bl = b * b;
    float ya = dot(al, Y);
    // an empty answer, which the model gives for an input it cannot read: the picture as it was
    vec3 up = dot(bl, Y) <= 1e-5 ? al : mix(al, bl, min(pc.detail, 1.0));
    // the change in light as a ratio, with a floor so a dark pixel's eases to one; detail above 1 raises it to a power; the guard holds it
    const float floor_light = 1.0 / 512.0;
    float ratio = (dot(up, Y) + floor_light) / (ya + floor_light);
    float bounded = clamp(pow(max(ratio, 1e-6), 1.0 + max(pc.detail - 1.0, 0.0)), 1.0 / pc.guard, pc.guard);
    up *= bounded / max(ratio, 1e-6);
    // colour 0: the picture's own hue at the model's light; 1: the model's colour; above 1 more chroma, as much more as detail takes of the model
    vec3 c = mix(al * bounded, up, min(pc.color, 1.0));
    float boost = 1.0 + max(pc.color - 1.0, 0.0) * min(pc.detail, 1.0);
    if (boost > 1.0) c = from_oklab(vec3(1.0, boost, boost) * to_oklab(max(c, vec3(0.0))));
    // chroma eased toward grey at the same light where a channel would leave 0..1
    float yc = dot(c, Y);
    if (yc >= 0.0 && yc <= 1.0) {
        vec3 chroma = c - vec3(yc);
        float k = 1.0;
        for (int i = 0; i < 3; ++i) {
            if (chroma[i] > 0.0) k = min(k, (1.0 - yc) / chroma[i]);
            if (chroma[i] < 0.0) k = min(k, -yc / chroma[i]);
        }
        c = vec3(yc) + max(k, 0.0) * chroma;
    }
    vec4 source = imageLoad(io_picture, dst);
    float exposure = texelFetch(u_exposure, ivec2(0), 0).r;
    vec3 h = safe_color(source.rgb) * exposure;
    vec3 light = h + (c - al) * (1.0 + max(h.r, max(h.g, h.b)));
    imageStore(io_picture, dst, vec4(clamp(light / exposure, vec3(0.0), vec3(65000.0)), source.a));
}
"""

HEADER = """// GENERATED by scripts/gen_dlss_nr_shaders.py: do not edit
// SPIR-V of the DLSS 5 pass (nvn_dlss_nr.cpp), compiled with glslang -V --target-env vulkan1.3 -Os. All three are compute, local size 8 x 8 x 1,
// with one set layout (binding 0..5 COMBINED_IMAGE_SAMPLER, 6..8 STORAGE_IMAGE; each shader uses some) and one push block (Push there).
// kNrMeterComp: one group. kNrPrepareComp: the model's size. kNrCompositeComp: the picture's size.
"""


def find(env, names):
    if os.environ.get(env):
        return os.environ[env]
    for name in names:
        if shutil.which(name):
            return shutil.which(name)
    return None


def compile_one(glslang, spirv_val, tmp, name, src):
    comp, spv = os.path.join(tmp, name + ".comp"), os.path.join(tmp, name + ".spv")
    with open(comp, "w", newline="\n") as f:
        f.write(src)
    runs = [[glslang, "-V", "--target-env", "vulkan1.3", "-Os", "-o", spv, comp]]
    if spirv_val:
        runs.append([spirv_val, "--target-env", "vulkan1.3", spv])
    for cmd in runs:
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            sys.exit("%s failed on %s:\n%s%s" % (cmd[0], name, res.stdout, res.stderr))
    with open(spv, "rb") as f:
        data = f.read()
    return [int.from_bytes(data[i:i + 4], "little") for i in range(0, len(data), 4)]


def main():
    glslang = find("GLSLANG", ("glslang", "glslangValidator"))
    if not glslang:
        sys.exit("glslang not found (set GLSLANG)")
    spirv_val = find("SPIRV_VAL", ("spirv-val",))
    lines = [HEADER]
    with tempfile.TemporaryDirectory() as tmp:
        for name, src in (("kNrMeterComp", METER), ("kNrPrepareComp", PREPARE), ("kNrCompositeComp", COMPOSITE)):
            words = compile_one(glslang, spirv_val, tmp, name, src)
            lines.append("static const uint32_t %s[] = {" % name)
            lines += ["    " + ", ".join("0x%08x" % w for w in words[i:i + 8]) + "," for i in range(0, len(words), 8)]
            lines.append("};")
            print("%s: %d words%s" % (name, len(words), "" if spirv_val else " (spirv-val not found, not validated)"))
    with open(out_path, "w", newline="\n") as f:
        f.write("\n".join(lines) + "\n")


if __name__ == "__main__":
    main()
