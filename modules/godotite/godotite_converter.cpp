/**************************************************************************/
/*  godotite_converter.cpp                                                */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

#include "godotite_converter.h"

#include "godotite_builder.h"
#include "godotite_lod.h"

#include "core/object/class_db.h"
#include "core/string/print_string.h"
#include "scene/3d/mesh_instance_3d.h"
#include "scene/resources/mesh.h"

// Ported from godotite_converter.gd

// One option per plain builder setting. Not options: Source, Output and Material (not plain values);
// the GDScript's create_debug_nodes is gone with the debug nodes.
Array GodotiteConverter::import_options() {
	Array options;
	List<PropertyInfo> properties;
	ClassDB::get_property_list("GodotiteBuilder", &properties, true);
	// Defaults come from a default-constructed builder.
	GodotiteBuilder *defaults = memnew(GodotiteBuilder);
	String group;
	String subgroup;
	for (const PropertyInfo &property : properties) {
		if (property.usage & PROPERTY_USAGE_GROUP) {
			group = property.name.to_snake_case();
			subgroup = "";
		} else if (property.usage & PROPERTY_USAGE_SUBGROUP) {
			subgroup = property.name.to_snake_case();
		} else if ((property.usage & PROPERTY_USAGE_EDITOR) && (property.type == Variant::BOOL || property.type == Variant::INT || property.type == Variant::FLOAT)) {
			String path = "godotite/";
			if (!group.is_empty()) {
				path += group + "/";
			}
			if (!subgroup.is_empty()) {
				path += subgroup + "/";
			}
			Dictionary option;
			option["name"] = path + property.name;
			option["property"] = property.name;
			option["default_value"] = defaults->get(property.name);
			option["property_hint"] = (int)property.hint;
			option["hint_string"] = property.hint_string;
			option["usage"] = (int)PROPERTY_USAGE_DEFAULT;
			options.push_back(option);
		}
	}
	memdelete(defaults);
	return options;
}

// Converts every mesh in the scene that is worth clustering. Takes settings explicitly rather than
// reading import options, so it can be driven directly with no editor and no import in progress.
int GodotiteConverter::build_lods(Node *p_scene_root, const Dictionary &p_options) {
	ERR_FAIL_NULL_V(p_scene_root, 0);
	// Collected first, then converted. Rewriting the tree while walking it is how you miss nodes.
	Vector<MeshInstance3D *> targets;
	_collect_meshes(p_scene_root, targets);

	int converted = 0;
	int skipped = 0;
	for (MeshInstance3D *target : targets) {
		Ref<ArrayMesh> mesh = target->get_mesh();
		if (mesh.is_null() || _triangle_count(mesh) < MIN_SOURCE_TRIANGLES) {
			skipped++;
			continue;
		}
		if (_convert(p_scene_root, target, p_options)) {
			converted++;
		} else {
			skipped++;
		}
	}
	print_line(vformat("Godotite: built %d LOD hierarch%s, skipped %d mesh(es)", converted, converted == 1 ? "y" : "ies", skipped));
	return converted;
}

void GodotiteConverter::_collect_meshes(Node *p_node, Vector<MeshInstance3D *> &r_into) {
	MeshInstance3D *mesh_instance = Object::cast_to<MeshInstance3D>(p_node);
	if (mesh_instance != nullptr && Object::cast_to<ArrayMesh>(mesh_instance->get_mesh().ptr()) != nullptr) {
		r_into.push_back(mesh_instance);
	}
	for (int i = 0; i < p_node->get_child_count(); i++) {
		_collect_meshes(p_node->get_child(i), r_into);
	}
}

int64_t GodotiteConverter::_triangle_count(const Ref<ArrayMesh> &p_mesh) {
	int64_t total = 0;
	for (int surface = 0; surface < p_mesh->get_surface_count(); surface++) {
		if (p_mesh->surface_get_primitive_type(surface) != Mesh::PRIMITIVE_TRIANGLES) {
			continue;
		}
		int indices = p_mesh->surface_get_array_index_len(surface);
		if (indices > 0) {
			total += indices / 3;
		} else {
			// A non-indexed surface: its vertex count.
			total += p_mesh->surface_get_array_len(surface) / 3;
		}
	}
	return total;
}

// Replaces one MeshInstance3D with a GodotiteLOD built from its mesh, in place.
bool GodotiteConverter::_convert(Node *p_scene, MeshInstance3D *p_target, const Dictionary &p_options) {
	GodotiteBuilder *builder = memnew(GodotiteBuilder);
	// Only what was actually supplied is applied; everything else keeps the builder's own default.
	// Option names ("godotite/advanced/clusters/cell_triangles") are reduced to the property name.
	Array keys = p_options.keys();
	for (int i = 0; i < keys.size(); i++) {
		String key = keys[i];
		String property = key.contains("/") ? key.substr(key.rfind_char('/') + 1) : key;
		bool valid = false;
		builder->get(property, &valid);
		if (valid) {
			builder->set(property, p_options[keys[i]]);
		}
	}

	Dictionary built = builder->build_from_mesh(p_target->get_mesh());
	if (built.is_empty()) {
		memdelete(builder);
		return false;
	}

	GodotiteLOD *lod = builder->assemble_lod_node(built);
	// Keep the source node's identity: its name, where it sat, and what it was parented to. Anything
	// referring to it by path in the rest of the scene still resolves.
	lod->set_name(p_target->get_name());
	lod->set_transform(p_target->get_transform());
	Node *parent = p_target->get_parent();
	int index = p_target->get_index();
	Node *target_owner = p_target->get_owner();

	parent->remove_child(p_target);
	p_target->queue_free();
	parent->add_child(lod);
	parent->move_child(lod, index);

	// Everything the import produces has to be owned by the scene root or it is dropped when the
	// result is packed.
	Node *root = target_owner != nullptr ? target_owner : p_scene;
	_own_recursive(lod, root);
	memdelete(builder);
	return true;
}

void GodotiteConverter::_own_recursive(Node *p_node, Node *p_root) {
	if (p_node != p_root) {
		p_node->set_owner(p_root);
	}
	for (int i = 0; i < p_node->get_child_count(); i++) {
		_own_recursive(p_node->get_child(i), p_root);
	}
}
