/**************************************************************************/
/*  godotite_export_plugin.cpp                                            */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

#ifdef TOOLS_ENABLED

#include "godotite_export_plugin.h"

#include "godotite_project.h"

#include "../godotite_dag.h"

#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_saver.h"
#include "scene/resources/mesh.h"

String GodotiteExportPlugin::get_name() const {
	return "Godotite";
}

// Called before the export's files are gone through, so the bookkeeping starts empty.
bool GodotiteExportPlugin::_begin_customize_resources(const Ref<EditorExportPlatform> &p_platform, const Vector<String> &p_features) {
	exported.clear();
	wanted.clear();
	return true;
}

void GodotiteExportPlugin::_export_file(const String &p_path, const String &p_type, const HashSet<String> &p_features) {
	exported.insert(p_path);
	const String extension = p_path.get_extension();
	if (extension == "tscn" || extension == "scn") {
		for (const GodotiteProject::DagReference &reference : GodotiteProject::dag_references_in_scene(p_path)) {
			wanted.insert(reference.path);
		}
	}
}

// Called after every file has gone through _export_file(); files added here are written last.
void GodotiteExportPlugin::_end_customize_resources() {
	for (const String &path : wanted) {
		if (exported.has(path)) {
			continue;
		}
		if (!ResourceLoader::exists(path)) {
			WARN_PRINT(vformat("Godotite: the export leaves out %s, which a scene refers to: the file is missing. Rebuild it (Project > Tools > Godotite: Rebuild Missing DAGs).", path));
			continue;
		}
		Ref<GodotiteDAG> dag = ResourceLoader::load(path);
		Ref<GodotiteDAG> stripped = dag.is_valid() ? strip_debug(dag) : Ref<GodotiteDAG>();
		if (stripped.is_null()) {
			add_file(path, FileAccess::get_file_as_bytes(path), false);
			continue;
		}
		const String staging_folder = STAGING_FOLDER;
		DirAccess::make_dir_recursive_absolute(staging_folder);
		const String staged = staging_folder.path_join(path.get_file());
		if (ResourceSaver::save(stripped, staged) != OK) {
			ERR_PRINT(vformat("Godotite: could not stage %s for export; exporting it as it is.", path));
			add_file(path, FileAccess::get_file_as_bytes(path), false);
			continue;
		}
		// The original's UID, so the file is the same resource to everything that loads it.
		ResourceSaver::set_uid(staged, ResourceLoader::get_resource_uid(path));
		add_file(path, FileAccess::get_file_as_bytes(staged), false);
		DirAccess::remove_absolute(staged);
	}
}

uint64_t GodotiteExportPlugin::_get_customization_configuration_hash() const {
	return CUSTOMIZATION_HASH;
}

Ref<Resource> GodotiteExportPlugin::_customize_resource(const Ref<Resource> &p_resource, const String &p_path) {
	// A DAG file of its own, or a DAG embedded in a scene (an import's). Godot also offers, with an
	// empty path, every resource a scene refers to, a DAG file among them: a copy returned for that has
	// no file to point at, so the scene embeds it, and the export carried the whole DAG twice, 932 MB
	// each on the hollow world. An embedded DAG has no file, so its copy is embedded as it was.
	Ref<GodotiteDAG> dag = p_resource;
	if (dag.is_valid() && (!p_path.is_empty() || dag->get_path().contains("::"))) {
		return strip_debug(dag);
	}
	return Ref<Resource>();
}

Ref<GodotiteDAG> GodotiteExportPlugin::strip_debug(const Ref<GodotiteDAG> &p_dag) {
	if (p_dag->debug_channel < 0) {
		return Ref<GodotiteDAG>();
	}
	Ref<GodotiteDAG> copy = p_dag->duplicate(false);
	TypedArray<ArrayMesh> meshes;
	for (int i = 0; i < p_dag->meshes.size(); i++) {
		Ref<ArrayMesh> mesh = p_dag->meshes[i];
		meshes.push_back(mesh.is_valid() ? _strip_mesh(mesh, p_dag->debug_channel) : Ref<ArrayMesh>());
	}
	copy->meshes = meshes;
	copy->debug_channel = -1;
	return copy;
}

// p_mesh rebuilt without custom channel p_channel, every other array, format and material kept.
//
// Rebuilt through the arrays, so normals and tangents are decoded and re-encoded, which moves some by
// one step of their compressed encoding: at most 0.005 degrees on the terrain. The same input always
// encodes the same way, so a vertex shared by two clusters still matches in both. Compressed positions
// (GodotiteBuilder.compress_vertices) stay compressed, see _renudge().
Ref<ArrayMesh> GodotiteExportPlugin::_strip_mesh(const Ref<ArrayMesh> &p_mesh, int p_channel) {
	Ref<ArrayMesh> stripped;
	stripped.instantiate();
	stripped->set_name(p_mesh->get_name());
	for (int surface = 0; surface < p_mesh->get_surface_count(); surface++) {
		Array arrays = p_mesh->surface_get_arrays(surface);
		arrays[Mesh::ARRAY_CUSTOM0 + p_channel] = Variant();
		// The other custom channels' formats, which add_surface_from_arrays() cannot infer.
		const uint64_t format = p_mesh->surface_get_format(surface);
		uint64_t flags = format & Mesh::ARRAY_FLAG_COMPRESS_ATTRIBUTES;
		if (flags != 0) {
			arrays[Mesh::ARRAY_VERTEX] = _renudge(arrays[Mesh::ARRAY_VERTEX]);
		}
		for (int c = 0; c < 4; c++) {
			if (c == p_channel) {
				continue;
			}
			const int shift = Mesh::ARRAY_FORMAT_CUSTOM0_SHIFT + c * Mesh::ARRAY_FORMAT_CUSTOM_BITS;
			flags |= format & (uint64_t(Mesh::ARRAY_FORMAT_CUSTOM_MASK) << shift);
		}
		stripped->add_surface_from_arrays(p_mesh->surface_get_primitive_type(surface), arrays, TypedArray<Array>(), Dictionary(), flags);
		stripped->surface_set_material(surface, p_mesh->surface_get_material(surface));
		stripped->surface_set_name(surface, p_mesh->surface_get_name(surface));
	}
	return stripped;
}

// Compressed positions ready to compress again. Godot truncates when it encodes, and a decoded
// position can come out a float rounding below its lattice point, which would truncate a whole step
// down and open a crack; half a step up truncates back to the same point. The bounds, set by the
// builder's two padding vertices, are kept exactly, so the lattice stays the same.
PackedVector3Array GodotiteExportPlugin::_renudge(const PackedVector3Array &p_positions) {
	PackedVector3Array positions = p_positions;
	if (positions.is_empty()) {
		return positions;
	}
	Vector3 low = positions[0];
	Vector3 high = positions[0];
	for (const Vector3 &p : p_positions) {
		low = low.min(p);
		high = high.max(p);
	}
	const Vector3 half = (high - low) / 65535.0f * 0.5f;
	for (int i = 0; i < positions.size(); i++) {
		Vector3 p = positions[i];
		for (int axis = 0; axis < 3; axis++) {
			if (p[axis] > low[axis]) {
				p[axis] = MIN(p[axis] + half[axis], high[axis]);
			}
		}
		positions.set(i, p);
	}
	return positions;
}

#endif // TOOLS_ENABLED
