shader_type spatial;

// Procedural terrain / rock material (no textures). One shader for the terrain (material_kind 0)
// and the rocks (material_kind 1), usable on full-detail meshes, Godot LOD meshes and Godotite
// cluster meshes. Albedo is derived from world position, world normal and height only, so it looks
// the same in all three geometry modes. The debug tint (color_mode) reads the Godotite cluster
// channel exactly like the module's own cluster debug shader.

// --- Godotite debug view (names and meaning as in GodotiteLOD's cluster debug shader) ---
// 0 NONE, 1 CLUSTER, 2 LEVEL, 3 ERROR.
uniform int color_mode : hint_range(0, 3) = 0;
uniform int debug_channel : hint_range(0, 3) = 3;
uniform float max_level = 1.0;
uniform float max_error_fraction = 1.0;
uniform float saturation : hint_range(0.0, 1.0) = 0.45;
uniform float value : hint_range(0.0, 1.0) = 1.0;
uniform float tint_strength : hint_range(0.0, 1.0) = 0.75;

// --- Demo uniforms ---
uniform int material_kind : hint_range(0, 1) = 0;
uniform bool flat_shading = false;
uniform float max_height = 420.0;
uniform float sea_level = 20.0;
uniform float snow_line : hint_range(0.0, 1.0) = 0.62;
uniform float bump_strength : hint_range(0.0, 2.0) = 1.0;

varying vec4 cluster_data;
varying vec3 world_pos;
varying vec3 world_normal;
varying float local_y;
varying float rock_seed;

float hash13(vec3 p3) {
	p3 = fract(p3 * 0.1031);
	p3 += dot(p3, p3.zyx + 31.32);
	return fract((p3.x + p3.y) * p3.z);
}

// PCG hash (Jarzynski & Olano 2020).
uint pcg(uint v) {
	uint state = v * 747796405u + 2891336453u;
	uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
	return (word >> 22u) ^ word;
}

// Value of a lattice point in [0, 1). Integer arithmetic is exact, so the neighbouring cells that
// share a lattice point always get the same value. A float hash such as hash13() does not
// guarantee that: the compiler may evaluate hash13(i + 1.0) and hash13(i') in a different order of
// operations, and the bump mapping's screen-space derivatives turn the tiny step at the cell
// border into a visible line.
float lattice(ivec3 c) {
	return float(pcg(uint(c.x) + pcg(uint(c.y) + pcg(uint(c.z)))) >> 8u) * (1.0 / 16777216.0);
}

float vnoise(vec3 p) {
	vec3 fl = floor(p);
	ivec3 i = ivec3(fl);
	vec3 f = p - fl;
	f = f * f * (3.0 - 2.0 * f);
	float a = lattice(i);
	float b = lattice(i + ivec3(1, 0, 0));
	float c = lattice(i + ivec3(0, 1, 0));
	float d = lattice(i + ivec3(1, 1, 0));
	float e = lattice(i + ivec3(0, 0, 1));
	float g = lattice(i + ivec3(1, 0, 1));
	float h = lattice(i + ivec3(0, 1, 1));
	float k = lattice(i + ivec3(1, 1, 1));
	return mix(mix(mix(a, b, f.x), mix(c, d, f.x), f.y),
			mix(mix(e, g, f.x), mix(h, k, f.x), f.y), f.z);
}

// Value noise and its gradient: vec4(value, d/dx, d/dy, d/dz).
vec4 vnoise_d(vec3 p) {
	vec3 fl = floor(p);
	ivec3 i = ivec3(fl);
	vec3 f = p - fl;
	vec3 u = f * f * (3.0 - 2.0 * f);
	vec3 du = 6.0 * f * (1.0 - f);
	float a = lattice(i);
	float b = lattice(i + ivec3(1, 0, 0));
	float c = lattice(i + ivec3(0, 1, 0));
	float d = lattice(i + ivec3(1, 1, 0));
	float e = lattice(i + ivec3(0, 0, 1));
	float g = lattice(i + ivec3(1, 0, 1));
	float h = lattice(i + ivec3(0, 1, 1));
	float k = lattice(i + ivec3(1, 1, 1));
	float k1 = b - a;
	float k2 = c - a;
	float k3 = e - a;
	float k4 = a - b - c + d;
	float k5 = a - c - e + h;
	float k6 = a - b - e + g;
	float k7 = -a + b + c - d + e - g - h + k;
	float v = a + k1 * u.x + k2 * u.y + k3 * u.z + k4 * u.x * u.y + k5 * u.y * u.z + k6 * u.z * u.x
			+ k7 * u.x * u.y * u.z;
	vec3 grad = du * vec3(k1 + k4 * u.y + k6 * u.z + k7 * u.y * u.z,
			k2 + k5 * u.z + k4 * u.x + k7 * u.z * u.x,
			k3 + k6 * u.x + k5 * u.y + k7 * u.x * u.y);
	return vec4(v, grad);
}

// fbm3() and its gradient with respect to p.
vec4 fbm3_d(vec3 p) {
	vec4 s = vec4(0.0);
	float a = 0.5;
	float freq = 1.0;
	for (int i = 0; i < 3; i++) {
		vec4 n = vnoise_d(p);
		s += a * vec4(n.x, n.yzw * freq);
		p = p * 2.03 + vec3(17.1, 5.3, 9.7);
		freq *= 2.03;
		a *= 0.5;
	}
	return s / 0.875;
}

float fbm3(vec3 p) {
	float s = 0.0;
	float a = 0.5;
	for (int i = 0; i < 3; i++) {
		s += a * vnoise(p);
		p = p * 2.03 + vec3(17.1, 5.3, 9.7);
		a *= 0.5;
	}
	return s / 0.875;
}

vec3 hsv_to_rgb(float h, float s, float v) {
	vec3 k = mod(vec3(5.0, 3.0, 1.0) + h * 6.0, 6.0);
	return v - v * s * max(vec3(0.0), min(min(k, 4.0 - k), vec3(1.0)));
}

vec3 srgb_to_linear(vec3 c) {
	return mix(pow((c + vec3(0.055)) / 1.055, vec3(2.4)), c / 12.92, lessThan(c, vec3(0.04045)));
}

void vertex() {
	cluster_data = debug_channel == 0 ? CUSTOM0 : debug_channel == 1 ? CUSTOM1
			: debug_channel == 2 ? CUSTOM2 : CUSTOM3;
	world_pos = (MODEL_MATRIX * vec4(VERTEX, 1.0)).xyz;
	world_normal = normalize(MODEL_NORMAL_MATRIX * NORMAL);
	local_y = VERTEX.y;
	vec3 o = MODEL_MATRIX[3].xyz;
	rock_seed = hash13(floor(o * 0.37));
}

void fragment() {
	vec3 n = normalize(world_normal);
	vec3 p = world_pos;
	float dist = length(VERTEX);
	float h = p.y;
	float up = clamp(n.y, 0.0, 1.0);
	float slope = 1.0 - up;

	// Large and medium scale variation (3D value noise, consistent on every orientation).
	float n1 = fbm3(p * 0.006 + 3.7);
	vec4 n2_d = fbm3_d(p * 0.045 + 11.3);
	float n2 = n2_d.x;
	float fine_fade = 1.0 - smoothstep(25.0, 120.0, dist);
	float n3 = mix(0.5, vnoise(p * 0.9) * 0.6 + vnoise(p * 2.3) * 0.4, fine_fade);

	// Rock: banded strata (horizontal layers) with warm and cool tones.
	float strata = p.y * 0.09 + n1 * 4.0 + n2 * 1.3;
	float band = fract(strata);
	float tone = hash13(vec3(floor(strata), 3.1, 7.7));
	// Vertical erosion streaks (noise stretched along y) and fine mottling.
	float streak = vnoise(vec3(p.x * 0.22, p.y * 0.022, p.z * 0.22)) * 0.6
			+ vnoise(vec3(p.x * 0.75, p.y * 0.09, p.z * 0.75)) * 0.4;
	vec3 rock_a = vec3(0.34, 0.31, 0.28);
	vec3 rock_b = vec3(0.21, 0.20, 0.20);
	vec3 rock_c = vec3(0.45, 0.36, 0.26);
	vec3 rock = mix(rock_a, rock_b, smoothstep(0.25, 0.75, streak * 0.75 + n2 * 0.3 + (tone - 0.5) * 0.3));
	rock = mix(rock, rock_c, smoothstep(0.7, 0.98, tone) * 0.3 * (1.0 - streak));
	rock *= 0.8 + 0.4 * n3;
	rock *= 0.9 + 0.1 * smoothstep(0.0, 0.06, band);

	vec3 albedo;
	float roughness = 0.92;

	if (material_kind == 1) {
		// Rock instance: per-rock tint, soil/moss near the buried base, snow on top at altitude.
		vec3 tint = mix(vec3(0.92, 0.9, 0.88), vec3(1.08, 1.0, 0.92), rock_seed);
		albedo = rock * tint;
		float low = 1.0 - smoothstep(0.35, 0.75, h / max(max_height, 1.0));
		float mossy = smoothstep(0.55, 0.9, up) * low * smoothstep(0.35, 0.7, n2) * 0.7;
		albedo = mix(albedo, vec3(0.20, 0.28, 0.10) * (0.8 + 0.4 * n3), mossy);
		float base_blend = smoothstep(-0.04, -0.22, local_y);
		vec3 soil = mix(vec3(0.25, 0.20, 0.13), vec3(0.20, 0.28, 0.10), smoothstep(0.35, 0.65, n1));
		albedo = mix(albedo, soil * (0.8 + 0.4 * n3), base_blend);
		float snow_h = snow_line * max_height;
		float snow = smoothstep(snow_h - 30.0, snow_h + 30.0, h + (n1 - 0.5) * 60.0)
				* smoothstep(0.6, 0.9, up + (n3 - 0.5) * 0.2);
		albedo = mix(albedo, vec3(0.9, 0.92, 0.96), snow);
		roughness = mix(0.9, 0.55, snow);
	} else {
		// Terrain: grass / dirt / rock / sand / snow by height and slope.
		float hn = h / max(max_height, 1.0);
		vec3 grass = mix(vec3(0.10, 0.24, 0.05), vec3(0.22, 0.33, 0.07), n1);
		grass = mix(grass, vec3(0.30, 0.27, 0.12), smoothstep(0.28, 0.55, hn + (n1 - 0.5) * 0.2));
		grass *= 0.8 + 0.4 * n3;
		vec3 dirt = mix(vec3(0.27, 0.20, 0.13), vec3(0.33, 0.26, 0.17), n2) * (0.8 + 0.4 * n3);
		vec3 sand = vec3(0.56, 0.50, 0.36) * (0.9 + 0.2 * n3);
		vec3 seabed = vec3(0.22, 0.24, 0.20);

		albedo = grass;
		albedo = mix(albedo, dirt, smoothstep(0.35, 0.75, n2 + slope * 0.9 - 0.15));
		float shore = 1.0 - smoothstep(sea_level + 1.0, sea_level + 9.0 + n2 * 6.0, h);
		albedo = mix(albedo, sand, shore * smoothstep(0.55, 0.9, up));
		albedo = mix(albedo, seabed, 1.0 - smoothstep(sea_level - 6.0, sea_level - 0.5, h));
		// Rock appears on steep faces (threshold wobbles with noise) and with altitude.
		float rock_amt = smoothstep(0.17, 0.30, slope + (n2 - 0.5) * 0.14 + hn * 0.05);
		albedo = mix(albedo, rock, rock_amt);
		// Snow on gentle faces above the snow line.
		float snow_h = snow_line * max_height;
		float snow = smoothstep(snow_h - 35.0, snow_h + 35.0, h + (n1 - 0.5) * 80.0 + (n2 - 0.5) * 20.0)
				* smoothstep(0.55, 0.85, up + (n3 - 0.5) * 0.18);
		albedo = mix(albedo, vec3(0.9, 0.92, 0.96), snow);
		roughness = mix(mix(0.95, 0.9, rock_amt), 0.55, snow);
	}

	// Debug tint (Godotite cluster data).
	if (color_mode != 0) {
		vec3 tint_col;
		if (color_mode == 2) {
			float level = cluster_data.b * 255.0;
			tint_col = hsv_to_rgb(0.75 * clamp(level / max(max_level, 1.0), 0.0, 1.0), saturation, value);
		} else if (color_mode == 3) {
			float error = clamp(cluster_data.a / max(max_error_fraction, 0.0001), 0.0, 1.0);
			tint_col = hsv_to_rgb((1.0 - error) * 0.66, saturation, value);
		} else {
			tint_col = hsv_to_rgb(cluster_data.g, saturation, value);
		}
		albedo = mix(albedo, srgb_to_linear(tint_col), tint_strength);
	}

	ALBEDO = albedo;
	ROUGHNESS = roughness;
	METALLIC = 0.0;
	SPECULAR = 0.25;

	if (flat_shading) {
		vec3 face = normalize(cross(dFdx(VERTEX), dFdy(VERTEX)));
		NORMAL = dot(face, NORMAL) < 0.0 ? -face : face;
	} else if (bump_strength > 0.0) {
		// Bump mapping from the analytic gradient of a noise height field. Screen-space derivatives
		// (dFdx/dFdy) would be simpler, but they are unreliable where the terrain is seen edge-on,
		// along ridge silhouettes, and left dark dots there.
		float rockiness = material_kind == 1 ? 1.0 : smoothstep(0.17, 0.35, slope);
		vec4 fine_d = fbm3_d(p * 1.7);
		vec3 grad = fine_d.yzw * (1.7 * 0.9 * (0.25 + 0.75 * rockiness) * fine_fade)
				+ n2_d.yzw * (0.045 * 0.8);
		// Only the part of the gradient along the surface tilts the normal.
		vec3 surf_grad = grad - n * dot(n, grad);
		vec3 bumped = normalize(n - bump_strength * surf_grad);
		NORMAL = normalize((VIEW_MATRIX * vec4(bumped, 0.0)).xyz);
	}
	AO = mix(0.78, 1.0, smoothstep(0.1, 0.7, n2 * 0.6 + n3 * 0.4 + up * 0.3));
}
