// SPDX-License-Identifier: GPL-3.0-or-later
// Vertex and index ranges shared by the world and character parts of our own renderer.
#pragma once
#include <cstdint>

namespace nxrt::own {

struct Bounds {
    float center[3] = {}, extent[3] = {-1, -1, -1};   // local space. Negative extent means unknown
    bool operator==(const Bounds&) const = default;
};

// One vertex attribute as the draw reads it. address is that of vertex 0's value, bytes run to the end of its stream.
struct Attribute {
    uint64_t address = 0;                 // 0: the mesh does not have it
    uint64_t bytes = 0;
    uint32_t stride = 0;
    uint32_t format = 0;                  // a VkFormat value
    bool operator==(const Attribute&) const = default;
};

// The part of a draw that several objects can share: draws with equal geometry become one instanced draw.
struct Geometry {
    uint64_t index_address = 0;
    uint32_t index_count = 0;
    uint32_t index_size = 2;              // 2 or 4 bytes
    int32_t base_vertex = 0;
    bool strip = false;                   // a triangle strip instead of a list
    Attribute position, normal, uv;
    Attribute uv2;                        // a second uv set, or the shares of a surface's layers (Blend::Vertex)
    Attribute tangent;                    // along uv's x. w is the side of the third axis, 1 or -1
    Attribute pivot;                      // Sway::Pieces: the point that a vertex's piece turns round, packed into four halves. Read as VK_FORMAT_R32G32_UINT
    bool operator==(const Geometry&) const = default;
};

}  // namespace nxrt::own
