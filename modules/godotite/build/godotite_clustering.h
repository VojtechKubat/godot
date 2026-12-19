/**************************************************************************/
/*  godotite_clustering.h                                                 */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

#pragma once

#include "godotite_common.h"
#include "godotite_mesh.h"

#include "core/math/aabb.h"
#include "core/math/vector3.h"
#include "core/math/vector3i.h"
#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"
#include "core/templates/local_vector.h"

class GodotiteBuildProgress;

// Ported from GodotiteClustering.cs
/**
 * Leaf clustering: region growing against the multi-objective score, spatial bridging across
 * disconnected pieces, and folding of stranded pockets.
 *
 * ORDERING IS THE WHOLE DIFFICULTY HERE. Every tie is broken by first-encountered, so the output
 * depends on iteration order: in the border set, in each grid cell, and in the orphan-merge
 * counts. A plain HashSet anywhere in this file makes the clusters depend on hash layout, and
 * because every later stage consumes them, the whole DAG would change from a difference no test of
 * membership could see.
 */
class GodotiteClustering {
public:
	/** A leaf group smaller than this fraction of the target is treated as a stranded
	 * pocket and folded into a neighbour rather than becoming its own cluster. */
	static constexpr float ORPHAN_GROUP_FRACTION = 0.25f;

	/** Rings of grid cells searched for the nearest free triangle before giving up.
	 * Generous on purpose: on sparse input the next piece can be many empty cells away, and
	 * stopping early would silently fragment the cluster instead of failing visibly. */
	static constexpr int MAX_JUMP_RINGS = 64;

	int min_cluster_triangles = 4096;
	// Doubles, because these are multiplied into scores that are then compared with a strict
	// greater-than, and rounding one of them to float32 flips tie decisions: the same mistake in the
	// DAG's grouping changed 47 of 300 groups.
	double material_split_penalty = 0.05;
	double boundary_edge_weight = 0.05;
	bool bridge_disconnected = true;
	double bridge_jump_radius = 1.0;

	/** Which connected piece of the source mesh each triangle belongs to. */
	LocalVector<int> triangle_component;
	int component_count = 0;

	/** The grown groups, each a list of triangle indices in the order they were taken. */
	LocalVector<LocalVector<int>> groups;

	/**
	 * Largest region leaf clustering will grow on one thread, in clusters. Regions are fixed by the
	 * geometry and this number, never by the core count, so every machine builds the same DAG.
	 * A trade between cluster quality and parallelism on MEDIUM meshes (see C# comment for the
	 * measurements: 64 keeps Sponza close to its old quality).
	 */
	static constexpr int REGION_CLUSTERS = 64;

	/** Where to report progress, if anywhere. Read from another thread. Not owned. */
	GodotiteBuildProgress *progress = nullptr;

	explicit GodotiteClustering(GodotiteMesh *p_mesh) :
			mesh(p_mesh) {}

	/**
	 * An insertion-ordered set of ints: O(1) add, remove and contains, iterated in the order
	 * entries were first added, and re-adding an existing entry does not move it.
	 * Removal leaves a tombstone, compacted once they outnumber live entries, so iteration stays
	 * proportional to what is actually in the set.
	 */
	class OrderedIntSet {
		LocalVector<int> order;
		HashSet<int> present;
		int tombstones = 0;

		void compact();

	public:
		int count() const { return (int)present.size(); }
		bool is_empty() const { return present.is_empty(); }
		bool contains(int p_value) const { return present.has(p_value); }

		void add(int p_value);
		void remove(int p_value);

		/** The C# InOrder(): calls p_fn(int) for every live entry in first-added order. The set
		 * must not be modified from inside p_fn. */
		template <typename F>
		void for_each_in_order(F &&p_fn) const {
			for (uint32_t i = 0; i < order.size(); i++) {
				int value = order[i];
				if (present.has(value)) {
					p_fn(value);
				}
			}
		}
	};

	/**
	 * Labels every triangle with the connected piece it belongs to. One flood fill over the
	 * existing adjacency (explicit stack, seeds in ascending triangle order).
	 */
	void label_components();

	/** Whether spatial bridging should run at all. Categorical rather than tuned: a mesh
	 * that is one connected piece never needs it. */
	bool bridging_active() const { return bridge_disconnected && component_count > 1; }

	/**
	 * Grows contiguous, compact leaf groups into `groups`. Groups are raw triangle-index lists;
	 * Cluster objects are built afterwards by the caller. Splits the mesh into spatial regions, each
	 * grown independently (godotite::parallel_for), results concatenated in region order, then
	 * merge_orphan_groups runs once over everything. Requires mesh->build_triangle_adjacency().
	 */
	void create_leaf_groups();

private:
	GodotiteMesh *mesh = nullptr;
	float cell_size = 1.0f;
	// Whole-mesh tables, filled before regions are grown and read-only while they are.
	LocalVector<Vector3> centroid_of;
	LocalVector<int> region_of;
	LocalVector<int> local_index;
	int material_count = 1;

	/** Mean triangle extent, which is the cell size of every region's bridging grid.
	 * Computed over the whole mesh before partitioning, so all regions share one set of cells. */
	void compute_cell_size();

	Vector3i cell_of(const Vector3 &p_point) const;
	Vector3 centroid(const GodotiteMesh::Triangle &p_tri) const;
	AABB triangle_aabb(const GodotiteMesh::Triangle &p_tri) const;

	/** Splits the mesh into regions of at most REGION_CLUSTERS clusters' worth of triangles.
	 * Each region's list is in ascending index order; regions come out depth-first. */
	LocalVector<LocalVector<int>> partition_into_regions();
	void split_region(const LocalVector<int> &p_triangles, int p_target, LocalVector<LocalVector<int>> &r_regions);

	/**
	 * Region growing over one region, in isolation: everything it writes is its own, and a
	 * neighbouring triangle in another region is treated as unavailable before any of that
	 * region's state is looked at. Everything is indexed region-locally and allocated once per
	 * region. The border is walked in first-added order with departed entries skipped.
	 */
	class RegionGrower {
		GodotiteClustering *owner = nullptr;
		const GodotiteMesh *mesh = nullptr;
		int region = 0;
		// Global triangle indices, ascending. Everything else here is indexed by position in this.
		LocalVector<int> triangles;
		LocalVector<AABB> bounds;
		LocalVector<int> material;
		LocalVector<bool> assigned;
		// How many of each border triangle's edges are already inside the cluster, maintained
		// incrementally so the boundary term costs nothing per candidate.
		LocalVector<int> shared_edges;
		LocalVector<bool> in_border;
		// Border in first-added order; departed entries stay until compaction and are skipped.
		LocalVector<int> border;
		int border_live = 0;
		int border_departed = 0;
		LocalVector<bool> material_present;
		LocalVector<int> materials;
		// Bridging grid over this region's unassigned triangles only.
		HashMap<Vector3i, OrderedIntSet> grid;
		LocalVector<Vector3i> cell;
		// Cell bounds of this region. No cell outside them can hold one of its triangles, so the
		// bridging search never needs to look beyond them.
		Vector3i cell_min;
		Vector3i cell_max;

		/** Marks a triangle as taken and removes it from the bridging grid. */
		void claim(int p_local);
		/** Clears what the previous cluster left, touching only the entries it used. */
		void begin_cluster();
		void add_neighbours(int p_local);
		void leave_border(int p_local);
		void add_material(int p_material);

		/**
		 * Nearest unassigned triangle in this region to `point`, searching outward a ring of cells
		 * at a time and stopping once the best distance found beats the nearest possible point in
		 * the next ring. Only the cells ON each ring are visited, clipped to the region's cell
		 * bounds, in x-then-y-then-z order, so ties break the same way as a full scan. Returns a
		 * local index, or -1.
		 */
		int nearest_unassigned(const Vector3 &p_point, double p_max_distance, const HashSet<int> &p_exclude_components);
		void scan_cell(const Vector3i &p_cell, const Vector3 &p_point, const HashSet<int> &p_exclude_components,
				int &r_best, double &r_best_distance);

	public:
		RegionGrower(GodotiteClustering *p_owner, int p_region, const LocalVector<int> &p_triangles);

		/** Grows every cluster of the region; groups hold GLOBAL triangle indices. */
		LocalVector<LocalVector<int>> grow();
	};

	/**
	 * Region growing strands small pockets whose neighbours all went to earlier groups, and each
	 * pocket would otherwise become its own one- or two-triangle cluster. Folds anything below the
	 * threshold into whichever neighbouring group it shares the most adjacencies with (ties to the
	 * group met first, via an explicit first-seen order list). Folded groups are emptied in place.
	 */
	void merge_orphan_groups(LocalVector<int> &r_tri_to_group);
};
