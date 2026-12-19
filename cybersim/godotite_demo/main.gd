extends Node3D
## Godotite + far shadow cache demo.
##
## Generates (or loads from the user:// cache) a mountain terrain with rocks, flies a camera over it
## and shows what the fork's features do: GodotiteLOD cluster LOD against full detail and Godot's own
## mesh LOD, colouring of clusters by LOD level / error, and the far directional shadow cache.
##
## Command line (after `--`):
##   --preset=small|medium|large   skip the start menu
##   --benchmark                   run the benchmark after loading, print the report and quit
##   --bench-seconds=N             measured seconds per benchmark configuration (default 20)
##   --bench-configs=0,1,0,1       run these configurations (indices) in this order
##   --autotest=<abs dir>          take screenshots of several states into <dir>, print stats, quit
##   --autotest-camera=x,y,z,p,y   camera position and pitch/yaw (degrees) for the screenshots
##   --autotest-states=01,07       only the states whose names start with these
##   --autotest-set=k=v;shader:k=v change settings or terrain shader uniforms before the screenshots
##   --profile[=geometry]          fly for a few seconds, print where the CPU time of a frame goes, quit

const GEOMETRY_LOD := 0
const GEOMETRY_FULL := 1
const GEOMETRY_GODOT_LOD := 2

const GEOMETRY_NAMES: PackedStringArray = ["Godotite LOD (clustery)", "Plné detaily (bez LOD)", "Godot mesh LOD (vestavěný)"]
const COLOR_NAMES: PackedStringArray = ["Žádné", "Podle clusteru", "Podle úrovně LOD", "Podle chyby"]
const FAR_CACHE_NAMES: PackedStringArray = ["Vypnuto", "Ruční (MANUAL)", "Automatická (AUTO)"]
const ATLAS_SIZES: PackedInt32Array = [2048, 4096, 8192, 16384]
const DEBUG_DRAW_NAMES: PackedStringArray = ["Normální", "Drátový model", "Bez stínování", "Překreslování (overdraw)", "Kaskády stínů", "Atlas směrových stínů", "Jen osvětlení"]
const DEBUG_DRAW_MODES: Array[int] = [
	Viewport.DEBUG_DRAW_DISABLED, Viewport.DEBUG_DRAW_WIREFRAME, Viewport.DEBUG_DRAW_UNSHADED,
	Viewport.DEBUG_DRAW_OVERDRAW, Viewport.DEBUG_DRAW_PSSM_SPLITS,
	Viewport.DEBUG_DRAW_DIRECTIONAL_SHADOW_ATLAS, Viewport.DEBUG_DRAW_LIGHTING,
]

const TERRAIN_SHADER := preload("res://world/terrain.gdshader")
const WATER_SHADER := preload("res://world/water.gdshader")

var hud: DemoHUD
var camera: DemoFlybyCamera
var sun: DirectionalLight3D
var environment: Environment
var builder: DemoWorldBuilder
var water: MeshInstance3D

var world: Dictionary = {}
var preset: Dictionary = {}
var terrain: DemoTerrain

# One root per geometry mode, each with the terrain and all rocks.
var geometry_roots: Array[Node3D] = []
var rock_roots: Array[Node3D] = []
var lods: Array[GodotiteLOD] = []
var terrain_lod: GodotiteLOD
var lod_materials: Array[ShaderMaterial] = []   # pushed to by GodotiteLOD (cluster colours)
var plain_materials: Array[ShaderMaterial] = [] # full detail / Godot LOD, colour mode always 0

var settings: Dictionary = {}
var world_ready := false
var benchmark_running := false

# Statistics.
var _frame_times: PackedFloat32Array = []
var _stat_window := 0.0
var _avg_frame_ms := 0.0
var _avg_gpu_ms := 0.0
var _avg_cpu_ms := 0.0
var _max_frame_ms := 0.0
var _cache_updates_prev := 0
var _cache_updates_per_s := 0.0
var _cache_window := 0.0
var _sun_hud_timer := 0.0

var _args: Dictionary = {}


func _ready() -> void:
	_parse_args()
	if not ClassDB.class_exists("GodotiteLOD"):
		push_error("This demo needs the cybersim Godot fork with the Godotite module.")
		get_tree().quit(1)
		return
	# Wireframe index buffers are only made for meshes created after this call.
	RenderingServer.set_debug_generate_wireframes(true)
	RenderingServer.viewport_set_measure_render_time(get_viewport().get_viewport_rid(), true)

	_make_environment()
	_make_sun()
	camera = DemoFlybyCamera.new()
	camera.name = "Camera"
	add_child(camera)
	camera.make_current()
	camera.position = Vector3(0, 600, 900)
	camera.look_at(Vector3.ZERO)

	hud = DemoHUD.new()
	add_child(hud)
	hud.preset_chosen.connect(_on_preset_chosen)
	hud.setting_changed.connect(_on_setting_changed)
	hud.action_pressed.connect(_on_action)
	hud.set_help(_help_lines())

	builder = DemoWorldBuilder.new()
	builder.name = "WorldBuilder"
	add_child(builder)
	builder.progress.connect(func(stage: String, fraction: float) -> void: hud.show_loading(stage, fraction))
	builder.finished.connect(_on_world_built)

	var presets := DemoWorldBuilder.presets()
	if _args.has("preset"):
		for i in presets.size():
			if presets[i].id == _args.preset:
				_on_preset_chosen.call_deferred(i)
				return
		push_warning("Unknown preset '%s'." % _args.preset)
	var menu: Array[Dictionary] = []
	for p in presets:
		var entry := p.duplicate()
		entry.cached = DemoWorldBuilder.is_cached(p)
		menu.append(entry)
	hud.show_start_menu(menu)


func _parse_args() -> void:
	for a in OS.get_cmdline_user_args():
		var s: String = a.trim_prefix("--")
		var eq := s.find("=")
		if eq >= 0:
			_args[s.substr(0, eq)] = s.substr(eq + 1)
		else:
			_args[s] = true


# --- Scene setup -------------------------------------------------------------------------------

func _make_environment() -> void:
	var sky_material := ProceduralSkyMaterial.new()
	sky_material.sky_top_color = Color(0.22, 0.42, 0.75)
	sky_material.sky_horizon_color = Color(0.66, 0.74, 0.84)
	sky_material.ground_horizon_color = Color(0.66, 0.74, 0.84)
	sky_material.ground_bottom_color = Color(0.25, 0.3, 0.35)
	sky_material.sun_angle_max = 20.0
	var sky := Sky.new()
	sky.sky_material = sky_material
	environment = Environment.new()
	environment.background_mode = Environment.BG_SKY
	environment.sky = sky
	environment.ambient_light_source = Environment.AMBIENT_SOURCE_SKY
	environment.ambient_light_energy = 0.45
	environment.reflected_light_source = Environment.REFLECTION_SOURCE_SKY
	environment.tonemap_mode = Environment.TONE_MAPPER_AGX
	environment.fog_enabled = true
	environment.fog_light_color = Color(0.7, 0.77, 0.86)
	environment.fog_density = 0.00018
	environment.fog_sun_scatter = 0.15
	environment.fog_aerial_perspective = 0.6
	environment.fog_sky_affect = 0.25
	environment.glow_enabled = true
	environment.glow_intensity = 0.3
	environment.glow_bloom = 0.02
	environment.ssao_enabled = false
	var world_environment := WorldEnvironment.new()
	world_environment.environment = environment
	add_child(world_environment)


func _make_sun() -> void:
	sun = DirectionalLight3D.new()
	sun.name = "Sun"
	sun.light_energy = 1.7
	sun.light_color = Color(1.0, 0.96, 0.9)
	sun.shadow_enabled = true
	sun.directional_shadow_mode = DirectionalLight3D.SHADOW_PARALLEL_4_SPLITS
	sun.directional_shadow_blend_splits = true
	sun.directional_shadow_max_distance = 1500.0
	sun.directional_shadow_split_1 = 0.03
	sun.directional_shadow_split_2 = 0.1
	sun.directional_shadow_split_3 = 0.3
	sun.shadow_bias = 0.05
	sun.shadow_normal_bias = 1.5
	sun.directional_shadow_far_cache_mode = DirectionalLight3D.FAR_CACHE_AUTO
	add_child(sun)


func _on_preset_chosen(index: int) -> void:
	preset = DemoWorldBuilder.presets()[index]
	hud.show_loading("Připravuji svět…", 0.0)
	builder.build(preset)


func _on_world_built(p_world: Dictionary) -> void:
	if p_world.has("error"):
		hud.hide_loading()
		hud.show_report("Sestavení světa selhalo", str(p_world.error))
		push_error("World build failed: %s" % p_world.error)
		return
	world = p_world
	terrain = world.terrain
	_build_scene()
	camera.setup(terrain)
	camera.reset_to_path()
	hud.hide_loading()
	_init_settings()
	world_ready = true
	_cache_updates_prev = sun.get_far_cache_update_count()
	hud.show_message("Svět připraven: %s (%s)" % [preset.name,
			"z mezipaměti" if world.from_cache else "sestaveno za %.0f s" % world.build_seconds], 4.0)
	if _args.has("autotest"):
		_run_autotest.call_deferred()
	elif _args.has("profile"):
		_run_profile.call_deferred()
	elif _args.has("benchmark"):
		_run_benchmark.call_deferred(true)


func _new_terrain_material(kind: int) -> ShaderMaterial:
	var m := ShaderMaterial.new()
	m.shader = TERRAIN_SHADER
	m.set_shader_parameter("material_kind", kind)
	m.set_shader_parameter("max_height", terrain.max_height)
	m.set_shader_parameter("sea_level", terrain.sea_level)
	m.set_shader_parameter("snow_line", 0.7)
	m.set_shader_parameter("color_mode", 0)
	return m


func _build_scene() -> void:
	var rock_dags: Array = world.rock_dags
	var rock_full: Array = world.rock_full
	var rock_godot: Array = world.rock_godot_lod
	var instances: Array = world.rock_instances

	# Materials: GodotiteLOD pushes its DAG's cluster-colour ranges into its material, so every DAG
	# gets its own; the plain ones are shared by the two other modes.
	var terrain_lod_material := _new_terrain_material(0)
	var terrain_plain_material := _new_terrain_material(0)
	lod_materials.append(terrain_lod_material)
	plain_materials.append(terrain_plain_material)
	var rock_lod_materials: Array[ShaderMaterial] = []
	for v in rock_dags.size():
		var m := _new_terrain_material(1)
		rock_lod_materials.append(m)
		lod_materials.append(m)
	var rock_plain_material := _new_terrain_material(1)
	plain_materials.append(rock_plain_material)

	for mode in 3:
		var root := Node3D.new()
		root.name = ["GodotiteLOD", "FullDetail", "GodotMeshLOD"][mode]
		add_child(root)
		geometry_roots.append(root)
		var rocks := Node3D.new()
		rocks.name = "Rocks"
		root.add_child(rocks)
		rock_roots.append(rocks)

		if mode == GEOMETRY_LOD:
			terrain_lod = _make_lod(world.terrain_dag, terrain_lod_material, "Terrain")
			root.add_child(terrain_lod)
		else:
			var mi := MeshInstance3D.new()
			mi.name = "Terrain"
			mi.mesh = world.terrain_full if mode == GEOMETRY_FULL else world.terrain_godot_lod
			mi.material_override = terrain_plain_material
			root.add_child(mi)

		for i in instances.size():
			var inst: Dictionary = instances[i]
			var v: int = inst.variant
			var node: Node3D
			if mode == GEOMETRY_LOD:
				node = _make_lod(rock_dags[v], rock_lod_materials[v], "Rock%d" % i)
			else:
				var mi := MeshInstance3D.new()
				mi.name = "Rock%d" % i
				mi.mesh = rock_full[v] if mode == GEOMETRY_FULL else rock_godot[v]
				mi.material_override = rock_plain_material
				node = mi
			node.transform = inst.transform
			rocks.add_child(node)

	water = MeshInstance3D.new()
	water.name = "Water"
	var plane := PlaneMesh.new()
	plane.size = Vector2(terrain.size, terrain.size) * 4.0
	plane.subdivide_width = 32
	plane.subdivide_depth = 32
	water.mesh = plane
	var water_material := ShaderMaterial.new()
	water_material.shader = WATER_SHADER
	water.material_override = water_material
	water.position.y = terrain.sea_level
	water.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
	add_child(water)


func _make_lod(dag: GodotiteDAG, material: ShaderMaterial, node_name: String) -> GodotiteLOD:
	var lod := GodotiteLOD.new()
	lod.name = node_name
	lod.color_mode = 0
	lod.dag = dag
	lod.material = material
	lods.append(lod)
	return lod


# --- Settings ----------------------------------------------------------------------------------

func _schema() -> Array[Dictionary]:
	return [
		{ key = "geometry", label = "Geometrie", group = "Geometrie a LOD", type = "enum", options = GEOMETRY_NAMES, value = GEOMETRY_LOD,
				tooltip = "Godotite: clustery s LOD po částech. Plné detaily: zdrojová síť. Godot LOD: vestavěné LOD celé sítě. [1] [2] [3]" },
		{ key = "color_mode", label = "Obarvení bloků", group = "Geometrie a LOD", type = "enum", options = COLOR_NAMES, value = 0,
				tooltip = "Obarví clustery podle identity, úrovně detailu nebo chyby (jen Godotite LOD). [C]" },
		{ key = "tint_strength", label = "Síla obarvení", group = "Geometrie a LOD", type = "float", min = 0.0, max = 1.0, step = 0.05, value = 0.75 },
		{ key = "flat_shading", label = "Ploché stínování (fazety)", group = "Geometrie a LOD", type = "bool", value = false,
				tooltip = "Každý trojúhelník jako plocha, aby byla vidět hustota sítě. [X]" },
		{ key = "error_threshold", label = "Práh chyby", group = "Geometrie a LOD", type = "float", min = 0.25, max = 24.0, step = 0.25, value = 2.0, suffix = " px",
				tooltip = "Největší povolená chyba clusteru na obrazovce v pixelech. Vyšší = méně trojúhelníků. [+] [-]" },
		{ key = "incremental", label = "Inkrementální výběr", group = "Geometrie a LOD", type = "bool", value = true,
				tooltip = "Aktualizuje řez z minulého snímku místo výběru od kořene." },
		{ key = "freeze_lod", label = "Zmrazit výběr LOD", group = "Geometrie a LOD", type = "bool", value = false,
				tooltip = "Řez přestane sledovat kameru: odleť a podívej se na něj zvenku. [F]" },
		{ key = "draw_call_budget", label = "Limit draw callů terénu", group = "Geometrie a LOD", type = "int", min = 0, max = 1000, step = 10, value = 0,
				tooltip = "0 = bez limitu. Jinak výběr zhrubne, aby se vešel do limitu." },
		{ key = "rocks", label = "Skály", group = "Geometrie a LOD", type = "bool", value = true },

		{ key = "shadows", label = "Stíny slunce", group = "Stíny", type = "bool", value = true },
		{ key = "far_cache_mode", label = "Cache vzdálené kaskády", group = "Stíny", type = "enum", options = FAR_CACHE_NAMES, value = 2,
				tooltip = "Nejvzdálenější kaskáda se nevykresluje každý snímek, ale drží se v atlasu. [T]" },
		{ key = "far_shadow_proxy", label = "Stínový proxy Godotite", group = "Stíny", type = "bool", value = true,
				tooltip = "Do držené kaskády kreslí Godotite statický řez s chybou zhruba jednoho texelu místo řezu pro kameru. Změny LOD ji pak nezneplatňují a kreslí se méně trojúhelníků. [P]" },
		{ key = "proxy_error_scale", label = "Chyba proxy (× texel)", group = "Stíny", type = "float", min = 0.25, max = 8.0, step = 0.25, value = 1.0, suffix = "×",
				tooltip = "Povolená chyba stínového proxy v násobcích velikosti texelu držené kaskády." },
		{ key = "far_cache_near_scale", label = "Rozlišení blízkých kaskád", group = "Stíny", type = "float", min = 0.25, max = 1.0, step = 0.05, value = 1.0,
				tooltip = "Relativní rozlišení kaskád vykreslovaných každý snímek, když je cache zapnutá." },
		{ key = "far_cache_margin", label = "Rezerva cache", group = "Stíny", type = "float", min = 0.0, max = 1.0, step = 0.05, value = 0.25,
				tooltip = "Jak daleko se kamera může posunout (podíl dosahu stínů), než se cache překreslí." },
		{ key = "far_cache_interval", label = "Max. stáří cache", group = "Stíny", type = "float", min = 0.0, max = 20.0, step = 0.5, value = 4.0, suffix = " s",
				tooltip = "0 = překreslit každý snímek (pro srovnání)." },
		{ key = "shadow_distance", label = "Dosah stínů", group = "Stíny", type = "float", min = 100.0, max = 4000.0, step = 50.0, value = 1500.0, suffix = " m" },
		{ key = "shadow_atlas", label = "Atlas směrových stínů", group = "Stíny", type = "enum", options = PackedStringArray(["2048", "4096", "8192", "16384"]), value = 2 },
		{ key = "sun_elevation", label = "Výška slunce", group = "Stíny", type = "float", min = 2.0, max = 90.0, step = 1.0, value = 28.0, suffix = "°" },
		{ key = "sun_azimuth", label = "Azimut slunce", group = "Stíny", type = "float", min = 0.0, max = 360.0, step = 1.0, value = 135.0, suffix = "°" },
		{ key = "sun_animate", label = "Otáčet sluncem", group = "Stíny", type = "bool", value = false,
				tooltip = "Pomalu otáčí sluncem: ukáže, kdy se cache stínů překresluje kvůli natočení světla." },
		{ key = "request_cache_update", label = "Překreslit cache stínů", group = "Stíny", type = "button" },

		{ key = "autopilot", label = "Automatický průlet", group = "Kamera", type = "bool", value = true,
				tooltip = "[Tab] Pohyb WASD/QE, rozhlížení pravým tlačítkem myši." },
		{ key = "autopilot_speed", label = "Rychlost průletu", group = "Kamera", type = "float", min = 5.0, max = 400.0, step = 5.0, value = 60.0, suffix = " m/s" },
		{ key = "fov", label = "Zorné pole", group = "Kamera", type = "float", min = 30.0, max = 110.0, step = 1.0, value = 70.0, suffix = "°" },
		{ key = "reset_camera", label = "Kamera na začátek trasy", group = "Kamera", type = "button" },

		{ key = "debug_draw", label = "Ladicí zobrazení", group = "Zobrazení", type = "enum", options = DEBUG_DRAW_NAMES, value = 0,
				tooltip = "Drátový model [V]; kaskády a atlas stínů ukazují práci cache." },
		{ key = "water", label = "Voda", group = "Zobrazení", type = "bool", value = true },
		{ key = "fog", label = "Mlha", group = "Zobrazení", type = "bool", value = true },
		{ key = "ssao", label = "SSAO", group = "Zobrazení", type = "bool", value = false },
		{ key = "render_scale", label = "Rozlišení 3D", group = "Zobrazení", type = "float", min = 0.25, max = 2.0, step = 0.05, value = 1.0, suffix = "×" },
		{ key = "vsync", label = "VSync", group = "Zobrazení", type = "bool", value = false },
		{ key = "max_fps", label = "Limit FPS", group = "Zobrazení", type = "int", min = 0, max = 300, step = 10, value = 0, tooltip = "0 = bez limitu" },

		{ key = "benchmark", label = "Spustit benchmark", group = "Nástroje", type = "button",
				tooltip = "Proletí stejný úsek trasy v několika konfiguracích a porovná časy snímků. [B]" },
		{ key = "screenshot", label = "Snímek obrazovky", group = "Nástroje", type = "button", tooltip = "[F12]" },
	]


func _init_settings() -> void:
	var schema := _schema()
	for entry in schema:
		if entry.type != "button":
			settings[entry.key] = entry.value
	hud.set_settings(schema)
	for key: String in settings:
		_apply_setting(key, settings[key])


func _on_setting_changed(key: String, value: Variant) -> void:
	settings[key] = value
	_apply_setting(key, value)


## Changes a setting from code (keyboard shortcut, benchmark) and mirrors it in the HUD.
func set_setting(key: String, value: Variant) -> void:
	settings[key] = value
	_apply_setting(key, value)
	hud.set_setting_value(key, value)


func _apply_setting(key: String, value: Variant) -> void:
	match key:
		"geometry", "freeze_lod", "rocks":
			_apply_geometry()
		"color_mode":
			for lod in lods:
				lod.color_mode = int(value)
		"tint_strength", "flat_shading":
			for m in lod_materials + plain_materials:
				m.set_shader_parameter(key, value)
		"error_threshold":
			GodotiteLOD.set_global_error_threshold(float(value))
		"incremental":
			for lod in lods:
				lod.incremental_selection = bool(value)
		"draw_call_budget":
			terrain_lod.draw_call_budget = int(value)
		"shadows":
			sun.shadow_enabled = bool(value)
			for k: String in ["far_cache_mode", "far_cache_near_scale", "far_cache_margin", "far_cache_interval", "shadow_distance", "request_cache_update"]:
				hud.set_setting_enabled(k, bool(value))
		"far_cache_mode":
			sun.directional_shadow_far_cache_mode = int(value) as DirectionalLight3D.FarCacheMode
		"far_shadow_proxy":
			for lod in lods:
				lod.far_shadow_proxy = bool(value)
			hud.set_setting_enabled("proxy_error_scale", bool(value))
		"proxy_error_scale":
			_update_proxy_error()
		"far_cache_near_scale":
			sun.directional_shadow_far_cache_near_resolution_scale = float(value)
		"far_cache_margin":
			sun.directional_shadow_far_cache_margin = float(value)
			_update_proxy_error()
		"far_cache_interval":
			sun.directional_shadow_far_cache_update_interval = float(value)
		"shadow_distance":
			sun.directional_shadow_max_distance = float(value)
			_update_proxy_error()
		"shadow_atlas":
			RenderingServer.directional_shadow_atlas_set_size(ATLAS_SIZES[int(value)], true)
			_update_proxy_error()
		"sun_elevation", "sun_azimuth":
			_apply_sun()
		"autopilot":
			if camera.autopilot != bool(value):
				camera.autopilot = bool(value)
		"autopilot_speed":
			camera.autopilot_speed = float(value)
		"fov":
			camera.fov = float(value)
			_update_proxy_error()
		"debug_draw":
			get_viewport().debug_draw = DEBUG_DRAW_MODES[int(value)] as Viewport.DebugDraw
		"water":
			water.visible = bool(value)
		"fog":
			environment.fog_enabled = bool(value)
		"ssao":
			environment.ssao_enabled = bool(value)
		"render_scale":
			get_viewport().scaling_3d_scale = float(value)
		"vsync":
			DisplayServer.window_set_vsync_mode(DisplayServer.VSYNC_ENABLED if value else DisplayServer.VSYNC_DISABLED)
		"max_fps":
			Engine.max_fps = int(value)


func _apply_geometry() -> void:
	var mode: int = settings.get("geometry", GEOMETRY_LOD)
	var rocks_on: bool = settings.get("rocks", true)
	var frozen: bool = settings.get("freeze_lod", false)
	for i in geometry_roots.size():
		geometry_roots[i].visible = i == mode
		rock_roots[i].visible = rocks_on
	# Hidden GodotiteLOD nodes would still select a cut every frame.
	for lod in lods:
		var is_rock := lod != terrain_lod
		lod.auto_update = mode == GEOMETRY_LOD and not frozen and (rocks_on or not is_rock)
	var lod_mode := mode == GEOMETRY_LOD
	for k: String in ["color_mode", "tint_strength", "error_threshold", "incremental", "freeze_lod", "draw_call_budget"]:
		hud.set_setting_enabled(k, lod_mode)


## The proxy's error follows the texel size of the kept cascade, which depends on the shadow
## distance, the atlas, the cache margin and the camera's field of view.
func _update_proxy_error() -> void:
	var texel := GodotiteLOD.estimate_far_cache_texel_size(sun, camera, ATLAS_SIZES[int(settings.get("shadow_atlas", 2))])
	GodotiteLOD.set_global_far_shadow_proxy_error(texel * float(settings.get("proxy_error_scale", 1.0)))


func _apply_sun() -> void:
	sun.rotation_degrees = Vector3(-float(settings.get("sun_elevation", 28.0)), float(settings.get("sun_azimuth", 135.0)), 0.0)


func _on_action(action: String) -> void:
	match action:
		"request_cache_update":
			sun.request_far_cache_update()
			hud.show_message("Vyžádáno překreslení cache stínů")
		"reset_camera":
			camera.reset_to_path()
			set_setting("autopilot", true)
		"benchmark":
			_run_benchmark(false)
		"screenshot":
			_screenshot()


# --- Input -------------------------------------------------------------------------------------

func _unhandled_key_input(event: InputEvent) -> void:
	var key := event as InputEventKey
	if key == null or not key.pressed or key.echo or not world_ready:
		return
	match key.physical_keycode:
		KEY_H:
			hud.toggle_visible()
		KEY_F1:
			hud.toggle_help()
		KEY_TAB:
			set_setting("autopilot", not camera.autopilot)
		KEY_1:
			set_setting("geometry", GEOMETRY_LOD)
		KEY_2:
			set_setting("geometry", GEOMETRY_FULL)
		KEY_3:
			set_setting("geometry", GEOMETRY_GODOT_LOD)
		KEY_C:
			set_setting("color_mode", (int(settings.color_mode) + 1) % COLOR_NAMES.size())
			hud.show_message("Obarvení: " + COLOR_NAMES[settings.color_mode])
		KEY_X:
			set_setting("flat_shading", not settings.flat_shading)
		KEY_F:
			set_setting("freeze_lod", not settings.freeze_lod)
			hud.show_message("Výběr LOD zmrazen" if settings.freeze_lod else "Výběr LOD sleduje kameru")
		KEY_V:
			set_setting("debug_draw", 0 if settings.debug_draw == 1 else 1)
		KEY_P:
			set_setting("far_shadow_proxy", not settings.far_shadow_proxy)
			hud.show_message("Stínový proxy: " + ("zapnutý" if settings.far_shadow_proxy else "vypnutý"))
		KEY_T:
			set_setting("far_cache_mode", (int(settings.far_cache_mode) + 1) % FAR_CACHE_NAMES.size())
			hud.show_message("Cache stínů: " + FAR_CACHE_NAMES[settings.far_cache_mode])
		KEY_EQUAL, KEY_KP_ADD:
			set_setting("error_threshold", minf(float(settings.error_threshold) * 1.5, 24.0))
			hud.show_message("Práh chyby: %.2f px" % settings.error_threshold)
		KEY_MINUS, KEY_KP_SUBTRACT:
			set_setting("error_threshold", maxf(float(settings.error_threshold) / 1.5, 0.25))
			hud.show_message("Práh chyby: %.2f px" % settings.error_threshold)
		KEY_R:
			_on_action("reset_camera")
		KEY_B:
			_run_benchmark(false)
		KEY_F12:
			_screenshot()
		_:
			return
	get_viewport().set_input_as_handled()


func _help_lines() -> PackedStringArray:
	return PackedStringArray([
		"Tab — automatický průlet / volná kamera",
		"WASD — pohyb, Q/E — dolů/nahoru, pravé tlačítko myši — rozhlížení",
		"Shift — rychleji, Ctrl — pomaleji, kolečko — rychlost volné kamery",
		"1 / 2 / 3 — Godotite LOD / plné detaily / Godot mesh LOD",
		"C — obarvení bloků (žádné, cluster, úroveň LOD, chyba)",
		"X — ploché stínování, V — drátový model",
		"F — zmrazit výběr LOD (pak odleť a prohlédni si řez zvenku)",
		"+ / − — práh chyby LOD",
		"T — režim cache vzdálených stínů, P — stínový proxy Godotite",
		"R — kamera na začátek trasy, B — benchmark, F12 — snímek obrazovky",
		"H — skrýt rozhraní, F1 — tato nápověda",
	])


# --- Per frame ---------------------------------------------------------------------------------

func _process(delta: float) -> void:
	if not world_ready:
		return
	if settings.get("sun_animate", false):
		var az := fmod(float(settings.sun_azimuth) + delta * 4.0, 360.0)
		settings.sun_azimuth = az
		_apply_sun()
		_sun_hud_timer += delta
		if _sun_hud_timer > 0.25:
			_sun_hud_timer = 0.0
			hud.set_setting_value("sun_azimuth", az)
	if not benchmark_running and bool(settings.get("autopilot", true)) != camera.autopilot:
		settings.autopilot = camera.autopilot
		hud.set_setting_value("autopilot", camera.autopilot)

	var vp := get_viewport().get_viewport_rid()
	var gpu_ms := RenderingServer.viewport_get_measured_render_time_gpu(vp)
	var cpu_ms := RenderingServer.viewport_get_measured_render_time_cpu(vp) + RenderingServer.get_frame_setup_time_cpu()
	var frame_ms := delta * 1000.0
	hud.push_frame_sample(frame_ms, gpu_ms, cpu_ms)
	_frame_times.append(frame_ms)
	_stat_window += delta
	_avg_gpu_ms = lerpf(_avg_gpu_ms, gpu_ms, 0.05)
	_avg_cpu_ms = lerpf(_avg_cpu_ms, cpu_ms, 0.05)
	if _stat_window >= 0.5:
		var total := 0.0
		_max_frame_ms = 0.0
		for t in _frame_times:
			total += t
			_max_frame_ms = maxf(_max_frame_ms, t)
		_avg_frame_ms = total / _frame_times.size()
		_frame_times.clear()
		_stat_window = 0.0
	_cache_window += delta
	if _cache_window >= 1.0:
		var count := sun.get_far_cache_update_count()
		_cache_updates_per_s = (count - _cache_updates_prev) / _cache_window
		_cache_updates_prev = count
		_cache_window = 0.0
	hud.update_stats(_stat_sections())


func _render_info(type: int, info: int) -> int:
	return RenderingServer.viewport_get_render_info(get_viewport().get_viewport_rid(),
			type as RenderingServer.ViewportRenderInfoType, info as RenderingServer.ViewportRenderInfo)


func _lod_totals() -> Dictionary:
	var t := { clusters = 0, triangles = 0, surfaces = 0, select_us = 0, visited = 0, nodes = 0 }
	if settings.get("geometry", 0) != GEOMETRY_LOD:
		return t
	var rocks_on: bool = settings.get("rocks", true)
	for lod in lods:
		if lod != terrain_lod and not rocks_on:
			continue
		t.clusters += lod.drawn_clusters
		t.triangles += lod.drawn_triangles
		t.surfaces += lod.drawn_surfaces
		t.select_us += lod.last_select_usec
		t.visited += lod.last_visited
		t.nodes += 1
	return t


func _source_triangles() -> int:
	if settings.get("rocks", true):
		return int(world.source_triangles)
	return terrain_lod.full_detail_triangles()


static func _fmt_int(n: int) -> String:
	var s := str(absi(n))
	var out := ""
	while s.length() > 3:
		out = " " + s.substr(s.length() - 3) + out
		s = s.substr(0, s.length() - 3)
	return ("-" if n < 0 else "") + s + out


static func _fmt_mtris(n: int) -> String:
	if n >= 1000000:
		return "%.2f M" % (n / 1000000.0)
	if n >= 1000:
		return "%.0f k" % (n / 1000.0)
	return str(n)


func _stat_sections() -> Array[Dictionary]:
	var good := Color(0.55, 0.9, 0.55)
	var warn := Color(1.0, 0.8, 0.4)
	var bad := Color(1.0, 0.45, 0.4)
	var dim := Color(0.65, 0.68, 0.72)
	var fps := Engine.get_frames_per_second()
	var fps_color := good if fps >= 60 else (warn if fps >= 30 else bad)
	const VIS := RenderingServer.VIEWPORT_RENDER_INFO_TYPE_VISIBLE
	const SHD := RenderingServer.VIEWPORT_RENDER_INFO_TYPE_SHADOW
	const OBJ := RenderingServer.VIEWPORT_RENDER_INFO_OBJECTS_IN_FRAME
	const PRIM := RenderingServer.VIEWPORT_RENDER_INFO_PRIMITIVES_IN_FRAME
	const DC := RenderingServer.VIEWPORT_RENDER_INFO_DRAW_CALLS_IN_FRAME

	var sections: Array[Dictionary] = []
	sections.append({ title = "Výkon", rows = [
		["FPS", "%d" % fps, fps_color],
		["Snímek (průměr / max)", "%.2f / %.1f ms" % [_avg_frame_ms, _max_frame_ms]],
		["GPU", "%.2f ms" % _avg_gpu_ms],
		["CPU vykreslování", "%.2f ms" % _avg_cpu_ms],
		["Video paměť", "%.0f MB" % (Performance.get_monitor(Performance.RENDER_VIDEO_MEM_USED) / 1048576.0)],
		["Paměť procesu", "%.0f MB" % (Performance.get_monitor(Performance.MEMORY_STATIC) / 1048576.0)],
	] })
	sections.append({ title = "Vykreslování (pohled / stíny)", rows = [
		["Trojúhelníky", "%s / %s" % [_fmt_mtris(_render_info(VIS, PRIM)), _fmt_mtris(_render_info(SHD, PRIM))]],
		["Draw cally", "%s / %s" % [_fmt_int(_render_info(VIS, DC)), _fmt_int(_render_info(SHD, DC))]],
		["Objekty", "%s / %s" % [_fmt_int(_render_info(VIS, OBJ)), _fmt_int(_render_info(SHD, OBJ))]],
	] })

	var mode: int = settings.get("geometry", 0)
	var lod_rows: Array = [["Geometrie", GEOMETRY_NAMES[mode]]]
	var source := _source_triangles()
	if mode == GEOMETRY_LOD:
		var t := _lod_totals()
		var ratio := float(t.triangles) / maxf(source, 1.0)
		lod_rows.append_array([
			["Clustery vykreslené", _fmt_int(t.clusters)],
			["Trojúhelníky LOD", "%s z %s" % [_fmt_mtris(t.triangles), _fmt_mtris(source)]],
			["Podíl ze zdroje", "%.1f %%" % (ratio * 100.0), good if ratio < 0.25 else warn],
			["Výběr řezu (%d uzlů)" % t.nodes, "%d µs" % t.select_us],
			["Navštíveno uzlů DAG", _fmt_int(t.visited)],
			["Práh chyby", "%.2f px" % GodotiteLOD.get_global_error_threshold()],
			["Výběr", "ZMRAZEN" if settings.freeze_lod else ("inkrementální" if settings.incremental else "od kořene"),
					warn if settings.freeze_lod else dim],
			["Obarvení", COLOR_NAMES[settings.color_mode]],
		])
	else:
		lod_rows.append(["Zdrojové trojúhelníky", _fmt_mtris(source)])
	sections.append({ title = "Godotite LOD", rows = lod_rows })

	var shadow_rows: Array = []
	if sun.shadow_enabled:
		shadow_rows.append_array([
			["Cache vzdálené kaskády", FAR_CACHE_NAMES[settings.far_cache_mode], good if settings.far_cache_mode != 0 else dim],
			["Překreslení cache", "%s celkem" % _fmt_int(sun.get_far_cache_update_count())],
			["Překreslení / s", "%.1f" % _cache_updates_per_s],
			["Dosah / atlas", "%.0f m / %d" % [sun.directional_shadow_max_distance, ATLAS_SIZES[settings.shadow_atlas]]],
		])
		if settings.far_cache_mode != 0 and mode == GEOMETRY_LOD:
			if settings.far_shadow_proxy:
				var proxy_clusters := 0
				var proxy_tris := 0
				var rocks_on: bool = settings.get("rocks", true)
				for lod in lods:
					if lod == terrain_lod or rocks_on:
						proxy_clusters += lod.get_far_shadow_proxy_clusters()
						proxy_tris += lod.get_far_shadow_proxy_triangles()
				shadow_rows.append(["Stínový proxy", "%s clusterů, %s tris" % [_fmt_int(proxy_clusters), _fmt_mtris(proxy_tris)], good])
				shadow_rows.append(["Chyba proxy", "%.2f m" % GodotiteLOD.get_global_far_shadow_proxy_error()])
			else:
				shadow_rows.append(["Stínový proxy", "vypnutý (kaskáda dostává řez kamery)", warn])
	else:
		shadow_rows.append(["Stíny", "vypnuté", dim])
	sections.append({ title = "Stíny", rows = shadow_rows })

	var p := camera.global_position
	var ground := terrain.height_at(p.x, p.z)
	sections.append({ title = "Kamera", rows = [
		["Režim", ("autopilot %.0f %%" % (camera.path_progress() * 100.0)) if camera.autopilot else "volná"],
		["Rychlost", "%.0f m/s" % camera.current_speed()],
		["Výška nad terénem", "%.0f m" % (p.y - ground)],
		["Pozice", "%.0f, %.0f, %.0f" % [p.x, p.y, p.z]],
	] })
	sections.append({ title = "Svět", rows = [
		["Preset", str(preset.name)],
		["Skály", "%d instancí, %d tvarů" % [world.rock_instances.size(), world.rock_dags.size()]],
		["Zdroj celkem", _fmt_mtris(int(world.source_triangles))],
		["Sestavení", "z mezipaměti" if world.from_cache else "%.0f s" % world.build_seconds],
	] })
	return sections


# --- Tools -------------------------------------------------------------------------------------

func _screenshot(path: String = "") -> void:
	await RenderingServer.frame_post_draw
	if path.is_empty():
		DirAccess.make_dir_recursive_absolute("user://screenshots")
		path = "user://screenshots/godotite_%s.png" % Time.get_datetime_string_from_system().replace(":", "-")
	get_viewport().get_texture().get_image().save_png(path)
	hud.show_message("Uloženo: " + ProjectSettings.globalize_path(path))


func _wait_frames(n: int) -> void:
	for i in n:
		await get_tree().process_frame


func _wait_seconds(s: float) -> void:
	await get_tree().create_timer(s).timeout


const BENCH_CONFIGS: Array[Dictionary] = [
	{ name = "Godotite LOD + cache + proxy", geometry = 0, far_cache_mode = 2 },
	{ name = "Godotite LOD + cache, bez proxy", geometry = 0, far_cache_mode = 2, far_shadow_proxy = false },
	{ name = "Godotite LOD, bez cache stínů", geometry = 0, far_cache_mode = 0 },
	{ name = "Godot mesh LOD + cache stínů", geometry = 2, far_cache_mode = 2 },
	{ name = "Plné detaily + cache stínů", geometry = 1, far_cache_mode = 2 },
	{ name = "Plné detaily, bez cache stínů", geometry = 1, far_cache_mode = 0 },
]


func _run_benchmark(quit_after: bool) -> void:
	if benchmark_running:
		return
	benchmark_running = true
	var seconds := float(_args.get("bench-seconds", "20"))
	var saved := settings.duplicate()
	set_setting("vsync", false)
	set_setting("max_fps", 0)
	set_setting("freeze_lod", false)
	set_setting("color_mode", 0)
	set_setting("debug_draw", 0)
	set_setting("sun_animate", false)
	var speed := 100.0
	var size := get_viewport().get_visible_rect().size
	var lines := PackedStringArray()
	lines.append("Godotite demo — benchmark, preset %s, %d×%d, %.0f s na konfiguraci, kamera %.0f m/s" % [
			preset.name, size.x, size.y, seconds, speed])
	lines.append("GPU: %s" % RenderingServer.get_video_adapter_name())
	lines.append("")
	lines.append("%-32s %7s %7s %7s %7s %7s %9s %9s %10s %7s %6s" % ["konfigurace", "ms avg", "p50", "p95", "p99", "GPU ms", "tris", "tris stín", "stín obn.", "draws", "cache"])
	const VIS := RenderingServer.VIEWPORT_RENDER_INFO_TYPE_VISIBLE
	const SHD := RenderingServer.VIEWPORT_RENDER_INFO_TYPE_SHADOW
	const PRIM := RenderingServer.VIEWPORT_RENDER_INFO_PRIMITIVES_IN_FRAME
	const DC := RenderingServer.VIEWPORT_RENDER_INFO_DRAW_CALLS_IN_FRAME
	# --bench-configs=0,1,0,1 runs a chosen sequence (indices into BENCH_CONFIGS), e.g. to interleave
	# two configurations and see how much the machine drifts between runs.
	var order: Array[int] = []
	if _args.has("bench-configs"):
		for part in String(_args["bench-configs"]).split(","):
			order.append(clampi(int(part), 0, BENCH_CONFIGS.size() - 1))
	else:
		for i in BENCH_CONFIGS.size():
			order.append(i)
	for step in order.size():
		var config: Dictionary = BENCH_CONFIGS[order[step]]
		hud.show_message("Benchmark %d/%d: %s" % [step + 1, order.size(), config.name], seconds + 2.0)
		set_setting("geometry", config.geometry)
		set_setting("far_cache_mode", config.far_cache_mode)
		set_setting("far_shadow_proxy", config.get("far_shadow_proxy", true))
		set_setting("autopilot_speed", speed)
		camera.reset_to_path()
		set_setting("autopilot", true)
		await _wait_seconds(1.5)
		var frames := PackedFloat32Array()
		var gpu := 0.0
		var tris := 0.0
		var shadow_tris := 0.0
		var draws := 0.0
		var cache_start := sun.get_far_cache_update_count()
		var cache_prev := cache_start
		# Shadow triangles of the frames that redrew the kept cascade (the counter and the render
		# info can be a frame apart, so the larger of two frames is taken).
		var update_tris := 0.0
		var updates := 0
		var pending := 0
		var pending_max := 0
		var t0 := Time.get_ticks_usec()
		var last := t0
		while Time.get_ticks_usec() - t0 < int(seconds * 1000000.0):
			await get_tree().process_frame
			var now := Time.get_ticks_usec()
			frames.append((now - last) / 1000.0)
			last = now
			gpu += RenderingServer.viewport_get_measured_render_time_gpu(get_viewport().get_viewport_rid())
			tris += _render_info(VIS, PRIM)
			var frame_shadow_tris := _render_info(SHD, PRIM)
			shadow_tris += frame_shadow_tris
			var cache_now := sun.get_far_cache_update_count()
			if cache_now != cache_prev:
				cache_prev = cache_now
				pending = 2
				pending_max = 0
			if pending > 0:
				pending_max = maxi(pending_max, frame_shadow_tris)
				pending -= 1
				if pending == 0:
					update_tris += pending_max
					updates += 1
			draws += _render_info(VIS, DC) + _render_info(SHD, DC)
		var n := maxf(frames.size(), 1.0)
		var sorted := frames.duplicate()
		sorted.sort()
		var total := 0.0
		for f in frames:
			total += f
		lines.append("%-32s %7.2f %7.2f %7.2f %7.2f %7.2f %9s %9s %10s %7.0f %6d" % [
				config.name, total / n, _percentile(sorted, 0.5), _percentile(sorted, 0.95), _percentile(sorted, 0.99),
				gpu / n, _fmt_mtris(int(tris / n)), _fmt_mtris(int(shadow_tris / n)),
				_fmt_mtris(int(update_tris / updates)) if updates > 0 else "–", draws / n,
				sun.get_far_cache_update_count() - cache_start])
	lines.append("")
	lines.append("tris = trojúhelníky v pohledu za snímek, tris stín = ve stínových mapách, stín obn. = ve stínových mapách při překreslení cache, draws = pohled + stíny, cache = počet překreslení vzdálené kaskády")
	var report := "\n".join(lines)
	print(report)
	DirAccess.make_dir_recursive_absolute("user://benchmarks")
	var path := "user://benchmarks/benchmark_%s.txt" % Time.get_datetime_string_from_system().replace(":", "-")
	var file := FileAccess.open(path, FileAccess.WRITE)
	if file:
		file.store_string(report + "\n")
		file.close()
	for key: String in ["geometry", "far_cache_mode", "far_shadow_proxy", "autopilot_speed", "vsync", "max_fps", "freeze_lod", "color_mode", "debug_draw", "sun_animate"]:
		set_setting(key, saved[key])
	benchmark_running = false
	if quit_after:
		get_tree().quit(0)
	else:
		hud.show_report("Výsledky benchmarku", report + "\n\nUloženo do " + ProjectSettings.globalize_path(path))


static func _percentile(sorted: PackedFloat32Array, q: float) -> float:
	if sorted.is_empty():
		return 0.0
	return sorted[clampi(int(round(q * (sorted.size() - 1))), 0, sorted.size() - 1)]


## Screenshots of the main states, for checking the demo without a person at the window.
func _run_autotest() -> void:
	var dir: String = _args.autotest
	DirAccess.make_dir_recursive_absolute(dir)
	var states: Array[Dictionary] = [
		{ name = "01_lod", set = {} },
		{ name = "02_lod_level", set = { color_mode = 2 } },
		{ name = "03_lod_cluster_flat", set = { color_mode = 1, flat_shading = true } },
		{ name = "04_lod_error", set = { color_mode = 3, flat_shading = false } },
		{ name = "05_full", set = { color_mode = 0, geometry = GEOMETRY_FULL } },
		{ name = "06_godot_lod", set = { geometry = GEOMETRY_GODOT_LOD } },
		{ name = "07_wireframe_lod", set = { geometry = GEOMETRY_LOD, debug_draw = 1 } },
		{ name = "08_pssm", set = { debug_draw = 4 } },
		{ name = "09_shadow_atlas", set = { debug_draw = 5 } },
		{ name = "10_threshold8", set = { debug_draw = 0, error_threshold = 8.0, color_mode = 2 } },
		{ name = "11_proxy_on", set = { error_threshold = 2.0, color_mode = 0, far_shadow_proxy = true } },
		{ name = "12_proxy_off", set = { far_shadow_proxy = false } },
	]
	# Fly a bit, then park the camera on the flight path, so every state shows the same view.
	set_setting("autopilot_speed", float(_args.get("autotest-speed", "60")))
	await _wait_seconds(float(_args.get("autotest-warmup", "4")))
	set_setting("autopilot_speed", 0.0)
	# --autotest-camera=x,y,z,pitch,yaw puts the camera there instead.
	if _args.has("autotest-camera"):
		var c := String(_args["autotest-camera"]).split_floats(",")
		if c.size() >= 5:
			camera.place(Vector3(c[0], c[1], c[2]), c[3], c[4])
			if hud.has_method("set_setting_value"):
				hud.set_setting_value("autopilot", false)
			settings.autopilot = false
	# --autotest-set=key=value;key=value changes settings first; "shader:" keys set a uniform of
	# every terrain and rock material.
	if _args.has("autotest-set"):
		for pair in String(_args["autotest-set"]).split(";", false):
			var kv := pair.split("=")
			if kv.size() != 2:
				continue
			var v: Variant = str_to_var(kv[1])
			if kv[0].begins_with("shader:"):
				for m in lod_materials + plain_materials:
					m.set_shader_parameter(kv[0].trim_prefix("shader:"), v)
			else:
				set_setting(kv[0], v)
	# --autotest-states=01,07 takes only the states whose names start with these.
	if _args.has("autotest-states"):
		var wanted := String(_args["autotest-states"]).split(",")
		states = states.filter(func(st: Dictionary) -> bool:
			for w in wanted:
				if String(st.name).begins_with(w):
					return true
			return false)
	for state: Dictionary in states:
		for key: String in state.set:
			set_setting(key, state.set[key])
		await _wait_frames(30)
		await _screenshot(dir.path_join(String(state.name) + ".png"))
		var line := PackedStringArray()
		for s in _stat_sections():
			for row: Array in s.rows:
				line.append("%s=%s" % [row[0], row[1]])
		print("AUTOTEST %s | %s" % [state.name, " | ".join(line)])
	get_tree().quit(0)


## Where a frame's CPU time goes while flying: script process time, Godotite cut selection, the
## rendering server's CPU time and the GPU, averaged per second.
func _run_profile() -> void:
	var geometry := int(_args.profile) if _args.profile is String else GEOMETRY_LOD
	set_setting("geometry", geometry)
	set_setting("autopilot_speed", 100.0)
	camera.reset_to_path()
	await _wait_seconds(1.5)
	for second in 5:
		var frames := 0
		var frame_ms := 0.0
		var process_ms := 0.0
		var select_us := 0.0
		var render_cpu_ms := 0.0
		var gpu_ms := 0.0
		var t0 := Time.get_ticks_usec()
		var last := t0
		while Time.get_ticks_usec() - t0 < 1000000:
			await get_tree().process_frame
			var now := Time.get_ticks_usec()
			frame_ms += (now - last) / 1000.0
			last = now
			frames += 1
			process_ms += Performance.get_monitor(Performance.TIME_PROCESS) * 1000.0
			select_us += _lod_totals().select_us
			var vp := get_viewport().get_viewport_rid()
			render_cpu_ms += RenderingServer.viewport_get_measured_render_time_cpu(vp) + RenderingServer.get_frame_setup_time_cpu()
			gpu_ms += RenderingServer.viewport_get_measured_render_time_gpu(vp)
		var n := float(maxi(frames, 1))
		print("PROFILE %s s%d: frame %.2f ms | process %.2f ms | select %.0f us | render CPU %.2f ms | GPU %.2f ms | %d fps" % [
				GEOMETRY_NAMES[geometry], second, frame_ms / n, process_ms / n, select_us / n, render_cpu_ms / n, gpu_ms / n, frames])
	get_tree().quit(0)
