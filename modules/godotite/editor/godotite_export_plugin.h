/**************************************************************************/
/*  godotite_export_plugin.h                                              */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

#pragma once

#ifdef TOOLS_ENABLED

// Ported from godotite_export.gd (the demo-folder logic is dropped: the module has no demo)

#include "core/templates/hash_set.h"
#include "editor/export/editor_export_plugin.h"

class ArrayMesh;
class GodotiteDAG;

// Exports the DAG files exported scenes refer to, and strips the debug channel from every GodotiteDAG
// in an exported game.
//
// A GodotiteLOD refers to its DAG file by UID (GodotiteLOD::dag_file) rather than as a dependency, so
// that a missing file does not break its scene; Godot therefore does not know to export it. Every DAG
// an exported scene refers to, and that the export would otherwise leave out (exporting selected
// scenes or resources), is added here.
//
// The cluster meshes carry their debug data (material tag, cluster hue, level, error) in a custom
// vertex channel, 4 bytes per vertex, ~7% of a DAG's VRAM. Only the debug views read it, and a game has
// no use for them, so exports leave it out; the project keeps it, so the editor's debug views still
// work. The DAG's own resource file is left as it is; only what goes into the export changes.
class GodotiteExportPlugin : public EditorExportPlugin {
	GDCLASS(GodotiteExportPlugin, EditorExportPlugin);

public:
	// Where a DAG added to an export is written on its way into it.
	static constexpr const char *STAGING_FOLDER = "res://.godot/godotite_export/";
	// Changes whenever what _customize_resource() produces would change, so Godot's export cache knows:
	// files it customized before are otherwise reused as they were.
	static constexpr uint64_t CUSTOMIZATION_HASH = 3;

private:
	// Every file the export takes, and every DAG file its scenes refer to.
	HashSet<String> exported;
	HashSet<String> wanted;

	static Ref<ArrayMesh> _strip_mesh(const Ref<ArrayMesh> &p_mesh, int p_channel);
	static PackedVector3Array _renudge(const PackedVector3Array &p_positions);

protected:
	virtual String get_name() const override;
	virtual void _export_file(const String &p_path, const String &p_type, const HashSet<String> &p_features) override;
	virtual bool _begin_customize_resources(const Ref<EditorExportPlatform> &p_platform, const Vector<String> &p_features) override;
	virtual Ref<Resource> _customize_resource(const Ref<Resource> &p_resource, const String &p_path) override;
	virtual uint64_t _get_customization_configuration_hash() const override;
	virtual void _end_customize_resources() override;

public:
	// A copy of p_dag whose cluster meshes lack the debug channel, or null if it has none to strip.
	static Ref<GodotiteDAG> strip_debug(const Ref<GodotiteDAG> &p_dag);
};

#endif // TOOLS_ENABLED
