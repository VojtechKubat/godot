/**************************************************************************/
/*  godotite_builder.h                                                    */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

#pragma once

// Ported from godotite_builder.gd and godotite_util.gd (GodotiteUtil's functions are static methods here)

#include "build/godotite_build_job.h"
#include "godotite_dag.h"
#include "godotite_lod.h"

#include "core/object/ref_counted.h"
#include "scene/3d/mesh_instance_3d.h"
#include "scene/3d/node_3d.h"
#include "scene/resources/material.h"
#include "scene/resources/mesh.h"

// Builds a mesh into a Godotite LOD hierarchy, in the editor, for a GodotiteLOD to draw.
//
// Set `source` to the MeshInstance3D holding the mesh and press Regenerate. The build runs in the
// background, with its progress in the output. The first build makes a GodotiteLOD next to this node,
// named after the source, and sets `output` to it; later builds update that node in place. The built
// GodotiteDAG is saved in the project's DAG folder (Project Settings, godotite/build/dag_folder), so the
// scene file stays small.
//
// Differences from the GDScript GodotiteBuilder:
// - No .NET is needed; native_problem() is kept for compatibility and always returns "".
// - build_from_mesh_async() cannot be awaited: it runs as a state machine driven by
//   NOTIFICATION_INTERNAL_PROCESS and emits `build_finished(built: Dictionary)` when done (an empty
//   Dictionary on failure). The node must be in the tree.
// - Dropped: create_debug_nodes and everything about per-cluster MeshInstance3D nodes.
// - GodotiteUtil's static functions live here (release_mesh, resolve_mesh, is_reloadable,
//   to_array_mesh, mark_scene_unsaved, get_mesh_path_meta for MESH_PATH_META).
class GodotiteBuilder : public Node3D {
	GDCLASS(GodotiteBuilder, Node3D);

public:
	// The project setting holding the folder new DAG files are saved in, and its default.
	static const char *const DAG_FOLDER_SETTING;
	static const char *const DEFAULT_DAG_FOLDER;
	// Metadata naming the file a MeshInstance3D's mesh can be loaded from, when the node does not hold the mesh.
	static const char *const MESH_PATH_META;
	// The distance within which the builder treats two vertex positions as the same.
	static constexpr double WELD_TOLERANCE = 0.001;

private:
	// The name of a LOD node the first build makes, before it is renamed after the source.
	static constexpr const char *LOD_NODE_NAME = "GodotiteLOD";
	// How many neighbouring clusters are merged, simplified and split again at each level: 4, as Nanite uses.
	static constexpr int CLUSTER_GROUP_SIZE = 4;
	// Shortest gap between progress lines, in microseconds.
	static constexpr int64_t PROGRESS_INTERVAL_USEC = 2000000;
	// Poll interval of the blocking build, in milliseconds.
	static constexpr int BLOCKING_POLL_MSEC = 20;
	// Time per frame spent baking finished cluster meshes during an async build.
	static constexpr double ASYNC_BAKE_MSEC = 4.0;
	// Cluster count the derivation aims for, and the range it may pick a size from.
	static constexpr int DERIVED_TARGET_CLUSTERS = 1000;
	static constexpr int DERIVED_MIN_CLUSTER_TRIANGLES = 4096;
	static constexpr int DERIVED_MAX_CLUSTER_TRIANGLES = 8192;

	// --- Exported properties ---
	NodePath source;
	NodePath output;
	String dag_path;
	Ref<Material> material;
	int min_cluster_triangles = 4096;
	int cell_triangles = 4000000;
	double material_split_penalty = 0.05;
	double boundary_edge_weight = 0.05;
	double attribute_weight = 8.0;
	double uv_distortion_weight = 1.0;
	double uv_density_limit = 4.0;
	double custom_attribute_weight = 0.5;
	double color_attribute_weight = -1.0;
	bool coarsen_seam_curves = true;
	bool coarsen_mesh_boundaries = true;
	bool bridge_disconnected = true;
	double bridge_jump_radius = 1.0;
	bool drop_small_components = true;
	double drop_component_fraction = 0.25;
	bool compress_vertices = true;
	bool include_tangents = true;

	// --- Build state ---
	int64_t progress_last_usec = 0;
	int64_t build_started_usec = 0;
	// True while a background build (Regenerate) is running, so a second press cannot start another.
	bool building = false;
	// The mesh being built, for its materials; let go once the build is published.
	Ref<Mesh> source_mesh;
	// Cluster size in force for the current build.
	int cluster_target = 4096;
	// The state machine of build_from_mesh_async().
	Ref<GodotiteBuildJob> async_job;
	bool async_active = false;
	bool async_regenerate = false;
	ObjectID watched_source_id;

	void _progress(const String &p_message, bool p_force = false);
	void _watch_source();
	void _sync_source_mesh();
	Ref<Material> _resolve_material() const;
	void _trigger_regeneration();

	Ref<GodotiteBuildJob> _start_build(const Ref<ArrayMesh> &p_source_mesh);
	void _report_progress(const Ref<GodotiteBuildJob> &p_job);
	Dictionary _finish_build(const Ref<GodotiteBuildJob> &p_job);
	Ref<GodotiteDAG> _pack_dag_from_native(const Dictionary &p_data);
	TypedArray<Material> _collect_source_materials() const;
	void _async_finished(const Dictionary &p_built);
	void _publish_to_lod_node(const Dictionary &p_built);
	void _set_editor_owner(Node *p_node);
#ifdef TOOLS_ENABLED
	struct DagTarget {
		String path;
		ResourceUID::ID uid = ResourceUID::INVALID_ID;
	};
	void _save_dag_resource(const Ref<GodotiteDAG> &p_packed, GodotiteLOD *p_lod_node);
	DagTarget _dag_target(GodotiteLOD *p_lod_node, Node *p_root);
#endif
	static String _uid_to_path(const String &p_value);

protected:
	static void _bind_methods();
	void _notification(int p_what);

public:
	static void register_project_settings();

	// --- Properties ---
	void set_source(const NodePath &p_value);
	NodePath get_source() const { return source; }
	void set_output(const NodePath &p_value) { output = p_value; }
	NodePath get_output() const { return output; }
	void set_dag_path(const String &p_value) { dag_path = p_value; }
	String get_dag_path() const { return dag_path; }
	void set_material(const Ref<Material> &p_value) { material = p_value; }
	Ref<Material> get_material() const { return material; }
	void set_min_cluster_triangles(int p_value) { min_cluster_triangles = MAX(p_value, 0); }
	int get_min_cluster_triangles() const { return min_cluster_triangles; }
	void set_cell_triangles(int p_value) { cell_triangles = MAX(p_value, 0); }
	int get_cell_triangles() const { return cell_triangles; }
	void set_material_split_penalty(double p_value) { material_split_penalty = p_value; }
	double get_material_split_penalty() const { return material_split_penalty; }
	void set_boundary_edge_weight(double p_value) { boundary_edge_weight = p_value; }
	double get_boundary_edge_weight() const { return boundary_edge_weight; }
	void set_attribute_weight(double p_value) { attribute_weight = p_value; }
	double get_attribute_weight() const { return attribute_weight; }
	void set_uv_distortion_weight(double p_value) { uv_distortion_weight = p_value; }
	double get_uv_distortion_weight() const { return uv_distortion_weight; }
	void set_uv_density_limit(double p_value) { uv_density_limit = p_value; }
	double get_uv_density_limit() const { return uv_density_limit; }
	void set_custom_attribute_weight(double p_value) { custom_attribute_weight = p_value; }
	double get_custom_attribute_weight() const { return custom_attribute_weight; }
	void set_color_attribute_weight(double p_value) { color_attribute_weight = p_value; }
	double get_color_attribute_weight() const { return color_attribute_weight; }
	void set_coarsen_seam_curves(bool p_value) { coarsen_seam_curves = p_value; }
	bool is_coarsen_seam_curves() const { return coarsen_seam_curves; }
	void set_coarsen_mesh_boundaries(bool p_value) { coarsen_mesh_boundaries = p_value; }
	bool is_coarsen_mesh_boundaries() const { return coarsen_mesh_boundaries; }
	void set_bridge_disconnected(bool p_value) { bridge_disconnected = p_value; }
	bool is_bridge_disconnected() const { return bridge_disconnected; }
	void set_bridge_jump_radius(double p_value) { bridge_jump_radius = p_value; }
	double get_bridge_jump_radius() const { return bridge_jump_radius; }
	void set_drop_small_components(bool p_value) { drop_small_components = p_value; }
	bool is_drop_small_components() const { return drop_small_components; }
	void set_drop_component_fraction(double p_value) { drop_component_fraction = p_value; }
	double get_drop_component_fraction() const { return drop_component_fraction; }
	void set_compress_vertices(bool p_value) { compress_vertices = p_value; }
	bool is_compress_vertices() const { return compress_vertices; }
	void set_include_tangents(bool p_value) { include_tangents = p_value; }
	bool is_include_tangents() const { return include_tangents; }
	Callable get_regenerate_action();

	// --- Nodes and mesh ---
	Ref<Mesh> resolve_source_mesh() const;
	MeshInstance3D *get_source_node() const;
	GodotiteLOD *get_output_node() const;

	PackedStringArray get_configuration_warnings() const override;

	// Why this project cannot build. Kept for compatibility with the .NET version: always "".
	static String native_problem() { return String(); }

	int resolved_min_cluster_triangles(int p_triangle_count) const;

	// Builds a LOD hierarchy from a mesh and returns it (blocking): the packed DAG ("dag") and the
	// source materials ("materials"), or an empty Dictionary if the mesh is empty.
	Dictionary build_from_mesh(const Ref<ArrayMesh> &p_source_mesh);
	// Non-blocking build_from_mesh(): emits build_finished(built) when done. Needs the node in the tree.
	void build_from_mesh_async(const Ref<ArrayMesh> &p_source_mesh);
	GodotiteLOD *assemble_lod_node(const Dictionary &p_built);
	// Builds from the source mesh in the background and publishes to the output node (Regenerate).
	void build_dag();

	// --- GodotiteUtil ---
	static bool is_reloadable(const Ref<Mesh> &p_mesh);
	static bool release_mesh(MeshInstance3D *p_node);
	static Ref<Mesh> resolve_mesh(MeshInstance3D *p_node);
	static Ref<ArrayMesh> to_array_mesh(const Ref<Mesh> &p_mesh);
	static void mark_scene_unsaved();
	static String get_mesh_path_meta() { return MESH_PATH_META; }
};
