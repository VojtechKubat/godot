/**************************************************************************/
/*  godotite_common.h                                                     */
/**************************************************************************/
/*  Godotite module: Nanite-style cluster LOD for large static meshes.    */
/*  Ported from Godotite (https://github.com/Arkaein/godotite),           */
/*  Copyright (c) 2026 Matt Heinzen, MIT License.                         */
/*  See modules/godotite/LICENSE.godotite.txt.                            */
/**************************************************************************/

#pragma once

// Shared helpers for the build pipeline port (C# -> C++). Every file under build/ may include this.
// Owned by the integrator: agents must not change it; request additions in their report instead.

#include "core/math/math_funcs.h"
#include "core/object/worker_thread_pool.h"
#include "core/os/os.h"
#include "core/string/print_string.h"
#include "core/string/ustring.h"
#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"
#include "core/templates/local_vector.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>
#include <type_traits>

namespace godotite {

// Below this many elements a parallel loop runs inline: the pool's overhead would dominate.
constexpr int64_t PARALLEL_MIN_ELEMENTS = 256;

// True when the caller already runs on a WorkerThreadPool thread. Nested parallel loops run
// serially there, which keeps them deadlock-free (C# Parallel.For nests freely; the pool does not
// guarantee that) and still parallel at the outer level, where C# put the coarse-grained work.
inline bool on_pool_thread() {
	return WorkerThreadPool::get_singleton()->get_thread_index() != -1;
}

template <typename F>
struct _ParallelForData {
	F *body;
	int64_t count;
	int64_t chunk;
};

template <typename F>
void _parallel_for_range_task(void *p_userdata, uint32_t p_chunk_index) {
	_ParallelForData<F> *data = static_cast<_ParallelForData<F> *>(p_userdata);
	int64_t begin = int64_t(p_chunk_index) * data->chunk;
	int64_t end = MIN(begin + data->chunk, data->count);
	if (begin < end) {
		(*data->body)(begin, end);
	}
}

// Calls p_body(begin, end) over disjoint contiguous ranges covering [0, p_count), in parallel.
// The C# equivalent of Parallel.For with a localInit: allocate per-range scratch inside the body.
// Results must be written to per-index slots so the outcome does not depend on scheduling
// (the original build is bit-for-bit deterministic and the port must stay so).
template <typename F>
void parallel_for_ranges(int64_t p_count, F &&p_body) {
	if (p_count <= 0) {
		return;
	}
	if (p_count < PARALLEL_MIN_ELEMENTS || on_pool_thread()) {
		p_body(int64_t(0), p_count);
		return;
	}
	int64_t threads = MAX(1, WorkerThreadPool::get_singleton()->get_thread_count());
	int64_t chunks = MIN(p_count, threads * 4);
	_ParallelForData<std::remove_reference_t<F>> data;
	data.body = &p_body;
	data.count = p_count;
	data.chunk = (p_count + chunks - 1) / chunks;
	chunks = (p_count + data.chunk - 1) / data.chunk;
	WorkerThreadPool::GroupID group = WorkerThreadPool::get_singleton()->add_native_group_task(
			&_parallel_for_range_task<std::remove_reference_t<F>>, &data, int(chunks), -1, true, String("Godotite"));
	WorkerThreadPool::get_singleton()->wait_for_group_task_completion(group);
}

// Calls p_body(i) for every i in [0, p_count), in parallel. The C# equivalent of Parallel.For.
template <typename F>
void parallel_for(int64_t p_count, F &&p_body) {
	parallel_for_ranges(p_count, [&p_body](int64_t p_begin, int64_t p_end) {
		for (int64_t i = p_begin; i < p_end; i++) {
			p_body(i);
		}
	});
}

// Calls p_body(i) for every i in [0, p_count) with a coarse grain: one pool task per element, for
// loops over few but heavy items (the DAG's groups, the build's cells).
template <typename F>
void parallel_for_coarse(int64_t p_count, F &&p_body) {
	if (p_count <= 0) {
		return;
	}
	if (p_count == 1 || on_pool_thread()) {
		for (int64_t i = 0; i < p_count; i++) {
			p_body(i);
		}
		return;
	}
	auto range_body = [&p_body](int64_t p_begin, int64_t p_end) {
		for (int64_t i = p_begin; i < p_end; i++) {
			p_body(i);
		}
	};
	_ParallelForData<decltype(range_body)> range_data;
	range_data.body = &range_body;
	range_data.count = p_count;
	range_data.chunk = 1;
	WorkerThreadPool::GroupID group = WorkerThreadPool::get_singleton()->add_native_group_task(
			&_parallel_for_range_task<decltype(range_body)>, &range_data, int(p_count), -1, true, String("Godotite"));
	WorkerThreadPool::get_singleton()->wait_for_group_task_completion(group);
}

// Timestamped build log line, as godotite_log.gd printed: "HH:MM:SS.mmm_uuu: [godotite] ...".
inline void log(const String &p_message) {
	uint64_t usec = OS::get_singleton()->get_ticks_usec();
	print_line(vformat("%.6f: [godotite] %s", double(usec) / 1000000.0, p_message));
}

} // namespace godotite
