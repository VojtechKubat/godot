/**************************************************************************/
/*  godotite_simplifier.h                                                 */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

#pragma once

#include "godotite_common.h"
#include "godotite_mesh.h"

#include "core/math/vector2.h"
#include "core/math/vector3.h"
#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"
#include "core/templates/local_vector.h"

// Ported from GodotiteSimplifier.cs
/**
 * Quadric edge-collapse simplification of one group's triangles, with the group's boundary locked.
 * The single most expensive stage of a build and the most intricate.
 *
 * Triangles are small structs and no object per triangle, since every level of the DAG holds its
 * triangles in them. Within simplify() a triangle is addressed by its SLOT, its index in the input
 * list, which never changes: the vertex-to-triangle map holds slots, and removal only marks a slot
 * dead. The live order, which decides the output order and so the whole DAG downstream, is kept
 * separately and swap-removed exactly as the list itself once was.
 *
 * One instance per group: the instance owns scratch lists, so it is NOT safe to share between
 * threads. Different instances over the same (read-only) GodotiteMesh are.
 */
class GodotiteSimplifier {
public:
	/** Why a candidate collapse was refused. Counted rather than logged, because the
	 * distribution is what says whether a rule is doing anything. (Plain enum: used as an index.
	 * The C# prints the lower-cased names: seam, bothborder, deadvertex, link, fold, needle,
	 * stretch, applied.) */
	enum Reject {
		SEAM,
		BOTH_BORDER,
		DEAD_VERTEX,
		LINK,
		FOLD,
		NEEDLE,
		STRETCH,
		APPLIED,
		COUNT,
	};

	/** Collapse rejection thresholds. Aspect is shortest-altitude over longest-edge, ~0.87
	 * for an equilateral triangle; 0.05 is roughly a 3 degree needle. */
	static constexpr float COLLAPSE_MIN_NORMAL_DOT = 0.7f;
	static constexpr float COLLAPSE_MIN_ASPECT = 0.05f;

	struct Triangle {
		int i0 = 0, i1 = 0, i2 = 0;
		int c0 = 0, c1 = 0, c2 = 0;
		int material = 0;

		Triangle() {}
		Triangle(int p_i0, int p_i1, int p_i2) :
				i0(p_i0), i1(p_i1), i2(p_i2) {}

		bool is_degenerate() const { return i0 == i1 || i1 == i2 || i2 == i0; }

		void replace_vertex(int p_remove_idx, int p_keep_idx, int p_keep_corner) {
			if (i0 == p_remove_idx) {
				i0 = p_keep_idx;
				c0 = p_keep_corner;
			}
			if (i1 == p_remove_idx) {
				i1 = p_keep_idx;
				c1 = p_keep_corner;
			}
			if (i2 == p_remove_idx) {
				i2 = p_keep_idx;
				c2 = p_keep_corner;
			}
		}
	};

	struct Edge {
		int i0 = 0, i1 = 0;
		int64_t key = 0;
		double error = 0.0;
	};

	struct Result {
		LocalVector<Triangle> triangles;
		double max_error = 0.0;
		/** One counter per Reject value (size Reject::COUNT). */
		LocalVector<int> rejects;

		Result() { rejects.resize_initialized(COUNT); }
	};

	/** Vertex -> list of ints (neighbour vertices, or triangle slots for the vertex-to-triangle
	 * map). Insertion-ordered, as the C# Dictionary<int, List<int>> was without removals. */
	typedef HashMap<int, LocalVector<int>> NeighbourMap;

	bool coarsen_seam_curves = true;
	bool coarsen_mesh_boundaries = false;

	/**
	 * Largest factor a collapse may change a triangle's texel density (UV area over world area)
	 * by. 0 disables the test.
	 *
	 * Attribute error scores how far a UV VALUE moves, which is not the artifact: a collapse can
	 * leave every vertex UV untouched and still wreck the mapping, because it scales the triangle
	 * differently in world space and UV space. Measures the CHANGE rather than deviation from the
	 * source, so already-uneven mapping is not frozen in place.
	 */
	double uv_density_limit = 4.0;

	explicit GodotiteSimplifier(const GodotiteMesh *p_mesh) :
			mesh(p_mesh) {
		link_neighbours.reserve(16);
		link_counted.reserve(16);
		degenerate.reserve(8);
	}

	/**
	 * Collapses edges cheapest-first until the target count is reached or nothing is left that may
	 * legally collapse. p_triangles is edited in place (slots, as in the C# list) and is garbage
	 * afterwards: the survivors, in live order, are in r_result.triangles. Candidates are sorted by
	 * (error, key) with std::sort (a strict total order, so the result is deterministic).
	 */
	// C#: Simplify
	void simplify(LocalVector<Triangle> &p_triangles, const LocalVector<Edge> &p_locked_edges, int p_target_count,
			Result &r_result);

private:
	typedef GodotiteMesh::EdgeKeySet EdgeKeySet;
	typedef GodotiteMesh::EdgeKeyMap<double> EdgeCostMap;

	const GodotiteMesh *mesh = nullptr;
	LocalVector<int> link_neighbours;
	LocalVector<int> link_counted;
	LocalVector<int> degenerate;

	/** Attribute difference above which two corners count as different sides of a seam,
	 * as GodotiteMesh classifies seam positions. */
	static constexpr double SEAM_CORNER_GAP = 1e-4;

	/** Picks the end to keep: by the SAME rule that ordered the queue, the line's deviation
	 * included (p_line may be null). Ties go to i0. */
	void choose_cheaper_end(const Edge &p_candidate, const NeighbourMap *p_line, int &r_keep_index,
			int &r_remove_index) const;

	/** What collapsing `candidate` onto `keep` costs: the collapse itself, and, along a line
	 * (an outline or a seam's curve), how far the line moves. */
	double direction_cost(const Edge &p_candidate, int p_keep, const NeighbourMap *p_line) const;

	/** The line an edge runs along, whose neighbours price its collapse: an outline it may
	 * coarsen (p_boundary_neighbours), a seam's curve (p_seam_neighbours), or null. */
	static const NeighbourMap *line_of(const Edge &p_edge, const EdgeKeySet &p_coarsenable_keys,
			const NeighbourMap &p_boundary_neighbours, const NeighbourMap &p_seam_neighbours);

	void add_candidate(LocalVector<Edge> &r_candidates, EdgeCostMap &r_costs, int p_i0, int p_i1,
			const EdgeKeySet &p_locked_keys, const EdgeKeySet &p_coarsenable_keys,
			const NeighbourMap &p_boundary_neighbours, const NeighbourMap &p_seam_neighbours) const;

	static void add_neighbour(NeighbourMap &r_map, int p_vertex, int p_neighbour);

	/**
	 * The group's seam curves: for each vertex on one, its neighbours along it. An edge is on a
	 * seam when the triangles sharing it disagree, at either end, on the attributes there.
	 * Keyed in the order first seen, so the result does not depend on hashing (the C# keeps an
	 * ordered `seamKeys` list for exactly that; the Visit local function stays in the .cpp).
	 */
	NeighbourMap seam_curves(const Triangle *p_slots, int p_slot_count) const;

	/** What collapsing along an outline costs: how far the line moves if `remove` collapses
	 * onto `keep` (polyline-simplification measure). Squared by the caller (direction_cost). */
	double outline_deviation(int p_remove, int p_keep, const NeighbourMap &p_boundary_neighbours) const;

	static double point_segment_distance(const Vector3 &p_point, const Vector3 &p_a, const Vector3 &p_b);

	static void add_vertex_tri(NeighbourMap &r_map, int p_vertex, int p_tri);
	/** Swap-removes every occurrence of p_tri, in case a triangle is listed under a vertex twice. */
	static void remove_from_vertex(NeighbourMap &r_map, int p_vertex, int p_tri);

	/** The classic link condition (see C#). Uses the link_* scratch lists. */
	bool is_link_condition_met(int p_i0, int p_i1, const NeighbourMap &p_vertex_to_tris, const Triangle *p_slots);
	static void count_common(int p_vi, int p_i1, const LocalVector<int> &p_neighbours, LocalVector<int> &r_counted,
			int &r_common);

	/** Refuses a collapse that would fold or needle any triangle it touches. Shape is only
	 * rejected when the collapse makes that triangle WORSE. r_reason is set when false is returned. */
	bool is_collapse_valid(const LocalVector<int> &p_affected, const Triangle *p_slots, int p_remove_index,
			int p_keep_index, Reject &r_reason) const;

	/** UV area over world area; 0 for a triangle degenerate in either space ("no opinion"). */
	double texel_density(int p_i0, int p_i1, int p_i2, int p_c0, int p_c1, int p_c2) const;

	/** Shortest altitude over longest edge: ~0.87 for an equilateral triangle, heading to 0. */
	float triangle_aspect(int p_i0, int p_i1, int p_i2) const;

	/** Which corner at `keepPosition` a triangle should adopt when its corner at `removePosition`
	 * moves there. Unambiguous away from seams; on a seam chosen by matching against the
	 * triangle's own surviving corners, restricted to the triangle's own material while it has
	 * any there. */
	int pick_corner(int p_keep_position, const Triangle &p_tri, int p_remove_position) const;

	void accumulate_context(int p_position, int p_corner, int p_remove_position, Vector3 &r_context_normal,
			Vector2 &r_context_uv, int &r_counted) const;

	/** Godot core's is_equal_approx tolerance (CMP_EPSILON, 1e-5) rather than the ten times
	 * stricter C# default; see GodotiteMesh::is_equal_approx. */
	static bool is_equal_approx(const Vector3 &p_a, const Vector3 &p_b);
	static bool approx(float p_a, float p_b);
};
