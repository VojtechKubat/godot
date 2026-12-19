/**************************************************************************/
/*  godotite_validate.cpp                                                 */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

#include "godotite_validate.h"

#include "build/godotite_common.h"
#include "godotite_lod.h"
#include "godotite_measure.h"

#include "core/math/transform_3d.h"
#include "core/math/vector3i.h"
#include "core/os/os.h"
#include "scene/resources/mesh.h"

// Ported from tools/godotite_validate.gd

static constexpr double GODOTITE_INF = std::numeric_limits<double>::infinity();

// Thresholds and view distances swept by the cut checks. Spread over orders of magnitude, because bugs
// here show up at the extremes (all-root and all-leaf) far more readily than in the middle.
static const double SWEEP_THRESHOLDS[] = { 5.0, 20.0, 60.0, 120.0, 300.0, 1000.0, 5000.0 };
// View distances swept by the cut checks, as multiples of the root's radius from its centre.
static const double SWEEP_DISTANCE_FACTORS[] = { 0.0, 0.3, 0.7, 0.95, 1.5, 4.0 };
// Thresholds swept by the crack check specifically, which is far more expensive than the other cut
// checks: it assembles and welds every drawn triangle, so cost scales with the geometry on screen
// rather than with the cluster count. Four thresholds spanning the same range still put every cut
// between all-leaf and all-root through the test.
static const double CRACK_SWEEP_THRESHOLDS[] = { 5.0, 60.0, 300.0, 5000.0 };

namespace {

// One surface's arrays, as read back from a cluster mesh.
struct SurfaceArrays {
	PackedVector3Array vertices;
	PackedVector3Array normals;
	PackedVector2Array uvs;
	PackedInt32Array indices;
	bool indexed = false;

	// Per-triangle corner indices, whether the surface is indexed or not.
	int corner_count() const { return indexed ? indices.size() : vertices.size(); }
	int corner(int p_i) const { return indexed ? indices[p_i] : p_i; }
};

typedef LocalVector<SurfaceArrays> ClusterSurfaces;

// A mesh's surfaces' arrays. Read on the main thread; the worker threads only read the copies.
void read_surfaces(const Ref<Mesh> &p_mesh, ClusterSurfaces &r_surfaces) {
	if (p_mesh.is_null()) {
		return;
	}
	for (int surface = 0; surface < p_mesh->get_surface_count(); surface++) {
		Array arrays = p_mesh->surface_get_arrays(surface);
		SurfaceArrays out;
		if (arrays.size() > Mesh::ARRAY_VERTEX && arrays[Mesh::ARRAY_VERTEX].get_type() == Variant::PACKED_VECTOR3_ARRAY) {
			out.vertices = arrays[Mesh::ARRAY_VERTEX];
		}
		if (arrays.size() > Mesh::ARRAY_NORMAL && arrays[Mesh::ARRAY_NORMAL].get_type() == Variant::PACKED_VECTOR3_ARRAY) {
			out.normals = arrays[Mesh::ARRAY_NORMAL];
		}
		if (arrays.size() > Mesh::ARRAY_TEX_UV && arrays[Mesh::ARRAY_TEX_UV].get_type() == Variant::PACKED_VECTOR2_ARRAY) {
			out.uvs = arrays[Mesh::ARRAY_TEX_UV];
		}
		if (arrays.size() > Mesh::ARRAY_INDEX && arrays[Mesh::ARRAY_INDEX].get_type() == Variant::PACKED_INT32_ARRAY) {
			out.indices = arrays[Mesh::ARRAY_INDEX];
			out.indexed = true;
		}
		r_surfaces.push_back(out);
	}
}

Vector3i quantise(const Vector3 &p_position) {
	return Vector3i((p_position / GodotiteValidate::BOUNDARY_WELD_TOLERANCE).round());
}

// A key cell and its 26 neighbours, as offsets.
struct NeighbourOffsets {
	Vector3i cells[27];
	NeighbourOffsets() {
		int n = 0;
		for (int dx = -1; dx < 2; dx++) {
			for (int dy = -1; dy < 2; dy++) {
				for (int dz = -1; dz < 2; dz++) {
					cells[n++] = Vector3i(dx, dy, dz);
				}
			}
		}
	}
};

const NeighbourOffsets &neighbour_offsets() {
	static const NeighbourOffsets offsets;
	return offsets;
}

// Edges counted by quantised endpoint positions: how many triangles each edge belongs to.
//
// Position keys rather than vertex indices: a cluster's surfaces are welded per attribute set, so one
// edge crossing a UV or material seam shows up as several index pairs. Position keying is also what
// makes edges comparable ACROSS clusters, which is the entire point of the crack check. Each position
// gets an id, and an edge is its two ids in one integer.
struct EdgeTable {
	HashMap<Vector3i, int> ids;
	LocalVector<Vector3i> positions;
	HashMap<uint64_t, int> counts;

	static _FORCE_INLINE_ uint64_t key(int p_id_a, int p_id_b) {
		return ((uint64_t)MIN(p_id_a, p_id_b) << 32) | (uint64_t)MAX(p_id_a, p_id_b);
	}

	int id_of(const Vector3i &p_position) {
		const int *found = ids.getptr(p_position);
		if (found != nullptr) {
			return *found;
		}
		int id = (int)positions.size();
		ids[p_position] = id;
		positions.push_back(p_position);
		return id;
	}

	// p_skip_degenerate drops edges whose ends quantise to one position.
	void add_surfaces(const ClusterSurfaces &p_surfaces, bool p_skip_degenerate) {
		for (uint32_t s = 0; s < p_surfaces.size(); s++) {
			const SurfaceArrays &arrays = p_surfaces[s];
			const int corner_count = arrays.corner_count();
			for (int i = 0; i + 2 < corner_count; i += 3) {
				for (int corner = 0; corner < 3; corner++) {
					Vector3i a = quantise(arrays.vertices[arrays.corner(i + corner)]);
					Vector3i b = quantise(arrays.vertices[arrays.corner(i + (corner + 1) % 3)]);
					if (p_skip_degenerate && a == b) {
						continue;
					}
					counts[key(id_of(a), id_of(b))]++;
				}
			}
		}
	}
};

// Whether another edge's ends are each at most one key cell from this one's.
//
// With compressed vertices, clusters decode a shared vertex through different boxes, a float rounding
// apart, and now and then that lands the copies either side of a key boundary: one edge is counted
// under two keys a cell apart, not a crack. The other copy can be counted more than once, where an
// edge is non-manifold, so it is looked for among all edges, not only unpaired ones.
//
// Only cells holding a vertex can hold an end of such an edge, so those are found first, usually one
// or two of each end's 27, and only their pairs are looked up, rather than all 729.
bool has_near_edge(const EdgeTable &p_table, const Vector3i &p_a, const Vector3i &p_b) {
	const int *found_a = p_table.ids.getptr(p_a);
	const int *found_b = p_table.ids.getptr(p_b);
	const int id_a = found_a != nullptr ? *found_a : -1;
	const int id_b = found_b != nullptr ? *found_b : -1;
	LocalVector<int> near_a;
	LocalVector<int> near_b;
	const NeighbourOffsets &offsets = neighbour_offsets();
	for (int k = 0; k < 27; k++) {
		const int *id = p_table.ids.getptr(p_a + offsets.cells[k]);
		if (id != nullptr) {
			near_a.push_back(*id);
		}
		id = p_table.ids.getptr(p_b + offsets.cells[k]);
		if (id != nullptr) {
			near_b.push_back(*id);
		}
	}
	for (uint32_t i = 0; i < near_a.size(); i++) {
		for (uint32_t j = 0; j < near_b.size(); j++) {
			if (near_a[i] == id_a && near_b[j] == id_b) {
				continue;
			}
			if (p_table.counts.has(EdgeTable::key(near_a[i], near_b[j]))) {
				return true;
			}
		}
	}
	return false;
}

// Whether a vertex key, or a key next to it, is on the source outline: a compressed vertex can decode
// a float rounding across a key boundary from its level-0 copy.
bool on_outline(const HashSet<Vector3i> &p_open_vertices, const Vector3i &p_key) {
	const NeighbourOffsets &offsets = neighbour_offsets();
	for (int k = 0; k < 27; k++) {
		if (p_open_vertices.has(p_key + offsets.cells[k])) {
			return true;
		}
	}
	return false;
}

// The unpaired edges of a table that no near copy explains (see has_near_edge), as position pairs.
void unpaired_edges(const EdgeTable &p_table, LocalVector<Vector3i> &r_edges) {
	for (const KeyValue<uint64_t, int> &kv : p_table.counts) {
		if (kv.value != 1) {
			continue;
		}
		const Vector3i a = p_table.positions[(uint32_t)(kv.key >> 32)];
		const Vector3i b = p_table.positions[(uint32_t)(kv.key & 0xFFFFFFFFu)];
		if (!has_near_edge(p_table, a, b)) {
			r_edges.push_back(a);
			r_edges.push_back(b);
		}
	}
}

// The unpaired edges of a cut that no near copy explains. Run on the worker threads, from arrays read
// beforehand.
void crack_candidates(const HashMap<int, ClusterSurfaces> &p_surfaces, const LocalVector<int32_t> &p_drawn, LocalVector<Vector3i> &r_candidates) {
	EdgeTable table;
	for (uint32_t i = 0; i < p_drawn.size(); i++) {
		const ClusterSurfaces *surfaces = p_surfaces.getptr(p_drawn[i]);
		if (surfaces != nullptr) {
			table.add_surfaces(*surfaces, true);
		}
	}
	unpaired_edges(table, r_candidates);
}

// Quantised positions of every vertex lying on an open boundary of the source surface.
//
// Read from the assembled level-0 clusters, which reproduce the source exactly, so this stays a
// property of the shipped geometry rather than of builder state.
void outline_vertices(const LocalVector<ClusterSurfaces> &p_level_zero, HashSet<Vector3i> &r_open_vertices) {
	EdgeTable table;
	for (uint32_t i = 0; i < p_level_zero.size(); i++) {
		table.add_surfaces(p_level_zero[i], true);
	}
	LocalVector<Vector3i> edges;
	unpaired_edges(table, edges);
	for (uint32_t i = 0; i < edges.size(); i++) {
		r_open_vertices.insert(edges[i]);
	}
}

// Boundary edges of one cluster, counted from its geometry rather than from build-time data.
//
// These are exactly the edges the simplifier LOCKS, so this is the direct measure of how much of a
// cluster's perimeter is frozen. Counting it here, from the meshes that actually shipped, keeps it an
// independent check on the builder rather than an echo of a number the builder chose.
//
// Keyed on QUANTISED POSITION, not vertex index: cluster surfaces are welded by all attributes, so an
// edge crossing a UV or material seam inside the cluster appears as two distinct index pairs and
// would be miscounted as two boundary edges.
int boundary_edge_count(const ClusterSurfaces &p_surfaces) {
	EdgeTable table;
	table.add_surfaces(p_surfaces, false);
	int boundary = 0;
	for (const KeyValue<uint64_t, int> &kv : table.counts) {
		if (kv.value == 1) {
			boundary++;
		}
	}
	return boundary;
}

// One triangle's shape, read back from a cluster mesh for the geometry report.
struct FaceInfo {
	// Area in world units.
	double area = 0.0;
	// Height over the longest edge: about 0.87 for an equilateral triangle, near 0 for a sliver.
	double aspect = 1.0;
	// Longest edge, in world units.
	double world_span = 0.0;
	// The face normal against the vertex normals: negative where the triangle has folded over.
	double winding_dot = 0.0;
	// Longest edge in UV units, -1 without UVs.
	double uv_span = -1.0;
};

// Per-triangle measurements for one cluster, across ALL of its surfaces.
//
// A cluster carries one surface per material it contains, so reading only surface 0 silently drops
// most of the mesh on a multi-material build. Cluster meshes are also indexed, so the vertex array can
// no longer be walked in triples: triangles come from the index array.
void faces_of(const ClusterSurfaces &p_surfaces, LocalVector<FaceInfo> &r_faces) {
	for (uint32_t s = 0; s < p_surfaces.size(); s++) {
		const SurfaceArrays &arrays = p_surfaces[s];
		const int corner_count = arrays.corner_count();
		for (int c = 0; c + 2 < corner_count; c += 3) {
			const int i = arrays.corner(c);
			const int j = arrays.corner(c + 1);
			const int k = arrays.corner(c + 2);
			const int highest = MAX(i, MAX(j, k));
			FaceInfo face;
			const Vector3 cross_product = (arrays.vertices[j] - arrays.vertices[i]).cross(arrays.vertices[k] - arrays.vertices[i]);
			const double double_area = cross_product.length();
			face.area = double_area * 0.5;
			face.world_span = MAX((double)arrays.vertices[i].distance_to(arrays.vertices[j]),
					MAX((double)arrays.vertices[j].distance_to(arrays.vertices[k]), (double)arrays.vertices[k].distance_to(arrays.vertices[i])));
			if (double_area > 0.0 && face.world_span > 0.0) {
				face.aspect = (double_area / face.world_span) / face.world_span;
				if (arrays.normals.size() > highest) {
					face.winding_dot = cross_product.normalized().dot((arrays.normals[i] + arrays.normals[j] + arrays.normals[k]).normalized());
				}
			}
			if (arrays.uvs.size() > highest) {
				face.uv_span = MAX((double)arrays.uvs[i].distance_to(arrays.uvs[j]),
						MAX((double)arrays.uvs[j].distance_to(arrays.uvs[k]), (double)arrays.uvs[k].distance_to(arrays.uvs[i])));
			}
			r_faces.push_back(face);
		}
	}
}

// One cluster's share of the geometry report: its meshes' arrays, read on the main thread, and what a
// worker thread found in them.
struct ClusterShape {
	ClusterSurfaces surfaces;
	double winding_sum = 0.0;
	LocalVector<float> stretch_samples;
	int triangles = 0;
	double area = 0.0;
	int thin = 0;
	int folded = 0;
	int torn = 0;
	int boundary = 0;
};

// One cut of the crack check: how it was chosen, what it drew, and the cracks found in it.
struct Cut {
	double threshold = 0.0;
	Vector3 view_point;
	LocalVector<int32_t> drawn;
	int64_t clusters = 0;
	int64_t triangles = 0;
	int levels = 0;
	int cracks = 0;
	// The unpaired edges no near copy explains, as position pairs: cracks unless on the outline.
	LocalVector<Vector3i> candidates;
};

String join_lines(const LocalVector<String> &p_lines) {
	String text;
	for (uint32_t i = 0; i < p_lines.size(); i++) {
		if (i > 0) {
			text += "\n";
		}
		text += p_lines[i];
	}
	return text;
}

bool bits_equal(const LocalVector<uint8_t> &p_a, const LocalVector<uint8_t> &p_b) {
	return p_a.size() == p_b.size() && (p_a.is_empty() || memcmp(p_a.ptr(), p_b.ptr(), p_a.size()) == 0);
}

int count_ones(const LocalVector<uint8_t> &p_bits) {
	int n = 0;
	for (uint32_t i = 0; i < p_bits.size(); i++) {
		if (p_bits[i] == 49) {
			n++;
		}
	}
	return n;
}

} // namespace

// --- Driver ---

GodotiteValidate::GodotiteValidate(GodotiteLOD *p_lod, bool p_deep) {
	lod = p_lod;
	deep = p_deep;
	if (lod != nullptr) {
		dag = lod->get_dag();
	}
	if (lod == nullptr || dag.is_null() || !dag->is_valid()) {
		report = "FAIL: no valid DAG assigned.";
		finished = true;
		return;
	}
	step_count = deep ? 8 : 7;
}

// Every check, by name, each returning its failure count; the geometry report counts none.
String GodotiteValidate::step_name(int p_step) const {
	switch (p_step) {
		case CHECK_STRUCTURE:
			return "structure";
		case CHECK_MONOTONICITY:
			return "monotonicity";
		case CHECK_CUT_VALIDITY:
			return "cut validity";
		case CHECK_SELECTORS_AGREE:
			return "selector agreement";
		case CHECK_INCREMENTAL_AGREES:
			return "incremental selector";
		case CHECK_INCREMENTAL_DRIFT:
			return "incremental drift";
		case CHECK_NO_CRACKS:
			return "no cracks";
		default:
			return "geometry report";
	}
}

int GodotiteValidate::run_check(int p_step) {
	switch (p_step) {
		case CHECK_STRUCTURE:
			return check_structure();
		case CHECK_MONOTONICITY:
			return check_monotonicity();
		case CHECK_CUT_VALIDITY:
			return check_cut_validity();
		case CHECK_SELECTORS_AGREE:
			return check_selectors_agree();
		case CHECK_INCREMENTAL_AGREES:
			return check_incremental_agrees();
		case CHECK_INCREMENTAL_DRIFT:
			return check_incremental_drift();
		case CHECK_NO_CRACKS:
			return check_no_cracks();
		default:
			return report_geometry();
	}
}

String GodotiteValidate::verdict() const {
	String header = failures == 0 ? String("PASS - all checks clean") : vformat("FAIL - %d check(s) failed", failures);
	return header + "\n" + join_lines(lines);
}

bool GodotiteValidate::step() {
	if (finished) {
		return false;
	}
	if (!announced) {
		// A frame before the check, not only after: a check runs in one go on the main thread, so
		// without it the line just printed would only show once the check had finished.
		godotite::log(vformat("  %s (%d of %d)...", step_name(next_step), next_step + 1, step_count));
		announced = true;
		return true;
	}
	const uint64_t started = OS::get_singleton()->get_ticks_msec();
	failures += run_check(next_step);
	const double seconds = (double)(OS::get_singleton()->get_ticks_msec() - started) / 1000.0;
	if (seconds >= 1.0) {
		godotite::log(vformat("  %s took %.1f s", step_name(next_step), seconds));
	}
	announced = false;
	next_step++;
	if (next_step >= step_count) {
		report = verdict();
		finished = true;
		return false;
	}
	return true;
}

// Runs every check in one go, with no frame between them.
String GodotiteValidate::validate(GodotiteLOD *p_lod, bool p_deep) {
	GodotiteValidate validator(p_lod, p_deep);
	while (validator.step()) {
	}
	return validator.get_report();
}

void GodotiteValidate::section(const String &p_name, const LocalVector<String> &p_problems, const String &p_summary) {
	if (p_problems.is_empty()) {
		lines.push_back(vformat("  ok    %-20s %s", p_name, p_summary));
		return;
	}
	lines.push_back(vformat("  FAIL  %-20s %d problem(s)", p_name, (int)p_problems.size()));
	for (uint32_t i = 0; i < MIN(p_problems.size(), (uint32_t)8); i++) {
		lines.push_back("          " + p_problems[i]);
	}
	if (p_problems.size() > 8) {
		lines.push_back(vformat("          ... and %d more", (int)p_problems.size() - 8));
	}
}

// --- Shared helpers ---

// A point orbiting THIS node, in world space.
//
// It used to orbit the world origin at a radius taken from the DAG, which is only the same thing when
// the node sits at the origin unscaled, true of the authoring scene and false of any imported
// instance. A grid tile far from the origin with a large scale was being orbited from thousands of
// units away, so every cut on the path was the root and the selector checks proved nothing.
//
// `distance` is a multiple of the node's own world-space radius, so callers stay scale-free.
Vector3 GodotiteValidate::orbit_point(double p_t, double p_distance) const {
	const Transform3D global = lod->get_global_transform();
	const Vector3 centre = global.xform(dag->lod_centers[dag->root_index]);
	const Vector3 basis_scale = global.basis.get_scale();
	const double radius = MAX((double)dag->lod_radii[dag->root_index], 1e-6) * MAX(basis_scale.x, MAX(basis_scale.y, basis_scale.z));
	return centre + Vector3(Math::cos(p_t * Math::TAU), 0.25, Math::sin(p_t * Math::TAU)) * radius * p_distance;
}

// View points derived from the root's bounding sphere, in the node's own local space, so the sweep
// adapts to whatever mesh this is rather than assuming the test sphere's scale.
void GodotiteValidate::sweep_points(LocalVector<Vector3> &r_points) const {
	const Vector3 centre = dag->lod_centers[dag->root_index];
	// Floored only against zero: a floor of 1 put every viewpoint far outside a model whose radius is
	// well under 1 in its own units, as the terrain's is.
	const double radius = MAX((double)dag->lod_radii[dag->root_index], 1e-6);
	r_points.clear();
	for (double factor : SWEEP_DISTANCE_FACTORS) {
		r_points.push_back(lod->to_global(centre + Vector3(0.37, 0.55, 0.75).normalized() * radius * factor));
	}
}

// Which clusters are drawn, one byte each: '1' or '0'.
void GodotiteValidate::cut_bits(LocalVector<uint8_t> &r_bits) const {
	r_bits.resize(dag->cluster_count);
	for (int index = 0; index < dag->cluster_count; index++) {
		r_bits[index] = lod->is_drawn(index) ? 49 : 48;
	}
}

// Smallest and largest number of drawn clusters on any root-to-leaf path.
void GodotiteValidate::path_crossings(int &r_lowest, int &r_highest) const {
	const int count = dag->cluster_count;
	LocalVector<int32_t> path_min;
	LocalVector<int32_t> path_max;
	path_min.resize(count);
	path_max.resize(count);
	for (int i = 0; i < count; i++) {
		path_min[i] = -1;
		path_max[i] = -1;
	}
	const int root_step = lod->is_drawn(dag->root_index) ? 1 : 0;
	path_min[dag->root_index] = root_step;
	path_max[dag->root_index] = root_step;

	// Leaves-first ordering means one backwards pass reaches every parent before its children.
	for (int index = count - 1; index >= 0; index--) {
		if (path_min[index] < 0) {
			continue;
		}
		const int32_t *children = dag->child_ptr(index);
		const int n = dag->get_child_count(index);
		for (int k = 0; k < n; k++) {
			const int child = children[k];
			const int step = lod->is_drawn(child) ? 1 : 0;
			if (path_min[child] < 0) {
				path_min[child] = path_min[index] + step;
				path_max[child] = path_max[index] + step;
			} else {
				path_min[child] = MIN(path_min[child], path_min[index] + step);
				path_max[child] = MAX(path_max[child], path_max[index] + step);
			}
		}
	}

	r_lowest = 1 << 30;
	r_highest = 0;
	for (int index = 0; index < count; index++) {
		if (dag->is_leaf_fast(index)) {
			r_lowest = MIN(r_lowest, MAX(path_min[index], 0));
			r_highest = MAX(r_highest, MAX(path_max[index], 0));
		}
	}
}

// --- Structural integrity of the packed resource ---
//
// Cheap, and catches packing mistakes that would otherwise show up much later as a wrong cut.
int GodotiteValidate::check_structure() {
	LocalVector<String> problems;
	const int count = dag->cluster_count;

	struct SizeCheck {
		int size;
		const char *name;
	};
	const SizeCheck sizes[] = {
		{ (int)dag->levels.size(), "levels" },
		{ (int)dag->errors.size(), "errors" },
		{ (int)dag->triangle_counts.size(), "triangle_counts" },
		{ (int)dag->lod_centers.size(), "lod_centers" },
		{ (int)dag->lod_radii.size(), "lod_radii" },
		{ (int)dag->parent_errors.size(), "parent_errors" },
		{ (int)dag->parent_centers.size(), "parent_centers" },
		{ (int)dag->parent_radii.size(), "parent_radii" },
		{ (int)dag->child_offsets.size(), "child_offsets" },
		{ (int)dag->child_counts.size(), "child_counts" },
	};
	for (const SizeCheck &check : sizes) {
		if (check.size != count) {
			problems.push_back(vformat("%s has %d entries, expected %d", String(check.name), check.size, count));
		}
	}

	int expected_offset = 0;
	for (int index = 0; index < count; index++) {
		if (dag->child_offsets[index] != expected_offset) {
			problems.push_back(vformat("child_offsets[%d] = %d, expected %d", index, dag->child_offsets[index], expected_offset));
			break;
		}
		expected_offset += dag->child_counts[index];
		PackedInt32Array children = dag->children_of(index);
		for (int k = 0; k < children.size(); k++) {
			const int child = children[k];
			if (child < 0 || child >= count) {
				problems.push_back(vformat("cluster %d has out-of-range child %d", index, child));
			} else if (child >= index) {
				// Leaves-first ordering is what lets the runtime propagate in one backwards pass.
				problems.push_back(vformat("cluster %d has child %d at a higher index (ordering broken)", index, child));
			}
		}
	}
	if (expected_offset != dag->child_indices.size()) {
		problems.push_back(vformat("child_indices has %d entries, offsets account for %d", (int)dag->child_indices.size(), expected_offset));
	}

	if (!Math::is_inf(dag->parent_errors[dag->root_index])) {
		problems.push_back(vformat("root parent_error is %f, expected INF", dag->parent_errors[dag->root_index]));
	}

	// Every cluster must hang off the root, or geometry exists that can never be selected.
	LocalVector<uint8_t> reached;
	reached.resize(count);
	for (int i = 0; i < count; i++) {
		reached[i] = 0;
	}
	int reached_count = 0;
	LocalVector<int32_t> stack;
	stack.push_back(dag->root_index);
	while (!stack.is_empty()) {
		const int index = stack[stack.size() - 1];
		stack.resize(stack.size() - 1);
		if (reached[index]) {
			continue;
		}
		reached[index] = 1;
		reached_count++;
		PackedInt32Array children = dag->children_of(index);
		for (int k = 0; k < children.size(); k++) {
			if (children[k] >= 0 && children[k] < count) {
				stack.push_back(children[k]);
			}
		}
	}
	if (reached_count != count) {
		problems.push_back(vformat("%d of %d clusters unreachable from the root", count - reached_count, count));
	}

	// Two separate questions, and conflating them hid a real defect. cluster_mesh() reads the DAG, so it
	// reports geometry that exists but that nothing is bound to draw.
	int no_geometry = 0;
	int not_renderable = 0;
	for (int index = 0; index < count; index++) {
		if (lod->cluster_mesh(index).is_null()) {
			no_geometry++;
		}
		if (!lod->cluster_is_renderable(index)) {
			not_renderable++;
		}
	}
	if (no_geometry > 0) {
		problems.push_back(vformat("%d clusters have no geometry in the DAG", no_geometry));
	}
	// Only a PARTIAL binding is a defect. None bound at all means the LOD was never attached to a
	// renderer (a DAG built in code and validated directly), and flagging that was a false positive.
	if (not_renderable > 0 && not_renderable < count) {
		problems.push_back(vformat("%d of %d clusters have geometry but nothing bound to draw them - save the scene after regenerating", not_renderable, count));
	}

	section("structure", problems,
			vformat("%d clusters, %d levels, root %d, all reachable and bound", count, dag->levels[dag->root_index] + 1, dag->root_index));
	return problems.size() > 0 ? 1 : 0;
}

// --- The invariants that make local selection correct ---
//
// Monotonic error gives the cut a unique solution; identical error and bounds within a group are what
// stop a group being half-refined. Both are assumptions the pruned descent relies on, so a violation
// here means selection is silently unsound rather than merely suboptimal.
int GodotiteValidate::check_monotonicity() {
	LocalVector<String> problems;
	double min_error = GODOTITE_INF;
	double max_error = 0.0;

	// How much a containment test may be out by before it counts as a real violation: a fixed floor plus
	// a term proportional to the magnitudes involved, because the radii are stored as float32 and float
	// precision is relative rather than absolute.
	auto containment_slack = [](double p_parent_radius, double p_child_radius) {
		return EPSILON + MAX(p_parent_radius, p_child_radius) * 1e-5;
	};

	for (int index = 0; index < dag->cluster_count; index++) {
		const double error = dag->errors[index];
		if (!Math::is_inf(error)) {
			min_error = MIN(min_error, error);
			max_error = MAX(max_error, error);
		}
		if (error < 0.0) {
			problems.push_back(vformat("cluster %d has negative error %f", index, error));
		}

		PackedInt32Array children = dag->children_of(index);
		for (int k = 0; k < children.size(); k++) {
			const int child = children[k];
			if (dag->errors[child] > error + EPSILON) {
				problems.push_back(vformat("cluster %d error %f < child %d error %f (not monotonic)", index, error, child, dag->errors[child]));
			}
			// A child's parent_error must BE its parent's own error: same group, same value.
			if (Math::abs((double)dag->parent_errors[child] - error) > EPSILON) {
				problems.push_back(vformat("child %d parent_error %f != parent %d error %f (group sharing broken)", child, dag->parent_errors[child], index, error));
			}
			// The parent sphere has to enclose the child's, or projected error can come out smaller for
			// the parent at some view points and break monotonicity after projection.
			const double separation = dag->lod_centers[index].distance_to(dag->lod_centers[child]);
			// Tolerance SCALED to the radii being compared. An absolute epsilon is only right while
			// everything is about the same size: radii are stored as float32, whose precision is
			// relative, so at a radius of 2450 rounding alone is ~3e-4 against a fixed threshold of
			// 1e-4. That produced four "does not enclose" failures on Sponza whose real overshoots were
			// pure rounding.
			const double slack = containment_slack(dag->lod_radii[index], dag->lod_radii[child]);
			if (separation + dag->lod_radii[child] > dag->lod_radii[index] + slack) {
				problems.push_back(vformat("cluster %d sphere does not enclose child %d's", index, child));
				// Shell containment, the inner half of the same requirement. The parent's shell must
				// contain the child's, or the parent can report a LARGER distance than the child at some
				// view point, projected error stops being monotonic, and the cut can draw the same
				// surface twice or leave a hole. Allowing for the centres being apart, the parent's inner
				// radius may be at most the child's minus that separation.
				if (index < dag->lod_inner_radii.size() && child < dag->lod_inner_radii.size()) {
					const double allowed = MAX((double)dag->lod_inner_radii[child] - separation, 0.0);
					if (dag->lod_inner_radii[index] > allowed + containment_slack(dag->lod_radii[index], dag->lod_radii[child])) {
						problems.push_back(vformat("cluster %d shell inner %.3f exceeds child %d's %.3f (centres %.3f apart)",
								index, dag->lod_inner_radii[index], child, dag->lod_inner_radii[child], separation));
					}
				}
			}
		}
	}

	int hollow = 0;
	double max_inner = 0.0;
	for (int index = 0; index < MIN((int)dag->cluster_count, (int)dag->lod_inner_radii.size()); index++) {
		if (dag->lod_inner_radii[index] > 0.0) {
			hollow++;
			max_inner = MAX(max_inner, (double)dag->lod_inner_radii[index]);
		}
	}
	section("monotonicity", problems,
			vformat("error monotonic on every edge, group values shared, shells nested (error %.3f..%.3f; %d/%d clusters hollow, deepest inner radius %.1f)",
					min_error, max_error, hollow, dag->cluster_count, max_inner));
	return problems.size() > 0 ? 1 : 0;
}

// --- The cut is a cut ---
//
// Every root-to-leaf path must cross exactly ONE drawn cluster: 0 leaves a hole, 2 draws the same
// surface twice at different detail. Counting leaf clusters covered does NOT work: children is a
// dependency relation, not spatial containment, and the two clusters a group splits into share all of
// that group's children.
int GodotiteValidate::check_cut_validity() {
	LocalVector<String> problems;
	const double saved_threshold = lod->get_error_threshold();
	int tested = 0;
	int min_drawn = 1 << 30;
	int max_drawn = 0;

	const double scale = GodotiteMeasure::reference_screen_scale();
	for (double threshold : SWEEP_THRESHOLDS) {
		LocalVector<Vector3> points;
		sweep_points(points);
		for (uint32_t p = 0; p < points.size(); p++) {
			const Vector3 &view_point = points[p];
			lod->set_error_threshold(threshold);
			lod->select_cut(view_point, scale);
			tested++;
			min_drawn = MIN(min_drawn, (int)lod->get_drawn_clusters());
			max_drawn = MAX(max_drawn, (int)lod->get_drawn_clusters());
			int lowest = 0;
			int highest = 0;
			path_crossings(lowest, highest);
			if (lowest != 1 || highest != 1) {
				problems.push_back(vformat("threshold %.0f from %s: paths cross %d..%d drawn clusters", threshold, view_point, lowest, highest));
			}
		}
	}

	lod->set_error_threshold(saved_threshold);
	section("cut validity", problems,
			vformat("%d threshold/viewpoint combinations, every one a valid cut (%d..%d clusters drawn)", tested, min_drawn, max_drawn));
	return problems.size() > 0 ? 1 : 0;
}

// --- Two independent selectors must agree ---
//
// The pruned descent and the flat per-cluster test share no code path beyond the projection helpers.
// Agreement across the sweep is much stronger evidence than either alone, and is what would catch a
// bad pruning rule.
int GodotiteValidate::check_selectors_agree() {
	LocalVector<String> problems;
	const double saved_threshold = lod->get_error_threshold();
	int tested = 0;

	const double scale = GodotiteMeasure::reference_screen_scale();
	for (double threshold : SWEEP_THRESHOLDS) {
		LocalVector<Vector3> points;
		sweep_points(points);
		for (uint32_t p = 0; p < points.size(); p++) {
			const Vector3 &view_point = points[p];
			lod->set_error_threshold(threshold);
			lod->select_cut_flat(view_point, scale);
			LocalVector<uint8_t> flat;
			cut_bits(flat);
			lod->select_cut(view_point, scale);
			LocalVector<uint8_t> descent;
			cut_bits(descent);
			tested++;
			if (!bits_equal(flat, descent)) {
				problems.push_back(vformat("threshold %.0f from %s: flat drew %d, descent drew %d", threshold, view_point, count_ones(flat), count_ones(descent)));
			}
		}
	}

	lod->set_error_threshold(saved_threshold);
	section("selector agreement", problems, vformat("descent matches the flat reference on all %d combinations", tested));
	return problems.size() > 0 ? 1 : 0;
}

// --- The incremental selector agrees with the descent ---
//
// select_cut_incremental() updates the previous frame's cut instead of rebuilding it, and it skips any
// cluster whose stored slack says it cannot have flipped yet. Both are exactly the kind of
// optimisation that produces a *nearly* right answer, and a nearly right cut is a hole or a
// double-drawn surface. So it is driven along a continuous path here, the way a camera would move, and
// compared against a from-scratch descent at every step.
//
// Continuity is the point: a single view point would test nothing, since the first call with no usable
// cut simply delegates to select_cut() and would agree trivially.
int GodotiteValidate::check_incremental_agrees() {
	LocalVector<String> problems;
	const double saved_threshold = lod->get_error_threshold();
	const double scale = GodotiteMeasure::reference_screen_scale();
	int steps = 0;
	int flips = 0;

	const double thresholds[] = { 20.0, 120.0 };
	const double orbits[] = { 0.35, 1.4 }; // inside the mesh, then well outside it
	for (double threshold : thresholds) {
		lod->set_error_threshold(threshold);
		for (double orbit : orbits) {
			// Seed a cut, then move in small increments so each step is a genuine update.
			lod->select_cut(orbit_point(0.0, orbit), scale);
			LocalVector<uint8_t> previous;
			cut_bits(previous);
			for (int step = 1; step < 24; step++) {
				const Vector3 point = orbit_point((double)step / 24.0, orbit);
				lod->select_cut_incremental(point, scale);
				LocalVector<uint8_t> incremental;
				cut_bits(incremental);
				lod->select_cut(point, scale);
				LocalVector<uint8_t> expected;
				cut_bits(expected);
				steps++;
				if (!bits_equal(incremental, previous)) {
					flips++;
				}
				if (!bits_equal(incremental, expected)) {
					problems.push_back(vformat("threshold %.0f orbit %.2f step %d: incremental drew %d clusters, descent %d",
							threshold, orbit, step, count_ones(incremental), count_ones(expected)));
				}
				// Restore the incremental state so one divergence cannot mask every later step.
				lod->select_cut_incremental(point, scale);
				cut_bits(previous);
			}
		}
	}

	lod->set_error_threshold(saved_threshold);
	section("incremental selector", problems,
			vformat("matches the descent at all %d steps along 4 camera paths (%d of them changed the cut)", steps, flips));
	return problems.size() > 0 ? 1 : 0;
}

// --- The incremental selector does not DRIFT over many small steps ---
//
// check_incremental_agrees() calls select_cut() between every step, which resets the incremental
// state, so it only ever tests one step from a freshly descended cut, and cannot see an error that
// accumulates. It also jumps a full orbit in 24 steps, so the per-frame travel is always large.
//
// Both of those hid a real bug: camera travel was being spent against the cut's slack FLOOR on skipped
// frames but not against the per-cluster budgets, so after enough small steps every cluster looked
// like it still had credit, the cut stopped updating, and nodes froze at one cluster however close the
// camera came. Found by flying, not by validation.
//
// So this drives the same path twice instead: once incrementally, letting the state build up over many
// fine steps, and once by descent, and compares the two sequences of cuts. Steps are small enough that
// most of them are expected to change nothing, which is the case that was broken.
int GodotiteValidate::check_incremental_drift() {
	LocalVector<String> problems;
	const double saved_threshold = lod->get_error_threshold();
	const double scale = GodotiteMeasure::reference_screen_scale();
	const int STEPS = 160;
	int skipped = 0;
	int flips = 0;

	const double thresholds[] = { 20.0, 120.0 };
	for (double threshold : thresholds) {
		lod->set_error_threshold(threshold);
		LocalVector<Vector3> points;
		for (int step = 0; step < STEPS; step++) {
			// A slow spiral inward: small movement per step, and a steady approach so slack is genuinely
			// consumed rather than oscillating about a fixed distance.
			const double t = (double)step / (double)(STEPS - 1);
			points.push_back(orbit_point(t * 0.35, 1.5 - 1.1 * t));
		}

		lod->select_cut(points[0], 1.0);
		LocalVector<LocalVector<uint8_t>> incremental;
		incremental.resize(STEPS);
		for (int step = 0; step < STEPS; step++) {
			lod->select_cut_incremental(points[step], scale);
			cut_bits(incremental[step]);
			if (lod->get_last_visited() == 0) {
				skipped++;
			}
		}

		LocalVector<LocalVector<uint8_t>> expected;
		expected.resize(STEPS);
		for (int step = 0; step < STEPS; step++) {
			lod->select_cut(points[step], scale);
			cut_bits(expected[step]);
			if (step > 0 && !bits_equal(expected[step], expected[step - 1])) {
				flips++;
			}
		}

		for (int step = 0; step < STEPS; step++) {
			if (!bits_equal(incremental[step], expected[step])) {
				problems.push_back(vformat("threshold %.0f step %d of %d: incremental drew %d clusters, descent %d",
						threshold, step, STEPS, count_ones(incremental[step]), count_ones(expected[step])));
				break;
			}
		}
	}

	// A path whose correct cut never changes cannot distinguish a working selector from a frozen one, so
	// silence here would be meaningless rather than reassuring. Fail loudly instead.
	if (flips < 4) {
		problems.push_back(vformat("the reference cut changed only %d times over %d steps, so this path cannot tell a working incremental selector from one that stopped updating",
				flips, STEPS * 2));
	}

	lod->set_error_threshold(saved_threshold);
	section("incremental drift", problems,
			vformat("no drift over %d accumulated steps on 2 paths (%d needed no work, cut changed %d times)", STEPS * 2, skipped, flips));
	return problems.size() > 0 ? 1 : 0;
}

// --- A cut must not have cracks ---
//
// The rule the whole DAG exists to honour: simplification may lose detail, never continuity. The
// existing boundary counting is a per-cluster seam DENSITY metric within one level; it cannot see a
// crack, because a crack only exists between two clusters drawn at DIFFERENT levels, which no
// single-level measurement ever assembles.
//
// So: assemble the geometry actually drawn for a cut, weld it by position, and look at every edge with
// one incident triangle.
//
// Telling a crack from a legitimately open edge is the whole difficulty. The source outline cannot be
// compared position-by-position, because open outlines are coarsened and a level-3 outline runs
// through different points than the level-0 one. What survives coarsening is the VERTICES: an edge
// collapse snaps to an existing vertex, so a coarsened outline's endpoints are always original outline
// vertices. That gives the test:
//
//   an unpaired edge is legitimate only if BOTH endpoints are vertices of the source outline.
//
// A crack forms where two clusters at different levels fail to meet, and its endpoints are interior
// vertices, so it fails that test. The reference outline comes from the assembled level-0 clusters,
// which are a bit-exact copy of the source.
//
// The cuts are chosen first, then checked on the worker threads, several at once: in batches of at
// most CRACK_BATCH_TRIANGLES drawn triangles, which bounds the memory the edge tables take.
int GodotiteValidate::check_no_cracks() {
	LocalVector<String> problems;
	LocalVector<ClusterSurfaces> level_zero;
	for (int index = 0; index < dag->cluster_count; index++) {
		if (dag->levels[index] == 0 && lod->cluster_is_renderable(index)) {
			ClusterSurfaces surfaces;
			read_surfaces(lod->cluster_mesh(index), surfaces);
			level_zero.push_back(surfaces);
		}
	}
	HashSet<Vector3i> open_vertices;
	const double saved_threshold = lod->get_error_threshold();
	int worst = 0;
	int levels_seen = 0;

	LocalVector<Cut> cuts;
	const double scale = GodotiteMeasure::reference_screen_scale();
	for (double threshold : CRACK_SWEEP_THRESHOLDS) {
		LocalVector<Vector3> points;
		sweep_points(points);
		for (uint32_t p = 0; p < points.size(); p++) {
			lod->set_error_threshold(threshold);
			lod->select_cut(points[p], scale);
			Cut cut;
			cut.threshold = threshold;
			cut.view_point = points[p];
			cut.clusters = lod->get_drawn_clusters();
			cut.triangles = lod->get_drawn_triangles();
			HashSet<int> mixed;
			for (int index = 0; index < dag->cluster_count; index++) {
				if (!lod->cluster_is_renderable(index) || !lod->is_drawn(index)) {
					continue;
				}
				mixed.insert(dag->levels[index]);
				cut.drawn.push_back(index);
			}
			cut.levels = (int)mixed.size();
			cuts.push_back(cut);
		}
	}
	lod->set_error_threshold(saved_threshold);

	outline_vertices(level_zero, open_vertices);

	uint32_t start = 0;
	while (start < cuts.size()) {
		uint32_t end = start;
		int64_t batch_triangles = 0;
		while (end < cuts.size() && (end == start || batch_triangles + cuts[end].triangles <= CRACK_BATCH_TRIANGLES)) {
			batch_triangles += cuts[end].triangles;
			end++;
		}
		// Meshes are read here, on the main thread; the worker threads only read the arrays.
		HashMap<int, ClusterSurfaces> surfaces;
		for (uint32_t c = start; c < end; c++) {
			for (uint32_t i = 0; i < cuts[c].drawn.size(); i++) {
				const int index = cuts[c].drawn[i];
				if (!surfaces.has(index)) {
					ClusterSurfaces read;
					read_surfaces(lod->cluster_mesh(index), read);
					surfaces[index] = read;
				}
			}
		}
		godotite::parallel_for_coarse((int64_t)(end - start), [&](int64_t p_i) {
			Cut &cut = cuts[start + (uint32_t)p_i];
			crack_candidates(surfaces, cut.drawn, cut.candidates);
		});
		start = end;
	}

	for (uint32_t c = 0; c < cuts.size(); c++) {
		Cut &cut = cuts[c];
		for (uint32_t i = 0; i + 1 < cut.candidates.size(); i += 2) {
			const Vector3i a = cut.candidates[i];
			const Vector3i b = cut.candidates[i + 1];
			if (open_vertices.has(a) && open_vertices.has(b)) {
				continue;
			}
			// Then the slower test, which allows for compressed vertices' rounding.
			if (on_outline(open_vertices, a) && on_outline(open_vertices, b)) {
				continue;
			}
			cut.cracks++;
		}
		cut.candidates.clear();
	}

	for (uint32_t c = 0; c < cuts.size(); c++) {
		const Cut &cut = cuts[c];
		levels_seen = MAX(levels_seen, cut.levels);
		worst = MAX(worst, cut.cracks);
		if (cut.cracks > 0) {
			// Drawn-cluster and level counts are part of the message because they separate the two very
			// different faults this check can catch: a tear BETWEEN clusters can only happen with more
			// than one drawn, so cracks in a single-cluster cut mean the simplifier is opening holes
			// INSIDE a cluster.
			problems.push_back(vformat("threshold %.0f from %s: %d unpaired edge(s) not on the source outline, %d cluster(s) drawn across %d level(s)",
					cut.threshold, cut.view_point, cut.cracks, (int)cut.clusters, cut.levels));
		}
	}

	section("no cracks", problems,
			vformat("%d cuts watertight, up to %d levels mixed in one cut, %d source outline vertices",
					(int)cuts.size(), levels_seen, (int)open_vertices.size()));
	return problems.size() > 0 ? 1 : 0;
}

// --- Geometry quality, read back from the cluster meshes ---
//
// Reported rather than pass/failed: there is no threshold that is objectively wrong, and the useful
// thing is the trend across levels. Fold-over is judged against level 0's own convention, since the
// test mesh is an inside-out sphere whose winding is inverted relative to its normals.
int GodotiteValidate::report_geometry() {
	HashMap<int, LocalVector<int32_t>> by_level;
	LocalVector<int> levels;
	for (int index = 0; index < dag->cluster_count; index++) {
		const int level = dag->levels[index];
		if (!by_level.has(level)) {
			levels.push_back(level);
		}
		by_level[level].push_back(index);
	}
	if (levels.is_empty()) {
		return 0;
	}
	std::sort(levels.ptr(), levels.ptr() + levels.size());

	// Each cluster's meshes are read here, on the main thread, and measured on the worker threads, one
	// ClusterShape each. Two passes, since every level is judged against level 0: its winding
	// convention and its typical UV stretch come first.
	LocalVector<ClusterShape> shapes;
	shapes.resize(dag->cluster_count);
	for (int index = 0; index < dag->cluster_count; index++) {
		read_surfaces(lod->cluster_mesh(index), shapes[index].surfaces);
	}

	// Level 0's winding convention, established BEFORE counting anything. Derived at the end of level
	// 0's own pass, it meant level 0 could never report a fold: it printed 0.00% however bad the input
	// was, which a deliberately winding-flipped mesh exposed.
	const LocalVector<int32_t> &level_zero = by_level[levels[0]];
	godotite::parallel_for_coarse((int64_t)level_zero.size(), [&](int64_t p_i) {
		ClusterShape &shape = shapes[level_zero[p_i]];
		LocalVector<FaceInfo> faces;
		faces_of(shape.surfaces, faces);
		for (uint32_t f = 0; f < faces.size(); f++) {
			const FaceInfo &face = faces[f];
			if (face.area > 0.0) {
				shape.winding_sum += face.winding_dot;
			}
			if (face.uv_span >= 0.0 && face.world_span > 0.0) {
				shape.stretch_samples.push_back((float)(face.uv_span / face.world_span));
			}
		}
	});
	double reference_sign = 0.0;
	LocalVector<float> stretch_samples;
	for (uint32_t i = 0; i < level_zero.size(); i++) {
		const ClusterShape &shape = shapes[level_zero[i]];
		reference_sign += shape.winding_sum;
		for (uint32_t k = 0; k < shape.stretch_samples.size(); k++) {
			stretch_samples.push_back(shape.stretch_samples[k]);
		}
	}
	reference_sign = reference_sign > 0.0 ? 1.0 : (reference_sign < 0.0 ? -1.0 : 0.0);

	// Typical UV stretch in the source, so the tear test is relative to this mesh's own mapping.
	double reference_stretch = 0.0;
	if (!stretch_samples.is_empty()) {
		std::sort(stretch_samples.ptr(), stretch_samples.ptr() + stretch_samples.size());
		reference_stretch = stretch_samples[stretch_samples.size() / 2];
	}

	godotite::parallel_for_coarse((int64_t)dag->cluster_count, [&](int64_t p_index) {
		ClusterShape &shape = shapes[p_index];
		LocalVector<FaceInfo> faces;
		faces_of(shape.surfaces, faces);
		if (faces.is_empty()) {
			return;
		}
		shape.boundary = boundary_edge_count(shape.surfaces);
		shape.triangles = (int)faces.size();
		for (uint32_t f = 0; f < faces.size(); f++) {
			const FaceInfo &face = faces[f];
			shape.area += face.area;
			if (face.area <= 0.0) {
				continue;
			}
			if (face.aspect < 0.087) {
				shape.thin++;
			}
			if (face.winding_dot * reference_sign < 0.0) {
				shape.folded++;
			}
			// UV stretch: UV span over world span. A raw UV span flags size rather than tearing, since a
			// coarse triangle legitimately covers more of the map. The ratio is scale-free: a triangle
			// bridging a collapsed seam is small in the world and huge in UV.
			if (reference_stretch > 0.0 && face.uv_span >= 0.0 && face.world_span > 0.0 &&
					face.uv_span / face.world_span > reference_stretch * 4.0) {
				shape.torn++;
			}
		}
		shape.surfaces.clear();
	});

	lines.push_back("");
	lines.push_back("geometry by level (fold% is against level 0's winding convention)");
	lines.push_back("   L | clusters |   tris | fold% | thin% |  torn |    area |   bnd | bnd/sqrt(t)");

	// Size-independent seam density, peaked over levels. Boundary/triangles rises as ~1/sqrt(tris) on
	// its own as clusters shrink up the DAG, so it flags nothing; dividing by sqrt(tris) removes that and
	// makes two builds comparable.
	double peak_density = 0.0;
	int peak_level = 0;

	for (uint32_t li = 0; li < levels.size(); li++) {
		const int level = levels[li];
		int clusters = 0;
		int triangles = 0;
		int folded = 0;
		int thin = 0;
		int torn = 0;
		double area = 0.0;
		int boundary = 0;
		double density_sum = 0.0;
		const LocalVector<int32_t> &members = by_level[level];
		for (uint32_t m = 0; m < members.size(); m++) {
			const ClusterShape &shape = shapes[members[m]];
			if (shape.triangles == 0) {
				continue;
			}
			clusters++;
			boundary += shape.boundary;
			// Averaged per cluster, not computed from the level totals: a level holding one large and
			// one tiny cluster is not the same as two average ones, and the totals hide that.
			density_sum += (double)shape.boundary / Math::sqrt(MAX((double)shape.triangles, 1.0));
			triangles += shape.triangles;
			area += shape.area;
			thin += shape.thin;
			folded += shape.folded;
			torn += shape.torn;
		}
		const int denominator = MAX(triangles, 1);
		const double density = density_sum / MAX(clusters, 1);
		if (density > peak_density) {
			peak_density = density;
			peak_level = level;
		}
		lines.push_back(vformat("  %2d |   %4d   | %6d | %5.2f | %5.2f | %6d | %9.0f | %5d | %8.2f",
				level, clusters, triangles, 100.0 * folded / denominator, 100.0 * thin / denominator, torn, area, boundary, density));
	}

	lines.push_back(vformat("peak bnd/sqrt(t) = %.2f at level %d - lower is less locked perimeter per cluster", peak_density, peak_level));
	return 0;
}
