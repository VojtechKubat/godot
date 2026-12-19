/**************************************************************************/
/*  godotite_clustering.cpp                                               */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

#include "godotite_clustering.h"

#include "godotite_build_job.h"

#include <cmath>

// Ported from GodotiteClustering.cs

// ---------------------------------------------------------------------------------------------
// OrderedIntSet
// ---------------------------------------------------------------------------------------------

void GodotiteClustering::OrderedIntSet::add(int p_value) {
	if (present.has(p_value)) {
		return;
	}
	present.insert(p_value);
	order.push_back(p_value);
}

void GodotiteClustering::OrderedIntSet::remove(int p_value) {
	if (!present.has(p_value)) {
		return;
	}
	present.erase(p_value);
	tombstones++;
	if (tombstones > (int)present.size() && tombstones > 16) {
		compact();
	}
}

void GodotiteClustering::OrderedIntSet::compact() {
	LocalVector<int> live;
	live.reserve(present.size());
	for (uint32_t i = 0; i < order.size(); i++) {
		if (present.has(order[i])) {
			live.push_back(order[i]);
		}
	}
	order = live;
	tombstones = 0;
}

// ---------------------------------------------------------------------------------------------
// Components, cell size, helpers
// ---------------------------------------------------------------------------------------------

/**
 * Labels every triangle with the connected piece it belongs to. One flood fill over the
 * existing adjacency; the label is what tells bridging apart from ordinary region growing,
 * since crossing INTO another piece is the thing connectivity cannot do.
 */
void GodotiteClustering::label_components() {
	triangle_component.resize(mesh->triangles.size());
	for (uint32_t i = 0; i < triangle_component.size(); i++) {
		triangle_component[i] = -1;
	}
	int label = 0;
	LocalVector<int> stack;

	for (uint32_t ti = 0; ti < mesh->triangles.size(); ti++) {
		const GodotiteMesh::Triangle &tri = mesh->triangles[ti];
		if (triangle_component[tri.index] >= 0) {
			continue;
		}
		stack.clear();
		stack.push_back(tri.index);
		while (!stack.is_empty()) {
			int index = stack[stack.size() - 1];
			stack.resize(stack.size() - 1);
			if (triangle_component[index] >= 0) {
				continue;
			}
			triangle_component[index] = label;
			for (int k = mesh->adjacency_start[index]; k < mesh->adjacency_start[index + 1]; k++) {
				int neighbour = mesh->adjacency_items[k];
				if (triangle_component[neighbour] < 0) {
					stack.push_back(neighbour);
				}
			}
		}
		label++;
	}
	component_count = label;
}

static _FORCE_INLINE_ Vector3 _cmin(const Vector3 &p_a, const Vector3 &p_b) {
	return Vector3(MIN(p_a.x, p_b.x), MIN(p_a.y, p_b.y), MIN(p_a.z, p_b.z));
}

static _FORCE_INLINE_ Vector3 _cmax(const Vector3 &p_a, const Vector3 &p_b) {
	return Vector3(MAX(p_a.x, p_b.x), MAX(p_a.y, p_b.y), MAX(p_a.z, p_b.z));
}

void GodotiteClustering::compute_cell_size() {
	if (mesh->triangles.is_empty()) {
		return;
	}
	double extent = 0.0;
	for (uint32_t i = 0; i < mesh->triangles.size(); i++) {
		const GodotiteMesh::Triangle &tri = mesh->triangles[i];
		Vector3 a = mesh->positions[tri.i0];
		Vector3 b = mesh->positions[tri.i1];
		Vector3 c = mesh->positions[tri.i2];
		extent += (_cmax(_cmax(a, b), c) - _cmin(_cmin(a, b), c)).length();
	}
	cell_size = MAX((float)(extent / mesh->triangles.size()), 0.0001f);
}

Vector3i GodotiteClustering::cell_of(const Vector3 &p_point) const {
	return Vector3i((int)std::floor(p_point.x / cell_size), (int)std::floor(p_point.y / cell_size),
			(int)std::floor(p_point.z / cell_size));
}

Vector3 GodotiteClustering::centroid(const GodotiteMesh::Triangle &p_tri) const {
	return (mesh->positions[p_tri.i0] + mesh->positions[p_tri.i1] + mesh->positions[p_tri.i2]) / 3.0f;
}

AABB GodotiteClustering::triangle_aabb(const GodotiteMesh::Triangle &p_tri) const {
	Vector3 v0 = mesh->positions[p_tri.i0];
	Vector3 v1 = mesh->positions[p_tri.i1];
	Vector3 v2 = mesh->positions[p_tri.i2];
	Vector3 min = _cmin(_cmin(v0, v1), v2);
	Vector3 max = _cmax(_cmax(v0, v1), v2);
	return AABB(min, max - min);
}

// ---------------------------------------------------------------------------------------------
// create_leaf_groups
// ---------------------------------------------------------------------------------------------

/**
 * Grows contiguous, compact leaf groups. Groups are raw triangle-index lists; Cluster objects
 * are built afterwards by the caller, so nothing is constructed for a group that orphan folding
 * is about to empty.
 *
 * Region growing is greedy: each cluster claims triangles the next could have taken, so it
 * cannot run in parallel as one pass. Instead the mesh is split into spatial regions, each grown
 * independently on its own thread, and the results are concatenated in region order. Orphan
 * folding then runs once over everything, which is what absorbs the partial clusters left along
 * region borders into a neighbouring region's cluster.
 *
 * Deterministic by construction: regions depend only on the geometry and REGION_CLUSTERS, a
 * region reads nothing another region writes, and results are merged in a fixed order. A mesh
 * small enough to be one region builds exactly as it did before regions existed.
 */
void GodotiteClustering::create_leaf_groups() {
	int triangle_count = (int)mesh->triangles.size();
	label_components();
	compute_cell_size();

	centroid_of.resize(triangle_count);
	material_count = 1;
	for (int t = 0; t < triangle_count; t++) {
		centroid_of[t] = centroid(mesh->triangles[t]);
		material_count = MAX(material_count, mesh->triangles[t].material + 1);
	}

	LocalVector<LocalVector<int>> regions = partition_into_regions();
	region_of.resize_initialized(triangle_count);
	local_index.resize_initialized(triangle_count);
	for (uint32_t r = 0; r < regions.size(); r++) {
		const LocalVector<int> &members = regions[r];
		for (uint32_t l = 0; l < members.size(); l++) {
			region_of[members[l]] = (int)r;
			local_index[members[l]] = (int)l;
		}
	}

	LocalVector<LocalVector<LocalVector<int>>> grown;
	grown.resize(regions.size());
	if (progress) {
		progress->begin_step("leaf clustering, regions grown", (int)regions.size());
	}
	// One pool task per region: few but heavy items.
	godotite::parallel_for_coarse((int64_t)regions.size(), [&](int64_t r) {
		RegionGrower grower(this, (int)r, regions[r]);
		grown[r] = grower.grow();
		if (progress) {
			progress->advance();
		}
	});
	if (progress) {
		progress->end_step();
	}

	groups.clear();
	LocalVector<int> tri_to_group;
	tri_to_group.resize(triangle_count);
	for (int i = 0; i < triangle_count; i++) {
		tri_to_group[i] = -1;
	}
	for (uint32_t gr = 0; gr < grown.size(); gr++) {
		LocalVector<LocalVector<int>> &region_groups = grown[gr];
		for (uint32_t g = 0; g < region_groups.size(); g++) {
			int group_index = (int)groups.size();
			for (uint32_t k = 0; k < region_groups[g].size(); k++) {
				tri_to_group[region_groups[g][k]] = group_index;
			}
			groups.push_back(std::move(region_groups[g]));
		}
	}

	merge_orphan_groups(tri_to_group);
}

/**
 * Splits the mesh into regions of at most REGION_CLUSTERS clusters' worth of triangles.
 *
 * Each split is a plane through the middle of the region's centroid bounds, across its longest
 * axis: linear time per level with no sorting, which matters at ten million triangles. Splitting
 * by walking triangles in index order keeps every region's list in ascending index order, which
 * is the seed order region growing relies on. Regions come out in depth-first order.
 */
LocalVector<LocalVector<int>> GodotiteClustering::partition_into_regions() {
	// In 64 bit, clamped: the product overflows an int long before it could matter, and an
	// overflowed negative target would split all the way down to single-triangle regions.
	int target = (int)MIN((int64_t)MAX(min_cluster_triangles, 1) * REGION_CLUSTERS, (int64_t)INT32_MAX);
	LocalVector<int> all;
	all.resize(mesh->triangles.size());
	for (uint32_t t = 0; t < all.size(); t++) {
		all[t] = (int)t;
	}
	LocalVector<LocalVector<int>> regions;
	split_region(all, target, regions);
	return regions;
}

void GodotiteClustering::split_region(const LocalVector<int> &p_triangles, int p_target, LocalVector<LocalVector<int>> &r_regions) {
	if ((int64_t)p_triangles.size() <= p_target) {
		r_regions.push_back(p_triangles);
		return;
	}
	Vector3 min = centroid_of[p_triangles[0]];
	Vector3 max = min;
	for (uint32_t i = 0; i < p_triangles.size(); i++) {
		min = _cmin(min, centroid_of[p_triangles[i]]);
		max = _cmax(max, centroid_of[p_triangles[i]]);
	}
	Vector3 size = max - min;
	int axis = size.x >= size.y && size.x >= size.z ? 0 : (size.y >= size.z ? 1 : 2);
	float middle = (min[axis] + max[axis]) * 0.5f;

	LocalVector<int> below;
	LocalVector<int> above;
	for (uint32_t i = 0; i < p_triangles.size(); i++) {
		int t = p_triangles[i];
		if (centroid_of[t][axis] < middle) {
			below.push_back(t);
		} else {
			above.push_back(t);
		}
	}
	// Every centroid on one side means they coincide along the longest axis, so no plane can
	// separate them. Halving by index still terminates and is still deterministic.
	if (below.is_empty() || above.is_empty()) {
		uint32_t half = p_triangles.size() / 2;
		below.clear();
		above.clear();
		for (uint32_t i = 0; i < p_triangles.size(); i++) {
			(i < half ? below : above).push_back(p_triangles[i]);
		}
	}
	split_region(below, p_target, r_regions);
	split_region(above, p_target, r_regions);
}

// ---------------------------------------------------------------------------------------------
// RegionGrower
// ---------------------------------------------------------------------------------------------

GodotiteClustering::RegionGrower::RegionGrower(GodotiteClustering *p_owner, int p_region, const LocalVector<int> &p_triangles) {
	owner = p_owner;
	mesh = p_owner->mesh;
	region = p_region;
	triangles = p_triangles;
	int count = (int)p_triangles.size();
	bounds.resize_initialized(count);
	material.resize_initialized(count);
	assigned.resize_initialized(count);
	shared_edges.resize_initialized(count);
	in_border.resize_initialized(count);
	material_present.resize_initialized(p_owner->material_count);
	cell.resize_initialized(count);
	cell_min = Vector3i(INT32_MAX, INT32_MAX, INT32_MAX);
	cell_max = Vector3i(INT32_MIN, INT32_MIN, INT32_MIN);
	for (int l = 0; l < count; l++) {
		const GodotiteMesh::Triangle &tri = mesh->triangles[p_triangles[l]];
		bounds[l] = p_owner->triangle_aabb(tri);
		material[l] = tri.material;
		Vector3i c = p_owner->cell_of(p_owner->centroid_of[p_triangles[l]]);
		cell[l] = c;
		cell_min = cell_min.min(c);
		cell_max = cell_max.max(c);
		grid[c].add(l);
	}
}

LocalVector<LocalVector<int>> GodotiteClustering::RegionGrower::grow() {
	LocalVector<LocalVector<int>> result;
	for (int seed = 0; seed < (int)triangles.size(); seed++) {
		if (assigned[seed]) {
			continue;
		}

		LocalVector<int> group_tris;
		group_tris.push_back(triangles[seed]);
		claim(seed);
		// Which connected pieces this cluster already holds. A jump is only worth making into
		// a piece it has not reached, which keeps bridging off connected geometry entirely.
		HashSet<int> cluster_components;
		cluster_components.insert(owner->triangle_component[triangles[seed]]);
		AABB current_aabb = bounds[seed];

		begin_cluster();
		add_neighbours(seed);
		add_material(material[seed]);

		while ((int)group_tris.size() < owner->min_cluster_triangles) {
			if (border_live == 0) {
				if (!owner->bridging_active()) {
					break;
				}
				double reach = owner->bridge_jump_radius *
						MAX((double)current_aabb.size.length(), (double)owner->cell_size * 4.0);
				int jump = nearest_unassigned(current_aabb.get_center(), reach, cluster_components);
				if (jump < 0) {
					break;
				}
				cluster_components.insert(owner->triangle_component[triangles[jump]]);
				// Its edges are shared with nothing in this cluster, so it contributes only
				// spatial locality, which is the point.
				add_material(material[jump]);
				group_tris.push_back(triangles[jump]);
				claim(jump);
				current_aabb = current_aabb.merge(bounds[jump]);
				add_neighbours(jump);
				continue;
			}

			int best = -1;
			double best_cost = std::numeric_limits<double>::infinity();
			float current_diag = current_aabb.size.length();
			// Both penalties are expressed in units of the CURRENT diagonal, constant across
			// candidates this iteration, so each is a flat handicap rather than something that
			// grows with the candidate, which is what lets them dominate the sub-triangle
			// spatial term.
			double penalty = owner->material_split_penalty * current_diag;
			double boundary_scale = owner->boundary_edge_weight * current_diag;

			for (uint32_t b = 0; b < border.size(); b++) {
				int candidate = border[b];
				if (!in_border[candidate]) {
					continue;
				}
				AABB new_aabb = current_aabb.merge(bounds[candidate]);
				double cost = new_aabb.size.length() - current_diag; // float subtraction, as in C#
				// Each edge already inside the group stops being boundary; each one that is
				// not becomes boundary. Capped because a non-manifold edge can list a
				// neighbour twice.
				int shared = MIN(shared_edges[candidate], 3);
				cost += (3 - 2 * shared) * boundary_scale;
				if (!material_present[material[candidate]]) {
					cost += penalty;
				}
				// Strictly less-than, so ties go to the first candidate in border order.
				// This is why the border has to be walked in insertion order.
				if (cost < best_cost) {
					best_cost = cost;
					best = candidate;
				}
			}
			if (best == -1) {
				break;
			}

			add_material(material[best]);
			group_tris.push_back(triangles[best]);
			claim(best);
			current_aabb = current_aabb.merge(bounds[best]);
			leave_border(best);
			add_neighbours(best);
		}

		result.push_back(std::move(group_tris));
	}
	return result;
}

void GodotiteClustering::RegionGrower::claim(int p_local) {
	assigned[p_local] = true;
	HashMap<Vector3i, OrderedIntSet>::Iterator it = grid.find(cell[p_local]);
	if (it) {
		it->value.remove(p_local);
		if (it->value.is_empty()) {
			grid.erase(cell[p_local]);
		}
	}
}

void GodotiteClustering::RegionGrower::begin_cluster() {
	for (uint32_t i = 0; i < border.size(); i++) {
		shared_edges[border[i]] = 0;
		in_border[border[i]] = false;
	}
	border.clear();
	border_live = 0;
	border_departed = 0;
	for (uint32_t i = 0; i < materials.size(); i++) {
		material_present[materials[i]] = false;
	}
	materials.clear();
}

void GodotiteClustering::RegionGrower::add_neighbours(int p_local) {
	int triangle = triangles[p_local];
	for (int k = mesh->adjacency_start[triangle]; k < mesh->adjacency_start[triangle + 1]; k++) {
		int neighbour = mesh->adjacency_items[k];
		// Another region's triangle is off limits, and must be recognised as such before
		// anything of that region's is read.
		if (owner->region_of[neighbour] != region) {
			continue;
		}
		int n = owner->local_index[neighbour];
		if (assigned[n]) {
			continue;
		}
		if (!in_border[n]) {
			in_border[n] = true;
			border.push_back(n);
			border_live++;
		}
		shared_edges[n]++;
	}
}

void GodotiteClustering::RegionGrower::leave_border(int p_local) {
	in_border[p_local] = false;
	shared_edges[p_local] = 0;
	border_live--;
	border_departed++;
	// Compaction keeps the relative order of what remains, so it cannot change the walk.
	if (border_departed > border_live && border_departed > 16) {
		uint32_t out = 0;
		for (uint32_t i = 0; i < border.size(); i++) {
			if (in_border[border[i]]) {
				border[out++] = border[i];
			}
		}
		border.resize(out);
		border_departed = 0;
	}
}

void GodotiteClustering::RegionGrower::add_material(int p_material) {
	if (material_present[p_material]) {
		return;
	}
	material_present[p_material] = true;
	materials.push_back(p_material);
}

/**
 * Nearest unassigned triangle in this region to `point`, searching outward a ring of cells at
 * a time and stopping once the best distance found beats the nearest possible point in the
 * next ring, which makes the answer exact rather than approximate. Returns a local index.
 *
 * Only the cells ON each ring are visited, clipped to the region's own cell bounds, in the
 * same x-then-y-then-z order as a full scan would reach them, so ties still break the same
 * way. Scanning each ring's whole cube and skipping its interior costs on the order of R^4
 * lookups for a search reaching R rings, which doubled Sponza's leaf clustering once regions
 * made the nearest free triangle often lie across a region border.
 */
int GodotiteClustering::RegionGrower::nearest_unassigned(const Vector3 &p_point, double p_max_distance, const HashSet<int> &p_exclude_components) {
	if (grid.is_empty()) {
		return -1;
	}
	Vector3i center = owner->cell_of(p_point);
	float cell_size = owner->cell_size;
	int best = -1;
	double best_distance = std::isinf(p_max_distance) ? std::numeric_limits<double>::infinity() : p_max_distance * p_max_distance;
	// Past this ring every cell is outside the region's bounds.
	int last_ring = MAX(
			MAX(MAX(center.x - cell_min.x, cell_max.x - center.x), MAX(center.y - cell_min.y, cell_max.y - center.y)),
			MAX(center.z - cell_min.z, cell_max.z - center.z));

	for (int ring = 0; ring < MAX_JUMP_RINGS && ring <= last_ring; ring++) {
		double ring_reach = std::pow((ring - 1) * (double)cell_size, 2.0);
		if (ring > 1 && ring_reach > best_distance) {
			break;
		}
		int x0 = MAX(center.x - ring, cell_min.x), x1 = MIN(center.x + ring, cell_max.x);
		int y0 = MAX(center.y - ring, cell_min.y), y1 = MIN(center.y + ring, cell_max.y);
		int z0 = MAX(center.z - ring, cell_min.z), z1 = MIN(center.z + ring, cell_max.z);
		for (int x = x0; x <= x1; x++) {
			bool x_on_ring = Math::abs(x - center.x) == ring;
			for (int y = y0; y <= y1; y++) {
				if (x_on_ring || Math::abs(y - center.y) == ring) {
					// A whole row of this ring: every z.
					for (int z = z0; z <= z1; z++) {
						scan_cell(Vector3i(x, y, z), p_point, p_exclude_components, best, best_distance);
					}
				} else {
					// Only the two faces, near then far, which is ascending z.
					int z_near = center.z - ring;
					int z_far = center.z + ring;
					if (z_near >= z0 && z_near <= z1) {
						scan_cell(Vector3i(x, y, z_near), p_point, p_exclude_components, best, best_distance);
					}
					if (ring > 0 && z_far >= z0 && z_far <= z1) {
						scan_cell(Vector3i(x, y, z_far), p_point, p_exclude_components, best, best_distance);
					}
				}
			}
		}
	}
	return best;
}

void GodotiteClustering::RegionGrower::scan_cell(const Vector3i &p_cell, const Vector3 &p_point, const HashSet<int> &p_exclude_components,
		int &r_best, double &r_best_distance) {
	HashMap<Vector3i, OrderedIntSet>::Iterator it = grid.find(p_cell);
	if (!it) {
		return;
	}
	it->value.for_each_in_order([&](int l) {
		if (assigned[l]) {
			return;
		}
		if (p_exclude_components.has(owner->triangle_component[triangles[l]])) {
			return;
		}
		double distance = p_point.distance_squared_to(owner->centroid_of[triangles[l]]);
		if (distance < r_best_distance) {
			r_best_distance = distance;
			r_best = l;
		}
	});
}

// ---------------------------------------------------------------------------------------------
// merge_orphan_groups
// ---------------------------------------------------------------------------------------------

/**
 * Region growing strands small pockets whose neighbours all went to earlier groups, and each
 * pocket would otherwise become its own one- or two-triangle cluster, distorting DAG grouping.
 * Folds anything below the threshold into whichever neighbouring group it shares the most
 * adjacencies with. Folded groups are emptied in place.
 */
void GodotiteClustering::merge_orphan_groups(LocalVector<int> &r_tri_to_group) {
	int threshold = MAX(1, (int)(min_cluster_triangles * ORPHAN_GROUP_FRACTION));
	for (int gi = 0; gi < (int)groups.size(); gi++) {
		LocalVector<int> &group = groups[gi];
		if (group.is_empty() || (int)group.size() >= threshold) {
			continue;
		}

		// Counted in first-seen order, because the winner is chosen with a strict greater-than
		// and therefore ties go to whichever neighbouring group was met first.
		HashMap<int, int> counts;
		LocalVector<int> order;
		for (uint32_t i = 0; i < group.size(); i++) {
			int tri = group[i];
			for (int k = mesh->adjacency_start[tri]; k < mesh->adjacency_start[tri + 1]; k++) {
				int other = r_tri_to_group[mesh->adjacency_items[k]];
				if (other == gi || other < 0) {
					continue;
				}
				HashMap<int, int>::Iterator it = counts.find(other);
				if (!it) {
					order.push_back(other);
					counts[other] = 1;
				} else {
					it->value++;
				}
			}
		}

		int best_group = -1;
		int best_count = 0;
		for (uint32_t i = 0; i < order.size(); i++) {
			int other = order[i];
			if (counts[other] > best_count) {
				best_count = counts[other];
				best_group = other;
			}
		}
		if (best_group == -1) {
			continue; // fully isolated pocket, keep it as its own cluster
		}

		for (uint32_t i = 0; i < group.size(); i++) {
			groups[best_group].push_back(group[i]);
			r_tri_to_group[group[i]] = best_group;
		}
		group.reset();
	}
}
