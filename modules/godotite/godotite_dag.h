/**************************************************************************/
/*  godotite_dag.h                                                        */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

#pragma once

// Ported from godotite_dag.gd

#include "core/io/resource.h"
#include "core/variant/typed_array.h"
#include "scene/resources/mesh.h"

// A built Godotite LOD hierarchy: every cluster's mesh, and what choosing among them needs.
//
// The hierarchy is a DAG of clusters. The leaves, level 0, are the source mesh at full detail, cut
// into pieces. Each level above merges groups of neighbouring clusters, simplifies them to about
// half the triangles, and splits them again, up to a single root. The arrays are index-aligned, one
// entry per cluster, ordered leaves first (ascending level), so a parent always has a higher index
// than its children. Children use a CSR layout: child_offsets[i] and child_counts[i] index a run
// inside child_indices.
class GodotiteDAG : public Resource {
	GDCLASS(GodotiteDAG, Resource);

public:
	// The format the builder writes DAGs in. Raised whenever the stored data changes meaning.
	static constexpr int FORMAT_VERSION = 1;
	// The oldest format this version can draw.
	static constexpr int OLDEST_FORMAT_VERSION = 0;

	// Public data, serialised through the properties bound in _bind_methods().
	int format_version = 0;
	int cluster_count = 0;
	int root_index = -1;
	TypedArray<ArrayMesh> meshes;
	PackedInt32Array levels;
	PackedInt32Array triangle_counts;
	PackedFloat32Array errors;
	PackedVector3Array lod_centers;
	PackedFloat32Array lod_radii;
	PackedFloat32Array lod_inner_radii; // Empty on old DAGs: all zero.
	PackedFloat32Array parent_errors; // INF for the root.
	PackedVector3Array parent_centers;
	PackedFloat32Array parent_radii;
	PackedFloat32Array parent_inner_radii;
	int debug_channel = -1;
	PackedInt32Array surface_material_offsets;
	PackedInt32Array surface_material_counts;
	PackedInt32Array surface_materials;
	PackedInt32Array child_offsets;
	PackedInt32Array child_counts;
	PackedInt32Array child_indices;

protected:
	static void _bind_methods();

public:
	bool is_valid() const;
	void fill(const Dictionary &p_data);
	String format_problem() const;
	bool is_leaf(int p_index) const;
	PackedInt32Array children_of(int p_index) const;
	PackedInt32Array surface_materials_of(int p_index) const;

	// Whether the format can be drawn, without building the message String.
	_FORCE_INLINE_ bool format_ok() const {
		return format_version <= FORMAT_VERSION && format_version >= OLDEST_FORMAT_VERSION;
	}

	// Whether every array the selectors index by cluster has one entry per cluster. is_valid() only
	// checks some of them; the selectors read all of these without bounds checks.
	bool has_consistent_arrays() const;
	// Whether every child run lies inside child_indices and names a real cluster: O(edges). The
	// selectors index visibility and slack arrays by these without checks.
	bool has_valid_child_structure() const;

	// Non-allocating accessors for C++ callers. No bounds checks: the index must be in
	// [0, cluster_count) and has_consistent_arrays() must hold.
	_FORCE_INLINE_ int get_child_count(int p_index) const { return child_counts.ptr()[p_index]; }
	_FORCE_INLINE_ const int32_t *child_ptr(int p_index) const { return child_indices.ptr() + child_offsets.ptr()[p_index]; }
	_FORCE_INLINE_ bool is_leaf_fast(int p_index) const { return child_counts.ptr()[p_index] == 0; }
	_FORCE_INLINE_ int get_triangle_count(int p_index) const { return triangle_counts.ptr()[p_index]; }
	_FORCE_INLINE_ int get_level(int p_index) const { return levels.ptr()[p_index]; }
	// Draw calls of a cluster: its surface count, or 0 on a DAG built before surfaces were recorded.
	_FORCE_INLINE_ int get_surface_count(int p_index) const {
		return surface_material_counts.size() == cluster_count ? surface_material_counts.ptr()[p_index] : 0;
	}
	_FORCE_INLINE_ float inner_radius_of(int p_index) const {
		return p_index < lod_inner_radii.size() ? lod_inner_radii.ptr()[p_index] : 0.0f;
	}
	_FORCE_INLINE_ float parent_inner_radius_of(int p_index) const {
		return p_index < parent_inner_radii.size() ? parent_inner_radii.ptr()[p_index] : 0.0f;
	}
	// A cluster's surface material indices; empty (count 0) when none were recorded.
	const int32_t *surface_materials_ptr(int p_index, int &r_count) const;

	// Property accessors (also bound).
	void set_format_version(int p_value) { format_version = p_value; }
	int get_format_version() const { return format_version; }
	void set_cluster_count(int p_value) { cluster_count = p_value; }
	int get_cluster_count() const { return cluster_count; }
	void set_root_index(int p_value) { root_index = p_value; }
	int get_root_index() const { return root_index; }
	void set_meshes(const TypedArray<ArrayMesh> &p_value) { meshes = p_value; }
	TypedArray<ArrayMesh> get_meshes() const { return meshes; }
	void set_levels(const PackedInt32Array &p_value) { levels = p_value; }
	PackedInt32Array get_levels() const { return levels; }
	void set_triangle_counts(const PackedInt32Array &p_value) { triangle_counts = p_value; }
	PackedInt32Array get_triangle_counts() const { return triangle_counts; }
	void set_errors(const PackedFloat32Array &p_value) { errors = p_value; }
	PackedFloat32Array get_errors() const { return errors; }
	void set_lod_centers(const PackedVector3Array &p_value) { lod_centers = p_value; }
	PackedVector3Array get_lod_centers() const { return lod_centers; }
	void set_lod_radii(const PackedFloat32Array &p_value) { lod_radii = p_value; }
	PackedFloat32Array get_lod_radii() const { return lod_radii; }
	void set_lod_inner_radii(const PackedFloat32Array &p_value) { lod_inner_radii = p_value; }
	PackedFloat32Array get_lod_inner_radii() const { return lod_inner_radii; }
	void set_parent_errors(const PackedFloat32Array &p_value) { parent_errors = p_value; }
	PackedFloat32Array get_parent_errors() const { return parent_errors; }
	void set_parent_centers(const PackedVector3Array &p_value) { parent_centers = p_value; }
	PackedVector3Array get_parent_centers() const { return parent_centers; }
	void set_parent_radii(const PackedFloat32Array &p_value) { parent_radii = p_value; }
	PackedFloat32Array get_parent_radii() const { return parent_radii; }
	void set_parent_inner_radii(const PackedFloat32Array &p_value) { parent_inner_radii = p_value; }
	PackedFloat32Array get_parent_inner_radii() const { return parent_inner_radii; }
	void set_debug_channel(int p_value) { debug_channel = p_value; }
	int get_debug_channel() const { return debug_channel; }
	void set_surface_material_offsets(const PackedInt32Array &p_value) { surface_material_offsets = p_value; }
	PackedInt32Array get_surface_material_offsets() const { return surface_material_offsets; }
	void set_surface_material_counts(const PackedInt32Array &p_value) { surface_material_counts = p_value; }
	PackedInt32Array get_surface_material_counts() const { return surface_material_counts; }
	void set_surface_materials(const PackedInt32Array &p_value) { surface_materials = p_value; }
	PackedInt32Array get_surface_materials() const { return surface_materials; }
	void set_child_offsets(const PackedInt32Array &p_value) { child_offsets = p_value; }
	PackedInt32Array get_child_offsets() const { return child_offsets; }
	void set_child_counts(const PackedInt32Array &p_value) { child_counts = p_value; }
	PackedInt32Array get_child_counts() const { return child_counts; }
	void set_child_indices(const PackedInt32Array &p_value) { child_indices = p_value; }
	PackedInt32Array get_child_indices() const { return child_indices; }
};
