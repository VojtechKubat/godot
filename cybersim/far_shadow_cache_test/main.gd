extends Node3D
## Zkušební scéna a kontroly mezipaměti vzdálené kaskády stínů slunce.
##
## Spuštění (okno, ne --headless):
##   godot --path cybersim/far_shadow_cache_test -- --test=all --out=<abs. složka> [--ref=<složka>]
## Testy: disabled, static, rotation, translation, light, timer, request, integrity, mask, auto,
## near_scale, ortho, bench (měření, není součástí all), all.
## `--ref=` je složka se snímky `disabled_*.png` z neupraveného enginu (test `disabled` je porovná).
## Nové vlastnosti se nastavují dynamicky (`set`/`call`), takže skript běží i na neupraveném enginu.

const SHADOW_DIST := 1000.0
const PREFIX := "directional_shadow_far_cache_"
const POSES := [
	[Vector3(0, 120, 0), -15.0, 0.0],
	[Vector3(60, 200, -40), -25.0, 135.0],
	[Vector3(-200, 60, 100), -8.0, 250.0],
]

var sun: DirectionalLight3D
var cam: Camera3D
var mover: MeshInstance3D
var out_dir := ""
var ref_dir := ""
var has_cache := false
var checks := 0
var fails := 0


func _ready() -> void:
	var test := "all"
	for a in OS.get_cmdline_user_args():
		if a.begins_with("--test="):
			test = a.substr(7)
		elif a.begins_with("--out="):
			out_dir = a.substr(6)
		elif a.begins_with("--ref="):
			ref_dir = a.substr(6)
	if out_dir == "":
		out_dir = OS.get_user_data_dir()
	DirAccess.make_dir_recursive_absolute(out_dir)
	_build()
	has_cache = sun.has_method("get_far_cache_update_count")
	print("FSC: mezipaměť v enginu: %s · výstup: %s" % [has_cache, out_dir])
	await _settle(10)

	var all := {
		"disabled": _test_disabled, "static": _test_static, "rotation": _test_rotation,
		"translation": _test_translation, "light": _test_light, "timer": _test_timer,
		"request": _test_request, "integrity": _test_integrity, "mask": _test_mask,
		"auto": _test_auto, "near_scale": _test_near_scale, "ortho": _test_ortho,
		"flags": _test_flags,
	}
	if test == "bench":
		await _bench()
	elif test == "all":
		for n in all:
			if n == "disabled" or has_cache:
				await _run(n, all[n])
	elif all.has(test):
		await _run(test, all[test])
	else:
		print("FSC: neznámý test '%s'" % test)
		fails += 1
	print("FSC VÝSLEDEK: %s (%d kontrol, %d chyb)" % ["OK" if fails == 0 else "CHYBA", checks, fails])
	get_tree().quit(0 if fails == 0 else 1)


func _run(n: String, f: Callable) -> void:
	print("FSC test: %s" % n)
	_reset()
	await _settle(5)
	await f.call()


# ---------------------------------------------------------------- scéna

func _build() -> void:
	var env := Environment.new()
	env.background_mode = Environment.BG_COLOR
	env.background_color = Color(0.45, 0.55, 0.7)
	env.ambient_light_source = Environment.AMBIENT_SOURCE_COLOR
	env.ambient_light_color = Color(0.6, 0.65, 0.75)
	env.ambient_light_energy = 0.6
	var we := WorldEnvironment.new()
	we.environment = env
	add_child(we)

	sun = DirectionalLight3D.new()
	sun.rotation_degrees = Vector3(-50.0, -30.0, 0.0)
	sun.shadow_enabled = true
	sun.directional_shadow_mode = DirectionalLight3D.SHADOW_PARALLEL_4_SPLITS
	sun.directional_shadow_max_distance = SHADOW_DIST
	sun.directional_shadow_split_1 = 0.05
	sun.directional_shadow_split_2 = 0.15
	sun.directional_shadow_split_3 = 0.3
	add_child(sun)

	cam = Camera3D.new()
	cam.fov = 70.0
	cam.near = 0.1
	cam.far = 4000.0
	add_child(cam)
	cam.make_current()

	var ground_mat := StandardMaterial3D.new()
	ground_mat.albedo_color = Color(0.72, 0.72, 0.7)
	var ground := MeshInstance3D.new()
	var gm := BoxMesh.new()
	gm.size = Vector3(8000.0, 1.0, 8000.0)
	ground.mesh = gm
	ground.material_override = ground_mat
	ground.position = Vector3(0.0, -0.5, 0.0)
	add_child(ground)

	# „Město“: mřížka kvádrů s deterministickou výškou (jednotkový kvádr, velikost měřítkem).
	var box := BoxMesh.new()
	var box_mat := StandardMaterial3D.new()
	box_mat.albedo_color = Color(0.55, 0.6, 0.68)
	for ix in range(-24, 25):
		for iz in range(-24, 25):
			var h := 12.0 + float(((ix * 73856093) ^ (iz * 19349663)) & 0x3F) * 1.6
			var mi := MeshInstance3D.new()
			mi.mesh = box
			mi.material_override = box_mat
			mi.scale = Vector3(22.0, h, 22.0)
			mi.position = Vector3(ix * 70.0 + 35.0, h * 0.5, iz * 70.0 + 35.0)
			add_child(mi)

	# Pohyblivý objekt ve vrstvě 2 (test masky vrhačů mezipaměti).
	mover = MeshInstance3D.new()
	mover.mesh = box
	var mover_mat := StandardMaterial3D.new()
	mover_mat.albedo_color = Color(0.9, 0.3, 0.2)
	mover.material_override = mover_mat
	mover.scale = Vector3(30.0, 160.0, 30.0)
	mover.position = Vector3(0.0, 80.0, -630.0)
	mover.layers = 2
	mover.visible = false
	add_child(mover)


func _reset() -> void:
	_cam(0)
	cam.projection = Camera3D.PROJECTION_PERSPECTIVE
	sun.rotation_degrees = Vector3(-50.0, -30.0, 0.0)
	sun.directional_shadow_mode = DirectionalLight3D.SHADOW_PARALLEL_4_SPLITS
	mover.visible = false
	mover.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_ON
	_mover_flags(false, false)
	_cfg({"mode": 0, "update_interval": 4.0, "min_update_interval": 0.0, "margin": 0.25,
		"light_angle_threshold": 0.5, "caster_mask": 0xFFFFFFFF, "bias_scale": 1.0,
		"update_slices": 1, "near_resolution_scale": 1.0})


func _cam(i: int) -> void:
	_cam_at(POSES[i][0], POSES[i][1], POSES[i][2])


func _cam_at(pos: Vector3, pitch: float, yaw: float) -> void:
	cam.position = pos
	cam.rotation_degrees = Vector3(pitch, yaw, 0.0)


func _cfg(props: Dictionary) -> void:
	for k in props:
		sun.set(PREFIX + k, props[k])


func _count() -> int:
	return int(sun.call("get_far_cache_update_count")) if has_cache else -1


func _settle(n: int) -> void:
	for i in n:
		await get_tree().process_frame


func _shot(n: String) -> Image:
	await RenderingServer.frame_post_draw
	var img := get_viewport().get_texture().get_image()
	img.convert(Image.FORMAT_RGB8)
	if n != "":
		img.save_png(out_dir.path_join(n + ".png"))
	return img


## Rozdíl dvou snímků: `same` (bajtová shoda), `px` (pixely s rozdílem kanálu > 8), `share`, `max`.
func _diff(a: Image, b: Image) -> Dictionary:
	var da := a.get_data()
	var db := b.get_data()
	if da == db:
		return {"same": true, "px": 0, "share": 0.0, "max": 0}
	var n := a.get_width() * a.get_height()
	if da.size() != db.size() or n == 0:
		return {"same": false, "px": n, "share": 1.0, "max": 255}
	var px := 0
	var mx := 0
	for i in n:
		var o := i * 3
		var d := maxi(absi(da[o] - db[o]), maxi(absi(da[o + 1] - db[o + 1]), absi(da[o + 2] - db[o + 2])))
		if d > 8:
			px += 1
		if d > mx:
			mx = d
	return {"same": false, "px": px, "share": float(px) / float(n), "max": mx}


func _check(ok: bool, text: String) -> void:
	checks += 1
	if not ok:
		fails += 1
	print("  %s %s" % ["OK   " if ok else "CHYBA", text])


func _dtext(d: Dictionary) -> String:
	return "shodné" if d.same else "liší se %d px (%.3f %%), max %d" % [d.px, d.share * 100.0, d.max]


# ---------------------------------------------------------------- testy

## Vypnutá mezipaměť = neupravený engine (porovnání se snímky z `--ref=`).
func _test_disabled() -> void:
	for i in POSES.size():
		_cam(i)
		await _settle(4)
		var img := await _shot("disabled_%d" % i)
		if ref_dir != "":
			var ref := Image.load_from_file(ref_dir.path_join("disabled_%d.png" % i))
			if ref == null:
				_check(false, "póza %d: chybí referenční snímek" % i)
				continue
			ref.convert(Image.FORMAT_RGB8)
			var d := _diff(img, ref)
			_check(d.same, "póza %d: vypnutá mezipaměť = neupravený engine (%s)" % [i, _dtext(d)])


## Stojící kamera: snímek z mezipaměti = snímek při obnově každý snímek; mezi tím žádná obnova.
func _test_static() -> void:
	for i in POSES.size():
		_cam(i)
		_cfg({"mode": 1, "update_interval": 0.0})
		await _settle(5)
		var c0 := _count()
		await _settle(10)
		_check(_count() - c0 >= 9, "póza %d: interval 0 obnovuje každý snímek (%d za 10)" % [i, _count() - c0])
		var a := await _shot("static_%d_every_frame" % i)
		_cfg({"update_interval": 1000.0})
		await _settle(5)
		c0 = _count()
		await _settle(30)
		_check(_count() == c0, "póza %d: interval 1000 s bez obnovy za 30 snímků (%d)" % [i, _count() - c0])
		var b := await _shot("static_%d_cached" % i)
		var d := _diff(a, b)
		_check(d.same, "póza %d: snímek z mezipaměti = obnova každý snímek (%s)" % [i, _dtext(d)])
	# Proti vypnuté mezipaměti se obraz liší (jiné přizpůsobení poslední kaskády) – jen výpis.
	_cam(0)
	_cfg({"mode": 0})
	await _settle(5)
	var off := await _shot("static_0_disabled")
	_cfg({"mode": 1, "update_interval": 1000.0})
	await _settle(5)
	var on := await _shot("static_0_enabled")
	print("  INFO  zapnuto proti vypnuto: %s" % _dtext(_diff(off, on)))


## Otáčení kamery mezipaměť nezneplatní a obraz je shodný s čerstvou obnovou.
func _test_rotation() -> void:
	_cfg({"mode": 1, "update_interval": 1000.0})
	await _settle(5)
	var c0 := _count()
	for yaw in [45.0, 90.0, 180.0, 270.0]:
		for pitch in [-15.0, -60.0, 20.0]:
			_cam_at(POSES[0][0], pitch, yaw)
			await _settle(3)
			var cached := await _shot("rot_%d_%d_cached" % [int(yaw), int(pitch)])
			_check(_count() == c0, "otočení %d°/%d°: bez obnovy" % [int(yaw), int(pitch)])
			_cfg({"update_interval": 0.0})
			await _settle(3)
			var fresh := await _shot("")
			_cfg({"update_interval": 1000.0})
			await _settle(3)
			c0 = _count()
			var d := _diff(cached, fresh)
			_check(d.same, "otočení %d°/%d°: obraz = čerstvá obnova (%s)" % [int(yaw), int(pitch), _dtext(d)])


## Posun v rezervě bez obnovy, posun přes rezervu právě jedna obnova.
func _test_translation() -> void:
	_cfg({"mode": 1, "update_interval": 1000.0, "margin": 0.25})
	await _settle(5)
	var c0 := _count()
	# Rezerva 0,25 × 1000 m = 250 m; posun 150 m se vejde.
	_cam_at(POSES[0][0] + Vector3(140.0, 0.0, 50.0), POSES[0][1], POSES[0][2])
	await _settle(4)
	var cached := await _shot("move_in_cached")
	_check(_count() == c0, "posun 149 m v rezervě: bez obnovy (%d)" % (_count() - c0))
	_cfg({"update_interval": 0.0})
	await _settle(3)
	var fresh := await _shot("move_in_fresh")
	var d := _diff(cached, fresh)
	_check(d.share < 0.003, "posun v rezervě: obraz ≈ čerstvá obnova (%s)" % _dtext(d))
	# Zpět do výchozí polohy, ustálit mezipaměť tam, pak posun 400 m.
	_cam(0)
	await _settle(3)
	_cfg({"update_interval": 1000.0})
	await _settle(5)
	c0 = _count()
	_cam_at(POSES[0][0] + Vector3(400.0, 0.0, 0.0), POSES[0][1], POSES[0][2])
	await _settle(5)
	_check(_count() == c0 + 1, "posun 400 m přes rezervu: právě jedna obnova (%d)" % (_count() - c0))
	cached = await _shot("move_out_cached")
	_cfg({"update_interval": 0.0})
	await _settle(3)
	fresh = await _shot("move_out_fresh")
	d = _diff(cached, fresh)
	_check(d.same, "posun přes rezervu: obraz = čerstvá obnova (%s)" % _dtext(d))
	# Větší dosah stínů se do pokrytí nevejde → obnova.
	_cfg({"update_interval": 1000.0})
	await _settle(5)
	c0 = _count()
	sun.directional_shadow_max_distance = SHADOW_DIST * 1.5
	await _settle(5)
	_check(_count() == c0 + 1, "dosah stínů × 1,5: právě jedna obnova (%d)" % (_count() - c0))
	sun.directional_shadow_max_distance = SHADOW_DIST


## Otočení světla pod prahem bez obnovy, nad prahem obnova.
func _test_light() -> void:
	_cfg({"mode": 1, "update_interval": 1000.0, "light_angle_threshold": 0.5})
	await _settle(5)
	var c0 := _count()
	sun.rotation_degrees = Vector3(-50.2, -30.0, 0.0)
	await _settle(5)
	_check(_count() == c0, "světlo o 0,2° (práh 0,5°): bez obnovy (%d)" % (_count() - c0))
	sun.rotation_degrees = Vector3(-50.8, -30.0, 0.0)
	await _settle(5)
	_check(_count() == c0 + 1, "světlo o 0,8°: jedna obnova (%d)" % (_count() - c0))
	# Nejkratší odstup měkkých obnov: další otočení nad práh se odloží.
	_cfg({"min_update_interval": 1.0})
	c0 = _count()
	sun.rotation_degrees = Vector3(-51.6, -30.0, 0.0)
	await _settle(5)
	_check(_count() == c0, "otočení o 0,8° s odstupem 1 s: zatím bez obnovy (%d)" % (_count() - c0))
	await get_tree().create_timer(1.2).timeout
	await _settle(3)
	_check(_count() == c0 + 1, "po uplynutí odstupu: jedna obnova (%d)" % (_count() - c0))
	# Velký skok (nad 4× práh) se neodkládá.
	c0 = _count()
	sun.rotation_degrees = Vector3(-60.0, -30.0, 0.0)
	await _settle(5)
	_check(_count() == c0 + 1, "skok o 8,4°: obnova hned (%d)" % (_count() - c0))


## Časový interval obnovy.
func _test_timer() -> void:
	_cfg({"mode": 1, "update_interval": 0.5})
	await _settle(5)
	var c0 := _count()
	await get_tree().create_timer(2.25).timeout
	var n := _count() - c0
	_check(n >= 3 and n <= 5, "interval 0,5 s: 3–5 obnov za 2,25 s (%d)" % n)


## Výslovná žádost o obnovu.
func _test_request() -> void:
	_cfg({"mode": 1, "update_interval": 1000.0})
	await _settle(5)
	var c0 := _count()
	sun.call("request_far_cache_update")
	await _settle(5)
	_check(_count() == c0 + 1, "žádost o obnovu: právě jedna obnova (%d)" % (_count() - c0))
	_cfg({"mode": 0})
	await _settle(5)
	c0 = _count()
	await _settle(10)
	_check(_count() == c0, "vypnutý režim: čítač se nemění (%d)" % (_count() - c0))


## Druhé světlo, velikost atlasu a režim kaskád mezipaměť nerozbijí.
func _test_integrity() -> void:
	_cfg({"mode": 1, "update_interval": 1000.0})
	await _settle(5)
	var base := await _shot("integrity_base")

	var sun2 := DirectionalLight3D.new()
	sun2.rotation_degrees = Vector3(-35.0, 120.0, 0.0)
	sun2.light_energy = 0.3
	sun2.shadow_enabled = true
	sun2.directional_shadow_max_distance = 300.0
	add_child(sun2)
	await _settle(6)
	var two_cached := await _shot("integrity_two_cached")
	_cfg({"update_interval": 0.0})
	await _settle(3)
	var two_fresh := await _shot("integrity_two_fresh")
	var d := _diff(two_cached, two_fresh)
	_check(d.same, "dvě světla: mezipaměť = čerstvá obnova (%s)" % _dtext(d))
	_cfg({"update_interval": 1000.0})
	await _settle(3)
	sun2.queue_free()
	await _settle(6)
	var after := await _shot("integrity_after_second")
	d = _diff(base, after)
	_check(d.same, "po odebrání druhého světla: obraz jako před ním (%s)" % _dtext(d))

	for size in [8192, 2048, 4096]:
		RenderingServer.directional_shadow_atlas_set_size(size, true)
		await _settle(6)
		var cached := await _shot("integrity_atlas_%d_cached" % size)
		_cfg({"update_interval": 0.0})
		await _settle(3)
		var fresh := await _shot("")
		_cfg({"update_interval": 1000.0})
		await _settle(3)
		d = _diff(cached, fresh)
		_check(d.same, "atlas %d: mezipaměť = čerstvá obnova (%s)" % [size, _dtext(d)])
	d = _diff(base, await _shot("integrity_atlas_back"))
	_check(d.same, "atlas zpět na 4096: obraz jako na začátku (%s)" % _dtext(d))

	for mode in [DirectionalLight3D.SHADOW_PARALLEL_2_SPLITS, DirectionalLight3D.SHADOW_ORTHOGONAL, DirectionalLight3D.SHADOW_PARALLEL_4_SPLITS]:
		sun.directional_shadow_mode = mode
		await _settle(6)
		var cached := await _shot("integrity_mode_%d_cached" % mode)
		_cfg({"update_interval": 0.0})
		await _settle(3)
		var fresh := await _shot("")
		_cfg({"update_interval": 1000.0})
		await _settle(3)
		d = _diff(cached, fresh)
		_check(d.same, "režim kaskád %d: mezipaměť = čerstvá obnova (%s)" % [mode, _dtext(d)])


## Maska vrhačů mezipaměti: vyloučená vrstva ve vzdálené kaskádě stín nevrhá.
func _test_mask() -> void:
	mover.visible = true
	# Z výšky je stín pohyblivého kvádru na zemi dobře vidět (leží celý ve vzdálené kaskádě).
	_cam_at(Vector3(0.0, 400.0, 0.0), -35.0, 0.0)
	_cfg({"mode": 1, "update_interval": 1000.0, "caster_mask": 1})
	await _settle(6)
	var with_caster := await _shot("mask_excluded_cast_on")
	mover.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
	sun.call("request_far_cache_update")
	await _settle(6)
	var no_caster := await _shot("mask_excluded_cast_off")
	var d := _diff(with_caster, no_caster)
	_check(d.same, "vrstva mimo masku: stín ve vzdálené kaskádě nevzniká (%s)" % _dtext(d))
	mover.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_ON
	_cfg({"caster_mask": 0xFFFFFFFF})
	await _settle(6)
	var included := await _shot("mask_included")
	d = _diff(included, no_caster)
	_check(not d.same and d.px > 200, "vrstva v masce: stín vznikne (%s)" % _dtext(d))


## Režim Auto: změna vrhače v pokrytém objemu mezipaměť zneplatní.
func _test_auto() -> void:
	mover.visible = true
	_cfg({"mode": 2, "update_interval": 1000.0})
	await _settle(6)
	var c0 := _count()
	await _settle(10)
	_check(_count() == c0, "Auto beze změn: bez obnovy (%d)" % (_count() - c0))
	mover.position.x += 50.0
	await _settle(5)
	_check(_count() == c0 + 1, "Auto, posun vrhače: jedna obnova (%d)" % (_count() - c0))
	c0 = _count()
	mover.visible = false
	await _settle(5)
	_check(_count() == c0 + 1, "Auto, skrytí vrhače: jedna obnova (%d)" % (_count() - c0))
	c0 = _count()
	mover.visible = true
	await _settle(5)
	_check(_count() == c0 + 1, "Auto, zobrazení vrhače: jedna obnova (%d)" % (_count() - c0))
	c0 = _count()
	mover.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
	await _settle(5)
	_check(_count() == c0 + 1, "Auto, vypnutí vrhání stínu: jedna obnova (%d)" % (_count() - c0))
	c0 = _count()
	mover.position.x -= 50.0
	await _settle(5)
	_check(_count() == c0, "Auto, posun objektu bez stínu: bez obnovy (%d)" % (_count() - c0))
	mover.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_ON
	await _settle(5)
	# Vrstva mimo masku vrhačů mezipaměti se nepočítá (změna masky sama obnoví hned).
	_cfg({"caster_mask": 1})
	await _settle(5)
	c0 = _count()
	mover.position.x += 50.0
	await _settle(5)
	_check(_count() == c0, "Auto, posun vrhače mimo masku: bez obnovy (%d)" % (_count() - c0))
	# Změna vrstvy vrhače: vstup do masky i odchod z ní obnoví.
	var layers_before := mover.layers
	mover.layers = 1
	await _settle(5)
	_check(_count() == c0 + 1, "Auto, vrhač vstoupil do masky změnou vrstvy: jedna obnova (%d)" % (_count() - c0))
	c0 = _count()
	mover.layers = layers_before
	await _settle(5)
	_check(_count() == c0 + 1, "Auto, vrhač opustil masku změnou vrstvy: jedna obnova (%d)" % (_count() - c0))
	_cfg({"caster_mask": 0xFFFFFFFF})
	await _settle(5)
	# Odchod z pokrytého objemu obnoví, pohyb mimo něj už ne.
	c0 = _count()
	mover.position = Vector3(6000.0, 80.0, 0.0)
	await _settle(5)
	_check(_count() == c0 + 1, "Auto, odchod vrhače z pokrytého objemu: jedna obnova (%d)" % (_count() - c0))
	c0 = _count()
	mover.position = Vector3(6500.0, 80.0, 0.0)
	await _settle(5)
	_check(_count() == c0, "Auto, pohyb mimo pokrytý objem: bez obnovy (%d)" % (_count() - c0))
	# Nejkratší odstup: série změn dá jednu obnovu až po něm.
	mover.position = Vector3(0.0, 80.0, -630.0)
	await _settle(5)
	_cfg({"min_update_interval": 1.0})
	c0 = _count()
	for i in 20:
		mover.position.x = float(i) * 5.0
		await get_tree().process_frame
	_check(_count() == c0, "Auto, série změn s odstupem 1 s: zatím bez obnovy (%d)" % (_count() - c0))
	await get_tree().create_timer(1.2).timeout
	await _settle(3)
	_check(_count() == c0 + 1, "Auto, po uplynutí odstupu: jedna obnova (%d)" % (_count() - c0))
	# Režim Manual změny vrhačů nesleduje.
	_cfg({"mode": 1, "min_update_interval": 0.0})
	await _settle(5)
	c0 = _count()
	mover.position.x += 50.0
	await _settle(5)
	_check(_count() == c0, "Manual, posun vrhače: bez obnovy (%d)" % (_count() - c0))
	mover.position = Vector3(0.0, 80.0, -630.0)


## Nižší rozlišení blízkých kaskád: s atlasem 8192 a měřítkem 0,5 vypadají jako s atlasem 4096.
func _test_near_scale() -> void:
	# Pohled strmě dolů: v záběru jsou jen blízké kaskády (hloubka do 300 m).
	_cam_at(Vector3(0.0, 150.0, 0.0), -80.0, 0.0)
	_cfg({"mode": 1, "update_interval": 1000.0})
	await _settle(6)
	var base := await _shot("near_scale_4096_full")
	RenderingServer.directional_shadow_atlas_set_size(8192, true)
	_cfg({"near_resolution_scale": 0.5})
	await _settle(6)
	var half := await _shot("near_scale_8192_half")
	var d := _diff(base, half)
	_check(d.share < 0.002, "atlas 8192 × 0,5 = atlas 4096 v blízkých kaskádách (%s)" % _dtext(d))
	_cfg({"near_resolution_scale": 1.0})
	await _settle(6)
	var full := await _shot("near_scale_8192_full")
	d = _diff(base, full)
	_check(not d.same, "atlas 8192 × 1,0 se od atlasu 4096 liší (%s)" % _dtext(d))
	# Vzdálená kaskáda měřítko nepoužívá: po jeho změně se neobnovuje.
	# (Žádost o obnovu vystředí mezipaměť na novou polohu kamery – posun o 30 m je v rezervě.)
	_cam(0)
	sun.call("request_far_cache_update")
	await _settle(6)
	var c0 := _count()
	_cfg({"near_resolution_scale": 0.25})
	await _settle(6)
	_check(_count() == c0, "změna měřítka blízkých kaskád vzdálenou neobnoví (%d)" % (_count() - c0))
	await _shot("near_scale_8192_quarter_pose0")
	var cached := await _shot("")
	_cfg({"update_interval": 0.0})
	await _settle(3)
	var fresh := await _shot("")
	d = _diff(cached, fresh)
	_check(d.same, "měřítko 0,25: mezipaměť = čerstvá obnova (%s)" % _dtext(d))
	RenderingServer.directional_shadow_atlas_set_size(4096, true)


# ---------------------------------------------------------------- měření

## Doba vykreslení viewportu (CPU + GPU, ms) pro několik nastavení; strop 240 FPS platí.
## Kamera se otáčí a pomalu letí, takže se střídají snímky s obnovou a bez ní.
## Pravoúhlá kamera mezipaměť nepoužívá (engine u ní dosah stínů ignoruje a kaskády dělí celý
## rozsah hloubky kamery): žádná obnova a obraz jako s vypnutou mezipamětí.
func _test_ortho() -> void:
	_cam_at(Vector3(300, 300, 300), -35.0, 45.0)
	cam.projection = Camera3D.PROJECTION_ORTHOGONAL
	cam.size = 300.0
	_cfg({"mode": 0})
	await _settle(6)
	var off := await _shot("ortho_disabled")
	_cfg({"mode": 1, "update_interval": 0.0})
	await _settle(4)
	var c0 := _count()
	await _settle(10)
	_check(_count() == c0, "pravoúhlá kamera: mezipaměť se nepoužije ani s intervalem 0 (%d obnov)" % (_count() - c0))
	var on := await _shot("ortho_enabled")
	var d := _diff(off, on)
	_check(d.same, "pravoúhlá kamera: obraz jako s vypnutou mezipamětí (%s)" % _dtext(d))
	# Návrat k perspektivě mezipaměť znovu zapne.
	c0 = _count()
	cam.projection = Camera3D.PROJECTION_PERSPECTIVE
	_cfg({"update_interval": 1000.0})
	await _settle(6)
	_check(_count() == c0 + 1, "perspektiva po pravoúhlé kameře: mezipaměť vykreslena jednou (%d)" % (_count() - c0))
	c0 = _count()
	await _settle(10)
	_check(_count() == c0, "perspektiva po pravoúhlé kameře: dál bez obnovy (%d)" % (_count() - c0))


func _bench() -> void:
	var vp := get_viewport().get_viewport_rid()
	RenderingServer.viewport_set_measure_render_time(vp, true)
	var cases := [["vypnuto, atlas 4096", 4096, {"mode": 0}]]
	if has_cache:
		cases.append(["obnova každý snímek", 4096, {"mode": 1, "update_interval": 0.0}])
		cases.append(["mezipaměť 1 s", 4096, {"mode": 1, "update_interval": 1.0}])
		cases.append(["mezipaměť 4 s", 4096, {"mode": 1, "update_interval": 4.0}])
	cases.append(["vypnuto, atlas 8192", 8192, {"mode": 0}])
	if has_cache:
		cases.append(["mezipaměť 4 s, 8192 × 0,5", 8192, {"mode": 1, "update_interval": 4.0, "near_resolution_scale": 0.5}])
	for c in cases:
		_reset()
		RenderingServer.directional_shadow_atlas_set_size(c[1], true)
		_cfg(c[2])
		await _settle(60)
		var cpu := PackedFloat32Array()
		var gpu := 0.0
		var shadow_draws := 0.0
		var n := 1500
		var c0 := _count()
		for i in n:
			cam.rotation_degrees = Vector3(-15.0, float(i) * 0.6, 0.0)
			cam.position = POSES[0][0] + Vector3(float(i) * 0.05, 0.0, 0.0)
			await RenderingServer.frame_post_draw
			cpu.append(RenderingServer.viewport_get_measured_render_time_cpu(vp) + RenderingServer.get_frame_setup_time_cpu())
			gpu += RenderingServer.viewport_get_measured_render_time_gpu(vp)
			shadow_draws += float(RenderingServer.viewport_get_render_info(vp, RenderingServer.VIEWPORT_RENDER_INFO_TYPE_SHADOW, RenderingServer.VIEWPORT_RENDER_INFO_DRAW_CALLS_IN_FRAME))
		var sum := 0.0
		for t in cpu:
			sum += t
		cpu.sort()
		print("FSC bench %-28s CPU %.3f ms (p99 %.3f, max %.3f) · GPU %.3f ms · stínových volání %.1f · obnov %d" % [c[0], sum / n, cpu[int(n * 0.99)], cpu[n - 1], gpu / n, shadow_draws / n, _count() - c0])
	RenderingServer.directional_shadow_atlas_set_size(4096, true)


func _mover_flags(far_only: bool, skip: bool) -> void:
	if has_cache:
		RenderingServer.instance_geometry_set_flag(mover.get_instance(), RenderingServer.INSTANCE_FLAG_FAR_SHADOW_CACHE_ONLY, far_only)
		RenderingServer.instance_geometry_set_flag(mover.get_instance(), RenderingServer.INSTANCE_FLAG_SKIP_FAR_SHADOW_CACHE, skip)


## Instance flags: INSTANCE_FLAG_SKIP_FAR_SHADOW_CACHE keeps an instance out of the kept cascade and
## out of its invalidation, INSTANCE_FLAG_FAR_SHADOW_CACHE_ONLY puts it in the kept cascade only.
func _test_flags() -> void:
	mover.visible = true
	# From above the mover's shadow on the ground lies entirely in the far cascade (as in _test_mask).
	_cam_at(Vector3(0.0, 400.0, 0.0), -35.0, 0.0)
	_cfg({"mode": 1, "update_interval": 1000.0})
	mover.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
	await _settle(6)
	var no_caster := await _shot("flags_no_caster")

	# SKIP: no shadow in the kept cascade.
	mover.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_ON
	_mover_flags(false, true)
	sun.call("request_far_cache_update")
	await _settle(6)
	var d := _diff(await _shot("flags_skip"), no_caster)
	_check(d.same, "SKIP: no shadow in the kept cascade (%s)" % _dtext(d))

	# SKIP in Auto mode: moving, hiding and showing the instance never updates the cache.
	_cfg({"mode": 2})
	await _settle(6)
	var c0 := _count()
	mover.position.x += 50.0
	await _settle(5)
	mover.visible = false
	await _settle(5)
	mover.visible = true
	await _settle(5)
	mover.position.x -= 50.0
	await _settle(5)
	_check(_count() == c0, "SKIP, Auto: changes do not update the cache (%d)" % (_count() - c0))
	# Turning the flag off brings the instance into the kept cascade: one update.
	_mover_flags(false, false)
	await _settle(5)
	_check(_count() == c0 + 1, "SKIP off, Auto: the caster entered the cache, one update (%d)" % (_count() - c0))

	# FAR_SHADOW_CACHE_ONLY with SHADOWS_ONLY draws nothing itself, so the reference is the hidden mover.
	_cfg({"mode": 1})
	mover.visible = false
	sun.call("request_far_cache_update")
	await _settle(6)
	var hidden := await _shot("flags_hidden")
	mover.visible = true
	mover.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_SHADOWS_ONLY
	_mover_flags(true, false)
	sun.call("request_far_cache_update")
	await _settle(6)
	d = _diff(await _shot("flags_far_only"), hidden)
	_check(not d.same and d.px > 200, "FAR_ONLY: shadow in the kept cascade (%s)" % _dtext(d))

	# ... and none while no cascade is kept.
	_cfg({"mode": 0})
	mover.visible = false
	await _settle(6)
	var hidden_disabled := await _shot("flags_hidden_disabled")
	mover.visible = true
	await _settle(6)
	d = _diff(await _shot("flags_far_only_disabled"), hidden_disabled)
	_check(d.same, "FAR_ONLY, cache disabled: no shadow (%s)" % _dtext(d))

	# ... and none in the near cascades: close to the camera the shadow falls within them.
	_cfg({"mode": 1})
	_cam_at(Vector3(0.0, 50.0, -480.0), -12.0, 0.0)
	mover.visible = false
	sun.call("request_far_cache_update")
	await _settle(6)
	var near_hidden := await _shot("flags_near_hidden")
	mover.visible = true
	_mover_flags(false, false)
	await _settle(6)
	d = _diff(await _shot("flags_near_shadows_only"), near_hidden)
	_check(not d.same and d.px > 200, "near: a shadows-only caster casts into the near cascades (%s)" % _dtext(d))
	_mover_flags(true, false)
	sun.call("request_far_cache_update")
	await _settle(6)
	d = _diff(await _shot("flags_near_far_only"), near_hidden)
	_check(d.same, "near: FAR_ONLY casts nothing into the near cascades (%s)" % _dtext(d))
