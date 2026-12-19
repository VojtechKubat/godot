# Godotite demo (cybersim fork)

A generated mountain island with rocks, a camera flying over it, and a HUD that shows what the fork's
features do: **Godotite** cluster LOD and the **far shadow cache** of directional lights. It needs a
binary built from this fork.

```
bin/godot.windows.editor.x86_64.llvm.exe --path cybersim/godotite_demo
```

Pick a scene size in the start menu. The first start of a size generates the terrain and rocks and
builds their DAGs (small ≈ 10 s, medium ≈ 30 s, large ≈ 2 min) and caches them in
`user://godotite_demo_cache/`; later starts load in under a second.

| Size | Terrain | Rocks | Source triangles |
|---|---|---|---|
| small | 512² (0.5 M tris) | 40 instances of 4 shapes | ~6 M |
| medium | 1024² (2.1 M tris) | 90 instances of 6 shapes | ~23 M |
| large | 2048² (8.4 M tris) | 150 instances of 8 shapes | ~60 M |

## What to try

- **Geometry** (keys 1 / 2 / 3): Godotite LOD, full detail, or Godot's built-in mesh LOD. Compare
  triangles, draw calls and GPU time in the stats panel.
- **Block colouring** (C): by cluster, by LOD level, or by error. **Flat shading** (X) and
  **wireframe** (V) show the triangle density.
- **Freeze LOD** (F): the cut stops following the camera. Fly away (Tab, WASD) and look at it from
  outside.
- **Error threshold** (+ / −): the largest screen-space error of a cluster in pixels.
- **Far shadow cache** (T): off, manual or auto. The *Shadow cascades* and *Directional shadow atlas*
  debug views, and the cache update counter, show when the far cascade is redrawn. *Rotate sun*
  shows updates caused by light rotation.
- **Benchmark** (B): flies the same part of the path in five configurations and prints frame time
  percentiles, GPU time, triangles in view and in shadow maps, draw calls and cache updates. Reports
  are saved to `user://benchmarks/`.

Controls: Tab autopilot / free camera, WASD + Q/E move, right mouse button look, Shift / Ctrl speed,
mouse wheel free-flight speed, R back to the path, H hide the HUD, F1 help, F12 screenshot.

## Command line

After `--`: `--preset=small|medium|large` skips the start menu, `--benchmark` runs the benchmark and
quits (`--bench-seconds=N` per configuration), `--autotest=<abs dir>` saves screenshots of the main
states and prints their stats.

## Files

- `main.gd`: scene setup, settings, statistics, benchmark.
- `world/`: terrain and rock generation, DAG building and the cache, terrain and water shaders. The
  terrain shader reads the cluster data GodotiteLOD bakes into a custom vertex channel, so the
  colouring works on top of the normal look.
- `camera/flyby_camera.gd`: flight path over the terrain and the free camera.
- `ui/`: HUD, settings panel, frame time graph.
