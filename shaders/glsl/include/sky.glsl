#ifndef SKY_GLSL
#define SKY_GLSL

// Preetham et al. 1999 analytic daylight sky, evaluated in Yxy (luminance in kcd/m^2).
// returns radiance per unit sun strength (the caller's g.misc.y carries strength * intensity);
// g.sun_color.rgb is the sun's atmospheric transmittance, turbidity in g.misc.w. needs globals.glsl.

vec3 perez(float cos_theta, float gamma, float cos_gamma, vec3 A, vec3 B, vec3 C, vec3 D, vec3 E) {
    return (1.0 + A * exp(B / cos_theta)) * (1.0 + C * exp(D * gamma) + E * cos_gamma * cos_gamma);
}

vec3 sky_radiance(vec3 dir) {
    const float KCD_TO_SCENE = 0.01;     // sun strength 1 ~ 100 klx, so 1 kcd/m^2 -> 0.01
    const float SUN_DISC     = 100.0;    // per unit strength; the real ~15000 overflows fp16
    const float SUN_COS      = 0.99996;  // ~0.5 deg angular radius
    const float GROUND       = 0.3;

    float T       = clamp(g.misc.w, 2.0, 10.0);
    vec3  sun     = normalize(g.sun_dir.xyz);
    float cos_s   = clamp(sun.y, 0.0, 1.0);   // daylight model; sun below the horizon fades out below
    float theta_s = acos(cos_s);

    vec3 A = vec3( 0.1787, -0.0193, -0.0167) * T + vec3(-1.4630, -0.2592, -0.2608);
    vec3 B = vec3(-0.3554, -0.0665, -0.0950) * T + vec3( 0.4275,  0.0008,  0.0092);
    vec3 C = vec3(-0.0227, -0.0004, -0.0079) * T + vec3( 5.3251,  0.2125,  0.2102);
    vec3 D = vec3( 0.1206, -0.0641, -0.0441) * T + vec3(-2.5771, -0.8989, -1.6537);
    vec3 E = vec3(-0.0670, -0.0033, -0.0109) * T + vec3( 0.3703,  0.0452,  0.0529);

    // zenith Yxy
    float chi = (4.0 / 9.0 - T / 120.0) * (3.14159265 - 2.0 * theta_s);
    float Yz  = (4.0453 * T - 4.9710) * tan(chi) - 0.2155 * T + 2.4192;
    vec4  th  = vec4(theta_s * theta_s * theta_s, theta_s * theta_s, theta_s, 1.0);
    vec3  tt  = vec3(T * T, T, 1.0);
    float xz  = dot(tt, vec3(dot(vec4( 0.00166, -0.00375,  0.00209, 0.0),     th),
                             dot(vec4(-0.02903,  0.06377, -0.03202, 0.00394), th),
                             dot(vec4( 0.11693, -0.21196,  0.06052, 0.25886), th)));
    float yz  = dot(tt, vec3(dot(vec4( 0.00275, -0.00610,  0.00317, 0.0),     th),
                             dot(vec4(-0.04214,  0.08970, -0.04153, 0.00516), th),
                             dot(vec4( 0.15346, -0.26756,  0.06670, 0.26688), th)));

    // below the horizon reuse the horizon colour, darkened as ground
    vec3  v     = normalize(vec3(dir.x, max(dir.y, 0.001), dir.z));
    float cos_g = clamp(dot(v, sun), -1.0, 1.0);
    vec3  Yxy   = vec3(Yz, xz, yz) * perez(v.y, acos(cos_g), cos_g, A, B, C, D, E)
                                   / perez(1.0, theta_s, cos_s, A, B, C, D, E);

    vec3 XYZ = vec3(Yxy.y / Yxy.z * Yxy.x, Yxy.x, (1.0 - Yxy.y - Yxy.z) / Yxy.z * Yxy.x);
    vec3 rgb = vec3(dot(vec3( 3.2406, -1.5372, -0.4986), XYZ),
                    dot(vec3(-0.9689,  1.8758,  0.0415), XYZ),
                    dot(vec3( 0.0557, -0.2040,  1.0570), XYZ));

    float fade = smoothstep(-0.1, 0.0, sun.y);
    rgb = max(rgb, vec3(0.0)) * KCD_TO_SCENE * fade * mix(GROUND, 1.0, smoothstep(-0.05, 0.0, dir.y));

    float disc = smoothstep(SUN_COS - 0.00001, SUN_COS + 0.00001, dot(dir, sun)) * step(0.0, dir.y) * step(0.0, sun.y);
    return rgb + disc * g.sun_color.rgb * SUN_DISC;
}

#endif
