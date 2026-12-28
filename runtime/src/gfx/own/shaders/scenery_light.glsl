// The same world material can occur on rigid scenery and on a skinned mesh.
#include "mirror.glsl"
#include "land_light.glsl"
float glow_left = 1.0;   // after scenery_light: how much of the surface's own glow is left. Land in a light of its own takes the place of that, too
vec3 real_surface = vec3(0.0);   // before scenery_light, and before a pixel goes: across the triangle (sun_disc)
// person: a part of somebody whose material is not known. open: how much of the light from all around the people near it leave (capsule_visibility).
#ifdef OWN_SURFACES
#include "surfaces_out.glsl"
vec3 scenery_light(vec3 world, Surface s, out vec3 indirect, out vec4 sun, float open, bool person) {
#else
vec3 scenery_light(vec3 world, Surface s, float open, bool person) {
#endif
    // Metal scatters no light, it mirrors what is around it in its own colour. Everything else mirrors a little of it.
    vec3 straight = mix(vec3(0.16 * s.reflectance * s.reflectance), s.color, s.metal), around, mirrored;
    vec3 to_eye = unit(frame.eye.xyz - world);
    // The normals of a bush point out of it, so many of its leaves are seen from behind theirs. As in the game these mirror nothing: they would do it
    // as strongly as a surface seen along itself.
    bool mirrors = max(straight.r, max(straight.g, straight.b)) > 0.0 && !(s.leaf && dot(s.normal, to_eye) < 0.0);
    own_around(world, s.normal, mirror_way(s.normal, to_eye, s.roughness), s.roughness, s.indoors, mirrors, around, mirrored);
#ifdef OWN_SURFACES
    if (frame.working[2].w == 0.0) {     // mask only: keep the ordinary shading path for capsules
        around *= open;
        mirrored *= open;
    }
#else
    around *= open;
    mirrored *= open;
#endif
    // What is thin gets the sun from its other side too. In the game's maps its place moves along the normal all the same, away from the sun there. They
    // allow for more than that step, so it does not lie in its own shadow. The two plain maps allow for less: there it moves towards the sun.
    bool thin = s.through > 0.0;
    // Use the stored normal, including bumps, for opaque receivers.
    vec3 receiver = s.smooth_normal;
#ifdef OWN_SURFACES
    if (!person) receiver = s.normal;
#endif
    float land = land_share(world), facing = dot(s.normal, lighting.sun_direction.xyz);
    if (thin && lighting.splits.x < 2.0 && dot(receiver, lighting.sun_direction.xyz) < 0.0) receiver = -receiver;
    float visibility = 1.0;                                    // where nothing below asks for it
    if (facing > 0.0 || (thin && s.through_shaded) || land > 0.0) visibility = own_visibility(world, receiver, real_surface, person);
    Shine shine = shine_of(s.normal, to_eye, s.roughness, straight);
    LampLight lamps = lamp_light(world, s.normal, mirrors, shine, thin, person);
    vec4 shaded = shade_at(world);
    vec3 light = own_light(shaded, s.normal, around, visibility, lamps.soft);
    if (thin) light += s.through * (through_light(s.normal, s.through_shaded ? visibility : 1.0) + lamps.through * lighting.scale.x);
    light *= s.color * (1.0 - s.metal);
#ifdef OWN_SURFACES
    vec3 diffuse = s.color * (1.0 - s.metal);
    indirect = diffuse * around * lighting.scale.x;
    // The contact ray may replace direct sun with tinted shade. Compute the net loss at the
    // view's full opacity. At a fading edge interpolate that loss by the extra shadow actually cast.
    float covered = max(0.0, 2.0 - frame.working[2].w);
    sun = vec4(0.0, 0.0, 0.0, visibility);
    if (covered < visibility) {
        float cosine = clamp(dot(s.normal, lighting.sun_direction.xyz), 0.0, 1.0);
        vec3 change = sun_and_shade(shaded, cosine, visibility) - sun_and_shade(shaded, cosine, covered);
        vec3 loss = lighting.sun_color.rgb * change * lighting.scale.x;
        if (thin && s.through_shaded)
            loss += s.through * (through_light(s.normal, visibility) - through_light(s.normal, covered));
        sun.rgb = diffuse * loss * (visibility / max(visibility - covered, 1e-6));
    }
#endif
    if (mirrors) {
        vec3 bounces;
        mirrored *= mirrored_share(straight, s.roughness, clamp(dot(s.normal, to_eye), 1e-5, 1.0), bounces);
#ifdef OWN_SURFACES
        vec3 sky = mirrored;
        indirect += sky * lighting.scale.x;
#endif
        if (visibility > 0.0 && dot(s.normal, lighting.sun_direction.xyz) > 0.0)
            mirrored += lighting.sun_color.rgb * bounces * sun_in(s.normal, to_eye, s.roughness, straight) * visibility;
        light += (mirrored + bounces * lamps.highlight) * lighting.scale.x;
#ifdef OWN_SURFACES
        sun.rgb += (mirrored - sky) * lighting.scale.x;
#endif
    }
    if (land > 0.0) {
        glow_left = 1.0 - land;
        light = mix(light, land_light(s.color * (1.0 - s.metal), s.normal, to_eye, s.roughness, straight, mirrors, visibility), land);
#ifdef OWN_SURFACES
        indirect *= 1.0 - land;       // the shadows on the screen take from the ordinary light only
        sun.rgb *= 1.0 - land;
#endif
    }
    return light;
}
#ifndef OWN_SURFACES
vec3 scenery_light(vec3 world, Surface s) { return scenery_light(world, s, 1.0, false); }
#endif
