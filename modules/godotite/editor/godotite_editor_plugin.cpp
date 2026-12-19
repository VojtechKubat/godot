/**************************************************************************/
/*  godotite_editor_plugin.cpp                                            */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

#ifdef TOOLS_ENABLED

#include "godotite_editor_plugin.h"

#include "godotite_export_plugin.h"
#include "godotite_import_plugin.h"
#include "godotite_project.h"

#include "../godotite_builder.h"
#include "../godotite_lod.h"

#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/resource_loader.h"
#include "core/object/callable_mp.h"
#include "editor/editor_interface.h"
#include "editor/file_system/editor_file_system.h"
#include "scene/gui/dialogs.h"
#include "scene/main/scene_tree.h"

GodotiteEditorPlugin::GodotiteEditorPlugin() {
}

void GodotiteEditorPlugin::_notification(int p_what) {
	switch (p_what) {
		case NOTIFICATION_ENTER_TREE: {
			import_plugin.instantiate();
			add_scene_post_import_plugin(import_plugin);
			export_plugin.instantiate();
			add_export_plugin(export_plugin);
			add_tool_menu_item(REBUILD_MENU, callable_mp(this, &GodotiteEditorPlugin::_rebuild_missing_dags));
			add_tool_menu_item(UNUSED_MENU, callable_mp(this, &GodotiteEditorPlugin::_find_unused_dags));
		} break;

		case NOTIFICATION_EXIT_TREE: {
			remove_tool_menu_item(REBUILD_MENU);
			remove_tool_menu_item(UNUSED_MENU);
			if (import_plugin.is_valid()) {
				remove_scene_post_import_plugin(import_plugin);
				import_plugin.unref();
			}
			if (export_plugin.is_valid()) {
				remove_export_plugin(export_plugin);
				export_plugin.unref();
			}
		} break;
	}
}

// --- Rebuild Missing DAGs ---
// Every GodotiteLOD whose DAG file is missing (not built yet on this checkout, or deleted), rebuilt by
// the builders whose Output it is: each scene is opened, built and saved in turn. Rebuilt files keep
// the path and UID their scenes expect.

void GodotiteEditorPlugin::_rebuild_missing_dags() {
	if (rebuild_running) {
		_tell("Rebuild Missing DAGs", "A rebuild is already running.");
		return;
	}
	Vector<String> scenes;
	Vector<String> lines;
	for (const String &scene : GodotiteProject::scene_paths()) {
		String missing;
		for (const GodotiteProject::DagReference &reference : GodotiteProject::dag_references_in_scene(scene)) {
			if (!ResourceLoader::exists(reference.path)) {
				if (!missing.is_empty()) {
					missing += ", ";
				}
				missing += vformat("%s (%s)", reference.node, reference.path);
			}
		}
		if (!missing.is_empty()) {
			scenes.push_back(scene);
			lines.push_back(scene + ": " + missing);
		}
	}
	if (scenes.is_empty()) {
		_tell("Rebuild Missing DAGs", "No DAG files are missing.");
		return;
	}
	rebuild_scenes = scenes;
	_ask("Rebuild Missing DAGs", "Build the missing DAGs of these scenes? Each is opened, built and saved; building can take a while.\n\n" + String("\n").join(lines), "Rebuild", callable_mp(this, &GodotiteEditorPlugin::_rebuild_confirmed));
}

void GodotiteEditorPlugin::_rebuild_confirmed() {
	rebuild_running = true;
	rebuild_built = 0;
	rebuild_unbuilt.clear();
	_rebuild_next_scene();
}

void GodotiteEditorPlugin::_rebuild_next_scene() {
	if (rebuild_scenes.is_empty()) {
		_rebuild_done();
		return;
	}
	rebuild_scene = rebuild_scenes[0];
	rebuild_scenes.remove_at(0);
	EditorInterface::get_singleton()->open_scene_from_path(rebuild_scene);
	_call_next_frame(callable_mp(this, &GodotiteEditorPlugin::_rebuild_scene_opened));
}

void GodotiteEditorPlugin::_rebuild_scene_opened() {
	Node *root = EditorInterface::get_singleton()->get_edited_scene_root();
	if (root == nullptr || root->get_scene_file_path() != rebuild_scene) {
		rebuild_unbuilt.push_back(rebuild_scene + " (could not be opened)");
		_rebuild_next_scene();
		return;
	}
	Vector<Node *> nodes;
	_collect_nodes(root, nodes);
	rebuild_jobs.clear();
	for (Node *node : nodes) {
		GodotiteLOD *lod = Object::cast_to<GodotiteLOD>(node);
		if (lod == nullptr || !lod->is_dag_missing()) {
			continue;
		}
		GodotiteBuilder *builder = nullptr;
		for (Node *candidate : nodes) {
			GodotiteBuilder *candidate_builder = Object::cast_to<GodotiteBuilder>(candidate);
			if (candidate_builder != nullptr && candidate_builder->get_output_node() == lod) {
				builder = candidate_builder;
			}
		}
		if (builder == nullptr) {
			rebuild_unbuilt.push_back(vformat("%s: %s (no GodotiteBuilder has it as Output)", rebuild_scene, lod->get_name()));
			continue;
		}
		RebuildJob job;
		job.builder = builder->get_instance_id();
		job.lod = lod->get_instance_id();
		job.label = vformat("%s: %s", rebuild_scene, lod->get_name());
		rebuild_jobs.push_back(job);
	}
	_rebuild_next_job();
}

void GodotiteEditorPlugin::_rebuild_next_job() {
	while (!rebuild_jobs.is_empty()) {
		const RebuildJob job = rebuild_jobs[0];
		rebuild_jobs.remove_at(0);
		GodotiteBuilder *builder = Object::cast_to<GodotiteBuilder>(ObjectDB::get_instance(job.builder));
		// What build_dag() checks before it starts; a build that never starts emits no signal to wait for.
		if (builder == nullptr || !builder->is_inside_tree() || GodotiteBuilder::to_array_mesh(builder->resolve_source_mesh()).is_null()) {
			rebuild_unbuilt.push_back(job.label + " (the build failed; see the Output panel)");
			continue;
		}
		builder->connect("build_finished", callable_mp(this, &GodotiteEditorPlugin::_rebuild_job_finished), CONNECT_ONE_SHOT);
		// Kept at the front of the queue until it reports back.
		rebuild_jobs.insert(0, job);
		builder->build_dag();
		return;
	}
	_rebuild_finish_scene();
}

void GodotiteEditorPlugin::_rebuild_job_finished(const Dictionary &p_built) {
	if (!rebuild_jobs.is_empty()) {
		const RebuildJob job = rebuild_jobs[0];
		rebuild_jobs.remove_at(0);
		GodotiteLOD *lod = Object::cast_to<GodotiteLOD>(ObjectDB::get_instance(job.lod));
		if (lod == nullptr || lod->is_dag_missing()) {
			rebuild_unbuilt.push_back(job.label + " (the build failed; see the Output panel)");
		} else {
			rebuild_built++;
		}
	}
	// Not from inside the builder's signal: the next build starts on a clean stack.
	_call_next_frame(callable_mp(this, &GodotiteEditorPlugin::_rebuild_next_job));
}

void GodotiteEditorPlugin::_rebuild_finish_scene() {
	EditorInterface::get_singleton()->mark_scene_as_unsaved();
	EditorInterface::get_singleton()->save_scene();
	_rebuild_next_scene();
}

void GodotiteEditorPlugin::_rebuild_done() {
	rebuild_running = false;
	String message = vformat("Built %d DAG(s).", rebuild_built);
	if (!rebuild_unbuilt.is_empty()) {
		message += "\n\nNot built:\n" + String("\n").join(rebuild_unbuilt);
	}
	_tell("Rebuild Missing DAGs", message);
}

// --- Find Unused DAGs ---
// DAG files no saved scene, resource or script refers to, by path or by UID: left behind by deleted
// scenes, builders or LOD nodes. Every DAG can be rebuilt, so deleting one by mistake costs only the
// build.

void GodotiteEditorPlugin::_find_unused_dags() {
	const HashSet<String> referenced = GodotiteProject::referenced_strings();
	const Vector<String> dags = GodotiteProject::dag_files();
	HashMap<String, Vector<String>> by_uid;
	for (const String &path : dags) {
		by_uid[GodotiteProject::uid_text(path)].push_back(path);
	}
	Vector<String> unused;
	Vector<String> lines;
	uint64_t total = 0;
	for (const String &path : dags) {
		if (referenced.has(path)) {
			continue;
		}
		// Used by its UID, unless another file has the same UID (a copy, or a file Godot re-saved at an
		// old path) and is the one the scene names by path.
		const String uid = GodotiteProject::uid_text(path);
		if (!uid.is_empty() && referenced.has(uid)) {
			bool other_by_path = false;
			for (const String &other : by_uid[uid]) {
				if (other != path && referenced.has(other)) {
					other_by_path = true;
				}
			}
			if (!other_by_path) {
				continue;
			}
		}
		Ref<FileAccess> file = FileAccess::open(path, FileAccess::READ);
		const uint64_t size = file.is_valid() ? file->get_length() : 0;
		unused.push_back(path);
		total += size;
		lines.push_back(vformat("%s (%s)", path, String::humanize_size(size)));
	}
	if (unused.is_empty()) {
		_tell("Find Unused DAGs", "Every DAG file is used.");
		return;
	}
	unused_paths = unused;
	_ask("Find Unused DAGs", vformat("%d DAG file(s), %s, are not used by any saved scene, resource or script. Only saved files are searched: save open scenes first.\n\n%s", unused.size(), String::humanize_size(total), String("\n").join(lines)), "Delete", callable_mp(this, &GodotiteEditorPlugin::_delete_confirmed));
}

void GodotiteEditorPlugin::_delete_confirmed() {
	for (const String &path : unused_paths) {
		DirAccess::remove_absolute(path);
	}
	EditorInterface::get_singleton()->get_resource_filesystem()->scan();
	print_line(vformat("Godotite: deleted %d unused DAG file(s)", unused_paths.size()));
	unused_paths.clear();
}

// --- helpers and dialogs ---

void GodotiteEditorPlugin::_collect_nodes(Node *p_node, Vector<Node *> &r_into) {
	r_into.push_back(p_node);
	for (int i = 0; i < p_node->get_child_count(); i++) {
		_collect_nodes(p_node->get_child(i), r_into);
	}
}

void GodotiteEditorPlugin::_call_next_frame(const Callable &p_callable) {
	get_tree()->connect("process_frame", p_callable, CONNECT_ONE_SHOT);
}

void GodotiteEditorPlugin::_tell(const String &p_title, const String &p_text) {
	_show(memnew(AcceptDialog), p_title, p_text);
}

void GodotiteEditorPlugin::_ask(const String &p_title, const String &p_text, const String &p_action, const Callable &p_on_confirmed) {
	ConfirmationDialog *dialog = memnew(ConfirmationDialog);
	dialog->set_ok_button_text(p_action);
	dialog->connect("confirmed", p_on_confirmed);
	_show(dialog, p_title, p_text);
}

void GodotiteEditorPlugin::_show(AcceptDialog *p_dialog, const String &p_title, const String &p_text) {
	p_dialog->set_title(p_title);
	p_dialog->set_text(p_text);
	p_dialog->set_autowrap(true);
	p_dialog->set_min_size(Size2i(640, 0));
	p_dialog->connect("visibility_changed", callable_mp(this, &GodotiteEditorPlugin::_dialog_visibility_changed).bind(p_dialog->get_instance_id()));
	EditorInterface::get_singleton()->get_base_control()->add_child(p_dialog);
	p_dialog->popup_centered();
}

void GodotiteEditorPlugin::_dialog_visibility_changed(ObjectID p_dialog) {
	Window *dialog = Object::cast_to<Window>(ObjectDB::get_instance(p_dialog));
	if (dialog != nullptr && !dialog->is_visible()) {
		dialog->queue_free();
	}
}

void godotite_register_editor_plugin() {
	EditorPlugins::add_by_type<GodotiteEditorPlugin>();
}

#endif // TOOLS_ENABLED
