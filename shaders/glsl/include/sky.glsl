#ifndef SKY_GLSL
#define SKY_GLSL

#include "hash.glsl"

// procedural sky: Preetham daylight, stars + Milky Way, and cirrus / cirrocumulus / cumulus layers
// on curved shells, shaded by the sun. needs globals.glsl. inputs: g.misc.y = sun strength * sky
// intensity, g.misc.w = turbidity, g.sun_color.rgb = sun transmittance, g.sky_params (see globals).
// day terms are per unit sun strength (scaled by misc.y); night terms are absolute.

const float SKY_PI = 3.14159265;

// --- daylight ---
const float KCD_TO_SCENE = 0.01;     // sun strength 1 ~ 100 klx, so 1 kcd/m^2 -> 0.01
const float SUN_DISC     = 100.0;    // per unit strength; the real ~15000 overflows fp16
const float SUN_COS      = 0.99996;  // ~0.5 deg angular radius
const float GROUND       = 0.3;      // below-horizon darkening of the horizon colour

// --- night ---
const vec3  NIGHT_SKY    = vec3(0.0006, 0.0009, 0.0020);  // airglow
const float STAR_GRID    = 160.0;    // cells per cube face edge
const float STAR_DENSITY = 0.25;     // chance a cell holds a star, more along the Milky Way
const float STAR_BRIGHT  = 2.5;      // brightest stars
const float STAR_FAINT   = 0.02;
const float STAR_LAT     = 0.70;     // celestial pole elevation (rad, ~40 deg)
const vec3  MW_POLE      = vec3(-0.40, 0.55, 0.73);       // Milky Way plane normal, star frame
const vec3  MW_COLOR     = vec3(0.030, 0.028, 0.026);

// --- clouds (heights and tiles in km) ---
const float EARTH_R      = 6360.0;
const float HAZE_KM      = 90.0;     // distance at which clouds are ~63% blended into the sky behind
const vec3  NIGHT_CLOUD  = vec3(0.0004, 0.0005, 0.0009);
const float CLOUD_AMBIENT = 1.3;     // zenith sky colour -> ambient on clouds
const float GROUND_BOUNCE = 0.08;    // sunlight bounced off the ground onto cloud bases

const float CI_HEIGHT    = 9.0;
const float CI_TILE      = 40.0;
const float CI_COVERAGE  = 0.45;
const float CI_OPACITY   = 0.55;
const float CI_DIRECT    = 0.30;
const float CI_EROSION   = 0.35;
const vec2  CI_FADE      = vec2(120.0, 260.0);  // fade out between these distances

const float CC_HEIGHT    = 6.0;
const float CC_TILE      = 10.0;
const float CC_COVERAGE  = 0.30;
const float CC_OPACITY   = 0.75;
const float CC_DIRECT    = 0.35;
const float CC_WARP      = 0.12;     // waviness of the cell rows, in tiles
const float CC_ROWS      = 1.7;      // >1 squashes cells into rows
const float CC_EROSION   = 0.5;
const vec2  CC_FADE      = vec2(60.0, 180.0);

const float CU_HEIGHT    = 1.5;
const float CU_TILE      = 12.0;
const float CU_COVERAGE  = 0.48;     // raised with the stronger erosion so cover stays scattered
const float CU_EROSION   = 0.55;     // how much the detail octaves eat into edges
const float CU_WARP      = 0.05;     // curl of the edges, in tiles
const float CU_OPACITY   = 6.0;
const float CU_DIRECT    = 0.35;
const float CU_ABSORB    = 1.4;      // self-shadowing toward the sun
const float CU_THICKNESS = 0.8;      // fake vertical extent for the light samples
const vec2  CU_WIND      = vec2(0.012, 0.004);  // km per second
const vec2  CU_FADE      = vec2(25.0, 70.0);

// --- daylight ---

vec3 perez(float cos_theta, float gamma, float cos_gamma, vec3 A, vec3 B, vec3 C, vec3 D, vec3 E) {
    return (1.0 + A * exp(B / cos_theta)) * (1.0 + C * exp(D * gamma) + E * cos_gamma * cos_gamma);
}

// Preetham et al. 1999 in Yxy (kcd/m^2) -> linear sRGB, per unit sun strength. dir.y is clamped
// to the horizon; fades out as the sun drops below it.
vec3 preetham(vec3 dir, vec3 sun) {
    float T       = clamp(g.misc.w, 2.0, 10.0);
    float cos_s   = clamp(sun.y, 0.0, 1.0);
    float theta_s = acos(cos_s);

    vec3 A = vec3( 0.1787, -0.0193, -0.0167) * T + vec3(-1.4630, -0.2592, -0.2608);
    vec3 B = vec3(-0.3554, -0.0665, -0.0950) * T + vec3( 0.4275,  0.0008,  0.0092);
    vec3 C = vec3(-0.0227, -0.0004, -0.0079) * T + vec3( 5.3251,  0.2125,  0.2102);
    vec3 D = vec3( 0.1206, -0.0641, -0.0441) * T + vec3(-2.5771, -0.8989, -1.6537);
    vec3 E = vec3(-0.0670, -0.0033, -0.0109) * T + vec3( 0.3703,  0.0452,  0.0529);

    float chi = (4.0 / 9.0 - T / 120.0) * (SKY_PI - 2.0 * theta_s);
    float Yz  = (4.0453 * T - 4.9710) * tan(chi) - 0.2155 * T + 2.4192;
    vec4  th  = vec4(theta_s * theta_s * theta_s, theta_s * theta_s, theta_s, 1.0);
    vec3  tt  = vec3(T * T, T, 1.0);
    float xz  = dot(tt, vec3(dot(vec4( 0.00166, -0.00375,  0.00209, 0.0),     th),
                             dot(vec4(-0.02903,  0.06377, -0.03202, 0.00394), th),
                             dot(vec4( 0.11693, -0.21196,  0.06052, 0.25886), th)));
    float yz  = dot(tt, vec3(dot(vec4( 0.00275, -0.00610,  0.00317, 0.0),     th),
                             dot(vec4(-0.04214,  0.08970, -0.04153, 0.00516), th),
                             dot(vec4( 0.15346, -0.26756,  0.06670, 0.26688), th)));

    vec3  v     = normalize(vec3(dir.x, max(dir.y, 0.001), dir.z));
    float cos_g = clamp(dot(v, sun), -1.0, 1.0);
    vec3  Yxy   = vec3(Yz, xz, yz) * perez(v.y, acos(cos_g), cos_g, A, B, C, D, E)
                                   / perez(1.0, theta_s, cos_s, A, B, C, D, E);

    vec3 XYZ = vec3(Yxy.y / Yxy.z * Yxy.x, Yxy.x, (1.0 - Yxy.y - Yxy.z) / Yxy.z * Yxy.x);
    vec3 rgb = vec3(dot(vec3( 3.2406, -1.5372, -0.4986), XYZ),
                    dot(vec3(-0.9689,  1.8758,  0.0415), XYZ),
                    dot(vec3( 0.0557, -0.2040,  1.0570), XYZ));
    return max(rgb, vec3(0.0)) * KCD_TO_SCENE * smoothstep(-0.1, 0.0, sun.y);
}

// --- night ---

vec3 rotate_axis(vec3 v, vec3 k, float a) {
    float c = cos(a), s = sin(a);
    return v * c + cross(k, v) * s + k * dot(k, v) * (1.0 - c);
}

// world direction -> star frame. the sky turns once per day about a pole tilted toward the
// arc's north (+Z before azimuth), the same way the sun moves
vec3 celestial(vec3 dir) {
    float ca = cos(g.sky_params.z), sa = sin(g.sky_params.z);
    vec3 pole = vec3(sa * cos(STAR_LAT), sin(STAR_LAT), ca * cos(STAR_LAT));
    return rotate_axis(dir, pole, -g.sky_params.y / 24.0 * 2.0 * SKY_PI);
}

vec3 milky_way(vec3 s, sampler2D noise, out float band) {
    vec3  n   = normalize(MW_POLE);
    vec3  b1  = normalize(cross(n, vec3(0.0, 1.0, 0.0)));
    vec3  b2  = cross(n, b1);
    float lat = dot(s, n);
    float lon = atan(dot(s, b2), dot(s, b1)) / (2.0 * SKY_PI);
    // integer u scale keeps the atan seam tiling; explicit lod because the seam breaks derivatives
    vec2  uv  = vec2(lon * 6.0, lat * 2.5);
    float glow = textureLod(noise, uv, 1.0).r;
    float dust = smoothstep(0.45, 0.7, textureLod(noise, uv * 2.0 + 0.37, 1.0).r);
    band = exp(-lat * lat / 0.035);
    float lane = exp(-lat * lat / 0.0025) * dust;
    return MW_COLOR * band * (0.2 + 1.3 * glow * glow) * (1.0 - 0.85 * lane);
}

// one star per hashed cube-face cell, a ~1.5 px gaussian; no neighbour search since the
// star sits in the cell's middle half and is far smaller than the margin
vec3 stars(vec3 s, float band) {
    vec3  a = abs(s);
    uint  face;
    vec2  uv;
    float major;
    if (a.x >= a.y && a.x >= a.z) { face = s.x > 0.0 ? 0u : 1u; uv = s.yz / a.x; major = a.x; }
    else if (a.y >= a.z)          { face = s.y > 0.0 ? 2u : 3u; uv = s.xz / a.y; major = a.y; }
    else                          { face = s.z > 0.0 ? 4u : 5u; uv = s.xy / a.z; major = a.z; }

    vec2  gp   = (uv * 0.5 + 0.5) * STAR_GRID;
    uvec2 cell = uvec2(min(floor(gp), vec2(STAR_GRID - 1.0)));
    vec3  r    = rand3(uvec3(cell, face));
    vec3  r2   = rand3(uvec3(cell, face + 6u));
    if (r2.x > STAR_DENSITY + band * 0.35) return vec3(0.0);

    vec2  star  = vec2(cell) + 0.25 + 0.5 * r.xy;
    float ang   = length(gp - star) / STAR_GRID * 2.0 * major;   // cell units -> ~radians
    float pixel = 2.0 / (abs(g.proj[1][1]) * g.viewport_size.y);
    float spot  = exp(-ang * ang / (pixel * pixel * 0.6));

    float bright  = mix(STAR_FAINT, STAR_BRIGHT, pow(r.z, 14.0));
    float twinkle = 0.75 + 0.25 * sin(g.sky_params.x * (2.0 + 5.0 * r2.y) + r2.z * 60.0);
    vec3  tint    = mix(vec3(1.0, 0.78, 0.6), vec3(0.75, 0.85, 1.0), r2.y);
    return tint * bright * twinkle * spot;
}

vec3 night_sky(vec3 dir, vec3 sun, sampler2D noise) {
    float night = 1.0 - smoothstep(-0.2, -0.02, sun.y);
    if (night <= 0.0) return vec3(0.0);
    vec3  s = celestial(dir);
    float band;
    vec3  mw = milky_way(s, noise, band);
    return (NIGHT_SKY + (mw + stars(s, band)) * smoothstep(0.0, 0.25, dir.y)) * night;
}

// --- clouds ---

// distance (km) along dir to the shell `h` km above a ground-level viewer
float shell_hit(vec3 dir, float h) {
    float b = EARTH_R * dir.y;
    return -b + sqrt(b * b + h * (2.0 * EARTH_R + h));
}

// Henyey-Greenstein, scaled so isotropic = 1
float hg(float mu, float k) {
    return (1.0 - k * k) / pow(1.0 + k * k - 2.0 * k * mu, 1.5);
}

float cirrus_density(vec2 p, sampler2D noise) {
    vec2 uv   = p / CI_TILE;
    vec2 warp = vec2(texture(noise, uv * 0.35).r, texture(noise, uv * 0.35 + vec2(0.31, 0.67)).r) - 0.5;
    vec2 q    = uv + warp * 0.5;
    q = mat2(0.94, 0.34, -0.34, 0.94) * q;           // streak direction
    float streak = texture(noise, q * vec2(0.7, 5.0)).r * 0.65 + texture(noise, q * vec2(2.2, 14.0) + 0.41).r * 0.35;
    float wisp   = texture(noise, q * vec2(2.0, 9.0)).b;
    float d      = smoothstep(0.45, 0.8, streak * (0.75 + 0.5 * wisp));
    float e      = (1.0 - texture(noise, q * vec2(5.0, 24.0)).g) * CI_EROSION;
    d = clamp((d - e) / (1.0 - e), 0.0, 1.0);
    return d * smoothstep(1.0 - CI_COVERAGE, 1.15 - CI_COVERAGE, texture(noise, uv * 0.2 + 0.13).r);
}

// warped, row-stretched cells at two sizes, grouped by a clump noise so neighbours merge into
// ripples, then edge-eroded by fine billows
float cirrocumulus_density(vec2 p, sampler2D noise) {
    vec2  uv    = p / CC_TILE;
    vec2  warp  = vec2(texture(noise, uv * 0.8).r, texture(noise, uv * 0.8 + 0.43).r) - 0.5;
    vec2  q     = mat2(0.87, 0.5, -0.5, 0.87) * (uv + warp * CC_WARP) * vec2(1.0, CC_ROWS);
    float cells = texture(noise, q).a * 0.6 + texture(noise, q * 2.3 + 0.17).a * 0.4;
    float clump = texture(noise, uv * 1.5 + 0.29).r;
    float d     = smoothstep(0.3, 0.8, cells * (0.45 + 0.8 * clump));
    float e     = (1.0 - texture(noise, q * 4.0).b) * CC_EROSION;
    d = clamp((d - e) / (1.0 - e), 0.0, 1.0);
    return d * smoothstep(1.0 - CC_COVERAGE, 1.12 - CC_COVERAGE, texture(noise, uv * 0.12 + 0.71).r);
}

// broad shape only: cheap enough for the light samples
float cumulus_shape(vec2 uv, sampler2D noise) {
    float base = texture(noise, uv * 0.5).r * 0.55 + texture(noise, uv * 2.0).g * 0.45;
    return clamp((base - (1.0 - CU_COVERAGE)) / CU_COVERAGE, 0.0, 1.0);
}

// shape eroded by three warped detail octaves. (d - e) / (1 - e) chews thin edges and
// leaves solid cores alone
float cumulus_density(vec2 uv, sampler2D noise) {
    vec2  warp   = vec2(texture(noise, uv * 3.0).r, texture(noise, uv * 3.0 + 0.5).r) - 0.5;
    vec2  q      = uv + warp * CU_WARP;
    float d      = cumulus_shape(q, noise);
    float detail = texture(noise, q * 2.0).b * 0.5
                 + texture(noise, q * 6.0 + 0.23).b * 0.3
                 + texture(noise, q * 16.0 + 0.61).g * 0.2;
    float e = (1.0 - detail) * CU_EROSION;
    return clamp((d - e) / (1.0 - e), 0.0, 1.0);
}

// lit cloud colour blended toward the sky behind with distance
vec3 cloud_color(vec3 lit, vec3 behind, float t) {
    return mix(lit, behind, 1.0 - exp(-t / HAZE_KM));
}

vec3 procedural_sky(vec3 dir, sampler2D noise) {
    float S   = g.misc.y;
    vec3  sun = normalize(g.sun_dir.xyz);

    vec3 behind = preetham(dir, sun) * S;
    vec3 c = behind + night_sky(dir, sun, noise);
    float disc = smoothstep(SUN_COS - 0.00001, SUN_COS + 0.00001, dot(dir, sun)) * step(0.0, sun.y);
    c += disc * g.sun_color.rgb * SUN_DISC * S;

    // shared cloud lighting
    float mu        = dot(dir, sun);
    vec3  sun_light = g.sun_color.rgb * step(0.0, sun.y) * S;
    vec3  ambient   = preetham(vec3(0.0, 1.0, 0.0), sun) * S * CLOUD_AMBIENT
                    + sun_light * max(sun.y, 0.0) * GROUND_BOUNCE + NIGHT_CLOUD;
    vec2  cam       = g.cam_pos.xz * 0.001;
    vec3  up        = normalize(vec3(dir.x, max(dir.y, 0.001), dir.z));

    // cirrus: thin ice, strong forward scattering, no self-shadowing
    float t = shell_hit(up, CI_HEIGHT);
    float d = cirrus_density(cam + up.xz * t, noise) * (1.0 - smoothstep(CI_FADE.x, CI_FADE.y, t));
    vec3  lit = sun_light * CI_DIRECT * mix(1.0, hg(mu, 0.7), 0.6) + ambient;
    c = mix(c, cloud_color(lit, behind, t), d * CI_OPACITY);

    // cirrocumulus: small puffs, thickest centres slightly shaded
    t = shell_hit(up, CC_HEIGHT);
    d = cirrocumulus_density(cam + up.xz * t, noise) * (1.0 - smoothstep(CC_FADE.x, CC_FADE.y, t));
    lit = sun_light * CC_DIRECT * mix(1.0, hg(mu, 0.5), 0.5) * (1.0 - 0.35 * d) + ambient;
    c = mix(c, cloud_color(lit, behind, t), d * CC_OPACITY);

    // cumulus: drifts with the wind; density sampled toward the sun fakes self-shadowing, and
    // the column's own density darkens the underside the viewer sees
    t = shell_hit(up, CU_HEIGHT);
    vec2 uv = (cam + up.xz * t + CU_WIND * g.sky_params.x) / CU_TILE;
    d = cumulus_density(uv, noise) * (1.0 - smoothstep(CU_FADE.x, CU_FADE.y, t));
    vec2  to_sun = sun.xz / max(sun.y, 0.15) * CU_THICKNESS * 0.5 / CU_TILE;
    float occ    = cumulus_shape(uv + to_sun, noise) + cumulus_shape(uv + to_sun * 2.0, noise);
    float t_sun  = exp(-(occ + d) * CU_ABSORB);
    float phase  = 0.7 * hg(mu, 0.5) + 0.3 * hg(mu, -0.25);
    lit = sun_light * CU_DIRECT * t_sun * phase + ambient * mix(1.0, 0.55, d);
    c = mix(c, cloud_color(lit, behind, t), 1.0 - exp(-d * CU_OPACITY));

    // below the horizon: the horizon colour as ground
    return mix(behind * GROUND, c, smoothstep(-0.05, 0.0, dir.y));
}

#endif
