/**************************************************************************/
/*  godotite_build_job.h                                                  */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

#pragma once

// ============================================================================================
// ERROR REPORTING SCHEME (applies to every header and .cpp under build/)
// ============================================================================================
// The engine builds with -fno-exceptions, and the C# code never throws on purpose: the only throws
// are bugs (index out of range, null deref) that the original surfaced through FinishBuild(). So:
//
// 1. Pipeline classes (GodotiteMesh, Simplifier, Clustering, DagBuilder, CellBuild, Compress) are
//    infallible by contract. A violated invariant is a bug: use ERR_FAIL_COND / ERR_FAIL_INDEX /
//    CRASH_COND as appropriate, with a safe early return.
// 2. The one expected failure is unreadable input: GodotiteMesh::read_surfaces() / parse(mesh, ...)
//    return `bool` (true on success) and fill a trailing `String &r_error` (left untouched on
//    success).
// 3. Anything that runs on the build thread and wants to fail the BUILD (cells, DAG, clustering,
//    the stage sequence in GodotiteBuildJob) calls `progress->fail(message)` on the shared
//    GodotiteBuildProgress and returns early. The first failure wins; callers poll
//    `progress->has_failed()` between stages and bail out. Code without a progress pointer
//    never fails the build.
// 4. GodotiteBuildJob::finish_build() joins the thread and returns progress.get_error(), the empty
//    String on success: exactly what C# FinishBuild() returned to GDScript.
// ============================================================================================

#include "godotite_cells.h"
#include "godotite_clustering.h"
#include "godotite_common.h"
#include "godotite_compress.h"
#include "godotite_dag_builder.h"
#include "godotite_mesh.h"
#include "godotite_simplifier.h"

#include "core/io/resource.h"
#include "core/math/vector2i.h"
#include "core/object/ref_counted.h"
#include "core/os/mutex.h"
#include "core/os/thread.h"
#include "core/string/ustring.h"
#include "core/templates/local_vector.h"
#include "core/variant/array.h"
#include "core/variant/dictionary.h"
#include "scene/resources/mesh.h"

#include <atomic>

// Ported from GodotiteNative.cs (BuildProgress)
/**
 * What a build on a worker thread tells the main thread: a queue of messages, each printed once,
 * and the step in progress as a done/total count. Thread-safe; the build writes, the builder polls.
 * Also carries the build's error (see the scheme above). A plain C++ class (not an Object):
 * GDScript reaches it only through GodotiteBuildJob.
 */
class GodotiteBuildProgress {
public:
	void message(const String &p_message);

	/** C# set GODOTITE_MEMORY_TRACE=1 to collect garbage fully before the report; there is no GC
	 * here, so the process's memory for appending to a progress message: " [N MB resident, peak
	 * M MB, engine K MB]" built from OS::get_static_memory_usage() / get_static_memory_peak_usage(). */
	static String memory();

	/** C# reported the .NET GC ConserveMemory setting. No equivalent: returns the empty String,
	 * and the caller skips the message when it is empty. */
	static String conserve_memory_note();

	void begin_step(const String &p_step, int p_total);
	void advance();
	void end_step();

	/** Messages reported since the last call, oldest first. */
	PackedStringArray take_messages();

	/** The step in progress as "step: done/total", or empty between steps. */
	String line() const;

	// --- failure (see the scheme at the top of this file) ---
	/** Records an error and logs it as a message. The first call wins; later ones are ignored. */
	void fail(const String &p_error);
	bool has_failed() const { return failed.load(); }
	String get_error() const;

private:
	mutable Mutex message_mutex;
	LocalVector<String> messages;
	mutable Mutex step_mutex;
	String step;
	int total = 0;
	std::atomic<int> done{ 0 };
	std::atomic<bool> failed{ false };
	mutable Mutex error_mutex;
	String error;
};

// Ported from GodotiteNative.cs (GodotiteNative)
/**
 * The script-facing surface of the native builder (C# GodotiteNative, renamed). Everything inside
 * is plain C++; this class exists only so GDScript can reach it.
 *
 * The builder runs a build with start_build, which reads the source on the calling thread and
 * runs every stage on a worker; polls is_building, take_messages and progress_line until it is
 * done; then calls finish_build and pack_dag on the main thread. The stages can also be called one
 * at a time, in order (parse, build_adjacency, build_leaf_groups, build_dag, pack_dag) on the
 * calling thread, which is what the profiling script does.
 *
 * THREADING: the build runs on its own `Thread`, NOT a WorkerThreadPool task. This is required,
 * not a preference: godotite::parallel_for runs serially when called from a pool thread
 * (on_pool_thread()), so a build hosted on the pool would lose all its parallelism. The C# did the
 * same (TaskCreationOptions.LongRunning). The main thread polls; the shared state is
 * `progress` (thread-safe), `building` (atomic) and `dag` (an atomic pointer, published by the
 * worker as soon as the DAG exists so bake_ready() can bake while the build continues).
 *
 * Bound to ClassDB with snake_case names (_bind_methods): start_build, bake_ready, is_building,
 * take_messages, progress_line, finish_build, parse, phase_timings, build_dag, pack_dag,
 * compress_meshes, level_stats, build_leaf_groups, resident_mb, peak_resident_mb,
 * reset_peak_resident, build_adjacency. make_leaves is internal (not bound).
 */
class GodotiteBuildJob : public RefCounted {
	GDCLASS(GodotiteBuildJob, RefCounted);

public:
	GodotiteBuildJob() {}
	~GodotiteBuildJob();

	/**
	 * Starts a whole build: reads the mesh here, since that is an engine call, then parses and
	 * builds the DAG on a worker thread. Poll is_building(), then call finish_build() and
	 * pack_dag(), both on the main thread. A null mesh is reported through finish_build().
	 */
	// C#: StartBuild (argument order is the C# order)
	void start_build(const Ref<Mesh> &p_mesh, float p_attribute_weight, float p_uv_distortion_weight,
			int p_min_cluster_triangles, double p_material_split_penalty, double p_boundary_edge_weight,
			bool p_bridge_disconnected, double p_bridge_jump_radius, int p_cluster_group_size,
			bool p_drop_small_components, double p_drop_component_fraction, bool p_coarsen_seam_curves,
			bool p_coarsen_mesh_boundaries, double p_uv_density_limit, bool p_include_tangents,
			float p_custom_attribute_weight, float p_color_attribute_weight, int p_cell_triangles);

	/** Bakes cluster meshes the running build has finished, oldest first, for up to p_budget_ms.
	 * Main thread only. Returns how many were baked (0 when no DAG exists yet). */
	int bake_ready(double p_budget_ms);

	/** True while a build started by start_build is still running. */
	bool is_building() const { return building.load(); }

	/** Progress messages reported since the last call, oldest first. */
	PackedStringArray take_messages() { return progress.take_messages(); }

	/** The step in progress as "step: done/total", or empty between steps. */
	String progress_line() const { return progress.line(); }

	/** Waits for the build and returns its error, or an empty string on success. Returns
	 * "no build was started" if start_build was never called. */
	String finish_build();

	/** Parses a mesh and keeps the result for subsequent calls (stage-by-stage use). A failure
	 * is reported through the return value: empty String on success, else the error. */
	String parse(const Ref<Mesh> &p_mesh, float p_attribute_weight, float p_uv_distortion_weight,
			bool p_include_tangents, float p_custom_attribute_weight);

	/** Per-phase timings from the last parse(): Dictionary of String -> double (ms). */
	Dictionary phase_timings() const;

	/** Builds the whole DAG from the leaf groups already grown by build_leaf_groups(). No-op if
	 * there are none. */
	void build_dag(int p_cluster_group_size, double p_material_split_penalty, double p_bridge_jump_radius,
			bool p_drop_small_components, double p_drop_component_fraction, bool p_coarsen_seam_curves,
			bool p_coarsen_mesh_boundaries, double p_uv_density_limit);

	/**
	 * Leaf geometry in parallel, one task per group (godotite::parallel_for_coarse); baking
	 * afterwards, serially and in group order. Empty groups are skipped. Appends the new leaf
	 * clusters (via dag->make_cluster, queued with dag->queue_bake in group order) to the result.
	 * Used by the chunked build (GodotiteCellBuild::leaves) and by build_dag. Its own function so
	 * the groups are unreachable once it returns.
	 */
	static LocalVector<GodotiteDagBuilder::Cluster *> make_leaves(const GodotiteMesh *p_mesh, GodotiteDagBuilder *p_dag,
			const LocalVector<LocalVector<int>> &p_groups, GodotiteBuildProgress *p_progress);

	/**
	 * The built hierarchy flattened into exactly the arrays GodotiteDAG stores, plus the cluster
	 * meshes (bakes whatever is still queued first). Empty Dictionary when there is no DAG or root.
	 * Keys and value types: cluster_count (int), root_index (int), levels / triangle_counts /
	 * child_offsets / child_counts / child_indices / surface_material_offsets /
	 * surface_material_counts / surface_materials (PackedInt32Array), errors / lod_radii /
	 * lod_inner_radii / parent_errors / parent_radii / parent_inner_radii (PackedFloat32Array;
	 * parent_errors of the root is +INF), lod_centers / parent_centers (PackedVector3Array),
	 * debug_channel (int), meshes (Array of Ref<ArrayMesh>).
	 */
	Dictionary pack_dag();

	/** Rebuilds pack_dag()'s cluster meshes with vertex compression, crack-free
	 * (GodotiteCompress). Main thread only. */
	Vector2i compress_meshes(const Array &p_meshes) { return GodotiteCompress::compress_meshes(p_meshes); }

	/** Per-level group statistics from the last build_dag() (see GodotiteDagBuilder::level_stats). */
	Array level_stats() const;

	/** Grows leaf groups. Settings come from GodotiteBuilder's exports. */
	void build_leaf_groups(int p_min_cluster_triangles, double p_material_split_penalty,
			double p_boundary_edge_weight, bool p_bridge_disconnected, double p_bridge_jump_radius);

	// Memory probes. C# used the process working set; here OS::get_static_memory_usage() and
	// get_static_memory_peak_usage() (engine allocations), in MB.
	static double resident_mb();
	static double peak_resident_mb();
	/** No portable equivalent (C# wrote /proc/self/clear_refs on Linux): a no-op. */
	static void reset_peak_resident() {}

	/** Builds triangle adjacency from the parsed mesh. */
	void build_adjacency() { mesh.build_triangle_adjacency(); }

protected:
	static void _bind_methods();

private:
	/** All of start_build's settings, copied for the worker thread. */
	struct BuildSettings {
		float attribute_weight = 0.0f;
		float uv_distortion_weight = 0.0f;
		int min_cluster_triangles = 0;
		double material_split_penalty = 0.0;
		double boundary_edge_weight = 0.0;
		bool bridge_disconnected = false;
		double bridge_jump_radius = 0.0;
		int cluster_group_size = 0;
		bool drop_small_components = false;
		double drop_component_fraction = 0.0;
		bool coarsen_seam_curves = false;
		bool coarsen_mesh_boundaries = false;
		double uv_density_limit = 0.0;
		bool include_tangents = false;
		float custom_attribute_weight = 0.0f;
		float color_attribute_weight = 0.0f;
		int cell_triangles = 0;
	};

	GodotiteMesh mesh;
	GodotiteBuildProgress progress;
	Thread build_thread;
	bool build_started = false;
	std::atomic<bool> building{ false };
	BuildSettings settings;

	GodotiteClustering *clustering = nullptr; // owned
	/** Published with release semantics by the worker (C# Volatile.Write), read by bake_ready().
	 * Owned by this job; replaced (and the old one deleted) only on the main thread, never while
	 * a build is running. */
	std::atomic<GodotiteDagBuilder *> dag{ nullptr };

	void set_dag(GodotiteDagBuilder *p_dag);

	/** Thread entry (Thread::Callback): userdata is the GodotiteBuildJob. Calls run_build() and
	 * clears `building`. */
	static void build_thread_func(void *p_userdata);

	/** The worker's body: the chunked build when cell_triangles > 0 and the source is bigger than
	 * that, else parse -> adjacency -> leaf groups -> DAG, each with its progress message and a
	 * progress.has_failed() check between stages. */
	void run_build();

	// Callbacks handed to GodotiteCellBuild (userdata = this GodotiteBuildJob).
	static GodotiteClustering *new_clustering_callback(void *p_job, GodotiteMesh *p_cell);
	static GodotiteDagBuilder *new_dag_callback(void *p_job, GodotiteMesh *p_cell);
	static void publish_callback(void *p_job, GodotiteDagBuilder *p_dag);
};
