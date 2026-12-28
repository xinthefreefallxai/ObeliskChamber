// What the particles' shaders share. own_particles.cpp fills the buffers.
#include "particle_life.glsl"

struct Emitter {
    vec4 color[2];
    float size[3];
    uint look;
    float fade;
    float ends[2];          // of a band: factors for its alpha at both ends. In size: how many points it has, and factors for its width
    uint facing;            // BandFacing
    vec3 place;             // in the world. For kSunFlare and kMoonFlare: that of the sun or the moon. For those on the picture: its middle
    float share;            // for them: how much of the picture's width the square is. For those on the picture: the depth that a length of 1 has. 0: neither
    float fades_near;       // how much of it goes close to the camera
    float near_begins, near_ends;   // and at which distances
    float went;             // time since the last picture, in its unit. 0: nobody asks
    vec4 moved;             // for kTellsMotion: its own way in the world since the last picture
};
struct Particle {
    vec3 place;             // in the world
    float age;
    vec3 way;               // it goes, in the world
    float life;             // below 0: so long, and it rests. Its way is only for its shape
    vec4 random;
    float size[3];
    uint emitter;
    float turn[3];
    uint axes;
};
struct BandPoint {          // as in own_particles.h, but it knows its band: a Particle, whose way is the axis
    vec3 place;
    float width;
    vec3 way;
    float number;
    vec3 side;
    uint band;
    vec3 along;
    float unused;
};
// Unit length, or 0. The colour: a particle's own tint, as two halves each. depth: of one that is on the picture.
struct Axes { vec3 x; uint red_green; vec3 y; uint blue_alpha; vec3 z; float depth; };
layout(std430, set = 3, binding = 1) readonly buffer Emitters { Emitter emitters[]; };
layout(push_constant) uniform Push {
    vec4 right, up;         // the picture's, unit length. w: depth_scale and depth_offset (own_sky.h)
    vec4 effect_color;      // w: the exposure, 0: it is in the buffer
    vec4 to_scene;          // Context::to_scene
    vec4 to_stored[3];      // rows: from the primaries of the scene to those that colours are stored in. w: the shown part of the picture,
                            // across and up, and 1 when there is a picture behind
    vec2 focus;             // Lens::size and distance
    float time;             // seconds
    uint people;            // bit 0: u_people is known. The others, for motion: the ParticleTest of what is drawn
} push;
