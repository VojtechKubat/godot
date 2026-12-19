/**************************************************************************/
/*  godotite_dag_builder.cpp                                              */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

// Ported from GodotiteDag.cs

#include "godotite_dag_builder.h"

#include "godotite_build_job.h"

#include <cmath>
#include <cstring>

namespace {

int float_bits(float p_value) {
	int32_t bits;
	memcpy(&bits, &p_value, sizeof(bits));
	return bits;
}

template <typename T, typename P>
P to_packed(const LocalVector<T> &p_values) {
	P packed;
	packed.resize(p_values.size());
	T *w = packed.ptrw();
	for (uint32_t i = 0; i < p_values.size(); i++) {
		w[i] = p_values[i];
	}
	return packed;
}

} // namespace

GodotiteDagBuilder::GodotiteDagBuilder(GodotiteMesh *p_mesh) {
	use_mesh(p_mesh);
}

GodotiteDagBuilder::~GodotiteDagBuilder() {
	for (uint32_t i = 0; i < arena.size(); i++) {
		memdelete(arena[i]);
	}
	arena.clear();
}

void GodotiteDagBuilder::use_mesh(GodotiteMesh *p_mesh) {
	mesh = p_mesh;
	if (mesh == nullptr) {
		return;
	}
	for (int c = 0; c < GodotiteMesh::CHANNEL_COUNT; c++) {
		custom_format[c] = mesh->custom_format[c];
	}
	debug_channel_value = mesh->debug_channel();
}

// --- bake queue ---

void GodotiteDagBuilder::queue_bake(Cluster *p_cluster) {
	MutexLock lock(bake_mutex);
	bake_queue.push_back(p_cluster);
}

int GodotiteDagBuilder::bake_ready(double p_budget_ms) {
	uint64_t started = OS::get_singleton()->get_ticks_usec();
	int baked = 0;
	while (double(OS::get_singleton()->get_ticks_usec() - started) / 1000.0 < p_budget_ms) {
		Cluster *cluster = nullptr;
		{
			MutexLock lock(bake_mutex);
			if (bake_queue_head >= bake_queue.size()) {
				bake_queue.clear();
				bake_queue_head = 0;
				break;
			}
			cluster = bake_queue[bake_queue_head++];
		}
		bake(cluster);
		baked++;
	}
	return baked;
}

void GodotiteDagBuilder::bake_queued() {
	while (true) {
		Cluster *cluster = nullptr;
		{
			MutexLock lock(bake_mutex);
			if (bake_queue_head >= bake_queue.size()) {
				bake_queue.clear();
				bake_queue_head = 0;
				break;
			}
			cluster = bake_queue[bake_queue_head++];
		}
		bake(cluster);
	}
}

// --- geometry helpers ---

void GodotiteDagBuilder::tally(GodotiteMesh::EdgeKeyMap<int> &r_counts, GodotiteMesh::EdgeKeyMap<Edge> &r_edges,
		LocalVector<int64_t> &r_order, int p_a, int p_b) {
	int64_t key = edge_key(p_a, p_b);
	int *count = r_counts.getptr(key);
	if (count != nullptr) {
		(*count)++;
		return;
	}
	r_counts.insert(key, 1);
	Edge edge;
	edge.i0 = p_a;
	edge.i1 = p_b;
	edge.key = key;
	r_edges.insert(key, edge);
	r_order.push_back(key);
}

LocalVector<GodotiteDagBuilder::Edge> GodotiteDagBuilder::compute_boundary_edges(
		const LocalVector<Triangle> &p_triangles, const GodotiteMesh::EdgeKeyMap<int> *p_level_counts) {
	GodotiteMesh::EdgeKeyMap<int> counts;
	GodotiteMesh::EdgeKeyMap<Edge> edges;
	counts.reserve(p_triangles.size() * 2);
	edges.reserve(p_triangles.size() * 2);
	LocalVector<int64_t> order;
	order.reserve(p_triangles.size() * 3);
	for (uint32_t t = 0; t < p_triangles.size(); t++) {
		const Triangle &tri = p_triangles[t];
		tally(counts, edges, order, tri.i0, tri.i1);
		tally(counts, edges, order, tri.i1, tri.i2);
		tally(counts, edges, order, tri.i2, tri.i0);
	}
	LocalVector<Edge> boundaries;
	bool non_manifold = p_level_counts != nullptr && !p_level_counts->is_empty();
	for (uint32_t k = 0; k < order.size(); k++) {
		int64_t key = order[k];
		int count = *counts.getptr(key);
		if (count == 1) {
			boundaries.push_back(*edges.getptr(key));
		} else if (non_manifold) {
			const int *full = p_level_counts->getptr(key);
			if (full != nullptr && count < *full) {
				boundaries.push_back(*edges.getptr(key));
			}
		}
	}
	return boundaries;
}

Vector3 GodotiteDagBuilder::enclosing_sphere_center(const LocalVector<Triangle> &p_triangles) const {
	if (p_triangles.size() == 0) {
		return Vector3();
	}
	Vector3 seed = mesh->positions[p_triangles[0].i0];
	Vector3 far_a = farthest_from(seed, p_triangles);
	Vector3 far_b = farthest_from(far_a, p_triangles);
	Vector3 center = (far_a + far_b) * 0.5f;
	// The radius accumulates in DOUBLE while the centre stays a float32 Vector3. Accumulating
	// the radius in float32 instead drifts the centre by ~6e-5 over a few hundred expansions:
	// small, but bounds decide the cut.
	double radius = far_a.distance_to(far_b) * 0.5;
	for (uint32_t t = 0; t < p_triangles.size(); t++) {
		const Triangle &tri = p_triangles[t];
		expand(center, radius, mesh->positions[tri.i0]);
		expand(center, radius, mesh->positions[tri.i1]);
		expand(center, radius, mesh->positions[tri.i2]);
	}
	return center;
}

void GodotiteDagBuilder::expand(Vector3 &r_center, double &r_radius, const Vector3 &p_position) {
	Vector3 offset = p_position - r_center;
	double distance = offset.length();
	if (distance <= r_radius) {
		return;
	}
	// Keep the far side of the sphere fixed, so the growth is minimal.
	double growth = (distance - r_radius) * 0.5;
	r_radius += growth;
	r_center += offset / (float)distance * (float)growth;
}

Vector3 GodotiteDagBuilder::farthest_from(const Vector3 &p_point, const LocalVector<Triangle> &p_triangles) const {
	Vector3 best = p_point;
	float best_distance = -1.0f;
	for (uint32_t t = 0; t < p_triangles.size(); t++) {
		const Triangle &tri = p_triangles[t];
		consider(p_point, mesh->positions[tri.i0], best, best_distance);
		consider(p_point, mesh->positions[tri.i1], best, best_distance);
		consider(p_point, mesh->positions[tri.i2], best, best_distance);
	}
	return best;
}

void GodotiteDagBuilder::consider(const Vector3 &p_point, const Vector3 &p_candidate, Vector3 &r_best,
		float &r_best_distance) {
	float distance = p_point.distance_squared_to(p_candidate);
	if (distance > r_best_distance) {
		r_best_distance = distance;
		r_best = p_candidate;
	}
}

Vector2 GodotiteDagBuilder::measure_shell(const Vector3 &p_center, const LocalVector<Triangle> &p_triangles) const {
	float outer = 0.0f;
	float inner = std::numeric_limits<float>::infinity();
	for (uint32_t t = 0; t < p_triangles.size(); t++) {
		const Triangle &tri = p_triangles[t];
		Vector3 a = mesh->positions[tri.i0];
		Vector3 b = mesh->positions[tri.i1];
		Vector3 c = mesh->positions[tri.i2];
		outer = MAX(outer, MAX(p_center.distance_to(a), MAX(p_center.distance_to(b), p_center.distance_to(c))));
		inner = MIN(inner, point_triangle_distance(p_center, a, b, c));
	}
	return Vector2(outer, std::isinf(inner) ? 0.0f : inner);
}

float GodotiteDagBuilder::point_triangle_distance(const Vector3 &p_point, const Vector3 &p_a, const Vector3 &p_b,
		const Vector3 &p_c) {
	Vector3 ab = p_b - p_a;
	Vector3 ac = p_c - p_a;
	Vector3 ap = p_point - p_a;
	// The dot products come out of float32 vector maths, but every combination of them is done
	// in DOUBLE. vc = d1*d4 - d3*d2 is a difference of near-equal products, and when the sphere
	// centre lies almost on the surface (exactly the case an inner radius measures) the
	// cancellation in float32 swamps the result.
	double d1 = ab.dot(ap);
	double d2 = ac.dot(ap);
	if (d1 <= 0.0 && d2 <= 0.0) {
		return ap.length();
	}
	Vector3 bp = p_point - p_b;
	double d3 = ab.dot(bp);
	double d4 = ac.dot(bp);
	if (d3 >= 0.0 && d4 <= d3) {
		return bp.length();
	}
	Vector3 cp = p_point - p_c;
	double d5 = ab.dot(cp);
	double d6 = ac.dot(cp);
	if (d6 >= 0.0 && d5 <= d6) {
		return cp.length();
	}
	double vc = d1 * d4 - d3 * d2;
	if (vc <= 0.0 && d1 >= 0.0 && d3 <= 0.0) {
		double t = is_equal_approx(d1, d3) ? 0.0 : d1 / (d1 - d3);
		return (p_point - (p_a + ab * (float)t)).length();
	}
	double vb = d5 * d2 - d1 * d6;
	if (vb <= 0.0 && d2 >= 0.0 && d6 <= 0.0) {
		double t = is_equal_approx(d2, d6) ? 0.0 : d2 / (d2 - d6);
		return (p_point - (p_a + ac * (float)t)).length();
	}
	double va = d3 * d6 - d5 * d4;
	if (va <= 0.0 && d4 - d3 >= 0.0 && d5 - d6 >= 0.0) {
		double denominator = (d4 - d3) + (d5 - d6);
		double w = is_zero_approx(denominator) ? 0.0 : (d4 - d3) / denominator;
		return (p_point - (p_b + (p_c - p_b) * (float)w)).length();
	}
	double denom = va + vb + vc;
	if (is_zero_approx(denom)) {
		return ap.length();
	}
	return (p_point - (p_a + ab * (float)(vb / denom) + ac * (float)(vc / denom))).length();
}

bool GodotiteDagBuilder::is_equal_approx(double p_a, double p_b) {
	if (p_a == p_b) {
		return true;
	}
	double tolerance = MAX(1e-5 * std::abs(p_a), 1e-5);
	return std::abs(p_a - p_b) < tolerance;
}

bool GodotiteDagBuilder::is_zero_approx(double p_value) {
	return std::abs(p_value) < 1e-5;
}

bool GodotiteDagBuilder::is_equal_approx(float p_a, float p_b) {
	if (p_a == p_b) {
		return true;
	}
	float tolerance = MAX(1e-5f * std::abs(p_a), 1e-5f);
	return std::abs(p_a - p_b) < tolerance;
}

bool GodotiteDagBuilder::is_zero_approx(float p_value) {
	return std::abs(p_value) < 1e-5f;
}

GodotiteDagBuilder::Sphere GodotiteDagBuilder::merge_spheres(const Vector3 &p_center_a, double p_radius_a,
		const Vector3 &p_center_b, double p_radius_b) {
	Vector3 offset = p_center_b - p_center_a;
	// Scalars in double, the vector in float32: the same split as the Ritter sphere above, for
	// the same reason.
	double distance = offset.length();
	Sphere result;
	if (distance + p_radius_b <= p_radius_a) {
		result.center = p_center_a;
		result.radius = (float)p_radius_a;
		return result;
	}
	if (distance + p_radius_a <= p_radius_b) {
		result.center = p_center_b;
		result.radius = (float)p_radius_b;
		return result;
	}
	double radius = (distance + p_radius_a + p_radius_b) * 0.5;
	Vector3 center = p_center_a;
	if (distance > 0.0) {
		center = p_center_a + offset / (float)distance * (float)(radius - p_radius_a);
	}
	result.center = center;
	result.radius = (float)radius;
	return result;
}

AABB GodotiteDagBuilder::aabb_from_triangles(const LocalVector<Triangle> &p_triangles) const {
	float inf = std::numeric_limits<float>::infinity();
	Vector3 min_v(inf, inf, inf);
	Vector3 max_v(-inf, -inf, -inf);
	for (uint32_t t = 0; t < p_triangles.size(); t++) {
		const Triangle &tri = p_triangles[t];
		const int vis[3] = { tri.i0, tri.i1, tri.i2 };
		for (int k = 0; k < 3; k++) {
			const Vector3 &v = mesh->positions[vis[k]];
			min_v = Vector3(MIN(min_v.x, v.x), MIN(min_v.y, v.y), MIN(min_v.z, v.z));
			max_v = Vector3(MAX(max_v.x, v.x), MAX(max_v.y, v.y), MAX(max_v.z, v.z));
		}
	}
	return AABB(min_v, max_v - min_v);
}

// --- cluster construction ---

GodotiteDagBuilder::Cluster *GodotiteDagBuilder::make_cluster(LocalVector<Triangle> p_triangles, int p_level,
		LocalVector<Cluster *> p_children, double p_error_fraction) {
	Cluster *cluster = memnew(Cluster);
	{
		MutexLock lock(arena_mutex);
		arena.push_back(cluster);
	}
	cluster->boundary_edges = compute_boundary_edges(p_triangles, &mesh->non_manifold_edges);
	cluster->triangle_count = (int)p_triangles.size();
	cluster->level = p_level;
	cluster->children = std::move(p_children);
	// Bounds BEFORE the mesh: baking the debug channels needs them, and computing them after
	// meant the mesh could not carry anything derived from the cluster's own size.
	cluster->lod_center = enclosing_sphere_center(p_triangles);
	Vector2 shell = measure_shell(cluster->lod_center, p_triangles);
	cluster->lod_radius = shell.x;
	cluster->lod_inner_radius = shell.y;
	cluster->debug_error_fraction = p_error_fraction;
	cluster->prepared = prepare_surfaces(p_triangles);
	cluster->has_prepared = true;
	cluster->triangles = std::move(p_triangles);
	return cluster;
}

uint8_t GodotiteDagBuilder::unorm8(float p_value) {
	return (uint8_t)CLAMP((int)std::nearbyintf(p_value * 255.0f), 0, 255);
}

void GodotiteDagBuilder::bake(Cluster *p_cluster) {
	if (!p_cluster->has_prepared) {
		p_cluster->prepared = prepare_surfaces(p_cluster->triangles);
		p_cluster->has_prepared = true;
	}
	const LocalVector<PreparedSurface> &prepared = p_cluster->prepared;

	// Everything the debug views need, baked per corner into a free custom channel, RGBA8
	// (GodotiteMesh::debug_channel), which export strips again.
	//
	// The tint used to be an `instance uniform`, which draws from one fixed-size buffer (roughly
	// 4096 instances), so visualising a large DAG either failed or forced the cluster size up to
	// suit the debug view rather than the geometry. A vertex channel has no such budget, and since
	// all four values are known at bake time the shader can switch between views without a
	// rebuild. It used to be the colour channel, which overwrote the source's own colours.
	//
	//   R  material tag        G  cluster hue        B  level        A  error / diameter
	//
	// The hue is golden-angle stepped so consecutive clusters land far apart on the wheel;
	// quantising it to 8 bits still leaves 256 distinguishable neighbours.
	float hue = (float)Math::fposmod(cluster_ordinal * 0.6180339887498949, 1.0);
	cluster_ordinal++;
	float level_channel = CLAMP(p_cluster->level / 255.0f, 0.0f, 1.0f);
	float error_channel = (float)CLAMP(p_cluster->debug_error_fraction, 0.0, 1.0);
	int debug_ch = debug_channel_value;

	Ref<ArrayMesh> array_mesh;
	array_mesh.instantiate();
	LocalVector<int> materials;
	for (uint32_t s = 0; s < prepared.size(); s++) {
		const PreparedSurface &surface = prepared[s];
		materials.push_back(surface.material);
		Array arrays;
		arrays.resize(Mesh::ARRAY_MAX);
		arrays[Mesh::ARRAY_VERTEX] = surface.positions;
		arrays[Mesh::ARRAY_NORMAL] = surface.normals;
		if (!surface.uvs.is_empty()) {
			arrays[Mesh::ARRAY_TEX_UV] = surface.uvs;
		}
		if (!surface.tangents.is_empty()) {
			arrays[Mesh::ARRAY_TANGENT] = surface.tangents;
		}
		uint64_t format = 0;
		for (int c = 0; c < GodotiteMesh::CHANNEL_COUNT; c++) {
			const PackedFloat32Array &values = surface.custom[c];
			if (values.is_empty()) {
				continue;
			}
			int custom = custom_format[c];
			if (c == GodotiteMesh::COLOR_CHANNEL) {
				PackedColorArray colors;
				colors.resize(values.size() / 4);
				for (int i = 0; i < colors.size(); i++) {
					colors.write[i] = Color(values[i * 4], values[i * 4 + 1], values[i * 4 + 2], values[i * 4 + 3]);
				}
				arrays[Mesh::ARRAY_COLOR] = colors;
				continue;
			}
			if (custom == GodotiteMesh::CUSTOM_RGBA8_UNORM) {
				PackedByteArray bytes;
				bytes.resize(values.size());
				for (int i = 0; i < values.size(); i++) {
					bytes.write[i] = (uint8_t)CLAMP((int)std::nearbyintf(values[i] * 255.0f), 0, 255);
				}
				arrays[Mesh::ARRAY_CUSTOM0 + c] = bytes;
			} else {
				arrays[Mesh::ARRAY_CUSTOM0 + c] = values;
			}
			format |= (uint64_t)custom << (GodotiteMesh::CUSTOM_SHIFT + c * GodotiteMesh::CUSTOM_BITS);
		}
		if (debug_ch >= 0) {
			PackedByteArray debug;
			debug.resize(surface.positions.size() * 4);
			uint8_t r = unorm8(surface.material / 15.0f), g = unorm8(hue), b = unorm8(level_channel),
					a = unorm8(error_channel);
			uint8_t *w = debug.ptrw();
			for (int i = 0; i < debug.size(); i += 4) {
				w[i] = r;
				w[i + 1] = g;
				w[i + 2] = b;
				w[i + 3] = a;
			}
			// RGBA8 unorm is format 0, so no format bits are needed.
			arrays[Mesh::ARRAY_CUSTOM0 + debug_ch] = debug;
		}
		arrays[Mesh::ARRAY_INDEX] = surface.indices;
		array_mesh->add_surface_from_arrays(Mesh::PRIMITIVE_TRIANGLES, arrays, TypedArray<Array>(), Dictionary(), format);
	}
	p_cluster->mesh = array_mesh;
	p_cluster->surface_materials = std::move(materials);
	p_cluster->prepared.reset();
	p_cluster->has_prepared = false;
}

int64_t GodotiteDagBuilder::custom_hash(int p_corner) const {
	uint64_t hash = 14695981039346656037ULL;
	for (int c = 0; c < GodotiteMesh::CHANNEL_COUNT; c++) {
		const LocalVector<float> &values = mesh->corner_custom[c];
		if (values.size() == 0) {
			continue;
		}
		for (int k = 0; k < 4; k++) {
			hash ^= (uint64_t)(uint32_t)float_bits(values[p_corner * 4 + k]);
			hash *= 1099511628211ULL;
		}
	}
	return (int64_t)hash;
}

LocalVector<GodotiteDagBuilder::PreparedSurface> GodotiteDagBuilder::prepare_surfaces(
		const LocalVector<Triangle> &p_triangles) const {
	LocalVector<int> present;
	for (uint32_t t = 0; t < p_triangles.size(); t++) {
		int material = p_triangles[t].material;
		bool found = false;
		for (uint32_t k = 0; k < present.size(); k++) {
			if (present[k] == material) {
				found = true;
				break;
			}
		}
		if (!found) {
			present.push_back(material);
		}
	}
	std::sort(present.ptr(), present.ptr() + present.size());

	bool has_uvs = mesh->source_has_uvs;
	bool has_tangents = mesh->has_tangents;
	LocalVector<PreparedSurface> surfaces;
	LocalVector<Vector3> positions;
	LocalVector<Vector3> normals;
	LocalVector<Vector2> uvs;
	LocalVector<float> tangents;
	bool has_custom = mesh->has_custom();
	LocalVector<float> custom[GodotiteMesh::CHANNEL_COUNT];
	bool custom_present[GodotiteMesh::CHANNEL_COUNT];
	for (int c = 0; c < GodotiteMesh::CHANNEL_COUNT; c++) {
		custom_present[c] = mesh->corner_custom[c].size() > 0;
	}
	LocalVector<int> indices;
	HashMap<CornerKey, int> seen;
	const LocalVector<float> &ct = mesh->corner_tangents;

	auto add_corner = [&](int p_position, int p_corner) {
		Vector3 p = mesh->positions[p_position];
		Vector3 n = mesh->corner_normals[p_corner];
		Vector2 uv = has_uvs ? mesh->corner_uvs[p_corner] : Vector2();
		int t = p_corner * 4;
		CornerKey key;
		key.px = float_bits(p.x);
		key.py = float_bits(p.y);
		key.pz = float_bits(p.z);
		key.nx = float_bits(n.x);
		key.ny = float_bits(n.y);
		key.nz = float_bits(n.z);
		key.u = float_bits(uv.x);
		key.v = float_bits(uv.y);
		key.tx = has_tangents ? float_bits(ct[t]) : 0;
		key.ty = has_tangents ? float_bits(ct[t + 1]) : 0;
		key.tz = has_tangents ? float_bits(ct[t + 2]) : 0;
		key.tw = has_tangents ? float_bits(ct[t + 3]) : 0;
		key.custom = has_custom ? custom_hash(p_corner) : 0;
		const int *found = seen.getptr(key);
		int index;
		if (found == nullptr) {
			index = (int)positions.size();
			positions.push_back(p);
			normals.push_back(n);
			uvs.push_back(uv);
			for (int c = 0; c < GodotiteMesh::CHANNEL_COUNT; c++) {
				if (!custom_present[c]) {
					continue;
				}
				const LocalVector<float> &values = mesh->corner_custom[c];
				for (int k = 0; k < 4; k++) {
					custom[c].push_back(values[p_corner * 4 + k]);
				}
			}
			if (has_tangents) {
				tangents.push_back(ct[t]);
				tangents.push_back(ct[t + 1]);
				tangents.push_back(ct[t + 2]);
				tangents.push_back(ct[t + 3]);
			}
			seen.insert(key, index);
		} else {
			index = *found;
		}
		indices.push_back(index);
	};

	for (uint32_t s = 0; s < present.size(); s++) {
		int material = present[s];
		positions.clear();
		normals.clear();
		uvs.clear();
		tangents.clear();
		for (int c = 0; c < GodotiteMesh::CHANNEL_COUNT; c++) {
			custom[c].clear();
		}
		indices.clear();
		seen.clear();
		for (uint32_t t = 0; t < p_triangles.size(); t++) {
			const Triangle &tri = p_triangles[t];
			if (tri.material != material) {
				continue;
			}
			add_corner(tri.i0, tri.c0);
			add_corner(tri.i1, tri.c1);
			add_corner(tri.i2, tri.c2);
		}
		PreparedSurface surface;
		surface.material = material;
		surface.positions = to_packed<Vector3, PackedVector3Array>(positions);
		surface.normals = to_packed<Vector3, PackedVector3Array>(normals);
		if (has_uvs) {
			surface.uvs = to_packed<Vector2, PackedVector2Array>(uvs);
		}
		if (has_tangents) {
			surface.tangents = to_packed<float, PackedFloat32Array>(tangents);
		}
		for (int c = 0; c < GodotiteMesh::CHANNEL_COUNT; c++) {
			if (custom_present[c]) {
				surface.custom[c] = to_packed<float, PackedFloat32Array>(custom[c]);
			}
		}
		surface.indices = to_packed<int, PackedInt32Array>(indices);
		surfaces.push_back(std::move(surface));
	}
	return surfaces;
}

// --- grouping ---

LocalVector<HashMap<int, int>> GodotiteDagBuilder::build_cluster_adjacency(const LocalVector<Cluster *> &p_clusters) {
	GodotiteMesh::EdgeKeyMap<LocalVector<int>> edge_to_clusters;
	LocalVector<int64_t> key_order;
	for (uint32_t i = 0; i < p_clusters.size(); i++) {
		const LocalVector<Edge> &boundary = p_clusters[i]->boundary_edges;
		for (uint32_t e = 0; e < boundary.size(); e++) {
			int64_t key = boundary[e].key;
			LocalVector<int> *sharing = edge_to_clusters.getptr(key);
			if (sharing == nullptr) {
				sharing = &edge_to_clusters.insert(key, LocalVector<int>())->value;
				key_order.push_back(key);
			}
			sharing->push_back((int)i);
		}
	}

	LocalVector<HashMap<int, int>> neighbours;
	neighbours.resize(p_clusters.size());
	for (uint32_t k = 0; k < key_order.size(); k++) {
		const LocalVector<int> &sharing = *edge_to_clusters.getptr(key_order[k]);
		if (sharing.size() < 2) {
			continue;
		}
		for (uint32_t ia = 0; ia < sharing.size(); ia++) {
			int a = sharing[ia];
			for (uint32_t ib = 0; ib < sharing.size(); ib++) {
				int b = sharing[ib];
				if (a == b) {
					continue;
				}
				int *count = neighbours[a].getptr(b);
				if (count != nullptr) {
					(*count)++;
				} else {
					neighbours[a].insert(b, 1);
				}
			}
		}
	}
	return neighbours;
}

LocalVector<LocalVector<int>> GodotiteDagBuilder::group_clusters(const LocalVector<Cluster *> &p_clusters,
		const LocalVector<HashMap<int, int>> &p_neighbours) {
	LocalVector<HashSet<int>> cluster_materials;
	LocalVector<LocalVector<int>> material_order;
	cluster_materials.resize(p_clusters.size());
	material_order.resize(p_clusters.size());
	for (uint32_t c = 0; c < p_clusters.size(); c++) {
		const LocalVector<Triangle> &triangles = p_clusters[c]->triangles;
		HashSet<int> &present = cluster_materials[c];
		LocalVector<int> &order = material_order[c];
		for (uint32_t t = 0; t < triangles.size(); t++) {
			int material = triangles[t].material;
			if (!present.has(material)) {
				present.insert(material);
				order.push_back(material);
			}
		}
	}

	LocalVector<bool> used;
	used.resize_initialized(p_clusters.size());
	LocalVector<LocalVector<int>> groups;
	for (uint32_t i = 0; i < p_clusters.size(); i++) {
		if (used[i]) {
			continue;
		}
		LocalVector<int> group;
		group.push_back((int)i);
		used[i] = true;
		HashSet<int> group_materials;
		for (const int &m : cluster_materials[i]) {
			group_materials.insert(m);
		}

		while ((int)group.size() < cluster_group_size) {
			int best = -1;
			double best_score = 0.0;
			for (uint32_t gi = 0; gi < group.size(); gi++) {
				int member = group[gi];
				for (const KeyValue<int, int> &entry : p_neighbours[member]) {
					int neighbour = entry.key;
					if (used[neighbour]) {
						continue;
					}
					// Shared boundary edges remain the objective; a neighbour bringing a new
					// material is discounted, so it needs proportionally more shared edges to
					// win. The re-split scatters a new material across both halves, so this
					// compounds up the DAG.
					double score = entry.value;
					bool brings_new = false;
					const LocalVector<int> &order = material_order[neighbour];
					for (uint32_t m = 0; m < order.size(); m++) {
						if (!group_materials.has(order[m])) {
							brings_new = true;
							break;
						}
					}
					if (brings_new) {
						score *= 1.0 - CLAMP(material_split_penalty * 4.0, 0.0, 0.9);
					}
					if (score > best_score) {
						best_score = score;
						best = neighbour;
					}
				}
			}
			if (best == -1 && bridging_active) {
				best = nearest_unused_cluster(p_clusters, group, used);
			}
			if (best == -1) {
				break;
			}
			group.push_back(best);
			used[best] = true;
			const LocalVector<int> &best_order = material_order[best];
			for (uint32_t m = 0; m < best_order.size(); m++) {
				group_materials.insert(best_order[m]);
			}
		}
		groups.push_back(std::move(group));
	}
	return groups;
}

int GodotiteDagBuilder::nearest_unused_cluster(const LocalVector<Cluster *> &p_clusters, const LocalVector<int> &p_group,
		const LocalVector<bool> &p_used) const {
	int best = -1;
	double best_distance = std::numeric_limits<double>::infinity();
	for (uint32_t candidate = 0; candidate < p_clusters.size(); candidate++) {
		if (p_used[candidate]) {
			continue;
		}
		for (uint32_t gi = 0; gi < p_group.size(); gi++) {
			int member = p_group[gi];
			double distance = p_clusters[member]->lod_center.distance_squared_to(p_clusters[candidate]->lod_center);
			if (distance >= best_distance) {
				continue;
			}
			double reach = bridge_jump_radius * 2.0 *
					((double)p_clusters[member]->lod_radius + p_clusters[candidate]->lod_radius);
			if (distance > reach * reach) {
				continue;
			}
			best_distance = distance;
			best = (int)candidate;
		}
	}
	return best;
}

// --- merge and split ---

LocalVector<GodotiteDagBuilder::Triangle> GodotiteDagBuilder::merge_triangles(const LocalVector<Cluster *> &p_children) {
	uint32_t count = 0;
	for (uint32_t c = 0; c < p_children.size(); c++) {
		count += p_children[c]->triangles.size();
	}
	LocalVector<Triangle> merged;
	merged.reserve(count);
	for (uint32_t c = 0; c < p_children.size(); c++) {
		const LocalVector<Triangle> &t = p_children[c]->triangles;
		for (uint32_t i = 0; i < t.size(); i++) {
			merged.push_back(t[i]);
		}
	}
	return merged;
}

LocalVector<LocalVector<GodotiteDagBuilder::Triangle>> GodotiteDagBuilder::split_triangles(
		const LocalVector<Triangle> &p_triangles, int p_count) const {
	LocalVector<LocalVector<Triangle>> parts;
	if (p_count <= 1 || (int)p_triangles.size() < p_count) {
		LocalVector<Triangle> whole(p_triangles);
		parts.push_back(std::move(whole));
		return parts;
	}

	AABB aabb = aabb_from_triangles(p_triangles);
	int axis = 0;
	if (aabb.size.y >= aabb.size.x && aabb.size.y >= aabb.size.z) {
		axis = 1;
	} else if (aabb.size.z >= aabb.size.x && aabb.size.z >= aabb.size.y) {
		axis = 2;
	}

	struct Keyed {
		float value;
		int position;
	};
	LocalVector<Keyed> keyed;
	keyed.reserve(p_triangles.size());
	for (uint32_t k = 0; k < p_triangles.size(); k++) {
		const Triangle &tri = p_triangles[k];
		Vector3 centroid = (mesh->positions[tri.i0] + mesh->positions[tri.i1] + mesh->positions[tri.i2]) / 3.0f;
		keyed.push_back({ centroid[axis], (int)k });
	}
	std::sort(keyed.ptr(), keyed.ptr() + keyed.size(), [](const Keyed &a, const Keyed &b) {
		if (a.value < b.value) {
			return true;
		}
		if (a.value > b.value) {
			return false;
		}
		return a.position < b.position;
	});

	for (int part_index = 0; part_index < p_count; part_index++) {
		int from = (int)((int64_t)part_index * keyed.size() / p_count);
		int to = (int)((int64_t)(part_index + 1) * keyed.size() / p_count);
		LocalVector<Triangle> part;
		part.reserve(MAX(to - from, 0));
		for (int k = from; k < to; k++) {
			part.push_back(p_triangles[keyed[k].position]);
		}
		parts.push_back(std::move(part));
	}
	return parts;
}

// --- dropping ---

double GodotiteDagBuilder::drop_small(const LocalVector<Triangle> &p_triangles, double p_max_radius,
		const LocalVector<Edge> &p_locked_edges, LocalVector<Triangle> &r_survivors) const {
	LocalVector<int> labels = label_local_components(p_triangles);

	HashSet<int> interface_vertices;
	for (uint32_t e = 0; e < p_locked_edges.size(); e++) {
		const Edge &locked = p_locked_edges[e];
		if (!mesh->mesh_boundary_edges.has(locked.key)) {
			interface_vertices.insert(locked.i0);
			interface_vertices.insert(locked.i1);
		}
	}
	// A piece touching a position a neighbouring cell shares continues in that cell.
	if (mesh->pinned.size() > 0) {
		for (uint32_t t = 0; t < p_triangles.size(); t++) {
			const Triangle &tri = p_triangles[t];
			if (mesh->pinned[tri.i0]) {
				interface_vertices.insert(tri.i0);
			}
			if (mesh->pinned[tri.i1]) {
				interface_vertices.insert(tri.i1);
			}
			if (mesh->pinned[tri.i2]) {
				interface_vertices.insert(tri.i2);
			}
		}
	}

	HashSet<int> escapes;
	for (uint32_t t = 0; t < p_triangles.size(); t++) {
		const Triangle &tri = p_triangles[t];
		if (interface_vertices.has(tri.i0) || interface_vertices.has(tri.i1) || interface_vertices.has(tri.i2)) {
			escapes.insert(labels[t]);
		}
	}

	LocalVector<int> present;
	HashSet<int> seen;
	for (uint32_t i = 0; i < labels.size(); i++) {
		int label = labels[i];
		if (!seen.has(label)) {
			seen.insert(label);
			present.push_back(label);
		}
	}

	LocalVector<double> radii = component_radii(p_triangles, labels, (int)present.size());
	HashSet<int> droppable;
	double largest_radius = -1.0;
	int largest_component = -1;
	for (uint32_t i = 0; i < present.size(); i++) {
		int component = present[i];
		double radius = radii[component];
		if (radius > largest_radius) {
			largest_radius = radius;
			largest_component = component;
		}
		if (escapes.has(component)) {
			continue;
		}
		if (radius <= p_max_radius) {
			droppable.insert(component);
		}
	}

	if (droppable.size() == 0) {
		return 0.0;
	}
	// Keep something rather than emit an empty group: its children would have no parent to fold
	// into, and the DAG needs that edge to exist.
	if (droppable.size() == present.size()) {
		droppable.erase(largest_component);
		if (droppable.size() == 0) {
			return 0.0;
		}
	}

	LocalVector<Triangle> kept;
	double worst = 0.0;
	for (const int &component : droppable) {
		worst = MAX(worst, radii[component]);
	}
	for (uint32_t t = 0; t < p_triangles.size(); t++) {
		if (!droppable.has(labels[t])) {
			kept.push_back(p_triangles[t]);
		}
	}
	r_survivors = std::move(kept);
	return worst;
}

LocalVector<int> GodotiteDagBuilder::label_local_components(const LocalVector<Triangle> &p_triangles) {
	// Union-find over triangles, joined wherever two share an edge. The labels come out identical
	// to a flood fill's: it seeded components in ascending triangle order, so each component's
	// label is its rank by lowest triangle index, which is exactly what numbering roots in
	// first-seen order below produces.
	LocalVector<int> parent;
	parent.resize(p_triangles.size());
	for (uint32_t t = 0; t < parent.size(); t++) {
		parent[t] = (int)t;
	}
	GodotiteMesh::EdgeKeyMap<int> first_on_edge;
	first_on_edge.reserve(p_triangles.size() * 2);
	for (uint32_t t = 0; t < p_triangles.size(); t++) {
		const Triangle &tri = p_triangles[t];
		join_on_edge(first_on_edge, parent, edge_key(tri.i0, tri.i1), (int)t);
		join_on_edge(first_on_edge, parent, edge_key(tri.i1, tri.i2), (int)t);
		join_on_edge(first_on_edge, parent, edge_key(tri.i2, tri.i0), (int)t);
	}

	LocalVector<int> labels;
	labels.resize(p_triangles.size());
	LocalVector<int> label_of_root;
	label_of_root.resize(p_triangles.size());
	for (uint32_t i = 0; i < label_of_root.size(); i++) {
		label_of_root[i] = -1;
	}
	int next = 0;
	for (uint32_t t = 0; t < p_triangles.size(); t++) {
		int root = find(parent, (int)t);
		if (label_of_root[root] == -1) {
			label_of_root[root] = next++;
		}
		labels[t] = label_of_root[root];
	}
	return labels;
}

void GodotiteDagBuilder::join_on_edge(GodotiteMesh::EdgeKeyMap<int> &r_first_on_edge, LocalVector<int> &r_parent,
		int64_t p_key, int p_triangle) {
	const int *first = r_first_on_edge.getptr(p_key);
	if (first == nullptr) {
		r_first_on_edge.insert(p_key, p_triangle);
		return;
	}
	int a = find(r_parent, *first);
	int b = find(r_parent, p_triangle);
	if (a != b) {
		r_parent[b] = a;
	}
}

int GodotiteDagBuilder::find(LocalVector<int> &r_parent, int p_t) {
	while (r_parent[p_t] != p_t) {
		r_parent[p_t] = r_parent[r_parent[p_t]];
		p_t = r_parent[p_t];
	}
	return p_t;
}

LocalVector<double> GodotiteDagBuilder::component_radii(const LocalVector<Triangle> &p_triangles,
		const LocalVector<int> &p_labels, int p_component_count) const {
	LocalVector<Vector3> centroids;
	centroids.resize_initialized(p_component_count);
	LocalVector<int> counts;
	counts.resize_initialized(p_component_count);
	for (uint32_t t = 0; t < p_triangles.size(); t++) {
		const Triangle &tri = p_triangles[t];
		centroids[p_labels[t]] += (mesh->positions[tri.i0] + mesh->positions[tri.i1] + mesh->positions[tri.i2]) / 3.0f;
		counts[p_labels[t]]++;
	}
	for (int c = 0; c < p_component_count; c++) {
		if (counts[c] > 0) {
			centroids[c] /= (float)counts[c];
		}
	}
	LocalVector<double> radii;
	radii.resize_initialized(p_component_count);
	for (uint32_t t = 0; t < p_triangles.size(); t++) {
		const Triangle &tri = p_triangles[t];
		Vector3 centroid = centroids[p_labels[t]];
		double radius = radii[p_labels[t]];
		radius = MAX(radius, (double)centroid.distance_to(mesh->positions[tri.i0]));
		radius = MAX(radius, (double)centroid.distance_to(mesh->positions[tri.i1]));
		radius = MAX(radius, (double)centroid.distance_to(mesh->positions[tri.i2]));
		radii[p_labels[t]] = radius;
	}
	return radii;
}

// --- the build ---

int GodotiteDagBuilder::split_count_for(int p_triangle_count, int p_group_size) const {
	int target = MAX(min_cluster_triangles, 1);
	int parts = MAX(1, (int)std::round((double)p_triangle_count / target));
	return MIN(parts, MAX(1, p_group_size - 1));
}

void GodotiteDagBuilder::recompute_mesh_boundary_edges(const LocalVector<Cluster *> &p_clusters) {
	// A boundary edge is a run of one in the half-edge grouping, a non-manifold edge a run of three
	// or more. Both are only ever queried, never iterated, so the order they are filled in cannot
	// reach the output.
	LocalVector<int> triangle_offset;
	triangle_offset.resize_initialized(p_clusters.size() + 1);
	for (uint32_t c = 0; c < p_clusters.size(); c++) {
		triangle_offset[c + 1] = triangle_offset[c] + (int)p_clusters[c]->triangles.size();
	}
	int half_edges = triangle_offset[p_clusters.size()] * 3;
	LocalVector<int> lower;
	LocalVector<int> upper;
	lower.resize_initialized(half_edges);
	upper.resize_initialized(half_edges);
	godotite::parallel_for((int64_t)p_clusters.size(), [&](int64_t c) {
		const LocalVector<Triangle> &triangles = p_clusters[c]->triangles;
		for (uint32_t t = 0; t < triangles.size(); t++) {
			const Triangle &tri = triangles[t];
			GodotiteMesh::set_half_edges(tri.i0, tri.i1, tri.i2, (triangle_offset[c] + (int)t) * 3, lower.ptr(),
					upper.ptr());
		}
	});
	int position_count = (int)mesh->positions.size();
	LocalVector<int> group_start;
	LocalVector<int64_t> sorted = GodotiteMesh::group_half_edges(position_count, lower, upper, group_start);

	GodotiteMesh::EdgeKeySet boundary;
	GodotiteMesh::EdgeKeyMap<int> non_manifold;
	for (int v = 0; v < position_count; v++) {
		int end = group_start[v + 1];
		for (int a = group_start[v]; a < end;) {
			int b = a + 1;
			while (b < end && (sorted[b] >> 32) == (sorted[a] >> 32)) {
				b++;
			}
			if (b - a == 1) {
				boundary.insert(edge_key(v, (int)(sorted[a] >> 32)));
			} else if (b - a >= 3) {
				non_manifold.insert(edge_key(v, (int)(sorted[a] >> 32)), b - a);
			}
			a = b;
		}
	}
	mesh->mesh_boundary_edges = std::move(boundary);
	mesh->non_manifold_edges = std::move(non_manifold);
}

GodotiteDagBuilder::GroupResult GodotiteDagBuilder::build_group(const LocalVector<int> &p_group,
		const LocalVector<Cluster *> &p_clusters) {
	GroupResult result;
	int level = 0;
	for (uint32_t i = 0; i < p_group.size(); i++) {
		Cluster *child = p_clusters[p_group[i]];
		result.children.push_back(child);
		level = MAX(level, child->level + 1);
	}
	LocalVector<Triangle> merged = merge_triangles(result.children);

	// Locked edges are the boundary of the merged set, so seams between the group's own
	// clusters are interior here and simplify freely.
	LocalVector<Edge> locked_edges = compute_boundary_edges(merged, &mesh->non_manifold_edges);

	double dropped_radius = 0.0;
	if (drop_small_components && drop_component_fraction > 0.0) {
		// Relative to the group's own extent, so "small" scales with the thing being simplified
		// rather than with the model.
		double extent = measure_shell(enclosing_sphere_center(merged), merged).x;
		LocalVector<Triangle> survivors;
		dropped_radius = drop_small(merged, extent * drop_component_fraction, locked_edges, survivors);
		if (dropped_radius > 0.0) {
			merged = std::move(survivors);
			locked_edges = compute_boundary_edges(merged, &mesh->non_manifold_edges);
		}
	}

	GodotiteSimplifier simplifier(mesh);
	simplifier.coarsen_seam_curves = coarsen_seam_curves;
	simplifier.coarsen_mesh_boundaries = coarsen_mesh_boundaries;
	simplifier.uv_density_limit = uv_density_limit;
	GodotiteSimplifier::Result simplified;
	simplifier.simplify(merged, locked_edges, (int)(merged.size() * 0.5), simplified);
	result.rejects = simplified.rejects;

	result.error = simplified.max_error;
	// Start from a tight sphere around the group's OWN geometry rather than from a child's.
	// The parent spans the same region as its children, so this usually already contains them
	// and no expansion happens, which is what stops slack compounding level by level.
	result.center = enclosing_sphere_center(simplified.triangles);
	result.radius = measure_shell(result.center, simplified.triangles).x;
	// Clamp the quadric term first, then charge for what was dropped. The other order lets the
	// clamp deflate a legitimate dropped-geometry error back down to the cluster's own size.
	result.error = MIN(result.error, result.radius * 2.0);
	result.error = MAX(result.error, dropped_radius);
	for (uint32_t i = 0; i < result.children.size(); i++) {
		const Cluster *child = result.children[i];
		result.error = MAX(result.error, child->error);
		Sphere sphere = merge_spheres(result.center, result.radius, child->lod_center, child->lod_radius);
		result.center = sphere.center;
		result.radius = sphere.radius;
	}

	// The parent's shell must CONTAIN every child's shell, which is what keeps projected error
	// monotonic. Both terms folded in here can only shrink the inner radius, and shrinking is
	// the safe direction: it can only make the estimated distance smaller, hence projected error
	// larger, hence more refinement. Never a hole.
	result.inner_radius = measure_shell(result.center, simplified.triangles).y;
	for (uint32_t i = 0; i < result.children.size(); i++) {
		const Cluster *child = result.children[i];
		double offset = result.center.distance_to(child->lod_center);
		result.inner_radius = MIN(result.inner_radius, MAX(child->lod_inner_radius - offset, 0.0));
	}

	LocalVector<LocalVector<Triangle>> parts = split_triangles(simplified.triangles,
			split_count_for((int)simplified.triangles.size(), (int)p_group.size()));
	for (uint32_t p = 0; p < parts.size(); p++) {
		if (parts[p].size() == 0) {
			continue;
		}
		// Error relative to the cluster's own diameter: scale-free, and already bounded by the
		// clamp that caps error at twice the radius.
		double error_fraction = result.radius > 0.0 ? CLAMP(result.error / (2.0 * result.radius), 0.0, 1.0) : 0.0;
		LocalVector<Cluster *> children_copy(result.children);
		Cluster *part_cluster = make_cluster(std::move(parts[p]), level, std::move(children_copy), error_fraction);
		part_cluster->error = result.error;
		part_cluster->lod_center = result.center;
		part_cluster->lod_radius = result.radius;
		part_cluster->lod_inner_radius = result.inner_radius;
		result.clusters.push_back(part_cluster);
	}
	return result;
}

bool GodotiteDagBuilder::log_rejects() {
	static const bool enabled = OS::get_singleton()->get_environment("GODOTITE_REJECTS") == "1";
	return enabled;
}

static String format_thousands(int p_value) {
	String digits = itos(p_value);
	String result;
	int len = digits.length();
	for (int i = 0; i < len; i++) {
		if (i > 0 && (len - i) % 3 == 0) {
			result += ",";
		}
		result += digits.substr(i, 1);
	}
	return result;
}

String GodotiteDagBuilder::reject_summary(const LocalVector<GroupResult> &p_results) {
	static const char *names[GodotiteSimplifier::COUNT] = { "seam", "bothborder", "deadvertex", "link", "fold",
		"needle", "stretch", "applied" };
	int totals[GodotiteSimplifier::COUNT] = {};
	for (uint32_t g = 0; g < p_results.size(); g++) {
		const LocalVector<int> &rejects = p_results[g].rejects;
		for (int r = 0; r < GodotiteSimplifier::COUNT && r < (int)rejects.size(); r++) {
			totals[r] += rejects[r];
		}
	}
	String summary;
	for (int r = 0; r < GodotiteSimplifier::COUNT; r++) {
		if (r > 0) {
			summary += ", ";
		}
		summary += String(names[r]) + " " + format_thousands(totals[r]);
	}
	return summary;
}

void GodotiteDagBuilder::build_cluster_dag(LocalVector<Cluster *> p_clusters) {
	LocalVector<Cluster *> clusters = std::move(p_clusters);
	int level_number = 0;
	while (clusters.size() > 1) {
		level_number++;
		uint64_t level_started = OS::get_singleton()->get_ticks_usec();
		// Reclassify the mesh boundary against the geometry ACTUALLY IN HAND. The set decides
		// whether a locked edge is a coarsenable outline or a cluster interface that must never
		// move, and it was computed once from the source, so an edge created BY coarsening was
		// absent from it, came back as an interface, and pinned both endpoints for the rest of
		// the build. On Sponza the outline froze at ~8,200 edges from level 3, 5,200 of them
		// these phantoms, and simplification plateaued with it.
		recompute_mesh_boundary_edges(clusters);
		LocalVector<HashMap<int, int>> neighbours = build_cluster_adjacency(clusters);
		LocalVector<LocalVector<int>> groups = group_clusters(clusters, neighbours);

		Array sizes;
		int triangles_in = 0;
		for (uint32_t c = 0; c < clusters.size(); c++) {
			triangles_in += (int)clusters[c]->triangles.size();
		}
		for (uint32_t g = 0; g < groups.size(); g++) {
			sizes.push_back((int)groups[g].size());
		}

		// Groups within a level are independent: each reads mesh state that is fixed for the
		// level (the mesh boundary was recomputed above, before any of them start) and writes
		// only its own result, simplifying its own copies of its children's triangles. So they
		// run in parallel, and everything that depends on ORDER happens afterwards on this
		// thread, walking the results in group order, which is what keeps the output identical
		// to a serial build.
		LocalVector<GroupResult> results;
		results.resize(groups.size());
		if (progress != nullptr) {
			progress->begin_step(level_label + "level " + itos(level_number) + ", groups simplified",
					(int)groups.size());
		}
		godotite::parallel_for_coarse((int64_t)groups.size(), [&](int64_t g) {
			results[g] = build_group(groups[g], clusters);
			if (progress != nullptr) {
				progress->advance();
			}
		});
		if (progress != nullptr) {
			progress->end_step();
		}

		LocalVector<Cluster *> new_clusters;
		for (uint32_t r = 0; r < results.size(); r++) {
			GroupResult &result = results[r];
			for (uint32_t p = 0; p < result.clusters.size(); p++) {
				queue_bake(result.clusters[p]);
			}
			for (uint32_t c = 0; c < result.children.size(); c++) {
				Cluster *child = result.children[c];
				child->parent_error = result.error;
				child->parent_center = result.center;
				child->parent_radius = result.radius;
				child->parent_inner_radius = result.inner_radius;
			}
			for (uint32_t p = 0; p < result.clusters.size(); p++) {
				new_clusters.push_back(result.clusters[p]);
			}
		}

		// Only reachable if grouping found no adjacency at all. Union everything into a single
		// root rather than looping forever; returning clusters[0] would hand back a "root"
		// covering only part of the mesh.
		int triangles_out = 0;
		for (uint32_t c = 0; c < new_clusters.size(); c++) {
			triangles_out += (int)new_clusters[c]->triangles.size();
		}
		Dictionary stats;
		stats["clusters_in"] = (int)clusters.size();
		stats["clusters_out"] = (int)new_clusters.size();
		stats["groups"] = (int)groups.size();
		stats["triangles_in"] = triangles_in;
		stats["triangles_out"] = triangles_out;
		stats["group_sizes"] = sizes;
		level_stats.push_back(stats);
		if (progress != nullptr) {
			if (log_rejects()) {
				progress->message(level_label + "level " + itos(level_number) + " collapses: " + reject_summary(results));
			}
			double seconds = double(OS::get_singleton()->get_ticks_usec() - level_started) / 1000000.0;
			progress->message(level_label + "level " + itos(level_number) + ": " + itos((int64_t)clusters.size()) +
					" -> " + itos((int64_t)new_clusters.size()) + " clusters, " + itos(triangles_in) + " -> " +
					itos(triangles_out) + " triangles, " + String::num(seconds, 1) + " s" + GodotiteBuildProgress::memory());
		}

		// A cell stops here, its clusters left for the merge to group across the cells.
		if (stop_at_triangles > 0 && (triangles_out <= stop_at_triangles || new_clusters.size() >= clusters.size())) {
			for (uint32_t c = 0; c < clusters.size(); c++) {
				clusters[c]->release();
			}
			clusters = std::move(new_clusters);
			collect_garbage();
			break;
		}

		if (new_clusters.size() >= clusters.size()) {
			LocalVector<Triangle> all_triangles;
			for (uint32_t c = 0; c < clusters.size(); c++) {
				const LocalVector<Triangle> &t = clusters[c]->triangles;
				for (uint32_t i = 0; i < t.size(); i++) {
					all_triangles.push_back(t[i]);
				}
			}
			int level = 0;
			for (uint32_t c = 0; c < clusters.size(); c++) {
				level = MAX(level, clusters[c]->level + 1);
			}
			LocalVector<Cluster *> root_children(clusters);
			Cluster *new_root = make_cluster(std::move(all_triangles), level, std::move(root_children));
			queue_bake(new_root);
			for (uint32_t c = 0; c < clusters.size(); c++) {
				const Cluster *cluster = clusters[c];
				new_root->error = MAX(new_root->error, cluster->error);
				Sphere sphere = merge_spheres(new_root->lod_center, new_root->lod_radius, cluster->lod_center,
						cluster->lod_radius);
				new_root->lod_center = sphere.center;
				new_root->lod_radius = sphere.radius;
			}
			for (uint32_t c = 0; c < clusters.size(); c++) {
				Cluster *cluster = clusters[c];
				double offset = new_root->lod_center.distance_to(cluster->lod_center);
				new_root->lod_inner_radius = MIN(new_root->lod_inner_radius, MAX(cluster->lod_inner_radius - offset, 0.0));
				cluster->parent_error = new_root->error;
				cluster->parent_center = new_root->lod_center;
				cluster->parent_radius = new_root->lod_radius;
				cluster->parent_inner_radius = new_root->lod_inner_radius;
			}
			clusters.clear();
			clusters.push_back(new_root);
			break;
		}
		for (uint32_t c = 0; c < clusters.size(); c++) {
			clusters[c]->release();
		}
		clusters = std::move(new_clusters);
		collect_garbage();
	}
	if (stop_at_triangles > 0) {
		top = std::move(clusters);
		return;
	}
	root = clusters.size() > 0 ? clusters[0] : nullptr;
	collect_leaves_first();
}

void GodotiteDagBuilder::collect_leaves_first() {
	ordered.clear();
	if (root == nullptr) {
		return;
	}
	struct Entry {
		Cluster *cluster;
		int discovery;
	};
	LocalVector<Entry> entries;
	HashSet<Cluster *> seen;
	LocalVector<Cluster *> stack;
	stack.push_back(root);
	while (stack.size() > 0) {
		Cluster *cluster = stack[stack.size() - 1];
		stack.remove_at(stack.size() - 1);
		if (seen.has(cluster)) {
			continue;
		}
		seen.insert(cluster);
		entries.push_back({ cluster, (int)entries.size() });
		for (uint32_t c = 0; c < cluster->children.size(); c++) {
			stack.push_back(cluster->children[c]);
		}
	}
	// Sorted by level with ties broken by discovery order, so the numbering depends only on the
	// traversal and not on the sort implementation.
	std::sort(entries.ptr(), entries.ptr() + entries.size(), [](const Entry &a, const Entry &b) {
		if (a.cluster->level != b.cluster->level) {
			return a.cluster->level < b.cluster->level;
		}
		return a.discovery < b.discovery;
	});
	for (uint32_t i = 0; i < entries.size(); i++) {
		ordered.push_back(entries[i].cluster);
	}
}
