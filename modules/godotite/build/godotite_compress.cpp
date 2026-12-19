/**************************************************************************/
/*  godotite_compress.cpp                                                 */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

#include "godotite_compress.h"

#include "core/math/aabb.h"
#include "core/math/color.h"
#include "core/math/vector2.h"

#include <cmath>

// Ported from GodotiteCompress.cs
// See godotite_compress.h for the full description of the crack-free aligned-box scheme.

Vector2i GodotiteCompress::compress_meshes(const Array &p_meshes) {
	int count = p_meshes.size();

	// Bounds of every cluster, and of the whole DAG.
	LocalVector<Vector3> min;
	LocalVector<Vector3> max;
	min.resize(count);
	max.resize(count);
	LocalVector<Ref<ArrayMesh>> meshes;
	meshes.resize(count);
	AABB all;
	bool any = false;
	for (int m = 0; m < count; m++) {
		min[m] = Vector3(std::numeric_limits<float>::infinity(), std::numeric_limits<float>::infinity(), std::numeric_limits<float>::infinity());
		max[m] = -min[m];
		Ref<ArrayMesh> mesh = p_meshes[m];
		meshes[m] = mesh;
		if (mesh.is_null()) {
			continue;
		}
		for (int s = 0; s < mesh->get_surface_count(); s++) {
			PackedVector3Array vertices = mesh->surface_get_arrays(s)[Mesh::ARRAY_VERTEX];
			for (int i = 0; i < vertices.size(); i++) {
				const Vector3 &p = vertices[i];
				min[m] = min[m].min(p);
				max[m] = max[m].max(p);
			}
		}
		AABB bounds(min[m], max[m] - min[m]);
		if (any) {
			all.merge_with(bounds);
		} else {
			all = bounds;
		}
		any = true;
	}
	if (!any) {
		return Vector2i(0, 0);
	}

	// Snapping moves a vertex by at most half the coarsest step, which is at most the whole
	// DAG's box step; that, plus the nudge, is the margin every box keeps.
	double margin = box_size(std::max(double(all.size.x), std::max(double(all.size.y), double(all.size.z)))) / LEVELS * 2.0;
	// The grid's corner, below every cluster's box.
	Vector3D grid(all.position.x - 2.0 * margin, all.position.y - 2.0 * margin, all.position.z - 2.0 * margin);
	LocalVector<Vector3> origin;
	LocalVector<double> size;
	origin.resize_initialized(count);
	size.resize_initialized(count);
	for (int m = 0; m < count; m++) {
		if (meshes[m].is_null()) {
			continue;
		}
		AlignedBoxResult box = aligned_box(min[m], max[m], margin, grid);
		origin[m] = box.origin;
		size[m] = box.size;
	}
	LocalVector<double> sorted;
	for (int m = 0; m < count; m++) {
		if (meshes[m].is_valid()) {
			sorted.push_back(size[m]);
		}
	}
	std::sort(sorted.ptr(), sorted.ptr() + sorted.size());
	double cap = sorted[sorted.size() / 2] * MAX_BOX_OVER_MEDIAN;
	double floor_size = sorted[sorted.size() / 2] / MIN_BOX_UNDER_MEDIAN;

	// The largest and smallest compressed box each vertex appears in, and its first position seen.
	BoxMap boxes;
	for (int m = 0; m < count; m++) {
		const Ref<ArrayMesh> &mesh = meshes[m];
		if (mesh.is_null() || size[m] > cap || size[m] < floor_size) {
			continue;
		}
		for (int s = 0; s < mesh->get_surface_count(); s++) {
			PackedVector3Array vertices = mesh->surface_get_arrays(s)[Mesh::ARRAY_VERTEX];
			for (int i = 0; i < vertices.size(); i++) {
				const Vector3 &p = vertices[i];
				Vector3i k = key(p);
				BoxExtent *seen = boxes.getptr(k);
				if (seen) {
					seen->largest = std::max(seen->largest, size[m]);
					seen->smallest = std::min(seen->smallest, size[m]);
				} else {
					BoxExtent extent;
					extent.largest = size[m];
					extent.smallest = size[m];
					extent.first = p;
					boxes.insert(k, extent);
				}
			}
		}
	}

	// Where each weld cell's vertices go: nudged in compressed clusters, and the lattice point
	// itself, which the compressed ones decode to, in the others.
	SnapMap snapped;
	snapped.reserve(boxes.size());
	for (const KeyValue<Vector3i, BoxExtent> &entry : boxes) {
		const BoxExtent &box = entry.value;
		Snapped to;
		to.nudged = snap(box.first, grid, box.largest / LEVELS, 0.5 * box.smallest / LEVELS);
		to.exact = snap(box.first, grid, box.largest / LEVELS, 0.0);
		snapped.insert(entry.key, to);
	}

	int uncompressed = 0, kept = 0;
	for (int m = 0; m < count; m++) {
		const Ref<ArrayMesh> &mesh = meshes[m];
		if (mesh.is_null()) {
			continue;
		}
		bool compress = size[m] <= cap && size[m] >= floor_size;
		if (!compress) {
			uncompressed++;
		}
		kept += rebuild(mesh, origin[m], size[m], snapped, compress);
	}
	return Vector2i(uncompressed, kept);
}

Vector3i GodotiteCompress::key(const Vector3 &p_p) {
	return Vector3i(
			(int)std::round(p_p.x / GodotiteMesh::WELD_TOLERANCE),
			(int)std::round(p_p.y / GodotiteMesh::WELD_TOLERANCE),
			(int)std::round(p_p.z / GodotiteMesh::WELD_TOLERANCE));
}

double GodotiteCompress::box_size(double p_extent) {
	return std::pow(2.0, std::ceil(std::log2(std::max(p_extent, 1e-6))));
}

GodotiteCompress::AlignedBoxResult GodotiteCompress::aligned_box(const Vector3 &p_min, const Vector3 &p_max, double p_margin, const Vector3D &p_grid) {
	double lo0 = p_min.x - p_margin - p_grid.x, lo1 = p_min.y - p_margin - p_grid.y, lo2 = p_min.z - p_margin - p_grid.z;
	double hi0 = p_max.x + p_margin - p_grid.x, hi1 = p_max.y + p_margin - p_grid.y, hi2 = p_max.z + p_margin - p_grid.z;
	double size = box_size(std::max(hi0 - lo0, std::max(hi1 - lo1, hi2 - lo2)));
	// Rounding the origin down by up to a step can leave the far side a step short; doubling
	// then always fits.
	while (true) {
		double step = size / LEVELS;
		double o0 = std::floor(lo0 / step) * step, o1 = std::floor(lo1 / step) * step,
			   o2 = std::floor(lo2 / step) * step;
		if (o0 + size >= hi0 && o1 + size >= hi1 && o2 + size >= hi2) {
			AlignedBoxResult result;
			result.origin = Vector3((float)(o0 + p_grid.x), (float)(o1 + p_grid.y), (float)(o2 + p_grid.z));
			result.size = size;
			return result;
		}
		size *= 2.0;
	}
}

int GodotiteCompress::rebuild(const Ref<ArrayMesh> &p_mesh, const Vector3 &p_origin, double p_size, const SnapMap &p_snapped,
		bool p_compress) {
	int surfaces = p_mesh->get_surface_count();
	LocalVector<Array> arrays;
	LocalVector<int64_t> formats;
	LocalVector<String> names;
	LocalVector<Ref<Material>> materials;
	LocalVector<bool> compressed;
	for (int s = 0; s < surfaces; s++) {
		arrays.push_back(p_mesh->surface_get_arrays(s));
		formats.push_back(int64_t(p_mesh->surface_get_format(s)));
		names.push_back(p_mesh->surface_get_name(s));
		materials.push_back(p_mesh->surface_get_material(s));
		compressed.push_back(p_compress);
		if (p_compress) {
			steer_tangents(arrays[s]);
		}
	}
	add_surfaces(p_mesh, arrays, formats, names, materials, compressed, p_origin, p_size, p_snapped);
	if (!p_compress) {
		return 0;
	}

	// A surface whose normals or tangents still do not survive the encoding stays
	// uncompressed: none on the terrain, 11 surfaces on the hollow world and 130 on Sponza,
	// the ones facing straight down -Z, see steer_tangents.
	int kept = 0;
	for (int s = 0; s < surfaces; s++) {
		if (!survives_encoding(arrays[s], p_mesh->surface_get_arrays(s))) {
			compressed[s] = false;
			kept++;
		}
	}
	if (kept > 0) {
		add_surfaces(p_mesh, arrays, formats, names, materials, compressed, p_origin, p_size, p_snapped);
	}
	return kept;
}

void GodotiteCompress::add_surfaces(const Ref<ArrayMesh> &p_mesh, const LocalVector<Array> &p_arrays,
		const LocalVector<int64_t> &p_formats, const LocalVector<String> &p_names,
		const LocalVector<Ref<Material>> &p_materials, const LocalVector<bool> &p_compressed,
		const Vector3 &p_origin, double p_size, const SnapMap &p_snapped) {
	p_mesh->clear_surfaces();
	Vector3 corner = p_origin + Vector3((float)p_size, (float)p_size, (float)p_size);
	for (uint32_t s = 0; s < p_arrays.size(); s++) {
		// A copy, so the original arrays stay for a second pass and for the check.
		Array a = p_arrays[s].duplicate();
		PackedVector3Array positions = a[Mesh::ARRAY_VERTEX];
		// A vertex only in uncompressed clusters has no snapped point and stays where it is.
		Vector3 *w = positions.ptrw();
		for (int i = 0; i < positions.size(); i++) {
			const Snapped *to = p_snapped.getptr(key(w[i]));
			if (to) {
				w[i] = p_compressed[s] ? to->nudged : to->exact;
			}
		}
		if (p_compressed[s]) {
			// Two unused vertices at the box's corners make it the surface's bounding box,
			// which is what Godot quantizes against.
			a[Mesh::ARRAY_VERTEX] = append(positions, p_origin, corner);
			pad_attributes(a);
		} else {
			a[Mesh::ARRAY_VERTEX] = positions;
		}
		// Custom channel formats have to be passed again; the rest comes from the arrays.
		int64_t custom_bits = 0;
		for (int c = 0; c < 4; c++) {
			custom_bits |= p_formats[s] & (int64_t(7) << (GodotiteMesh::CUSTOM_SHIFT + c * GodotiteMesh::CUSTOM_BITS));
		}
		p_mesh->add_surface_from_arrays(Mesh::PRIMITIVE_TRIANGLES, a, TypedArray<Array>(), Dictionary(),
				BitField<Mesh::ArrayFormat>(custom_bits | (p_compressed[s] ? int64_t(Mesh::ARRAY_FLAG_COMPRESS_ATTRIBUTES) : int64_t(0))));
		p_mesh->surface_set_name(s, p_names[s]);
		if (p_materials[s].is_valid()) {
			p_mesh->surface_set_material(s, p_materials[s]);
		}
	}
}

void GodotiteCompress::steer_tangents(Array &r_arrays) {
	if (r_arrays[Mesh::ARRAY_TANGENT].get_type() != Variant::PACKED_FLOAT32_ARRAY) {
		return;
	}
	PackedVector3Array normals = r_arrays[Mesh::ARRAY_NORMAL];
	PackedFloat32Array tangents = r_arrays[Mesh::ARRAY_TANGENT];
	ERR_FAIL_COND(tangents.size() < normals.size() * 4);
	float *tw = tangents.ptrw();
	bool changed = false;
	for (int i = 0; i < normals.size(); i++) {
		Vector3 n = normals[i].normalized();
		Vector3 t = Vector3(tw[i * 4], tw[i * 4 + 1], tw[i * 4 + 2]).normalized();
		if (!near_singular(n, t)) {
			continue;
		}
		Vector3 turned = t;
		for (int degrees = 1; degrees <= 45 && near_singular(n, turned); degrees++) {
			float angle = Math::deg_to_rad((float)degrees);
			turned = (t * Math::cos(angle) + n.cross(t) * Math::sin(angle)).normalized();
		}
		tw[i * 4] = turned.x;
		tw[i * 4 + 1] = turned.y;
		tw[i * 4 + 2] = turned.z;
		changed = true;
	}
	if (changed) {
		r_arrays[Mesh::ARRAY_TANGENT] = tangents;
	}
}

bool GodotiteCompress::near_singular(const Vector3 &p_n, const Vector3 &p_t) {
	const float TOLERANCE = 0.02f;
	Vector3 b = p_n.cross(p_t).normalized();
	return Math::abs(b.x - p_t.y) < TOLERANCE && Math::abs(p_n.x - p_t.z) < TOLERANCE &&
			Math::abs(p_n.y - b.z) < TOLERANCE;
}

bool GodotiteCompress::survives_encoding(const Array &p_before, const Array &p_after) {
	const float MIN_DOT = 0.999f;
	PackedVector3Array n0 = p_before[Mesh::ARRAY_NORMAL];
	PackedVector3Array n1 = p_after[Mesh::ARRAY_NORMAL];
	if (n1.size() < n0.size()) {
		return false;
	}
	for (int i = 0; i < n0.size(); i++) {
		if (n0[i].dot(n1[i]) < MIN_DOT * n0[i].length()) {
			return false;
		}
	}
	if (p_before[Mesh::ARRAY_TANGENT].get_type() != Variant::PACKED_FLOAT32_ARRAY) {
		return true;
	}
	PackedFloat32Array t0 = p_before[Mesh::ARRAY_TANGENT];
	PackedFloat32Array t1 = p_after[Mesh::ARRAY_TANGENT];
	if (t1.size() < t0.size()) {
		return false;
	}
	for (int i = 0; i + 3 < t0.size(); i += 4) {
		Vector3 a(t0[i], t0[i + 1], t0[i + 2]);
		Vector3 b(t1[i], t1[i + 1], t1[i + 2]);
		if (a.dot(b) < MIN_DOT * a.length() || (t0[i + 3] < 0) != (t1[i + 3] < 0)) {
			return false;
		}
	}
	return true;
}

Vector3 GodotiteCompress::snap(const Vector3 &p_p, const Vector3D &p_grid, double p_step, double p_nudge) {
	// C# Math.Round(double) is half-to-even: std::nearbyint under the default rounding mode.
	return Vector3(
			(float)(p_grid.x + std::nearbyint((p_p.x - p_grid.x) / p_step) * p_step + p_nudge),
			(float)(p_grid.y + std::nearbyint((p_p.y - p_grid.y) / p_step) * p_step + p_nudge),
			(float)(p_grid.z + std::nearbyint((p_p.z - p_grid.z) / p_step) * p_step + p_nudge));
}

PackedVector3Array GodotiteCompress::append(const PackedVector3Array &p_values, const Vector3 &p_a, const Vector3 &p_b) {
	PackedVector3Array result = p_values;
	result.push_back(p_a);
	result.push_back(p_b);
	return result;
}

void GodotiteCompress::pad_attributes(Array &r_arrays) {
	for (int t = 0; t < Mesh::ARRAY_MAX; t++) {
		if (t == Mesh::ARRAY_VERTEX || t == Mesh::ARRAY_INDEX) {
			continue;
		}
		Variant v = r_arrays[t];
		switch (v.get_type()) {
			case Variant::PACKED_VECTOR3_ARRAY: {
				PackedVector3Array x = v;
				if (x.is_empty()) {
					break;
				}
				r_arrays[t] = append(x, x[0], x[0]);
			} break;
			case Variant::PACKED_VECTOR2_ARRAY: {
				PackedVector2Array x = v;
				if (x.is_empty()) {
					break;
				}
				Vector2 first = x[0];
				x.push_back(first);
				x.push_back(first);
				r_arrays[t] = x;
			} break;
			case Variant::PACKED_COLOR_ARRAY: {
				PackedColorArray x = v;
				if (x.is_empty()) {
					break;
				}
				Color first = x[0];
				x.push_back(first);
				x.push_back(first);
				r_arrays[t] = x;
			} break;
			case Variant::PACKED_FLOAT32_ARRAY: {
				// Tangents, or a float custom channel: four per vertex.
				PackedFloat32Array x = v;
				if (x.size() < 4) {
					break;
				}
				for (int k = 0; k < 8; k++) {
					x.push_back(x[k % 4]);
				}
				r_arrays[t] = x;
			} break;
			case Variant::PACKED_BYTE_ARRAY: {
				// An RGBA8 custom channel: four per vertex.
				PackedByteArray x = v;
				if (x.size() < 4) {
					break;
				}
				for (int k = 0; k < 8; k++) {
					x.push_back(x[k % 4]);
				}
				r_arrays[t] = x;
			} break;
			default:
				break;
		}
	}
}
