#ifndef HASH_GLSL
#define HASH_GLSL

// pcg3d (Jarzynski & Olano 2020): 3 well-mixed 32-bit outputs from 3 inputs
uvec3 pcg3d(uvec3 v) {
    v = v * 1664525u + 1013904223u;
    v.x += v.y * v.z; v.y += v.z * v.x; v.z += v.x * v.y;
    v ^= v >> 16u;
    v.x += v.y * v.z; v.y += v.z * v.x; v.z += v.x * v.y;
    return v;
}

vec3 rand3(uvec3 v) {
    return vec3(pcg3d(v)) * (1.0 / 4294967295.0);
}

#endif
