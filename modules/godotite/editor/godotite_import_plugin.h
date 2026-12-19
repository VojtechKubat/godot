/**************************************************************************/
/*  godotite_import_plugin.h                                              */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

#pragma once

#ifdef TOOLS_ENABLED

// Ported from import_plugin.gd

#include "editor/import/3d/resource_importer_scene.h"

// Import options for building cluster LODs: the builder's settings, and nothing else.
//
// Off by default: every imported scene gets the options, but nothing happens until Build Lod is ticked
// in the Import dock, so adding the plugin cannot change how an existing project imports.
//
// The build blocks the editor for its whole duration, unlike Regenerate. That is Godot's import model:
// the scene must be finished when the import returns. The build still runs on worker threads, so its
// progress reaches the output live.
//
// This class is a shell on purpose: everything testable lives in GodotiteConverter.
class GodotiteScenePostImport : public EditorScenePostImportPlugin {
	GDCLASS(GodotiteScenePostImport, EditorScenePostImportPlugin);

public:
	static constexpr const char *BUILD_LOD_OPTION = "godotite/build_lod";

	// The builder's own settings, so an import can do anything a GodotiteBuilder node can. Read from
	// GodotiteConverter::import_options(), so a setting added to the builder reaches the importer with
	// its type, default and range. Left out: what makes no sense on an import (Source, Output, Material,
	// Create Debug Nodes) and the error threshold, which is the project's.
	virtual void get_import_options(const String &p_path, List<ResourceImporter::ImportOption> *r_options) override;
	// Hides the build settings until the feature is actually switched on.
	virtual Variant get_option_visibility(const String &p_path, const String &p_scene_import_type, const String &p_option, const HashMap<StringName, Variant> &p_options) const override;
	virtual void post_process(Node *p_scene, const HashMap<StringName, Variant> &p_options) override;
};

#endif // TOOLS_ENABLED
