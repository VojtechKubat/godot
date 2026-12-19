/**************************************************************************/
/*  godotite_mesh.cpp                                                     */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

// Ported from GodotiteMesh.cs (the members of the partial class in GodotiteCells.cs are in godotite_cells.cpp).

#include "godotite_mesh.h"

#include "core/math/vector3i.h"
#include "core/variant/array.h"
#include "core/variant/variant.h"

#include <cmath>

namespace {
// Copies a packed array's contents into a LocalVector.
template <typename T, typename P>
void copy_packed(const P &p_packed, LocalVector<T> &r_out) {
	int64_t n = p_packed.size();
	r_out.resize(n);
	const T *src = p_packed.ptr();
	for (int64_t i = 0; i < n; i++) {
		r_out[i] = src[i];
	}
}
} // namespace

bool GodotiteMesh::is_equal_approx(float p_a, float p_b) {
	if (p_a == p_b) {
		return true;
	}
	float tolerance = CMP_EPSILON * Math::abs(p_a);
	if (tolerance < CMP_EPSILON) {
		tolerance = CMP_EPSILON;
	}
	return Math::abs(p_a - p_b) < tolerance;
}

bool GodotiteMesh::is_equal_approx(const Vector3 &p_a, const Vector3 &p_b) {
	return is_equal_approx(p_a.x, p_b.x) && is_equal_approx(p_a.y, p_b.y) && is_equal_approx(p_a.z, p_b.z);
}

bool GodotiteMesh::is_equal_approx(const Vector2 &p_a, const Vector2 &p_b) {
	return is_equal_approx(p_a.x, p_b.x) && is_equal_approx(p_a.y, p_b.y);
}

/**
 * Builds the whole model from a mesh: welding, corners, seams, edge
 * lengths, seam error and both sets of quadrics.
 */
bool GodotiteMesh::parse(const Ref<Mesh> &p_mesh, float p_attribute_weight, float p_uv_distortion_weight,
		bool p_include_tangents, float p_custom_weight, String &r_error) {
	if (!read_surfaces(p_mesh, r_error)) {
		return false;
	}
	parse(p_attribute_weight, p_uv_distortion_weight, p_include_tangents, p_custom_weight);
	return true;
}

bool GodotiteMesh::read_surfaces(const Ref<Mesh> &p_mesh, String &r_error) {
	if (p_mesh.is_null()) {
		r_error = "GodotiteMesh: the mesh is null.";
		return false;
	}
	surface_count = p_mesh->get_surface_count();
	source.clear();
	source.resize(surface_count);
	for (int surface = 0; surface < surface_count; surface++) {
		SourceSurface &out = source[surface];
		Array arrays = p_mesh->surface_get_arrays(surface);
		copy_packed<Vector3>(PackedVector3Array(arrays[Mesh::ARRAY_VERTEX]), out.vertices);
		int64_t vertex_count = out.vertices.size();
		int64_t surface_format = int64_t(p_mesh->surface_get_format(surface));
		for (int c = 0; c < CUSTOM_CHANNEL_COUNT; c++) {
			out.custom_formats[c] = -1;
			Variant data = arrays[Mesh::ARRAY_CUSTOM0 + c];
			int format = int((surface_format >> (CUSTOM_SHIFT + c * CUSTOM_BITS)) & CUSTOM_MASK);
			if (data.get_type() == Variant::PACKED_BYTE_ARRAY && format == CUSTOM_RGBA8_UNORM) {
				PackedByteArray bytes = data;
				if (bytes.size() != vertex_count * 4) {
					continue;
				}
				out.custom[c].resize(bytes.size());
				const uint8_t *src = bytes.ptr();
				for (int64_t i = 0; i < bytes.size(); i++) {
					out.custom[c][i] = src[i] / 255.0f;
				}
				out.custom_formats[c] = CUSTOM_RGBA8_UNORM;
			} else if (data.get_type() == Variant::PACKED_FLOAT32_ARRAY && format == CUSTOM_RGBA_FLOAT) {
				PackedFloat32Array values = data;
				if (values.size() != vertex_count * 4) {
					continue;
				}
				copy_packed<float>(values, out.custom[c]);
				out.custom_formats[c] = CUSTOM_RGBA_FLOAT;
			} else if (data.get_type() != Variant::NIL) {
				WARN_PRINT(vformat("Godotite: CUSTOM%d on surface %d is in a format other than RGBA8 unorm or RGBA float, and is dropped.", c, surface));
			}
		}
		out.custom_formats[COLOR_CHANNEL] = -1;
		PackedColorArray colors = arrays[Mesh::ARRAY_COLOR];
		if (colors.size() == vertex_count && colors.size() > 0) {
			out.custom[COLOR_CHANNEL].resize(colors.size() * 4);
			const Color *src = colors.ptr();
			for (int64_t i = 0; i < colors.size(); i++) {
				out.custom[COLOR_CHANNEL][i * 4] = src[i].r;
				out.custom[COLOR_CHANNEL][i * 4 + 1] = src[i].g;
				out.custom[COLOR_CHANNEL][i * 4 + 2] = src[i].b;
				out.custom[COLOR_CHANNEL][i * 4 + 3] = src[i].a;
			}
			out.custom_formats[COLOR_CHANNEL] = CUSTOM_COLOR;
		}
		copy_packed<Vector3>(PackedVector3Array(arrays[Mesh::ARRAY_NORMAL]), out.normals);
		copy_packed<Vector2>(PackedVector2Array(arrays[Mesh::ARRAY_TEX_UV]), out.uvs);
		copy_packed<float>(PackedFloat32Array(arrays[Mesh::ARRAY_TANGENT]), out.tangents);
		copy_packed<int>(PackedInt32Array(arrays[Mesh::ARRAY_INDEX]), out.indices);
	}
	return true;
}

void GodotiteMesh::parse(float p_attribute_weight, float p_uv_distortion_weight, bool p_include_tangents,
		float p_custom_weight, float p_color_weight) {
	attribute_weight = p_attribute_weight;
	uv_distortion_weight = p_uv_distortion_weight;
	custom_weight = p_custom_weight;
	color_weight = p_color_weight < 0.0f ? p_custom_weight : p_color_weight;
	// A channel is carried if any surface has it; surfaces without it get zeros.
	bool carried[CHANNEL_COUNT];
	for (int c = 0; c < CHANNEL_COUNT; c++) {
		custom_format[c] = -1;
		for (uint32_t s = 0; s < source.size(); s++) {
			if (source[s].custom_formats[c] >= 0) {
				custom_format[c] = source[s].custom_formats[c];
				break;
			}
		}
		carried[c] = custom_format[c] >= 0;
		corner_custom[c].clear();
	}

	// Every surface appends to one shared pool with its indices offset to match. Reading
	// vertices from surface 0 while building triangles from every surface's indices is silent
	// corruption on any multi-surface mesh, and it went unnoticed once already.
	LocalVector<Vector3> vertices;
	corner_normals.clear();
	corner_uvs.clear();
	corner_tangents.clear();
	// Surfaces without source tangents, whose corners get generated ones.
	LocalVector<TangentRange> generate_for;
	LocalVector<LocalVector<int>> surface_indices;
	surface_indices.resize(surface_count);
	LocalVector<int> surface_corner_offset;
	surface_corner_offset.resize_initialized(surface_count);
	LocalVector<int> surface_triangle_offset;
	surface_triangle_offset.resize_initialized(surface_count + 1);

	for (int surface = 0; surface < surface_count; surface++) {
		const SourceSurface &src = source[surface];
		const LocalVector<Vector3> &surface_vertices = src.vertices;
		const LocalVector<Vector3> &normals = src.normals;
		const LocalVector<Vector2> &uvs = src.uvs;
		if (uvs.size() == surface_vertices.size() && uvs.size() > 0) {
			source_has_uvs = true;
		}

		surface_corner_offset[surface] = (int)vertices.size();
		bool has_normals = normals.size() == surface_vertices.size();
		bool has_uvs = uvs.size() == surface_vertices.size();
		for (uint32_t i = 0; i < surface_vertices.size(); i++) {
			vertices.push_back(surface_vertices[i]);
		}
		for (uint32_t i = 0; i < surface_vertices.size(); i++) {
			corner_normals.push_back(has_normals ? normals[i] : Vector3(0, 0, 1));
			corner_uvs.push_back(has_uvs ? uvs[i] : Vector2());
		}
		for (int c = 0; c < CHANNEL_COUNT; c++) {
			if (!carried[c]) {
				continue;
			}
			if (src.custom_formats[c] >= 0) {
				for (uint32_t i = 0; i < src.custom[c].size(); i++) {
					corner_custom[c].push_back(src.custom[c][i]);
				}
			} else {
				for (uint32_t i = 0; i < surface_vertices.size() * 4; i++) {
					corner_custom[c].push_back(0.0f);
				}
			}
		}
		if (p_include_tangents) {
			const LocalVector<float> &tangents = src.tangents;
			if (tangents.size() == surface_vertices.size() * 4) {
				for (uint32_t i = 0; i < tangents.size(); i++) {
					corner_tangents.push_back(tangents[i]);
				}
			} else {
				TangentRange range;
				range.first = (int)(corner_tangents.size() / 4);
				range.count = (int)surface_vertices.size();
				generate_for.push_back(range);
				for (uint32_t i = 0; i < surface_vertices.size() * 4; i++) {
					corner_tangents.push_back(0.0f);
				}
			}
		}

		surface_indices[surface] = src.indices;
		surface_triangle_offset[surface + 1] = surface_triangle_offset[surface] + (int)(surface_indices[surface].size() / 3);
	}

	// A cell of a chunked build has UVs whenever the whole mesh does (GodotiteCells), even if
	// none of its triangles come from a surface that carries them.
	source_has_uvs |= force_source_has_uvs;
	source.reset();
	LocalVector<int> corner_position = weld_positions(vertices);
	has_tangents = p_include_tangents;
	if (!p_include_tangents) {
		corner_tangents.reset();
	}
	if (generate_for.size() > 0) {
		generate_tangents(vertices, surface_indices, surface_corner_offset, generate_for);
	}

	corner_material.resize_initialized(vertices.size());
	for (int surface = 0; surface < surface_count; surface++) {
		int end = surface + 1 < surface_count ? surface_corner_offset[surface + 1] : (int)vertices.size();
		for (int i = surface_corner_offset[surface]; i < end; i++) {
			corner_material[i] = surface;
		}
	}

	triangles.resize(surface_triangle_offset[surface_count]);
	for (int surface = 0; surface < surface_count; surface++) {
		const LocalVector<int> &indices = surface_indices[surface];
		int corner_offset = surface_corner_offset[surface];
		int triangle_offset = surface_triangle_offset[surface];
		int material = surface;
		godotite::parallel_for(indices.size() / 3, [&](int64_t k) {
			int c0 = indices[k * 3] + corner_offset;
			int c1 = indices[k * 3 + 1] + corner_offset;
			int c2 = indices[k * 3 + 2] + corner_offset;
			Triangle &tri = triangles[triangle_offset + k];
			tri.i0 = corner_position[c0];
			tri.i1 = corner_position[c1];
			tri.i2 = corner_position[c2];
			tri.c0 = c0;
			tri.c1 = c1;
			tri.c2 = c2;
			tri.material = material;
			tri.index = triangle_offset + (int)k;
		});
	}

	uint64_t t = OS::get_singleton()->get_ticks_usec();
	auto lap = [&](const char *p_name) {
		uint64_t now = OS::get_singleton()->get_ticks_usec();
		phase_ms[String(p_name)] = double(now - t) / 1000.0;
		t = now;
	};
	lap("read_surfaces");
	classify_seam_positions(corner_position);
	lap("classify_seams");
	build_position_incidence();
	lap("position_incidence");
	compute_mean_edge_length();
	lap("mean_edge_length");
	compute_seam_error();
	lap("seam_error");
	build_uv_quadrics();
	lap("uv_quadrics");
	build_base_quadrics();
	lap("base_quadrics");
	incidence_start.reset();
	incidence.reset();
}

/**
 * Welds corners into positions and returns each corner's position, setting `positions`.
 * Positions are numbered in order of their first corner: the order a single pass with a
 * dictionary gives, and part of the output, since every later stage breaks ties by position index.
 *
 * Done in parallel without changing that: corners are split into buckets by a hash of their
 * weld key, keeping ascending corner order, and each bucket finds, for each corner, the first
 * corner with the same key. Equal keys always share a bucket, so that answer does not depend on
 * how many buckets or threads there are. One ascending pass then numbers the first corners.
 */
LocalVector<int> GodotiteMesh::weld_positions(const LocalVector<Vector3> &p_vertices) {
	int n = (int)p_vertices.size();
	LocalVector<Vector3i> keys;
	keys.resize(n);
	LocalVector<int> bucket_of;
	bucket_of.resize(n);
	godotite::parallel_for(n, [&](int64_t i) {
		// Quantised, because two copies of a seam vertex are rarely bit-identical.
		//
		// The rounding mode is stated rather than left to the default (banker's rounding in
		// both MathF.Round and Mathf.Round). Either mode would do; what matters is that it is
		// fixed, because a coordinate landing exactly on .5 welds to a different position under
		// each: one vertex in 145,066 on Sponza, which is enough to change the DAG.
		Vector3 v = p_vertices[i];
		Vector3i key(
				(int)std::round(v.x / WELD_TOLERANCE),
				(int)std::round(v.y / WELD_TOLERANCE),
				(int)std::round(v.z / WELD_TOLERANCE));
		keys[i] = key;
		uint64_t hash = (uint64_t)(uint32_t)key.x * 0x9E3779B97F4A7C15ULL ^
				(uint64_t)(uint32_t)key.y * 0xC2B2AE3D27D4EB4FULL ^
				(uint64_t)(uint32_t)key.z * 0x165667B19E3779F9ULL;
		bucket_of[i] = (int)(hash >> (64 - WELD_BUCKET_BITS));
	});

	int buckets = 1 << WELD_BUCKET_BITS;
	LocalVector<int> bucket_start;
	bucket_start.resize_initialized(buckets + 1);
	for (int i = 0; i < n; i++) {
		bucket_start[bucket_of[i] + 1]++;
	}
	for (int b = 0; b < buckets; b++) {
		bucket_start[b + 1] += bucket_start[b];
	}
	LocalVector<int> members;
	members.resize(n);
	LocalVector<int> cursor;
	cursor.resize(buckets);
	for (int b = 0; b < buckets; b++) {
		cursor[b] = bucket_start[b];
	}
	for (int i = 0; i < n; i++) {
		members[cursor[bucket_of[i]]++] = i;
	}

	LocalVector<int> first_corner;
	first_corner.resize(n);
	godotite::parallel_for_coarse(buckets, [&](int64_t b) {
		HashMap<Vector3i, int> first;
		for (int m = bucket_start[b]; m < bucket_start[b + 1]; m++) {
			int corner = members[m];
			const int *found = first.getptr(keys[corner]);
			int earliest;
			if (found == nullptr) {
				earliest = corner;
				first[keys[corner]] = corner;
			} else {
				earliest = *found;
			}
			first_corner[corner] = earliest;
		}
	});

	// first_corner[i] <= i, so it is always numbered before it is needed.
	LocalVector<int> corner_position;
	corner_position.resize(n);
	positions.clear();
	for (int i = 0; i < n; i++) {
		if (first_corner[i] == i) {
			corner_position[i] = (int)positions.size();
			positions.push_back(p_vertices[i]);
		} else {
			corner_position[i] = corner_position[first_corner[i]];
		}
	}
	return corner_position;
}

/**
 * Tangents for the corners of surfaces that came without them: per triangle, the directions of
 * increasing U and V across it (Lengyel's method, the same convention as MikkTSpace and
 * SurfaceTool::generate_tangents), summed at each corner, made perpendicular to the corner's
 * normal, with w recording whether V runs along normal x tangent or against it.
 *
 * Summed per corner, not per welded position: corners split at a UV seam must keep their own
 * tangents, exactly as they keep their own UVs.
 */
void GodotiteMesh::generate_tangents(const LocalVector<Vector3> &p_vertices, const LocalVector<LocalVector<int>> &p_surface_indices,
		const LocalVector<int> &p_surface_corner_offset, const LocalVector<TangentRange> &p_generate_for) {
	uint32_t vertex_count = p_vertices.size();
	LocalVector<Vector3> tangent_sum;
	tangent_sum.resize_initialized(vertex_count);
	LocalVector<Vector3> bitangent_sum;
	bitangent_sum.resize_initialized(vertex_count);
	LocalVector<bool> wanted;
	wanted.resize_initialized(vertex_count);
	for (uint32_t g = 0; g < p_generate_for.size(); g++) {
		for (int c = p_generate_for[g].first; c < p_generate_for[g].first + p_generate_for[g].count; c++) {
			wanted[c] = true;
		}
	}
	for (int surface = 0; surface < surface_count; surface++) {
		const LocalVector<int> &indices = p_surface_indices[surface];
		int offset = p_surface_corner_offset[surface];
		for (int k = 0; k + 2 < (int)indices.size(); k += 3) {
			int c0 = indices[k] + offset, c1 = indices[k + 1] + offset, c2 = indices[k + 2] + offset;
			if (!wanted[c0]) {
				continue;
			}
			Vector3 e1 = p_vertices[c1] - p_vertices[c0], e2 = p_vertices[c2] - p_vertices[c0];
			Vector2 d1 = corner_uvs[c1] - corner_uvs[c0], d2 = corner_uvs[c2] - corner_uvs[c0];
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
	}
	for (uint32_t c = 0; c < vertex_count; c++) {
		if (!wanted[c]) {
			continue;
		}
		Vector3 n = corner_normals[c];
		Vector3 t = tangent_sum[c] - n * n.dot(tangent_sum[c]);
		if (t.length_squared() < 1e-20f) {
			// No usable UV gradient (no UVs, or degenerate): any direction across the surface.
			Vector3 axis = Math::abs(n.x) < 0.9f ? Vector3(1, 0, 0) : Vector3(0, 1, 0);
			t = axis - n * n.dot(axis);
		}
		t = t.normalized();
		float w = n.cross(t).dot(bitangent_sum[c]) < 0.0f ? -1.0f : 1.0f;
		corner_tangents[c * 4] = t.x;
		corner_tangents[c * 4 + 1] = t.y;
		corner_tangents[c * 4 + 2] = t.z;
		corner_tangents[c * 4 + 3] = w;
	}
}

// Which triangles touch each position, ascending, a triangle listed once per corner it has there.
// Only needed while parsing: it lets per-position sums be GATHERED in parallel instead of
// scattered from triangles serially. Gathering in ascending triangle order performs each
// position's additions in exactly the order the scatter did, so every sum is bit-identical.
void GodotiteMesh::build_position_incidence() {
	uint32_t position_count = positions.size();
	incidence_start.resize_initialized(position_count + 1);
	for (uint32_t t = 0; t < triangles.size(); t++) {
		const Triangle &tri = triangles[t];
		incidence_start[tri.i0 + 1]++;
		incidence_start[tri.i1 + 1]++;
		incidence_start[tri.i2 + 1]++;
	}
	for (uint32_t p = 0; p < position_count; p++) {
		incidence_start[p + 1] += incidence_start[p];
	}
	incidence.resize(incidence_start[position_count]);
	LocalVector<int> cursor;
	cursor.resize(position_count);
	for (uint32_t p = 0; p < position_count; p++) {
		cursor[p] = incidence_start[p];
	}
	for (uint32_t t = 0; t < triangles.size(); t++) {
		incidence[cursor[triangles[t].i0]++] = (int)t;
		incidence[cursor[triangles[t].i1]++] = (int)t;
		incidence[cursor[triangles[t].i2]++] = (int)t;
	}
}

/**
 * Works out which welded positions carry a genuine attribute discontinuity. A position with
 * several corners is only a seam if those corners actually disagree; duplicate vertices whose
 * attributes match weld away completely and cost nothing.
 */
void GodotiteMesh::classify_seam_positions(const LocalVector<int> &p_corner_position) {
	uint32_t count = positions.size();
	is_seam.resize_initialized(count);
	position_corner.resize(count);
	LocalVector<int> first_corner;
	first_corner.resize(count);
	LocalVector<int> corner_counts;
	corner_counts.resize_initialized(count);
	for (uint32_t i = 0; i < count; i++) {
		position_corner[i] = -1;
		first_corner[i] = -1;
	}

	for (int corner = 0; corner < (int)p_corner_position.size(); corner++) {
		int position = p_corner_position[corner];
		if (first_corner[position] < 0) {
			first_corner[position] = corner;
			position_corner[position] = corner;
			corner_counts[position] = 1;
			continue;
		}
		corner_counts[position]++;
		if (is_seam[position]) {
			continue;
		}
		int existing = first_corner[position];
		if (!is_equal_approx(corner_normals[corner], corner_normals[existing]) ||
				!is_equal_approx(corner_uvs[corner], corner_uvs[existing]) ||
				custom_gap(corner, existing) > 1e-4f) {
			is_seam[position] = true;
			position_corner[position] = -1;
		}
	}

	// Flatten, so the hot paths index arrays instead of chasing list objects.
	position_corner_start.resize(count + 1);
	int total = 0;
	for (uint32_t i = 0; i < count; i++) {
		position_corner_start[i] = total;
		total += corner_counts[i];
	}
	position_corner_start[count] = total;
	position_corners.resize(total);
	// Corners are visited in ascending order, so each position's list is ascending, as appended.
	LocalVector<int> fill;
	fill.resize_initialized(count);
	for (int corner = 0; corner < (int)p_corner_position.size(); corner++) {
		int position = p_corner_position[corner];
		position_corners[position_corner_start[position] + fill[position]++] = corner;
	}
}

/**
 * Mean edge length of the source mesh, and the local counterpart per position.
 *
 * Computed unconditionally. It used to live inside seam error, which returns early when a mesh
 * has no seams, leaving the scale at its default of 1.0 and silently mis-scaling everything
 * else that depends on it.
 */
void GodotiteMesh::compute_mean_edge_length() {
	if (triangles.size() == 0) {
		return;
	}
	int n = (int)triangles.size();
	// Edge lengths per triangle, in the order the three edges were always visited: (i0, i1),
	// (i1, i2), (i2, i0), each measured from its second end.
	LocalVector<float> lengths;
	lengths.resize(n * 3);
	godotite::parallel_for(n, [&](int64_t t) {
		const Triangle &tri = triangles[t];
		lengths[t * 3] = positions[tri.i1].distance_to(positions[tri.i0]);
		lengths[t * 3 + 1] = positions[tri.i2].distance_to(positions[tri.i1]);
		lengths[t * 3 + 2] = positions[tri.i0].distance_to(positions[tri.i2]);
	});
	// One running sum over every edge in order: cheap, and inherently sequential.
	double total_length = 0.0;
	for (uint32_t i = 0; i < lengths.size(); i++) {
		total_length += lengths[i];
	}
	attribute_length = total_length / (n * 3.0);
	// A cell of a chunked build prices attributes at the whole mesh's scale (GodotiteCells).
	if (forced_attribute_length > 0.0) {
		attribute_length = forced_attribute_length;
	}

	local_edge_length.resize(positions.size());
	godotite::parallel_for(positions.size(), [&](int64_t p) {
		float sum = 0.0f;
		int count = 0;
		int previous = -1;
		auto add_if_end = [&](int a, int b, float length) {
			if (a == p) {
				sum += length;
				count++;
			}
			if (b == p) {
				sum += length;
				count++;
			}
		};
		for (int k = incidence_start[p]; k < incidence_start[p + 1]; k++) {
			int t = incidence[k];
			if (t == previous) {
				continue; // every edge of this triangle was already visited below
			}
			previous = t;
			const Triangle &tri = triangles[t];
			add_if_end(tri.i0, tri.i1, lengths[t * 3]);
			add_if_end(tri.i1, tri.i2, lengths[t * 3 + 1]);
			add_if_end(tri.i2, tri.i0, lengths[t * 3 + 2]);
		}
		local_edge_length[p] = count > 0 ? sum / count : (float)attribute_length;
	});
}

/**
 * The scale to price attribute damage at, around this position. Attribute error is
 * dimensionless and has to be converted into the quadric's units of squared world distance; a
 * single mesh-wide mean is only right when every triangle is about the same size, and Sponza
 * spans nearly 30,000x.
 */
double GodotiteMesh::attribute_scale_at(int p_position) const {
	if (p_position < 0 || p_position >= (int)local_edge_length.size()) {
		return attribute_length;
	}
	return local_edge_length[p_position];
}

/**
 * Prices each seam by how far apart the attributes meeting there actually are. A position whose
 * corners disagree slightly costs little; one bridging two unrelated UV islands costs a lot.
 */
void GodotiteMesh::compute_seam_error() {
	seam_error.resize_initialized(positions.size());
	if (attribute_weight <= 0.0f) {
		return;
	}

	for (int position = 0; position < (int)positions.size(); position++) {
		if (!is_seam[position]) {
			continue;
		}
		int start = position_corner_start[position];
		int end = position_corner_start[position + 1];
		double spread = 0.0;
		for (int a = start; a < end; a++) {
			for (int b = a + 1; b < end; b++) {
				int ca = position_corners[a];
				int cb = position_corners[b];
				// The UV term is clamped; the normal term is bounded by construction. UV
				// distance is not bounded at all, and on a tiled map it reaches tens, which
				// once produced cluster errors of 52,069 on a model of radius 2,972.
				spread = MAX(spread, corner_gap(ca, cb));
			}
		}
		seam_error[position] = seam_error_of(position, spread);
	}
}

/** How far apart two corners' attributes are: normal, UV (clamped) and custom channels.
 * A seam's spread is the largest of these between its corners. */
double GodotiteMesh::corner_gap(int p_a, int p_b) const {
	// The UV term is clamped; the normal term is bounded by construction. UV distance is not
	// bounded at all, and on a tiled map it reaches tens, which once produced cluster errors
	// of 52,069 on a model of radius 2,972.
	double uv_gap = MIN(corner_uvs[p_a].distance_to(corner_uvs[p_b]), MAX_SEAM_UV_GAP);
	double normal_gap = 1.0 - corner_normals[p_a].dot(corner_normals[p_b]);
	return normal_gap + uv_gap + custom_gap(p_a, p_b);
}

/** A discontinuity of `spread` at `position` as squared error in world units. */
double GodotiteMesh::seam_error_of(int p_position, double p_spread) const {
	double length = attribute_weight * p_spread * Math::sqrt(attribute_length * attribute_scale_at(p_position));
	return length * length;
}

/**
 * The corner at `kept` that each corner at `removed` becomes when the edge collapses: the
 * nearest of its own material, as GodotiteSimplifier::pick_corner chooses from a triangle's
 * context; -1 where `kept` has no corner of that material. Indexed from
 * position_corner_start[removed]. Returns false (the C# null) when neither position is a seam.
 */
bool GodotiteMesh::match_corners(int p_removed, int p_kept, LocalVector<int> &r_match) const {
	if (!is_seam[p_removed] && !is_seam[p_kept]) {
		return false;
	}
	int start = position_corner_start[p_removed], end = position_corner_start[p_removed + 1];
	r_match.resize(end - start);
	for (int g = start; g < end; g++) {
		int gone = position_corners[g];
		double best = std::numeric_limits<double>::infinity();
		int best_corner = -1;
		for (int k = position_corner_start[p_kept]; k < position_corner_start[p_kept + 1]; k++) {
			int corner = position_corners[k];
			if (corner_material[corner] != corner_material[gone]) {
				continue;
			}
			double gap = corner_gap(gone, corner);
			if (gap < best) {
				best = gap;
				best_corner = corner;
			}
		}
		r_match[g - start] = best_corner;
	}
	return true;
}

/**
 * What collapsing `removed` onto `kept` destroys of the discontinuity at `removed`, as squared
 * error: the jumps between its corners that no longer exist once each corner has become its
 * match at `kept` (match_corners), two corners becoming one, or one with no match at all.
 * - Nothing off a seam.
 * - Along a seam, nothing: each side's corner becomes its own side's at the next position, and
 *   the seam's curve only coarsens. How much each side's attributes change is the snap's cost
 *   (custom_error_at, uv_error_at), not the seam's. Charging the whole seam here, as was done,
 *   priced every seam curve as if collapsing along it erased it, and the curves never coarsened
 *   while anything else could: the hollow world's shorelines (land, sea floor and water) kept
 *   their full detail for four levels, and the cut grew with their length.
 * - Onto a position without a seam, or across to a seam that cannot keep these sides apart,
 *   the seam, or the part of it lost.
 */
double GodotiteMesh::lost_seam_error(int p_removed, int p_kept) const {
	if (!is_seam[p_removed]) {
		return 0.0;
	}
	if (!is_seam[p_kept] || attribute_weight <= 0.0f) {
		return seam_error[p_removed];
	}
	LocalVector<int> match;
	match_corners(p_removed, p_kept, match);
	int start = position_corner_start[p_removed], end = position_corner_start[p_removed + 1];
	double lost = 0.0;
	for (int a = start; a < end; a++) {
		if (match[a - start] < 0) {
			return seam_error[p_removed];
		}
		for (int b = a + 1; b < end; b++) {
			if (match[a - start] == match[b - start]) {
				lost = MAX(lost, corner_gap(position_corners[a], position_corners[b]));
			}
		}
	}
	return lost > 0.0 ? seam_error_of(p_removed, lost) : 0.0;
}

/**
 * Accumulates an attribute quadric per position, one for U and one for V.
 *
 * Over a single triangle the texture coordinate is affine in position, s(p) = g.p + d, so the
 * error of representing (p, s) by that face's mapping is the square of a linear form: the same
 * shape as a plane quadric, in four dimensions (x, y, z, s). A 5x5 symmetric matrix stores it
 * in 15 coefficients. The gradient is chosen to lie IN the face plane, making it the natural
 * extension of the mapping rather than an arbitrary one.
 */
void GodotiteMesh::build_uv_quadrics() {
	if (!source_has_uvs || uv_distortion_weight <= 0.0f) {
		uv_quadrics.reset();
		uv_origins.reset();
		return;
	}
	int n = (int)triangles.size();
	LocalVector<Vector3> gradients;
	gradients.resize_initialized(n * 2);
	LocalVector<bool> mapped;
	mapped.resize_initialized(n);
	godotite::parallel_for(n, [&](int64_t t) {
		const Triangle &tri = triangles[t];
		Vector3 p0 = positions[tri.i0];
		Vector3 e1 = positions[tri.i1] - p0;
		Vector3 e2 = positions[tri.i2] - p0;
		Vector3 normal = e1.cross(e2);
		float area2 = normal.length_squared();
		// A degenerate face defines no mapping, and contributes no area to look wrong.
		if (area2 <= 0.0f) {
			return;
		}
		Vector3 along_e1 = e2.cross(normal);
		Vector3 along_e2 = normal.cross(e1);
		Vector2 uv0 = corner_uvs[tri.c0];
		Vector2 uv1 = corner_uvs[tri.c1];
		Vector2 uv2 = corner_uvs[tri.c2];
		for (int channel = 0; channel < 2; channel++) {
			float s0 = channel == 0 ? uv0.x : uv0.y;
			float s1 = channel == 0 ? uv1.x : uv1.y;
			float s2 = channel == 0 ? uv2.x : uv2.y;
			gradients[t * 2 + channel] = (along_e1 * (s1 - s0) + along_e2 * (s2 - s0)) / area2;
		}
		mapped[t] = true;
	});

	// At a seam, only the triangles on the representative corner's side contribute: the side
	// uv_error_at evaluates. Summing both sides mixes two unrelated mappings (at a cube-face seam
	// with UVs in metres, points hundreds of metres apart in UV) and prices every collapse
	// there as if the texture tore across the whole island. The seam itself is priced by
	// seam_error.
	uv_quadrics.resize(positions.size() * 30);
	uv_origins.resize(positions.size());
	godotite::parallel_for(positions.size(), [&](int64_t p) {
		int representative = is_seam[p] ? representative_corner((int)p) : -1;
		Vector3 origin = positions[p];
		int origin_corner = representative_corner((int)p);
		Vector2 uv_origin = origin_corner >= 0 ? corner_uvs[origin_corner] : Vector2();
		uv_origins[p] = uv_origin;
		double sum[30] = {};
		for (int k = incidence_start[p]; k < incidence_start[p + 1]; k++) {
			int t = incidence[k];
			if (!mapped[t]) {
				continue;
			}
			if (representative >= 0) {
				const Triangle &tri = triangles[t];
				int corner = tri.i0 == p ? tri.c0 : tri.i1 == p ? tri.c1 : tri.c2;
				if (!is_equal_approx(corner_uvs[corner], corner_uvs[representative])) {
					continue;
				}
			}
			// The plane's offset in this position's frame: s = g.(x - p0) + s0 becomes
			// s - uv_origin = g.(x - origin) + offset. In double, since it can be a difference
			// of close values and is squared into the quadric.
			const Triangle &face = triangles[t];
			Vector3 p0 = positions[face.i0];
			Vector2 uv0 = corner_uvs[face.c0];
			for (int channel = 0; channel < 2; channel++) {
				Vector3 g = gradients[t * 2 + channel];
				double offset = (channel == 0 ? (double)uv0.x - uv_origin.x : (double)uv0.y - uv_origin.y) -
						(g.x * ((double)p0.x - origin.x) + g.y * ((double)p0.y - origin.y) +
								g.z * ((double)p0.z - origin.z));
				accumulate_uv_quadric(sum + channel * 15, g, offset);
			}
		}
		for (int k = 0; k < 30; k++) {
			uv_quadrics[p * 30 + k] = (float)sum[k];
		}
	});
}

/** Adds the outer product of (g.x, g.y, g.z, -1, d) with itself, upper triangle. */
void GodotiteMesh::accumulate_uv_quadric(double *p_quadric, const Vector3 &p_gradient, double p_offset) {
	double form[5] = { p_gradient.x, p_gradient.y, p_gradient.z, -1.0, p_offset };
	int k = 0;
	for (int i = 0; i < 5; i++) {
		for (int j = i; j < 5; j++) {
			p_quadric[k] += form[i] * form[j];
			k++;
		}
	}
}

void GodotiteMesh::build_base_quadrics() {
	int n = (int)triangles.size();
	LocalVector<Vector3> normals;
	normals.resize_initialized(n);
	LocalVector<bool> planar;
	planar.resize_initialized(n);
	godotite::parallel_for(n, [&](int64_t t) {
		const Triangle &tri = triangles[t];
		Vector3 v0 = positions[tri.i0];
		Vector3 normal = (positions[tri.i1] - v0).cross(positions[tri.i2] - v0);
		if (normal == Vector3()) {
			return; // zero-area triangle defines no plane
		}
		normals[t] = normal.normalized();
		planar[t] = true;
	});

	base_quadrics.resize(positions.size() * 10);
	godotite::parallel_for(positions.size(), [&](int64_t p) {
		Vector3 origin = positions[p];
		double xx = 0, xy = 0, xz = 0, xw = 0, yy = 0, yz = 0, yw = 0, zz = 0, zw = 0, ww = 0;
		for (int k = incidence_start[p]; k < incidence_start[p + 1]; k++) {
			int t = incidence[k];
			if (!planar[t]) {
				continue;
			}
			Vector3 normal = normals[t];
			Vector3 v0 = positions[triangles[t].i0];
			// The plane's offset in this position's frame, in double: n.(x - origin) + d.
			double d = -(normal.x * ((double)v0.x - origin.x) + normal.y * ((double)v0.y - origin.y) +
					normal.z * ((double)v0.z - origin.z));
			xx += (double)normal.x * normal.x;
			xy += (double)normal.x * normal.y;
			xz += (double)normal.x * normal.z;
			xw += normal.x * d;
			yy += (double)normal.y * normal.y;
			yz += (double)normal.y * normal.z;
			yw += normal.y * d;
			zz += (double)normal.z * normal.z;
			zw += normal.z * d;
			ww += d * d;
		}
		int b = (int)p * 10;
		base_quadrics[b] = (float)xx;
		base_quadrics[b + 1] = (float)xy;
		base_quadrics[b + 2] = (float)xz;
		base_quadrics[b + 3] = (float)xw;
		base_quadrics[b + 4] = (float)yy;
		base_quadrics[b + 5] = (float)yz;
		base_quadrics[b + 6] = (float)yw;
		base_quadrics[b + 7] = (float)zz;
		base_quadrics[b + 8] = (float)zw;
		base_quadrics[b + 9] = (float)ww;
	});
}

double GodotiteMesh::base_quadric_at(int p_position, const Vector3 &p_v) const {
	int i = p_position * 10;
	Vector3 origin = positions[p_position];
	double x = (double)p_v.x - origin.x;
	double y = (double)p_v.y - origin.y;
	double z = (double)p_v.z - origin.z;
	const float *q = base_quadrics.ptr();
	return q[i] * x * x + 2.0 * q[i + 1] * x * y +
			2.0 * q[i + 2] * x * z + 2.0 * q[i + 3] * x +
			q[i + 4] * y * y + 2.0 * q[i + 5] * y * z +
			2.0 * q[i + 6] * y +
			q[i + 7] * z * z + 2.0 * q[i + 8] * z +
			q[i + 9];
}

/** Squared texture-coordinate error of snapping edge (a, b) onto `target`. */
double GodotiteMesh::uv_error_at(int p_a, int p_b, int p_target) const {
	if (uv_quadrics.size() == 0) {
		return 0.0;
	}
	// A seam position has several corners with different UVs by definition; any of them
	// represents the mapping on its own side, and destroying the discontinuity itself is
	// already priced by seam_error.
	int corner = position_corner[p_target];
	if (corner < 0) {
		int start = position_corner_start[p_target];
		if (start >= position_corner_start[p_target + 1]) {
			return 0.0;
		}
		corner = position_corners[start];
	}

	Vector2 uv = corner_uvs[corner];
	Vector3 p = positions[p_target];
	// Each endpoint's quadric in its own frame; see base_quadrics.
	double sum_u = 0.0;
	double sum_v = 0.0;
	for (int e = 0; e < 2; e++) {
		int end = e == 0 ? p_a : p_b;
		Vector3 origin = positions[end];
		Vector2 uv_origin = uv_origins[end];
		double x = (double)p.x - origin.x;
		double y = (double)p.y - origin.y;
		double z = (double)p.z - origin.z;
		sum_u += uv_quadric_at(end * 30, x, y, z, (double)uv.x - uv_origin.x);
		sum_v += uv_quadric_at(end * 30 + 15, x, y, z, (double)uv.y - uv_origin.y);
	}
	double total = MAX(sum_u, 0.0) + MAX(sum_v, 0.0);
	// Bounded like the seam gap, and for the same reason: once the texture has slid by a whole
	// UV unit it is as wrong as it gets. Unbounded, a collapse that meets a seam from the far
	// side still sums two unrelated mappings (hundreds of units apart where UVs are metres)
	// and a hollow world's top levels reported errors of twice their own radius.
	total = MIN(total, (double)(MAX_SEAM_UV_GAP * MAX_SEAM_UV_GAP));

	// Scaled by the GEOMETRIC MEAN of the mesh-wide and local feature sizes. The global mean
	// alone makes cost independent of polygon size and undercharges big flat polygons ~8x; the
	// local edge alone makes cost go as size squared and overcharges them ~9x. The geometric
	// mean makes cost go as size itself, which leaves error/extent flat across the size range.
	double edge_length = positions[p_a].distance_to(positions[p_b]);
	if (edge_length <= 0.0) {
		edge_length = (attribute_scale_at(p_a) + attribute_scale_at(p_b)) * 0.5;
	}
	double scale = uv_distortion_weight * Math::sqrt(attribute_length * edge_length);
	return total * scale * scale;
}

/** One channel's UV quadric at (x, y, z, s, 1), from its 15 upper-triangle
 * coefficients; off-diagonal terms count twice in the full symmetric product. */
double GodotiteMesh::uv_quadric_at(int p_i, double p_x, double p_y, double p_z, double p_s) const {
	const float *q = uv_quadrics.ptr();
	int i = p_i;
	return q[i] * p_x * p_x + 2.0 * (q[i + 1] * p_x * p_y + q[i + 2] * p_x * p_z + q[i + 3] * p_x * p_s + q[i + 4] * p_x) +
			q[i + 5] * p_y * p_y + 2.0 * (q[i + 6] * p_y * p_z + q[i + 7] * p_y * p_s + q[i + 8] * p_y) +
			q[i + 9] * p_z * p_z + 2.0 * (q[i + 10] * p_z * p_s + q[i + 11] * p_z) +
			q[i + 12] * p_s * p_s + 2.0 * q[i + 13] * p_s +
			q[i + 14];
}

/** The largest difference between two corners in any custom channel or colour value. */
float GodotiteMesh::custom_gap(int p_a, int p_b) const {
	float gap = 0.0f;
	for (int c = 0; c < CHANNEL_COUNT; c++) {
		const LocalVector<float> &values = corner_custom[c];
		if (values.size() == 0) {
			continue;
		}
		for (int k = 0; k < 4; k++) {
			gap = MAX(gap, Math::abs(values[p_a * 4 + k] - values[p_b * 4 + k]));
		}
	}
	return gap;
}

/**
 * Squared custom-attribute error of snapping edge (a, b) onto `target`: the removed vertex's
 * custom values and vertex colour are replaced by the survivor's, so the difference between
 * them is what shows.
 * With blend weights in the channels, that is a material transition moving: visible, and so
 * priced as error, which keeps transitions detailed until they are far away. Scaled to world
 * units like the UV error, by custom weight, and the vertex colour by its own weight, since
 * colour may hold data rather than something seen (the hollow world's sun intervals).
 */
double GodotiteMesh::custom_error_at(int p_a, int p_b, int p_target) const {
	if (!has_custom() || (custom_weight <= 0.0f && color_weight <= 0.0f)) {
		return 0.0;
	}
	int removed = p_target == p_a ? p_b : p_a;
	// With one weight for everything, summed and scaled once, exactly as before the colour had
	// its own, so builds that do not set it stay bit-identical.
	bool shared = color_weight == custom_weight;
	double total;
	LocalVector<int> match;
	if (!match_corners(removed, p_target, match)) {
		int kept = representative_corner(p_target), gone = representative_corner(removed);
		if (kept < 0 || gone < 0) {
			return 0.0;
		}
		total = custom_change(gone, kept, shared);
	} else {
		// At a seam, each corner against the one it becomes, the largest change: a corner
		// from each side, compared, priced the jump across the seam as if it moved.
		total = 0.0;
		int start = position_corner_start[removed];
		for (int g = 0; g < (int)match.size(); g++) {
			if (match[g] >= 0) {
				total = MAX(total, custom_change(position_corners[start + g], match[g], shared));
			}
		}
	}
	double edge_length = positions[p_a].distance_to(positions[p_b]);
	if (edge_length <= 0.0) {
		edge_length = (attribute_scale_at(p_a) + attribute_scale_at(p_b)) * 0.5;
	}
	double scale = (shared ? custom_weight : 1.0) * Math::sqrt(attribute_length * edge_length);
	return total * scale * scale;
}

/** Squared change in the custom channels and colour from corner `gone` to `kept`. */
double GodotiteMesh::custom_change(int p_gone, int p_kept, bool p_shared) const {
	double total = 0.0;
	for (int c = 0; c < CHANNEL_COUNT; c++) {
		const LocalVector<float> &values = corner_custom[c];
		float weight = c == COLOR_CHANNEL ? color_weight : custom_weight;
		if (values.size() == 0 || weight <= 0.0f) {
			continue;
		}
		double squared = p_shared ? 1.0 : (double)weight * weight;
		for (int k = 0; k < 4; k++) {
			double d = values[p_kept * 4 + k] - values[p_gone * 4 + k];
			total += p_shared ? d * d : d * d * squared;
		}
	}
	return total;
}

/** A corner standing for a position: its only one, or the first at a seam. */
int GodotiteMesh::representative_corner(int p_position) const {
	int corner = position_corner[p_position];
	if (corner >= 0) {
		return corner;
	}
	int start = position_corner_start[p_position];
	return start < position_corner_start[p_position + 1] ? position_corners[start] : -1;
}

// --- triangle adjacency ---

/**
 * Two triangles are adjacent when they share an edge. An edge with more than two incident
 * triangles makes every pair of them adjacent, which is deliberate: non-manifold joins are
 * still connectivity as far as clustering is concerned.
 *
 * ORDER IS PART OF THE CONTRACT. Region growing walks these lists and takes the first candidate
 * it can use, so a different ordering grows different clusters and the whole DAG changes. Keys
 * are therefore tracked in first-seen order rather than left to hash ordering, which would make
 * the build depend on the hash implementation.
 */
void GodotiteMesh::build_triangle_adjacency() {
	// Half-edge h = 3t + e is edge e of triangle t: (i0, i1), (i1, i2), (i2, i0). Grouped and
	// sorted (group_half_edges), each run of equal upper vertex is one edge, its members in
	// ascending h (so ascending triangle) and its first member is the edge's first occurrence
	// in the triangle list. Ordering edges by first occurrence is exactly the first-seen order a
	// dictionary walk used to give, without the dictionary or a list per edge.
	int n = (int)triangles.size();
	int half_edges = n * 3;
	LocalVector<int> lower;
	lower.resize(half_edges);
	LocalVector<int> upper;
	upper.resize(half_edges);
	for (int t = 0; t < n; t++) {
		set_half_edges(triangles[t].i0, triangles[t].i1, triangles[t].i2, t * 3, lower.ptr(), upper.ptr());
	}
	LocalVector<int> group_start;
	LocalVector<int64_t> sorted = group_half_edges((int)positions.size(), lower, upper, group_start);

	// For every half-edge, the [start, end) of its edge's run in `sorted`.
	LocalVector<int> run_start;
	run_start.resize(half_edges);
	LocalVector<int> run_end;
	run_end.resize(half_edges);
	godotite::parallel_for(positions.size(), [&](int64_t v) {
		int start = group_start[v], end = group_start[v + 1];
		for (int a = start; a < end;) {
			int b = a + 1;
			while (b < end && (sorted[b] >> 32) == (sorted[a] >> 32)) {
				b++;
			}
			for (int m = a; m < b; m++) {
				int h = (int)(uint32_t)sorted[m];
				run_start[h] = a;
				run_end[h] = b;
			}
			a = b;
		}
	});

	// Edges with three or more triangles: runs of three or more. Only ever queried, so the order
	// they are found in cannot reach the output.
	non_manifold_edges.clear();
	for (int v = 0; v < (int)positions.size(); v++) {
		int end = group_start[v + 1];
		for (int a = group_start[v]; a < end;) {
			int b = a + 1;
			while (b < end && (sorted[b] >> 32) == (sorted[a] >> 32)) {
				b++;
			}
			if (b - a >= 3) {
				non_manifold_edges[edge_key(v, (int)(sorted[a] >> 32))] = b - a;
			}
			a = b;
		}
	}

	// Neighbours are collected twice, once to size the output and once to fill it: cheaper than
	// keeping a list per triangle alive between the passes.
	LocalVector<int> counts;
	counts.resize(n);
	godotite::parallel_for_ranges(n, [&](int64_t p_begin, int64_t p_end) {
		LocalVector<int> scratch;
		for (int64_t t = p_begin; t < p_end; t++) {
			collect_neighbours((int)t, sorted, run_start, run_end, scratch);
			counts[t] = (int)scratch.size();
		}
	});
	adjacency_start.resize(n + 1);
	adjacency_start[0] = 0;
	for (int t = 0; t < n; t++) {
		adjacency_start[t + 1] = adjacency_start[t] + counts[t];
	}
	adjacency_items.resize(adjacency_start[n]);
	godotite::parallel_for_ranges(n, [&](int64_t p_begin, int64_t p_end) {
		LocalVector<int> scratch;
		for (int64_t t = p_begin; t < p_end; t++) {
			collect_neighbours((int)t, sorted, run_start, run_end, scratch);
			for (uint32_t i = 0; i < scratch.size(); i++) {
				adjacency_items[adjacency_start[t] + i] = scratch[i];
			}
		}
	});
}

/** Writes the three half-edges of triangle (i0, i1, i2) from `h` on, in
 * edge order (i0, i1), (i1, i2), (i2, i0), each as its lower and upper position.
 * r_lower / r_upper point at the whole arrays, indexed by half-edge. */
void GodotiteMesh::set_half_edges(int p_i0, int p_i1, int p_i2, int p_h, int *r_lower, int *r_upper) {
	r_lower[p_h] = MIN(p_i0, p_i1);
	r_upper[p_h] = MAX(p_i0, p_i1);
	r_lower[p_h + 1] = MIN(p_i1, p_i2);
	r_upper[p_h + 1] = MAX(p_i1, p_i2);
	r_lower[p_h + 2] = MIN(p_i2, p_i0);
	r_upper[p_h + 2] = MAX(p_i2, p_i0);
}

/**
 * Groups half-edges under their lower position and sorts each group by (upper position,
 * half-edge index), groups in parallel. Returns `upper << 32 | h` per half-edge;
 * position v's group is [r_group_start[v], r_group_start[v + 1]). Within a group, each run of
 * equal upper position is one edge, its half-edges ascending.
 */
LocalVector<int64_t> GodotiteMesh::group_half_edges(int p_position_count, const LocalVector<int> &p_lower,
		const LocalVector<int> &p_upper, LocalVector<int> &r_group_start) {
	int half_edges = (int)p_lower.size();
	LocalVector<int> start;
	start.resize_initialized(p_position_count + 1);
	for (int h = 0; h < half_edges; h++) {
		start[p_lower[h] + 1]++;
	}
	for (int v = 0; v < p_position_count; v++) {
		start[v + 1] += start[v];
	}
	LocalVector<int64_t> sorted;
	sorted.resize(half_edges);
	LocalVector<int> cursor;
	cursor.resize(p_position_count);
	for (int v = 0; v < p_position_count; v++) {
		cursor[v] = start[v];
	}
	for (int h = 0; h < half_edges; h++) {
		sorted[cursor[p_lower[h]]++] = ((int64_t)p_upper[h] << 32) | (int64_t)(uint32_t)h;
	}
	godotite::parallel_for(p_position_count, [&](int64_t v) {
		// Insertion sort: a group is a vertex's edges, a handful of entries.
		for (int i = start[v] + 1; i < start[v + 1]; i++) {
			int64_t item = sorted[i];
			int j = i - 1;
			while (j >= start[v] && sorted[j] > item) {
				sorted[j + 1] = sorted[j];
				j--;
			}
			sorted[j + 1] = item;
		}
	});
	r_group_start = std::move(start);
	return sorted;
}

/** Triangle p_t's neighbours in contract order: its distinct edges by
 * first occurrence, and each edge's other triangles ascending, each neighbour listed once. */
void GodotiteMesh::collect_neighbours(int p_t, const LocalVector<int64_t> &p_sorted, const LocalVector<int> &p_run_start,
		const LocalVector<int> &p_run_end, LocalVector<int> &r_into) {
	r_into.clear();
	// An edge's first occurrence is the h at the head of its run; sort t's (up to) three edges
	// by it, dropping repeats of the same edge.
	int heads[3];
	int edges = 0;
	for (int e = 0; e < 3; e++) {
		int head = p_run_start[p_t * 3 + e];
		bool seen = false;
		for (int i = 0; i < edges; i++) {
			if (heads[i] == head) {
				seen = true;
				break;
			}
		}
		if (seen) {
			continue;
		}
		int at = edges++;
		while (at > 0 && first_occurrence(p_sorted, heads[at - 1]) > first_occurrence(p_sorted, head)) {
			heads[at] = heads[at - 1];
			at--;
		}
		heads[at] = head;
	}
	for (int e = 0; e < edges; e++) {
		int end = p_run_end[(int)(uint32_t)p_sorted[heads[e]]];
		for (int m = heads[e]; m < end; m++) {
			// A linear scan, but these lists hold a handful of entries: a manifold edge yields two.
			int other = (int)(uint32_t)p_sorted[m] / 3;
			if (other == p_t) {
				continue;
			}
			bool present = false;
			for (uint32_t i = 0; i < r_into.size(); i++) {
				if (r_into[i] == other) {
					present = true;
					break;
				}
			}
			if (!present) {
				r_into.push_back(other);
			}
		}
	}
}
