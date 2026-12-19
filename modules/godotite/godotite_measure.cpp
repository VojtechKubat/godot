/**************************************************************************/
/*  godotite_measure.cpp                                                  */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

#include "godotite_measure.h"

#include "build/godotite_common.h"
#include "build/godotite_mesh.h"
#include "godotite_lod.h"

#include "core/math/aabb.h"
#include "core/math/vector2i.h"
#include "core/math/vector4.h"
#include "core/os/os.h"
#include "scene/resources/mesh.h"

// Ported from tools/godotite_measure.gd

static constexpr double GODOTITE_INF = std::numeric_limits<double>::infinity();

double GodotiteMeasure::reference_screen_scale() {
	return REFERENCE_HEIGHT / (2.0 * Math::tan(Math::deg_to_rad(REFERENCE_FOV) * 0.5));
}

GodotiteMeasure::GodotiteMeasure(GodotiteLOD *p_lod, const LocalVector<double> &p_thresholds, const Vector3 &p_view_point, int p_max_samples) {
	lod = p_lod;
	if (lod != nullptr) {
		dag = lod->get_dag();
	}
	thresholds = p_thresholds;
	view_point = p_view_point;
	max_samples = p_max_samples;
}

String GodotiteMeasure::ordinal(int p_n) {
	int mod100 = p_n % 100;
	if (mod100 == 11 || mod100 == 12 || mod100 == 13) {
		return vformat("%dth", p_n);
	}
	switch (p_n % 10) {
		case 1:
			return vformat("%dst", p_n);
		case 2:
			return vformat("%dnd", p_n);
		case 3:
			return vformat("%drd", p_n);
		default:
			return vformat("%dth", p_n);
	}
}

// Sets up the sweep: the reference points, subsampled evenly when there are more than max_samples,
// and the report header. A subsampled run can only ever UNDERSTATE the max, worth remembering when
// reading one.
void GodotiteMeasure::setup() {
	if (lod == nullptr || dag.is_null() || !dag->is_valid()) {
		report = "no valid DAG";
		phase = PHASE_DONE;
		return;
	}

	LocalVector<Vector2> uvs;
	reference_points_of(lod, 1, reference_points, uvs);
	if (reference_points.is_empty()) {
		report = "no level-0 geometry to measure against";
		phase = PHASE_DONE;
		return;
	}
	const int64_t unique = reference_points.size();
	if (max_samples > 0 && unique > max_samples) {
		const int64_t stride = (int64_t)Math::ceil((double)unique / max_samples);
		LocalVector<Vector3> kept_points;
		LocalVector<Vector2> kept_uvs;
		for (int64_t i = 0; i < unique; i += stride) {
			kept_points.push_back(reference_points[i]);
			kept_uvs.push_back(uvs[i]);
		}
		reference_points = kept_points;
		uvs = kept_uvs;
	}
	reference_uvs = uvs;

	saved_threshold = lod->get_error_threshold();
	String subsample;
	if ((int64_t)reference_points.size() != unique) {
		subsample = vformat(" (every %s of %d)", ordinal((int)Math::ceil((double)unique / reference_points.size())), (int)unique);
	}
	lines.push_back(vformat("measured error vs cost, %d reference points%s, view point %s",
			(int)reference_points.size(), subsample, view_point));
	lines.push_back(vformat("screen scale %.0f (%dp @ %.0f deg vertical FOV)",
			reference_screen_scale(), (int)REFERENCE_HEIGHT, REFERENCE_FOV));
	lines.push_back("");
	// max/T is the calibration: error_threshold PROMISES no more than T pixels of error, so a ratio
	// above 1.0 is a broken promise and one far below it means the threshold is buying detail nobody
	// can see. It is the only column that says whether a value of T is right rather than merely
	// expensive.
	lines.push_back("  thresh | clusters | draws |   tris | max px | max/T | p95 px | uv med | uv p95");
	phase = PHASE_ANNOUNCE;
}

void GodotiteMeasure::finish() {
	lod->set_error_threshold(saved_threshold);
	String text;
	for (uint32_t i = 0; i < lines.size(); i++) {
		if (i > 0) {
			text += "\n";
		}
		text += lines[i];
	}
	report = text;
	phase = PHASE_DONE;
}

bool GodotiteMeasure::step() {
	if (phase == PHASE_SETUP) {
		setup();
	}
	if (phase == PHASE_DONE) {
		return false;
	}

	if (phase == PHASE_ANNOUNCE) {
		// The line is logged now and the threshold measured on the next call, a frame later, so the
		// line shows while the work runs.
		godotite::log(vformat("  threshold %s (%d of %d)...", thresholds[next_threshold], next_threshold + 1, (int)thresholds.size()));
		phase = PHASE_RUN;
		return true;
	}

	// PHASE_RUN: measure one threshold.
	const double threshold = thresholds[next_threshold];
	const uint64_t started = OS::get_singleton()->get_ticks_msec();
	lod->set_error_threshold(threshold);
	lod->select_cut(view_point, reference_screen_scale());
	const int cluster_count = dag->cluster_count;
	LocalVector<int32_t> cut;
	for (int index = 0; index < cluster_count; index++) {
		if (lod->is_drawn(index)) {
			cut.push_back(index);
		}
	}

	// A threshold that selects the same cut as one already measured reuses its result.
	const Deviation *found = nullptr;
	for (uint32_t i = 0; i < measured.size(); i++) {
		if (measured[i].cut.size() == cut.size() && (cut.is_empty() || memcmp(measured[i].cut.ptr(), cut.ptr(), cut.size() * sizeof(int32_t)) == 0)) {
			found = &measured[i].result;
			break;
		}
	}
	Deviation result;
	if (found != nullptr) {
		result = *found;
	} else {
		result = measure(lod, reference_points, view_point, reference_uvs);
		Measured entry;
		entry.cut = cut;
		entry.result = result;
		measured.push_back(entry);
	}
	lines.push_back(vformat("  %6.1f |   %6d | %5d | %6d | %6.2f | %5.2f | %6.2f | %6.4f | %6.4f",
			threshold, (int)result.clusters, (int)result.surfaces, (int)result.triangles, result.max_pixels,
			result.max_pixels / MAX(threshold, 0.001), result.p95_pixels, result.uv_median, result.uv_p95));
	const double seconds = (double)(OS::get_singleton()->get_ticks_msec() - started) / 1000.0;
	if (seconds >= 1.0) {
		godotite::log(vformat("  threshold %s took %.1f s", threshold, seconds));
	}

	next_threshold++;
	if (next_threshold >= (int)thresholds.size()) {
		finish();
		return false;
	}
	phase = PHASE_ANNOUNCE;
	return true;
}

// Unique vertex positions of the level-0 clusters, which are the source triangles unchanged.
//
// Deduplicated by quantised position so a seam vertex, which exists once per attribute island, does
// not get weighted several times in the mean.
void GodotiteMeasure::reference_points_of(GodotiteLOD *p_lod, int p_stride, LocalVector<Vector3> &r_points, LocalVector<Vector2> &r_uvs) {
	const Ref<GodotiteDAG> dag = p_lod->get_dag();
	HashSet<Vector3i> seen;
	int64_t kept = 0;
	for (int index = 0; index < dag->cluster_count; index++) {
		if (dag->levels[index] != 0) {
			continue;
		}
		Ref<Mesh> mesh = p_lod->cluster_mesh(index);
		if (mesh.is_null()) {
			continue;
		}
		for (int surface = 0; surface < mesh->get_surface_count(); surface++) {
			Array arrays = mesh->surface_get_arrays(surface);
			if (arrays.size() <= Mesh::ARRAY_VERTEX || arrays[Mesh::ARRAY_VERTEX].get_type() != Variant::PACKED_VECTOR3_ARRAY) {
				continue;
			}
			PackedVector3Array vertices = arrays[Mesh::ARRAY_VERTEX];
			PackedVector2Array surface_uvs;
			if (arrays[Mesh::ARRAY_TEX_UV].get_type() == Variant::PACKED_VECTOR2_ARRAY) {
				surface_uvs = arrays[Mesh::ARRAY_TEX_UV];
			}
			for (int i = 0; i < vertices.size(); i++) {
				Vector3i key = Vector3i((vertices[i] / GodotiteMesh::WELD_TOLERANCE).round());
				if (seen.has(key)) {
					continue;
				}
				seen.insert(key);
				kept++;
				if (kept % p_stride == 0) {
					r_points.push_back(vertices[i]);
					r_uvs.push_back(i < surface_uvs.size() ? surface_uvs[i] : Vector2());
				}
			}
		}
	}
}

// Every triangle of every drawn cluster, flattened to three corners each, with the matching UVs in a
// parallel array so a point located on the surface can be asked what it is textured with.
void GodotiteMeasure::drawn_triangles(GodotiteLOD *p_lod, LocalVector<Vector3> &r_corners, LocalVector<Vector2> &r_uvs) {
	const Ref<GodotiteDAG> dag = p_lod->get_dag();
	for (int index = 0; index < dag->cluster_count; index++) {
		if (!p_lod->is_drawn(index)) {
			continue;
		}
		Ref<Mesh> mesh = p_lod->cluster_mesh(index);
		if (mesh.is_null()) {
			continue;
		}
		for (int surface = 0; surface < mesh->get_surface_count(); surface++) {
			Array arrays = mesh->surface_get_arrays(surface);
			if (arrays.size() <= Mesh::ARRAY_VERTEX || arrays[Mesh::ARRAY_VERTEX].get_type() != Variant::PACKED_VECTOR3_ARRAY) {
				continue;
			}
			PackedVector3Array vertices = arrays[Mesh::ARRAY_VERTEX];
			PackedVector2Array surface_uvs;
			if (arrays[Mesh::ARRAY_TEX_UV].get_type() == Variant::PACKED_VECTOR2_ARRAY) {
				surface_uvs = arrays[Mesh::ARRAY_TEX_UV];
			}
			// Per-triangle corner indices, whether the surface is indexed or not.
			const bool indexed = arrays[Mesh::ARRAY_INDEX].get_type() == Variant::PACKED_INT32_ARRAY;
			PackedInt32Array indices;
			if (indexed) {
				indices = arrays[Mesh::ARRAY_INDEX];
			}
			const int corner_count = indexed ? indices.size() : vertices.size();
			for (int c = 0; c < corner_count; c++) {
				const int corner = indexed ? indices[c] : c;
				r_corners.push_back(vertices[corner]);
				r_uvs.push_back(corner < surface_uvs.size() ? surface_uvs[corner] : Vector2());
			}
		}
	}
}

// cell -> the triangles overlapping it, as runs: cell -> Vector2i(start, count) into the flat
// triangles array. A triangle is registered in every cell its AABB spans, so a large coarse triangle
// is found from anywhere along its length.
//
// Flattened: each cell's triangles as a run in one array. Read by every worker thread at once.
void GodotiteMeasure::build_grid(const LocalVector<Vector3> &p_corners, double p_cell_size, HashMap<Vector3i, Vector2i> &r_runs, LocalVector<int32_t> &r_triangles) {
	HashMap<Vector3i, LocalVector<int32_t>> grid;
	const int64_t triangle_count = p_corners.size() / 3;
	const real_t cell = (real_t)p_cell_size;
	for (int64_t triangle = 0; triangle < triangle_count; triangle++) {
		const Vector3 &a = p_corners[triangle * 3];
		const Vector3 &b = p_corners[triangle * 3 + 1];
		const Vector3 &c = p_corners[triangle * 3 + 2];
		Vector3i low = Vector3i((a.min(b).min(c) / cell).floor());
		Vector3i high = Vector3i((a.max(b).max(c) / cell).floor());
		for (int x = low.x; x <= high.x; x++) {
			for (int y = low.y; y <= high.y; y++) {
				for (int z = low.z; z <= high.z; z++) {
					grid[Vector3i(x, y, z)].push_back((int32_t)triangle);
				}
			}
		}
	}
	for (const KeyValue<Vector3i, LocalVector<int32_t>> &kv : grid) {
		r_runs[kv.key] = Vector2i((int32_t)r_triangles.size(), (int32_t)kv.value.size());
		for (uint32_t i = 0; i < kv.value.size(); i++) {
			r_triangles.push_back(kv.value[i]);
		}
	}
}

// Distance from a point to the nearest drawn triangle, searching outward a ring at a time.
//
// The stop condition is what makes this exact rather than approximate: a ring at radius r cannot
// contain anything closer than (r - 1) * cell_size, so once the best distance found is under that,
// no further ring can improve it.
//
// Each candidate is first tested against its bounding sphere (centre and radius per triangle): a
// triangle whose sphere is already farther than the best found cannot be closer.
double GodotiteMeasure::closest_distance(const Vector3 &p_point, const LocalVector<Vector3> &p_corners, const HashMap<Vector3i, Vector2i> &p_runs, const LocalVector<int32_t> &p_triangles, const LocalVector<Vector4> &p_bounds, double p_cell_size, int32_t &r_hit) {
	const Vector3i center = Vector3i((p_point / (real_t)p_cell_size).floor());
	double best = GODOTITE_INF;
	int32_t best_triangle = -1;
	for (int ring = 0; ring < MAX_RING; ring++) {
		if (best < (double)(ring - 1) * p_cell_size) {
			break;
		}
		for (int x = center.x - ring; x <= center.x + ring; x++) {
			for (int y = center.y - ring; y <= center.y + ring; y++) {
				for (int z = center.z - ring; z <= center.z + ring; z++) {
					// Only the shell of the cube; the interior was covered by smaller rings.
					if (Math::abs(x - center.x) != ring && Math::abs(y - center.y) != ring && Math::abs(z - center.z) != ring) {
						continue;
					}
					const Vector2i *run = p_runs.getptr(Vector3i(x, y, z));
					if (run == nullptr) {
						continue;
					}
					for (int slot = run->x; slot < run->x + run->y; slot++) {
						const int32_t triangle = p_triangles[slot];
						const Vector4 &sphere = p_bounds[triangle];
						if ((double)(p_point - Vector3(sphere.x, sphere.y, sphere.z)).length() - (double)sphere.w >= best) {
							continue;
						}
						double distance = point_triangle_distance(p_point, p_corners[triangle * 3], p_corners[triangle * 3 + 1], p_corners[triangle * 3 + 2]);
						if (distance < best) {
							best = distance;
							best_triangle = triangle;
						}
					}
				}
			}
		}
	}
	r_hit = best_triangle;
	return Math::is_inf(best) ? -1.0 : best;
}

// Closest distance from a point to a triangle, by region test on the triangle's plane basis.
double GodotiteMeasure::point_triangle_distance(const Vector3 &p_point, const Vector3 &p_a, const Vector3 &p_b, const Vector3 &p_c) {
	const Vector3 ab = p_b - p_a;
	const Vector3 ac = p_c - p_a;
	const Vector3 ap = p_point - p_a;

	const double d1 = ab.dot(ap);
	const double d2 = ac.dot(ap);
	if (d1 <= 0.0 && d2 <= 0.0) {
		return ap.length();
	}

	const Vector3 bp = p_point - p_b;
	const double d3 = ab.dot(bp);
	const double d4 = ac.dot(bp);
	if (d3 >= 0.0 && d4 <= d3) {
		return bp.length();
	}

	const Vector3 cp = p_point - p_c;
	const double d5 = ab.dot(cp);
	const double d6 = ac.dot(cp);
	if (d6 >= 0.0 && d5 <= d6) {
		return cp.length();
	}

	const double vc = d1 * d4 - d3 * d2;
	if (vc <= 0.0 && d1 >= 0.0 && d3 <= 0.0) {
		const double v = !Math::is_equal_approx(d1, d3) ? d1 / (d1 - d3) : 0.0;
		return (p_point - (p_a + ab * v)).length();
	}

	const double vb = d5 * d2 - d1 * d6;
	if (vb <= 0.0 && d2 >= 0.0 && d6 <= 0.0) {
		const double w = !Math::is_equal_approx(d2, d6) ? d2 / (d2 - d6) : 0.0;
		return (p_point - (p_a + ac * w)).length();
	}

	const double va = d3 * d6 - d5 * d4;
	if (va <= 0.0 && (d4 - d3) >= 0.0 && (d5 - d6) >= 0.0) {
		const double denominator = (d4 - d3) + (d5 - d6);
		const double w = !Math::is_zero_approx(denominator) ? (d4 - d3) / denominator : 0.0;
		return (p_point - (p_b + (p_c - p_b) * w)).length();
	}

	const double denom = va + vb + vc;
	if (Math::is_zero_approx(denom)) {
		return ap.length();
	}
	return (p_point - (p_a + ab * (vb / denom) + ac * (vc / denom))).length();
}

// Barycentric weights of the point on the triangle's plane, clamped into the triangle.
//
// Used only to read an interpolated attribute, so a point slightly off the surface is projected
// rather than rejected: the reference points sit on the SOURCE surface, which by definition is not
// quite where the simplified one is.
Vector3 GodotiteMeasure::barycentric(const Vector3 &p_point, const Vector3 &p_a, const Vector3 &p_b, const Vector3 &p_c) {
	const Vector3 v0 = p_b - p_a;
	const Vector3 v1 = p_c - p_a;
	const Vector3 v2 = p_point - p_a;
	const double d00 = v0.dot(v0);
	const double d01 = v0.dot(v1);
	const double d11 = v1.dot(v1);
	const double d20 = v2.dot(v0);
	const double d21 = v2.dot(v1);
	const double denominator = d00 * d11 - d01 * d01;
	if (Math::is_zero_approx(denominator)) {
		return Vector3(1.0, 0.0, 0.0);
	}
	double v = (d11 * d20 - d01 * d21) / denominator;
	double w = (d00 * d21 - d01 * d20) / denominator;
	v = CLAMP(v, 0.0, 1.0);
	w = CLAMP(w, 0.0, 1.0 - v);
	return Vector3(1.0 - v - w, v, w);
}

GodotiteMeasure::Deviation GodotiteMeasure::measure(GodotiteLOD *p_lod, const LocalVector<Vector3> &p_reference_points, const Vector3 &p_view_point, const LocalVector<Vector2> &p_reference_uvs) {
	Deviation result;
	result.clusters = p_lod->get_drawn_clusters();
	result.surfaces = p_lod->get_drawn_surfaces();
	result.triangles = p_lod->get_drawn_triangles();

	LocalVector<Vector3> corners;
	LocalVector<Vector2> drawn_uvs;
	drawn_triangles(p_lod, corners, drawn_uvs);
	if (corners.is_empty()) {
		return result;
	}

	AABB bounds(corners[0], Vector3());
	for (uint32_t i = 0; i < corners.size(); i++) {
		bounds.expand_to(corners[i]);
	}

	// Cell size is the LARGER of a fixed subdivision and the mean triangle extent. Sizing the grid from
	// the bounds alone works only while triangles are small: a coarse cut's triangles each span a large
	// part of the mesh, get registered into thousands of cells, and the build cost explodes. Matching
	// the cells to the triangles keeps the cells-per-triangle count near constant at every level of
	// coarseness.
	double extent_sum = 0.0;
	const int64_t triangle_count = corners.size() / 3;
	for (int64_t triangle = 0; triangle < triangle_count; triangle++) {
		const Vector3 &a = corners[triangle * 3];
		const Vector3 &b = corners[triangle * 3 + 1];
		const Vector3 &c = corners[triangle * 3 + 2];
		extent_sum += (a.max(b).max(c) - a.min(b).min(c)).length();
	}
	const double cell_size = MAX(
			MAX((double)bounds.size[bounds.get_longest_axis_index()], 0.001) / GRID_DIM,
			extent_sum / MAX(triangle_count, (int64_t)1));
	HashMap<Vector3i, Vector2i> runs;
	LocalVector<int32_t> grid_triangles;
	build_grid(corners, cell_size, runs, grid_triangles);
	LocalVector<Vector4> spheres;
	spheres.resize(triangle_count);
	for (int64_t triangle = 0; triangle < triangle_count; triangle++) {
		const Vector3 &a = corners[triangle * 3];
		const Vector3 &b = corners[triangle * 3 + 1];
		const Vector3 &c = corners[triangle * 3 + 2];
		const Vector3 center = (a + b + c) / 3.0;
		const double radius = MAX((double)center.distance_to(a), MAX((double)center.distance_to(b), (double)center.distance_to(c)));
		spheres[triangle] = Vector4(center.x, center.y, center.z, radius);
	}

	// Cluster meshes are in the LOD node's local space, so the view point has to join them there.
	// select_cut() does the same conversion internally.
	const Vector3 local_view = p_lod->is_inside_tree() ? p_lod->to_local(p_view_point) : p_view_point;

	// The search for each point is independent and only reads what was built above, so it runs on the
	// worker threads, in parts each written by one thread only; the parts are merged here.
	const bool measure_uvs = p_reference_uvs.size() == p_reference_points.size();
	const int64_t point_count = p_reference_points.size();
	const int part_count = CLAMP(OS::get_singleton()->get_processor_count() * 4, 1, (int)MAX(point_count, (int64_t)1));
	LocalVector<Part> parts;
	parts.resize(part_count);
	for (int p = 0; p < part_count; p++) {
		parts[p].start = point_count * p / part_count;
		parts[p].end = point_count * (p + 1) / part_count;
	}
	const double screen_scale = reference_screen_scale();
	godotite::parallel_for_coarse(part_count, [&](int64_t p) {
		Part &part = parts[p];
		for (int64_t index = part.start; index < part.end; index++) {
			const Vector3 &point = p_reference_points[index];
			int32_t hit = -1;
			double distance = closest_distance(point, corners, runs, grid_triangles, spheres, cell_size, hit);
			if (distance < 0.0) {
				continue;
			}
			if (measure_uvs && hit >= 0) {
				const int64_t t = hit;
				Vector3 weights = barycentric(point, corners[t * 3], corners[t * 3 + 1], corners[t * 3 + 2]);
				Vector2 found = drawn_uvs[t * 3] * weights.x + drawn_uvs[t * 3 + 1] * weights.y + drawn_uvs[t * 3 + 2] * weights.z;
				part.uv_errors.push_back(found.distance_to(p_reference_uvs[index]));
			}
			// Each sample is priced at its OWN distance to the camera. Using one distance for the whole
			// mesh would make a near cluster and a far one look equally wrong.
			const double to_camera = MAX((double)point.distance_to(local_view), GodotiteLOD::MIN_PROJECTION_DISTANCE);
			const double pixels = distance * screen_scale / to_camera;
			part.max_world = MAX(part.max_world, distance);
			part.world_sum += distance;
			part.pixel_distances.push_back((float)pixels);
		}
	});

	LocalVector<float> pixel_distances;
	LocalVector<float> uv_errors;
	double world_sum = 0.0;
	double pixel_sum = 0.0;
	for (uint32_t p = 0; p < parts.size(); p++) {
		const Part &part = parts[p];
		result.max_world = MAX(result.max_world, part.max_world);
		world_sum += part.world_sum;
		for (uint32_t i = 0; i < part.pixel_distances.size(); i++) {
			pixel_distances.push_back(part.pixel_distances[i]);
		}
		for (uint32_t i = 0; i < part.uv_errors.size(); i++) {
			uv_errors.push_back(part.uv_errors[i]);
		}
	}
	for (uint32_t i = 0; i < pixel_distances.size(); i++) {
		result.max_pixels = MAX(result.max_pixels, (double)pixel_distances[i]);
		pixel_sum += pixel_distances[i];
	}

	if (!uv_errors.is_empty()) {
		std::sort(uv_errors.ptr(), uv_errors.ptr() + uv_errors.size());
		result.uv_median = uv_errors[uv_errors.size() / 2];
		result.uv_p95 = uv_errors[MIN((int64_t)(uv_errors.size() * 0.95), (int64_t)uv_errors.size() - 1)];
	}

	result.samples = pixel_distances.size();
	if (result.samples > 0) {
		result.mean_world = world_sum / result.samples;
		result.mean_pixels = pixel_sum / result.samples;
		std::sort(pixel_distances.ptr(), pixel_distances.ptr() + pixel_distances.size());
		result.p95_pixels = pixel_distances[MIN((int64_t)(result.samples * 0.95), result.samples - 1)];
	}
	return result;
}
