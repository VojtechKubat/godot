# Godotite → Godot C++ module: porting contract

This module ports [Godotite](https://github.com/Arkaein/godotite) 0.9.0 (MIT, © 2026 Matt Heinzen)
from a GDScript + C# addon into a native engine module. The port is done in parallel by several
agents; this file is the contract they all follow, so that independently written files fit together.

## Status (2026-12-19)

Everything in the addon is ported except the demo scene. Verified against the original addon:

| Part | Verification |
|---|---|
| Build pipeline (`build/`, `GodotiteBuildJob`) | DAGs of the demo terrain at 0.5M / 2.1M (whole) and 8.4M (chunked, 4 cells) triangles are bit-identical to the C# build: hierarchy, errors, bounds, positions, indices, UVs, colors, custom channels. Uncompressed normals/tangents identical too; compressed ones differ by ≤ 8e-5 because Godot's own octahedral encoding changed between 4.5.1 and 4.8 (same input, plain engine, same difference). 2–3× faster than C#, ~⅓ less peak memory. |
| Runtime (`GodotiteDAG`, `GodotiteLOD`) | Same cuts as the GDScript on every benchmark path; selection 30–80× faster. |
| `GodotiteBuilder`, `GodotiteConverter` | Blocking build through the node; `.glb` import with *Build Lod* replaces the mesh with a `GodotiteLOD`. |
| Validate DAG, Measure Error | Output identical, line for line, to the GDScript tools on the same DAG and view point. |
| Editor plugin, import, export | Editor starts clean; import options match the addon's names. Export: a scene referring to its DAG only by `dag_file` ships the DAG, a `.glb` with an embedded DAG works, both load and draw from the `.pck` with the debug channel stripped. The Tools menu items are untested. |

### API differences from the addon

- `GodotiteUtil.*` statics live on `GodotiteBuilder` (`GodotiteBuilder.resolve_mesh()` …); `MESH_PATH_META` is `GodotiteBuilder.get_mesh_path_meta()`.
- `GodotiteBuilder.build_from_mesh_async()` and `build_dag()` cannot be awaited: connect to the `build_finished(built)` signal.
- `GodotiteLOD` has no node backend: `use_rendering_server` and `create_debug_nodes` are gone, clusters are always RenderingServer instances.
- `GodotiteLOD.ColorMode` / `DebugView` values are prefixed (`COLOR_MODE_ERROR`, `DEBUG_VIEW_CUT` …); debug materials come from `GodotiteLOD.create_cluster_debug_material()` / `create_graybox_checker_material()`.
- `GodotiteLOD.is_tool_running()` is new (lets scripts wait for Validate / Measure).
- Building needs no .NET.
- `GodotiteLOD.far_shadow_proxy` is new (on by default): a fixed cut, about one shadow texel in error, casts into the split a `DirectionalLight3D` keeps in its far shadow cache, and the camera's cut is kept out of it (`RenderingServer.INSTANCE_FLAG_FAR_SHADOW_CACHE_ONLY` / `INSTANCE_FLAG_SKIP_FAR_SHADOW_CACHE`). Otherwise every change of the cut would redraw the kept split in `FAR_CACHE_AUTO` mode. `GodotiteLOD.estimate_far_cache_texel_size()` gives the error to use.

## Sources (read-only)

`SRC = C:/Users/kubat/AppData/Local/Temp/claude/s/960813194018/scratchpad/repo/godotite/addons/godotite`

| Original | Lines | C++ target | C++ class |
|---|---|---|---|
| `native/GodotiteMesh.cs` | 1468 | `build/godotite_mesh.{h,cpp}` | `GodotiteMesh` |
| `native/GodotiteSimplifier.cs` | 781 | `build/godotite_simplifier.{h,cpp}` | `GodotiteSimplifier` |
| `native/GodotiteClustering.cs` | 713 | `build/godotite_clustering.{h,cpp}` | `GodotiteClustering` |
| `native/GodotiteDag.cs` | 1483 | `build/godotite_dag_builder.{h,cpp}` | `GodotiteDagBuilder` (renamed: `GodotiteDAG` is the runtime resource) |
| `native/GodotiteCells.cs` | 711 | `build/godotite_cells.{h,cpp}` | `GodotiteCellBuild`; its `partial class GodotiteMesh` members are declared in `godotite_mesh.h` and defined in `godotite_cells.cpp` |
| `native/GodotiteCompress.cs` | 421 | `build/godotite_compress.{h,cpp}` | `GodotiteCompress` |
| `native/GodotiteNative.cs` | 468 | `build/godotite_build_job.{h,cpp}` | `GodotiteBuildJob` (was `GodotiteNative`, a `RefCounted` registered with ClassDB), `GodotiteBuildProgress` (was `BuildProgress`) |
| `godotite_dag.gd` | 204 | `godotite_dag.{h,cpp}` | `GodotiteDAG` (Resource) |
| `godotite_lod.gd` | 1539 | `godotite_lod.{h,cpp}` | `GodotiteLOD` (Node3D) |
| editor and tools (`godotite_builder.gd`, importer, export, validate, measure) | | later phase | |

`ALGORITHM.md` and `README.md` in `SRC` explain what everything does and why. Read the relevant
parts before porting.

## Faithfulness

- **Port, do not redesign.** Same algorithms, same order of operations, same constants, same
  rejection rules, same tie-breaking. The original build is deterministic (a parallel build is
  bit-identical to a serial one); the port must be too.
- Keep the original comments that explain *why* (they carry hard-won fixes). Shorten them if long,
  but keep their substance. Mark each class with `// Ported from <file>`.
- Float vs double: keep exactly the C# types. C# `float` → `float`, `double` → `double`. Godot's
  `Vector3` is `real_t` (float in this build); where C# uses `Vector3` use `Vector3`, where it uses
  its own double struct (e.g. `Vector3D`) port that struct.

## Naming

- Types keep their C# names (nested types become nested types: `GodotiteMesh::Triangle`,
  `GodotiteSimplifier::Reject`, `GodotiteDagBuilder::Cluster`).
- Methods and properties: `PascalCase` → `snake_case` (`BuildBaseQuadrics` → `build_base_quadrics`,
  `IsCollapseValid` → `is_collapse_valid`, `CollapseCost` → `collapse_cost`).
- Fields: `PascalCase` or `_camelCase` → `snake_case` (`Positions` → `positions`,
  `_cornerOf` → `corner_of`). Do not prefix members with `m_`.
- Constants (`const`, `static readonly`) → `UPPER_SNAKE_CASE` (`CellReduction` → `CELL_REDUCTION`).
- Enum values → `UPPER_SNAKE_CASE`.
- Everything public in C# (`public`/`internal`) is public in C++. Private stays private, except
  that a member another file uses must be public.

## Type mapping

| C# | C++ |
|---|---|
| `int` / `uint` / `long` / `ulong` / `short` / `byte` | `int32_t` / `uint32_t` / `int64_t` / `uint64_t` / `int16_t` / `uint8_t` |
| `T[]`, `List<T>` | `LocalVector<T>` (`int64_t` or `uint32_t` sizes, `.size()`, `.resize()`, `.push_back()`) |
| `Dictionary<K,V>` | `HashMap<K,V>` (keys need a hasher; for `long` keys the default works) |
| `HashSet<T>` | `HashSet<T>` |
| `Span<T>` / `ReadOnlySpan<T>` | `T *` + count, or `const LocalVector<T> &` |
| `string` | `String` |
| `Math.*`, `MathF.*` | `Math::*` (`Math::sqrt`, `Math::abs`, …) or `<cmath>`; `float.PositiveInfinity` → `std::numeric_limits<float>::infinity()` |
| `Array.Sort`, `List.Sort`, LINQ `OrderBy` | `std::sort` / `std::stable_sort` with the **same comparison** (`OrderBy` is stable → `std::stable_sort`; `Array.Sort` is unstable but deterministic: use `std::sort` with the same comparer, and if the comparer can tie, break ties by index so results are deterministic) |
| `PriorityQueue<T,P>` | a binary heap with `std::push_heap`/`std::pop_heap` on a `LocalVector`, same priority order |
| `Parallel.For(0, n, i => …)` | `godotite::parallel_for(n, [&](int64_t i) { … })` (`build/godotite_common.h`) |
| `Parallel.For` with `localInit` | `godotite::parallel_for_ranges(n, [&](int64_t begin, int64_t end) { scratch…; for (i…) })` |
| `Parallel.For` over few heavy items (groups, cells) | `godotite::parallel_for_coarse(n, …)` |
| `Interlocked.*` | `std::atomic` |
| `Task`, `Thread` | `WorkerThreadPool` tasks (only in `GodotiteBuildJob`) |
| `GD.Print`, build log | `godotite::log(String)` |
| exceptions (`throw`) | no exceptions (the engine builds with `-fno-exceptions`): set an error `String` and return; propagate up with early returns; the build job reports it as `FinishBuild` did |
| `Godot.Collections.Array`, `Dictionary` | `Array`, `Dictionary` |
| `ArrayMesh`, `Mesh.ArrayType.Vertex` … | `Ref<ArrayMesh>`, `Mesh::ARRAY_VERTEX` … |
| `Vector3`, `Vector2`, `Color`, `Aabb` | `Vector3`, `Vector2`, `Color`, `AABB` |
| `record struct` | plain `struct` with `operator==` and a `hash()` if used as a key |

## Engine conventions

- C++17, no exceptions, no RTTI-dependent code. Tabs for indentation (Godot style).
- Include what you use with engine paths (`#include "core/math/vector3.h"`), and the module's own
  headers as `#include "godotite_mesh.h"` from `build/` or `#include "build/godotite_mesh.h"` from
  the module root.
- File header: use the same comment block as `build/godotite_common.h` (file name + Godotite MIT
  attribution).
- `#pragma once` in headers.
- Build-pipeline classes under `build/` are plain C++ classes (not `Object`), except
  `GodotiteBuildJob`/`GodotiteBuildProgress` which are `RefCounted` and bound with `_bind_methods`.
- Runtime classes (`GodotiteDAG`, `GodotiteLOD`) are `GDCLASS`, with properties bound under the same
  names the GDScript exported (`cluster_count`, `lod_centers`, `error_threshold`, …), so scripts and
  saved scenes keep working.

## Ownership and process

- Each agent writes **only the files it was assigned**. It must not edit other files.
- If it needs something from a file it does not own (a missing declaration, a different signature),
  it does not work around it silently: it lists the request in its final report.
- **Do not run SCons or any build.** The integrator compiles after each wave and routes errors back.
  An agent may run a quick syntax check of its own file if it wants, but not a full engine build.
- Report at the end: files written, anything not ported (with reason), every deviation from the
  original, and every request for another file's owner.
