/**************************************************************************/
/*  godotite_mesh.h                                                       */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

#pragma once

#include "godotite_common.h"

#include "core/math/vector2.h"
#include "core/math/vector3.h"
#include "core/math/vector3i.h"
#include "core/string/ustring.h"
#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"
#include "core/templates/local_vector.h"
#include "scene/resources/mesh.h"

// Conventions used by all headers under build/ (see godotite_build_job.h for the error scheme):
// * `int` is the C# `int` (32 bit), `int64_t` the C# `long`.
// * A C# `new T[n]` is zero filled: use LocalVector::resize_initialized(n) for it, not resize(n)
//   (resize() leaves trivial types uninitialised).
// * Containers are returned by value (LocalVector and HashMap have move constructors).

// Ported from GodotiteMesh.cs (the `partial class GodotiteMesh` in GodotiteCells.cs is declared here
// too; its members are DEFINED in godotite_cells.cpp and are marked "cells.cpp" below).
/**
 * Parsed source geometry plus everything derived from it that stays valid for the whole build:
 * welded positions, per-corner attributes, seam classification, feature sizes
 * and the error quadrics.
 *
 * This is a plain C++ class, not a Godot object. The per-position data is laid out as flat arrays
 * indexed by position rather than as dictionaries, and that layout is most of the speedup.
 *
 * Quadrics are accumulated once from the ORIGINAL faces and never rebuilt, so a collapse at level 8
 * is still priced against the source surface and the source mapping rather than against level 7's
 * already-damaged one.
 */
class GodotiteMesh {
public:
	/** Absolute tolerance for welding positions. GodotiteBuilder.WELD_TOLERANCE must match:
	 * the validator reads that copy to recognise welded vertices. */
	static constexpr float WELD_TOLERANCE = 0.001f;

	/** Largest UV separation a seam is priced at. Beyond this the discontinuity is simply
	 * "a seam", and widening it further says nothing about how bad erasing it would be. */
	static constexpr float MAX_SEAM_UV_GAP = 1.0f;

	struct Triangle {
		/** Welded position indices. */
		int i0 = 0, i1 = 0, i2 = 0;
		/** Per-corner attribute indices, parallel to i0/i1/i2, so a seam keeps a different
		 * attribute on each side. */
		int c0 = 0, c1 = 0, c2 = 0;
		/** Source surface this triangle came from. */
		int material = 0;
		/** Stable identity, assigned at parse. */
		int index = 0;

		bool is_degenerate() const { return i0 == i1 || i1 == i2 || i2 == i0; }
	};

	// --- source geometry ---
	LocalVector<Vector3> positions;
	LocalVector<Vector3> corner_normals;

	/** Each corner's source surface, which is its material. A collapse adopting a corner at
	 * a position shared by several surfaces takes one of its triangle's own surface: another's
	 * carries that surface's attributes, which on a shoreline were the water's zero blend weights,
	 * and drew the land black. */
	LocalVector<int> corner_material;
	LocalVector<Vector2> corner_uvs;

	/** Tangent per corner, four floats each (xyz and the bitangent sign w), when has_tangents.
	 * Fixed at parse time, from the source or generated over the whole mesh, so every cluster that
	 * shares a corner agrees on it and normal maps show no seams at cluster borders. */
	LocalVector<float> corner_tangents;
	bool has_tangents = false;

	/** Godot's four custom vertex channels, CUSTOM0-3: four values per corner each, carried
	 * exactly like a UV: per corner, picked rather than blended when a collapse removes a vertex,
	 * and priced in the collapse cost. Material blend weights are the motivating use. */
	static constexpr int CUSTOM_CHANNEL_COUNT = 4;

	/** The source's vertex colour rides along as a fifth channel of the same kind, after the
	 * four custom ones: carried per corner, a seam where it changes, and priced like them. */
	static constexpr int COLOR_CHANNEL = 4;
	static constexpr int CHANNEL_COUNT = 5;

	/** Per channel: its values, four floats per corner, or empty when no surface has it. */
	LocalVector<float> corner_custom[CHANNEL_COUNT];

	/** Per channel: Godot's ArrayCustomFormat to write it back in (RGBA8 unorm (0) or
	 * RGBA float (7)), CUSTOM_COLOR for the colour channel, or -1 when absent. */
	int custom_format[CHANNEL_COUNT] = { -1, -1, -1, -1, -1 };

	bool has_custom() const {
		for (int c = 0; c < CHANNEL_COUNT; c++) {
			if (custom_format[c] >= 0) {
				return true;
			}
		}
		return false;
	}

	/**
	 * The custom channel the cluster meshes carry their debug data in (material tag, cluster hue,
	 * level and error, for the debug views), or -1 when the source uses all four. The highest one
	 * the source leaves free.
	 */
	int debug_channel() const {
		return custom_format[3] < 0 ? 3 : custom_format[2] < 0 ? 2 :
				custom_format[1] < 0 ? 1 :
				custom_format[0] < 0 ? 0 :
									   -1;
	}

	LocalVector<Triangle> triangles;
	bool source_has_uvs = false;
	int surface_count = 0;

	// --- derived, per position ---
	/** True where the corners meeting a position genuinely disagree. Seams are pinned
	 * during simplification, so over-reporting them directly costs detail. */
	LocalVector<bool> is_seam;
	/** The single corner at a position, or -1 when it is a seam and therefore ambiguous. */
	LocalVector<int> position_corner;
	/** Every corner at a position, flattened; index with position_corner_start. */
	LocalVector<int> position_corners;
	LocalVector<int> position_corner_start;
	/** Mean length of the edges meeting each position: the local feature size. */
	LocalVector<float> local_edge_length;
	/** Squared cost of destroying the discontinuity at a seam position; 0 elsewhere. */
	LocalVector<double> seam_error;

	/**
	 * Mean source edge length, the scale attribute error is expressed in.
	 * Double, not float, because it feeds a squared term: storing it as float32 moved seam errors
	 * in their seventh digit, which on a value of 1.3e7 is an absolute difference of over 1.
	 */
	double attribute_length = 1.0;

	/**
	 * Hasher for edge keys, and not an optimisation: without it the build does not finish.
	 * (C# EdgeKeyComparer: IEqualityComparer<long>.) An edge key is `lo + (hi << 32)` where lo and
	 * hi are two vertex indices that a locally-numbered mesh keeps numerically close, and a plain
	 * XOR-fold of the halves collapses hundreds of thousands of edges onto a handful of buckets.
	 * Used as the Hasher template argument: HashMap<int64_t, V, EdgeKeyComparer>.
	 */
	struct EdgeKeyComparer {
		/** splitmix64's finaliser, which avalanches every input bit. Returns the low 32 bits. */
		static _FORCE_INLINE_ uint32_t hash(int64_t p_key) {
			uint64_t x = (uint64_t)p_key;
			x ^= x >> 30;
			x *= 0xbf58476d1ce4e5b9ULL;
			x ^= x >> 27;
			x *= 0x94d049bb133111ebULL;
			x ^= x >> 31;
			return (uint32_t)x;
		}
	};

	typedef HashSet<int64_t, EdgeKeyComparer> EdgeKeySet;
	template <typename V>
	using EdgeKeyMap = HashMap<int64_t, V, EdgeKeyComparer>;

	/** Edge keys with a single incident triangle in the WHOLE mesh, as opposed to merely in
	 * the group being simplified. That distinction is what separates a genuine open boundary from a
	 * cluster interface.
	 *
	 * Filled by the DAG build, per level, from the geometry at that level, not here. */
	EdgeKeySet mesh_boundary_edges;

	/**
	 * Edges with three or more triangles in the level's mesh, and how many: non-manifold edges,
	 * such as a shoreline where land, sea floor and water meet. An edge is locked in any triangle
	 * set holding fewer of its triangles than this, which for an ordinary edge, two, is the plain
	 * boundary rule (GodotiteDagBuilder::compute_boundary_edges).
	 *
	 * Filled for the source mesh with its adjacency, then per level with the mesh boundary.
	 */
	EdgeKeyMap<int> non_manifold_edges;

	// --- quadrics ---
	// Stored as floats, each position's quadric relative to its own origin: the position itself,
	// and for UV quadrics also the UV of its representative corner. Coefficients are accumulated
	// in double and rounded once; evaluation is in double, each endpoint's quadric in its own frame.

	/** 10 coefficients per position, relative to the position. */
	LocalVector<float> base_quadrics;
	/** 30 per position: 15 for U then 15 for V, relative to the position and to the UV
	 * of its representative corner (uv_origins). Empty when the source has no UVs or UV distortion
	 * is switched off. */
	LocalVector<float> uv_quadrics;

	/** Per-phase timings from the last parse(), for finding where the port is slow. Keys in
	 * insertion order: read_surfaces, classify_seams, position_incidence, mean_edge_length,
	 * seam_error, uv_quadrics, base_quadrics. */
	HashMap<String, double> phase_ms;

	// --- constants for custom channel formats ---
	// Godot's custom-channel format bits (Mesh::ARRAY_FORMAT_CUSTOM0_SHIFT and so on), and the two
	// formats carried through: RGBA8 unorm, and RGBA float.
	static constexpr int CUSTOM_SHIFT = 13;
	static constexpr int CUSTOM_BITS = 3;
	static constexpr int64_t CUSTOM_MASK = 7;
	static constexpr int CUSTOM_RGBA8_UNORM = 0;
	static constexpr int CUSTOM_RGBA_FLOAT = 7;
	/** Not a Godot format: marks the colour channel, written back as ARRAY_COLOR. */
	static constexpr int CUSTOM_COLOR = 100;

	/** Canonical key for the edge between two positions: the smaller index in the low 32
	 * bits, the larger in the high, so (a, b) and (b, a) are the same edge. */
	static _FORCE_INLINE_ int64_t edge_key(int p_a, int p_b) {
		int lo = MIN(p_a, p_b);
		int hi = MAX(p_a, p_b);
		return int64_t(lo) + (int64_t(hi) << 32);
	}

	/**
	 * Builds the whole model from a mesh: read_surfaces() then parse(). Returns false and sets
	 * r_error when the mesh cannot be read.
	 */
	// C#: Parse(Mesh, ...)
	bool parse(const Ref<Mesh> &p_mesh, float p_attribute_weight, float p_uv_distortion_weight,
			bool p_include_tangents, float p_custom_weight, String &r_error);

	/**
	 * Copies the mesh's surface arrays out of the engine. The only engine call in parsing, split
	 * out so it can happen on the main thread while everything after it runs on a worker.
	 * Returns false (r_error set) for a null mesh. A custom channel in a format other than
	 * RGBA8 unorm / RGBA float is dropped with a WARN_PRINT, as C# GD.PushWarning did.
	 */
	bool read_surfaces(const Ref<Mesh> &p_mesh, String &r_error);

	/** Parses the surfaces read by read_surfaces(). No engine calls. A negative
	 * p_color_weight prices vertex colour like the custom channels. */
	// C#: Parse(float, float, bool, float, float colorWeight = -1)
	void parse(float p_attribute_weight, float p_uv_distortion_weight, bool p_include_tangents,
			float p_custom_weight, float p_color_weight = -1.0f);

	/**
	 * Welds corners into positions and returns each corner's position, setting `positions`.
	 * Positions are numbered in order of their first corner and that is part of the output, since
	 * every later stage breaks ties by position index. Quantised with round-half-away-from-zero
	 * (std::round, i.e. C# MidpointRounding.AwayFromZero; never rint/banker's rounding): fixed
	 * because a coordinate landing on .5 welds differently under each mode. Parallel with 2^WELD_BUCKET_BITS hash buckets, see C#.
	 */
	LocalVector<int> weld_positions(const LocalVector<Vector3> &p_vertices);

	/**
	 * The scale to price attribute damage at, around this position. Attribute error is
	 * dimensionless and has to be converted into the quadric's units of squared world distance.
	 */
	double attribute_scale_at(int p_position) const;

	/** How far apart two corners' attributes are: normal, UV (clamped) and custom channels.
	 * A seam's spread is the largest of these between its corners. */
	double corner_gap(int p_a, int p_b) const;

	/**
	 * What collapsing `removed` onto `kept` destroys of the discontinuity at `removed`, as squared
	 * error: the jumps between its corners that no longer exist once each corner has become its
	 * match at `kept` (match_corners), two corners becoming one, or one with no match at all.
	 * Nothing off a seam, nothing along a seam (the snap's cost covers it).
	 */
	double lost_seam_error(int p_removed, int p_kept) const;

	/** v^T (Q[a] + Q[b]) v for homogeneous v: the error of collapsing edge (a, b) onto v.
	 * Each quadric is evaluated in its own position's frame. */
	double quadric_error_at(int p_a, int p_b, const Vector3 &p_v) const {
		return base_quadric_at(p_a, p_v) + base_quadric_at(p_b, p_v);
	}

	/** Squared texture-coordinate error of snapping edge (a, b) onto `target`. */
	double uv_error_at(int p_a, int p_b, int p_target) const;

	/** The largest difference between two corners in any custom channel or colour value. */
	float custom_gap(int p_a, int p_b) const;

	/**
	 * Squared custom-attribute error of snapping edge (a, b) onto `target`: the removed vertex's
	 * custom values and vertex colour are replaced by the survivor's, so the difference between
	 * them is what shows. Scaled to world units like the UV error, by custom weight, and the
	 * vertex colour by its own weight.
	 */
	double custom_error_at(int p_a, int p_b, int p_target) const;

	/** What it costs to collapse edge (i0, i1) onto `target`: how far the surface moves,
	 * plus how far the texture slides and the custom attributes change. */
	double snap_cost(int p_i0, int p_i1, int p_target) const {
		return quadric_error_at(p_i0, p_i1, positions[p_target]) + uv_error_at(p_i0, p_i1, p_target) +
				custom_error_at(p_i0, p_i1, p_target);
	}

	/** Cost of collapsing edge (i0, i1) onto `target`: the snap, plus the discontinuity
	 * destroyed at the end removed (lost_seam_error). */
	double collapse_cost_onto(int p_i0, int p_i1, int p_target) const {
		return snap_cost(p_i0, p_i1, p_target) + lost_seam_error(p_target == p_i0 ? p_i1 : p_i0, p_target);
	}

	/** Cost of collapsing edge (i0, i1): the cheaper of its two directions. */
	double collapse_cost(int p_i0, int p_i1) const {
		return MIN(collapse_cost_onto(p_i0, p_i1, p_i0), collapse_cost_onto(p_i0, p_i1, p_i1));
	}

	// --- triangle adjacency ---

	/** Neighbour lists in CSR form: triangle t's neighbours are
	 * adjacency_items[adjacency_start[t] .. adjacency_start[t + 1]]. */
	LocalVector<int> adjacency_start;
	LocalVector<int> adjacency_items;

	/** Frees the adjacency once leaf clustering, its only reader, is done. */
	void release_adjacency() {
		adjacency_start.reset();
		adjacency_items.reset();
	}

	/**
	 * Two triangles are adjacent when they share an edge. An edge with more than two incident
	 * triangles makes every pair of them adjacent. ORDER IS PART OF THE CONTRACT: neighbours are
	 * listed by the distinct edges of the triangle in first-occurrence order, each edge's other
	 * triangles ascending, each neighbour once (see C# comments). Also fills non_manifold_edges.
	 */
	void build_triangle_adjacency();

	/** Writes the three half-edges of triangle (i0, i1, i2) from `h` on, in edge order
	 * (i0, i1), (i1, i2), (i2, i0), each as its lower and upper position. */
	static void set_half_edges(int p_i0, int p_i1, int p_i2, int p_h, int *r_lower, int *r_upper);

	/**
	 * Groups half-edges under their lower position and sorts each group by (upper position,
	 * half-edge index), groups in parallel. Returns `upper << 32 | h` per half-edge;
	 * position v's group is [r_group_start[v], r_group_start[v + 1]). Within a group, each run of
	 * equal upper position is one edge, its half-edges ascending. Insertion sort per group.
	 */
	static LocalVector<int64_t> group_half_edges(int p_position_count, const LocalVector<int> &p_lower,
			const LocalVector<int> &p_upper, LocalVector<int> &r_group_start);

	Vector3 triangle_normal(int p_i0, int p_i1, int p_i2) const {
		Vector3 v0 = positions[p_i0];
		return (positions[p_i1] - v0).cross(positions[p_i2] - v0).normalized();
	}

	// ======================================================================================
	// The chunked build's side of the parsed mesh (partial class in GodotiteCells.cs).
	// Everything in this section is DEFINED in godotite_cells.cpp (marked "cells.cpp").
	// ======================================================================================

	/** Per position, true where a neighbouring cell of a chunked build shares it: it must
	 * never move. Empty outside a cell. */
	LocalVector<bool> pinned;

	/** For a cell, the band or the merge: each position's and corner's number in the whole
	 * mesh. Empty for a mesh parsed whole. */
	LocalVector<int> global_position;
	LocalVector<int> global_corner;

	// cells.cpp
	int source_triangle_count() const;

	/** Frees the source arrays once every cell has been parsed from them. */
	void release_source() { source.reset(); }

	/** What a chunked build decides over the whole mesh before any cell. Triangles and
	 * corners are numbered as an unchunked parse numbers them: surface by surface, in source order. */
	struct CellPlan {
		LocalVector<int> surface_corner_offset;
		LocalVector<int> surface_triangle_offset;
		/** Each corner's welded position over the whole mesh, and each position's
		 * coordinates: its first corner's, as an unchunked weld gives. */
		LocalVector<int> corner_position;
		LocalVector<Vector3> positions;
		/** Positions used by triangles of more than one cell. */
		LocalVector<bool> border;
		int border_count = 0;
		/** Each cell's triangles, ascending. */
		LocalVector<LocalVector<int>> cells;
		/** Every triangle touching a border position, ascending. */
		LocalVector<int> band;
		double attribute_length = 1.0;
		bool source_has_uvs = false;
	};

	/** The pre-pass: welding, the cells, the border and the band. Also generates the
	 * tangents of surfaces that came without them, in the source arrays, since a cell would see
	 * only its own side of a corner's triangles. */
	// cells.cpp
	CellPlan plan_cells(int p_cell_triangles, bool p_include_tangents);

	/**
	 * The given triangles of the whole mesh, ascending, parsed as a mesh of their own: a cell or the
	 * band. Corners keep their source order, and every vertex its welded position's coordinates,
	 * so it welds exactly as the whole mesh does. Returns a heap mesh (memnew) the caller owns
	 * and must memdelete.
	 */
	// cells.cpp
	GodotiteMesh *sub_mesh(const LocalVector<int> &p_triangles, const CellPlan &p_plan, float p_attribute_weight,
			float p_uv_distortion_weight, bool p_include_tangents, float p_custom_weight, float p_color_weight);

	/** Positions with their per-position data and every corner at them, numbered as in
	 * the whole mesh: what one cell, or the band, gives the merge. */
	struct MeshPart {
		LocalVector<int> positions;
		LocalVector<Vector3> coordinates;
		LocalVector<float> base_quadrics;
		LocalVector<float> uv_quadrics;
		LocalVector<Vector2> uv_origins;
		LocalVector<float> local_edge_length;
		LocalVector<double> seam_error;
		LocalVector<bool> is_seam;
		LocalVector<int> position_corner;
		LocalVector<int> corner_start;
		LocalVector<int> corner_list;

		LocalVector<int> corners;
		LocalVector<Vector3> normals;
		LocalVector<int> materials;
		LocalVector<Vector2> uvs;
		LocalVector<float> tangents;
		LocalVector<float> custom[CHANNEL_COUNT];

		/** C# initialised CornerStart with { 0 }. */
		MeshPart() { corner_start.push_back(0); }
	};

	/** Adds these positions, which MUST be ascending, and every corner at them, to r_part.
	 * (C# Export, renamed: `export` is a C++ keyword.) */
	// cells.cpp
	void export_positions(const LocalVector<int> &p_positions, MeshPart &r_part) const;

	/**
	 * The merge's mesh: every position and corner the parts carry, renumbered in whole-mesh order.
	 * A position carried by more than one part takes the first's data, so the band, first, wins
	 * for the border. Returns the renumbering too (r_position_of / r_corner_of map whole-mesh
	 * numbers to merged numbers). Returns a heap mesh (memnew) the caller owns.
	 */
	// cells.cpp
	static GodotiteMesh *assemble(const LocalVector<MeshPart> &p_parts, const CellPlan &p_plan,
			const int *p_custom_format /* CHANNEL_COUNT ints */, bool p_has_tangents, float p_attribute_weight,
			float p_uv_distortion_weight, float p_custom_weight, float p_color_weight,
			HashMap<int, int> &r_position_of, HashMap<int, int> &r_corner_of);

private:
	/** A source surface's arrays, copied out of the engine. custom[c] holds four floats per
	 * vertex and is present (non-null in C#) exactly when custom_formats[c] >= 0. */
	struct SourceSurface {
		LocalVector<Vector3> vertices;
		LocalVector<Vector3> normals;
		LocalVector<Vector2> uvs;
		LocalVector<float> tangents;
		LocalVector<int> indices;
		LocalVector<float> custom[CHANNEL_COUNT];
		int custom_formats[CHANNEL_COUNT] = { -1, -1, -1, -1, -1 };
	};

	LocalVector<SourceSurface> source;

	float custom_weight = 0.5f;
	float color_weight = 0.5f;
	float attribute_weight = 8.0f;
	float uv_distortion_weight = 1.0f;

	/** Each position's UV origin: the UV of its representative corner, the corner
	 * uv_error_at evaluates at. Cached, since evaluation needs it for both endpoints. */
	LocalVector<Vector2> uv_origins;

	// The whole mesh's values, which a part of it (a cell) must use to price collapses the same way.
	double forced_attribute_length = 0.0;
	bool force_source_has_uvs = false;

	/** Godot core's `is_equal_approx` tolerance, which is NOT what C#'s Vector3.IsEqualApprox uses:
	 * core uses CMP_EPSILON = 1e-5, C# 1e-6. Using the C# one classified 83 extra positions as
	 * attribute seams. (Math::is_equal_approx(a, b) has the same tolerance: either may be used,
	 * but keep the semantics `|a-b| < max(eps*|a|, eps)`.) */
	static constexpr float CMP_EPSILON = 1e-5f;
	static bool is_equal_approx(float p_a, float p_b);
	static bool is_equal_approx(const Vector3 &p_a, const Vector3 &p_b);
	static bool is_equal_approx(const Vector2 &p_a, const Vector2 &p_b);

	/** Welding splits corners into 2^this buckets. */
	static constexpr int WELD_BUCKET_BITS = 8;

	/** Tangents for the corners of surfaces that came without them: Lengyel's method, summed per
	 * corner (not per welded position), made perpendicular to the normal. p_generate_for holds
	 * (first corner, corner count) ranges. */
	struct TangentRange {
		int first = 0;
		int count = 0;
	};
	void generate_tangents(const LocalVector<Vector3> &p_vertices, const LocalVector<LocalVector<int>> &p_surface_indices,
			const LocalVector<int> &p_surface_corner_offset, const LocalVector<TangentRange> &p_generate_for);

	// Which triangles touch each position, ascending, a triangle listed once per corner it has
	// there. Only needed while parsing: lets per-position sums be GATHERED in parallel in exactly
	// the order the serial scatter did, so every sum is bit-identical.
	LocalVector<int> incidence_start;
	LocalVector<int> incidence;

	void build_position_incidence();
	void classify_seam_positions(const LocalVector<int> &p_corner_position);
	void compute_mean_edge_length();
	void compute_seam_error();
	double seam_error_of(int p_position, double p_spread) const;

	/** The corner at `kept` that each corner at `removed` becomes when the edge collapses: the
	 * nearest of its own material; -1 where `kept` has no corner of that material. r_match is
	 * indexed from position_corner_start[removed]. Returns false (the C# null) when neither
	 * position is a seam, the one-corner case; r_match is then untouched. */
	bool match_corners(int p_removed, int p_kept, LocalVector<int> &r_match) const;

	void build_uv_quadrics();
	/** Adds the outer product of (g.x, g.y, g.z, -1, d) with itself, upper triangle, to the 15
	 * doubles at p_quadric. */
	static void accumulate_uv_quadric(double *p_quadric, const Vector3 &p_gradient, double p_offset);
	void build_base_quadrics();
	double base_quadric_at(int p_position, const Vector3 &p_v) const;
	/** One channel's UV quadric at (x, y, z, s, 1), from its 15 upper-triangle coefficients. */
	double uv_quadric_at(int p_i, double p_x, double p_y, double p_z, double p_s) const;
	/** Squared change in the custom channels and colour from corner `gone` to `kept`. */
	double custom_change(int p_gone, int p_kept, bool p_shared) const;
	/** A corner standing for a position: its only one, or the first at a seam; -1 if none. */
	int representative_corner(int p_position) const;

	/** Triangle p_t's neighbours in contract order, appended to r_into (cleared first). */
	static void collect_neighbours(int p_t, const LocalVector<int64_t> &p_sorted, const LocalVector<int> &p_run_start,
			const LocalVector<int> &p_run_end, LocalVector<int> &r_into);
	static int first_occurrence(const LocalVector<int64_t> &p_sorted, int p_head) { return (int)(uint32_t)p_sorted[p_head]; }

	// --- cells.cpp privates ---
	/** Halves the triangles at the median of their centroids along the longest axis until every
	 * part is at most p_limit; the parts, each ascending, appended in order. The C# sorts keys
	 * with Array.Sort(keys, items) (unstable): break ties by the item's position in p_items so
	 * the result is deterministic. */
	static void split(LocalVector<int> p_items, const LocalVector<Vector3> &p_centroids, int p_limit,
			LocalVector<LocalVector<int>> &r_cells);
	/** Tangents for a surface that came without them, by the rule generate_tangents applies. */
	static LocalVector<float> surface_tangents(const SourceSurface &p_source);

	// Both of the above and the Cells members need access to SourceSurface:
	// GodotiteMesh itself is the only user of it.
};
