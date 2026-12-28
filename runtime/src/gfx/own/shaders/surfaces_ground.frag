#version 450
// SPDX-License-Identifier: GPL-3.0-or-later
#extension GL_GOOGLE_include_directive : require
#include "surfaces.glsl"
layout(location = 0) out float depth;

// The depth at every other pixel, before people are in it: all that the search for dark corners asks for.
void main() { depth = texelFetch(depth_image, 2 * ivec2(gl_FragCoord.xy), 0).r; }
