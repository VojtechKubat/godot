/**************************************************************************/
/*  register_types.cpp                                                    */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

#include "register_types.h"

#include "build/godotite_build_job.h"
#include "godotite_dag.h"
#include "godotite_lod.h"

#include "core/object/class_db.h"

void initialize_godotite_module(ModuleInitializationLevel p_level) {
	if (p_level == MODULE_INITIALIZATION_LEVEL_SCENE) {
		GodotiteLOD::register_project_settings();
		GDREGISTER_CLASS(GodotiteDAG);
		GDREGISTER_CLASS(GodotiteLOD);
		GDREGISTER_CLASS(GodotiteBuildJob);
	}
}

void uninitialize_godotite_module(ModuleInitializationLevel p_level) {
}
