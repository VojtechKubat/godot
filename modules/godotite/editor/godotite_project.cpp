/**************************************************************************/
/*  godotite_project.cpp                                                  */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

#ifdef TOOLS_ENABLED

#include "godotite_project.h"

#include "../godotite_dag.h"
#include "../godotite_lod.h"

#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_uid.h"
#include "scene/resources/packed_scene.h"

const char *const GodotiteProject::TEXT_EXTENSIONS[] = { "tscn", "tres", "gd", "cs", "cfg", "godot", nullptr };

Vector<String> GodotiteProject::scene_paths() {
	Vector<String> extensions;
	extensions.push_back("tscn");
	extensions.push_back("scn");
	return _files_with(extensions);
}

Vector<GodotiteProject::DagReference> GodotiteProject::dag_references_in_scene(const String &p_scene_path) {
	Vector<DagReference> found;
	if (p_scene_path.get_extension() == "tscn") {
		// Read as text, so a scene is never loaded, nor anything it depends on.
		String node;
		String dag_file;
		String dag_file_path;
		const PackedStringArray lines = FileAccess::get_file_as_string(p_scene_path).split("\n");
		for (const String &line : lines) {
			if (line.begins_with("[")) {
				_add_reference(found, node, dag_file, dag_file_path);
				node = line.begins_with("[node ") ? _attribute(line, "name") : String();
				dag_file = String();
				dag_file_path = String();
			} else if (!node.is_empty() && (line.begins_with("dag_file = ") || line.begins_with("dag_file_path = "))) {
				const String key = line.get_slice(" = ", 0);
				const String value = line.get_slice(" = ", 1).trim_prefix("\"").trim_suffix("\"");
				if (key == "dag_file") {
					dag_file = value;
				} else {
					dag_file_path = value;
				}
			}
		}
		_add_reference(found, node, dag_file, dag_file_path);
	} else {
		Ref<PackedScene> scene = ResourceLoader::load(p_scene_path);
		if (scene.is_null()) {
			return found;
		}
		Ref<SceneState> state = scene->get_state();
		for (int i = 0; i < state->get_node_count(); i++) {
			String dag_file;
			String dag_file_path;
			for (int j = 0; j < state->get_node_property_count(i); j++) {
				const StringName property = state->get_node_property_name(i, j);
				if (property == StringName("dag_file")) {
					dag_file = state->get_node_property_value(i, j);
				} else if (property == StringName("dag_file_path")) {
					dag_file_path = state->get_node_property_value(i, j);
				}
			}
			_add_reference(found, String(state->get_node_name(i)), dag_file, dag_file_path);
		}
	}
	return found;
}

Vector<String> GodotiteProject::dag_files() {
	Vector<String> found;
	Vector<String> extensions;
	extensions.push_back("res");
	for (const String &path : _files_with(extensions)) {
		if (is_dag_file(path)) {
			found.push_back(path);
		}
	}
	return found;
}

bool GodotiteProject::is_dag_file(const String &p_path) {
	Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::READ);
	if (file.is_null()) {
		return false;
	}
	// Saved compressed (RSCC), as the editor saves resources it writes itself, the header is not
	// readable without loading the file. Builds write DAGs uncompressed, so this is rare.
	Vector<uint8_t> magic = file->get_buffer(4);
	if (magic.size() == 4 && memcmp(magic.ptr(), "RSCC", 4) == 0) {
		file.unref();
		Ref<Resource> loaded = ResourceLoader::load(p_path);
		return Object::cast_to<GodotiteDAG>(loaded.ptr()) != nullptr;
	}
	file->seek(0);
	Vector<uint8_t> header = file->get_buffer(MIN<int64_t>(file->get_length(), 1024));
	return header.size() >= 4 && memcmp(header.ptr(), "RSRC", 4) == 0 && _contains(header, "GodotiteDAG");
}

HashSet<String> GodotiteProject::referenced_strings() {
	HashSet<String> found;
	Vector<String> text_extensions;
	for (int i = 0; TEXT_EXTENSIONS[i] != nullptr; i++) {
		text_extensions.push_back(TEXT_EXTENSIONS[i]);
	}
	for (const String &path : _files_with(text_extensions)) {
		_scan_references(FileAccess::get_file_as_string(path), found);
	}
	Vector<String> binary_extensions;
	binary_extensions.push_back("scn");
	binary_extensions.push_back("res");
	for (const String &path : _files_with(binary_extensions)) {
		List<String> dependencies;
		ResourceLoader::get_dependencies(path, &dependencies);
		for (const String &dependency : dependencies) {
			// "uid://...::type::path", or a bare path.
			const PackedStringArray parts = dependency.split("::");
			for (const String &part : parts) {
				if (part.begins_with("res://") || part.begins_with("uid://")) {
					found.insert(part);
				}
			}
		}
		if (path.get_extension() == "scn") {
			for (const DagReference &reference : dag_references_in_scene(path)) {
				found.insert(reference.dag_file);
			}
		}
	}
	return found;
}

String GodotiteProject::uid_text(const String &p_path) {
	const ResourceUID::ID uid = ResourceLoader::get_resource_uid(p_path);
	return uid != ResourceUID::INVALID_ID ? ResourceUID::get_singleton()->id_to_text(uid) : String();
}

void GodotiteProject::_add_reference(Vector<DagReference> &r_found, const String &p_node, const String &p_file, const String &p_fallback) {
	if (p_node.is_empty() || p_file.is_empty()) {
		return;
	}
	DagReference reference;
	reference.node = p_node;
	reference.dag_file = p_file;
	reference.dag_file_path = p_fallback;
	reference.path = GodotiteLOD::resolve_dag_reference(p_file, p_fallback);
	r_found.push_back(reference);
}

String GodotiteProject::_attribute(const String &p_line, const String &p_key) {
	int start = p_line.find(p_key + "=\"");
	if (start < 0) {
		return String();
	}
	start += p_key.length() + 2;
	return p_line.substr(start, p_line.find("\"", start) - start);
}

bool GodotiteProject::_contains(const Vector<uint8_t> &p_haystack, const char *p_needle) {
	const int64_t needle_size = strlen(p_needle);
	const uint8_t *data = p_haystack.ptr();
	for (int64_t start = 0; start + needle_size <= p_haystack.size(); start++) {
		if (memcmp(data + start, p_needle, needle_size) == 0) {
			return true;
		}
	}
	return false;
}

// What the pattern (res|uid)://[^"'\s)\]]+ matches: scanned left to right, matches not overlapping.
void GodotiteProject::_scan_references(const String &p_text, HashSet<String> &r_found) {
	const int length = p_text.length();
	int i = 0;
	while (i < length) {
		const bool is_res = i + 6 <= length && p_text.substr(i, 6) == "res://";
		const bool is_uid = !is_res && i + 6 <= length && p_text.substr(i, 6) == "uid://";
		if (!is_res && !is_uid) {
			i++;
			continue;
		}
		int end = i + 6;
		while (end < length) {
			const char32_t c = p_text[end];
			if (c == '"' || c == '\'' || c == ')' || c == ']' || is_whitespace(c)) {
				break;
			}
			end++;
		}
		if (end == i + 6) {
			i++;
			continue;
		}
		r_found.insert(p_text.substr(i, end - i));
		i = end;
	}
}

void GodotiteProject::_files_with(const Vector<String> &p_extensions, const String &p_folder, Vector<String> &r_found) {
	for (const String &file : DirAccess::get_files_at(p_folder)) {
		if (p_extensions.has(file.get_extension())) {
			r_found.push_back(p_folder.path_join(file));
		}
	}
	for (const String &subfolder : DirAccess::get_directories_at(p_folder)) {
		if (subfolder.begins_with(".") || FileAccess::exists(p_folder.path_join(subfolder).path_join(".gdignore"))) {
			continue;
		}
		_files_with(p_extensions, p_folder.path_join(subfolder), r_found);
	}
}

Vector<String> GodotiteProject::_files_with(const Vector<String> &p_extensions) {
	Vector<String> found;
	_files_with(p_extensions, "res://", found);
	return found;
}

#endif // TOOLS_ENABLED
