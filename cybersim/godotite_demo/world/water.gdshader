shader_type spatial;
render_mode blend_mix, depth_draw_opaque, cull_back, specular_schlick_ggx;

// Cheap animated water for a sea plane: no screen/depth texture reads. Two scrolling sine-based
// wave layers perturb the normal; colour goes from deep blue to a light teal at grazing angles.

uniform vec4 deep_color : source_color = vec4(0.02, 0.10, 0.16, 1.0);
uniform vec4 shallow_color : source_color = vec4(0.10, 0.32, 0.36, 1.0);
uniform float alpha : hint_range(0.0, 1.0) = 0.86;
uniform float wave_strength : hint_range(0.0, 1.0) = 0.35;
uniform float wave_scale = 0.08;
uniform float wave_speed = 0.6;

varying vec3 world_pos;

void vertex() {
	world_pos = (MODEL_MATRIX * vec4(VERTEX, 1.0)).xyz;
}

vec2 wave_grad(vec2 p, float t) {
	vec2 g = vec2(0.0);
	g += vec2(cos(dot(p, vec2(0.80, 0.60)) * 1.00 + t * 1.10) * 0.80, cos(dot(p, vec2(0.80, 0.60)) * 1.00 + t * 1.10) * 0.60) * 1.00;
	g += vec2(cos(dot(p, vec2(-0.55, 0.83)) * 1.73 + t * 1.45) * -0.55, cos(dot(p, vec2(-0.55, 0.83)) * 1.73 + t * 1.45) * 0.83) * 0.80;
	g += vec2(cos(dot(p, vec2(0.30, -0.95)) * 3.10 + t * 2.10) * 0.30, cos(dot(p, vec2(0.30, -0.95)) * 3.10 + t * 2.10) * -0.95) * 0.45;
	g += vec2(cos(dot(p, vec2(-0.92, -0.39)) * 5.30 + t * 2.90) * -0.92, cos(dot(p, vec2(-0.92, -0.39)) * 5.30 + t * 2.90) * -0.39) * 0.25;
	return g;
}

void fragment() {
	float t = TIME * wave_speed;
	vec2 p = world_pos.xz * wave_scale;
	vec2 g = wave_grad(p, t) * wave_strength * 0.12;
	vec3 wn = normalize(vec3(-g.x, 1.0, -g.y));
	// Rotate the world-space normal into view space.
	NORMAL = normalize((VIEW_MATRIX * vec4(wn, 0.0)).xyz);
	float fres = pow(1.0 - clamp(dot(normalize(NORMAL), normalize(VIEW)), 0.0, 1.0), 3.0);
	vec3 col = mix(deep_color.rgb, shallow_color.rgb, clamp(fres * 1.5 + 0.1 * g.x, 0.0, 1.0));
	ALBEDO = col;
	ROUGHNESS = 0.06;
	SPECULAR = 0.9;
	METALLIC = 0.0;
	ALPHA = mix(alpha, 1.0, fres * 0.5);
}
