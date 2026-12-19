/**************************************************************************/
/*  godotite_simplifier.cpp                                               */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

#include "godotite_simplifier.h"

#include "core/math/math_funcs.h"

#include <algorithm>

// Linear membership test: the neighbourhoods searched here are 6 to 12 entries, where a scan beats
// hashing (as the C# List.Contains did).
static _FORCE_INLINE_ bool _list_contains(const LocalVector<int> &p_list, int p_value) {
	for (uint32_t i = 0; i < p_list.size(); i++) {
		if (p_list[i] == p_value) {
			return true;
		}
	}
	return false;
}

// C# double.CompareTo: NaN sorts before everything and equals itself.
static _FORCE_INLINE_ int _compare_double(double p_a, double p_b) {
	if (p_a < p_b) {
		return -1;
	}
	if (p_a > p_b) {
		return 1;
	}
	if (p_a == p_b) {
		return 0;
	}
	bool a_nan = p_a != p_a;
	bool b_nan = p_b != p_b;
	return a_nan ? (b_nan ? 0 : -1) : 1;
}

// C#: Simplify
void GodotiteSimplifier::simplify(LocalVector<Triangle> &p_triangles, const LocalVector<Edge> &p_locked_edges,
		int p_target_count, Result &r_result) {
	r_result.triangles.clear();
	double max_error = 0.0;

	// Lookup sets built once, replacing what were linear scans over lockedEdges per candidate.
	EdgeKeySet locked_keys;
	HashSet<int> border_vertices;
	// Vertices pinned by a CLUSTER INTERFACE: a locked edge that is not a mesh boundary, so
	// another cluster holds the other side. These can never move or the two crack apart.
	// Vertices on a genuine mesh boundary are not in here and may slide along that boundary.
	HashSet<int> interface_vertices;
	for (uint32_t i = 0; i < p_locked_edges.size(); i++) {
		const Edge &locked = p_locked_edges[i];
		locked_keys.insert(locked.key);
		border_vertices.insert(locked.i0);
		border_vertices.insert(locked.i1);
		if (!mesh->mesh_boundary_edges.has(locked.key)) {
			interface_vertices.insert(locked.i0);
			interface_vertices.insert(locked.i1);
		}
	}
	// Positions a neighbouring cell of a chunked build shares (GodotiteMesh::pinned): fixed exactly
	// as a cluster interface is, though no locked edge need run through them.
	if (mesh->pinned.size() > 0) {
		auto pin = [&](int p_v) {
			if (mesh->pinned[p_v]) {
				border_vertices.insert(p_v);
				interface_vertices.insert(p_v);
			}
		};
		for (uint32_t i = 0; i < p_triangles.size(); i++) {
			const Triangle &tri = p_triangles[i];
			pin(tri.i0);
			pin(tri.i1);
			pin(tri.i2);
		}
	}

	// Locked edges that may nonetheless collapse, because they bound the mesh rather than a
	// neighbouring cluster. Off by default: measured, this is the largest single source of
	// visible error in the system, because it pulls outlines inward for free.
	EdgeKeySet coarsenable_keys;
	// Who each outline vertex continues to ALONG the outline. Pricing a boundary collapse needs
	// the neighbour the outline carries on to, not just the edge being collapsed.
	NeighbourMap boundary_neighbours;
	if (coarsen_mesh_boundaries) {
		for (uint32_t i = 0; i < p_locked_edges.size(); i++) {
			const Edge &locked = p_locked_edges[i];
			if (!mesh->mesh_boundary_edges.has(locked.key)) {
				continue;
			}
			if (!interface_vertices.has(locked.i0) && !interface_vertices.has(locked.i1)) {
				coarsenable_keys.insert(locked.key);
			}
			add_neighbour(boundary_neighbours, locked.i0, locked.i1);
			add_neighbour(boundary_neighbours, locked.i1, locked.i0);
		}
	}

	// Triangles by slot, edited in place. `order` is the live triangles in output order, and
	// `position_of` each slot's place in it, -1 once removed; see the class summary.
	Triangle *slots = p_triangles.ptr();
	const int slot_count = (int)p_triangles.size();
	LocalVector<int> order;
	order.reserve(slot_count);
	LocalVector<int> position_of;
	position_of.resize(slot_count);
	for (int t = 0; t < slot_count; t++) {
		order.push_back(t);
		position_of[t] = t;
	}

	NeighbourMap vertex_to_tris;
	for (int t = 0; t < slot_count; t++) {
		add_vertex_tri(vertex_to_tris, slots[t].i0, t);
		add_vertex_tri(vertex_to_tris, slots[t].i1, t);
		add_vertex_tri(vertex_to_tris, slots[t].i2, t);
	}

	// Seam curves: who each seam vertex continues to along a seam, for pricing a collapse along
	// one by how far the curve moves (outline_deviation).
	NeighbourMap seam_neighbours = seam_curves(slots, slot_count);

	LocalVector<Edge> candidates;
	candidates.reserve(slot_count * 3);
	// Each interior edge is reached from both of its triangles. Its cost is identical either way
	// (every term is a commutative sum, a symmetric distance, or a minimum over both directions)
	// so the second visit reuses the first result instead of evaluating both endpoints' position
	// and UV quadrics again. Costing candidates was half the simplifier's time before this.
	//
	// Both visits still become candidates: they traverse the edge in opposite directions, and
	// the endpoint tie-breaks read that order, so dropping one could change which collapses
	// happen.
	EdgeCostMap costs;
	costs.reserve(slot_count * 2);
	for (int t = 0; t < slot_count; t++) {
		const Triangle tri = slots[t];
		add_candidate(candidates, costs, tri.i0, tri.i1, locked_keys, coarsenable_keys, boundary_neighbours, seam_neighbours);
		add_candidate(candidates, costs, tri.i1, tri.i2, locked_keys, coarsenable_keys, boundary_neighbours, seam_neighbours);
		add_candidate(candidates, costs, tri.i2, tri.i0, locked_keys, coarsenable_keys, boundary_neighbours, seam_neighbours);
	}

	// Total order: error, then edge key. Sorting on error alone leaves equal-cost edges (and a
	// flat region yields them by the thousand at cost 0) to whatever the sort implementation
	// happens to do, which differs between engines' sorts. Collapse order decides
	// the whole DAG, so the tie has to be broken by geometry.
	// (The two visits of one edge tie on both error and key: they are the same cost, and std::sort,
	// like the C# List.Sort, leaves their relative order unspecified.)
	std::sort(candidates.ptr(), candidates.ptr() + candidates.size(), [](const Edge &p_a, const Edge &p_b) {
		int by_error = _compare_double(p_a.error, p_b.error);
		if (by_error != 0) {
			return by_error < 0;
		}
		return p_a.key < p_b.key;
	});

	LocalVector<int> affected; // Copy of the removed vertex's triangle list: that list is erased below.
	for (uint32_t ci = 0; ci < candidates.size(); ci++) {
		const Edge candidate = candidates[ci];
		if ((int)order.size() <= p_target_count) {
			break;
		}
		if (is_equal_approx(mesh->positions[candidate.i0], mesh->positions[candidate.i1])) {
			continue;
		}

		bool border_i0 = border_vertices.has(candidate.i0);
		bool border_i1 = border_vertices.has(candidate.i1);
		bool seam_i0 = mesh->is_seam[candidate.i0];
		bool seam_i1 = mesh->is_seam[candidate.i1];

		int remove_index;
		int keep_index;
		// The line this edge runs along, if any: an outline it may coarsen, or a seam's curve.
		const NeighbourMap *line = line_of(candidate, coarsenable_keys, boundary_neighbours, seam_neighbours);

		if (border_i0 && border_i1) {
			// Refusing outright is right for a cluster interface and wrong for a mesh boundary:
			// along an outline there is no other side to tear away from.
			if (!coarsenable_keys.has(candidate.key)) {
				r_result.rejects[BOTH_BORDER]++;
				continue;
			}
			choose_cheaper_end(candidate, line, keep_index, remove_index);
		} else if (border_i0) {
			keep_index = candidate.i0;
			remove_index = candidate.i1;
		} else if (border_i1) {
			keep_index = candidate.i1;
			remove_index = candidate.i0;
		} else if (seam_i0 != seam_i1) {
			// Exactly one endpoint carries a discontinuity: keep that one. Only REMOVING a seam
			// vertex onto a non-seam one destroys anything; collapsing onto a seam is harmless,
			// and seam onto seam merely coarsens the curve.
			keep_index = seam_i0 ? candidate.i0 : candidate.i1;
			remove_index = seam_i0 ? candidate.i1 : candidate.i0;
		} else {
			choose_cheaper_end(candidate, line, keep_index, remove_index);
		}

		// The genuinely destructive case: erasing a discontinuity onto a position that has none.
		if (mesh->is_seam[remove_index] && !mesh->is_seam[keep_index]) {
			r_result.rejects[SEAM]++;
			continue;
		}
		if (!coarsen_seam_curves && seam_i0 && seam_i1) {
			r_result.rejects[SEAM]++;
			continue;
		}

		// The kept vertex must still be part of the live surface: the candidate list is built
		// once, so it can hold an edge whose endpoint an earlier collapse already removed.
		// Without this the vertex is resurrected and drags triangles onto a position no longer
		// in their neighbourhood: a direct source of long stretched and folded triangles.
		// (Map elements are individually allocated, so these pointers survive other inserts/erases.)
		LocalVector<int> *keep_tris = vertex_to_tris.getptr(keep_index);
		if (keep_tris == nullptr || keep_tris->size() == 0) {
			r_result.rejects[DEAD_VERTEX]++;
			continue;
		}
		LocalVector<int> *affected_ptr = vertex_to_tris.getptr(remove_index);
		if (affected_ptr == nullptr) {
			continue;
		}

		// Topological fold: a normal-flip test cannot see this case.
		if (!is_link_condition_met(keep_index, remove_index, vertex_to_tris, slots)) {
			r_result.rejects[LINK]++;
			continue;
		}

		Reject reason = FOLD;
		if (!is_collapse_valid(*affected_ptr, slots, remove_index, keep_index, reason)) {
			r_result.rejects[reason]++;
			continue;
		}

		r_result.rejects[APPLIED]++;
		max_error = MAX(max_error, Math::sqrt(MAX(candidate.error, 0.0)));

		affected = *affected_ptr;
		for (uint32_t k = 0; k < affected.size(); k++) {
			int t = affected[k];
			int corner = pick_corner(keep_index, slots[t], remove_index);
			slots[t].replace_vertex(remove_index, keep_index, corner);
		}
		for (uint32_t k = 0; k < affected.size(); k++) {
			int t = affected[k];
			if (!_list_contains(*keep_tris, t)) {
				keep_tris->push_back(t);
			}
		}
		vertex_to_tris.erase(remove_index);

		// Remove degenerate triangles from the live order by swap, as the list itself once was.
		degenerate.clear();
		for (uint32_t k = 0; k < affected.size(); k++) {
			int t = affected[k];
			if (slots[t].is_degenerate()) {
				degenerate.push_back(t);
			}
		}
		for (uint32_t k = 0; k < degenerate.size(); k++) {
			int t = degenerate[k];
			int idx = position_of[t];
			if (idx == -1) {
				continue; // listed twice under a vertex, and already removed
			}
			int last_idx = (int)order.size() - 1;
			if (idx != last_idx) {
				int swapped = order[last_idx];
				order[idx] = swapped;
				position_of[swapped] = idx;
			}
			order.resize(last_idx);
			position_of[t] = -1;

			remove_from_vertex(vertex_to_tris, slots[t].i0, t);
			remove_from_vertex(vertex_to_tris, slots[t].i1, t);
			remove_from_vertex(vertex_to_tris, slots[t].i2, t);
		}
	}

	r_result.triangles.reserve(order.size());
	for (uint32_t k = 0; k < order.size(); k++) {
		r_result.triangles.push_back(slots[order[k]]);
	}
	r_result.max_error = max_error;
}

void GodotiteSimplifier::choose_cheaper_end(const Edge &p_candidate, const NeighbourMap *p_line, int &r_keep_index,
		int &r_remove_index) const {
	// Weighed by the SAME rule that ordered the queue, the line's deviation included, or an edge
	// is queued at one cost and collapsed at another. Leaving the deviation out here was exactly
	// that: an outline edge was queued at the cheap direction, removing a vertex in a straight
	// run, and collapsed the other way, removing the corner at its end, a direction never
	// priced. On Sponza the courtyard floor, two triangles, lost one, half the floor, at an
	// error of 0.05; at 10 px a hole showed the ground below (GODOTITE.md step 22).
	if (direction_cost(p_candidate, p_candidate.i0, p_line) <= direction_cost(p_candidate, p_candidate.i1, p_line)) {
		r_keep_index = p_candidate.i0;
		r_remove_index = p_candidate.i1;
	} else {
		r_keep_index = p_candidate.i1;
		r_remove_index = p_candidate.i0;
	}
}

double GodotiteSimplifier::direction_cost(const Edge &p_candidate, int p_keep, const NeighbourMap *p_line) const {
	double cost = mesh->collapse_cost_onto(p_candidate.i0, p_candidate.i1, p_keep);
	if (p_line != nullptr) {
		double deviation = outline_deviation(p_keep == p_candidate.i0 ? p_candidate.i1 : p_candidate.i0, p_keep, *p_line);
		cost += deviation * deviation;
	}
	return cost;
}

const GodotiteSimplifier::NeighbourMap *GodotiteSimplifier::line_of(const Edge &p_edge, const EdgeKeySet &p_coarsenable_keys,
		const NeighbourMap &p_boundary_neighbours, const NeighbourMap &p_seam_neighbours) {
	if (p_coarsenable_keys.has(p_edge.key)) {
		return &p_boundary_neighbours;
	}
	const LocalVector<int> *along = p_seam_neighbours.getptr(p_edge.i0);
	return (along != nullptr && _list_contains(*along, p_edge.i1)) ? &p_seam_neighbours : nullptr;
}

void GodotiteSimplifier::add_candidate(LocalVector<Edge> &r_candidates, EdgeCostMap &r_costs, int p_i0, int p_i1,
		const EdgeKeySet &p_locked_keys, const EdgeKeySet &p_coarsenable_keys,
		const NeighbourMap &p_boundary_neighbours, const NeighbourMap &p_seam_neighbours) const {
	int64_t key = GodotiteMesh::edge_key(p_i0, p_i1);
	if (p_locked_keys.has(key) && !p_coarsenable_keys.has(key)) {
		return;
	}
	double error;
	const double *cached = r_costs.getptr(key);
	if (cached == nullptr) {
		Edge edge;
		edge.i0 = p_i0;
		edge.i1 = p_i1;
		edge.key = key;
		const NeighbourMap *line = line_of(edge, p_coarsenable_keys, p_boundary_neighbours, p_seam_neighbours);
		// Each direction whole, then the cheaper: the cheaper collapse plus the cheaper
		// deviation, taken apart, may belong to opposite directions (choose_cheaper_end).
		error = line == nullptr ? mesh->collapse_cost(p_i0, p_i1)
								: MIN(direction_cost(edge, p_i0, line), direction_cost(edge, p_i1, line));
		r_costs[key] = error;
	} else {
		error = *cached;
	}
	Edge edge;
	edge.i0 = p_i0;
	edge.i1 = p_i1;
	edge.key = key;
	edge.error = error;
	r_candidates.push_back(edge);
}

void GodotiteSimplifier::add_neighbour(NeighbourMap &r_map, int p_vertex, int p_neighbour) {
	r_map[p_vertex].push_back(p_neighbour);
}

GodotiteSimplifier::NeighbourMap GodotiteSimplifier::seam_curves(const Triangle *p_slots, int p_slot_count) const {
	NeighbourMap neighbours;
	// Per edge: the corners at its two ends in the first triangle seen, and whether another
	// triangle disagreed. Keyed in the order first seen, so the result does not depend on hashing.
	struct Seen {
		int low = 0, high = 0, a = 0, b = 0;
	};
	GodotiteMesh::EdgeKeyMap<Seen> first;
	LocalVector<int64_t> seam_keys;
	EdgeKeySet marked;

	auto visit = [&](int p_a, int p_ca, int p_b, int p_cb) {
		if (!mesh->is_seam[p_a] || !mesh->is_seam[p_b]) {
			return;
		}
		// Corners in the order of their positions, so both triangles compare like with like.
		if (p_a > p_b) {
			SWAP(p_a, p_b);
			SWAP(p_ca, p_cb);
		}
		int64_t key = GodotiteMesh::edge_key(p_a, p_b);
		const Seen *found = first.getptr(key);
		if (found == nullptr) {
			Seen s;
			s.low = p_a;
			s.high = p_b;
			s.a = p_ca;
			s.b = p_cb;
			first[key] = s;
			return;
		}
		if (marked.has(key)) {
			return;
		}
		if (mesh->corner_gap(found->a, p_ca) > SEAM_CORNER_GAP || mesh->corner_gap(found->b, p_cb) > SEAM_CORNER_GAP) {
			marked.insert(key);
			seam_keys.push_back(key);
		}
	};

	for (int t = 0; t < p_slot_count; t++) {
		const Triangle tri = p_slots[t];
		visit(tri.i0, tri.c0, tri.i1, tri.c1);
		visit(tri.i1, tri.c1, tri.i2, tri.c2);
		visit(tri.i2, tri.c2, tri.i0, tri.c0);
	}
	for (uint32_t k = 0; k < seam_keys.size(); k++) {
		const Seen &s = first[seam_keys[k]];
		add_neighbour(neighbours, s.low, s.high);
		add_neighbour(neighbours, s.high, s.low);
	}
	return neighbours;
}

double GodotiteSimplifier::outline_deviation(int p_remove, int p_keep, const NeighbourMap &p_boundary_neighbours) const {
	// What collapsing along an outline costs, squared by the caller so it adds to the quadric term
	// (direction_cost); seam curves are priced the same way (seam_curves).
	//
	// A quadric measures distance to planes, so sliding a vertex WITHIN the surface it already lies
	// on costs nothing. In the interior that is right: neighbouring triangles close the hole. On an
	// open outline there is no other side, so the outline is pulled inward and real surface is
	// deleted for free: measured, that made boundary coarsening the largest single source of visible
	// error in the system, 18x the error on Sponza for 1.4% fewer triangles.
	//
	// What it costs is how far the outline MOVES. Collapsing `a - b - n` to `a - n` leaves the
	// surface short by the deviation of b from segment a-n: the polyline-simplification measure,
	// and already a distance, so it belongs in the same units as everything else here.
	//
	// Each direction is priced whole, collapse and deviation together, and the queue and the
	// collapse both take the cheaper direction by that total (choose_cheaper_end): an edge must be
	// queued at the cost it will actually be collapsed at.
	Vector3 position = mesh->positions[p_remove];
	Vector3 target = mesh->positions[p_keep];
	double worst = -1.0;
	const LocalVector<int> *neighbours = p_boundary_neighbours.getptr(p_remove);
	if (neighbours != nullptr) {
		for (uint32_t k = 0; k < neighbours->size(); k++) {
			int neighbour = (*neighbours)[k];
			if (neighbour == p_keep) {
				continue;
			}
			worst = MAX(worst, point_segment_distance(position, target, mesh->positions[neighbour]));
		}
	}
	// An outline that does not continue (a lone edge, or an end) loses the whole span.
	return worst < 0.0 ? (double)position.distance_to(target) : worst;
}

double GodotiteSimplifier::point_segment_distance(const Vector3 &p_point, const Vector3 &p_a, const Vector3 &p_b) {
	Vector3 span = p_b - p_a;
	float length_squared = span.length_squared();
	if (length_squared <= 0.0f) {
		return p_point.distance_to(p_a);
	}
	float t = CLAMP((p_point - p_a).dot(span) / length_squared, 0.0f, 1.0f);
	return p_point.distance_to(p_a + span * t);
}

void GodotiteSimplifier::add_vertex_tri(NeighbourMap &r_map, int p_vertex, int p_tri) {
	r_map[p_vertex].push_back(p_tri);
}

void GodotiteSimplifier::remove_from_vertex(NeighbourMap &r_map, int p_vertex, int p_tri) {
	LocalVector<int> *list = r_map.getptr(p_vertex);
	if (list == nullptr) {
		return;
	}
	// Swap-remove every occurrence, in case a triangle is listed under a vertex more than once.
	while (true) {
		int pos = -1;
		for (uint32_t i = 0; i < list->size(); i++) {
			if ((*list)[i] == p_tri) {
				pos = (int)i;
				break;
			}
		}
		if (pos == -1) {
			break;
		}
		int last = (int)list->size() - 1;
		if (pos != last) {
			(*list)[pos] = (*list)[last];
		}
		list->resize(last);
	}
}

bool GodotiteSimplifier::is_link_condition_met(int p_i0, int p_i1, const NeighbourMap &p_vertex_to_tris, const Triangle *p_slots) {
	// The classic link condition. Two endpoints of a collapsible edge should share exactly as many
	// neighbouring vertices as they share triangles: two for an interior edge, one on a boundary.
	// Any extra common neighbour means the collapse would weld two parts of the surface that touch
	// only at that vertex, producing an overlapping fan. Geometry tests cannot see this.
	//
	// Reused lists rather than two new hash sets per call: this runs for every candidate that
	// gets this far, and a vertex's neighbourhood is 6 to 12 entries, where a linear scan beats
	// hashing and allocates nothing. Same membership, so the same counts.
	LocalVector<int> &neighbours = link_neighbours;
	neighbours.clear();
	const LocalVector<int> &tris0 = *p_vertex_to_tris.getptr(p_i0);
	for (uint32_t k = 0; k < tris0.size(); k++) {
		const Triangle &tri = p_slots[tris0[k]];
		if (tri.i0 != p_i0 && !_list_contains(neighbours, tri.i0)) {
			neighbours.push_back(tri.i0);
		}
		if (tri.i1 != p_i0 && !_list_contains(neighbours, tri.i1)) {
			neighbours.push_back(tri.i1);
		}
		if (tri.i2 != p_i0 && !_list_contains(neighbours, tri.i2)) {
			neighbours.push_back(tri.i2);
		}
	}

	int shared_tris = 0;
	int common = 0;
	LocalVector<int> &counted = link_counted;
	counted.clear();
	const LocalVector<int> &tris1 = *p_vertex_to_tris.getptr(p_i1);
	for (uint32_t k = 0; k < tris1.size(); k++) {
		const Triangle &tri = p_slots[tris1[k]];
		if (tri.i0 == p_i0 || tri.i1 == p_i0 || tri.i2 == p_i0) {
			shared_tris++;
		}
		count_common(tri.i0, p_i1, neighbours, counted, common);
		count_common(tri.i1, p_i1, neighbours, counted, common);
		count_common(tri.i2, p_i1, neighbours, counted, common);
	}
	return common <= shared_tris;
}

void GodotiteSimplifier::count_common(int p_vi, int p_i1, const LocalVector<int> &p_neighbours, LocalVector<int> &r_counted,
		int &r_common) {
	if (p_vi != p_i1 && _list_contains(p_neighbours, p_vi) && !_list_contains(r_counted, p_vi)) {
		r_counted.push_back(p_vi);
		r_common++;
	}
}

bool GodotiteSimplifier::is_collapse_valid(const LocalVector<int> &p_affected, const Triangle *p_slots, int p_remove_index,
		int p_keep_index, Reject &r_reason) const {
	// Refuses a collapse that would fold or needle any triangle it touches. Shape is only rejected
	// when the collapse makes that triangle WORSE: an absolute test deadlocks on triangles already
	// thin from a previous level.
	for (uint32_t k = 0; k < p_affected.size(); k++) {
		const Triangle tri = p_slots[p_affected[k]];
		int i0 = tri.i0 == p_remove_index ? p_keep_index : tri.i0;
		int i1 = tri.i1 == p_remove_index ? p_keep_index : tri.i1;
		int i2 = tri.i2 == p_remove_index ? p_keep_index : tri.i2;
		if (i0 == i1 || i1 == i2 || i2 == i0) {
			continue; // collapses to nothing and gets removed; no constraint
		}

		Vector3 before = mesh->triangle_normal(tri.i0, tri.i1, tri.i2);
		Vector3 after = mesh->triangle_normal(i0, i1, i2);
		// A zero-length normal means zero area, before or after. Never introduce that.
		if (after == Vector3()) {
			r_reason = NEEDLE;
			return false;
		}
		if (before != Vector3() && before.dot(after) < COLLAPSE_MIN_NORMAL_DOT) {
			r_reason = FOLD;
			return false;
		}

		float after_aspect = triangle_aspect(i0, i1, i2);
		if (after_aspect < COLLAPSE_MIN_ASPECT && after_aspect < triangle_aspect(tri.i0, tri.i1, tri.i2)) {
			r_reason = NEEDLE;
			return false;
		}

		if (uv_density_limit > 0.0 && mesh->source_has_uvs) {
			double density_before = texel_density(tri.i0, tri.i1, tri.i2, tri.c0, tri.c1, tri.c2);
			if (density_before > 0.0) {
				// The surviving corner is whichever pick_corner will actually adopt, so this
				// prices the collapse that is going to happen rather than an idealised one.
				int corner = pick_corner(p_keep_index, tri, p_remove_index);
				int c0 = tri.i0 == p_remove_index ? corner : tri.c0;
				int c1 = tri.i1 == p_remove_index ? corner : tri.c1;
				int c2 = tri.i2 == p_remove_index ? corner : tri.c2;
				double density_after = texel_density(i0, i1, i2, c0, c1, c2);
				if (density_after <= 0.0 || density_after > density_before * uv_density_limit ||
						density_after * uv_density_limit < density_before) {
					r_reason = STRETCH;
					return false;
				}
			}
		}
	}
	return true;
}

double GodotiteSimplifier::texel_density(int p_i0, int p_i1, int p_i2, int p_c0, int p_c1, int p_c2) const {
	Vector3 p0 = mesh->positions[p_i0];
	double world_area = (double)(mesh->positions[p_i1] - p0).cross(mesh->positions[p_i2] - p0).length() * 0.5;
	if (world_area <= 0.0) {
		return 0.0;
	}
	Vector2 uv0 = mesh->corner_uvs[p_c0];
	Vector2 uv1 = mesh->corner_uvs[p_c1];
	Vector2 uv2 = mesh->corner_uvs[p_c2];
	double uv_area = (double)Math::abs((uv1 - uv0).cross(uv2 - uv0)) * 0.5;
	return uv_area / world_area;
}

float GodotiteSimplifier::triangle_aspect(int p_i0, int p_i1, int p_i2) const {
	Vector3 v0 = mesh->positions[p_i0];
	Vector3 v1 = mesh->positions[p_i1];
	Vector3 v2 = mesh->positions[p_i2];
	float longest = MAX((v1 - v0).length(), MAX((v2 - v1).length(), (v0 - v2).length()));
	if (longest <= 0.0f) {
		return 0.0f;
	}
	float area = (v1 - v0).cross(v2 - v0).length() * 0.5f;
	return (2.0f * area / longest) / longest;
}

int GodotiteSimplifier::pick_corner(int p_keep_position, const Triangle &p_tri, int p_remove_position) const {
	int single = mesh->position_corner[p_keep_position];
	if (single >= 0) {
		return single;
	}

	Vector3 context_normal;
	Vector2 context_uv;
	int counted = 0;
	accumulate_context(p_tri.i0, p_tri.c0, p_remove_position, context_normal, context_uv, counted);
	accumulate_context(p_tri.i1, p_tri.c1, p_remove_position, context_normal, context_uv, counted);
	accumulate_context(p_tri.i2, p_tri.c2, p_remove_position, context_normal, context_uv, counted);

	int start = mesh->position_corner_start[p_keep_position];
	int end = mesh->position_corner_start[p_keep_position + 1];
	if (counted == 0) {
		return mesh->position_corners[start];
	}
	context_normal /= (float)counted;
	context_uv /= (float)counted;

	int best = mesh->position_corners[start];
	double best_score = std::numeric_limits<double>::infinity();
	Vector3 normalised = context_normal.normalized();
	bool own_material = false;
	for (int k = start; k < end && !own_material; k++) {
		own_material = mesh->corner_material[mesh->position_corners[k]] == p_tri.material;
	}
	for (int k = start; k < end; k++) {
		int corner = mesh->position_corners[k];
		if (own_material && mesh->corner_material[corner] != p_tri.material) {
			continue;
		}
		double score = 1.0 - (double)mesh->corner_normals[corner].dot(normalised) +
				(double)mesh->corner_uvs[corner].distance_to(context_uv);
		if (score < best_score) {
			best_score = score;
			best = corner;
		}
	}
	return best;
}

void GodotiteSimplifier::accumulate_context(int p_position, int p_corner, int p_remove_position, Vector3 &r_context_normal,
		Vector2 &r_context_uv, int &r_counted) const {
	if (p_position == p_remove_position) {
		return;
	}
	r_context_normal += mesh->corner_normals[p_corner];
	r_context_uv += mesh->corner_uvs[p_corner];
	r_counted++;
}

bool GodotiteSimplifier::is_equal_approx(const Vector3 &p_a, const Vector3 &p_b) {
	return approx(p_a.x, p_b.x) && approx(p_a.y, p_b.y) && approx(p_a.z, p_b.z);
}

bool GodotiteSimplifier::approx(float p_a, float p_b) {
	if (p_a == p_b) {
		return true;
	}
	float tolerance = 1e-5f * Math::abs(p_a);
	if (tolerance < 1e-5f) {
		tolerance = 1e-5f;
	}
	return Math::abs(p_a - p_b) < tolerance;
}
