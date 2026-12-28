// The push constants of the world's solid things (Push in own_world.cpp).
layout(push_constant) uniform Push {
    uint first_material;   // of the world's materials in the frame's list
    uint view;             // View in own_world.cpp
    float time;            // the game's clock for what moves by itself, seconds
    uint near_fade;        // how far from the camera what is in its way begins to go, and in the upper half where nothing is left: 1/256 m
    vec4 wind;             // its way and its strength
    float exposure;        // Context::exposure_aim
} push;
