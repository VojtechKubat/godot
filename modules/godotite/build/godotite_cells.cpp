/**************************************************************************/
/*  godotite_cells.cpp                                                    */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

#include "godotite_cells.h"

#include "godotite_build_job.h"

// Ported from GodotiteCells.cs

namespace {

// C# "{n:N0}": an integer with thousands separators.
String fmt_n(int64_t p_value) {
	String digits = String::num_int64(p_value < 0 ? -p_value : p_value);
	String out;
	int len = digits.length();
	for (int i = 0; i < len; i++) {
		if (i > 0 && (len - i) % 3 == 0) {
			out += ",";
		}
		out += digits[i];
	}
	return p_value < 0 ? "-" + out : out;
}

} // namespace

// ============================================================================================
// GodotiteCellBuild
// ============================================================================================

void GodotiteCellBuild::build() {
	progress->message("native: planning cells" + GodotiteBuildProgress::memory());
	GodotiteMesh::CellPlan plan = source->plan_cells(cell_triangles, include_tangents);
	progress->message(vformat("native: %s cells of up to %s triangles, %s positions on their borders, a band of %s triangles round them%s",
			fmt_n(plan.cells.size()), fmt_n(cell_triangles), fmt_n(plan.border_count), fmt_n(plan.band.size()),
			GodotiteBuildProgress::memory()));

	if (plan.cells.is_empty()) {
		// The C# would have dereferenced a null DAG here.
		progress->fail("chunked build: the mesh has no triangles");
		return;
	}

	// The band first: the border positions' data, as the merge will need it.
	LocalVector<GodotiteMesh::MeshPart> parts;
	parts.resize(1 + plan.cells.size());
	parts[0] = border_part(plan);
	GodotiteDagBuilder::collect_garbage();

	LocalVector<GodotiteDagBuilder::Cluster *> top;
	int custom_format[GodotiteMesh::CHANNEL_COUNT] = { -1, -1, -1, -1, -1 };
	bool bridging = false;
	for (uint32_t c = 0; c < plan.cells.size(); c++) {
		String label = vformat("cell %d/%d, ", (int)c + 1, (int)plan.cells.size());
		progress->message(vformat("native: %sparsing %s triangles%s", label, fmt_n(plan.cells[c].size()),
				GodotiteBuildProgress::memory()));
		GodotiteMesh *cell = parse(plan, plan.cells[c]);
		cell->pinned.resize_initialized(cell->positions.size());
		for (uint32_t p = 0; p < cell->positions.size(); p++) {
			cell->pinned[p] = plan.border[cell->global_position[p]];
		}
		for (int k = 0; k < GodotiteMesh::CHANNEL_COUNT; k++) {
			custom_format[k] = cell->custom_format[k];
		}

		bool cell_bridging = false;
		LocalVector<GodotiteDagBuilder::Cluster *> leaf_clusters = leaves(cell, label, cell_bridging);
		if (progress->has_failed()) {
			memdelete(cell);
			return;
		}
		bridging |= cell_bridging;
		dag->stop_at_triangles = MAX((int)plan.cells[c].size() / CELL_REDUCTION, 1);
		dag->level_label = label;
		progress->message("native: " + label + "building DAG" + GodotiteBuildProgress::memory());
		dag->build_cluster_dag(std::move(leaf_clusters));
		if (progress->has_failed()) {
			memdelete(cell);
			return;
		}

		// The top level, carried to the merge in the whole mesh's numbering, with the data of its
		// positions; the band carries the border's. (C# SortedSet: ascending, each once.)
		LocalVector<int> used;
		for (GodotiteDagBuilder::Cluster *cluster : dag->top) {
			for (const Triangle &tri : cluster->triangles) {
				if (!cell->pinned[tri.i0]) {
					used.push_back(tri.i0);
				}
				if (!cell->pinned[tri.i1]) {
					used.push_back(tri.i1);
				}
				if (!cell->pinned[tri.i2]) {
					used.push_back(tri.i2);
				}
			}
		}
		std::sort(used.ptr(), used.ptr() + used.size());
		int *used_end = std::unique(used.ptr(), used.ptr() + used.size());
		used.resize(used_end - used.ptr());
		GodotiteMesh::MeshPart &part = parts[1 + c];
		cell->export_positions(used, part);
		for (GodotiteDagBuilder::Cluster *cluster : dag->top) {
			LocalVector<Triangle> &triangles = cluster->triangles;
			for (uint32_t t = 0; t < triangles.size(); t++) {
				triangles[t] = renumber(triangles[t], cell->global_position, cell->global_corner);
			}
			top.push_back(cluster);
		}
		progress->message(vformat("native: %s%d clusters carried to the merge%s", label, (int)dag->top.size(),
				GodotiteBuildProgress::memory()));
		dag->top.reset();
		memdelete(cell);
		GodotiteDagBuilder::collect_garbage();
	}

	// The merge: one mesh from every cell's top level, built on to the root.
	source->release_source();
	HashMap<int, int> position_of;
	HashMap<int, int> corner_of;
	GodotiteMesh *merged = GodotiteMesh::assemble(parts, plan, custom_format, include_tangents, attribute_weight,
			uv_distortion_weight, custom_weight, color_weight, position_of, corner_of);
	parts.clear();
	for (GodotiteDagBuilder::Cluster *cluster : top) {
		LocalVector<Triangle> &triangles = cluster->triangles;
		for (uint32_t t = 0; t < triangles.size(); t++) {
			Triangle tri = triangles[t];
			Triangle merged_tri(position_of[tri.i0], position_of[tri.i1], position_of[tri.i2]);
			merged_tri.c0 = corner_of[tri.c0];
			merged_tri.c1 = corner_of[tri.c1];
			merged_tri.c2 = corner_of[tri.c2];
			merged_tri.material = tri.material;
			triangles[t] = merged_tri;
		}
	}
	int merged_triangles = 0;
	for (GodotiteDagBuilder::Cluster *cluster : top) {
		merged_triangles += (int)cluster->triangles.size();
	}
	progress->message(vformat("native: merging %d clusters, %s triangles over %s positions%s", (int)top.size(),
			fmt_n(merged_triangles), fmt_n(merged->positions.size()), GodotiteBuildProgress::memory()));

	GodotiteDagBuilder *final_dag = dag;
	final_dag->use_mesh(merged);
	final_dag->stop_at_triangles = 0;
	final_dag->level_label = "merged, ";
	final_dag->bridging_active = bridging;
	final_dag->recompute_mesh_boundary_edges(top);
	for (GodotiteDagBuilder::Cluster *cluster : top) {
		cluster->boundary_edges = GodotiteDagBuilder::compute_boundary_edges(cluster->triangles, &merged->non_manifold_edges);
	}
	final_dag->build_cluster_dag(std::move(top));
	// The builder needs the mesh only while build_cluster_dag runs (see GodotiteDagBuilder::use_mesh).
	memdelete(merged);
}

LocalVector<GodotiteDagBuilder::Cluster *> GodotiteCellBuild::leaves(GodotiteMesh *p_cell, const String &p_label, bool &r_bridging) {
	p_cell->build_triangle_adjacency();
	progress->message("native: " + p_label + "leaf clustering" + GodotiteBuildProgress::memory());
	GodotiteClustering *clustering = new_clustering(callback_userdata, p_cell);
	clustering->create_leaf_groups();
	if (dag == nullptr) {
		dag = new_dag(callback_userdata, p_cell);
		publish(callback_userdata, dag);
	} else {
		dag->use_mesh(p_cell);
	}
	dag->min_cluster_triangles = clustering->min_cluster_triangles;
	dag->bridging_active = clustering->bridging_active();
	r_bridging = clustering->bridging_active();
	LocalVector<GodotiteDagBuilder::Cluster *> result = GodotiteBuildJob::make_leaves(p_cell, dag, clustering->groups, progress);
	p_cell->release_adjacency();
	memdelete(clustering);
	return result;
}

GodotiteMesh::MeshPart GodotiteCellBuild::border_part(const GodotiteMesh::CellPlan &p_plan) {
	GodotiteMesh *band = parse(p_plan, p_plan.band);
	LocalVector<int> border;
	for (uint32_t p = 0; p < band->positions.size(); p++) {
		if (p_plan.border[band->global_position[p]]) {
			border.push_back(p);
		}
	}
	GodotiteMesh::MeshPart part;
	band->export_positions(border, part);
	memdelete(band);
	return part;
}

GodotiteMesh *GodotiteCellBuild::parse(const GodotiteMesh::CellPlan &p_plan, const LocalVector<int> &p_triangles) {
	return source->sub_mesh(p_triangles, p_plan, attribute_weight, uv_distortion_weight, include_tangents, custom_weight,
			color_weight);
}

GodotiteCellBuild::Triangle GodotiteCellBuild::renumber(const Triangle &p_tri, const LocalVector<int> &p_positions, const LocalVector<int> &p_corners) {
	Triangle result(p_positions[p_tri.i0], p_positions[p_tri.i1], p_positions[p_tri.i2]);
	result.c0 = p_corners[p_tri.c0];
	result.c1 = p_corners[p_tri.c1];
	result.c2 = p_corners[p_tri.c2];
	result.material = p_tri.material;
	return result;
}

// ============================================================================================
// GodotiteMesh, the chunked build's side (partial class GodotiteMesh in GodotiteCells.cs)
// ============================================================================================

int GodotiteMesh::source_triangle_count() const {
	int64_t count = 0;
	for (const SourceSurface &surface : source) {
		count += surface.indices.size() / 3;
	}
	return (int)MIN(count, (int64_t)INT32_MAX);
}

GodotiteMesh::CellPlan GodotiteMesh::plan_cells(int p_cell_triangles, bool p_include_tangents) {
	CellPlan plan;
	int surfaces = (int)source.size();
	plan.surface_corner_offset.resize_initialized(surfaces + 1);
	plan.surface_triangle_offset.resize_initialized(surfaces + 1);
	for (int s = 0; s < surfaces; s++) {
		SourceSurface &surface = source[s];
		plan.surface_corner_offset[s + 1] = plan.surface_corner_offset[s] + (int)surface.vertices.size();
		plan.surface_triangle_offset[s + 1] = plan.surface_triangle_offset[s] + (int)surface.indices.size() / 3;
		if (surface.uvs.size() == surface.vertices.size() && surface.uvs.size() > 0) {
			plan.source_has_uvs = true;
		}
		if (p_include_tangents && surface.tangents.size() != surface.vertices.size() * 4) {
			surface.tangents = surface_tangents(surface);
		}
	}

	{
		LocalVector<Vector3> vertices;
		vertices.reserve(plan.surface_corner_offset[surfaces]);
		for (const SourceSurface &surface : source) {
			for (const Vector3 &v : surface.vertices) {
				vertices.push_back(v);
			}
		}
		GodotiteMesh weld;
		plan.corner_position = weld.weld_positions(vertices);
		plan.positions = std::move(weld.positions);
	}

	int n = plan.surface_triangle_offset[surfaces];
	LocalVector<int> corners;
	corners.resize_initialized((int64_t)n * 3);
	for (int s = 0; s < surfaces; s++) {
		const LocalVector<int> &indices = source[s].indices;
		int triangle_offset = plan.surface_triangle_offset[s];
		int corner_offset = plan.surface_corner_offset[s];
		const LocalVector<int> &corner_position = plan.corner_position;
		godotite::parallel_for((int64_t)indices.size() / 3, [&](int64_t k) {
			for (int e = 0; e < 3; e++) {
				corners[(int64_t(triangle_offset) + k) * 3 + e] = corner_position[indices[k * 3 + e] + corner_offset];
			}
		});
	}

	// The mean edge length, summed in the order an unchunked parse sums it (compute_mean_edge_length).
	const LocalVector<Vector3> &pos = plan.positions;
	double total = 0.0;
	for (int t = 0; t < n; t++) {
		int a = corners[t * 3], b = corners[t * 3 + 1], c = corners[t * 3 + 2];
		total += pos[b].distance_to(pos[a]);
		total += pos[c].distance_to(pos[b]);
		total += pos[a].distance_to(pos[c]);
	}
	plan.attribute_length = n > 0 ? total / (n * 3.0) : 1.0;

	LocalVector<int> all;
	{
		LocalVector<Vector3> centroids;
		centroids.resize_initialized(n);
		godotite::parallel_for(n, [&](int64_t t) {
			centroids[t] = (pos[corners[t * 3]] + pos[corners[t * 3 + 1]] + pos[corners[t * 3 + 2]]) / 3.0f;
		});
		all.resize_initialized(n);
		for (int t = 0; t < n; t++) {
			all[t] = t;
		}
		split(std::move(all), centroids, MAX(p_cell_triangles, 1), plan.cells);
	}

	LocalVector<int> cell_of;
	cell_of.resize_initialized(n);
	for (uint32_t c = 0; c < plan.cells.size(); c++) {
		for (int t : plan.cells[c]) {
			cell_of[t] = (int)c;
		}
	}
	LocalVector<int> first_cell;
	first_cell.resize(pos.size());
	for (uint32_t i = 0; i < first_cell.size(); i++) {
		first_cell[i] = -1;
	}
	plan.border.resize_initialized(pos.size());
	for (int t = 0; t < n; t++) {
		for (int e = 0; e < 3; e++) {
			int p = corners[t * 3 + e];
			if (first_cell[p] < 0) {
				first_cell[p] = cell_of[t];
			} else if (first_cell[p] != cell_of[t]) {
				plan.border[p] = true;
			}
		}
	}
	for (bool border : plan.border) {
		if (border) {
			plan.border_count++;
		}
	}
	for (int t = 0; t < n; t++) {
		if (plan.border[corners[t * 3]] || plan.border[corners[t * 3 + 1]] || plan.border[corners[t * 3 + 2]]) {
			plan.band.push_back(t);
		}
	}
	return plan;
}

void GodotiteMesh::split(LocalVector<int> p_items, const LocalVector<Vector3> &p_centroids, int p_limit,
		LocalVector<LocalVector<int>> &r_cells) {
	if ((int)p_items.size() <= p_limit) {
		std::sort(p_items.ptr(), p_items.ptr() + p_items.size());
		r_cells.push_back(std::move(p_items));
		return;
	}
	Vector3 min = p_centroids[p_items[0]], max = min;
	for (int t : p_items) {
		const Vector3 &c = p_centroids[t];
		min = Vector3(MIN(min.x, c.x), MIN(min.y, c.y), MIN(min.z, c.z));
		max = Vector3(MAX(max.x, c.x), MAX(max.y, c.y), MAX(max.z, c.z));
	}
	Vector3 size = max - min;
	int axis = size.x >= size.y && size.x >= size.z ? 0 : size.y >= size.z ? 1 : 2;
	uint32_t count = p_items.size();
	LocalVector<float> keys;
	keys.resize(count);
	for (uint32_t i = 0; i < count; i++) {
		keys[i] = p_centroids[p_items[i]][axis];
	}
	// Array.Sort(keys, items) is unstable; ties are broken by position in p_items so it is deterministic.
	LocalVector<int> order;
	order.resize(count);
	for (uint32_t i = 0; i < count; i++) {
		order[i] = (int)i;
	}
	std::sort(order.ptr(), order.ptr() + count, [&keys](int p_a, int p_b) {
		if (keys[p_a] != keys[p_b]) {
			return keys[p_a] < keys[p_b];
		}
		return p_a < p_b;
	});
	LocalVector<int> sorted;
	sorted.resize(count);
	for (uint32_t i = 0; i < count; i++) {
		sorted[i] = p_items[order[i]];
	}
	uint32_t mid = count / 2;
	LocalVector<int> left;
	LocalVector<int> right;
	left.resize(mid);
	right.resize(count - mid);
	for (uint32_t i = 0; i < mid; i++) {
		left[i] = sorted[i];
	}
	for (uint32_t i = mid; i < count; i++) {
		right[i - mid] = sorted[i];
	}
	p_items.reset();
	keys.reset();
	order.reset();
	sorted.reset();
	split(std::move(left), p_centroids, p_limit, r_cells);
	split(std::move(right), p_centroids, p_limit, r_cells);
}

LocalVector<float> GodotiteMesh::surface_tangents(const SourceSurface &p_source) {
	int n = (int)p_source.vertices.size();
	bool has_normals = (int)p_source.normals.size() == n;
	bool has_uvs = (int)p_source.uvs.size() == n;
	LocalVector<Vector3> tangent_sum;
	LocalVector<Vector3> bitangent_sum;
	tangent_sum.resize_initialized(n);
	bitangent_sum.resize_initialized(n);
	const LocalVector<int> &indices = p_source.indices;
	for (int k = 0; k + 2 < (int)indices.size(); k += 3) {
		int c0 = indices[k], c1 = indices[k + 1], c2 = indices[k + 2];
		Vector3 e1 = p_source.vertices[c1] - p_source.vertices[c0], e2 = p_source.vertices[c2] - p_source.vertices[c0];
		Vector2 uv0 = has_uvs ? p_source.uvs[c0] : Vector2();
		Vector2 d1 = (has_uvs ? p_source.uvs[c1] : Vector2()) - uv0;
		Vector2 d2 = (has_uvs ? p_source.uvs[c2] : Vector2()) - uv0;
		float det = d1.x * d2.y - d2.x * d1.y;
		if (Math::abs(det) < 1e-12f) {
			continue;
		}
		float r = 1.0f / det;
		Vector3 t = (e1 * d2.y - e2 * d1.y) * r;
		Vector3 b = (e2 * d1.x - e1 * d2.x) * r;
		tangent_sum[c0] += t;
		tangent_sum[c1] += t;
		tangent_sum[c2] += t;
		bitangent_sum[c0] += b;
		bitangent_sum[c1] += b;
		bitangent_sum[c2] += b;
	}
	LocalVector<float> tangents;
	tangents.resize_initialized((int64_t)n * 4);
	for (int c = 0; c < n; c++) {
		Vector3 normal = has_normals ? p_source.normals[c] : Vector3(0, 0, 1);
		Vector3 t = tangent_sum[c] - normal * normal.dot(tangent_sum[c]);
		if (t.length_squared() < 1e-20f) {
			Vector3 axis = Math::abs(normal.x) < 0.9f ? Vector3(1, 0, 0) : Vector3(0, 1, 0);
			t = axis - normal * normal.dot(axis);
		}
		t = t.normalized();
		tangents[c * 4] = t.x;
		tangents[c * 4 + 1] = t.y;
		tangents[c * 4 + 2] = t.z;
		tangents[c * 4 + 3] = normal.cross(t).dot(bitangent_sum[c]) < 0.0f ? -1.0f : 1.0f;
	}
	return tangents;
}

GodotiteMesh *GodotiteMesh::sub_mesh(const LocalVector<int> &p_triangles, const CellPlan &p_plan, float p_attribute_weight,
		float p_uv_distortion_weight, bool p_include_tangents, float p_custom_weight, float p_color_weight) {
	GodotiteMesh *sub = memnew(GodotiteMesh);
	sub->surface_count = surface_count;
	sub->forced_attribute_length = p_plan.attribute_length;
	sub->force_source_has_uvs = p_plan.source_has_uvs;
	LocalVector<int> global_corners;
	LocalVector<SourceSurface> surfaces;
	surfaces.resize(source.size());
	int next = 0;
	for (uint32_t s = 0; s < source.size(); s++) {
		const SourceSurface &surf = source[s];
		int first = next;
		while (next < (int)p_triangles.size() && p_triangles[next] < p_plan.surface_triangle_offset[s + 1]) {
			next++;
		}
		int count = next - first;
		int surface_triangle = p_plan.surface_triangle_offset[s];
		int vertex_count = (int)surf.vertices.size();
		// Numbered in source order, not order of use, so seams and representative corners come
		// out as the whole mesh has them.
		LocalVector<int> local;
		local.resize_initialized(vertex_count);
		for (int k = 0; k < count; k++) {
			int t = p_triangles[first + k] - surface_triangle;
			for (int e = 0; e < 3; e++) {
				local[surf.indices[t * 3 + e]] = 1;
			}
		}
		int used = 0;
		for (int v = 0; v < vertex_count; v++) {
			local[v] = local[v] != 0 ? used++ : -1;
		}
		LocalVector<int> indices;
		indices.resize_initialized((int64_t)count * 3);
		for (int k = 0; k < count; k++) {
			int t = p_triangles[first + k] - surface_triangle;
			for (int e = 0; e < 3; e++) {
				indices[k * 3 + e] = local[surf.indices[t * 3 + e]];
			}
		}

		bool has_normals = (int)surf.normals.size() == vertex_count;
		bool has_uvs = (int)surf.uvs.size() == vertex_count;
		bool has_tangents_here = (int)surf.tangents.size() == vertex_count * 4;
		SourceSurface &out = surfaces[s];
		out.vertices.resize_initialized(used);
		if (has_normals) {
			out.normals.resize_initialized(used);
		}
		if (has_uvs) {
			out.uvs.resize_initialized(used);
		}
		if (has_tangents_here) {
			out.tangents.resize_initialized((int64_t)used * 4);
		}
		for (int c = 0; c < CHANNEL_COUNT; c++) {
			if (surf.custom_formats[c] >= 0) {
				out.custom[c].resize_initialized((int64_t)used * 4);
			}
		}
		int corner_offset = p_plan.surface_corner_offset[s];
		for (int v = 0; v < vertex_count; v++) {
			int i = local[v];
			if (i < 0) {
				continue;
			}
			int corner = corner_offset + v;
			global_corners.push_back(corner);
			out.vertices[i] = p_plan.positions[p_plan.corner_position[corner]];
			if (has_normals) {
				out.normals[i] = surf.normals[v];
			}
			if (has_uvs) {
				out.uvs[i] = surf.uvs[v];
			}
			if (has_tangents_here) {
				for (int k = 0; k < 4; k++) {
					out.tangents[i * 4 + k] = surf.tangents[v * 4 + k];
				}
			}
			for (int c = 0; c < CHANNEL_COUNT; c++) {
				if (surf.custom_formats[c] >= 0) {
					for (int k = 0; k < 4; k++) {
						out.custom[c][i * 4 + k] = surf.custom[c][v * 4 + k];
					}
				}
			}
		}
		out.indices = std::move(indices);
		for (int c = 0; c < CHANNEL_COUNT; c++) {
			out.custom_formats[c] = surf.custom_formats[c];
		}
	}
	sub->source = std::move(surfaces);
	sub->parse(p_attribute_weight, p_uv_distortion_weight, p_include_tangents, p_custom_weight, p_color_weight);
	sub->global_corner = std::move(global_corners);
	sub->global_position.resize_initialized(sub->positions.size());
	for (const Triangle &tri : sub->triangles) {
		sub->global_position[tri.i0] = p_plan.corner_position[sub->global_corner[tri.c0]];
		sub->global_position[tri.i1] = p_plan.corner_position[sub->global_corner[tri.c1]];
		sub->global_position[tri.i2] = p_plan.corner_position[sub->global_corner[tri.c2]];
	}
	return sub;
}

void GodotiteMesh::export_positions(const LocalVector<int> &p_positions, MeshPart &r_part) const {
	HashSet<int> carried;
	for (int p : p_positions) {
		r_part.positions.push_back(global_position[p]);
		r_part.coordinates.push_back(positions[p]);
		for (int k = 0; k < 10; k++) {
			r_part.base_quadrics.push_back(base_quadrics[p * 10 + k]);
		}
		if (uv_quadrics.size() > 0) {
			for (int k = 0; k < 30; k++) {
				r_part.uv_quadrics.push_back(uv_quadrics[p * 30 + k]);
			}
			r_part.uv_origins.push_back(uv_origins[p]);
		}
		r_part.local_edge_length.push_back(local_edge_length[p]);
		r_part.seam_error.push_back(seam_error[p]);
		r_part.is_seam.push_back(is_seam[p]);
		r_part.position_corner.push_back(position_corner[p] >= 0 ? global_corner[position_corner[p]] : -1);
		for (int i = position_corner_start[p]; i < position_corner_start[p + 1]; i++) {
			int corner = position_corners[i];
			r_part.corner_list.push_back(global_corner[corner]);
			if (carried.has(corner)) {
				continue;
			}
			carried.insert(corner);
			r_part.corners.push_back(global_corner[corner]);
			r_part.normals.push_back(corner_normals[corner]);
			r_part.materials.push_back(corner_material[corner]);
			r_part.uvs.push_back(corner_uvs[corner]);
			if (has_tangents) {
				for (int k = 0; k < 4; k++) {
					r_part.tangents.push_back(corner_tangents[corner * 4 + k]);
				}
			}
			for (int c = 0; c < CHANNEL_COUNT; c++) {
				if (corner_custom[c].size() == 0) {
					continue;
				}
				for (int k = 0; k < 4; k++) {
					r_part.custom[c].push_back(corner_custom[c][corner * 4 + k]);
				}
			}
		}
		r_part.corner_start.push_back((int)r_part.corner_list.size());
	}
}

GodotiteMesh *GodotiteMesh::assemble(const LocalVector<MeshPart> &p_parts, const CellPlan &p_plan,
		const int *p_custom_format, bool p_has_tangents, float p_attribute_weight,
		float p_uv_distortion_weight, float p_custom_weight, float p_color_weight,
		HashMap<int, int> &r_position_of, HashMap<int, int> &r_corner_of) {
	struct PartIndex {
		int part = 0;
		int index = 0;
	};
	HashMap<int, PartIndex> position_at;
	HashMap<int, PartIndex> corner_at;
	for (uint32_t i = 0; i < p_parts.size(); i++) {
		for (uint32_t j = 0; j < p_parts[i].positions.size(); j++) {
			// TryAdd: the first part to carry a position wins.
			if (!position_at.has(p_parts[i].positions[j])) {
				position_at.insert(p_parts[i].positions[j], PartIndex{ (int)i, (int)j });
			}
		}
		for (uint32_t j = 0; j < p_parts[i].corners.size(); j++) {
			if (!corner_at.has(p_parts[i].corners[j])) {
				corner_at.insert(p_parts[i].corners[j], PartIndex{ (int)i, (int)j });
			}
		}
	}
	LocalVector<int> position_ids;
	position_ids.reserve(position_at.size());
	for (const KeyValue<int, PartIndex> &kv : position_at) {
		position_ids.push_back(kv.key);
	}
	std::sort(position_ids.ptr(), position_ids.ptr() + position_ids.size());
	LocalVector<int> corner_ids;
	corner_ids.reserve(corner_at.size());
	for (const KeyValue<int, PartIndex> &kv : corner_at) {
		corner_ids.push_back(kv.key);
	}
	std::sort(corner_ids.ptr(), corner_ids.ptr() + corner_ids.size());
	r_position_of.clear();
	r_position_of.reserve(position_ids.size());
	for (uint32_t i = 0; i < position_ids.size(); i++) {
		r_position_of[position_ids[i]] = (int)i;
	}
	r_corner_of.clear();
	r_corner_of.reserve(corner_ids.size());
	for (uint32_t i = 0; i < corner_ids.size(); i++) {
		r_corner_of[corner_ids[i]] = (int)i;
	}

	int position_count = (int)position_ids.size();
	int corner_count = (int)corner_ids.size();
	bool has_uv_quadrics = false;
	for (const MeshPart &part : p_parts) {
		if (part.uv_quadrics.size() > 0) {
			has_uv_quadrics = true;
			break;
		}
	}
	GodotiteMesh *mesh = memnew(GodotiteMesh);
	mesh->surface_count = (int)p_plan.surface_corner_offset.size() - 1;
	mesh->source_has_uvs = p_plan.source_has_uvs;
	mesh->has_tangents = p_has_tangents;
	mesh->attribute_length = p_plan.attribute_length;
	mesh->attribute_weight = p_attribute_weight;
	mesh->uv_distortion_weight = p_uv_distortion_weight;
	mesh->custom_weight = p_custom_weight;
	mesh->color_weight = p_color_weight < 0.0f ? p_custom_weight : p_color_weight;
	mesh->global_position = position_ids;
	mesh->global_corner = corner_ids;
	mesh->positions.resize_initialized(position_count);
	mesh->base_quadrics.resize_initialized((int64_t)position_count * 10);
	if (has_uv_quadrics) {
		mesh->uv_quadrics.resize_initialized((int64_t)position_count * 30);
		mesh->uv_origins.resize_initialized(position_count);
	}
	mesh->local_edge_length.resize_initialized(position_count);
	mesh->seam_error.resize_initialized(position_count);
	mesh->is_seam.resize_initialized(position_count);
	mesh->position_corner.resize_initialized(position_count);
	mesh->position_corner_start.resize_initialized(position_count + 1);
	mesh->corner_normals.resize_initialized(corner_count);
	mesh->corner_material.resize_initialized(corner_count);
	mesh->corner_uvs.resize_initialized(corner_count);
	if (p_has_tangents) {
		mesh->corner_tangents.resize_initialized((int64_t)corner_count * 4);
	}
	for (int c = 0; c < CHANNEL_COUNT; c++) {
		mesh->custom_format[c] = p_custom_format[c];
	}
	for (int c = 0; c < CHANNEL_COUNT; c++) {
		if (mesh->custom_format[c] >= 0) {
			mesh->corner_custom[c].resize_initialized((int64_t)corner_count * 4);
		}
	}

	LocalVector<int> corner_lists;
	for (int m = 0; m < position_count; m++) {
		const PartIndex &at = position_at[position_ids[m]];
		int j = at.index;
		const MeshPart &part = p_parts[at.part];
		mesh->positions[m] = part.coordinates[j];
		for (int k = 0; k < 10; k++) {
			mesh->base_quadrics[m * 10 + k] = part.base_quadrics[j * 10 + k];
		}
		if (has_uv_quadrics) {
			for (int k = 0; k < 30; k++) {
				mesh->uv_quadrics[m * 30 + k] = part.uv_quadrics[j * 30 + k];
			}
			mesh->uv_origins[m] = part.uv_origins[j];
		}
		mesh->local_edge_length[m] = part.local_edge_length[j];
		mesh->seam_error[m] = part.seam_error[j];
		mesh->is_seam[m] = part.is_seam[j];
		mesh->position_corner[m] = part.position_corner[j] >= 0 ? r_corner_of[part.position_corner[j]] : -1;
		mesh->position_corner_start[m] = (int)corner_lists.size();
		for (int i = part.corner_start[j]; i < part.corner_start[j + 1]; i++) {
			corner_lists.push_back(r_corner_of[part.corner_list[i]]);
		}
	}
	mesh->position_corner_start[position_count] = (int)corner_lists.size();
	mesh->position_corners = std::move(corner_lists);

	for (int m = 0; m < corner_count; m++) {
		const PartIndex &at = corner_at[corner_ids[m]];
		int j = at.index;
		const MeshPart &part = p_parts[at.part];
		mesh->corner_normals[m] = part.normals[j];
		mesh->corner_material[m] = part.materials[j];
		mesh->corner_uvs[m] = part.uvs[j];
		if (p_has_tangents) {
			for (int k = 0; k < 4; k++) {
				mesh->corner_tangents[m * 4 + k] = part.tangents[j * 4 + k];
			}
		}
		for (int c = 0; c < CHANNEL_COUNT; c++) {
			if (mesh->corner_custom[c].size() == 0) {
				continue;
			}
			for (int k = 0; k < 4; k++) {
				mesh->corner_custom[c][m * 4 + k] = part.custom[c][j * 4 + k];
			}
		}
	}
	return mesh;
}
