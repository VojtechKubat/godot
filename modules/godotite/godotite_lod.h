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
class DirectionalLight3D;
class GodotiteMeasure;
class GodotiteValidate;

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
	static const char *const FAR_SHADOW_PROXY_ERROR_SETTING;
	static constexpr double DEFAULT_FAR_SHADOW_PROXY_ERROR = 1.0;
	// Clamp on the distance used to project error, so a cluster containing the view point does not
	// divide by zero and select as if infinitely detailed.
	static constexpr double MIN_PROJECTION_DISTANCE = 0.01;

	// How a debug colour material (create_cluster_debug_material()) tints the clusters. The values are
	// pushed straight into the shader's `color_mode` uniform, so the order is part of the contract.
	enum ColorMode {
		COLOR_MODE_NONE, // Leave the material's own colour alone.
		COLOR_MODE_CLUSTER, // A distinct hue per cluster. The "which cluster am I looking at" view.
		COLOR_MODE_LEVEL, // Hue by LOD level, so a mixed cut shows where detail changes.
		COLOR_MODE_ERROR, // Blue (accurate) to red (coarse), by the cluster's simplification error.
	};

	// Which clusters Apply Debug View shows.
	enum DebugView {
		DEBUG_VIEW_CUT, // A valid mixed-LOD cut, selected from debug_view_point against the error threshold.
		DEBUG_VIEW_LEVEL, // Only clusters at debug_level. A level may not cover the whole mesh.
		DEBUG_VIEW_ALL, // Every cluster at once, all levels overlapping.
	};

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
	// Set by set_global_far_shadow_proxy_error(); NaN when unset.
	static double _global_far_shadow_proxy_error;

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
	ColorMode color_mode = COLOR_MODE_CLUSTER;
	double color_saturation = 0.45;
	double color_value = 1.0;
	DebugView debug_view = DEBUG_VIEW_CUT;
	int debug_level = 0;
	Vector3 debug_view_point;
	bool far_shadow_proxy = true;
	double far_shadow_proxy_error = 0.0;

	// --- Rendering state ---
	// One server instance per cluster (invalid RID where a cluster has no mesh). The mesh references
	// keep the ArrayMeshes (the instances' bases) alive.
	LocalVector<RID> _instances;
	LocalVector<Ref<Mesh>> _meshes;
	bool _tree_visible = true;

	// Far shadow proxy: a second, camera-independent set of server instances that casts shadows
	// only into the split a DirectionalLight3D keeps in its far shadow cache. It shows the static
	// cut of every cluster whose error is at most `effective_far_shadow_proxy_error()` metres, while
	// the camera's cut is left out of that split. The kept split then neither goes stale when the
	// camera's cut changes nor renders detail finer than its texels.
	LocalVector<RID> _proxy_instances;
	LocalVector<int32_t> _proxy_clusters;
	double _proxy_built_error = -1.0; // Negative while no proxy is built.
	int64_t _proxy_triangles = 0;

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

	// The full-detail vertices Measure Error measures at most, evenly spaced: enough for a max and
	// percentiles that hold, few enough that a large mesh measures in seconds.
	static constexpr int MEASURE_SAMPLES = 20000;

	// True while Validate DAG or Measure Error runs: they work across several frames, during which
	// selection and the editor preview must not change the cut under them, nor a second press start
	// another. Exactly one of the two tool objects exists while it is set.
	bool _tool_running = false;
	GodotiteValidate *_validator = nullptr;
	GodotiteMeasure *_measure = nullptr;
	uint64_t _tool_started_msec = 0;

	bool _selectable() const;
	void _bind_dag();
	void _build_parent_map();
	void _adopt_rendering_server();
	void _free_instances();
	void _apply_layers();
	void _apply_instance_material(RID p_instance, int p_index);
	void _rebuild_far_shadow_proxy();
	void _free_far_shadow_proxy();
	void _update_far_shadow_proxy_if_needed();
	void _set_cluster_visible(int p_index, bool p_value);
	void _hide_all();
	void _set_all_visible(bool p_value);
	void _show_level(int p_level);
	void _apply_debug_view_uniforms();
	Vector<Ref<ShaderMaterial>> _debug_materials() const;
	bool _begin_tool(const String &p_tool_name);
	void _tool_step();
	void _tool_end();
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
	static double get_global_far_shadow_proxy_error();
	static void set_global_far_shadow_proxy_error(double p_value);
	static double estimate_far_cache_texel_size(DirectionalLight3D *p_light, Camera3D *p_camera, int p_atlas_size = 0);
	static String resolve_dag_reference(const String &p_file, const String &p_fallback_path);

	// Debug materials, built in code since a module has no res:// files: the cluster colour shader
	// (tools/cluster_debug.gdshader) and the graybox checker (tools/graybox_checker.gdshader), with the
	// settings of the addon's cluster_debug.tres and graybox_checker.tres.
	static Ref<ShaderMaterial> create_cluster_debug_material();
	static Ref<ShaderMaterial> create_graybox_checker_material();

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
	void set_far_shadow_proxy(bool p_value);
	bool is_far_shadow_proxy() const { return far_shadow_proxy; }
	void set_far_shadow_proxy_error(double p_value);
	double get_far_shadow_proxy_error() const { return far_shadow_proxy_error; }
	double effective_far_shadow_proxy_error() const;
	int get_far_shadow_proxy_clusters() const { return (int)_proxy_clusters.size(); }
	int64_t get_far_shadow_proxy_triangles() const { return _proxy_triangles; }
	uint32_t get_layers() const { return layers; }
	void set_materials(const TypedArray<Material> &p_materials);
	TypedArray<Material> get_materials() const { return materials; }
	void set_material(const Ref<Material> &p_material);
	Ref<Material> get_material() const { return material; }

	// Debug.
	void set_color_mode(ColorMode p_mode);
	ColorMode get_color_mode() const { return color_mode; }
	void set_color_saturation(double p_value) { color_saturation = p_value; }
	double get_color_saturation() const { return color_saturation; }
	void set_color_value(double p_value) { color_value = p_value; }
	double get_color_value() const { return color_value; }
	void set_debug_view(DebugView p_view) { debug_view = p_view; }
	DebugView get_debug_view() const { return debug_view; }
	void set_debug_level(int p_level) { debug_level = p_level; }
	int get_debug_level() const { return debug_level; }
	void set_debug_view_point(const Vector3 &p_point) { debug_view_point = p_point; }
	Vector3 get_debug_view_point() const { return debug_view_point; }

	// The inspector's tool buttons: Callables onto the methods below.
	Callable get_apply_debug_view_action() const;
	Callable get_validate_action() const;
	Callable get_measure_action() const;

	// Shows the clusters Debug View picks and prints a summary: what the Apply Debug View button does.
	void apply_debug_view();
	// Checks the DAG (see GodotiteValidate) and prints the report: what the Validate DAG button does.
	// Works over several frames, one check per frame, with a progress line before each.
	void validate_dag();
	// Sweeps the error threshold from the active camera and prints the measured screen error against
	// triangles and draw calls (see GodotiteMeasure): what the Measure Error button does. One
	// threshold per frame. Restores the threshold afterwards, but leaves a cut selected.
	void measure_error();
	bool is_tool_running() const { return _tool_running; }
	// Brings the debug colour material up to date: Color Mode, Color Saturation and Color Value, and the
	// DAG's levels and errors. Called when they change.
	void apply_cluster_colors();
	// What is drawn, as one line: clusters, triangles, and whether it is a valid cut (every part of the
	// mesh drawn exactly once).
	String debug_view_summary() const;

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
	~GodotiteLOD();
};

VARIANT_ENUM_CAST(GodotiteLOD::ColorMode);
VARIANT_ENUM_CAST(GodotiteLOD::DebugView);
