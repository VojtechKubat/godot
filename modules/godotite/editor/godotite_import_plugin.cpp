/**************************************************************************/
/*  godotite_import_plugin.cpp                                            */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

#ifdef TOOLS_ENABLED

#include "godotite_import_plugin.h"

#include "../godotite_converter.h"

void GodotiteScenePostImport::get_import_options(const String &p_path, List<ResourceImporter::ImportOption> *r_options) {
	// Rebuilds the dock's list when toggled, so the build settings show and hide with it: without the
	// flag the dock only asks get_option_visibility() when a file is selected.
	r_options->push_back(ResourceImporter::ImportOption(PropertyInfo(Variant::BOOL, BUILD_LOD_OPTION, PROPERTY_HINT_NONE, "", PROPERTY_USAGE_DEFAULT | PROPERTY_USAGE_UPDATE_ALL_IF_MODIFIED), false));
	const Array options = GodotiteConverter::import_options();
	for (int i = 0; i < options.size(); i++) {
		const Dictionary option = options[i];
		const Variant default_value = option["default_value"];
		r_options->push_back(ResourceImporter::ImportOption(PropertyInfo(default_value.get_type(), String(option["name"]), PropertyHint(int(option["property_hint"])), String(option["hint_string"]), int(option["usage"])), default_value));
	}
}

Variant GodotiteScenePostImport::get_option_visibility(const String &p_path, const String &p_scene_import_type, const String &p_option, const HashMap<StringName, Variant> &p_options) const {
	if (p_option.begins_with("godotite/") && p_option != BUILD_LOD_OPTION) {
		const HashMap<StringName, Variant>::ConstIterator build = p_options.find(BUILD_LOD_OPTION);
		return build ? build->value : Variant(false);
	}
	return Variant();
}

void GodotiteScenePostImport::post_process(Node *p_scene, const HashMap<StringName, Variant> &p_options) {
	const HashMap<StringName, Variant>::ConstIterator build = p_options.find(BUILD_LOD_OPTION);
	if (!build || !bool(build->value)) {
		return;
	}
	Dictionary settings;
	const Array options = GodotiteConverter::import_options();
	for (int i = 0; i < options.size(); i++) {
		const Dictionary option = options[i];
		const HashMap<StringName, Variant>::ConstIterator value = p_options.find(StringName(String(option["name"])));
		if (value) {
			settings[option["property"]] = value->value;
		}
	}
	GodotiteConverter::build_lods(p_scene, settings);
}

#endif // TOOLS_ENABLED
