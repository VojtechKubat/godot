/**************************************************************************/
/*  godotite_dag.cpp                                                      */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

#include "godotite_dag.h"

#include "core/object/class_db.h"

// Ported from godotite_dag.gd

#define GODOTITE_DAG_BIND(m_name, m_type, m_hint, m_hint_string)                             \
	ClassDB::bind_method(D_METHOD("set_" #m_name, "value"), &GodotiteDAG::set_##m_name);     \
	ClassDB::bind_method(D_METHOD("get_" #m_name), &GodotiteDAG::get_##m_name);              \
	ADD_PROPERTY(PropertyInfo(m_type, #m_name, m_hint, m_hint_string), "set_" #m_name, "get_" #m_name);

void GodotiteDAG::_bind_methods() {
	ClassDB::bind_method(D_METHOD("is_valid"), &GodotiteDAG::is_valid);
	ClassDB::bind_method(D_METHOD("fill", "data"), &GodotiteDAG::fill);
	ClassDB::bind_method(D_METHOD("format_problem"), &GodotiteDAG::format_problem);
	ClassDB::bind_method(D_METHOD("is_leaf", "index"), &GodotiteDAG::is_leaf);
	ClassDB::bind_method(D_METHOD("children_of", "index"), &GodotiteDAG::children_of);
	ClassDB::bind_method(D_METHOD("surface_materials_of", "index"), &GodotiteDAG::surface_materials_of);

	BIND_CONSTANT(FORMAT_VERSION);
	BIND_CONSTANT(OLDEST_FORMAT_VERSION);

	GODOTITE_DAG_BIND(format_version, Variant::INT, PROPERTY_HINT_NONE, "")
	GODOTITE_DAG_BIND(cluster_count, Variant::INT, PROPERTY_HINT_NONE, "")
	GODOTITE_DAG_BIND(root_index, Variant::INT, PROPERTY_HINT_NONE, "")
	GODOTITE_DAG_BIND(meshes, Variant::ARRAY, PROPERTY_HINT_ARRAY_TYPE, "ArrayMesh")
	GODOTITE_DAG_BIND(levels, Variant::PACKED_INT32_ARRAY, PROPERTY_HINT_NONE, "")
	GODOTITE_DAG_BIND(triangle_counts, Variant::PACKED_INT32_ARRAY, PROPERTY_HINT_NONE, "")
	GODOTITE_DAG_BIND(errors, Variant::PACKED_FLOAT32_ARRAY, PROPERTY_HINT_NONE, "")
	GODOTITE_DAG_BIND(lod_centers, Variant::PACKED_VECTOR3_ARRAY, PROPERTY_HINT_NONE, "")
	GODOTITE_DAG_BIND(lod_radii, Variant::PACKED_FLOAT32_ARRAY, PROPERTY_HINT_NONE, "")
	GODOTITE_DAG_BIND(lod_inner_radii, Variant::PACKED_FLOAT32_ARRAY, PROPERTY_HINT_NONE, "")
	GODOTITE_DAG_BIND(parent_errors, Variant::PACKED_FLOAT32_ARRAY, PROPERTY_HINT_NONE, "")
	GODOTITE_DAG_BIND(parent_centers, Variant::PACKED_VECTOR3_ARRAY, PROPERTY_HINT_NONE, "")
	GODOTITE_DAG_BIND(parent_radii, Variant::PACKED_FLOAT32_ARRAY, PROPERTY_HINT_NONE, "")
	GODOTITE_DAG_BIND(parent_inner_radii, Variant::PACKED_FLOAT32_ARRAY, PROPERTY_HINT_NONE, "")
	GODOTITE_DAG_BIND(debug_channel, Variant::INT, PROPERTY_HINT_NONE, "")
	GODOTITE_DAG_BIND(surface_material_offsets, Variant::PACKED_INT32_ARRAY, PROPERTY_HINT_NONE, "")
	GODOTITE_DAG_BIND(surface_material_counts, Variant::PACKED_INT32_ARRAY, PROPERTY_HINT_NONE, "")
	GODOTITE_DAG_BIND(surface_materials, Variant::PACKED_INT32_ARRAY, PROPERTY_HINT_NONE, "")
	GODOTITE_DAG_BIND(child_offsets, Variant::PACKED_INT32_ARRAY, PROPERTY_HINT_NONE, "")
	GODOTITE_DAG_BIND(child_counts, Variant::PACKED_INT32_ARRAY, PROPERTY_HINT_NONE, "")
	GODOTITE_DAG_BIND(child_indices, Variant::PACKED_INT32_ARRAY, PROPERTY_HINT_NONE, "")
}

// Whether this holds a usable hierarchy: a format this version can draw, clusters, a root, and
// arrays of matching sizes.
bool GodotiteDAG::is_valid() const {
	return format_ok() &&
			cluster_count > 0 &&
			root_index >= 0 &&
			root_index < cluster_count &&
			levels.size() == cluster_count &&
			errors.size() == cluster_count &&
			child_offsets.size() == cluster_count;
}

// Fills this DAG from the builder's packed arrays and meshes, in the current format. Field by field
// rather than by reflection, so a rename breaks the build here rather than leaving an array empty.
// (Assigning members directly also avoids Object::set(), which in the editor marks a resource edited.)
void GodotiteDAG::fill(const Dictionary &p_data) {
	static const char *required[] = {
		"cluster_count", "root_index", "levels", "triangle_counts", "errors", "lod_centers", "lod_radii",
		"lod_inner_radii", "parent_errors", "parent_centers", "parent_radii", "parent_inner_radii",
		"child_offsets", "child_counts", "child_indices", "surface_material_offsets",
		"surface_material_counts", "surface_materials", "meshes"
	};
	for (const char *key : required) {
		ERR_FAIL_COND_MSG(!p_data.has(String(key)), vformat("GodotiteDAG.fill(): missing key \"%s\".", key));
	}

	format_version = FORMAT_VERSION;
	cluster_count = p_data["cluster_count"];
	root_index = p_data["root_index"];
	levels = p_data["levels"];
	triangle_counts = p_data["triangle_counts"];
	errors = p_data["errors"];
	lod_centers = p_data["lod_centers"];
	lod_radii = p_data["lod_radii"];
	lod_inner_radii = p_data["lod_inner_radii"];
	parent_errors = p_data["parent_errors"];
	parent_centers = p_data["parent_centers"];
	parent_radii = p_data["parent_radii"];
	parent_inner_radii = p_data["parent_inner_radii"];
	child_offsets = p_data["child_offsets"];
	child_counts = p_data["child_counts"];
	child_indices = p_data["child_indices"];
	surface_material_offsets = p_data["surface_material_offsets"];
	surface_material_counts = p_data["surface_material_counts"];
	surface_materials = p_data["surface_materials"];
	debug_channel = p_data.get("debug_channel", -1);

	Array source_meshes = p_data["meshes"];
	meshes.resize(source_meshes.size());
	for (int i = 0; i < source_meshes.size(); i++) {
		meshes[i] = source_meshes[i];
	}
}

// Why this version of Godotite cannot draw this DAG's format, or "" if it can.
String GodotiteDAG::format_problem() const {
	if (format_version > FORMAT_VERSION) {
		return vformat("Built by a newer version of Godotite (DAG format %d; this version reads up to %d). "
					   "Update Godotite, or rebuild it with this version.",
				format_version, FORMAT_VERSION);
	}
	if (format_version < OLDEST_FORMAT_VERSION) {
		return vformat("Built by an older version of Godotite (DAG format %d; this version reads %d and "
					   "later). Rebuild it: press Regenerate on its GodotiteBuilder, or reimport its "
					   "scene.",
				format_version, OLDEST_FORMAT_VERSION);
	}
	return String();
}

// Whether a cluster is a leaf: full detail, with no children.
bool GodotiteDAG::is_leaf(int p_index) const {
	ERR_FAIL_INDEX_V(p_index, child_counts.size(), false);
	return child_counts[p_index] == 0;
}

// A cluster's children, the finer clusters it replaces.
PackedInt32Array GodotiteDAG::children_of(int p_index) const {
	ERR_FAIL_INDEX_V(p_index, child_offsets.size(), PackedInt32Array());
	ERR_FAIL_INDEX_V(p_index, child_counts.size(), PackedInt32Array());
	int from = child_offsets[p_index];
	int to = from + child_counts[p_index];
	if (from < 0 || to < from || to > child_indices.size()) {
		return PackedInt32Array();
	}
	return child_indices.slice(from, to);
}

// A cluster's surface materials, as source material indices; empty for a DAG built before they
// were recorded.
PackedInt32Array GodotiteDAG::surface_materials_of(int p_index) const {
	if (surface_material_offsets.size() != cluster_count) {
		return PackedInt32Array();
	}
	ERR_FAIL_INDEX_V(p_index, surface_material_offsets.size(), PackedInt32Array());
	ERR_FAIL_INDEX_V(p_index, surface_material_counts.size(), PackedInt32Array());
	int from = surface_material_offsets[p_index];
	int to = from + surface_material_counts[p_index];
	if (from < 0 || to < from || to > surface_materials.size()) {
		return PackedInt32Array();
	}
	return surface_materials.slice(from, to);
}

const int32_t *GodotiteDAG::surface_materials_ptr(int p_index, int &r_count) const {
	r_count = 0;
	if (surface_material_offsets.size() != cluster_count || surface_material_counts.size() != cluster_count ||
			p_index < 0 || p_index >= cluster_count) {
		return nullptr;
	}
	int from = surface_material_offsets.ptr()[p_index];
	int count = surface_material_counts.ptr()[p_index];
	if (from < 0 || count <= 0 || from + count > surface_materials.size()) {
		return nullptr;
	}
	r_count = count;
	return surface_materials.ptr() + from;
}

bool GodotiteDAG::has_consistent_arrays() const {
	return levels.size() == cluster_count &&
			triangle_counts.size() == cluster_count &&
			errors.size() == cluster_count &&
			lod_centers.size() == cluster_count &&
			lod_radii.size() == cluster_count &&
			parent_errors.size() == cluster_count &&
			parent_centers.size() == cluster_count &&
			parent_radii.size() == cluster_count &&
			child_offsets.size() == cluster_count &&
			child_counts.size() == cluster_count;
}

bool GodotiteDAG::has_valid_child_structure() const {
	if (!has_consistent_arrays()) {
		return false;
	}
	const int32_t *offsets = child_offsets.ptr();
	const int32_t *counts = child_counts.ptr();
	const int32_t *indices = child_indices.ptr();
	int64_t total = child_indices.size();
	for (int i = 0; i < cluster_count; i++) {
		int64_t from = offsets[i];
		int64_t count = counts[i];
		if (from < 0 || count < 0 || from + count > total) {
			return false;
		}
		for (int64_t k = from; k < from + count; k++) {
			if (indices[k] < 0 || indices[k] >= cluster_count) {
				return false;
			}
		}
	}
	return true;
}
