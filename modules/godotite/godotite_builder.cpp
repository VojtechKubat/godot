/**************************************************************************/
/*  godotite_builder.cpp                                                  */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

#include "godotite_builder.h"

#include "godotite_converter.h"

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_saver.h"
#include "core/io/resource_uid.h"
#include "core/object/callable_mp.h"
#include "core/object/class_db.h"
#include "core/object/object.h"
#include "core/os/os.h"
#include "scene/main/scene_tree.h"

#ifdef TOOLS_ENABLED
#include "editor/editor_interface.h"
#include "editor/file_system/editor_file_system.h"
#endif

// Ported from godotite_builder.gd and godotite_util.gd

const char *const GodotiteBuilder::DAG_FOLDER_SETTING = "godotite/build/dag_folder";
const char *const GodotiteBuilder::DEFAULT_DAG_FOLDER = "res://godotite_generated/";
const char *const GodotiteBuilder::MESH_PATH_META = "godotite_mesh_path";

// --- Bindings ---

void GodotiteBuilder::_bind_methods() {
	ClassDB::bind_method(D_METHOD("set_source", "source"), &GodotiteBuilder::set_source);
	ClassDB::bind_method(D_METHOD("get_source"), &GodotiteBuilder::get_source);
	ClassDB::bind_method(D_METHOD("set_output", "output"), &GodotiteBuilder::set_output);
	ClassDB::bind_method(D_METHOD("get_output"), &GodotiteBuilder::get_output);
	ClassDB::bind_method(D_METHOD("set_dag_path", "dag_path"), &GodotiteBuilder::set_dag_path);
	ClassDB::bind_method(D_METHOD("get_dag_path"), &GodotiteBuilder::get_dag_path);
	ClassDB::bind_method(D_METHOD("set_material", "material"), &GodotiteBuilder::set_material);
	ClassDB::bind_method(D_METHOD("get_material"), &GodotiteBuilder::get_material);
	ClassDB::bind_method(D_METHOD("set_min_cluster_triangles", "value"), &GodotiteBuilder::set_min_cluster_triangles);
	ClassDB::bind_method(D_METHOD("get_min_cluster_triangles"), &GodotiteBuilder::get_min_cluster_triangles);
	ClassDB::bind_method(D_METHOD("set_cell_triangles", "value"), &GodotiteBuilder::set_cell_triangles);
	ClassDB::bind_method(D_METHOD("get_cell_triangles"), &GodotiteBuilder::get_cell_triangles);
	ClassDB::bind_method(D_METHOD("set_material_split_penalty", "value"), &GodotiteBuilder::set_material_split_penalty);
	ClassDB::bind_method(D_METHOD("get_material_split_penalty"), &GodotiteBuilder::get_material_split_penalty);
	ClassDB::bind_method(D_METHOD("set_boundary_edge_weight", "value"), &GodotiteBuilder::set_boundary_edge_weight);
	ClassDB::bind_method(D_METHOD("get_boundary_edge_weight"), &GodotiteBuilder::get_boundary_edge_weight);
	ClassDB::bind_method(D_METHOD("set_attribute_weight", "value"), &GodotiteBuilder::set_attribute_weight);
	ClassDB::bind_method(D_METHOD("get_attribute_weight"), &GodotiteBuilder::get_attribute_weight);
	ClassDB::bind_method(D_METHOD("set_uv_distortion_weight", "value"), &GodotiteBuilder::set_uv_distortion_weight);
	ClassDB::bind_method(D_METHOD("get_uv_distortion_weight"), &GodotiteBuilder::get_uv_distortion_weight);
	ClassDB::bind_method(D_METHOD("set_uv_density_limit", "value"), &GodotiteBuilder::set_uv_density_limit);
	ClassDB::bind_method(D_METHOD("get_uv_density_limit"), &GodotiteBuilder::get_uv_density_limit);
	ClassDB::bind_method(D_METHOD("set_custom_attribute_weight", "value"), &GodotiteBuilder::set_custom_attribute_weight);
	ClassDB::bind_method(D_METHOD("get_custom_attribute_weight"), &GodotiteBuilder::get_custom_attribute_weight);
	ClassDB::bind_method(D_METHOD("set_color_attribute_weight", "value"), &GodotiteBuilder::set_color_attribute_weight);
	ClassDB::bind_method(D_METHOD("get_color_attribute_weight"), &GodotiteBuilder::get_color_attribute_weight);
	ClassDB::bind_method(D_METHOD("set_coarsen_seam_curves", "value"), &GodotiteBuilder::set_coarsen_seam_curves);
	ClassDB::bind_method(D_METHOD("is_coarsen_seam_curves"), &GodotiteBuilder::is_coarsen_seam_curves);
	ClassDB::bind_method(D_METHOD("set_coarsen_mesh_boundaries", "value"), &GodotiteBuilder::set_coarsen_mesh_boundaries);
	ClassDB::bind_method(D_METHOD("is_coarsen_mesh_boundaries"), &GodotiteBuilder::is_coarsen_mesh_boundaries);
	ClassDB::bind_method(D_METHOD("set_bridge_disconnected", "value"), &GodotiteBuilder::set_bridge_disconnected);
	ClassDB::bind_method(D_METHOD("is_bridge_disconnected"), &GodotiteBuilder::is_bridge_disconnected);
	ClassDB::bind_method(D_METHOD("set_bridge_jump_radius", "value"), &GodotiteBuilder::set_bridge_jump_radius);
	ClassDB::bind_method(D_METHOD("get_bridge_jump_radius"), &GodotiteBuilder::get_bridge_jump_radius);
	ClassDB::bind_method(D_METHOD("set_drop_small_components", "value"), &GodotiteBuilder::set_drop_small_components);
	ClassDB::bind_method(D_METHOD("is_drop_small_components"), &GodotiteBuilder::is_drop_small_components);
	ClassDB::bind_method(D_METHOD("set_drop_component_fraction", "value"), &GodotiteBuilder::set_drop_component_fraction);
	ClassDB::bind_method(D_METHOD("get_drop_component_fraction"), &GodotiteBuilder::get_drop_component_fraction);
	ClassDB::bind_method(D_METHOD("set_compress_vertices", "value"), &GodotiteBuilder::set_compress_vertices);
	ClassDB::bind_method(D_METHOD("is_compress_vertices"), &GodotiteBuilder::is_compress_vertices);
	ClassDB::bind_method(D_METHOD("set_include_tangents", "value"), &GodotiteBuilder::set_include_tangents);
	ClassDB::bind_method(D_METHOD("is_include_tangents"), &GodotiteBuilder::is_include_tangents);
	ClassDB::bind_method(D_METHOD("get_regenerate_action"), &GodotiteBuilder::get_regenerate_action);

	ClassDB::bind_method(D_METHOD("resolve_source_mesh"), &GodotiteBuilder::resolve_source_mesh);
	ClassDB::bind_method(D_METHOD("get_source_node"), &GodotiteBuilder::get_source_node);
	ClassDB::bind_method(D_METHOD("get_output_node"), &GodotiteBuilder::get_output_node);
	ClassDB::bind_method(D_METHOD("resolved_min_cluster_triangles", "triangle_count"), &GodotiteBuilder::resolved_min_cluster_triangles);
	ClassDB::bind_method(D_METHOD("build_from_mesh", "source_mesh"), &GodotiteBuilder::build_from_mesh);
	ClassDB::bind_method(D_METHOD("build_from_mesh_async", "source_mesh"), &GodotiteBuilder::build_from_mesh_async);
	ClassDB::bind_method(D_METHOD("assemble_lod_node", "built"), &GodotiteBuilder::assemble_lod_node);
	ClassDB::bind_method(D_METHOD("build_dag"), &GodotiteBuilder::build_dag);

	ClassDB::bind_static_method("GodotiteBuilder", D_METHOD("native_problem"), &GodotiteBuilder::native_problem);
	ClassDB::bind_static_method("GodotiteBuilder", D_METHOD("is_reloadable", "mesh"), &GodotiteBuilder::is_reloadable);
	ClassDB::bind_static_method("GodotiteBuilder", D_METHOD("release_mesh", "node"), &GodotiteBuilder::release_mesh);
	ClassDB::bind_static_method("GodotiteBuilder", D_METHOD("resolve_mesh", "node"), &GodotiteBuilder::resolve_mesh);
	ClassDB::bind_static_method("GodotiteBuilder", D_METHOD("to_array_mesh", "mesh"), &GodotiteBuilder::to_array_mesh);
	ClassDB::bind_static_method("GodotiteBuilder", D_METHOD("mark_scene_unsaved"), &GodotiteBuilder::mark_scene_unsaved);
	ClassDB::bind_static_method("GodotiteBuilder", D_METHOD("get_mesh_path_meta"), &GodotiteBuilder::get_mesh_path_meta);

	ADD_SIGNAL(MethodInfo("build_finished", PropertyInfo(Variant::DICTIONARY, "built")));

	ADD_PROPERTY(PropertyInfo(Variant::CALLABLE, "regenerate_action", PROPERTY_HINT_TOOL_BUTTON, "Regenerate,Reload", PROPERTY_USAGE_EDITOR), "", "get_regenerate_action");
	ADD_PROPERTY(PropertyInfo(Variant::NODE_PATH, "source", PROPERTY_HINT_NODE_PATH_VALID_TYPES, "MeshInstance3D"), "set_source", "get_source");
	ADD_PROPERTY(PropertyInfo(Variant::NODE_PATH, "output", PROPERTY_HINT_NODE_PATH_VALID_TYPES, "GodotiteLOD"), "set_output", "get_output");
	ADD_PROPERTY(PropertyInfo(Variant::STRING, "dag_path", PROPERTY_HINT_FILE, "*.res"), "set_dag_path", "get_dag_path");
	ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "material", PROPERTY_HINT_RESOURCE_TYPE, "Material"), "set_material", "get_material");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "min_cluster_triangles", PROPERTY_HINT_RANGE, "0,16384,1,or_greater"), "set_min_cluster_triangles", "get_min_cluster_triangles");

	ADD_GROUP("Advanced", "");

	ADD_SUBGROUP("Clusters", "");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "cell_triangles"), "set_cell_triangles", "get_cell_triangles");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "material_split_penalty"), "set_material_split_penalty", "get_material_split_penalty");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "boundary_edge_weight"), "set_boundary_edge_weight", "get_boundary_edge_weight");

	ADD_SUBGROUP("Error Weights", "");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "attribute_weight"), "set_attribute_weight", "get_attribute_weight");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "uv_distortion_weight"), "set_uv_distortion_weight", "get_uv_distortion_weight");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "uv_density_limit"), "set_uv_density_limit", "get_uv_density_limit");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "custom_attribute_weight"), "set_custom_attribute_weight", "get_custom_attribute_weight");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "color_attribute_weight"), "set_color_attribute_weight", "get_color_attribute_weight");

	ADD_SUBGROUP("Boundaries", "");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "coarsen_seam_curves"), "set_coarsen_seam_curves", "is_coarsen_seam_curves");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "coarsen_mesh_boundaries"), "set_coarsen_mesh_boundaries", "is_coarsen_mesh_boundaries");

	ADD_SUBGROUP("Disconnected Pieces", "");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "bridge_disconnected"), "set_bridge_disconnected", "is_bridge_disconnected");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "bridge_jump_radius"), "set_bridge_jump_radius", "get_bridge_jump_radius");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "drop_small_components"), "set_drop_small_components", "is_drop_small_components");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "drop_component_fraction"), "set_drop_component_fraction", "get_drop_component_fraction");

	ADD_SUBGROUP("Output", "");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "compress_vertices"), "set_compress_vertices", "is_compress_vertices");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "include_tangents"), "set_include_tangents", "is_include_tangents");

	ADD_GROUP("", "");
}

void GodotiteBuilder::register_project_settings() {
	GLOBAL_DEF(PropertyInfo(Variant::STRING, DAG_FOLDER_SETTING, PROPERTY_HINT_DIR), DEFAULT_DAG_FOLDER);
}

// --- Properties ---

void GodotiteBuilder::set_source(const NodePath &p_value) {
	source = p_value;
	if (is_inside_tree()) {
		_watch_source();
	}
	update_configuration_warnings();
}

Callable GodotiteBuilder::get_regenerate_action() {
	return callable_mp(this, &GodotiteBuilder::_trigger_regeneration);
}

void GodotiteBuilder::_trigger_regeneration() {
	build_dag();
}

// Prints at most one line per PROGRESS_INTERVAL_USEC. `p_force` bypasses the throttle, for the line
// that closes a stage out.
void GodotiteBuilder::_progress(const String &p_message, bool p_force) {
	int64_t now = OS::get_singleton()->get_ticks_usec();
	if (!p_force && now - progress_last_usec < PROGRESS_INTERVAL_USEC) {
		return;
	}
	progress_last_usec = now;
	godotite::log(p_message);
}

// --- Nodes ---

// The mesh to build from: the source node's, held or loaded from its path.
Ref<Mesh> GodotiteBuilder::resolve_source_mesh() const {
	MeshInstance3D *source_node = get_source_node();
	return source_node != nullptr ? resolve_mesh(source_node) : Ref<Mesh>();
}

// The resolved source node, or null when `source` is unset or no longer points anywhere.
MeshInstance3D *GodotiteBuilder::get_source_node() const {
	if (source.is_empty()) {
		return nullptr;
	}
	return Object::cast_to<MeshInstance3D>(get_node_or_null(source));
}

// The resolved output node, or null when `output` is unset or no longer points at a GodotiteLOD.
GodotiteLOD *GodotiteBuilder::get_output_node() const {
	if (output.is_empty()) {
		return nullptr;
	}
	return Object::cast_to<GodotiteLOD>(get_node_or_null(output));
}

void GodotiteBuilder::_notification(int p_what) {
	switch (p_what) {
		case NOTIFICATION_READY: {
			if (Engine::get_singleton()->is_editor_hint()) {
				_watch_source();
			}
		} break;

		case NOTIFICATION_INTERNAL_PROCESS: {
			// One step of build_from_mesh_async(): the GDScript awaited a frame between these.
			if (!async_active) {
				break;
			}
			_report_progress(async_job);
			if (async_job->is_building()) {
				async_job->bake_ready(ASYNC_BAKE_MSEC);
				break;
			}
			Ref<GodotiteBuildJob> job = async_job;
			async_job.unref();
			async_active = false;
			set_process_internal(false);
			Dictionary built = _finish_build(job);
			_async_finished(built);
		} break;
	}
}

// The source holds its mesh only while visible: the visibility_changed signal keeps the two in step,
// and a newly watched source is put in step at once.
void GodotiteBuilder::_watch_source() {
	if (!Engine::get_singleton()->is_editor_hint()) {
		return;
	}
	Callable sync = callable_mp(this, &GodotiteBuilder::_sync_source_mesh);
	MeshInstance3D *previous = ObjectDB::get_instance<MeshInstance3D>(watched_source_id);
	if (previous != nullptr && previous->is_connected("visibility_changed", sync)) {
		previous->disconnect("visibility_changed", sync);
	}
	MeshInstance3D *watched = get_source_node();
	watched_source_id = watched != nullptr ? watched->get_instance_id() : ObjectID();
	if (watched != nullptr) {
		watched->connect("visibility_changed", sync);
		_sync_source_mesh();
	}
}

void GodotiteBuilder::_sync_source_mesh() {
	MeshInstance3D *node = get_source_node();
	if (node == nullptr) {
		return;
	}
	if (!node->is_visible()) {
		release_mesh(node);
	} else if (node->get_mesh().is_null() && node->has_meta(MESH_PATH_META)) {
		node->set_mesh(resolve_mesh(node));
	}
	update_configuration_warnings();
}

PackedStringArray GodotiteBuilder::get_configuration_warnings() const {
	PackedStringArray warnings = Node3D::get_configuration_warnings();
	MeshInstance3D *source_node = get_source_node();
	if (source.is_empty()) {
		warnings.push_back("Set 'Source' to the MeshInstance3D holding the mesh to build from.");
	} else if (source_node == nullptr) {
		warnings.push_back("'Source' does not resolve to a MeshInstance3D.");
	} else if (source_node->get_mesh().is_null() && !source_node->has_meta(MESH_PATH_META)) {
		warnings.push_back("Source is set but has no mesh yet.");
	}
	String problem = native_problem();
	if (!problem.is_empty()) {
		warnings.push_back(problem);
	}
	if (source_node != nullptr && source_node->get_mesh().is_valid()) {
		Ref<Mesh> mesh = source_node->get_mesh();
		if (!is_reloadable(mesh)) {
			warnings.push_back(String("The source mesh is stored in the scene, so the scene always loads it. ") +
					"Save it to a file of its own (the Mesh property's menu > Save As...) so that, " +
					"hidden, the source keeps only its path.");
		}
		int64_t triangles = 0;
		for (int surface = 0; surface < mesh->get_surface_count(); surface++) {
			triangles += mesh->surface_get_array_index_len(surface) / 3;
		}
		if (triangles > 0 && triangles < GodotiteConverter::MIN_SOURCE_TRIANGLES) {
			warnings.push_back(vformat(String("The source has %d triangles. Godotite pays off on large meshes, from ") +
							"about 130,000 triangles; a smaller one is usually cheaper drawn as it is.",
					triangles));
		}
	}
	GodotiteLOD *output_node = get_output_node();
	if (output_node != nullptr && output_node->get_dag().is_valid() && !output_node->get_dag()->format_problem().is_empty()) {
		warnings.push_back("The Output's DAG: " + output_node->get_dag()->format_problem());
	}
	if (output_node != nullptr && source_node != nullptr && source_node->is_visible() &&
			output_node->is_visible() && output_node->get_dag().is_valid()) {
		warnings.push_back(String("The source and its LOD both draw. Hide the source: hidden, it lets go of ") +
				"its mesh, and shown again it loads it, to compare with the LOD.");
	}
	if (output_node != nullptr && output_node->is_dag_missing()) {
		warnings.push_back(vformat("The Output's DAG file is missing (%s): press Regenerate.", output_node->resolved_dag_path()));
	}
	return warnings;
}

// The material for generated cluster meshes, in priority order: the exported 'material', then
// whatever the source mesh already uses.
Ref<Material> GodotiteBuilder::_resolve_material() const {
	if (material.is_valid()) {
		return material;
	}
	return source_mesh.is_valid() ? source_mesh->surface_get_material(0) : Ref<Material>();
}

// The cluster size this build will actually use: `min_cluster_triangles`, or a derived value when
// that is 0. Derived to keep the cluster count near DERIVED_TARGET_CLUSTERS, so a 262k-triangle model
// and a 10M-triangle one produce comparably sized DAGs.
int GodotiteBuilder::resolved_min_cluster_triangles(int p_triangle_count) const {
	if (min_cluster_triangles > 0) {
		return min_cluster_triangles;
	}
	return CLAMP(p_triangle_count / DERIVED_TARGET_CLUSTERS, DERIVED_MIN_CLUSTER_TRIANGLES, DERIVED_MAX_CLUSTER_TRIANGLES);
}

// --- Building ---

// Builds a complete LOD from a mesh, with no scene, no tree and no editor involved. The entry point
// the import pipeline uses. Blocks until the build is done, but the build runs on a worker thread and
// this thread prints its progress as it goes.
Dictionary GodotiteBuilder::build_from_mesh(const Ref<ArrayMesh> &p_source_mesh) {
	Ref<GodotiteBuildJob> job = _start_build(p_source_mesh);
	if (job.is_null()) {
		return Dictionary();
	}
	while (job->is_building()) {
		_report_progress(job);
		job->bake_ready(BLOCKING_POLL_MSEC);
		OS::get_singleton()->delay_usec(BLOCKING_POLL_MSEC * 1000);
	}
	return _finish_build(job);
}

// build_from_mesh(), without blocking: checks progress once a frame (NOTIFICATION_INTERNAL_PROCESS),
// so the editor keeps running. Emits build_finished(built) when done; `built` is empty on failure.
void GodotiteBuilder::build_from_mesh_async(const Ref<ArrayMesh> &p_source_mesh) {
	ERR_FAIL_COND_MSG(async_active, "Godotite: an asynchronous build is already running on this builder.");
	ERR_FAIL_COND_MSG(!is_inside_tree(), "Godotite: build_from_mesh_async() needs the builder in the scene tree.");
	Ref<GodotiteBuildJob> job = _start_build(p_source_mesh);
	if (job.is_null()) {
		_async_finished(Dictionary());
		return;
	}
	async_job = job;
	async_active = true;
	set_process_internal(true);
}

// Starts the build on a worker thread and returns the job to poll, or null if there is nothing to build.
Ref<GodotiteBuildJob> GodotiteBuilder::_start_build(const Ref<ArrayMesh> &p_source_mesh) {
	if (p_source_mesh.is_null() || p_source_mesh->get_surface_count() == 0) {
		return Ref<GodotiteBuildJob>();
	}
	source_mesh = p_source_mesh;

	int64_t source_triangles = 0;
	for (int surface = 0; surface < p_source_mesh->get_surface_count(); surface++) {
		source_triangles += p_source_mesh->surface_get_array_index_len(surface) / 3;
	}
	cluster_target = resolved_min_cluster_triangles((int)source_triangles);
	build_started_usec = OS::get_singleton()->get_ticks_usec();
	progress_last_usec = build_started_usec;
	_progress(vformat("build starting: %d triangles, %d surface(s), %d per cluster%s", source_triangles,
					  p_source_mesh->get_surface_count(), cluster_target, min_cluster_triangles <= 0 ? " (derived)" : ""),
			true);

	Ref<GodotiteBuildJob> job;
	job.instantiate();
	job->start_build(p_source_mesh, (float)attribute_weight, (float)uv_distortion_weight, cluster_target,
			material_split_penalty, boundary_edge_weight, bridge_disconnected, bridge_jump_radius,
			CLUSTER_GROUP_SIZE, drop_small_components, drop_component_fraction, coarsen_seam_curves,
			coarsen_mesh_boundaries, uv_density_limit, include_tangents, (float)custom_attribute_weight,
			(float)color_attribute_weight, cell_triangles);
	return job;
}

// Prints what the build has reported since the last call: every stage and level message, and the step
// in progress (done/total) at most once per PROGRESS_INTERVAL_USEC.
void GodotiteBuilder::_report_progress(const Ref<GodotiteBuildJob> &p_job) {
	PackedStringArray messages = p_job->take_messages();
	for (int i = 0; i < messages.size(); i++) {
		_progress(messages[i], true);
	}
	String line = p_job->progress_line();
	if (!line.is_empty()) {
		_progress(line);
	}
}

// Collects a finished build: reports its last messages, then bakes the cluster meshes and packs the
// DAG, on this thread, since both create engine resources.
Dictionary GodotiteBuilder::_finish_build(const Ref<GodotiteBuildJob> &p_job) {
	String error = p_job->finish_build();
	_report_progress(p_job);
	if (!error.is_empty()) {
		ERR_PRINT("Godotite: the build failed: " + error);
		return Dictionary();
	}
	_progress("baking the remaining cluster meshes and packing", true);
	Dictionary packed_data = p_job->pack_dag();
	if (packed_data.is_empty()) {
		ERR_PRINT("Godotite: the native builder produced no DAG.");
		return Dictionary();
	}
	if (compress_vertices) {
		_progress("compressing cluster meshes", true);
		Array meshes = packed_data["meshes"];
		Vector2i kept = p_job->compress_meshes(meshes);
		_progress(vformat(String("compressed %d of %d cluster meshes, the coarsest and any tiny ones left as they ") +
								  "were; %d surfaces kept uncompressed, whose normals or tangents Godot's encoding gets wrong",
						  meshes.size() - kept.x, meshes.size(), kept.y),
				true);
	}
	Dictionary built;
	built["dag"] = _pack_dag_from_native(packed_data);
	built["materials"] = _collect_source_materials();
	_progress(vformat("build finished in %.1f s", double(OS::get_singleton()->get_ticks_usec() - build_started_usec) / 1000000.0), true);
	return built;
}

// Copies the native builder's flat arrays into a GodotiteDAG.
Ref<GodotiteDAG> GodotiteBuilder::_pack_dag_from_native(const Dictionary &p_data) {
	Ref<GodotiteDAG> packed;
	packed.instantiate();
	packed->fill(p_data);
	return packed;
}

// One material per source surface, so the runtime can bind the right one to each cluster surface.
TypedArray<Material> GodotiteBuilder::_collect_source_materials() const {
	TypedArray<Material> found;
	if (source_mesh.is_null()) {
		return found;
	}
	for (int surface = 0; surface < source_mesh->get_surface_count(); surface++) {
		found.push_back(source_mesh->surface_get_material(surface));
	}
	if (found.size() == 1 && Ref<Material>(found[0]).is_null()) {
		found[0] = _resolve_material();
	}
	return found;
}

// Makes a GodotiteLOD holding a built DAG (from build_from_mesh), ready to be packed as a scene.
GodotiteLOD *GodotiteBuilder::assemble_lod_node(const Dictionary &p_built) {
	GodotiteLOD *lod_node = memnew(GodotiteLOD);
	lod_node->set_name(LOD_NODE_NAME);
	Ref<GodotiteDAG> packed = p_built["dag"];
	lod_node->set_dag(packed);
	TypedArray<Material> materials = p_built["materials"];
	lod_node->set_materials(materials);
	lod_node->set_material(materials.size() > 1 ? Ref<Material>() : _resolve_material());
	return lod_node;
}

// --- Regenerate ---

// Builds the hierarchy from the source mesh in the background and publishes it to the output node,
// as Regenerate does. Warns and returns if a build is running.
void GodotiteBuilder::build_dag() {
	if (building) {
		WARN_PRINT("Godotite: a build is already running; wait for it to finish.");
		return;
	}
	// Always build from the current source, so Regenerate never silently uses a stale copy. A hidden
	// source may hold only its path, so this can load the mesh from disk first. Any Mesh, converted.
	Ref<ArrayMesh> mesh = to_array_mesh(resolve_source_mesh());
	if (mesh.is_null()) {
		ERR_PRINT("Godotite: no source mesh to build from; set Source to a MeshInstance3D, or generate its mesh first.");
		return;
	}
	ERR_FAIL_COND_MSG(!is_inside_tree(), "Godotite: Regenerate needs the builder in the scene tree.");
	// Set only after every check above: an error before the build starts must not leave the builder
	// believing one is running.
	building = true;
	async_regenerate = true;
	build_from_mesh_async(mesh);
}

// The end of build_from_mesh_async(): the rest of build_dag() when it was Regenerate, then the signal.
void GodotiteBuilder::_async_finished(const Dictionary &p_built) {
	if (async_regenerate) {
		async_regenerate = false;
		building = false;
		if (p_built.is_empty()) {
			ERR_PRINT("Godotite: build produced nothing; is the source mesh empty?");
		} else if (!is_inside_tree()) {
			// The editor kept running during the build, so the scene may have been closed meanwhile.
			WARN_PRINT("Godotite: the builder left the scene during the build; result discarded.");
		} else {
			_publish_to_lod_node(p_built);
			source_mesh.unref();
			mark_scene_unsaved();
		}
	}
	emit_signal("build_finished", p_built);
}

// --- OUTPUT: hand the built DAG to the runtime component ---

// Publishes a build to the output node, updating it in place so it keeps its place in the scene, its
// name and its settings; or, with none yet, makes one right after this node, named after the source.
void GodotiteBuilder::_publish_to_lod_node(const Dictionary &p_built) {
	GodotiteLOD *lod_node = get_output_node();
	// The LOD's first build: from here the LOD draws the mesh, so the source is hidden (below).
	bool first_build = lod_node == nullptr || (lod_node->get_dag().is_null() && lod_node->get_dag_file().is_empty());
	if (lod_node != nullptr) {
		lod_node->clear_rendering();
		// Taken out and put back where it was, so whatever watches for a LOD arriving in the scene
		// sees the new build, as it would a new node.
		Node *parent = lod_node->get_parent();
		int index = lod_node->get_index();
		parent->remove_child(lod_node);
		parent->add_child(lod_node);
		parent->move_child(lod_node, index);
		_set_editor_owner(lod_node);
	} else {
		Node *parent = get_parent();
		ERR_FAIL_NULL_MSG(parent, "Godotite: the builder has no parent to add the LOD node to.");
		lod_node = memnew(GodotiteLOD);
		MeshInstance3D *source_instance = get_source_node();
		lod_node->set_name(String(source_instance != nullptr ? source_instance->get_name() : get_name()) + "LOD");
		parent->add_child(lod_node, true);
		parent->move_child(lod_node, get_index() + 1);
		_set_editor_owner(lod_node);
		output = get_path_to(lod_node);
	}

	// The DAG is built from surface_get_arrays(), so every vertex, bounding sphere and error in it is
	// in the source's LOCAL space. Place the LOD node where the source is, or the clusters render
	// wherever its parent happens to be rather than on top of the mesh they came from.
	MeshInstance3D *source_node = get_source_node();
	if (source_node != nullptr) {
		lod_node->set_global_transform(source_node->get_global_transform());
	}

	Ref<GodotiteDAG> packed = p_built["dag"];
#ifdef TOOLS_ENABLED
	_save_dag_resource(packed, lod_node);
#endif
	// After saving, so the node refers to the DAG by its file.
	lod_node->set_dag(packed);
	TypedArray<Material> materials = p_built["materials"];
	lod_node->set_materials(materials);
	lod_node->set_material(materials.size() > 1 ? Ref<Material>() : _resolve_material());
	lod_node->refresh_rendering();
	lod_node->apply_material();

	if (first_build && source_node != nullptr && source_node->is_visible()) {
		source_node->set_visible(false);
		_progress(vformat("hid %s: its LOD draws it now; show it again to compare", String(source_node->get_name())), true);
	}

	// Both nodes' warnings may name the DAG (missing, or an old format); nothing else refreshes them.
	lod_node->update_configuration_warnings();
	update_configuration_warnings();

	Ref<GodotiteDAG> current = lod_node->get_dag();
	_progress(vformat("published %d clusters over %d levels to %s", current->get_cluster_count(),
					  current->get_levels()[current->get_root_index()] + 1, String(lod_node->get_name())),
			true);
}

// Generated nodes are only owned (and therefore only saved and visible in the Scene dock) when there
// is an edited scene to own them.
void GodotiteBuilder::_set_editor_owner(Node *p_node) {
#ifdef TOOLS_ENABLED
	if (Engine::get_singleton()->is_editor_hint() && get_tree() != nullptr) {
		p_node->set_owner(get_tree()->get_edited_scene_root());
	}
#endif
}

#ifdef TOOLS_ENABLED

// Writes the DAG (cluster geometry included) to its own binary `.res`, referred to from the scene by
// UID (GodotiteLOD dag_file). Without this the whole thing serialises INTO the scene as sub-resources.
//
// The file is chosen once, by _dag_target(), and kept: moving or renaming the scene or the node then
// changes nothing, and a rebuild of a missing file writes it where the scene expects it, under the
// UID it expects. take-over of the path (set_path with p_take_over) then save, rather than setting `resource_path` directly, which
// makes the editor try to re-save the resource whenever the scene is saved. Editor-only.
void GodotiteBuilder::_save_dag_resource(const Ref<GodotiteDAG> &p_packed, GodotiteLOD *p_lod_node) {
	if (!Engine::get_singleton()->is_editor_hint()) {
		return;
	}
	Node *root = get_tree()->get_edited_scene_root();
	if (root == nullptr || root->get_scene_file_path().is_empty()) {
		WARN_PRINT(vformat("Scene has never been saved, so the DAG stays embedded in it. Save the scene and Regenerate to move %d cluster meshes out.", p_packed->get_cluster_count()));
		return;
	}

	DagTarget target = _dag_target(p_lod_node, root);
	String path = target.path;
	ResourceUID::ID uid = target.uid;
	ResourceUID *uids = ResourceUID::get_singleton();
	// Never a UID another file already has (a copy of the DAG, say): Godot would warn of the duplicate
	// and could resolve the UID to either file.
	if (uids->has_id(uid) && uids->get_id_path(uid) != path && FileAccess::exists(uids->get_id_path(uid))) {
		uid = uids->create_id();
	}
	if (!DirAccess::dir_exists_absolute(path.get_base_dir())) {
		DirAccess::make_dir_recursive_absolute(path.get_base_dir());
	}
	p_packed->set_path(path, true);
	Error err = ResourceSaver::save(p_packed);
	if (err != OK) {
		ERR_PRINT(vformat("Could not save the DAG to %s (error %d); it will be embedded in the scene.", path, (int)err));
		return;
	}
	ResourceSaver::set_uid(path, uid);
	if (uids->has_id(uid)) {
		uids->set_id(uid, path);
	} else {
		uids->add_id(uid, path);
	}
	if (EditorInterface::get_singleton() != nullptr && EditorInterface::get_singleton()->get_resource_filesystem() != nullptr) {
		EditorInterface::get_singleton()->get_resource_filesystem()->update_file(path);
	}
	_progress(vformat("saved DAG (%d clusters, geometry included) to %s", p_packed->get_cluster_count(), path), true);
}

// Where a build's DAG is saved, and under which UID: dag_path if set; else the file the LOD already
// refers to, even if it is missing (a rebuild restores it, UID and all); else a new file in the DAG
// folder, named after the scene, the LOD and a new UID, which keeps names unique in one flat folder.
GodotiteBuilder::DagTarget GodotiteBuilder::_dag_target(GodotiteLOD *p_lod_node, Node *p_root) {
	ResourceUID *uids = ResourceUID::get_singleton();
	String path;
	if (!dag_path.is_empty()) {
		path = _uid_to_path(dag_path);
	} else if (!p_lod_node->get_dag_file().is_empty()) {
		path = p_lod_node->resolved_dag_path();
	}
	DagTarget target;
	if (!path.is_empty()) {
		ResourceUID::ID uid = ResourceLoader::exists(path) ? ResourceLoader::get_resource_uid(path) : ResourceUID::INVALID_ID;
		if (uid == ResourceUID::INVALID_ID && path == p_lod_node->resolved_dag_path() && p_lod_node->get_dag_file().begins_with("uid://")) {
			uid = uids->text_to_id(p_lod_node->get_dag_file());
		}
		if (uid == ResourceUID::INVALID_ID) {
			uid = uids->create_id();
		}
		target.path = path;
		target.uid = uid;
		return target;
	}

	ResourceUID::ID new_uid = uids->create_id();
	String folder = GLOBAL_GET(DAG_FOLDER_SETTING);
	if (folder.is_empty()) {
		folder = DEFAULT_DAG_FOLDER;
	}
	String file_name = vformat("%s_%s_%s.res", p_root->get_scene_file_path().get_file().get_basename(),
			String(p_lod_node->get_name()), uids->id_to_text(new_uid).trim_prefix("uid://"));
	target.path = folder.path_join(file_name);
	target.uid = new_uid;
	return target;
}

#endif // TOOLS_ENABLED

// A path from a file property, which may hold a UID.
String GodotiteBuilder::_uid_to_path(const String &p_value) {
	if (p_value.begins_with("uid://")) {
		ResourceUID *uids = ResourceUID::get_singleton();
		ResourceUID::ID id = uids->text_to_id(p_value);
		return uids->has_id(id) ? uids->get_id_path(id) : String();
	}
	return p_value;
}

// --- GodotiteUtil ---

// True for a mesh that lives in its own file, so a node can let go of it and load it again later.
// A mesh embedded in a scene has no file to come back from.
bool GodotiteBuilder::is_reloadable(const Ref<Mesh> &p_mesh) {
	return p_mesh.is_valid() && !p_mesh->get_path().is_empty() && !p_mesh->get_path().contains("::");
}

// Lets go of a node's mesh, keeping its path, if it can be loaded again. Returns true if released.
bool GodotiteBuilder::release_mesh(MeshInstance3D *p_node) {
	ERR_FAIL_NULL_V(p_node, false);
	if (!is_reloadable(p_node->get_mesh())) {
		return false;
	}
	p_node->set_meta(MESH_PATH_META, p_node->get_mesh()->get_path());
	p_node->set_mesh(Ref<Mesh>());
	return true;
}

// A node's mesh: the one it holds, or else the one its path names, loaded. Null if neither.
Ref<Mesh> GodotiteBuilder::resolve_mesh(MeshInstance3D *p_node) {
	ERR_FAIL_NULL_V(p_node, Ref<Mesh>());
	if (p_node->get_mesh().is_valid()) {
		return p_node->get_mesh();
	}
	String path = p_node->get_meta(MESH_PATH_META, "");
	if (path.is_empty() || !ResourceLoader::exists(path)) {
		return Ref<Mesh>();
	}
	return ResourceLoader::load(path);
}

// The mesh as an ArrayMesh, which building needs: itself if it is one, otherwise a copy of its
// triangle surfaces and their materials (for a PrimitiveMesh, or any other Mesh). Null for null.
Ref<ArrayMesh> GodotiteBuilder::to_array_mesh(const Ref<Mesh> &p_mesh) {
	if (p_mesh.is_null()) {
		return Ref<ArrayMesh>();
	}
	ArrayMesh *as_array_mesh = Object::cast_to<ArrayMesh>(p_mesh.ptr());
	if (as_array_mesh != nullptr) {
		return Ref<ArrayMesh>(as_array_mesh);
	}
	Ref<ArrayMesh> copy;
	copy.instantiate();
	for (int surface = 0; surface < p_mesh->get_surface_count(); surface++) {
		Array arrays = p_mesh->surface_get_arrays(surface);
		if (arrays.is_empty()) {
			continue;
		}
		copy->add_surface_from_arrays(Mesh::PRIMITIVE_TRIANGLES, arrays);
		copy->surface_set_material(copy->get_surface_count() - 1, p_mesh->surface_get_material(surface));
	}
	return copy;
}

// In the editor, flags the edited scene as changed, so its tab shows it unsaved and saving before
// running a scene includes it. Does nothing in a game.
void GodotiteBuilder::mark_scene_unsaved() {
#ifdef TOOLS_ENABLED
	if (Engine::get_singleton()->is_editor_hint() && EditorInterface::get_singleton() != nullptr) {
		EditorInterface::get_singleton()->mark_scene_as_unsaved();
	}
#endif
}
