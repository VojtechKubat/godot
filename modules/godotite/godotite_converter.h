/**************************************************************************/
/*  godotite_converter.h                                                  */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

#pragma once

// Ported from godotite_converter.gd

#include "core/templates/vector.h"
#include "core/variant/array.h"
#include "core/variant/dictionary.h"
#include "scene/resources/mesh.h"

class MeshInstance3D;
class Node;

// Replaces the large meshes in a scene with GodotiteLOD nodes, as the importer does. Deliberately not
// an editor class and not an Object: the import plugin is a shell that reads options and delegates here.
class GodotiteConverter {
public:
	// Meshes with fewer triangles are left as they are: clustering pays on large meshes, and this
	// also leaves alone the small collision proxies and markers that often share a file with them.
	// 2^17, which is a 256x256 terrain grid.
	static constexpr int MIN_SOURCE_TRIANGLES = 131072;

	// The import options, one per plain (bool, int, float) GodotiteBuilder setting. Each entry is a
	// Dictionary: "name" (the option name, "godotite/<group>/<subgroup>/<property>", sections taken from
	// the builder's groups), "default_value", "property_hint", "hint_string", "usage", and "property"
	// (the builder property it sets).
	static Array import_options();

	// Replaces every MeshInstance3D in p_scene_root whose ArrayMesh has at least MIN_SOURCE_TRIANGLES
	// with a GodotiteLOD, in place, keeping its name, transform and place in the tree. p_options are
	// GodotiteBuilder properties, keyed by property name or by the full option name (only the part after
	// the last "/" is used); keys that are not builder properties are ignored. Returns how many meshes
	// were converted.
	static int build_lods(Node *p_scene_root, const Dictionary &p_options);

private:
	static void _collect_meshes(Node *p_node, Vector<MeshInstance3D *> &r_into);
	static int64_t _triangle_count(const Ref<ArrayMesh> &p_mesh);
	static bool _convert(Node *p_scene, MeshInstance3D *p_target, const Dictionary &p_options);
	static void _own_recursive(Node *p_node, Node *p_root);
};
