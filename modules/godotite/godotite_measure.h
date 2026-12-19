/**************************************************************************/
/*  godotite_measure.h                                                    */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

#pragma once

// Ported from tools/godotite_measure.gd

#include "godotite_dag.h"

#include "core/math/vector2.h"
#include "core/math/vector3.h"
#include "core/math/vector3i.h"
#include "core/string/ustring.h"
#include "core/templates/hash_map.h"
#include "core/templates/local_vector.h"

class GodotiteLOD;

// Measures how far a GodotiteLOD's drawn clusters really look from full detail, in pixels.
//
// What the Measure Error button on a GodotiteLOD runs: a sweep tries a range of error thresholds
// from a view point and reports, for each, the measured error and what it cost in triangles and
// draw calls, so a threshold can be chosen from numbers.
//
// The deviation is measured geometrically, from the meshes drawn: for every vertex of the
// full-detail surface, the distance to the closest point on the surface the cut draws, divided by
// the distance to the camera and scaled by the projection.
//
// `error_threshold` is a promise: "no cluster will show more than T pixels of error". Nothing has
// ever checked whether the promise is kept. The DAG's own stored error cannot check it, since that is
// the number making the claim, so the deviation here is measured GEOMETRICALLY, from the meshes that
// shipped, with no reference to any error value the builder computed.
//
// Direction matters and the obvious one is wrong. Measuring from CUT vertices to the source surface
// always reports ~0, because collapses snap to existing vertices: every cut vertex IS a source vertex
// and sits exactly on it. The error lives in the surface between those vertices, which is only
// visible from the other side: source detail that the coarse surface no longer passes through.
//
// The GDScript swept one threshold per frame (await). Here step() does the same: one call announces
// a threshold, the next measures it. Drive it from the main thread until it returns false, then read
// get_report().
class GodotiteMeasure {
public:
	// The camera the pixel figures are quoted against. Pixel error is meaningless without one, so it
	// is stated and reported rather than read from whatever viewport happens to exist.
	static constexpr double REFERENCE_HEIGHT = 1080.0;
	// The reference camera's vertical field of view, Godot's Camera3D default.
	static constexpr double REFERENCE_FOV = 75.0;

	// `height / (2 * tan(fov / 2))`, the same formula as GodotiteLOD::screen_error_scale(). Derived
	// rather than written as a literal, so it cannot drift from that function. Works out at ~704.
	static double reference_screen_scale();

	// One measurement of a cut: how far it sits from full detail, and what it cost.
	struct Deviation {
		// World-space distance from the full-detail surface to the drawn surface.
		double max_world = 0.0;
		double mean_world = 0.0;
		// The same distances converted to pixels using each sample's own camera distance, so a far
		// cluster is not penalised for errors the viewer cannot resolve.
		double max_pixels = 0.0;
		double mean_pixels = 0.0;
		double p95_pixels = 0.0;
		// How far the drawn surface's TEXTURE has slid, in UV units. Reported as median and p95, never
		// as max or mean: absolute-UV comparison is confounded at a seam, where a reference point on
		// one side matches a triangle on the other and the wrap registers as a near-maximal error.
		double uv_median = 0.0;
		double uv_p95 = 0.0;

		int64_t clusters = 0;
		int64_t surfaces = 0;
		int64_t triangles = 0;
		// Full-detail vertices measured.
		int64_t samples = 0;
	};

private:
	// Cells per axis in the lookup grid over drawn triangles. Rebuilt per cut.
	static constexpr int GRID_DIM = 48;
	// Guard against a pathological search on a degenerate cut.
	static constexpr int MAX_RING = 24;

	// One worker thread's share of a measurement: the reference points start..end, and what it found.
	struct Part {
		int64_t start = 0;
		int64_t end = 0;
		double max_world = 0.0;
		double world_sum = 0.0;
		LocalVector<float> pixel_distances;
		LocalVector<float> uv_errors;
	};

	enum Phase {
		PHASE_SETUP,
		PHASE_ANNOUNCE,
		PHASE_RUN,
		PHASE_DONE,
	};

	// A cut already measured, so a threshold that selects the same one reuses its result.
	struct Measured {
		LocalVector<int32_t> cut;
		Deviation result;
	};

	GodotiteLOD *lod = nullptr;
	Ref<GodotiteDAG> dag;
	LocalVector<double> thresholds;
	Vector3 view_point;
	int max_samples = 0;

	Phase phase = PHASE_SETUP;
	int next_threshold = 0;
	double saved_threshold = 0.0;
	LocalVector<Vector3> reference_points;
	LocalVector<Vector2> reference_uvs;
	LocalVector<Measured> measured;
	LocalVector<String> lines;
	String report;

	static String ordinal(int p_n);
	static void reference_points_of(GodotiteLOD *p_lod, int p_stride, LocalVector<Vector3> &r_points, LocalVector<Vector2> &r_uvs);
	static void drawn_triangles(GodotiteLOD *p_lod, LocalVector<Vector3> &r_corners, LocalVector<Vector2> &r_uvs);
	static void build_grid(const LocalVector<Vector3> &p_corners, double p_cell_size, HashMap<Vector3i, Vector2i> &r_runs, LocalVector<int32_t> &r_triangles);
	static double closest_distance(const Vector3 &p_point, const LocalVector<Vector3> &p_corners, const HashMap<Vector3i, Vector2i> &p_runs, const LocalVector<int32_t> &p_triangles, const LocalVector<Vector4> &p_bounds, double p_cell_size, int32_t &r_hit);
	static double point_triangle_distance(const Vector3 &p_point, const Vector3 &p_a, const Vector3 &p_b, const Vector3 &p_c);
	static Vector3 barycentric(const Vector3 &p_point, const Vector3 &p_a, const Vector3 &p_b, const Vector3 &p_c);

	void setup();
	void finish();

public:
	// A sweep of p_thresholds from p_view_point. p_max_samples caps the full-detail vertices measured
	// (0 for all), evenly spaced; a capped run can only understate the max. Restores the LOD's
	// threshold afterwards but leaves a cut selected.
	GodotiteMeasure(GodotiteLOD *p_lod, const LocalVector<double> &p_thresholds, const Vector3 &p_view_point, int p_max_samples = 0);

	// Does one slice of work (announce a threshold, or measure it). Returns true while more remains.
	bool step();
	bool is_finished() const { return phase == PHASE_DONE; }
	// The report; valid once step() has returned false.
	String get_report() const { return report; }

	// Distances from each reference point to the currently drawn surface. p_reference_uvs may be
	// empty (or a different size from the points) to skip the texture measurement.
	static Deviation measure(GodotiteLOD *p_lod, const LocalVector<Vector3> &p_reference_points, const Vector3 &p_view_point, const LocalVector<Vector2> &p_reference_uvs);
};
