/**************************************************************************/
/*  godotite_lod.cpp                                                      */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

#include "godotite_lod.h"

#include "build/godotite_common.h"
#include "godotite_measure.h"
#include "godotite_validate.h"

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_uid.h"
#include "core/object/class_db.h"
#include "core/os/os.h"
#include "scene/3d/camera_3d.h"
#include "scene/3d/light_3d.h"
#include "scene/main/viewport.h"
#include "scene/resources/3d/world_3d.h"
#include "scene/resources/shader.h"
#include "servers/rendering/rendering_server.h"

#ifdef TOOLS_ENABLED
#include "editor/editor_interface.h"
#endif

// Ported from godotite_lod.gd

const char *const GodotiteLOD::ERROR_THRESHOLD_SETTING = "godotite/lod/error_threshold";
double GodotiteLOD::_global_error_threshold = std::numeric_limits<double>::quiet_NaN();
const char *const GodotiteLOD::FAR_SHADOW_PROXY_ERROR_SETTING = "godotite/lod/far_shadow_proxy_error";
double GodotiteLOD::_global_far_shadow_proxy_error = std::numeric_limits<double>::quiet_NaN();

static constexpr double GODOTITE_INF = std::numeric_limits<double>::infinity();

// The debug shaders, kept identical to the addon's tools/cluster_debug.gdshader and
// tools/graybox_checker.gdshader.
static const char *const CLUSTER_DEBUG_SHADER = R"GODOTITE_SHADER(shader_type spatial;

// Cluster visualisation: normally lit surface tinted per cluster, flat-shaded to show facets.
//
// The tint comes from a VERTEX CHANNEL, not from an `instance uniform`. Instance shader variables
// are allocated out of one fixed-size buffer — 65536 bytes by default, roughly 4096 instances — so
// tinting a large DAG either failed outright or forced cluster size up to suit the debug view
// rather than the geometry, which is the wrong thing to be tuning against. A vertex channel has no
// such budget and costs nothing per frame.
//
// The channel is the highest custom one the source leaves free, recorded in the DAG as
// `debug_channel` and pushed here by GodotiteLOD. It used to be vertex colour, which overwrote the
// source's own colours. The builder bakes four values per corner, all of them known at build time:
//
//   R  material tag (material index / 15)
//   G  cluster hue, golden-angle stepped so neighbours land far apart on the wheel
//   B  level / 255
//   A  the cluster's error as a fraction of its own diameter
//
// So switching view costs a uniform assignment rather than a rebuild.
//
// Structure is shown by FLAT SHADING rather than a wireframe. The barycentric wireframe this used to
// draw derived corners from VERTEX_ID % 3, which only means anything on non-indexed geometry —
// cluster meshes have been indexed since Phase 13, so it would draw noise. Flat shading needs no
// particular mesh format: the face normal comes from screen-space derivatives of position.

// Matches GodotiteLOD.ColorMode exactly: 0 NONE, 1 CLUSTER, 2 LEVEL, 3 ERROR. The values are pushed
// straight from that enum, so the two must not drift.
uniform int color_mode : hint_range(0, 3) = 1;
// Which custom channel, CUSTOM0–3, holds the debug data. Set by GodotiteLOD from the DAG.
uniform int debug_channel : hint_range(0, 3) = 3;
// Highest level in the DAG, so LEVEL mode can span the full hue range whatever the depth.
uniform float max_level = 1.0;
// Largest error-over-diameter in the DAG, for the same reason. The baked fraction is bounded by the
// clamp at twice the radius, but real clusters sit far below it — measured on terrain the whole DAG
// spanned 0.000 to 0.200, so without rescaling the error view uses a fifth of the hue range and
// everything reads as uniformly accurate.
uniform float max_error_fraction = 1.0;
uniform float saturation : hint_range(0.0, 1.0) = 0.45;
uniform float value : hint_range(0.0, 1.0) = 1.0;

uniform float tint_strength : hint_range(0.0, 1.0) = 0.85;
uniform vec4 base_color : source_color = vec4(0.8, 0.8, 0.85, 1.0);
// Flat per-face normals instead of interpolated ones, so every triangle reads as a facet and the
// tessellation is visible without any wireframe.
uniform bool flat_shading = true;
uniform float roughness_value : hint_range(0.0, 1.0) = 0.85;

varying vec4 cluster_data;

vec3 hsv_to_rgb(float h, float s, float v) {
	vec3 k = mod(vec3(5.0, 3.0, 1.0) + h * 6.0, 6.0);
	return v - v * s * max(vec3(0.0), min(min(k, 4.0 - k), vec3(1.0)));
}

// ALBEDO is linear, and an HSV wheel is sRGB. Without this the tint is written as though sRGB values
// were already linear, which displays about a gamma too bright and washes every hue out — the reason
// the level and error views lost their contrast when the tint moved off the instance uniform, since
// a `source_color` uniform had Godot doing this conversion on upload.
vec3 srgb_to_linear(vec3 c) {
	return mix(pow((c + vec3(0.055)) / 1.055, vec3(2.4)), c / 12.92,
			lessThan(c, vec3(0.04045)));
}

void vertex() {
	// Per corner and constant across a cluster, so interpolation changes nothing.
	cluster_data = debug_channel == 0 ? CUSTOM0 : debug_channel == 1 ? CUSTOM1
			: debug_channel == 2 ? CUSTOM2 : CUSTOM3;
}

void fragment() {
	if (color_mode == 0) {
		// NONE: leave the material's own colour alone.
		ALBEDO = base_color.rgb;
	} else {
		vec3 tint;
		if (color_mode == 2) {
			// Stop short of a full turn so the coarsest level does not wrap onto level 0's hue.
			float level = cluster_data.b * 255.0;
			tint = hsv_to_rgb(0.75 * clamp(level / max(max_level, 1.0), 0.0, 1.0),
					saturation, value);
		} else if (color_mode == 3) {
			// Blue where the cluster is faithful for its size, red where it is not.
			float error = clamp(cluster_data.a / max(max_error_fraction, 0.0001), 0.0, 1.0);
			tint = hsv_to_rgb((1.0 - error) * 0.66, saturation, value);
		} else {
			tint = hsv_to_rgb(cluster_data.g, saturation, value);
		}
		ALBEDO = mix(base_color.rgb, srgb_to_linear(tint), tint_strength);
	}

	if (flat_shading) {
		// VERTEX is view-space position in fragment(), so its screen-space derivatives span the
		// triangle's plane and their cross product is the face normal. Oriented against the
		// interpolated normal rather than assuming a winding, so it is correct either way.
		vec3 face = normalize(cross(dFdx(VERTEX), dFdy(VERTEX)));
		NORMAL = dot(face, NORMAL) < 0.0 ? -face : face;
	}

	ROUGHNESS = roughness_value;
	METALLIC = 0.0;
}
)GODOTITE_SHADER";

static const char *const GRAYBOX_CHECKER_SHADER = R"GODOTITE_SHADER(shader_type spatial;

// Graybox checker, tinted by material index. Shows three things at once:
//
//   * UV distortion and seam tearing — in UV space the checker warps, smears or explodes exactly
//     where a collapsed seam forced a triangle to bridge the discontinuity. This is the only view
//     that makes `collapse_across_seams` damage directly visible rather than a number in a report.
//   * material boundaries — the tint comes from the material index the builder writes into the
//     debug channel (see cluster_debug.gdshader), per corner, so a cluster that MIXES materials
//     shows the mix rather than an average.
//   * surface structure — a regular checker reads scale and silhouette far better than flat grey.
//
// World space is the default because it always works; UV space needs the source mesh to have had
// UVs, and reads as one flat cell when it did not.

// 0 = world space (always valid), 1 = UV space (the seam-tearing diagnostic).
uniform int checker_space : hint_range(0, 1) = 0;
uniform float world_scale = 0.15;
uniform float uv_scale = 24.0;
uniform vec4 light_color : source_color = vec4(0.82, 0.82, 0.84, 1.0);
uniform vec4 dark_color : source_color = vec4(0.34, 0.34, 0.37, 1.0);
uniform float tint_strength : hint_range(0.0, 1.0) = 0.55;
uniform float roughness_value : hint_range(0.0, 1.0) = 0.9;
/// Per-face normals, so tessellation reads as facets. Independent of mesh format, unlike a
/// barycentric wireframe, which is why it survives cluster meshes being indexed.
uniform bool flat_shading = false;
// Which custom channel, CUSTOM0–3, holds the debug data. Set by GodotiteLOD from the DAG.
uniform int debug_channel : hint_range(0, 3) = 3;

varying vec3 world_position;
varying vec3 world_normal;
varying vec4 vertex_color;

// Hue ramp without a full HSV conversion. Golden-ratio stepping is applied to the index before this,
// so neighbouring material indices land far apart on the wheel.
vec3 hue_to_rgb(float hue) {
	vec3 k = mod(vec3(5.0, 3.0, 1.0) + hue * 6.0, 6.0);
	return clamp(min(k, 4.0 - k), 0.0, 1.0);
}

void vertex() {
	world_position = (MODEL_MATRIX * vec4(VERTEX, 1.0)).xyz;
	// Taken here, in world space. NORMAL in fragment() is VIEW space, so using it to choose a
	// world-space projection axis makes the choice rotate with the camera and the pattern swim
	// across the surface as you look around.
	world_normal = normalize(MODEL_NORMAL_MATRIX * NORMAL);
	vertex_color = debug_channel == 0 ? CUSTOM0 : debug_channel == 1 ? CUSTOM1
			: debug_channel == 2 ? CUSTOM2 : CUSTOM3;
}

float checker_at(vec2 cell) {
	return mod(floor(cell.x) + floor(cell.y), 2.0);
}

void fragment() {
	float checker;
	float density;
	if (checker_space == 1) {
		vec2 cell = UV * uv_scale;
		checker = checker_at(cell);
		density = fwidth(cell.x) + fwidth(cell.y);
	} else {
		// Blended triplanar rather than picking one axis. A hard pick snaps discontinuously wherever
		// the dominant axis flips, which on a displaced surface is everywhere; blending softens the
		// transition bands instead of tearing through them.
		vec3 weight = pow(abs(world_normal), vec3(4.0));
		weight /= (weight.x + weight.y + weight.z);
		vec2 cell_x = world_position.yz * world_scale;
		vec2 cell_y = world_position.xz * world_scale;
		vec2 cell_z = world_position.xy * world_scale;
		checker = checker_at(cell_x) * weight.x
				+ checker_at(cell_y) * weight.y
				+ checker_at(cell_z) * weight.z;
		density = (fwidth(cell_x.x) + fwidth(cell_x.y)) * weight.x
				+ (fwidth(cell_y.x) + fwidth(cell_y.y)) * weight.y
				+ (fwidth(cell_z.x) + fwidth(cell_z.y)) * weight.z;
	}

	vec3 albedo = mix(dark_color.rgb, light_color.rgb, checker);

	// Fade to flat grey once the cells are smaller than a pixel, so distant surfaces do not turn
	// into moire — which would otherwise read as LOD popping that is not really there.
	albedo = mix(albedo, mix(dark_color.rgb, light_color.rgb, 0.5),
			clamp(density - 0.5, 0.0, 1.0));

	// Material index is stored normalised over 16 slots in the red channel.
	float material_index = floor(vertex_color.r * 15.0 + 0.5);
	vec3 tint = hue_to_rgb(fract(material_index * 0.6180339887));
	ALBEDO = mix(albedo, albedo * tint, tint_strength);

	if (flat_shading) {
		vec3 face = normalize(cross(dFdx(VERTEX), dFdy(VERTEX)));
		NORMAL = dot(face, NORMAL) < 0.0 ? -face : face;
	}

	ROUGHNESS = roughness_value;
	METALLIC = 0.0;
}
)GODOTITE_SHADER";

// --- Bindings ---

void GodotiteLOD::_bind_methods() {
	ClassDB::bind_static_method("GodotiteLOD", D_METHOD("get_global_error_threshold"), &GodotiteLOD::get_global_error_threshold);
	ClassDB::bind_static_method("GodotiteLOD", D_METHOD("set_global_error_threshold", "value"), &GodotiteLOD::set_global_error_threshold);
	ClassDB::bind_static_method("GodotiteLOD", D_METHOD("get_global_far_shadow_proxy_error"), &GodotiteLOD::get_global_far_shadow_proxy_error);
	ClassDB::bind_static_method("GodotiteLOD", D_METHOD("set_global_far_shadow_proxy_error", "value"), &GodotiteLOD::set_global_far_shadow_proxy_error);
	ClassDB::bind_static_method("GodotiteLOD", D_METHOD("estimate_far_cache_texel_size", "light", "camera", "atlas_size"), &GodotiteLOD::estimate_far_cache_texel_size, DEFVAL(0));
	ClassDB::bind_method(D_METHOD("set_far_shadow_proxy", "enabled"), &GodotiteLOD::set_far_shadow_proxy);
	ClassDB::bind_method(D_METHOD("is_far_shadow_proxy"), &GodotiteLOD::is_far_shadow_proxy);
	ClassDB::bind_method(D_METHOD("set_far_shadow_proxy_error", "value"), &GodotiteLOD::set_far_shadow_proxy_error);
	ClassDB::bind_method(D_METHOD("get_far_shadow_proxy_error"), &GodotiteLOD::get_far_shadow_proxy_error);
	ClassDB::bind_method(D_METHOD("effective_far_shadow_proxy_error"), &GodotiteLOD::effective_far_shadow_proxy_error);
	ClassDB::bind_method(D_METHOD("get_far_shadow_proxy_clusters"), &GodotiteLOD::get_far_shadow_proxy_clusters);
	ClassDB::bind_method(D_METHOD("get_far_shadow_proxy_triangles"), &GodotiteLOD::get_far_shadow_proxy_triangles);
	ClassDB::bind_static_method("GodotiteLOD", D_METHOD("resolve_dag_reference", "file", "fallback_path"), &GodotiteLOD::resolve_dag_reference);

	ClassDB::bind_static_method("GodotiteLOD", D_METHOD("create_cluster_debug_material"), &GodotiteLOD::create_cluster_debug_material);
	ClassDB::bind_static_method("GodotiteLOD", D_METHOD("create_graybox_checker_material"), &GodotiteLOD::create_graybox_checker_material);

	ClassDB::bind_method(D_METHOD("set_dag", "dag"), &GodotiteLOD::set_dag);
	ClassDB::bind_method(D_METHOD("get_dag"), &GodotiteLOD::get_dag);
	ClassDB::bind_method(D_METHOD("set_dag_file_path", "path"), &GodotiteLOD::set_dag_file_path);
	ClassDB::bind_method(D_METHOD("get_dag_file_path"), &GodotiteLOD::get_dag_file_path);
	ClassDB::bind_method(D_METHOD("set_dag_file", "file"), &GodotiteLOD::set_dag_file);
	ClassDB::bind_method(D_METHOD("get_dag_file"), &GodotiteLOD::get_dag_file);
	ClassDB::bind_method(D_METHOD("set_error_threshold", "value"), &GodotiteLOD::set_error_threshold);
	ClassDB::bind_method(D_METHOD("get_error_threshold"), &GodotiteLOD::get_error_threshold);
	ClassDB::bind_method(D_METHOD("set_auto_update", "enabled"), &GodotiteLOD::set_auto_update);
	ClassDB::bind_method(D_METHOD("is_auto_update"), &GodotiteLOD::is_auto_update);
	ClassDB::bind_method(D_METHOD("set_incremental_selection", "enabled"), &GodotiteLOD::set_incremental_selection);
	ClassDB::bind_method(D_METHOD("is_incremental_selection"), &GodotiteLOD::is_incremental_selection);
	ClassDB::bind_method(D_METHOD("set_draw_call_budget", "value"), &GodotiteLOD::set_draw_call_budget);
	ClassDB::bind_method(D_METHOD("get_draw_call_budget"), &GodotiteLOD::get_draw_call_budget);
	ClassDB::bind_method(D_METHOD("set_editor_preview", "enabled"), &GodotiteLOD::set_editor_preview);
	ClassDB::bind_method(D_METHOD("is_editor_preview"), &GodotiteLOD::is_editor_preview);
	ClassDB::bind_method(D_METHOD("set_layers", "layers"), &GodotiteLOD::set_layers);
	ClassDB::bind_method(D_METHOD("get_layers"), &GodotiteLOD::get_layers);
	ClassDB::bind_method(D_METHOD("set_materials", "materials"), &GodotiteLOD::set_materials);
	ClassDB::bind_method(D_METHOD("get_materials"), &GodotiteLOD::get_materials);
	ClassDB::bind_method(D_METHOD("set_material", "material"), &GodotiteLOD::set_material);
	ClassDB::bind_method(D_METHOD("get_material"), &GodotiteLOD::get_material);

	ClassDB::bind_method(D_METHOD("set_color_mode", "mode"), &GodotiteLOD::set_color_mode);
	ClassDB::bind_method(D_METHOD("get_color_mode"), &GodotiteLOD::get_color_mode);
	ClassDB::bind_method(D_METHOD("set_color_saturation", "saturation"), &GodotiteLOD::set_color_saturation);
	ClassDB::bind_method(D_METHOD("get_color_saturation"), &GodotiteLOD::get_color_saturation);
	ClassDB::bind_method(D_METHOD("set_color_value", "value"), &GodotiteLOD::set_color_value);
	ClassDB::bind_method(D_METHOD("get_color_value"), &GodotiteLOD::get_color_value);
	ClassDB::bind_method(D_METHOD("set_debug_view", "view"), &GodotiteLOD::set_debug_view);
	ClassDB::bind_method(D_METHOD("get_debug_view"), &GodotiteLOD::get_debug_view);
	ClassDB::bind_method(D_METHOD("set_debug_level", "level"), &GodotiteLOD::set_debug_level);
	ClassDB::bind_method(D_METHOD("get_debug_level"), &GodotiteLOD::get_debug_level);
	ClassDB::bind_method(D_METHOD("set_debug_view_point", "point"), &GodotiteLOD::set_debug_view_point);
	ClassDB::bind_method(D_METHOD("get_debug_view_point"), &GodotiteLOD::get_debug_view_point);
	ClassDB::bind_method(D_METHOD("get_apply_debug_view_action"), &GodotiteLOD::get_apply_debug_view_action);
	ClassDB::bind_method(D_METHOD("get_validate_action"), &GodotiteLOD::get_validate_action);
	ClassDB::bind_method(D_METHOD("get_measure_action"), &GodotiteLOD::get_measure_action);
	ClassDB::bind_method(D_METHOD("apply_debug_view"), &GodotiteLOD::apply_debug_view);
	ClassDB::bind_method(D_METHOD("validate_dag"), &GodotiteLOD::validate_dag);
	ClassDB::bind_method(D_METHOD("is_tool_running"), &GodotiteLOD::is_tool_running);
	ClassDB::bind_method(D_METHOD("measure_error"), &GodotiteLOD::measure_error);
	ClassDB::bind_method(D_METHOD("apply_cluster_colors"), &GodotiteLOD::apply_cluster_colors);
	ClassDB::bind_method(D_METHOD("debug_view_summary"), &GodotiteLOD::debug_view_summary);

	ClassDB::bind_method(D_METHOD("get_drawn_clusters"), &GodotiteLOD::get_drawn_clusters);
	ClassDB::bind_method(D_METHOD("get_drawn_surfaces"), &GodotiteLOD::get_drawn_surfaces);
	ClassDB::bind_method(D_METHOD("get_drawn_triangles"), &GodotiteLOD::get_drawn_triangles);
	ClassDB::bind_method(D_METHOD("get_last_visited"), &GodotiteLOD::get_last_visited);
	ClassDB::bind_method(D_METHOD("get_last_select_usec"), &GodotiteLOD::get_last_select_usec);

	ClassDB::bind_method(D_METHOD("effective_error_threshold"), &GodotiteLOD::effective_error_threshold);
	ClassDB::bind_method(D_METHOD("resolved_dag_path"), &GodotiteLOD::resolved_dag_path);
	ClassDB::bind_method(D_METHOD("is_dag_missing"), &GodotiteLOD::is_dag_missing);
	ClassDB::bind_method(D_METHOD("missing_dag_message"), &GodotiteLOD::missing_dag_message);
	ClassDB::bind_method(D_METHOD("refresh_rendering"), &GodotiteLOD::refresh_rendering);
	ClassDB::bind_method(D_METHOD("clear_rendering"), &GodotiteLOD::clear_rendering);
	ClassDB::bind_method(D_METHOD("is_drawn_state_ready"), &GodotiteLOD::is_drawn_state_ready);
	ClassDB::bind_method(D_METHOD("cluster_is_renderable", "index"), &GodotiteLOD::cluster_is_renderable);
	ClassDB::bind_method(D_METHOD("cluster_mesh", "index"), &GodotiteLOD::cluster_mesh);
	ClassDB::bind_method(D_METHOD("apply_material"), &GodotiteLOD::apply_material);
	ClassDB::bind_method(D_METHOD("projected_error", "index", "view_point"), &GodotiteLOD::projected_error);
	ClassDB::bind_method(D_METHOD("projected_parent_error", "index", "view_point"), &GodotiteLOD::projected_parent_error);
	ClassDB::bind_method(D_METHOD("select_cut", "view_point", "error_scale"), &GodotiteLOD::select_cut, DEFVAL(1.0));
	ClassDB::bind_method(D_METHOD("select_cut_incremental", "view_point", "error_scale"), &GodotiteLOD::select_cut_incremental, DEFVAL(1.0));
	ClassDB::bind_method(D_METHOD("select_cut_flat", "view_point", "error_scale"), &GodotiteLOD::select_cut_flat, DEFVAL(1.0));
	ClassDB::bind_method(D_METHOD("select_cut_for_camera", "camera"), &GodotiteLOD::select_cut_for_camera);
	ClassDB::bind_method(D_METHOD("screen_error_scale", "camera"), &GodotiteLOD::screen_error_scale);
	ClassDB::bind_method(D_METHOD("get_active_camera"), &GodotiteLOD::get_active_camera);
	ClassDB::bind_method(D_METHOD("full_detail_triangles"), &GodotiteLOD::full_detail_triangles);
	ClassDB::bind_method(D_METHOD("is_drawn", "index"), &GodotiteLOD::is_drawn);

	ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "dag", PROPERTY_HINT_RESOURCE_TYPE, "GodotiteDAG"), "set_dag", "get_dag");
	ADD_PROPERTY(PropertyInfo(Variant::STRING, "dag_file_path", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_STORAGE), "set_dag_file_path", "get_dag_file_path");
	ADD_PROPERTY(PropertyInfo(Variant::STRING, "dag_file", PROPERTY_HINT_FILE, "*.res"), "set_dag_file", "get_dag_file");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "error_threshold", PROPERTY_HINT_RANGE, "0,100,0.1,or_greater"), "set_error_threshold", "get_error_threshold");

	ADD_GROUP("Selection", "");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "auto_update"), "set_auto_update", "is_auto_update");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "incremental_selection"), "set_incremental_selection", "is_incremental_selection");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "draw_call_budget"), "set_draw_call_budget", "get_draw_call_budget");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "editor_preview"), "set_editor_preview", "is_editor_preview");

	ADD_GROUP("Rendering", "");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "layers", PROPERTY_HINT_LAYERS_3D_RENDER), "set_layers", "get_layers");
	ADD_PROPERTY(PropertyInfo(Variant::ARRAY, "materials", PROPERTY_HINT_ARRAY_TYPE, "Material"), "set_materials", "get_materials");
	ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "material", PROPERTY_HINT_RESOURCE_TYPE, "Material"), "set_material", "get_material");

	ADD_GROUP("Far Shadow Cache", "far_shadow_");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "far_shadow_proxy"), "set_far_shadow_proxy", "is_far_shadow_proxy");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "far_shadow_proxy_error", PROPERTY_HINT_RANGE, "0,100,0.01,or_greater,suffix:m"), "set_far_shadow_proxy_error", "get_far_shadow_proxy_error");

	ADD_GROUP("Debug", "");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "color_mode", PROPERTY_HINT_ENUM, "None,Cluster,Level,Error"), "set_color_mode", "get_color_mode");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "color_saturation"), "set_color_saturation", "get_color_saturation");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "color_value"), "set_color_value", "get_color_value");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "debug_view", PROPERTY_HINT_ENUM, "Cut,Level,All"), "set_debug_view", "get_debug_view");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "debug_level"), "set_debug_level", "get_debug_level");
	ADD_PROPERTY(PropertyInfo(Variant::VECTOR3, "debug_view_point"), "set_debug_view_point", "get_debug_view_point");
#ifdef TOOLS_ENABLED
	ADD_PROPERTY(PropertyInfo(Variant::CALLABLE, "apply_debug_view_action", PROPERTY_HINT_TOOL_BUTTON, "Apply Debug View", PROPERTY_USAGE_EDITOR), "", "get_apply_debug_view_action");
	ADD_PROPERTY(PropertyInfo(Variant::CALLABLE, "validate_action", PROPERTY_HINT_TOOL_BUTTON, "Validate DAG", PROPERTY_USAGE_EDITOR), "", "get_validate_action");
	ADD_PROPERTY(PropertyInfo(Variant::CALLABLE, "measure_action", PROPERTY_HINT_TOOL_BUTTON, "Measure Error", PROPERTY_USAGE_EDITOR), "", "get_measure_action");
#endif // TOOLS_ENABLED
	ADD_GROUP("", "");

	BIND_ENUM_CONSTANT(COLOR_MODE_NONE);
	BIND_ENUM_CONSTANT(COLOR_MODE_CLUSTER);
	BIND_ENUM_CONSTANT(COLOR_MODE_LEVEL);
	BIND_ENUM_CONSTANT(COLOR_MODE_ERROR);
	BIND_ENUM_CONSTANT(DEBUG_VIEW_CUT);
	BIND_ENUM_CONSTANT(DEBUG_VIEW_LEVEL);
	BIND_ENUM_CONSTANT(DEBUG_VIEW_ALL);

	// Read-only stats of the last selection.
	ADD_PROPERTY(PropertyInfo(Variant::INT, "drawn_clusters", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_NONE), "", "get_drawn_clusters");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "drawn_surfaces", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_NONE), "", "get_drawn_surfaces");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "drawn_triangles", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_NONE), "", "get_drawn_triangles");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "last_visited", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_NONE), "", "get_last_visited");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "last_select_usec", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_NONE), "", "get_last_select_usec");
}

void GodotiteLOD::register_project_settings() {
	GLOBAL_DEF(PropertyInfo(Variant::FLOAT, ERROR_THRESHOLD_SETTING, PROPERTY_HINT_RANGE, "0,100,0.1,or_greater"), DEFAULT_ERROR_THRESHOLD);
	GLOBAL_DEF(PropertyInfo(Variant::FLOAT, FAR_SHADOW_PROXY_ERROR_SETTING, PROPERTY_HINT_RANGE, "0,100,0.01,or_greater,suffix:m"), DEFAULT_FAR_SHADOW_PROXY_ERROR);
}

GodotiteLOD::GodotiteLOD() {
	set_process_internal(true);
}

GodotiteLOD::~GodotiteLOD() {
	if (_validator != nullptr) {
		memdelete(_validator);
	}
	if (_measure != nullptr) {
		memdelete(_measure);
	}
}

// A DAG with its own file is saved as dag_file alone.
void GodotiteLOD::_validate_property(PropertyInfo &p_property) const {
	if (p_property.name == "dag" && !dag_file.is_empty()) {
		p_property.usage &= ~PROPERTY_USAGE_STORAGE;
	}
}

// --- Properties ---

void GodotiteLOD::set_dag(const Ref<GodotiteDAG> &p_dag) {
	dag = p_dag;
	// A DAG with its own file is referred to by dag_file, so the scene does not depend on the file
	// existing: missing, the node warns instead of the scene failing to load.
	if (dag.is_valid() && dag->get_path().begins_with("res://") && !dag->get_path().contains("::")) {
		String path = dag->get_path();
		ResourceUID::ID uid = ResourceLoader::get_resource_uid(path);
		dag_file_path = path;
		set_dag_file(uid != ResourceUID::INVALID_ID ? ResourceUID::get_singleton()->id_to_text(uid) : path);
	} else if (dag.is_valid()) {
		dag_file_path = "";
		set_dag_file("");
	}
	update_configuration_warnings();
}

void GodotiteLOD::set_dag_file(const String &p_file) {
	dag_file = p_file;
	_load_dag_file();
	update_configuration_warnings();
}

void GodotiteLOD::set_layers(uint32_t p_layers) {
	layers = p_layers;
	_apply_layers();
}

void GodotiteLOD::set_materials(const TypedArray<Material> &p_materials) {
	materials = p_materials;
	apply_material();
}

void GodotiteLOD::set_material(const Ref<Material> &p_material) {
	material = p_material;
	apply_material();
	// A newly assigned debug material has none of its uniforms set yet, so without this the cluster
	// view came up with the shader's own defaults (max_level and max_error_fraction at 1.0, which makes
	// the LEVEL and ERROR views wrong) and stayed that way until something else happened to change
	// color_mode. Assigning a material re-establishes the debug state.
	apply_cluster_colors();
}

void GodotiteLOD::set_color_mode(ColorMode p_mode) {
	color_mode = p_mode;
	apply_cluster_colors();
}

// --- Error threshold ---

// The error threshold every node without its own uses: the project setting, or the value given to
// set_global_error_threshold().
double GodotiteLOD::get_global_error_threshold() {
	if (!Math::is_nan(_global_error_threshold)) {
		return _global_error_threshold;
	}
	ProjectSettings *settings = ProjectSettings::get_singleton();
	if (!settings) {
		return DEFAULT_ERROR_THRESHOLD;
	}
	return settings->get_setting(ERROR_THRESHOLD_SETTING, DEFAULT_ERROR_THRESHOLD);
}

// Sets the error threshold of every node without its own, for this run only (the project setting is
// left alone). Takes effect on the next selection.
void GodotiteLOD::set_global_error_threshold(double p_value) {
	_global_error_threshold = p_value;
}

double GodotiteLOD::effective_error_threshold() const {
	return error_threshold > 0.0 ? error_threshold : get_global_error_threshold();
}

PackedStringArray GodotiteLOD::get_configuration_warnings() const {
	PackedStringArray warnings = Node3D::get_configuration_warnings();
	if (dag.is_null() && !dag_file.is_empty()) {
		warnings.push_back(missing_dag_message());
	} else if (dag.is_null()) {
		warnings.push_back("No DAG to draw. Build one with a GodotiteBuilder (Regenerate), or import a mesh with Build Lod ticked in the Import dock.");
	} else if (!dag->format_problem().is_empty()) {
		warnings.push_back("The DAG cannot be drawn. " + dag->format_problem());
	}
	return warnings;
}

// --- DAG file ---

// The path dag_file refers to: the file its UID names, or the last path it was found at when the UID
// is unknown. Empty when there is no file reference.
String GodotiteLOD::resolved_dag_path() const {
	return resolve_dag_reference(dag_file, dag_file_path);
}

String GodotiteLOD::resolve_dag_reference(const String &p_file, const String &p_fallback_path) {
	if (p_file.begins_with("uid://")) {
		ResourceUID *uids = ResourceUID::get_singleton();
		ResourceUID::ID id = uids->text_to_id(p_file);
		if (id != ResourceUID::INVALID_ID && uids->has_id(id)) {
			return uids->get_id_path(id);
		}
		return p_fallback_path;
	}
	return p_file;
}

bool GodotiteLOD::is_dag_missing() const {
	return !dag_file.is_empty() && !ResourceLoader::exists(resolved_dag_path());
}

String GodotiteLOD::missing_dag_message() const {
	return vformat("DAG file missing (%s). Press Regenerate on the GodotiteBuilder that makes it, or run Project > Tools > Godotite: Rebuild Missing DAGs.", resolved_dag_path());
}

// Loads the file dag_file refers to, unless it is the DAG already held. A missing file leaves the
// DAG unset, and the configuration warning says so.
void GodotiteLOD::_load_dag_file() {
	if (dag_file.is_empty()) {
		return;
	}
	String path = resolved_dag_path();
	if (dag.is_valid() && dag->get_path() == path) {
		return;
	}
	if (path.is_empty() || !ResourceLoader::exists(path)) {
		return;
	}
	Ref<GodotiteDAG> loaded = ResourceLoader::load(path);
	set_dag(loaded);
}

// --- Lifecycle ---

void GodotiteLOD::_notification(int p_what) {
	switch (p_what) {
		case NOTIFICATION_READY: {
			if (dag.is_null() && !dag_file.is_empty()) {
				WARN_PRINT(vformat("Godotite: %s: %s", get_name(), missing_dag_message()));
			}
			refresh_rendering();
			apply_material();
			apply_cluster_colors();
		} break;

		case NOTIFICATION_INTERNAL_PROCESS: {
			_process_tick();
		} break;

		case NOTIFICATION_TRANSFORM_CHANGED: {
			RenderingServer *rs = RenderingServer::get_singleton();
			if (rs && !_instances.is_empty()) {
				Transform3D xform = get_global_transform();
				for (uint32_t i = 0; i < _instances.size(); i++) {
					if (_instances[i].is_valid()) {
						rs->instance_set_transform(_instances[i], xform);
					}
				}
				for (uint32_t i = 0; i < _proxy_instances.size(); i++) {
					rs->instance_set_transform(_proxy_instances[i], xform);
				}
			}
		} break;

		case NOTIFICATION_VISIBILITY_CHANGED: {
			// Hiding the GodotiteLOD node hid its children automatically. Server instances have no
			// such parent, so the tree's answer has to be folded into each one by hand.
			_tree_visible = is_visible_in_tree();
			RenderingServer *rs = RenderingServer::get_singleton();
			if (rs) {
				for (uint32_t i = 0; i < _instances.size(); i++) {
					if (_instances[i].is_valid()) {
						rs->instance_set_visible(_instances[i], _tree_visible && i < _visible.size() && _visible[i] != 0);
					}
				}
				for (uint32_t i = 0; i < _proxy_instances.size(); i++) {
					rs->instance_set_visible(_proxy_instances[i], _tree_visible);
				}
			}
		} break;

		case NOTIFICATION_EXIT_TREE: {
			// Detach from the scenario rather than free: leaving them attached would keep drawing
			// clusters for a node that is no longer in the scene.
			RenderingServer *rs = RenderingServer::get_singleton();
			if (rs) {
				for (uint32_t i = 0; i < _instances.size(); i++) {
					if (_instances[i].is_valid()) {
						rs->instance_set_scenario(_instances[i], RID());
					}
				}
				for (uint32_t i = 0; i < _proxy_instances.size(); i++) {
					rs->instance_set_scenario(_proxy_instances[i], RID());
				}
			}
		} break;

		case NOTIFICATION_ENTER_TREE: {
			if (_instances.is_empty()) {
				break;
			}
			Ref<World3D> world = get_world_3d();
			RenderingServer *rs = RenderingServer::get_singleton();
			if (world.is_valid() && rs) {
				Transform3D xform = get_global_transform();
				for (uint32_t i = 0; i < _instances.size(); i++) {
					if (_instances[i].is_valid()) {
						rs->instance_set_scenario(_instances[i], world->get_scenario());
						// The node may have moved while it was out of the tree.
						rs->instance_set_transform(_instances[i], xform);
					}
				}
				for (uint32_t i = 0; i < _proxy_instances.size(); i++) {
					rs->instance_set_scenario(_proxy_instances[i], world->get_scenario());
					rs->instance_set_transform(_proxy_instances[i], xform);
				}
			}
		} break;

		case NOTIFICATION_PREDELETE: {
			_free_instances();
		} break;
	}
}

void GodotiteLOD::_process_tick() {
	// The global proxy error may have changed since the proxy was built.
	_update_far_shadow_proxy_if_needed();
	// A running tool selects cuts of its own: nothing else may change the cut under it. It gets one
	// bounded chunk of work per frame.
	if (_tool_running) {
		_tool_step();
		return;
	}
	if (!auto_update) {
		return;
	}
	if (Engine::get_singleton()->is_editor_hint()) {
		_update_editor_preview();
		return;
	}
	Camera3D *camera = get_active_camera();
	if (camera != nullptr) {
		select_cut_for_camera(camera);
	}
}

// Re-select the cut as the editor viewport camera moves.
//
// Without this the editor holds whichever cut was chosen when the scene loaded, forever, which
// reads as broken geometry when flying in. Throttled on two conditions, because this runs on every
// editor frame for every GodotiteLOD: a still camera does no work at all, and a moving one re-cuts
// at EDITOR_PREVIEW_HZ rather than at the editor's frame rate.
void GodotiteLOD::_update_editor_preview() {
	// Any debug view other than CUT is a deliberate choice to look at something else, and silently
	// overwriting it a few times a second would make those views unusable.
	if (!editor_preview || debug_view != DEBUG_VIEW_CUT || _tool_running) {
		return;
	}
	if (dag.is_null() || !dag->is_valid() || !is_drawn_state_ready()) {
		return;
	}
	Camera3D *camera = get_active_camera();
	if (camera == nullptr) {
		return;
	}
	Transform3D camera_transform = camera->get_global_transform();
	if (camera_transform.is_equal_approx(_editor_camera)) {
		return;
	}
	uint64_t now = OS::get_singleton()->get_ticks_usec();
	if (now < _editor_next_usec) {
		return;
	}
	_editor_camera = camera_transform;
	_editor_next_usec = now + 1000000 / EDITOR_PREVIEW_HZ;
	select_cut_for_camera(camera);
}

// Bind to the DAG and bring rendering up. Public because the builder assigns `dag` AFTER adding
// this node to the tree: _ready() has already run by then, against a null DAG. Safe to call
// repeatedly: adoption frees whatever it allocated last time.
void GodotiteLOD::refresh_rendering() {
	// An unreadable format draws nothing (is_valid() is false), so say why rather than stay blank.
	if (dag.is_valid() && !dag->format_problem().is_empty()) {
		ERR_PRINT(vformat("Godotite: %s cannot draw its DAG. %s", get_name(), dag->format_problem()));
	}
	_bind_dag();
	_adopt_rendering_server();

	// Pick a cut immediately in the editor, or nothing is drawn there at all: every server instance
	// starts hidden, and _process() only re-cuts when the viewport camera moves.
	if (Engine::get_singleton()->is_editor_hint() && dag.is_valid() && dag->is_valid()) {
		Camera3D *camera = get_active_camera();
		if (camera != nullptr) {
			select_cut(camera->get_global_transform().origin, screen_error_scale(camera));
		} else {
			select_cut(debug_view_point);
		}
	}
}

// Forget the drawn DAG before a new one is set: frees its server instances. The builder calls it
// before it publishes a new DAG to this node.
void GodotiteLOD::clear_rendering() {
	_free_instances();
}

void GodotiteLOD::_free_instances() {
	_free_far_shadow_proxy();
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs) {
		for (uint32_t i = 0; i < _instances.size(); i++) {
			if (_instances[i].is_valid()) {
				rs->free_rid(_instances[i]);
			}
		}
	}
	_instances.clear();
	_meshes.clear();
}

void GodotiteLOD::_apply_layers() {
	RenderingServer *rs = RenderingServer::get_singleton();
	if (!rs) {
		return;
	}
	for (uint32_t i = 0; i < _instances.size(); i++) {
		if (_instances[i].is_valid()) {
			rs->instance_set_layer_mask(_instances[i], layers);
		}
	}
	for (uint32_t i = 0; i < _proxy_instances.size(); i++) {
		rs->instance_set_layer_mask(_proxy_instances[i], layers);
	}
}

// Whether binding has produced a usable visibility model. A cut cannot be selected before this is
// true: the visibility array is sized by binding.
bool GodotiteLOD::is_drawn_state_ready() const {
	return dag.is_valid() && dag->is_valid() && (int)_visible.size() == dag->cluster_count;
}

// Selection also needs the DAG's arrays to be consistent, which is checked when it is bound.
bool GodotiteLOD::_selectable() const {
	return is_drawn_state_ready();
}

// Bind to the DAG: size the visibility model and derive the parent map. A DAG whose child structure
// is corrupt is refused (nothing is drawn) rather than indexed out of bounds.
void GodotiteLOD::_bind_dag() {
	_drawn.clear();
	_drawn_valid = false;
	_full_detail_triangles = -1;
	_visible.clear();
	_parent_offsets.clear();
	_parent_list.clear();
	_slack.clear();
	_slack_floor = 0.0;
	_pending_travel = 0.0;
	_cut_order.clear();
	_cut_pos.clear();
	_cut_snapshot.clear();
	_visit_stamp.clear();
	_visit_generation = 0;
	if (dag.is_null() || !dag->is_valid()) {
		return;
	}
	if (!dag->has_valid_child_structure()) {
		ERR_PRINT(vformat("Godotite: %s: the DAG's arrays are inconsistent (sizes or child indices out of range); it will not be drawn.", get_name()));
		return;
	}
	const int count = dag->cluster_count;
	_visible.resize(count);
	_cut_pos.resize(count);
	_visit_stamp.resize(count);
	for (int i = 0; i < count; i++) {
		_visible[i] = 0;
		_cut_pos[i] = -1;
		_visit_stamp[i] = 0;
	}
	_build_parent_map();
}

// Reverse of children_of(): for each cluster, the clusters of the group it was folded into, as CSR
// arrays. O(edges). Within a cluster the parents come in ascending index order, which is the order
// the GDScript appended them in.
void GodotiteLOD::_build_parent_map() {
	const GodotiteDAG *d = dag.ptr();
	const int count = d->cluster_count;
	_parent_offsets.resize(count + 1);
	for (int i = 0; i <= count; i++) {
		_parent_offsets[i] = 0;
	}
	for (int parent = 0; parent < count; parent++) {
		const int32_t *children = d->child_ptr(parent);
		const int n = d->get_child_count(parent);
		for (int k = 0; k < n; k++) {
			_parent_offsets[children[k] + 1]++;
		}
	}
	for (int i = 0; i < count; i++) {
		_parent_offsets[i + 1] += _parent_offsets[i];
	}
	_parent_list.resize(_parent_offsets[count]);
	LocalVector<int32_t> cursor;
	cursor.resize(count);
	for (int i = 0; i < count; i++) {
		cursor[i] = _parent_offsets[i];
	}
	for (int parent = 0; parent < count; parent++) {
		const int32_t *children = d->child_ptr(parent);
		const int n = d->get_child_count(parent);
		for (int k = 0; k < n; k++) {
			_parent_list[cursor[children[k]]++] = parent;
		}
	}
}

// Move every cluster mesh onto the RenderingServer. Driven by the DAG alone. Cluster nodes never
// carried a transform of their own, so every instance sits at this node's global transform.
void GodotiteLOD::_adopt_rendering_server() {
	Ref<World3D> world = get_world_3d();
	if (world.is_null() || dag.is_null() || !dag->is_valid()) {
		return;
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	ERR_FAIL_NULL(rs);

	_free_instances();
	const int count = dag->cluster_count;
	_instances.resize(count);
	_meshes.resize(count);
	const Transform3D xform = get_global_transform();

	for (int index = 0; index < count; index++) {
		Ref<Mesh> mesh = cluster_mesh(index);
		if (mesh.is_null()) {
			_instances[index] = RID();
			continue;
		}
		// Keeps the ArrayMesh alive for as long as its instance uses it.
		_meshes[index] = mesh;
		RID instance = rs->instance_create();
		rs->instance_set_base(instance, mesh->get_rid());
		rs->instance_set_scenario(instance, world->get_scenario());
		rs->instance_set_transform(instance, xform);
		rs->instance_set_visible(instance, index < (int)_visible.size() && _visible[index] != 0);
		rs->instance_set_layer_mask(instance, layers);
		_instances[index] = instance;
	}

	// A Node3D child tracked this node's transform for free. Server instances do not, so ask to be
	// told when it moves.
	set_notify_transform(true);
	_tree_visible = is_visible_in_tree();
	_rebuild_far_shadow_proxy();
}

// The one place cluster visibility changes.
void GodotiteLOD::_set_cluster_visible(int p_index, bool p_value) {
	_visible[p_index] = p_value ? 1 : 0;
	if (p_index < (int)_instances.size() && _instances[p_index].is_valid()) {
		RenderingServer::get_singleton()->instance_set_visible(_instances[p_index], p_value && _tree_visible);
	}
}

void GodotiteLOD::_hide_all() {
	for (uint32_t i = 0; i < _visible.size(); i++) {
		_set_cluster_visible(i, false);
	}
}

void GodotiteLOD::_set_all_visible(bool p_value) {
	for (uint32_t i = 0; i < _visible.size(); i++) {
		_set_cluster_visible(i, p_value);
	}
	_drawn_valid = false;
}

void GodotiteLOD::_show_level(int p_level) {
	_drawn_valid = false;
	for (int index = 0; index < dag->cluster_count; index++) {
		if (dag->levels[index] == p_level) {
			_set_cluster_visible(index, true);
		}
	}
}

// Whether anything is bound to draw a cluster. A cluster can have geometry (cluster_mesh) and still
// not be drawable.
bool GodotiteLOD::cluster_is_renderable(int p_index) const {
	return p_index >= 0 && p_index < (int)_instances.size() && _instances[p_index].is_valid();
}

// The mesh drawn for a cluster. The DAG owns the geometry, so it answers first.
Ref<Mesh> GodotiteLOD::cluster_mesh(int p_index) const {
	if (dag.is_valid() && p_index >= 0 && p_index < dag->meshes.size()) {
		Ref<Mesh> mesh = Ref<Mesh>(dag->meshes[p_index]);
		if (mesh.is_valid()) {
			return mesh;
		}
	}
	if (p_index >= 0 && p_index < (int)_meshes.size()) {
		return _meshes[p_index];
	}
	return Ref<Mesh>();
}

// Gives every cluster surface its material: Material if set, otherwise its entry in Materials.
// Called when either property is set; call it after changing a material inside Materials.
void GodotiteLOD::apply_material() {
	if (dag.is_null()) {
		return;
	}
	const int visible_count = (int)_visible.size();
	for (int index = 0; index < visible_count; index++) {
		if (index < (int)_instances.size() && _instances[index].is_valid()) {
			_apply_instance_material(_instances[index], index);
		}
	}
	// The proxy draws the same meshes, so it gets the same materials: a shader that moves vertices
	// must move them in the kept shadow split too.
	for (uint32_t i = 0; i < _proxy_instances.size(); i++) {
		_apply_instance_material(_proxy_instances[i], _proxy_clusters[i]);
	}
	apply_cluster_colors();
}

void GodotiteLOD::_apply_instance_material(RID p_instance, int p_index) {
	RenderingServer *rs = RenderingServer::get_singleton();
	if (!rs || dag.is_null()) {
		return;
	}
	// An override wins over everything, which is what makes debug materials work unchanged.
	rs->instance_geometry_set_material_override(p_instance, material.is_valid() ? material->get_rid() : RID());
	if (material.is_valid()) {
		return;
	}

	// Otherwise bind the real material to each surface by its source material index. The DAG is
	// the authority on surface count.
	int surface_count = 0;
	const int32_t *surface_materials = dag->surface_materials_ptr(p_index, surface_count);
	for (int surface = 0; surface < surface_count; surface++) {
		int source_index = surface_materials[surface];
		Ref<Material> surface_material;
		if (source_index >= 0 && source_index < materials.size()) {
			surface_material = Ref<Material>(materials[source_index]);
		}
		rs->instance_set_surface_override_material(p_instance, surface, surface_material.is_valid() ? surface_material->get_rid() : RID());
	}
}

// --- Far shadow proxy ---

void GodotiteLOD::set_far_shadow_proxy(bool p_value) {
	if (far_shadow_proxy == p_value) {
		return;
	}
	far_shadow_proxy = p_value;
	_rebuild_far_shadow_proxy();
}

void GodotiteLOD::set_far_shadow_proxy_error(double p_value) {
	far_shadow_proxy_error = MAX(p_value, 0.0);
	_update_far_shadow_proxy_if_needed();
}

// The proxy error of every node without its own: the project setting, or the value given to
// set_global_far_shadow_proxy_error().
double GodotiteLOD::get_global_far_shadow_proxy_error() {
	if (!Math::is_nan(_global_far_shadow_proxy_error)) {
		return _global_far_shadow_proxy_error;
	}
	ProjectSettings *settings = ProjectSettings::get_singleton();
	if (!settings) {
		return DEFAULT_FAR_SHADOW_PROXY_ERROR;
	}
	return settings->get_setting(FAR_SHADOW_PROXY_ERROR_SETTING, DEFAULT_FAR_SHADOW_PROXY_ERROR);
}

// Sets the proxy error of every node without its own, for this run only. Nodes rebuild their
// proxies on their next frame.
void GodotiteLOD::set_global_far_shadow_proxy_error(double p_value) {
	_global_far_shadow_proxy_error = MAX(p_value, 0.0);
}

double GodotiteLOD::effective_far_shadow_proxy_error() const {
	return far_shadow_proxy_error > 0.0 ? far_shadow_proxy_error : get_global_far_shadow_proxy_error();
}

// Texel size in metres of the split `p_light` keeps in its far shadow cache, as seen from `p_camera`.
// An estimate of what the engine fits (it may keep a radius up to a quarter larger to hold the texel
// grid still), meant as the proxy error: geometric error below one texel cannot show in the split.
// `p_atlas_size` 0 reads the project's directional shadow atlas size.
double GodotiteLOD::estimate_far_cache_texel_size(DirectionalLight3D *p_light, Camera3D *p_camera, int p_atlas_size) {
	ERR_FAIL_NULL_V(p_light, 0.0);
	int atlas_size = p_atlas_size;
	if (atlas_size <= 0) {
		atlas_size = GLOBAL_GET("rendering/lights_and_shadows/directional_shadow/size");
	}
	// Two and four splits both give each split half the atlas side; the kept split is never scaled
	// down by the near resolution scale.
	const double split_size = MAX(p_light->get_shadow_mode() == DirectionalLight3D::SHADOW_ORTHOGONAL ? atlas_size : atlas_size / 2, 4);
	double distance = p_light->get_param(Light3D::PARAM_SHADOW_MAX_DISTANCE);
	double half_height = 0.0;
	double half_width = 0.0;
	if (p_camera != nullptr) {
		distance = MIN(distance, (double)p_camera->get_far());
		double aspect = 16.0 / 9.0;
		if (p_camera->is_inside_tree() && p_camera->get_viewport() != nullptr) {
			const Size2 size = p_camera->get_viewport()->get_visible_rect().size;
			if (size.y > 0.0) {
				aspect = size.x / size.y;
			}
		}
		const double tan_half = Math::tan(Math::deg_to_rad((double)p_camera->get_fov()) * 0.5);
		if (p_camera->get_keep_aspect_mode() == Camera3D::KEEP_WIDTH) {
			half_width = tan_half * distance;
			half_height = half_width / aspect;
		} else {
			half_height = tan_half * distance;
			half_width = half_height * aspect;
		}
	}
	// The kept split must cover its slice of the view whichever way the camera turns, plus the margin.
	const double needed_radius = Math::sqrt(distance * distance + half_height * half_height + half_width * half_width);
	const double margin = MAX(0.0, (double)p_light->get_param(Light3D::PARAM_SHADOW_FAR_CACHE_MARGIN)) * distance;
	const double radius = (needed_radius + margin) * split_size / (split_size - 2.0);
	return radius * 2.0 / split_size;
}

void GodotiteLOD::_update_far_shadow_proxy_if_needed() {
	const bool wanted = far_shadow_proxy && !_instances.is_empty();
	if (wanted ? _proxy_built_error != effective_far_shadow_proxy_error() : _proxy_built_error >= 0.0) {
		_rebuild_far_shadow_proxy();
	}
}

void GodotiteLOD::_free_far_shadow_proxy() {
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs) {
		for (uint32_t i = 0; i < _proxy_instances.size(); i++) {
			rs->free_rid(_proxy_instances[i]);
		}
	}
	_proxy_instances.clear();
	_proxy_clusters.clear();
	_proxy_triangles = 0;
	_proxy_built_error = -1.0;
}

// The proxy is the cut of a viewer for whom every cluster's error is its error in metres: a cluster
// is in it when its own error is within the proxy error and its parent's is not. Errors grow
// monotonically up the DAG, so that is a valid cut, and it depends on nothing that moves.
void GodotiteLOD::_rebuild_far_shadow_proxy() {
	_free_far_shadow_proxy();
	RenderingServer *rs = RenderingServer::get_singleton();
	if (!rs) {
		return;
	}
	Ref<World3D> world = is_inside_tree() ? get_world_3d() : Ref<World3D>();
	const bool enabled = far_shadow_proxy && !_instances.is_empty() && world.is_valid() && dag.is_valid() && dag->has_consistent_arrays();

	// The camera's cut stays out of the kept split only while the proxy stands in for it there.
	for (uint32_t i = 0; i < _instances.size(); i++) {
		if (_instances[i].is_valid()) {
			rs->instance_geometry_set_flag(_instances[i], RSE::INSTANCE_FLAG_SKIP_FAR_SHADOW_CACHE, enabled);
		}
	}
	if (!enabled) {
		return;
	}

	const double proxy_error = effective_far_shadow_proxy_error();
	const Transform3D xform = get_global_transform();
	const float *errors = dag->errors.ptr();
	const float *parent_errors = dag->parent_errors.ptr();
	const int32_t *triangle_counts = dag->triangle_counts.ptr();
	const int count = MIN(dag->cluster_count, (int)_instances.size());
	for (int index = 0; index < count; index++) {
		if (!(errors[index] <= proxy_error && parent_errors[index] > proxy_error)) {
			continue;
		}
		if (!_instances[index].is_valid() || index >= (int)_meshes.size() || _meshes[index].is_null()) {
			continue;
		}
		RID instance = rs->instance_create();
		rs->instance_set_base(instance, _meshes[index]->get_rid());
		rs->instance_geometry_set_cast_shadows_setting(instance, RSE::SHADOW_CASTING_SETTING_SHADOWS_ONLY);
		rs->instance_geometry_set_flag(instance, RSE::INSTANCE_FLAG_FAR_SHADOW_CACHE_ONLY, true);
		rs->instance_set_scenario(instance, world->get_scenario());
		rs->instance_set_transform(instance, xform);
		rs->instance_set_layer_mask(instance, layers);
		rs->instance_set_visible(instance, _tree_visible);
		_apply_instance_material(instance, index);
		_proxy_instances.push_back(instance);
		_proxy_clusters.push_back(index);
		_proxy_triangles += index < dag->triangle_counts.size() ? triangle_counts[index] : 0;
	}
	_proxy_built_error = proxy_error;
}

// --- LOD selection ---

// Lower bound on the distance from `view_point` to geometry lying in the shell between `inner` and
// `outer` radius of `center`.
//
// Outside the shell this is the old ball test. Inside the hollow core it is `inner - distance`: a
// viewer at the centre of a planet is a full inner-radius away from its surface, where a ball bound
// reports zero and drives projected error to infinity, pinning the selector to the finest levels.
// A lower bound is the safe form: it can only overstate projected error and refine too much.
// (Computed in double, like GDScript's float.)
double GodotiteLOD::_shell_distance(const Vector3 &p_view_point, const Vector3 &p_center, double p_outer, double p_inner) const {
	double distance = p_view_point.distance_to(p_center);
	return MAX(MAX(distance - p_outer, p_inner - distance), MIN_PROJECTION_DISTANCE);
}

double GodotiteLOD::_projected_error(const GodotiteDAG *p_dag, int p_index, const Vector3 &p_view_point) const {
	double error = p_dag->errors.ptr()[p_index];
	if (Math::is_inf(error)) {
		return GODOTITE_INF;
	}
	return error / _shell_distance(p_view_point, p_dag->lod_centers.ptr()[p_index], p_dag->lod_radii.ptr()[p_index], p_dag->inner_radius_of(p_index));
}

double GodotiteLOD::_projected_parent_error(const GodotiteDAG *p_dag, int p_index, const Vector3 &p_view_point) const {
	double error = p_dag->parent_errors.ptr()[p_index];
	if (Math::is_inf(error)) {
		return GODOTITE_INF;
	}
	return error / _shell_distance(p_view_point, p_dag->parent_centers.ptr()[p_index], p_dag->parent_radii.ptr()[p_index], p_dag->parent_inner_radius_of(p_index));
}

// Projected error of the cluster itself: how wrong it looks from view_point (in this node's local
// space, because the DAG's centres and radii are local to the mesh they were built from).
double GodotiteLOD::projected_error(int p_index, const Vector3 &p_view_point) const {
	ERR_FAIL_COND_V(dag.is_null() || !dag->is_valid() || !dag->has_consistent_arrays(), 0.0);
	ERR_FAIL_INDEX_V(p_index, dag->cluster_count, 0.0);
	return _projected_error(dag.ptr(), p_index, p_view_point);
}

double GodotiteLOD::projected_parent_error(int p_index, const Vector3 &p_view_point) const {
	ERR_FAIL_COND_V(dag.is_null() || !dag->is_valid() || !dag->has_consistent_arrays(), 0.0);
	ERR_FAIL_INDEX_V(p_index, dag->cluster_count, 0.0);
	return _projected_parent_error(dag.ptr(), p_index, p_view_point);
}

// Select the cut by descending from the root and stopping as soon as a cluster is accurate enough.
//
// Cost is proportional to the size of the cut, not to the size of the DAG.
//
// Pruning at a drawn cluster is exact: a child's parent_error IS its parent's own error (same
// group, same value, same sphere), so once `proj(error) <= threshold` holds for a cluster, the
// "parent too coarse" test fails for every child, and monotonic error extends that to the subtree.
// The DAG's shared children are safe for the same reason: the two clusters a group splits into
// carry identical error and bounds, so they always decide alike, and `visited` dedupes.
//
// select_cut_flat() is the reference implementation and must always agree with this.
void GodotiteLOD::select_cut(const Vector3 &p_view_point, double p_error_scale) {
	if (!_selectable()) {
		return;
	}
	const GodotiteDAG *d = dag.ptr();
	_threshold = effective_error_threshold();

	// Clear only what was drawn last frame. Hiding all N clusters would put the O(N) cost straight
	// back in, and the cut barely changes between frames.
	if (_drawn_valid) {
		for (uint32_t i = 0; i < _drawn.size(); i++) {
			_set_cluster_visible(_drawn[i], false);
		}
	} else {
		_hide_all();
		_drawn_valid = true;
	}
	const uint64_t start_usec = OS::get_singleton()->get_ticks_usec();
	_drawn.clear();
	drawn_clusters = 0;
	drawn_surfaces = 0;
	drawn_triangles = 0;

	// Errors and bounds are in local space, so the view point has to come with them.
	const Vector3 local_view = to_local(p_view_point);

	// A full descent leaves no slack behind, so the next incremental pass has to do real work rather
	// than trust a floor left over from a different cut. The per-cluster slack values are stale too
	// (the GDScript kept them, so members of a new cut could skip their first test); clearing the array
	// retires them all at the next incremental pass.
	_slack_floor = 0.0;
	_pending_travel = 0.0;
	_slack.clear();

	// Generation-stamped "visited" marks: no per-call clearing of an N-sized array.
	_visit_generation++;
	if (_visit_generation == 0) {
		for (uint32_t i = 0; i < _visit_stamp.size(); i++) {
			_visit_stamp[i] = 0;
		}
		_visit_generation = 1;
	}

	_stack.clear();
	_stack.push_back(d->root_index);
	last_visited = 0;
	while (!_stack.is_empty()) {
		const int index = _stack[_stack.size() - 1];
		_stack.resize(_stack.size() - 1);
		if (_visit_stamp[index] == _visit_generation) {
			continue;
		}
		_visit_stamp[index] = _visit_generation;
		last_visited++;

		// A leaf is the finest geometry available, so it is drawn whatever its error says.
		if (d->is_leaf_fast(index) || _projected_error(d, index, local_view) * p_error_scale <= _threshold) {
			_set_cluster_visible(index, true);
			_drawn.push_back(index);
			drawn_clusters++;
			drawn_surfaces += MAX(d->get_surface_count(index), 1);
			drawn_triangles += d->get_triangle_count(index);
			continue;
		}

		const int32_t *children = d->child_ptr(index);
		const int n = d->get_child_count(index);
		for (int k = 0; k < n; k++) {
			_stack.push_back(children[k]);
		}
	}

	last_select_usec = (int64_t)(OS::get_singleton()->get_ticks_usec() - start_usec);
}

// Insertion-ordered set operations for the incremental cut. The GDScript used a Dictionary, which
// iterates in insertion order (erase + re-insert moves a key to the end), and the refine/merge
// passes are written against that order, so it is reproduced exactly.
void GodotiteLOD::_cut_add(int p_index) {
	if (_cut_pos[p_index] >= 0) {
		return; // Re-assigning an existing key keeps its place.
	}
	_cut_pos[p_index] = (int32_t)_cut_order.size();
	_cut_order.push_back(p_index);
}

void GodotiteLOD::_cut_erase(int p_index) {
	int32_t pos = _cut_pos[p_index];
	if (pos < 0) {
		return;
	}
	_cut_order[pos] = -1; // Tombstone.
	_cut_pos[p_index] = -1;
}

// The equivalent of Dictionary.keys(): a copy of the members in order, safe to iterate while the
// set changes.
void GodotiteLOD::_cut_take_snapshot() {
	_cut_snapshot.clear();
	for (uint32_t i = 0; i < _cut_order.size(); i++) {
		if (_cut_order[i] >= 0) {
			_cut_snapshot.push_back(_cut_order[i]);
		}
	}
}

void GodotiteLOD::_cut_clear() {
	for (uint32_t i = 0; i < _cut_order.size(); i++) {
		if (_cut_order[i] >= 0) {
			_cut_pos[_cut_order[i]] = -1;
		}
	}
	_cut_order.clear();
}

// Update the existing cut in place instead of rebuilding it from the root.
//
// The premise, measured before this was written: the cut barely changes between frames (1.0% to
// 4.7% of the cut flips per frame), while the descent costs O(visited), growing with the mesh.
// Working from the cut makes the per-frame cost proportional to what actually changed.
//
// Two moves, applied until nothing changes:
//   * refine a drawn cluster that has become too coarse, replacing it with its children;
//   * merge a whole group back into the coarser clusters it came from.
//
// Merging is all-or-nothing per group: drawing half a group's coarse form alongside half its fine
// form is the overlapping-geometry bug. A merge is only taken when every child of the parent group
// is currently drawn. Must agree exactly with select_cut().
void GodotiteLOD::select_cut_incremental(const Vector3 &p_view_point, double p_error_scale) {
	if (!_selectable()) {
		return;
	}
	const GodotiteDAG *d = dag.ptr();
	const int count = d->cluster_count;
	_threshold = effective_error_threshold();
	// No usable cut to update: nothing drawn, or something changed visibility behind our back.
	if (!_drawn_valid || _drawn.is_empty() || (int)_parent_offsets.size() != count + 1) {
		select_cut(p_view_point, p_error_scale);
		return;
	}

	const uint64_t start_usec = OS::get_singleton()->get_ticks_usec();
	const Vector3 local_view = to_local(p_view_point);

	// Slack is measured against a fixed threshold and projection, so a change to either retires every
	// stored value at once.
	if ((int)_slack.size() != count || _threshold != _last_threshold || p_error_scale != _last_scale) {
		_slack.resize(count);
		for (int i = 0; i < count; i++) {
			_slack[i] = NEEDS_RETEST;
		}
		_last_threshold = _threshold;
		_last_scale = p_error_scale;
		_last_view = local_view;
		_slack_floor = 0.0;
		_pending_travel = 0.0;
	}

	const double moved = local_view.distance_to(_last_view);
	_last_view = local_view;

	// Nothing can have changed yet, so do not look.
	//
	// Slack is how far the view point may move before one cluster's decision could flip, and shell
	// distance is 1-Lipschitz in the view point, so the SMALLEST slack in the cut is a distance the
	// camera can travel with provably nothing to do. Travel is banked while the floor holds, and spent
	// against every member the moment it does not. (Decrementing only the floor on a skipped frame is
	// what broke this once: the per-cluster slacks kept stale values, and when the floor expired the
	// refine pass saw everyone in credit and froze the cut permanently.)
	_pending_travel += moved;
	_slack_floor -= moved;
	if (_slack_floor > 0.0) {
		last_visited = 0;
		last_select_usec = (int64_t)(OS::get_singleton()->get_ticks_usec() - start_usec);
		return;
	}

	_cut_clear();
	for (uint32_t i = 0; i < _drawn.size(); i++) {
		_cut_add(_drawn[i]);
	}

	// One subtraction per member spends ALL the travel banked since the last pass, not just this
	// frame's, so a cluster's budget reflects every metre the camera has moved.
	for (uint32_t i = 0; i < _cut_order.size(); i++) {
		const int index = _cut_order[i];
		if (_slack[index] != NEEDS_RETEST) {
			_slack[index] = (float)((double)_slack[index] - _pending_travel);
			if (_slack[index] <= 0.0f) {
				_slack[index] = NEEDS_RETEST;
			}
		}
	}
	_pending_travel = 0.0;

	last_visited = 0;
	// Bounded because every refine moves strictly down the DAG and every merge strictly up, but a
	// cap keeps a mistake from hanging the frame rather than showing up as a wrong cut.
	for (int iteration = 0; iteration < MAX_INCREMENTAL_PASSES; iteration++) {
		bool changed = false;

		// Refine: a drawn cluster whose own error no longer fits is replaced by its children.
		_cut_take_snapshot();
		for (uint32_t s = 0; s < _cut_snapshot.size(); s++) {
			const int index = _cut_snapshot[s];
			if (d->is_leaf_fast(index) || _slack[index] != NEEDS_RETEST) {
				continue;
			}
			last_visited++;
			if (_projected_error(d, index, local_view) * p_error_scale <= _threshold) {
				continue;
			}
			_cut_erase(index);
			const int32_t *children = d->child_ptr(index);
			const int n = d->get_child_count(index);
			for (int k = 0; k < n; k++) {
				_cut_add(children[k]);
				_slack[children[k]] = NEEDS_RETEST;
			}
			changed = true;
		}

		// Merge: a group whose coarser form now fits is folded back up.
		_cut_take_snapshot();
		for (uint32_t s = 0; s < _cut_snapshot.size(); s++) {
			const int index = _cut_snapshot[s];
			if (!_cut_has(index) || _slack[index] != NEEDS_RETEST) {
				continue; // Already removed as a sibling, or not near a threshold yet.
			}
			const int32_t *parents = _parent_list.ptr() + _parent_offsets[index];
			const int parent_count = _parent_offsets[index + 1] - _parent_offsets[index];
			for (int pi = 0; pi < parent_count; pi++) {
				const int parent = parents[pi];
				last_visited++;
				if (_projected_error(d, parent, local_view) * p_error_scale > _threshold) {
					continue;
				}
				const int32_t *siblings = d->child_ptr(parent);
				const int sibling_count = d->get_child_count(parent);
				bool complete = sibling_count > 0;
				for (int k = 0; k < sibling_count; k++) {
					if (!_cut_has(siblings[k])) {
						complete = false;
						break;
					}
				}
				if (!complete) {
					continue;
				}
				for (int k = 0; k < sibling_count; k++) {
					_cut_erase(siblings[k]);
				}
				// Every cluster the parent group produced, so the group stays whole.
				const int first = siblings[0];
				const int32_t *group = _parent_list.ptr() + _parent_offsets[first];
				const int group_count = _parent_offsets[first + 1] - _parent_offsets[first];
				for (int g = 0; g < group_count; g++) {
					_cut_add(group[g]);
					_slack[group[g]] = NEEDS_RETEST;
				}
				changed = true;
				break;
			}
		}

		if (!changed) {
			break;
		}
	}

	// Recharge every member that was evaluated this frame with the camera travel it can absorb before
	// its decision could change again, and remember the smallest: that is how long the whole cut can
	// be left alone.
	_slack_floor = GODOTITE_INF;
	for (uint32_t i = 0; i < _cut_order.size(); i++) {
		const int index = _cut_order[i];
		if (index < 0) {
			continue;
		}
		if (_slack[index] == NEEDS_RETEST) {
			_slack[index] = (float)_decision_slack(index, local_view, p_error_scale);
		}
		_slack_floor = MIN(_slack_floor, (double)_slack[index]);
	}
	if (Math::is_inf(_slack_floor)) {
		_slack_floor = 0.0;
	}

	// Apply the difference only. Touching every cluster here would put back the O(N) cost that the
	// incremental update exists to avoid.
	for (uint32_t i = 0; i < _drawn.size(); i++) {
		if (!_cut_has(_drawn[i])) {
			_set_cluster_visible(_drawn[i], false);
		}
	}
	_drawn.clear();
	drawn_clusters = 0;
	drawn_surfaces = 0;
	drawn_triangles = 0;
	for (uint32_t i = 0; i < _cut_order.size(); i++) {
		const int index = _cut_order[i];
		if (index < 0) {
			continue;
		}
		if (!is_drawn(index)) {
			_set_cluster_visible(index, true);
		}
		_drawn.push_back(index);
		drawn_clusters++;
		drawn_surfaces += MAX(d->get_surface_count(index), 1);
		drawn_triangles += d->get_triangle_count(index);
	}
	_cut_clear();

	last_select_usec = (int64_t)(OS::get_singleton()->get_ticks_usec() - start_usec);
}

// How far the view point may move before this drawn cluster could stop being the right choice.
//
// A cluster is drawn while its own error fits and its parent's does not, and each of those is a
// comparison on the same shell distance `d`:
//
//     own fits        <=>  d >= error * scale / threshold
//     parent too big  <=>  d <  parent_error * scale / threshold
//
// so the cluster is correct for `d` anywhere inside that band, and the slack is simply how far `d`
// sits from the nearer edge. Because `d` is 1-Lipschitz in the view point, camera travel converts
// one-for-one into distance change, and no motion smaller than the slack can flip the decision.
// The root has an infinite parent error and so no upper edge.
double GodotiteLOD::_decision_slack(int p_index, const Vector3 &p_local_view, double p_error_scale) const {
	if (_threshold <= 0.0 || p_error_scale <= 0.0) {
		return 0.0;
	}
	const GodotiteDAG *d = dag.ptr();
	const double distance = _shell_distance(p_local_view, d->lod_centers.ptr()[p_index], d->lod_radii.ptr()[p_index], d->inner_radius_of(p_index));

	// A leaf is drawn however large its error is, so its lower edge does not exist.
	double slack = GODOTITE_INF;
	if (!d->is_leaf_fast(p_index)) {
		slack = distance - (double)d->errors.ptr()[p_index] * p_error_scale / _threshold;
	}

	const double parent_error = d->parent_errors.ptr()[p_index];
	if (!Math::is_inf(parent_error)) {
		const double parent_distance = _shell_distance(p_local_view, d->parent_centers.ptr()[p_index], d->parent_radii.ptr()[p_index], d->parent_inner_radius_of(p_index));
		slack = MIN(slack, parent_error * p_error_scale / _threshold - parent_distance);
	}

	// Never hand back a negative or infinite budget: the first means it should have flipped already,
	// the second would freeze the cluster forever.
	return CLAMP(slack, 0.0, 1e9);
}

// Total triangles if every leaf were drawn, i.e. the source mesh. Cached on first use.
int64_t GodotiteLOD::full_detail_triangles() {
	ERR_FAIL_COND_V(dag.is_null() || !dag->is_valid() || !dag->has_consistent_arrays(), 0);
	if (_full_detail_triangles < 0) {
		_full_detail_triangles = 0;
		for (int index = 0; index < dag->cluster_count; index++) {
			if (dag->is_leaf_fast(index)) {
				_full_detail_triangles += dag->get_triangle_count(index);
			}
		}
	}
	return _full_detail_triangles;
}

// Reference implementation of the same selection, testing every cluster independently with no
// traversal: draw when the parent is too coarse and this cluster is accurate enough. O(clusters).
// Kept because two independent selectors that must agree is a much stronger check than either alone.
void GodotiteLOD::select_cut_flat(const Vector3 &p_view_point, double p_error_scale) {
	if (!_selectable()) {
		return;
	}
	const GodotiteDAG *d = dag.ptr();
	_threshold = effective_error_threshold();
	_drawn_valid = false;
	const Vector3 local_view = to_local(p_view_point);
	for (int index = 0; index < d->cluster_count; index++) {
		const bool parent_too_coarse = _projected_parent_error(d, index, local_view) * p_error_scale > _threshold;
		const bool accurate_enough = _projected_error(d, index, local_view) * p_error_scale <= _threshold;
		_set_cluster_visible(index, parent_too_coarse && accurate_enough);
	}
}

// Select against a camera, with error in pixels of screen error.
//
// Frustum skipping was tried here and removed: skipping does not avoid the work, it defers it. The
// cut goes stale while the camera moves, and every skipped node pays in full on the frame it comes
// back into view. It was also largely redundant: a node that is off screen is usually far away, so
// its slack is large, so the slack floor already skips it for many frames.
void GodotiteLOD::select_cut_for_camera(Camera3D *p_camera) {
	ERR_FAIL_NULL(p_camera);
	const double error_scale = screen_error_scale(p_camera) * _budget_scale;
	if (incremental_selection) {
		select_cut_incremental(p_camera->get_global_transform().origin, error_scale);
	} else {
		select_cut(p_camera->get_global_transform().origin, error_scale);
	}
	_update_budget_scale();
}

// Steer the effective threshold toward the draw-call budget, one frame at a time.
//
// Asymmetric on purpose: pull back hard when over budget so a spike is corrected quickly, and creep
// back toward full detail slowly so the cut does not oscillate around the limit. Proportional, not
// a fixed rate: big fixed steps make LODs flip while the camera moves, small ones take forever to
// settle once it stops. Surfaces are close to LINEAR in the threshold scale, so `target / average`
// is a direct estimate of the correction needed, and the gain is how much of it to take per frame.
// The wide deadband keeps the controller idle most of the time: every frame it moves the threshold
// it drags the LOD boundary across clusters independently of camera motion.
void GodotiteLOD::_update_budget_scale() {
	if (draw_call_budget <= 0) {
		_budget_scale = 1.0;
		_budget_average = 0.0;
		return;
	}

	// React to a smoothed surface count rather than this frame's, so transient spikes do not move a
	// threshold that applies to the whole mesh.
	if (_budget_average <= 0.0) {
		_budget_average = (double)drawn_surfaces;
	} else {
		_budget_average += ((double)drawn_surfaces - _budget_average) / BUDGET_SMOOTHING_FRAMES;
	}

	// Aim at the MIDDLE of the deadband rather than at the budget itself, so a correction ends
	// comfortably inside the band and the controller genuinely idles.
	const double target = draw_call_budget * (1.0 + BUDGET_DEADBAND) * 0.5;
	const bool over = _budget_average > draw_call_budget;
	const bool under = _budget_average < draw_call_budget * BUDGET_DEADBAND;

	if (over || under) {
		double correction = Math::pow(target / MAX(_budget_average, 1.0), BUDGET_GAIN);
		correction = CLAMP(correction, 1.0 - BUDGET_MAX_STEP, 1.0 + BUDGET_MAX_STEP);
		_budget_scale = CLAMP(_budget_scale * correction, BUDGET_SCALE_FLOOR, 1.0);
	}

	if (over) {
		// Pinned at the floor and STILL over: raising the threshold has stopped buying anything, so
		// the budget cannot be met and silently missing it would be worse than saying so (the expected
		// state with the camera inside a closed mesh). Latched, so it is said once per episode.
		if (_budget_scale <= BUDGET_SCALE_FLOOR && !_budget_exhausted) {
			_budget_exhausted = true;
			WARN_PRINT(vformat("%s: draw_call_budget %d cannot be met - %d surfaces at the coarsest selection available. Inside a closed mesh the threshold has little effect.", get_name(), draw_call_budget, (int)drawn_surfaces));
		}
	} else if (under) {
		_budget_exhausted = false;
	}
}

// Pixels of screen error per unit of projected error, for this camera.
double GodotiteLOD::screen_error_scale(Camera3D *p_camera) const {
	ERR_FAIL_NULL_V(p_camera, 1.0);
	Viewport *viewport = p_camera->get_viewport();
	if (viewport == nullptr) {
		return 1.0;
	}
	double height = viewport->get_visible_rect().size.y;
	return height / (2.0 * Math::tan(Math::deg_to_rad((double)p_camera->get_fov()) * 0.5));
}

// The camera to select against: the editor viewport camera at edit time, the active scene camera
// at runtime.
Camera3D *GodotiteLOD::get_active_camera() const {
	if (Engine::get_singleton()->is_editor_hint()) {
#ifdef TOOLS_ENABLED
		EditorInterface *editor_interface = EditorInterface::get_singleton();
		if (editor_interface == nullptr) {
			return nullptr;
		}
		SubViewport *editor_viewport = editor_interface->get_editor_viewport_3d(0);
		return editor_viewport != nullptr ? editor_viewport->get_camera_3d() : nullptr;
#else
		return nullptr;
#endif
	}
	Viewport *viewport = get_viewport();
	return viewport != nullptr ? viewport->get_camera_3d() : nullptr;
}

// Whether a cluster is drawn by the current cut.
bool GodotiteLOD::is_drawn(int p_index) const {
	return p_index >= 0 && p_index < (int)_visible.size() && _visible[p_index] != 0;
}

// --- Debug materials ---

// Cluster visualisation: a normally lit surface tinted per cluster, flat-shaded to show facets. The
// tint comes from the debug vertex channel the builder bakes into the cluster meshes.
Ref<ShaderMaterial> GodotiteLOD::create_cluster_debug_material() {
	Ref<Shader> shader;
	shader.instantiate();
	shader->set_code(CLUSTER_DEBUG_SHADER);
	Ref<ShaderMaterial> result;
	result.instantiate();
	result->set_shader(shader);
	result->set_shader_parameter("tint_strength", 0.85);
	result->set_shader_parameter("base_color", Color(0.8, 0.8, 0.85, 1));
	result->set_shader_parameter("flat_shading", true);
	result->set_shader_parameter("roughness_value", 0.85);
	return result;
}

// Graybox checker, tinted by material index: shows UV distortion and seam tearing, material
// boundaries and surface structure at once.
Ref<ShaderMaterial> GodotiteLOD::create_graybox_checker_material() {
	Ref<Shader> shader;
	shader.instantiate();
	shader->set_code(GRAYBOX_CHECKER_SHADER);
	Ref<ShaderMaterial> result;
	result.instantiate();
	result->set_shader(shader);
	result->set_shader_parameter("checker_space", 0);
	result->set_shader_parameter("world_scale", 0.15);
	result->set_shader_parameter("uv_scale", 24.0);
	result->set_shader_parameter("light_color", Color(0.82, 0.82, 0.84, 1));
	result->set_shader_parameter("dark_color", Color(0.34, 0.34, 0.37, 1));
	result->set_shader_parameter("tint_strength", 0.55);
	result->set_shader_parameter("roughness_value", 0.9);
	result->set_shader_parameter("flat_shading", false);
	return result;
}

// Bring the cluster debug view up to date: the view mode and the DAG's ranges onto any material that
// reads the debug channels the builder bakes into the cluster meshes (cluster_debug.gdshader). One
// uniform assignment on the shared material, nothing per cluster.
void GodotiteLOD::apply_cluster_colors() {
	if (dag.is_null() || !dag->is_valid() || (int)_visible.size() != dag->cluster_count) {
		return;
	}
	_apply_debug_view_uniforms();
}

// Push the view mode onto any material that reads the baked debug channels.
//
// Cheap and unconditional: a material without these uniforms ignores the assignment, and setting them
// costs nothing per cluster.
void GodotiteLOD::_apply_debug_view_uniforms() {
	const Vector<Ref<ShaderMaterial>> candidates = _debug_materials();
	if (candidates.is_empty()) {
		return;
	}
	int max_level = 1;
	// The error channel is baked as a fraction of each cluster's own diameter, which is scale-free but
	// leaves the view using a fraction of the hue range: real clusters sit far below the clamp. The
	// DAG's largest such fraction is only knowable here, once every cluster exists, so it is passed in
	// and the shader rescales against it.
	double max_error_fraction = 0.0;
	if (dag->has_consistent_arrays()) {
		for (int index = 0; index < dag->cluster_count; index++) {
			max_level = MAX(max_level, dag->levels[index]);
			const double radius = dag->lod_radii[index];
			const double error = dag->errors[index];
			if (radius > 0.0 && !Math::is_inf(error)) {
				max_error_fraction = MAX(max_error_fraction, MIN(error / (2.0 * radius), 1.0));
			}
		}
	}
	for (int i = 0; i < candidates.size(); i++) {
		const Ref<ShaderMaterial> &candidate = candidates[i];
		candidate->set_shader_parameter("color_mode", (int)color_mode);
		candidate->set_shader_parameter("debug_channel", MAX(dag->debug_channel, 0));
		candidate->set_shader_parameter("max_level", (double)max_level);
		candidate->set_shader_parameter("max_error_fraction", MAX(max_error_fraction, 0.0001));
		candidate->set_shader_parameter("saturation", color_saturation);
		candidate->set_shader_parameter("value", color_value);
	}
}

Vector<Ref<ShaderMaterial>> GodotiteLOD::_debug_materials() const {
	Vector<Ref<ShaderMaterial>> found;
	Ref<ShaderMaterial> override_material = material;
	if (override_material.is_valid()) {
		found.push_back(override_material);
	}
	for (int i = 0; i < materials.size(); i++) {
		Ref<Material> entry = materials[i];
		Ref<ShaderMaterial> shader_entry = entry;
		if (shader_entry.is_valid()) {
			found.push_back(shader_entry);
		}
	}
	return found;
}

// --- Debug view ---

Callable GodotiteLOD::get_apply_debug_view_action() const {
	return Callable(this, "apply_debug_view");
}

Callable GodotiteLOD::get_validate_action() const {
	return Callable(this, "validate_dag");
}

Callable GodotiteLOD::get_measure_action() const {
	return Callable(this, "measure_error");
}

// One-shot visibility control, applied only when the button is pressed rather than per frame, so
// manually toggling individual cluster meshes keeps working until the next press.
void GodotiteLOD::apply_debug_view() {
	if (dag.is_null() || !dag->is_valid()) {
		WARN_PRINT("No DAG assigned. Run Regenerate on the builder first.");
		return;
	}
	if (!is_drawn_state_ready()) {
		WARN_PRINT(vformat("Godotite: %s is not bound to its DAG yet.", get_name()));
		return;
	}

	// Use the camera's pixel scale here too. Without it the error threshold would mean pixels at runtime
	// and error-per-unit-distance in the editor, so a value tuned in one place would be wrong in the
	// other by a factor of several hundred.
	Camera3D *camera = get_active_camera();
	double error_scale = 1.0;
	if (camera != nullptr) {
		debug_view_point = camera->get_global_transform().origin;
		error_scale = screen_error_scale(camera);
	}

	switch (debug_view) {
		case DEBUG_VIEW_CUT: {
			select_cut(debug_view_point, error_scale);
		} break;
		case DEBUG_VIEW_LEVEL: {
			_set_all_visible(false);
			_show_level(debug_level);
		} break;
		case DEBUG_VIEW_ALL: {
			_set_all_visible(true);
		} break;
	}

	static const char *const view_names[] = { "CUT", "LEVEL", "ALL" };
	print_line(vformat("debug view %s: %s", String(view_names[CLAMP((int)debug_view, 0, 2)]), debug_view_summary()));
}

// Report what is drawn, and whether it is a valid cut.
//
// A valid cut means every root-to-leaf path crosses exactly ONE drawn cluster: 0 leaves a hole, 2
// draws the same surface twice at different detail.
//
// Counting "leaf clusters covered" instead does NOT work here and looks convincing while being wrong.
// Children is a dependency relation, not spatial containment: the two clusters a group splits into
// share all of that group's children, so a leaf-based count sees every leaf twice even when those two
// clusters together tile the region exactly once.
String GodotiteLOD::debug_view_summary() const {
	ERR_FAIL_COND_V(dag.is_null() || !dag->is_valid() || !dag->has_valid_child_structure(), String());
	const int count = dag->cluster_count;
	int drawn = 0;
	int64_t tris = 0;
	for (int index = 0; index < count; index++) {
		if (is_drawn(index)) {
			drawn++;
			tris += dag->get_triangle_count(index);
		}
	}

	// Clusters are ordered leaves first, so walking backwards visits every parent before its children
	// and one pass is enough to propagate path counts.
	LocalVector<int32_t> path_min;
	LocalVector<int32_t> path_max;
	path_min.resize(count);
	path_max.resize(count);
	for (int i = 0; i < count; i++) {
		path_min[i] = -1;
		path_max[i] = -1;
	}
	const int root_step = is_drawn(dag->root_index) ? 1 : 0;
	path_min[dag->root_index] = root_step;
	path_max[dag->root_index] = root_step;

	for (int index = count - 1; index >= 0; index--) {
		if (path_min[index] < 0) {
			continue;
		}
		const int32_t *children = dag->child_ptr(index);
		const int n = dag->get_child_count(index);
		for (int k = 0; k < n; k++) {
			const int child = children[k];
			const int step = is_drawn(child) ? 1 : 0;
			const int low = path_min[index] + step;
			const int high = path_max[index] + step;
			if (path_min[child] < 0) {
				path_min[child] = low;
				path_max[child] = high;
			} else {
				path_min[child] = MIN(path_min[child], low);
				path_max[child] = MAX(path_max[child], high);
			}
		}
	}

	int lowest = 99;
	int highest = 0;
	for (int index = 0; index < count; index++) {
		if (dag->is_leaf_fast(index)) {
			lowest = MIN(lowest, MAX(path_min[index], 0));
			highest = MAX(highest, MAX(path_max[index], 0));
		}
	}

	String verdict = "VALID CUT";
	if (lowest != 1 || highest != 1) {
		verdict = vformat("BROKEN: paths cross %d..%d drawn clusters (want 1..1)", lowest, highest);
	}
	return vformat("%d clusters visible, %d tris, %s", drawn, (int)tris, verdict);
}

// --- Tools: Validate DAG and Measure Error ---
//
// Both work across several frames, so the editor keeps drawing. Each is a plain object with a step()
// that does one bounded chunk of work; _process_tick() calls it once per frame while _tool_running.

// Whether a tool may start: there is a DAG bound and drawable, and no tool is already running.
bool GodotiteLOD::_begin_tool(const String &p_tool_name) {
	if (dag.is_null() || !dag->is_valid()) {
		WARN_PRINT(vformat("Godotite: %s: no DAG to check; Regenerate its builder first.", get_name()));
		return false;
	}
	if (_tool_running) {
		WARN_PRINT(vformat("Godotite: %s: %s waits for the check already running.", get_name(), p_tool_name));
		return false;
	}
	if (!is_inside_tree() || !is_drawn_state_ready()) {
		WARN_PRINT(vformat("Godotite: %s: %s needs the node in the scene tree and bound to its DAG.", get_name(), p_tool_name));
		return false;
	}
	_tool_running = true;
	_tool_started_msec = OS::get_singleton()->get_ticks_msec();
	return true;
}

// Checks the DAG and prints the report: what the Validate DAG button does. One check per frame, with
// a progress line before each.
void GodotiteLOD::validate_dag() {
	if (!_begin_tool("Validate DAG")) {
		return;
	}
	godotite::log(vformat("Validate DAG: %s, %d clusters", get_name(), dag->cluster_count));
	_validator = memnew(GodotiteValidate(this, true));
}

// Sweeps the error threshold from the active camera and prints the measured screen error against
// triangles and draw calls: what the Measure Error button does. One threshold per frame, with a
// progress line before each. Measures at most MEASURE_SAMPLES full-detail vertices, evenly spaced.
//
// Restores the threshold afterwards, but leaves a cut selected, same as Apply Debug View.
void GodotiteLOD::measure_error() {
	if (!_begin_tool("Measure Error")) {
		return;
	}
	Camera3D *camera = get_active_camera();
	const Vector3 point = camera != nullptr ? camera->get_global_transform().origin : debug_view_point;
	godotite::log(vformat("Measure Error: %s, %d clusters, from %s", get_name(), dag->cluster_count,
			camera != nullptr ? String("the camera") : String("Debug View Point")));
	LocalVector<double> thresholds;
	thresholds.push_back(20.0);
	thresholds.push_back(40.0);
	thresholds.push_back(80.0);
	thresholds.push_back(120.0);
	thresholds.push_back(240.0);
	thresholds.push_back(480.0);
	_measure = memnew(GodotiteMeasure(this, thresholds, point, MEASURE_SAMPLES));
}

// One frame's work for the running tool; prints its report and releases it when it is done.
void GodotiteLOD::_tool_step() {
	const char *name = "Validate DAG";
	bool more = false;
	String report;
	if (_validator != nullptr) {
		more = _validator->step();
		if (!more) {
			report = _validator->get_report();
		}
	} else if (_measure != nullptr) {
		name = "Measure Error";
		more = _measure->step();
		if (!more) {
			report = _measure->get_report();
		}
	}
	if (more) {
		return;
	}
	print_line(report);
	godotite::log(vformat("%s done in %.1f s", String(name), (double)(OS::get_singleton()->get_ticks_msec() - _tool_started_msec) / 1000.0));
	_tool_end();
}

void GodotiteLOD::_tool_end() {
	if (_validator != nullptr) {
		memdelete(_validator);
		_validator = nullptr;
	}
	if (_measure != nullptr) {
		memdelete(_measure);
		_measure = nullptr;
	}
	_tool_running = false;
}
