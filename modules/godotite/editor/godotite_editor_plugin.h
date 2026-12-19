/**************************************************************************/
/*  godotite_editor_plugin.h                                              */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

#pragma once

#ifdef TOOLS_ENABLED

// Ported from plugin.gd

#include "core/object/object_id.h"
#include "editor/plugins/editor_plugin.h"

class AcceptDialog;
class GodotiteExportPlugin;
class GodotiteScenePostImport;

// Registers the scene post-import hook, the export plugin and two Tools menu items (Rebuild Missing
// DAGs, Find Unused DAGs). The project settings (error threshold, DAG folder) are registered at module
// initialisation. The work is in godotite_import_plugin, godotite_export_plugin, GodotiteLOD,
// GodotiteBuilder and GodotiteProject.
//
// A post-import plugin rather than an importer of our own. Claiming .glb outright would mean
// reimplementing glTF and competing with Godot's built-in importer for the extension, and .blend would
// need doing separately. Hooking the scene import that already exists inherits Godot's glTF and
// Blender handling, its materials and its textures, and covers every format that routes through it.
class GodotiteEditorPlugin : public EditorPlugin {
	GDCLASS(GodotiteEditorPlugin, EditorPlugin);

	static constexpr const char *REBUILD_MENU = "Godotite: Rebuild Missing DAGs";
	static constexpr const char *UNUSED_MENU = "Godotite: Find Unused DAGs";

	Ref<GodotiteScenePostImport> import_plugin;
	Ref<GodotiteExportPlugin> export_plugin;

	// One DAG to rebuild: the builder that has the LOD node as its Output, and the LOD node.
	struct RebuildJob {
		ObjectID builder;
		ObjectID lod;
		String label;
	};

	// Rebuild Missing DAGs runs across frames (a scene is opened, then built and saved in turn), so its
	// state is kept here: the scenes still to open, the jobs of the scene open now, and the outcome.
	Vector<String> rebuild_scenes;
	Vector<RebuildJob> rebuild_jobs;
	String rebuild_scene;
	int rebuild_built = 0;
	Vector<String> rebuild_unbuilt;
	bool rebuild_running = false;
	// What the open Find Unused DAGs dialog would delete.
	Vector<String> unused_paths;

	void _rebuild_missing_dags();
	void _rebuild_confirmed();
	void _rebuild_next_scene();
	void _rebuild_scene_opened();
	void _rebuild_next_job();
	void _rebuild_job_finished(const Dictionary &p_built);
	void _rebuild_finish_scene();
	void _rebuild_done();
	void _find_unused_dags();
	void _delete_confirmed();

	void _call_next_frame(const Callable &p_callable);
	void _tell(const String &p_title, const String &p_text);
	void _ask(const String &p_title, const String &p_text, const String &p_action, const Callable &p_on_confirmed);
	void _show(AcceptDialog *p_dialog, const String &p_title, const String &p_text);
	void _dialog_visibility_changed(ObjectID p_dialog);

	static void _collect_nodes(Node *p_node, Vector<Node *> &r_into);

protected:
	void _notification(int p_what);

public:
	virtual String get_plugin_name() const override { return "Godotite"; }

	GodotiteEditorPlugin();
};

// Called by register_types.cpp at MODULE_INITIALIZATION_LEVEL_EDITOR.
void godotite_register_editor_plugin();

#endif // TOOLS_ENABLED
