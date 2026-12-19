/**************************************************************************/
/*  godotite_validate.h                                                   */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

#pragma once

// Ported from tools/godotite_validate.gd

#include "build/godotite_mesh.h"
#include "godotite_dag.h"

#include "core/math/vector3.h"
#include "core/string/ustring.h"
#include "core/templates/local_vector.h"

class GodotiteLOD;

// Checks a built GodotiteDAG for correctness, and reports PASS or FAIL.
//
// What the Validate DAG button on a GodotiteLOD runs. The checks: the hierarchy's structure; that
// error never decreases towards the root; that every selection from a range of thresholds and view
// points draws each part of the mesh exactly once; that the three ways of selecting agree; that
// incremental selection does not drift; and that no selection leaves cracks between clusters.
//
// Everything works from the GodotiteDAG resource and the cluster meshes alone, with no builder
// state, so validation runs after a scene reload as well as straight after a build.
//
// The GDScript ran one check per frame (await). Here step() does the same: it announces a check on
// one call and runs it on the next, so the editor draws the line before the check blocks. Drive it
// from the main thread until it returns false, then read get_report().
//
// These existed as throwaway scripts written fresh for each phase, and every one of them was thrown
// away afterwards. That cost real time: four separate metrics in this project measured the wrong
// thing and each was only caught by writing another ad hoc script to cross-check the first. The
// lesson each time was the same: one metric is not evidence. So the structural checks here are
// deliberately redundant with each other, and the cut is verified by two independent selectors that
// must agree.
class GodotiteValidate {
public:
	// The distance within which two positions count as the same vertex: the builder's WELD_TOLERANCE.
	static constexpr float BOUNDARY_WELD_TOLERANCE = GodotiteMesh::WELD_TOLERANCE;

private:
	// Tolerance for comparing positions and errors.
	static constexpr double EPSILON = 1e-4;
	// Drawn triangles checked at once by the crack check. An edge table takes some 200 bytes per
	// triangle drawn, so a batch stays near a gigabyte.
	static constexpr int64_t CRACK_BATCH_TRIANGLES = 5000000;

	enum Check {
		CHECK_STRUCTURE,
		CHECK_MONOTONICITY,
		CHECK_CUT_VALIDITY,
		CHECK_SELECTORS_AGREE,
		CHECK_INCREMENTAL_AGREES,
		CHECK_INCREMENTAL_DRIFT,
		CHECK_NO_CRACKS,
		CHECK_GEOMETRY_REPORT,
	};

	GodotiteLOD *lod = nullptr;
	Ref<GodotiteDAG> dag;
	bool deep = true;

	LocalVector<String> lines;
	int failures = 0;
	int step_count = 0;
	int next_step = 0;
	bool announced = false;
	bool finished = false;
	String report;

	String step_name(int p_step) const;
	int run_check(int p_step);

	int check_structure();
	int check_monotonicity();
	int check_cut_validity();
	int check_selectors_agree();
	int check_incremental_agrees();
	int check_incremental_drift();
	int check_no_cracks();
	int report_geometry();

	void section(const String &p_name, const LocalVector<String> &p_problems, const String &p_summary);
	String verdict() const;

	Vector3 orbit_point(double p_t, double p_distance) const;
	void sweep_points(LocalVector<Vector3> &r_points) const;
	void cut_bits(LocalVector<uint8_t> &r_bits) const;
	void path_crossings(int &r_lowest, int &r_highest) const;

public:
	// A validation that has not started. p_lod must outlive it and be in the tree with its DAG bound.
	GodotiteValidate(GodotiteLOD *p_lod, bool p_deep = true);

	// Does one slice of work (announce a check, or run it). Returns true while more remains.
	bool step();
	bool is_finished() const { return finished; }
	// The report, headed PASS or FAIL; valid once step() has returned false.
	String get_report() const { return report; }

	// Runs every check in one go, with no frame between them.
	static String validate(GodotiteLOD *p_lod, bool p_deep = true);
};
