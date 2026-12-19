/**************************************************************************/
/*  godotite_build_job.cpp                                                */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

#include "godotite_build_job.h"

#include "core/object/class_db.h"
#include "core/os/os.h"

#include <limits>

// ============================================================================================
// GodotiteBuildProgress (Ported from GodotiteNative.cs, BuildProgress)
// ============================================================================================

void GodotiteBuildProgress::message(const String &p_message) {
	MutexLock lock(message_mutex);
	messages.push_back(p_message);
}

String GodotiteBuildProgress::memory() {
	// The process's memory, for appending to a progress message: resident now and at peak. There is
	// no GC here, so the C# GODOTITE_MEMORY_TRACE collection and managed heap figures are gone.
	double resident = double(OS::get_singleton()->get_static_memory_usage()) / 1048576.0;
	double peak = double(OS::get_singleton()->get_static_memory_peak_usage()) / 1048576.0;
	return vformat(" [%.0f MB resident, peak %.0f MB, engine %.0f MB]", resident, peak, resident);
}

String GodotiteBuildProgress::conserve_memory_note() {
	return String();
}

void GodotiteBuildProgress::begin_step(const String &p_step, int p_total) {
	MutexLock lock(step_mutex);
	step = p_step;
	total = p_total;
	done.store(0);
}

void GodotiteBuildProgress::advance() {
	done.fetch_add(1);
}

void GodotiteBuildProgress::end_step() {
	MutexLock lock(step_mutex);
	total = 0;
}

PackedStringArray GodotiteBuildProgress::take_messages() {
	PackedStringArray taken;
	MutexLock lock(message_mutex);
	for (uint32_t i = 0; i < messages.size(); i++) {
		taken.push_back(messages[i]);
	}
	messages.clear();
	return taken;
}

String GodotiteBuildProgress::line() const {
	MutexLock lock(step_mutex);
	return total > 0 ? vformat("%s: %d/%d", step, done.load(), total) : String();
}

void GodotiteBuildProgress::fail(const String &p_error) {
	{
		MutexLock lock(error_mutex);
		if (failed.load()) {
			return;
		}
		error = p_error;
		failed.store(true);
	}
	message(p_error);
}

String GodotiteBuildProgress::get_error() const {
	MutexLock lock(error_mutex);
	return error;
}

// ============================================================================================
// GodotiteBuildJob (Ported from GodotiteNative.cs, GodotiteNative)
// ============================================================================================

GodotiteBuildJob::~GodotiteBuildJob() {
	if (build_thread.is_started()) {
		build_thread.wait_to_finish();
	}
	if (clustering) {
		memdelete(clustering);
		clustering = nullptr;
	}
	set_dag(nullptr);
}

void GodotiteBuildJob::set_dag(GodotiteDagBuilder *p_dag) {
	GodotiteDagBuilder *old = dag.exchange(p_dag, std::memory_order_acq_rel);
	if (old && old != p_dag) {
		memdelete(old);
	}
}

void GodotiteBuildJob::start_build(const Ref<Mesh> &p_mesh, float p_attribute_weight, float p_uv_distortion_weight,
		int p_min_cluster_triangles, double p_material_split_penalty, double p_boundary_edge_weight,
		bool p_bridge_disconnected, double p_bridge_jump_radius, int p_cluster_group_size,
		bool p_drop_small_components, double p_drop_component_fraction, bool p_coarsen_seam_curves,
		bool p_coarsen_mesh_boundaries, double p_uv_density_limit, bool p_include_tangents,
		float p_custom_attribute_weight, float p_color_attribute_weight, int p_cell_triangles) {
	ERR_FAIL_COND_MSG(building.load(), "GodotiteBuildJob: a build is already running.");
	if (build_thread.is_started()) {
		build_thread.wait_to_finish();
	}
	// A previous build's DAG is replaced here, on the main thread, with no build running.
	set_dag(nullptr);
	if (clustering) {
		memdelete(clustering);
		clustering = nullptr;
	}

	build_started = true;
	settings.attribute_weight = p_attribute_weight;
	settings.uv_distortion_weight = p_uv_distortion_weight;
	settings.min_cluster_triangles = p_min_cluster_triangles;
	settings.material_split_penalty = p_material_split_penalty;
	settings.boundary_edge_weight = p_boundary_edge_weight;
	settings.bridge_disconnected = p_bridge_disconnected;
	settings.bridge_jump_radius = p_bridge_jump_radius;
	settings.cluster_group_size = p_cluster_group_size;
	settings.drop_small_components = p_drop_small_components;
	settings.drop_component_fraction = p_drop_component_fraction;
	settings.coarsen_seam_curves = p_coarsen_seam_curves;
	settings.coarsen_mesh_boundaries = p_coarsen_mesh_boundaries;
	settings.uv_density_limit = p_uv_density_limit;
	settings.include_tangents = p_include_tangents;
	settings.custom_attribute_weight = p_custom_attribute_weight;
	settings.color_attribute_weight = p_color_attribute_weight;
	settings.cell_triangles = p_cell_triangles;

	// The source is read here, on the calling thread: it is an engine call.
	String error;
	if (!mesh.read_surfaces(p_mesh, error)) {
		progress.fail(error);
		return; // reported through finish_build()
	}

	// Its own thread rather than a pool one: it runs for the whole build, and the stages'
	// parallel loops want every pool thread they can get (and run serially on a pool thread).
	building.store(true);
	build_thread.start(&GodotiteBuildJob::build_thread_func, this);
}

void GodotiteBuildJob::build_thread_func(void *p_userdata) {
	GodotiteBuildJob *job = static_cast<GodotiteBuildJob *>(p_userdata);
	job->run_build();
	job->building.store(false);
}

GodotiteClustering *GodotiteBuildJob::new_clustering_callback(void *p_job, GodotiteMesh *p_cell) {
	GodotiteBuildJob *job = static_cast<GodotiteBuildJob *>(p_job);
	GodotiteClustering *c = memnew(GodotiteClustering(p_cell));
	c->progress = &job->progress;
	c->min_cluster_triangles = job->settings.min_cluster_triangles;
	c->material_split_penalty = job->settings.material_split_penalty;
	c->boundary_edge_weight = job->settings.boundary_edge_weight;
	c->bridge_disconnected = job->settings.bridge_disconnected;
	c->bridge_jump_radius = job->settings.bridge_jump_radius;
	return c;
}

GodotiteDagBuilder *GodotiteBuildJob::new_dag_callback(void *p_job, GodotiteMesh *p_cell) {
	GodotiteBuildJob *job = static_cast<GodotiteBuildJob *>(p_job);
	GodotiteDagBuilder *d = memnew(GodotiteDagBuilder(p_cell));
	d->cluster_group_size = job->settings.cluster_group_size;
	d->material_split_penalty = job->settings.material_split_penalty;
	d->bridge_jump_radius = job->settings.bridge_jump_radius;
	d->drop_small_components = job->settings.drop_small_components;
	d->drop_component_fraction = job->settings.drop_component_fraction;
	d->coarsen_seam_curves = job->settings.coarsen_seam_curves;
	d->coarsen_mesh_boundaries = job->settings.coarsen_mesh_boundaries;
	d->uv_density_limit = job->settings.uv_density_limit;
	d->progress = &job->progress;
	return d;
}

void GodotiteBuildJob::publish_callback(void *p_job, GodotiteDagBuilder *p_dag) {
	// Volatile.Write in C#: published with release semantics so bake_ready() sees a complete builder.
	static_cast<GodotiteBuildJob *>(p_job)->dag.store(p_dag, std::memory_order_release);
}

void GodotiteBuildJob::run_build() {
	if (settings.cell_triangles > 0 && mesh.source_triangle_count() > settings.cell_triangles) {
		GodotiteCellBuild cells(&mesh, &progress);
		cells.cell_triangles = settings.cell_triangles;
		cells.attribute_weight = settings.attribute_weight;
		cells.uv_distortion_weight = settings.uv_distortion_weight;
		cells.include_tangents = settings.include_tangents;
		cells.custom_weight = settings.custom_attribute_weight;
		cells.color_weight = settings.color_attribute_weight;
		cells.new_clustering = &GodotiteBuildJob::new_clustering_callback;
		cells.new_dag = &GodotiteBuildJob::new_dag_callback;
		cells.publish = &GodotiteBuildJob::publish_callback;
		cells.callback_userdata = this;
		cells.build();
		if (!progress.has_failed()) {
			progress.message("native: DAG built" + GodotiteBuildProgress::memory());
		}
		return;
	}
	progress.message("native: parsing mesh" + GodotiteBuildProgress::memory());
	String note = GodotiteBuildProgress::conserve_memory_note();
	if (!note.is_empty()) {
		progress.message(note);
	}
	mesh.parse(settings.attribute_weight, settings.uv_distortion_weight, settings.include_tangents,
			settings.custom_attribute_weight, settings.color_attribute_weight);
	if (progress.has_failed()) {
		return;
	}
	if (mesh.debug_channel() < 0) {
		progress.message("native: the source uses all four custom channels, so clusters carry "
						 "no debug data and the debug views will show nothing");
	}
	progress.message("native: building triangle adjacency" + GodotiteBuildProgress::memory());
	build_adjacency();
	if (progress.has_failed()) {
		return;
	}
	progress.message("native: leaf clustering" + GodotiteBuildProgress::memory());
	build_leaf_groups(settings.min_cluster_triangles, settings.material_split_penalty, settings.boundary_edge_weight,
			settings.bridge_disconnected, settings.bridge_jump_radius);
	if (progress.has_failed()) {
		return;
	}
	progress.message("native: building DAG" + GodotiteBuildProgress::memory());
	build_dag(settings.cluster_group_size, settings.material_split_penalty, settings.bridge_jump_radius,
			settings.drop_small_components, settings.drop_component_fraction, settings.coarsen_seam_curves,
			settings.coarsen_mesh_boundaries, settings.uv_density_limit);
	if (progress.has_failed()) {
		return;
	}
	progress.message("native: DAG built" + GodotiteBuildProgress::memory());
}

int GodotiteBuildJob::bake_ready(double p_budget_ms) {
	GodotiteDagBuilder *d = dag.load(std::memory_order_acquire);
	return d ? d->bake_ready(p_budget_ms) : 0;
}

String GodotiteBuildJob::finish_build() {
	if (!build_started) {
		return "no build was started";
	}
	if (build_thread.is_started()) {
		build_thread.wait_to_finish();
	}
	return progress.get_error();
}

String GodotiteBuildJob::parse(const Ref<Mesh> &p_mesh, float p_attribute_weight, float p_uv_distortion_weight,
		bool p_include_tangents, float p_custom_attribute_weight) {
	String error;
	if (!mesh.parse(p_mesh, p_attribute_weight, p_uv_distortion_weight, p_include_tangents,
				p_custom_attribute_weight, error)) {
		return error;
	}
	return String();
}

Dictionary GodotiteBuildJob::phase_timings() const {
	Dictionary result;
	for (const KeyValue<String, double> &entry : mesh.phase_ms) {
		result[entry.key] = entry.value;
	}
	return result;
}

void GodotiteBuildJob::build_dag(int p_cluster_group_size, double p_material_split_penalty, double p_bridge_jump_radius,
		bool p_drop_small_components, double p_drop_component_fraction, bool p_coarsen_seam_curves,
		bool p_coarsen_mesh_boundaries, double p_uv_density_limit) {
	if (clustering == nullptr) {
		return;
	}
	GodotiteDagBuilder *d = memnew(GodotiteDagBuilder(&mesh));
	d->cluster_group_size = p_cluster_group_size;
	d->min_cluster_triangles = clustering->min_cluster_triangles;
	d->material_split_penalty = p_material_split_penalty;
	d->bridge_jump_radius = p_bridge_jump_radius;
	d->drop_small_components = p_drop_small_components;
	d->drop_component_fraction = p_drop_component_fraction;
	d->coarsen_seam_curves = p_coarsen_seam_curves;
	d->coarsen_mesh_boundaries = p_coarsen_mesh_boundaries;
	d->uv_density_limit = p_uv_density_limit;
	d->bridging_active = clustering->bridging_active();
	d->progress = &progress;
	// Published (release) so bake_ready() on the main thread can bake while the build continues.
	// Any previous DAG is freed here: replaced only while no other thread reads it.
	GodotiteDagBuilder *old = dag.exchange(d, std::memory_order_acq_rel);
	if (old) {
		memdelete(old);
	}

	LocalVector<GodotiteDagBuilder::Cluster *> leaves = make_leaves(&mesh, d, clustering->groups, &progress);
	// Nothing after leaf clustering reads its state or the triangle adjacency, so neither is
	// kept through the DAG build.
	memdelete(clustering);
	clustering = nullptr;
	mesh.release_adjacency();
	GodotiteDagBuilder::collect_garbage();
	d->build_cluster_dag(std::move(leaves));
}

LocalVector<GodotiteDagBuilder::Cluster *> GodotiteBuildJob::make_leaves(const GodotiteMesh *p_mesh, GodotiteDagBuilder *p_dag,
		const LocalVector<LocalVector<int>> &p_groups, GodotiteBuildProgress *p_progress) {
	typedef GodotiteDagBuilder::Cluster Cluster;
	LocalVector<Cluster *> made;
	made.resize_initialized(p_groups.size());
	p_progress->begin_step("leaf clusters made", (int)p_groups.size());
	godotite::parallel_for_coarse((int64_t)p_groups.size(), [&](int64_t g) {
		const LocalVector<int> &group = p_groups[g];
		if (group.is_empty()) {
			p_progress->advance();
			return;
		}
		LocalVector<GodotiteSimplifier::Triangle> triangles;
		triangles.reserve(group.size());
		for (uint32_t k = 0; k < group.size(); k++) {
			const GodotiteMesh::Triangle &src = p_mesh->triangles[group[k]];
			GodotiteSimplifier::Triangle tri(src.i0, src.i1, src.i2);
			tri.c0 = src.c0;
			tri.c1 = src.c1;
			tri.c2 = src.c2;
			tri.material = src.material;
			triangles.push_back(tri);
		}
		made[g] = p_dag->make_cluster(std::move(triangles), 0, LocalVector<Cluster *>());
		p_progress->advance();
	});
	p_progress->end_step();

	LocalVector<Cluster *> leaves;
	for (uint32_t i = 0; i < made.size(); i++) {
		Cluster *leaf = made[i];
		if (leaf == nullptr) {
			continue;
		}
		p_dag->queue_bake(leaf);
		leaves.push_back(leaf);
	}
	return leaves;
}

Dictionary GodotiteBuildJob::pack_dag() {
	typedef GodotiteDagBuilder::Cluster Cluster;
	Dictionary result;
	GodotiteDagBuilder *d = dag.load(std::memory_order_acquire);
	if (d == nullptr || d->root == nullptr) {
		return result;
	}
	d->bake_queued();

	const LocalVector<Cluster *> &ordered = d->ordered;
	int count = (int)ordered.size();
	HashMap<Cluster *, int> index_of;
	index_of.reserve(count);
	for (int i = 0; i < count; i++) {
		index_of[ordered[i]] = i;
	}

	PackedInt32Array levels, triangle_counts, child_offsets, child_counts, surface_offsets, surface_counts;
	PackedInt32Array child_indices, surface_materials;
	PackedFloat32Array errors, lod_radii, lod_inner_radii, parent_errors, parent_radii, parent_inner_radii;
	PackedVector3Array lod_centers, parent_centers;
	levels.resize(count);
	triangle_counts.resize(count);
	child_offsets.resize(count);
	child_counts.resize(count);
	surface_offsets.resize(count);
	surface_counts.resize(count);
	errors.resize(count);
	lod_radii.resize(count);
	lod_inner_radii.resize(count);
	parent_errors.resize(count);
	parent_radii.resize(count);
	parent_inner_radii.resize(count);
	lod_centers.resize(count);
	parent_centers.resize(count);
	Array meshes;

	for (int i = 0; i < count; i++) {
		const Cluster *cluster = ordered[i];
		levels.write[i] = cluster->level;
		triangle_counts.write[i] = cluster->triangle_count;
		errors.write[i] = (float)cluster->error;
		lod_centers.write[i] = cluster->lod_center;
		lod_radii.write[i] = (float)cluster->lod_radius;
		lod_inner_radii.write[i] = (float)cluster->lod_inner_radius;
		// The root has no parent and stores INF, so it always counts as "parent too coarse".
		parent_errors.write[i] = std::isinf(cluster->parent_error)
				? std::numeric_limits<float>::infinity()
				: (float)cluster->parent_error;
		parent_centers.write[i] = cluster->parent_center;
		parent_radii.write[i] = (float)cluster->parent_radius;
		parent_inner_radii.write[i] = (float)cluster->parent_inner_radius;

		child_offsets.write[i] = child_indices.size();
		child_counts.write[i] = (int)cluster->children.size();
		for (uint32_t c = 0; c < cluster->children.size(); c++) {
			const int *child = index_of.getptr(cluster->children[c]);
			ERR_FAIL_NULL_V_MSG(child, Dictionary(), "GodotiteBuildJob::pack_dag: a child cluster is not in the DAG.");
			child_indices.push_back(*child);
		}

		surface_offsets.write[i] = surface_materials.size();
		surface_counts.write[i] = (int)cluster->surface_materials.size();
		for (uint32_t m = 0; m < cluster->surface_materials.size(); m++) {
			surface_materials.push_back(cluster->surface_materials[m]);
		}

		meshes.push_back(cluster->mesh);
	}

	result["cluster_count"] = count;
	result["root_index"] = index_of[d->root];
	result["levels"] = levels;
	result["triangle_counts"] = triangle_counts;
	result["errors"] = errors;
	result["lod_centers"] = lod_centers;
	result["lod_radii"] = lod_radii;
	result["lod_inner_radii"] = lod_inner_radii;
	result["parent_errors"] = parent_errors;
	result["parent_centers"] = parent_centers;
	result["parent_radii"] = parent_radii;
	result["parent_inner_radii"] = parent_inner_radii;
	result["child_offsets"] = child_offsets;
	result["child_counts"] = child_counts;
	result["child_indices"] = child_indices;
	result["surface_material_offsets"] = surface_offsets;
	result["surface_material_counts"] = surface_counts;
	result["surface_materials"] = surface_materials;
	result["debug_channel"] = d->debug_channel();
	result["meshes"] = meshes;
	return result;
}

Array GodotiteBuildJob::level_stats() const {
	GodotiteDagBuilder *d = dag.load(std::memory_order_acquire);
	return d ? d->level_stats : Array();
}

void GodotiteBuildJob::build_leaf_groups(int p_min_cluster_triangles, double p_material_split_penalty,
		double p_boundary_edge_weight, bool p_bridge_disconnected, double p_bridge_jump_radius) {
	if (clustering) {
		memdelete(clustering);
	}
	clustering = memnew(GodotiteClustering(&mesh));
	clustering->progress = &progress;
	clustering->min_cluster_triangles = p_min_cluster_triangles;
	clustering->material_split_penalty = p_material_split_penalty;
	clustering->boundary_edge_weight = p_boundary_edge_weight;
	clustering->bridge_disconnected = p_bridge_disconnected;
	clustering->bridge_jump_radius = p_bridge_jump_radius;
	clustering->create_leaf_groups();
}

double GodotiteBuildJob::resident_mb() {
	return double(OS::get_singleton()->get_static_memory_usage()) / 1048576.0;
}

double GodotiteBuildJob::peak_resident_mb() {
	return double(OS::get_singleton()->get_static_memory_peak_usage()) / 1048576.0;
}

void GodotiteBuildJob::_bind_methods() {
	ClassDB::bind_method(D_METHOD("start_build", "mesh", "attribute_weight", "uv_distortion_weight",
								 "min_cluster_triangles", "material_split_penalty", "boundary_edge_weight",
								 "bridge_disconnected", "bridge_jump_radius", "cluster_group_size",
								 "drop_small_components", "drop_component_fraction", "coarsen_seam_curves",
								 "coarsen_mesh_boundaries", "uv_density_limit", "include_tangents",
								 "custom_attribute_weight", "color_attribute_weight", "cell_triangles"),
			&GodotiteBuildJob::start_build);
	ClassDB::bind_method(D_METHOD("bake_ready", "budget_ms"), &GodotiteBuildJob::bake_ready);
	ClassDB::bind_method(D_METHOD("is_building"), &GodotiteBuildJob::is_building);
	ClassDB::bind_method(D_METHOD("take_messages"), &GodotiteBuildJob::take_messages);
	ClassDB::bind_method(D_METHOD("progress_line"), &GodotiteBuildJob::progress_line);
	ClassDB::bind_method(D_METHOD("finish_build"), &GodotiteBuildJob::finish_build);
	ClassDB::bind_method(D_METHOD("parse", "mesh", "attribute_weight", "uv_distortion_weight", "include_tangents",
								 "custom_attribute_weight"),
			&GodotiteBuildJob::parse);
	ClassDB::bind_method(D_METHOD("phase_timings"), &GodotiteBuildJob::phase_timings);
	ClassDB::bind_method(D_METHOD("build_dag", "cluster_group_size", "material_split_penalty", "bridge_jump_radius",
								 "drop_small_components", "drop_component_fraction", "coarsen_seam_curves",
								 "coarsen_mesh_boundaries", "uv_density_limit"),
			&GodotiteBuildJob::build_dag);
	ClassDB::bind_method(D_METHOD("pack_dag"), &GodotiteBuildJob::pack_dag);
	ClassDB::bind_method(D_METHOD("compress_meshes", "meshes"), &GodotiteBuildJob::compress_meshes);
	ClassDB::bind_method(D_METHOD("level_stats"), &GodotiteBuildJob::level_stats);
	ClassDB::bind_method(D_METHOD("build_leaf_groups", "min_cluster_triangles", "material_split_penalty",
								 "boundary_edge_weight", "bridge_disconnected", "bridge_jump_radius"),
			&GodotiteBuildJob::build_leaf_groups);
	ClassDB::bind_method(D_METHOD("build_adjacency"), &GodotiteBuildJob::build_adjacency);
	ClassDB::bind_static_method("GodotiteBuildJob", D_METHOD("resident_mb"), &GodotiteBuildJob::resident_mb);
	ClassDB::bind_static_method("GodotiteBuildJob", D_METHOD("peak_resident_mb"), &GodotiteBuildJob::peak_resident_mb);
	ClassDB::bind_static_method("GodotiteBuildJob", D_METHOD("reset_peak_resident"), &GodotiteBuildJob::reset_peak_resident);
}
