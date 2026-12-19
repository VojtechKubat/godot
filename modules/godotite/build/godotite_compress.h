/**************************************************************************/
/*  godotite_compress.h                                                   */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

#pragma once

#include "godotite_common.h"
#include "godotite_mesh.h"

#include "core/math/vector2i.h"
#include "core/math/vector3.h"
#include "core/math/vector3i.h"
#include "core/string/ustring.h"
#include "core/templates/hash_map.h"
#include "core/templates/local_vector.h"
#include "core/variant/array.h"
#include "scene/resources/material.h"
#include "scene/resources/mesh.h"

// Ported from GodotiteCompress.cs (C# static class: only static members, never instantiated)
/**
 * Rebuilds a finished DAG's cluster meshes with Godot's vertex compression
 * (ARRAY_FLAG_COMPRESS_ATTRIBUTES) without opening cracks between clusters.
 *
 * Godot stores a compressed position as three 16-bit fractions of its surface's bounding box, and
 * truncates rather than rounds. A vertex shared by two clusters is quantized in each one's own
 * box, so the two can decode a step apart: a hairline crack. Three things close it:
 * * Aligned boxes: each cluster's box is a cube, a power of two in size, its origin a whole
 *   number of its own steps (size / 65535) from a grid corner below the whole DAG, and forced on
 *   every surface by two unused vertices at its corners.
 * * Snapping: every vertex is moved onto the lattice of the largest compressed box it appears
 *   in, then nudged up by half the smallest box's step.
 * * A margin, the whole DAG's step, round every box, so snapping never moves a vertex out.
 * * A cap (MAX_BOX_OVER_MEDIAN) and a floor (MIN_BOX_UNDER_MEDIAN) on the boxes compressed.
 *
 * Vertices are matched by the builder's weld key, not their exact bits. Main thread only: it
 * reads and rebuilds engine meshes.
 */
class GodotiteCompress {
public:
	/** Compresses the cluster meshes in place (p_meshes is an Array of Ref<ArrayMesh>; non-mesh
	 * entries are skipped). Returns (x = how many clusters were left uncompressed for their
	 * size, y = how many surfaces for their normals or tangents). Vector2i(0, 0) when there is
	 * nothing to compress. */
	// C#: CompressMeshes
	static Vector2i compress_meshes(const Array &p_meshes);

private:
	GodotiteCompress() {}

	static constexpr double LEVELS = 65535.0;

	/** Largest box compressed, in median cluster boxes. */
	static constexpr double MAX_BOX_OVER_MEDIAN = 4.0;

	/** Smallest box compressed, as a fraction of the median (compressed boxes span at most 64x). */
	static constexpr double MIN_BOX_UNDER_MEDIAN = 16.0;

	/** A position relative to the grid's corner, in double. (C# record struct Vector3D.) */
	struct Vector3D {
		double x = 0.0, y = 0.0, z = 0.0;
		Vector3D() {}
		Vector3D(double p_x, double p_y, double p_z) :
				x(p_x), y(p_y), z(p_z) {}
	};

	/** C# tuple (Vector3 Origin, double Size). */
	struct AlignedBoxResult {
		Vector3 origin;
		double size = 0.0;
	};

	/** C# tuple (double Largest, double Smallest, Vector3 First): the largest and smallest
	 * compressed box a vertex appears in, and its first position seen. */
	struct BoxExtent {
		double largest = 0.0;
		double smallest = 0.0;
		Vector3 first;
	};

	/** C# tuple (Vector3 Nudged, Vector3 Exact): where a weld cell's vertices go, nudged in
	 * compressed clusters, the lattice point itself in the others. */
	struct Snapped {
		Vector3 nudged;
		Vector3 exact;
	};

	/** The weld key is a Vector3i (the C# used an (int, int, int) tuple); Vector3i has hash(). */
	typedef HashMap<Vector3i, BoxExtent> BoxMap;
	typedef HashMap<Vector3i, Snapped> SnapMap;

	/** The builder's weld key (GodotiteMesh::weld_positions): std::round of p / WELD_TOLERANCE
	 * per axis (away from zero). */
	static Vector3i key(const Vector3 &p_p);

	/** The smallest power of two at least `extent` (extent clamped to >= 1e-6). */
	static double box_size(double p_extent);

	/** A cube holding [min, max] plus margin, a power of two in size, its origin a whole number of
	 * its steps from the grid's corner. */
	static AlignedBoxResult aligned_box(const Vector3 &p_min, const Vector3 &p_max, double p_margin, const Vector3D &p_grid);

	/** Rebuilds one cluster mesh; returns how many of its surfaces had to stay uncompressed
	 * because their normals or tangents did not survive the encoding. */
	static int rebuild(const Ref<ArrayMesh> &p_mesh, const Vector3 &p_origin, double p_size, const SnapMap &p_snapped,
			bool p_compress);

	/** Clears the mesh's surfaces and re-adds them from p_arrays, snapped and (where
	 * p_compressed[s]) padded with the two corner vertices and flagged for compression. Custom
	 * channel formats are re-derived from p_formats. */
	static void add_surfaces(const Ref<ArrayMesh> &p_mesh, const LocalVector<Array> &p_arrays,
			const LocalVector<int64_t> &p_formats, const LocalVector<String> &p_names,
			const LocalVector<Ref<Material>> &p_materials, const LocalVector<bool> &p_compressed,
			const Vector3 &p_origin, double p_size, const SnapMap &p_snapped);

	/**
	 * Godot encodes a compressed vertex's normal and tangent as one rotation, through
	 * Basis.get_axis_angle, which treats a near-symmetric basis as singular and decodes it
	 * imprecisely. Tangents of such vertices are turned about the normal, a degree at a time (up to
	 * 45), until the basis is clear of it. Edits the array's tangent entry in place.
	 */
	static void steer_tangents(Array &r_arrays);

	/** Whether Godot's encoding would take the basis for a singular one, with twice its
	 * tolerance (0.02). */
	static bool near_singular(const Vector3 &p_n, const Vector3 &p_t);

	/** Whether every normal and tangent of `before` decodes within ~2.5 degrees (dot >= 0.999) in
	 * `after`, and every tangent keeps its binormal sign. */
	static bool survives_encoding(const Array &p_before, const Array &p_after);

	/** `p` moved onto the lattice of multiples of `step` from the grid's corner, plus `nudge` on
	 * every axis. C# Math.Round(double) is banker's rounding (half to even): use std::nearbyint
	 * (default rounding mode is half-even), NOT std::round, to match. */
	static Vector3 snap(const Vector3 &p_p, const Vector3D &p_grid, double p_step, double p_nudge);

	static PackedVector3Array append(const PackedVector3Array &p_values, const Vector3 &p_a, const Vector3 &p_b);

	/** Two more entries in every per-vertex array but positions and indices, copies of the first,
	 * for the padding vertices. Per type: Vector3/Vector2/Color arrays +2 elements, Float32 and
	 * Byte arrays (4 values per vertex) +8 values. */
	static void pad_attributes(Array &r_arrays);
};
