/**************************************************************************/
/*  godotite_lod.h                                                        */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

#pragma once

// Ported from godotite_lod.gd

#include "godotite_dag.h"

#include "core/templates/local_vector.h"
#include "scene/3d/node_3d.h"
#include "scene/resources/material.h"

class Camera3D;

// Draws a large mesh at the detail the screen needs, from a GodotiteDAG.
//
// Every frame it chooses, from the camera, the coarsest clusters whose error stays under the error
// threshold on screen. Clusters are drawn as RenderingServer instances (there are no cluster
// nodes in the C++ port; the GDScript NODES backend and use_rendering_server are gone).
class GodotiteLOD : public Node3D {
	GDCLASS(GodotiteLOD, Node3D);

public:
	// The project setting holding the error threshold every node without its own uses.
	static const char *const ERROR_THRESHOLD_SETTING;
	static constexpr double DEFAULT_ERROR_THRESHOLD = 2.0;
	// Clamp on the distance used to project error, so a cluster containing the view point does not
	// divide by zero and select as if infinitely detailed.
	static constexpr double MIN_PROJECTION_DISTANCE = 0.01;

private:
	// Coarsest the budget may drive the threshold.
	static constexpr double BUDGET_SCALE_FLOOR = 0.02;
	// How much of the remaining budget error the controller corrects each frame (proportional).
	static constexpr double BUDGET_GAIN = 0.3;
	// Largest fraction the threshold scale may move in one frame.
	static constexpr double BUDGET_MAX_STEP = 0.05;
	// Fraction of the budget below which the controller starts relaxing again.
	static constexpr double BUDGET_DEADBAND = 0.75;
	// Frames of drawn_surfaces averaged before the controller reacts.
	static constexpr double BUDGET_SMOOTHING_FRAMES = 8;
	// Refine/merge passes select_cut_incremental() will run before giving up.
	static constexpr int MAX_INCREMENTAL_PASSES = 16;
	// Slack value meaning "evaluate this cluster on the next incremental pass".
	static constexpr float NEEDS_RETEST = -1.0f;
	// How often the editor preview may re-cut while the camera is moving.
	static constexpr int EDITOR_PREVIEW_HZ = 15;

	// Set by set_global_error_threshold(), replacing the project setting for this run; NaN when unset.
	static double _global_error_threshold;

	// --- Exported properties ---
	Ref<GodotiteDAG> dag;
	String dag_file_path;
	String dag_file;
	double error_threshold = 0.0;
	bool auto_update = true;
	bool incremental_selection = true;
	int draw_call_budget = 0;
	bool editor_preview = true;
	uint32_t layers = 1;
	TypedArray<Material> materials;
	Ref<Material> material;

	// --- Rendering state ---
	// One server instance per cluster (invalid RID where a cluster has no mesh). The mesh references
	// keep the ArrayMeshes (the instances' bases) alive.
	LocalVector<RID> _instances;
	LocalVector<Ref<Mesh>> _meshes;
	bool _tree_visible = true;

	// Which clusters are currently drawn. THE source of truth for is_drawn().
	LocalVector<uint8_t> _visible;

	// The cut drawn by the last selection, so the next one can clear it without touching every
	// cluster. _drawn_valid goes false whenever something else changes visibility behind our back.
	LocalVector<int32_t> _drawn;
	bool _drawn_valid = false;

	// cluster -> the clusters of the group it was folded into, in CSR layout (the range of cluster c is
	// _parent_list[_parent_offsets[c] .. _parent_offsets[c + 1])). Derived from child_indices at bind
	// time. Needed only by the incremental selector.
	LocalVector<int32_t> _parent_offsets;
	LocalVector<int32_t> _parent_list;

	// How far the view point may still move before a drawn cluster's decision could change.
	LocalVector<float> _slack;
	Vector3 _last_view;
	double _last_threshold = -1.0;
	double _last_scale = -1.0;
	// How far the view point may still move before ANY cluster in the cut could change decision.
	double _slack_floor = 0.0;
	// Camera travel accumulated while the floor held, owed to every cluster's slack on the next pass.
	double _pending_travel = 0.0;

	// The incremental cut: an insertion-ordered set (the GDScript Dictionary's order is preserved).
	// _cut_order holds members in insertion order with -1 tombstones for erased ones; _cut_pos maps a
	// cluster to its slot in _cut_order, or -1 when it is not a member.
	LocalVector<int32_t> _cut_order;
	LocalVector<int32_t> _cut_pos;
	LocalVector<int32_t> _cut_snapshot;

	// select_cut() scratch: generation-stamped "visited" marks and the descent stack.
	LocalVector<uint32_t> _visit_stamp;
	uint32_t _visit_generation = 0;
	LocalVector<int32_t> _stack;

	// Draw-call budget controller.
	double _budget_scale = 1.0;
	bool _budget_exhausted = false;
	double _budget_average = 0.0;

	// Stats for the last selection.
	int64_t drawn_clusters = 0;
	int64_t drawn_surfaces = 0;
	int64_t drawn_triangles = 0;
	int64_t last_visited = 0;
	int64_t last_select_usec = 0;
	int64_t _full_detail_triangles = -1;

	// The threshold of the selection in progress, resolved once per selection.
	double _threshold = DEFAULT_ERROR_THRESHOLD;

	Transform3D _editor_camera;
	uint64_t _editor_next_usec = 0;

	bool _selectable() const;
	void _bind_dag();
	void _build_parent_map();
	void _adopt_rendering_server();
	void _free_instances();
	void _apply_layers();
	void _set_cluster_visible(int p_index, bool p_value);
	void _hide_all();
	void _load_dag_file();
	void _update_editor_preview();
	void _update_budget_scale();
	void _process_tick();

	double _shell_distance(const Vector3 &p_view_point, const Vector3 &p_center, double p_outer, double p_inner) const;
	double _projected_error(const GodotiteDAG *p_dag, int p_index, const Vector3 &p_view_point) const;
	double _projected_parent_error(const GodotiteDAG *p_dag, int p_index, const Vector3 &p_view_point) const;
	double _decision_slack(int p_index, const Vector3 &p_local_view, double p_error_scale) const;

	_FORCE_INLINE_ bool _cut_has(int p_index) const { return _cut_pos[p_index] >= 0; }
	void _cut_add(int p_index);
	void _cut_erase(int p_index);
	void _cut_take_snapshot();
	void _cut_clear();

protected:
	static void _bind_methods();
	void _notification(int p_what);
	void _validate_property(PropertyInfo &p_property) const;

public:
	static void register_project_settings();

	static double get_global_error_threshold();
	static void set_global_error_threshold(double p_value);
	static String resolve_dag_reference(const String &p_file, const String &p_fallback_path);

	// Properties.
	void set_dag(const Ref<GodotiteDAG> &p_dag);
	Ref<GodotiteDAG> get_dag() const { return dag; }
	void set_dag_file_path(const String &p_path) { dag_file_path = p_path; }
	String get_dag_file_path() const { return dag_file_path; }
	void set_dag_file(const String &p_file);
	String get_dag_file() const { return dag_file; }
	void set_error_threshold(double p_value) { error_threshold = p_value; }
	double get_error_threshold() const { return error_threshold; }
	void set_auto_update(bool p_value) { auto_update = p_value; }
	bool is_auto_update() const { return auto_update; }
	void set_incremental_selection(bool p_value) { incremental_selection = p_value; }
	bool is_incremental_selection() const { return incremental_selection; }
	void set_draw_call_budget(int p_value) { draw_call_budget = p_value; }
	int get_draw_call_budget() const { return draw_call_budget; }
	void set_editor_preview(bool p_value) { editor_preview = p_value; }
	bool is_editor_preview() const { return editor_preview; }
	void set_layers(uint32_t p_layers);
	uint32_t get_layers() const { return layers; }
	void set_materials(const TypedArray<Material> &p_materials);
	TypedArray<Material> get_materials() const { return materials; }
	void set_material(const Ref<Material> &p_material);
	Ref<Material> get_material() const { return material; }

	// Stats (read-only).
	int64_t get_drawn_clusters() const { return drawn_clusters; }
	int64_t get_drawn_surfaces() const { return drawn_surfaces; }
	int64_t get_drawn_triangles() const { return drawn_triangles; }
	int64_t get_last_visited() const { return last_visited; }
	int64_t get_last_select_usec() const { return last_select_usec; }

	double effective_error_threshold() const;
	PackedStringArray get_configuration_warnings() const override;

	String resolved_dag_path() const;
	bool is_dag_missing() const;
	String missing_dag_message() const;

	void refresh_rendering();
	void clear_rendering();
	bool is_drawn_state_ready() const;
	bool cluster_is_renderable(int p_index) const;
	Ref<Mesh> cluster_mesh(int p_index) const;
	void apply_material();

	double projected_error(int p_index, const Vector3 &p_view_point) const;
	double projected_parent_error(int p_index, const Vector3 &p_view_point) const;

	void select_cut(const Vector3 &p_view_point, double p_error_scale = 1.0);
	void select_cut_incremental(const Vector3 &p_view_point, double p_error_scale = 1.0);
	void select_cut_flat(const Vector3 &p_view_point, double p_error_scale = 1.0);
	void select_cut_for_camera(Camera3D *p_camera);
	double screen_error_scale(Camera3D *p_camera) const;
	Camera3D *get_active_camera() const;

	int64_t full_detail_triangles();
	bool is_drawn(int p_index) const;

	GodotiteLOD();
};
