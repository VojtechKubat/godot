/**************************************************************************/
/*  godotite_cells.h                                                      */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

#pragma once

#include "godotite_clustering.h"
#include "godotite_common.h"
#include "godotite_dag_builder.h"
#include "godotite_mesh.h"
#include "godotite_simplifier.h"

#include "core/string/ustring.h"
#include "core/templates/local_vector.h"

class GodotiteBuildProgress;

// The `partial class GodotiteMesh` members of GodotiteCells.cs (pinned, global_position, CellPlan,
// plan_cells, sub_mesh, MeshPart, export_positions, assemble ...) are declared in godotite_mesh.h
// and DEFINED in godotite_cells.cpp, together with GodotiteCellBuild below.

// Ported from GodotiteCells.cs
/**
 * The chunked build, for meshes too large to build whole: build memory then follows the size of a
 * cell rather than of the mesh. The same shape as Nexus's out-of-core multi-triangulation builds.
 *
 * 1. A pre-pass over the source arrays welds positions over the whole mesh and splits the
 *    triangles into cells of at most cell_triangles, halving along the longest axis of their
 *    centroids. Positions used by more than one cell are the border.
 * 2. Each cell in turn is parsed as a mesh of its own, its border positions pinned: the simplifier
 *    and small-piece dropping treat them as a cluster interface, so they never move. The cell is
 *    built down to a sixteenth of its triangles (CELL_REDUCTION); its clusters are baked as they
 *    are made, and only its top level, with the data of the positions that level uses, outlives it.
 * 3. The band, every triangle touching a border position, is parsed once, for the border
 *    positions' quadrics, seams and corners exactly as the whole mesh would give them.
 * 4. The merge assembles one mesh from the cells' top levels and the band, and builds on to the
 *    root as an unchunked build would. The cell borders are free from here.
 *
 * Deterministic like the rest: cells are built in order.
 *
 * OWNERSHIP: build() creates and frees the cell meshes, the band mesh, the merged mesh and the
 * clustering objects it makes. The GodotiteDagBuilder it makes through the new_dag callback is
 * handed to the caller by the publish callback, which takes ownership.
 */
class GodotiteCellBuild {
public:
	/** Each cell is built down to this fraction of its triangles before the merge, so the
	 * merged mesh holds about this fraction of the source. */
	static constexpr int CELL_REDUCTION = 16;

	typedef GodotiteSimplifier::Triangle Triangle;

	// The C# Func<GodotiteMesh, GodotiteClustering> / Func<GodotiteMesh, GodotiteDag> / Action<GodotiteDag>
	// delegates, as plain function pointers sharing one userdata pointer.
	/** Returns a new heap GodotiteClustering (memnew) for the cell, configured; build() deletes it. */
	typedef GodotiteClustering *(*NewClusteringFunc)(void *p_userdata, GodotiteMesh *p_cell);
	/** Returns a new heap GodotiteDagBuilder (memnew) for the cell, configured; called once. */
	typedef GodotiteDagBuilder *(*NewDagFunc)(void *p_userdata, GodotiteMesh *p_cell);
	/** Hands the DAG to the builder as soon as it exists, so the main thread bakes clusters
	 * while the cells are still building. The receiver takes ownership. */
	typedef void (*PublishFunc)(void *p_userdata, GodotiteDagBuilder *p_dag);

	int cell_triangles = 4000000;
	float attribute_weight = 0.0f;
	float uv_distortion_weight = 0.0f;
	bool include_tangents = false;
	float custom_weight = 0.0f;
	float color_weight = 0.0f;
	NewClusteringFunc new_clustering = nullptr;
	NewDagFunc new_dag = nullptr;
	PublishFunc publish = nullptr;
	void *callback_userdata = nullptr;

	GodotiteCellBuild(GodotiteMesh *p_source, GodotiteBuildProgress *p_progress) :
			source(p_source), progress(p_progress) {}

	/** Runs the whole chunked build. Failure is reported through progress->fail(). */
	void build();

private:
	GodotiteMesh *source = nullptr; // not owned
	GodotiteBuildProgress *progress = nullptr; // not owned
	GodotiteDagBuilder *dag = nullptr; // created for the first cell, owned by the publish receiver

	/** A cell's leaf clusters, made on the DAG, which is created for the first cell. Its own
	 * method so the clustering and adjacency are unreachable once it returns. Deletes the
	 * clustering. r_bridging receives whether the cell's clustering used bridging. */
	LocalVector<GodotiteDagBuilder::Cluster *> leaves(GodotiteMesh *p_cell, const String &p_label, bool &r_bridging);

	/** The border positions' data, from the band. Its own method so the band's mesh is
	 * freed (memdelete) once it returns. */
	GodotiteMesh::MeshPart border_part(const GodotiteMesh::CellPlan &p_plan);

	/** source->sub_mesh(...) with this build's weights. Caller owns the result. */
	GodotiteMesh *parse(const GodotiteMesh::CellPlan &p_plan, const LocalVector<int> &p_triangles);

	/** The triangle with positions and corners renumbered to the whole mesh's numbering. */
	static Triangle renumber(const Triangle &p_tri, const LocalVector<int> &p_positions, const LocalVector<int> &p_corners);
};
