/**************************************************************************/
/*  godotite_project.h                                                    */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

#pragma once

#ifdef TOOLS_ENABLED

// Ported from godotite_project.gd

#include "core/string/ustring.h"
#include "core/templates/hash_set.h"
#include "core/templates/vector.h"
#include "core/variant/variant.h"

// Finds DAG files and the references to them across the project, from the saved files alone: for the
// Tools menu's Rebuild Missing DAGs and Find Unused DAGs, and for exporting the DAGs a scene refers to
// by UID. Editor only.
class GodotiteProject {
public:
	// A GodotiteLOD node's reference to its DAG file as saved in a scene: "path" is where it resolves
	// to now.
	struct DagReference {
		String node;
		String dag_file;
		String dag_file_path;
		String path;
	};

	// Files searched for references to DAGs: scenes and resources saved as text, scripts, settings.
	static const char *const TEXT_EXTENSIONS[];

	// Every scene in the project (.tscn and .scn), outside .godot/.
	static Vector<String> scene_paths();
	// The DAG references saved in a scene: one per GodotiteLOD node that refers to its DAG by file.
	static Vector<DagReference> dag_references_in_scene(const String &p_scene_path);
	// Every GodotiteDAG saved in a file of its own, by path.
	static Vector<String> dag_files();
	// Whether a binary resource file holds a GodotiteDAG, read from its header (which names the
	// resource's script class) rather than by loading it: DAG files run to hundreds of megabytes.
	static bool is_dag_file(const String &p_path);
	// Every res:// path and uid:// text written in the project's text files, and every dependency of its
	// binary scenes and resources: what a file must appear in to count as used.
	static HashSet<String> referenced_strings();
	// A DAG file's UID as text, or "" if it has none.
	static String uid_text(const String &p_path);

private:
	static void _add_reference(Vector<DagReference> &r_found, const String &p_node, const String &p_file, const String &p_fallback);
	static String _attribute(const String &p_line, const String &p_key);
	static bool _contains(const Vector<uint8_t> &p_haystack, const char *p_needle);
	static void _scan_references(const String &p_text, HashSet<String> &r_found);
	static void _files_with(const Vector<String> &p_extensions, const String &p_folder, Vector<String> &r_found);
	static Vector<String> _files_with(const Vector<String> &p_extensions);
};

#endif // TOOLS_ENABLED
