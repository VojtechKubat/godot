/**************************************************************************/
/*  godotite_dag_builder.h                                                */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

#pragma once

#include "godotite_common.h"
#include "godotite_mesh.h"
#include "godotite_simplifier.h"

#include "core/math/aabb.h"
#include "core/math/vector2.h"
#include "core/math/vector3.h"
#include "core/os/mutex.h"
#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"
#include "core/templates/hashfuncs.h"
#include "core/templates/local_vector.h"
#include "core/variant/array.h"
#include "scene/resources/mesh.h"

class GodotiteBuildProgress;

// Ported from GodotiteDag.cs (renamed GodotiteDagBuilder: GodotiteDAG is the runtime resource).
/**
 * Cluster hierarchy construction: group, merge, simplify, re-split, level by level, until one root
 * remains.
 *
 * The invariants that make a cut work are established here, not in the simplifier:
 *
 *   * every cluster out of one group carries the SAME error and the SAME bounding shell, so two
 *     clusters of a group reach the same LOD decision without communicating and a group is never
 *     half-refined;
 *   * error is clamped monotonic up the DAG, so the parent-vs-own comparison has exactly one
 *     solution per root-to-leaf path, which is what makes a cut a cut;
 *   * a parent's shell CONTAINS every child's shell, which is what keeps projected error
 *     monotonic as well.
 *
 * OWNERSHIP: clusters are heap objects (memnew) shared by pointer (a child is listed by every
 * cluster of its parent group, and the chunked build moves clusters between builds), and every
 * cluster ever created by make_cluster() is owned by this builder (`arena`) and freed in its
 * destructor. Never memdelete a Cluster yourself. The builder does NOT own the GodotiteMesh it
 * points at; use_mesh() switches it, and the pointed-to mesh need only live while build_cluster_dag
 * runs (see custom_format / debug_channel below).
 */
class GodotiteDagBuilder {
public:
	typedef GodotiteSimplifier::Triangle Triangle;
	typedef GodotiteSimplifier::Edge Edge;

	/** One surface's vertex and index arrays, ready for ArrayMesh::add_surface_from_arrays.
	 * One surface per material present: clusters are deliberately NOT material-homogeneous.
	 * Position comes from the welded pool and attributes from the triangle's own corners, which is
	 * how an attribute discontinuity survives into the output. Packed arrays so that bake() can hand
	 * them to the engine without a copy. An EMPTY array stands for the C# null (a surface always
	 * has at least one vertex). */
	struct PreparedSurface {
		int material = 0;
		PackedVector3Array positions;
		PackedVector3Array normals;
		PackedVector2Array uvs; // empty when the mesh has no UVs
		PackedFloat32Array tangents; // empty when the mesh has no tangents
		/** Per custom channel, then colour, four floats per vertex, or empty where the mesh has none. */
		PackedFloat32Array custom[GodotiteMesh::CHANNEL_COUNT];
		PackedInt32Array indices;
	};

	struct Cluster {
		// Both are released once the next level has been built from them (release()); after that
		// only triangle_count remains.
		LocalVector<Triangle> triangles;
		LocalVector<Edge> boundary_edges;
		int triangle_count = 0;
		int level = 0;
		/** Children, shared by every cluster of the same group. Not owned (see arena). */
		LocalVector<Cluster *> children;
		Ref<ArrayMesh> mesh;
		LocalVector<int> surface_materials;
		// Baked into the mesh's debug channel by bake(); held here because baking happens after the
		// cluster is made, not during.
		double debug_error_fraction = 0.0;
		// Mesh arrays built by make_cluster, off the main thread, and consumed by bake().
		LocalVector<PreparedSurface> prepared;
		bool has_prepared = false; // C#: Prepared != null

		/** Drops the triangles and boundary once the level above is built: its groups
		 * simplify their own copies, and packing needs only the count. */
		void release() {
			triangles.reset();
			boundary_edges.reset();
		}

		// Describe the simplification that PRODUCED this cluster, shared identically across the
		// group it came from. Leaves carry error 0: they are the source geometry.
		double error = 0.0;
		Vector3 lod_center;
		// Doubles through all the child-folding arithmetic, truncated to float32 only when packed
		// into the DAG resource, so rounding does not compound level after level.
		double lod_radius = 0.0;
		double lod_inner_radius = 0.0;

		// The coarser alternative that would replace this cluster. INF on the root, so the root
		// always passes "parent is too coarse".
		double parent_error = std::numeric_limits<double>::infinity();
		Vector3 parent_center;
		double parent_radius = 0.0;
		double parent_inner_radius = 0.0;
	};

	/** Smallest sphere enclosing two spheres (C# tuple (Vector3 Center, float Radius)). */
	struct Sphere {
		Vector3 center;
		float radius = 0.0f;
	};

	int cluster_group_size = 4;
	/** Target triangles per cluster, used to decide how many parts a group re-splits into. */
	int min_cluster_triangles = 4096;
	/**
	 * Double, not float, and this is load-bearing. In double, 1.0 - clamp(0.05 * 4.0) is exactly
	 * 0.8, while 0.05f * 4.0 gives 0.7999999970197678. Group members are chosen with a strict
	 * greater-than, so the exact value keeps the first and the float one switches, which changed
	 * 47 of 300 groups at the leaf level alone.
	 */
	double material_split_penalty = 0.05;
	double bridge_jump_radius = 1.0;
	bool drop_small_components = true;
	double drop_component_fraction = 0.25;
	bool coarsen_seam_curves = true;
	bool coarsen_mesh_boundaries = false;
	double uv_density_limit = 4.0;
	bool bridging_active = false;

	Cluster *root = nullptr;
	/** Clusters ordered leaves first, which IS the numbering in the packed DAG. */
	LocalVector<Cluster *> ordered;

	/** Per-level group shape, recorded during the build: an Array of Dictionaries with keys
	 * clusters_in, clusters_out, groups, triangles_in, triangles_out, group_sizes (Array of int). */
	Array level_stats;

	/** Where to report progress, if anywhere. Read from another thread. Not owned. */
	GodotiteBuildProgress *progress = nullptr;

	/** For a cell of a chunked build: stop once a level is down to this many triangles, or stops
	 * shrinking, and leave its clusters in `top` rather than making a root. 0 builds to the root. */
	int stop_at_triangles = 0;
	LocalVector<Cluster *> top;

	/** Prefixed to each level's progress, to say which cell it belongs to. */
	String level_label;

	explicit GodotiteDagBuilder(GodotiteMesh *p_mesh);
	~GodotiteDagBuilder();

	/** Switches the mesh the clusters index: each cell of a chunked build has its own, and the
	 * merge another. Also snapshots the mesh's custom_format and debug_channel() (see below).
	 * DEVIATION: the C# read these from the live mesh at bake time; here the mesh may already be
	 * freed by then (a cell's mesh is freed once the cell is done), and the values are identical
	 * across all meshes of one build. */
	void use_mesh(GodotiteMesh *p_mesh);

	/** The custom channel the baked clusters carry their debug data in (snapshot, see use_mesh). */
	int debug_channel() const { return debug_channel_value; }

	// --- bake queue ---
	// Clusters awaiting bake(), in the order they were made. The build runs off the main thread
	// and ArrayMesh creation must not, so the main thread bakes them as the build goes
	// (bake_ready) and at the end (bake_queued), in the order they would have happened inline,
	// which is all the debug-hue counter needs to stay identical. Thread-safe queue (C#
	// ConcurrentQueue): producer is the build thread, consumer the main thread.

	void queue_bake(Cluster *p_cluster);

	/** Bakes queued clusters, in order, until the queue is empty or p_budget_ms has passed
	 * (OS ticks). Main thread only. Returns how many it baked. */
	int bake_ready(double p_budget_ms);

	/** Bakes every queued cluster, in order. Main thread only. */
	void bake_queued();

	// --- geometry helpers ---

	static int64_t edge_key(int p_a, int p_b) { return GodotiteMesh::edge_key(p_a, p_b); }

	/**
	 * The edges a triangle set does not close: those with one of its triangles, and non-manifold
	 * edges with fewer of its triangles than the level's mesh has (p_level_counts, the mesh's
	 * non_manifold_edges; null or empty means none). Both must stay where they are while the set is
	 * simplified, since triangles outside the set use them too. Result in first-seen edge order.
	 */
	static LocalVector<Edge> compute_boundary_edges(const LocalVector<Triangle> &p_triangles,
			const GodotiteMesh::EdgeKeyMap<int> *p_level_counts = nullptr);

	/** Approximate minimal enclosing sphere (Ritter): two passes, linear. The radius accumulates
	 * in DOUBLE while the centre stays a float32 Vector3 (the radius itself is returned by
	 * measure_shell, not here). */
	Vector3 enclosing_sphere_center(const LocalVector<Triangle> &p_triangles) const;

	/** Outer (x) and inner (y) radius of the shell around `center` containing these triangles.
	 * Outer is a max over VERTICES, inner a min over TRIANGLES (point_triangle_distance). */
	Vector2 measure_shell(const Vector3 &p_center, const LocalVector<Triangle> &p_triangles) const;

	/** Closest distance from a point to a triangle, by region test on the plane basis. The dot
	 * products come out of float32 vector maths, but every combination of them is done in DOUBLE. */
	static float point_triangle_distance(const Vector3 &p_point, const Vector3 &p_a, const Vector3 &p_b,
			const Vector3 &p_c);

	/** Smallest sphere enclosing two spheres. */
	static Sphere merge_spheres(const Vector3 &p_center_a, double p_radius_a, const Vector3 &p_center_b,
			double p_radius_b);

	AABB aabb_from_triangles(const LocalVector<Triangle> &p_triangles) const;

	// --- cluster construction ---

	/**
	 * Builds a cluster's geometry, bounds and mesh arrays, but NOT its ArrayMesh: call bake() for
	 * that. Split so everything expensive can run on worker threads while baking stays serial.
	 * Thread-safe (the new cluster is registered in the arena under a mutex).
	 * p_error_fraction is the cluster's error relative to its own diameter, 0..1, for the debug views.
	 * p_triangles and p_children are taken by value: std::move them in.
	 */
	// C#: MakeCluster
	Cluster *make_cluster(LocalVector<Triangle> p_triangles, int p_level, LocalVector<Cluster *> p_children,
			double p_error_fraction = 0.0);

	/** Turns a cluster's prepared arrays into its ArrayMesh. Main thread only, and in a fixed
	 * order: see make_cluster. Advances the debug-hue counter (cluster_ordinal). Uses the debug
	 * channel and custom formats snapshotted by use_mesh. If !has_prepared, prepares them first. */
	void bake(Cluster *p_cluster);

	// --- grouping ---

	/** For each cluster, neighbour index -> boundary edges shared with it. Insertion order of
	 * each inner map IS the neighbour first-seen order and matters (tie-breaks in group_clusters). */
	LocalVector<HashMap<int, int>> build_cluster_adjacency(const LocalVector<Cluster *> &p_clusters);

	/**
	 * Greedily gathers clusters into adjacent groups, always taking the unused cluster sharing the
	 * most boundary edges with the group so far. A group that runs out of candidates is simply
	 * smaller; even a lone cluster forms a group of one and still gets simplified.
	 */
	LocalVector<LocalVector<int>> group_clusters(const LocalVector<Cluster *> &p_clusters,
			const LocalVector<HashMap<int, int>> &p_neighbours);

	/** Rebuilds the mesh boundary (mesh->mesh_boundary_edges and non_manifold_edges) from the
	 * union of these clusters' triangles: one incident triangle across the whole level means
	 * nothing is on the other side. Public: the chunked build calls it for the merge. */
	void recompute_mesh_boundary_edges(const LocalVector<Cluster *> &p_clusters);

	/**
	 * Builds the DAG from the given leaf (or cell-top) clusters, level by level until one
	 * remains, queueing every new cluster for baking. Sets `root` and `ordered`, or, when
	 * stop_at_triangles > 0, `top`. p_clusters is taken by value: std::move it in. Failure is
	 * reported through progress->fail() (see godotite_build_job.h).
	 */
	void build_cluster_dag(LocalVector<Cluster *> p_clusters);

	/** The C# forced a full compacting GC here. No-op in C++; kept so call sites port 1:1. */
	static void collect_garbage() {}

private:
	/** Result of one group's simplification, produced on a worker and consumed in group order. */
	struct GroupResult {
		LocalVector<Cluster *> clusters;
		LocalVector<Cluster *> children;
		double error = 0.0;
		Vector3 center;
		double radius = 0.0;
		double inner_radius = 0.0;
		LocalVector<int> rejects;
	};

	/** A corner's attributes as raw bits, which is what SurfaceTool.Index() welds on.
	 * Tangent bits are all zero when the mesh carries none. Custom channels are folded into one
	 * 64-bit hash of their bits (custom_hash). (C# record struct CornerKey.) */
	struct CornerKey {
		int px = 0, py = 0, pz = 0;
		int nx = 0, ny = 0, nz = 0;
		int u = 0, v = 0;
		int tx = 0, ty = 0, tz = 0, tw = 0;
		int64_t custom = 0;

		bool operator==(const CornerKey &p_other) const {
			return px == p_other.px && py == p_other.py && pz == p_other.pz && nx == p_other.nx &&
					ny == p_other.ny && nz == p_other.nz && u == p_other.u && v == p_other.v &&
					tx == p_other.tx && ty == p_other.ty && tz == p_other.tz && tw == p_other.tw &&
					custom == p_other.custom;
		}
		uint32_t hash() const {
			uint32_t h = hash_murmur3_one_32((uint32_t)px);
			h = hash_murmur3_one_32((uint32_t)py, h);
			h = hash_murmur3_one_32((uint32_t)pz, h);
			h = hash_murmur3_one_32((uint32_t)nx, h);
			h = hash_murmur3_one_32((uint32_t)ny, h);
			h = hash_murmur3_one_32((uint32_t)nz, h);
			h = hash_murmur3_one_32((uint32_t)u, h);
			h = hash_murmur3_one_32((uint32_t)v, h);
			h = hash_murmur3_one_32((uint32_t)tx, h);
			h = hash_murmur3_one_32((uint32_t)ty, h);
			h = hash_murmur3_one_32((uint32_t)tz, h);
			h = hash_murmur3_one_32((uint32_t)tw, h);
			h = hash_murmur3_one_64((uint64_t)custom, h);
			return hash_fmix32(h);
		}
	};

	GodotiteMesh *mesh = nullptr;
	/** Snapshot of mesh->custom_format and mesh->debug_channel() taken by use_mesh(). */
	int custom_format[GodotiteMesh::CHANNEL_COUNT] = { -1, -1, -1, -1, -1 };
	int debug_channel_value = -1;

	/** Counts clusters as they are built, to give each a distinct debug hue. Baking order is
	 * deterministic, so the colouring is too. */
	int cluster_ordinal = 0;

	// Bake queue: FIFO guarded by a mutex; bake_queue_head is the index of the next entry to bake
	// (compact the vector when it empties).
	Mutex bake_mutex;
	LocalVector<Cluster *> bake_queue;
	uint32_t bake_queue_head = 0;

	// Every cluster ever made, for ownership (freed in the destructor).
	Mutex arena_mutex;
	LocalVector<Cluster *> arena;

	/** clamp((int)MathF.Round(value * 255), 0, 255). NOTE: MathF.Round without a mode is banker's
	 * rounding (half to even): use std::nearbyintf, also for the RGBA8 custom-channel conversion
	 * in bake(). */
	static uint8_t unorm8(float p_value);

	/** One surface per material present, sorted by material, corners welded when position, normal
	 * and UV (and tangent, custom hash) are identical bit for bit and numbered in first-seen order. */
	LocalVector<PreparedSurface> prepare_surfaces(const LocalVector<Triangle> &p_triangles) const;

	/** FNV-1a over the bits of a corner's custom channel and colour values. */
	int64_t custom_hash(int p_corner) const;

	/** Nearest still-unused cluster to any member, by bounding-sphere centre, and only within
	 * reach (bridge_jump_radius). Returns -1 for none. */
	int nearest_unused_cluster(const LocalVector<Cluster *> &p_clusters, const LocalVector<int> &p_group,
			const LocalVector<bool> &p_used) const;

	/** Every child's triangles in one list, in group order. A copy: the simplifier edits the
	 * group's list in place and must not reach the children's. */
	static LocalVector<Triangle> merge_triangles(const LocalVector<Cluster *> &p_children);

	/** Splits into spatially coherent parts by sorting centroids along the longest AABB axis.
	 * The original position rides along as a tie-break, making the sort stable by construction
	 * (std::sort with a (value, position) comparer). */
	LocalVector<LocalVector<Triangle>> split_triangles(const LocalVector<Triangle> &p_triangles, int p_count) const;

	/**
	 * Drops whole connected pieces below p_max_radius, decided from the geometry present in THIS
	 * call. A piece touching an edge another group holds the other side of continues outside this
	 * call. Returns the radius of the largest piece dropped (0.0 if none). r_survivors is filled
	 * ONLY when the return value is > 0.0 (C# aliased the input otherwise): the caller must keep
	 * using p_triangles when 0.0 is returned.
	 */
	double drop_small(const LocalVector<Triangle> &p_triangles, double p_max_radius,
			const LocalVector<Edge> &p_locked_edges, LocalVector<Triangle> &r_survivors) const;

	/** Connected pieces by shared EDGE, union-find; labels are the rank of each component by
	 * lowest triangle index. */
	static LocalVector<int> label_local_components(const LocalVector<Triangle> &p_triangles);
	static void join_on_edge(GodotiteMesh::EdgeKeyMap<int> &r_first_on_edge, LocalVector<int> &r_parent, int64_t p_key,
			int p_triangle);
	static int find(LocalVector<int> &r_parent, int p_t);

	/** Every component's radius (farthest vertex from its triangles' mean centroid) in two passes. */
	LocalVector<double> component_radii(const LocalVector<Triangle> &p_triangles, const LocalVector<int> &p_labels,
			int p_component_count) const;

	/** How many clusters a group's simplified geometry should be re-split into. The clamp is the
	 * progress guarantee: a group of g clusters must yield fewer than g. Rounds half away from zero. */
	int split_count_for(int p_triangle_count, int p_group_size) const;

	/** Simplifies one group and builds its clusters. Runs on worker threads in parallel. */
	GroupResult build_group(const LocalVector<int> &p_group, const LocalVector<Cluster *> &p_clusters);

	// Helpers of enclosing_sphere_center / measure_shell.
	static void expand(Vector3 &r_center, double &r_radius, const Vector3 &p_position);
	Vector3 farthest_from(const Vector3 &p_point, const LocalVector<Triangle> &p_triangles) const;
	static void consider(const Vector3 &p_point, const Vector3 &p_candidate, Vector3 &r_best, float &r_best_distance);

	static bool is_equal_approx(double p_a, double p_b);
	static bool is_zero_approx(double p_value);
	static bool is_equal_approx(float p_a, float p_b);
	static bool is_zero_approx(float p_value);

	static void tally(GodotiteMesh::EdgeKeyMap<int> &r_counts, GodotiteMesh::EdgeKeyMap<Edge> &r_edges,
			LocalVector<int64_t> &r_order, int p_a, int p_b);

	/** Set GODOTITE_REJECTS=1 to log, per level, how many collapses were applied and why the rest
	 * were refused. Reads the environment once (function-local static). */
	static bool log_rejects();
	static String reject_summary(const LocalVector<GroupResult> &p_results);

	/** Clusters ordered leaves first: sorted by level with ties broken by discovery order (DFS
	 * with an explicit stack from `root`, children pushed in order). Fills `ordered`. */
	void collect_leaves_first();
};
