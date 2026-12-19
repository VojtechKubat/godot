class_name DemoHUD
extends CanvasLayer
## Generic debug HUD: start menu, loading screen, stats panel, frame graph,
## collapsible settings panel, toasts, help overlay and report dialog.
## Everything is built in code. Visible text is Czech.

signal setting_changed(key: String, value: Variant)
signal action_pressed(action: String)
signal preset_chosen(index: int)

const PANEL_WIDTH: float = 330.0
const MARGIN: float = 10.0
const FONT_SIZE: int = 13
const STATS_INTERVAL: float = 0.1

const COL_ACCENT: Color = Color(0.45, 0.82, 1.0)
const COL_TEXT: Color = Color(0.95, 0.96, 0.98)
const COL_DIM: Color = Color(0.68, 0.72, 0.78)
const COL_GOOD: Color = Color(0.45, 0.9, 0.55)
const COL_PANEL: Color = Color(0.05, 0.06, 0.09, 0.80)

const DEFAULT_HELP: PackedStringArray = [
	"# Ovládání",
	"WASD - pohyb, Q / E - dolů / nahoru",
	"Pravé tlačítko myši (držet) - rozhlížení",
	"Shift - rychleji, Ctrl - pomaleji, kolečko - rychlost letu",
	"H - skrýt / zobrazit panely",
]

var _theme: Theme = null
var _font_mono: SystemFont = null
var _root: Control = null

# Left column.
var _left_box: VBoxContainer = null
var _stats_panel: PanelContainer = null
var _stats_vbox: VBoxContainer = null
var _graph_panel: PanelContainer = null
var _graph: DemoFrameGraph = null
var _stat_sections: Array[Dictionary] = []
var _pending_stats: Array[Dictionary] = []
var _has_pending_stats: bool = false
var _stats_applied_once: bool = false
var _tick_accum: float = 0.0

# Settings.
var _settings_panel: PanelContainer = null
var _settings_scroll: ScrollContainer = null
var _settings_vbox: VBoxContainer = null
var _groups: Dictionary = {}
var _controls: Dictionary = {}

# Overlays.
var _toast_box: VBoxContainer = null
var _help_panel: PanelContainer = null
var _help_vbox: VBoxContainer = null
var _help_lines: PackedStringArray = DEFAULT_HELP
var _report_dim: Control = null
var _report_panel: PanelContainer = null
var _report_title: Label = null
var _report_text: TextEdit = null
var _menu_root: Control = null
var _loading_root: Control = null
var _loading_stage: Label = null
var _loading_bar: ProgressBar = null
var _loading_time: Label = null
var _loading_start_ms: int = 0

var _panels_visible: bool = true


func _init() -> void:
	layer = 100
	_font_mono = SystemFont.new()
	_font_mono.font_names = PackedStringArray(["Consolas", "Cascadia Mono", "Courier New", "monospace"])
	_theme = _build_theme()
	_build_all()


func _build_all() -> void:
	_root = Control.new()
	_root.theme = _theme
	_root.set_anchors_preset(Control.PRESET_FULL_RECT)
	_root.mouse_filter = Control.MOUSE_FILTER_IGNORE
	add_child(_root)
	_build_left_column()
	_build_settings_panel()
	_build_toasts()
	_build_help()
	_build_report()
	_build_loading()


func _process(delta: float) -> void:
	if _loading_root != null and _loading_root.visible:
		var secs: float = float(Time.get_ticks_msec() - _loading_start_ms) / 1000.0
		_loading_time.text = "Uplynulo: %.1f s" % secs
	_tick_accum += delta
	if _tick_accum < STATS_INTERVAL:
		return
	_tick_accum = 0.0
	if _has_pending_stats:
		_apply_stats(_pending_stats)
		_has_pending_stats = false
	_fit_settings_height()


# --------------------------------------------------------------------------
# Public API
# --------------------------------------------------------------------------

## Shows the start menu: one clickable card per preset.
func show_start_menu(presets: Array[Dictionary]) -> void:
	if _menu_root != null:
		_menu_root.queue_free()
	_menu_root = _make_overlay()
	var card: PanelContainer = _make_card(640.0)
	_menu_root.get_child(0).add_child(card)
	var box: VBoxContainer = VBoxContainer.new()
	box.add_theme_constant_override("separation", 8)
	card.add_child(box)

	var title: Label = _label("Godotite demo", COL_TEXT, 30)
	title.horizontal_alignment = HORIZONTAL_ALIGNMENT_CENTER
	box.add_child(title)
	var sub: Label = _label("Nanite-style cluster LOD a cache vzdálených stínů v Godotu", COL_ACCENT, 14)
	sub.horizontal_alignment = HORIZONTAL_ALIGNMENT_CENTER
	box.add_child(sub)
	box.add_child(_spacer(4.0))
	box.add_child(_label("Vyber velikost scény", COL_DIM, 13))

	for i: int in presets.size():
		box.add_child(_make_preset_card(presets[i], i))

	box.add_child(_spacer(4.0))
	box.add_child(HSeparator.new())
	var hint: Label = _label("WASD pohyb  |  Q / E dolů / nahoru  |  pravé tlačítko myši = rozhlížení  |  Shift rychleji, Ctrl pomaleji  |  H skrýt panely", COL_DIM, 12)
	hint.autowrap_mode = TextServer.AUTOWRAP_WORD_SMART
	hint.horizontal_alignment = HORIZONTAL_ALIGNMENT_CENTER
	box.add_child(hint)
	_root.add_child(_menu_root)


func show_loading(stage: String, fraction: float) -> void:
	if _menu_root != null:
		_menu_root.hide()
	if not _loading_root.visible:
		_loading_start_ms = Time.get_ticks_msec()
		_loading_root.show()
	_loading_stage.text = stage
	_loading_bar.value = clampf(fraction, 0.0, 1.0) * 100.0


func hide_loading() -> void:
	_loading_root.hide()


## Builds the settings panel from a schema (see the demo contract).
## Enum values are option indices (int); int settings emit int, float settings float.
func set_settings(schema: Array[Dictionary]) -> void:
	for c: Node in _settings_vbox.get_children():
		c.queue_free()
		_settings_vbox.remove_child(c)
	_groups.clear()
	_controls.clear()
	for entry: Dictionary in schema:
		var group_name: String = str(entry.get("group", ""))
		var group: Dictionary = _get_group(group_name)
		var body: VBoxContainer = group["body"]
		body.add_child(_make_setting_row(entry))
	_settings_panel.visible = _panels_visible and not schema.is_empty()


## Updates a control without emitting setting_changed.
func set_setting_value(key: String, value: Variant) -> void:
	if not _controls.has(key):
		return
	var info: Dictionary = _controls[key]
	var ctl: Control = info["control"]
	match str(info["type"]):
		"bool":
			(ctl as CheckButton).set_pressed_no_signal(bool(value))
		"enum":
			var ob: OptionButton = ctl as OptionButton
			if value is String:
				for i: int in ob.item_count:
					if ob.get_item_text(i) == value:
						ob.select(i)
			else:
				ob.select(int(value))
		"float", "int":
			var sl: HSlider = ctl as HSlider
			sl.set_value_no_signal(float(value))
			_update_slider_label(key)


func set_setting_enabled(key: String, enabled: bool) -> void:
	if not _controls.has(key):
		return
	var info: Dictionary = _controls[key]
	var ctl: Control = info["control"]
	if ctl is HSlider:
		(ctl as HSlider).editable = enabled
	elif ctl is BaseButton:
		(ctl as BaseButton).disabled = not enabled
	var row: Control = info["row"]
	row.modulate.a = 1.0 if enabled else 0.45


## Called every frame; text is applied at ~10 Hz.
## sections: [{ "title": String, "rows": [[label, value(, Color)], ...] }, ...]
func update_stats(sections: Array[Dictionary]) -> void:
	_pending_stats = sections
	if not _stats_applied_once:
		_apply_stats(sections)
		_has_pending_stats = false
	else:
		_has_pending_stats = true


func push_frame_sample(frame_ms: float, gpu_ms: float, cpu_ms: float) -> void:
	_graph_panel.visible = true
	_graph.push_sample(frame_ms, gpu_ms, cpu_ms)


func show_message(text: String, seconds: float = 2.5) -> void:
	var panel: PanelContainer = PanelContainer.new()
	panel.add_theme_stylebox_override("panel", _panel_style(0.88, 6, 12, 6))
	panel.size_flags_horizontal = Control.SIZE_SHRINK_CENTER
	panel.mouse_filter = Control.MOUSE_FILTER_IGNORE
	var l: Label = _label(text, COL_TEXT, 14)
	panel.add_child(l)
	_toast_box.add_child(panel)
	while _toast_box.get_child_count() > 5:
		var old: Node = _toast_box.get_child(0)
		_toast_box.remove_child(old)
		old.queue_free()
	var tw: Tween = panel.create_tween()
	tw.tween_interval(maxf(seconds, 0.1))
	tw.tween_property(panel, "modulate:a", 0.0, 0.4)
	tw.tween_callback(panel.queue_free)


func show_report(title: String, text: String) -> void:
	_report_title.text = title
	_report_text.text = text
	var vp: Vector2 = _root.get_viewport().get_visible_rect().size
	_report_text.custom_minimum_size = Vector2(minf(780.0, vp.x - 80.0), minf(440.0, vp.y - 160.0))
	_report_dim.show()


func set_help(lines: PackedStringArray) -> void:
	_help_lines = lines
	_rebuild_help()


func toggle_help() -> void:
	_help_panel.visible = not _help_panel.visible


func toggle_visible() -> void:
	_panels_visible = not _panels_visible
	_left_box.visible = _panels_visible
	_settings_panel.visible = _panels_visible and _settings_vbox.get_child_count() > 0


func is_mouse_over_ui() -> bool:
	var m: Vector2 = _root.get_viewport().get_mouse_position()
	var blockers: Array[Control] = [_stats_panel, _graph_panel, _settings_panel, _help_panel, _report_dim, _loading_root, _menu_root]
	for c: Control in blockers:
		if c != null and c.is_visible_in_tree() and c.get_global_rect().has_point(m):
			return true
	return false


# --------------------------------------------------------------------------
# Building: theme and helpers
# --------------------------------------------------------------------------

func _build_theme() -> Theme:
	var t: Theme = Theme.new()
	t.default_font_size = FONT_SIZE
	for type_name: String in ["Button", "OptionButton"]:
		t.set_stylebox("normal", type_name, _button_style(Color(0.17, 0.2, 0.27, 0.95)))
		t.set_stylebox("hover", type_name, _button_style(Color(0.24, 0.3, 0.42, 1.0)))
		t.set_stylebox("pressed", type_name, _button_style(Color(0.3, 0.4, 0.58, 1.0)))
		t.set_stylebox("disabled", type_name, _button_style(Color(0.13, 0.14, 0.17, 0.8)))
		t.set_stylebox("focus", type_name, StyleBoxEmpty.new())
	for state: String in ["normal", "pressed", "disabled", "focus"]:
		t.set_stylebox(state, "CheckButton", _check_style(0.0))
	t.set_stylebox("hover", "CheckButton", _check_style(0.07))
	t.set_stylebox("hover_pressed", "CheckButton", _check_style(0.07))
	# Slider look.
	var groove: StyleBoxFlat = StyleBoxFlat.new()
	groove.bg_color = Color(0.2, 0.23, 0.3)
	groove.set_corner_radius_all(3)
	groove.content_margin_top = 3.0
	groove.content_margin_bottom = 3.0
	t.set_stylebox("slider", "HSlider", groove)
	var fill: StyleBoxFlat = groove.duplicate()
	fill.bg_color = COL_ACCENT * Color(1, 1, 1, 0.85)
	t.set_stylebox("grabber_area", "HSlider", fill)
	t.set_stylebox("grabber_area_highlight", "HSlider", fill)
	return t


func _check_style(alpha: float) -> StyleBoxFlat:
	var s: StyleBoxFlat = _button_style(Color(1, 1, 1, alpha))
	s.content_margin_left = 2.0
	s.content_margin_right = 2.0
	s.content_margin_top = 2.0
	s.content_margin_bottom = 2.0
	return s


func _button_style(col: Color) -> StyleBoxFlat:
	var s: StyleBoxFlat = StyleBoxFlat.new()
	s.bg_color = col
	s.set_corner_radius_all(5)
	s.content_margin_left = 8.0
	s.content_margin_right = 8.0
	s.content_margin_top = 3.0
	s.content_margin_bottom = 3.0
	return s


func _panel_style(alpha: float, radius: int, margin_x: int, margin_y: int) -> StyleBoxFlat:
	var s: StyleBoxFlat = StyleBoxFlat.new()
	s.bg_color = Color(COL_PANEL.r, COL_PANEL.g, COL_PANEL.b, alpha)
	s.set_corner_radius_all(radius)
	s.set_border_width_all(1)
	s.border_color = Color(1, 1, 1, 0.09)
	s.content_margin_left = float(margin_x)
	s.content_margin_right = float(margin_x)
	s.content_margin_top = float(margin_y)
	s.content_margin_bottom = float(margin_y)
	return s


func _label(text: String, col: Color = COL_TEXT, font_size: int = FONT_SIZE, mono: bool = false) -> Label:
	var l: Label = Label.new()
	l.text = text
	l.mouse_filter = Control.MOUSE_FILTER_IGNORE
	l.add_theme_color_override("font_color", col)
	l.add_theme_font_size_override("font_size", font_size)
	if mono:
		l.add_theme_font_override("font", _font_mono)
	return l


func _spacer(h: float) -> Control:
	var c: Control = Control.new()
	c.custom_minimum_size = Vector2(0.0, h)
	c.mouse_filter = Control.MOUSE_FILTER_IGNORE
	return c


## Full-screen dimmed overlay (blocks mouse) with a CenterContainer as child 0.
func _make_overlay() -> Control:
	var dim: ColorRect = ColorRect.new()
	dim.color = Color(0.0, 0.0, 0.0, 0.6)
	dim.set_anchors_preset(Control.PRESET_FULL_RECT)
	dim.mouse_filter = Control.MOUSE_FILTER_STOP
	var center: CenterContainer = CenterContainer.new()
	center.set_anchors_preset(Control.PRESET_FULL_RECT)
	center.mouse_filter = Control.MOUSE_FILTER_IGNORE
	dim.add_child(center)
	return dim


func _make_card(min_width: float) -> PanelContainer:
	var card: PanelContainer = PanelContainer.new()
	card.custom_minimum_size = Vector2(min_width, 0.0)
	card.add_theme_stylebox_override("panel", _panel_style(0.96, 12, 24, 20))
	card.mouse_filter = Control.MOUSE_FILTER_STOP
	return card


func _make_preset_card(preset: Dictionary, index: int) -> Control:
	var normal: StyleBoxFlat = _button_style(Color(0.13, 0.16, 0.23, 1.0))
	normal.set_border_width_all(1)
	normal.border_color = Color(1, 1, 1, 0.08)
	normal.content_margin_left = 14.0
	normal.content_margin_right = 14.0
	normal.content_margin_top = 8.0
	normal.content_margin_bottom = 9.0
	var hover: StyleBoxFlat = normal.duplicate()
	hover.bg_color = Color(0.2, 0.28, 0.42, 1.0)
	hover.border_color = COL_ACCENT
	var pc: PanelContainer = PanelContainer.new()
	pc.add_theme_stylebox_override("panel", normal)
	pc.mouse_filter = Control.MOUSE_FILTER_STOP
	pc.mouse_default_cursor_shape = Control.CURSOR_POINTING_HAND
	var v: VBoxContainer = VBoxContainer.new()
	v.add_theme_constant_override("separation", 2)
	v.mouse_filter = Control.MOUSE_FILTER_IGNORE
	pc.add_child(v)
	var head: HBoxContainer = HBoxContainer.new()
	head.mouse_filter = Control.MOUSE_FILTER_IGNORE
	head.add_theme_constant_override("separation", 10)
	v.add_child(head)
	head.add_child(_label(str(preset.get("name", "?")), COL_TEXT, 17))
	if bool(preset.get("cached", false)):
		head.add_child(_label("(v mezipaměti)", COL_GOOD, 13))
	var desc: Label = _label(str(preset.get("description", "")), COL_DIM, 13)
	desc.autowrap_mode = TextServer.AUTOWRAP_WORD_SMART
	v.add_child(desc)
	pc.mouse_entered.connect(pc.add_theme_stylebox_override.bind("panel", hover))
	pc.mouse_exited.connect(pc.add_theme_stylebox_override.bind("panel", normal))
	pc.gui_input.connect(_on_preset_input.bind(index))
	return pc


func _on_preset_input(event: InputEvent, index: int) -> void:
	var mb: InputEventMouseButton = event as InputEventMouseButton
	if mb != null and mb.button_index == MOUSE_BUTTON_LEFT and mb.pressed:
		preset_chosen.emit(index)
		if _menu_root != null:
			_menu_root.hide()


# --------------------------------------------------------------------------
# Building: panels
# --------------------------------------------------------------------------

func _build_left_column() -> void:
	_left_box = VBoxContainer.new()
	_left_box.position = Vector2(MARGIN, MARGIN)
	_left_box.custom_minimum_size = Vector2(PANEL_WIDTH, 0.0)
	_left_box.add_theme_constant_override("separation", 8)
	_left_box.mouse_filter = Control.MOUSE_FILTER_IGNORE
	_root.add_child(_left_box)

	_stats_panel = PanelContainer.new()
	_stats_panel.add_theme_stylebox_override("panel", _panel_style(0.80, 8, 10, 8))
	_stats_panel.mouse_filter = Control.MOUSE_FILTER_STOP
	_stats_panel.visible = false
	_left_box.add_child(_stats_panel)
	_stats_vbox = VBoxContainer.new()
	_stats_vbox.add_theme_constant_override("separation", 6)
	_stats_vbox.mouse_filter = Control.MOUSE_FILTER_IGNORE
	_stats_panel.add_child(_stats_vbox)

	_graph_panel = PanelContainer.new()
	_graph_panel.add_theme_stylebox_override("panel", _panel_style(0.80, 8, 10, 8))
	_graph_panel.mouse_filter = Control.MOUSE_FILTER_STOP
	_graph_panel.visible = false
	_left_box.add_child(_graph_panel)
	_graph = DemoFrameGraph.new()
	_graph.set_fonts(null, _font_mono)
	_graph_panel.add_child(_graph)


func _build_settings_panel() -> void:
	_settings_panel = PanelContainer.new()
	_settings_panel.anchor_left = 1.0
	_settings_panel.anchor_right = 1.0
	_settings_panel.anchor_top = 0.0
	_settings_panel.anchor_bottom = 0.0
	_settings_panel.offset_left = -(PANEL_WIDTH + MARGIN)
	_settings_panel.offset_right = -MARGIN
	_settings_panel.offset_top = MARGIN
	_settings_panel.grow_horizontal = Control.GROW_DIRECTION_BEGIN
	_settings_panel.add_theme_stylebox_override("panel", _panel_style(0.80, 8, 8, 8))
	_settings_panel.mouse_filter = Control.MOUSE_FILTER_STOP
	_settings_panel.visible = false
	_root.add_child(_settings_panel)
	_settings_scroll = ScrollContainer.new()
	_settings_scroll.horizontal_scroll_mode = ScrollContainer.SCROLL_MODE_DISABLED
	_settings_scroll.mouse_filter = Control.MOUSE_FILTER_PASS
	_settings_panel.add_child(_settings_scroll)
	_settings_vbox = VBoxContainer.new()
	_settings_vbox.size_flags_horizontal = Control.SIZE_EXPAND_FILL
	_settings_vbox.add_theme_constant_override("separation", 4)
	_settings_vbox.mouse_filter = Control.MOUSE_FILTER_PASS
	_settings_scroll.add_child(_settings_vbox)


func _build_toasts() -> void:
	_toast_box = VBoxContainer.new()
	_toast_box.anchor_left = 0.5
	_toast_box.anchor_right = 0.5
	_toast_box.anchor_top = 1.0
	_toast_box.anchor_bottom = 1.0
	_toast_box.offset_left = -300.0
	_toast_box.offset_right = 300.0
	_toast_box.offset_bottom = -28.0
	_toast_box.grow_vertical = Control.GROW_DIRECTION_BEGIN
	_toast_box.alignment = BoxContainer.ALIGNMENT_END
	_toast_box.add_theme_constant_override("separation", 6)
	_toast_box.mouse_filter = Control.MOUSE_FILTER_IGNORE
	_root.add_child(_toast_box)


func _build_help() -> void:
	var center: CenterContainer = CenterContainer.new()
	center.set_anchors_preset(Control.PRESET_FULL_RECT)
	center.mouse_filter = Control.MOUSE_FILTER_IGNORE
	_root.add_child(center)
	_help_panel = PanelContainer.new()
	_help_panel.custom_minimum_size = Vector2(460.0, 0.0)
	_help_panel.add_theme_stylebox_override("panel", _panel_style(0.94, 10, 20, 16))
	_help_panel.mouse_filter = Control.MOUSE_FILTER_STOP
	_help_panel.visible = false
	center.add_child(_help_panel)
	_help_vbox = VBoxContainer.new()
	_help_vbox.add_theme_constant_override("separation", 4)
	_help_vbox.mouse_filter = Control.MOUSE_FILTER_IGNORE
	_help_panel.add_child(_help_vbox)
	_rebuild_help()


func _rebuild_help() -> void:
	for c: Node in _help_vbox.get_children():
		_help_vbox.remove_child(c)
		c.queue_free()
	for line: String in _help_lines:
		if line.begins_with("# "):
			var h: Label = _label(line.substr(2), COL_ACCENT, 16)
			_help_vbox.add_child(h)
		elif line.is_empty():
			_help_vbox.add_child(_spacer(6.0))
		else:
			var l: Label = _label(line, COL_TEXT, 13)
			l.autowrap_mode = TextServer.AUTOWRAP_WORD_SMART
			_help_vbox.add_child(l)


func _build_report() -> void:
	_report_dim = _make_overlay()
	_report_dim.hide()
	_root.add_child(_report_dim)
	_report_panel = _make_card(0.0)
	_report_dim.get_child(0).add_child(_report_panel)
	var v: VBoxContainer = VBoxContainer.new()
	v.add_theme_constant_override("separation", 8)
	_report_panel.add_child(v)
	_report_title = _label("", COL_ACCENT, 17)
	v.add_child(_report_title)
	_report_text = TextEdit.new()
	_report_text.editable = false
	_report_text.add_theme_font_override("font", _font_mono)
	_report_text.add_theme_font_size_override("font_size", 12)
	_report_text.add_theme_color_override("font_readonly_color", COL_TEXT)
	var bg: StyleBoxFlat = StyleBoxFlat.new()
	bg.bg_color = Color(0.02, 0.03, 0.05, 0.9)
	bg.set_corner_radius_all(6)
	bg.set_content_margin_all(8.0)
	_report_text.add_theme_stylebox_override("normal", bg)
	_report_text.add_theme_stylebox_override("read_only", bg)
	_report_text.add_theme_stylebox_override("focus", bg)
	v.add_child(_report_text)
	var row: HBoxContainer = HBoxContainer.new()
	row.alignment = BoxContainer.ALIGNMENT_END
	row.add_theme_constant_override("separation", 8)
	v.add_child(row)
	var copy: Button = Button.new()
	copy.text = "Kopírovat"
	copy.focus_mode = Control.FOCUS_NONE
	copy.pressed.connect(_on_report_copy)
	row.add_child(copy)
	var close: Button = Button.new()
	close.text = "Zavřít"
	close.focus_mode = Control.FOCUS_NONE
	close.pressed.connect(_on_report_close)
	row.add_child(close)


func _on_report_copy() -> void:
	DisplayServer.clipboard_set(_report_text.text)
	show_message("Report zkopírován do schránky")


func _on_report_close() -> void:
	_report_dim.hide()
	_report_text.release_focus()


func _build_loading() -> void:
	_loading_root = _make_overlay()
	_loading_root.hide()
	_root.add_child(_loading_root)
	var card: PanelContainer = _make_card(520.0)
	_loading_root.get_child(0).add_child(card)
	var v: VBoxContainer = VBoxContainer.new()
	v.add_theme_constant_override("separation", 10)
	card.add_child(v)
	v.add_child(_label("Načítání scény", COL_TEXT, 22))
	_loading_stage = _label("", COL_ACCENT, 14)
	_loading_stage.autowrap_mode = TextServer.AUTOWRAP_WORD_SMART
	v.add_child(_loading_stage)
	_loading_bar = ProgressBar.new()
	_loading_bar.min_value = 0.0
	_loading_bar.max_value = 100.0
	_loading_bar.custom_minimum_size = Vector2(0.0, 22.0)
	_loading_bar.mouse_filter = Control.MOUSE_FILTER_IGNORE
	var bg: StyleBoxFlat = StyleBoxFlat.new()
	bg.bg_color = Color(0.16, 0.19, 0.26)
	bg.set_corner_radius_all(5)
	var fg: StyleBoxFlat = StyleBoxFlat.new()
	fg.bg_color = COL_ACCENT
	fg.set_corner_radius_all(5)
	_loading_bar.add_theme_stylebox_override("background", bg)
	_loading_bar.add_theme_stylebox_override("fill", fg)
	_loading_bar.add_theme_color_override("font_color", Color(0.02, 0.05, 0.1))
	_loading_bar.add_theme_color_override("font_outline_color", Color(0, 0, 0, 0))
	v.add_child(_loading_bar)
	_loading_time = _label("Uplynulo: 0.0 s", COL_DIM, 13)
	v.add_child(_loading_time)


func _unhandled_key_input(event: InputEvent) -> void:
	var k: InputEventKey = event as InputEventKey
	if k != null and k.pressed and not k.echo and k.keycode == KEY_ESCAPE and _report_dim.visible:
		_on_report_close()
		get_viewport().set_input_as_handled()


# --------------------------------------------------------------------------
# Stats
# --------------------------------------------------------------------------

func _apply_stats(sections: Array[Dictionary]) -> void:
	_stats_applied_once = true
	_stats_panel.visible = not sections.is_empty()
	while _stat_sections.size() < sections.size():
		_stat_sections.append(_make_stat_section())
	for i: int in _stat_sections.size():
		var sw: Dictionary = _stat_sections[i]
		var box: VBoxContainer = sw["box"]
		if i >= sections.size():
			box.hide()
			continue
		box.show()
		var sec: Dictionary = sections[i]
		var header: Label = sw["header"]
		header.text = str(sec.get("title", ""))
		var rows: Array = sec.get("rows", [])
		var grid: GridContainer = sw["grid"]
		var labels: Array = sw["rows"]
		while labels.size() < rows.size():
			var name_l: Label = _label("", COL_DIM, FONT_SIZE)
			name_l.size_flags_horizontal = Control.SIZE_EXPAND_FILL
			name_l.clip_text = true
			name_l.custom_minimum_size = Vector2(90.0, 0.0)
			var val_l: Label = _label("", COL_TEXT, FONT_SIZE, true)
			val_l.horizontal_alignment = HORIZONTAL_ALIGNMENT_RIGHT
			grid.add_child(name_l)
			grid.add_child(val_l)
			labels.append([name_l, val_l])
		for j: int in labels.size():
			var pair: Array = labels[j]
			var nl: Label = pair[0]
			var vl: Label = pair[1]
			if j >= rows.size():
				nl.hide()
				vl.hide()
				continue
			var row: Array = rows[j]
			nl.show()
			vl.show()
			nl.text = str(row[0]) if row.size() > 0 else ""
			vl.text = str(row[1]) if row.size() > 1 else ""
			var col: Color = COL_TEXT
			if row.size() > 2 and row[2] is Color:
				col = row[2]
			vl.add_theme_color_override("font_color", col)


func _make_stat_section() -> Dictionary:
	var box: VBoxContainer = VBoxContainer.new()
	box.add_theme_constant_override("separation", 2)
	box.mouse_filter = Control.MOUSE_FILTER_IGNORE
	var header: Label = _label("", COL_ACCENT, 14)
	box.add_child(header)
	var line: ColorRect = ColorRect.new()
	line.color = Color(COL_ACCENT.r, COL_ACCENT.g, COL_ACCENT.b, 0.3)
	line.custom_minimum_size = Vector2(0.0, 1.0)
	line.mouse_filter = Control.MOUSE_FILTER_IGNORE
	box.add_child(line)
	var grid: GridContainer = GridContainer.new()
	grid.columns = 2
	grid.add_theme_constant_override("h_separation", 12)
	grid.add_theme_constant_override("v_separation", 1)
	grid.mouse_filter = Control.MOUSE_FILTER_IGNORE
	box.add_child(grid)
	_stats_vbox.add_child(box)
	return { "box": box, "header": header, "grid": grid, "rows": [] }


# --------------------------------------------------------------------------
# Settings
# --------------------------------------------------------------------------

func _get_group(group_name: String) -> Dictionary:
	if _groups.has(group_name):
		return _groups[group_name]
	var wrap: VBoxContainer = VBoxContainer.new()
	wrap.add_theme_constant_override("separation", 2)
	wrap.mouse_filter = Control.MOUSE_FILTER_PASS
	var header: Button = Button.new()
	header.flat = true
	header.alignment = HORIZONTAL_ALIGNMENT_LEFT
	header.focus_mode = Control.FOCUS_NONE
	header.add_theme_color_override("font_color", COL_ACCENT)
	header.add_theme_color_override("font_hover_color", Color.WHITE)
	header.add_theme_color_override("font_pressed_color", COL_ACCENT)
	header.add_theme_font_size_override("font_size", 14)
	header.mouse_default_cursor_shape = Control.CURSOR_POINTING_HAND
	wrap.add_child(header)
	var margin: MarginContainer = MarginContainer.new()
	margin.add_theme_constant_override("margin_left", 6)
	margin.add_theme_constant_override("margin_right", 4)
	margin.mouse_filter = Control.MOUSE_FILTER_PASS
	wrap.add_child(margin)
	var body: VBoxContainer = VBoxContainer.new()
	body.add_theme_constant_override("separation", 5)
	body.mouse_filter = Control.MOUSE_FILTER_PASS
	margin.add_child(body)
	_settings_vbox.add_child(wrap)
	var group: Dictionary = { "body": body, "margin": margin, "header": header, "title": group_name, "open": true }
	_groups[group_name] = group
	header.pressed.connect(_toggle_group.bind(group_name))
	_refresh_group_header(group)
	return group


func _toggle_group(group_name: String) -> void:
	var g: Dictionary = _groups[group_name]
	g["open"] = not bool(g["open"])
	_refresh_group_header(g)


func _refresh_group_header(g: Dictionary) -> void:
	var header: Button = g["header"]
	var margin: Control = g["margin"]
	var open: bool = g["open"]
	header.text = "%s  %s" % ["[-]" if open else "[+]", str(g["title"])]
	margin.visible = open


func _make_setting_row(entry: Dictionary) -> Control:
	var key: String = str(entry.get("key", ""))
	var type: String = str(entry.get("type", "bool"))
	var label_text: String = str(entry.get("label", key))
	var tip: String = str(entry.get("tooltip", ""))
	var value: Variant = entry.get("value", 0)
	var row: Control = null
	var ctl: Control = null
	var info: Dictionary = { "type": type }
	match type:
		"bool":
			var cb: CheckButton = CheckButton.new()
			cb.text = label_text
			cb.button_pressed = bool(value)
			cb.focus_mode = Control.FOCUS_NONE
			cb.toggled.connect(_on_bool_toggled.bind(key))
			row = cb
			ctl = cb
		"enum":
			var h: HBoxContainer = HBoxContainer.new()
			h.add_theme_constant_override("separation", 8)
			var l: Label = _label(label_text, COL_TEXT)
			l.mouse_filter = Control.MOUSE_FILTER_PASS
			l.size_flags_horizontal = Control.SIZE_EXPAND_FILL
			l.tooltip_text = tip
			h.add_child(l)
			var ob: OptionButton = OptionButton.new()
			ob.focus_mode = Control.FOCUS_NONE
			ob.fit_to_longest_item = false
			ob.custom_minimum_size = Vector2(130.0, 0.0)
			var opts: PackedStringArray = entry.get("options", PackedStringArray())
			for o: String in opts:
				ob.add_item(o)
			ob.item_selected.connect(_on_enum_selected.bind(key))
			h.add_child(ob)
			row = h
			ctl = ob
			_controls[key] = { "type": type, "row": row, "control": ctl }
			set_setting_value(key, value)
		"float", "int":
			var v: VBoxContainer = VBoxContainer.new()
			v.add_theme_constant_override("separation", 0)
			var top: HBoxContainer = HBoxContainer.new()
			top.mouse_filter = Control.MOUSE_FILTER_PASS
			var l2: Label = _label(label_text, COL_TEXT)
			l2.mouse_filter = Control.MOUSE_FILTER_PASS
			l2.size_flags_horizontal = Control.SIZE_EXPAND_FILL
			l2.tooltip_text = tip
			top.add_child(l2)
			var vl: Label = _label("", COL_ACCENT, FONT_SIZE, true)
			vl.horizontal_alignment = HORIZONTAL_ALIGNMENT_RIGHT
			top.add_child(vl)
			v.add_child(top)
			var sl: HSlider = HSlider.new()
			sl.min_value = float(entry.get("min", 0.0))
			sl.max_value = float(entry.get("max", 1.0))
			var step: float = float(entry.get("step", 0.0))
			if type == "int":
				step = maxf(1.0, roundf(step))
			sl.step = step
			sl.scrollable = false
			sl.focus_mode = Control.FOCUS_NONE
			sl.size_flags_horizontal = Control.SIZE_EXPAND_FILL
			sl.custom_minimum_size = Vector2(0.0, 16.0)
			sl.value = float(value)
			sl.value_changed.connect(_on_slider_changed.bind(key))
			v.add_child(sl)
			row = v
			ctl = sl
			info["value_label"] = vl
			info["suffix"] = str(entry.get("suffix", ""))
			info["decimals"] = _decimals_for_step(step)
		"button":
			var b: Button = Button.new()
			b.text = label_text
			b.focus_mode = Control.FOCUS_NONE
			b.pressed.connect(_on_button_pressed.bind(key))
			row = b
			ctl = b
		_:
			row = _label("? " + key, Color.RED)
			ctl = row
	if type != "enum":
		info["row"] = row
		info["control"] = ctl
		_controls[key] = info
	else:
		_controls[key] = { "type": type, "row": row, "control": ctl }
	ctl.tooltip_text = tip
	if type == "float" or type == "int":
		_update_slider_label(key)
	return row


func _decimals_for_step(step: float) -> int:
	var d: int = 0
	var s: float = absf(step)
	if s <= 0.0:
		return 2
	while d < 4 and absf(s - roundf(s)) > 0.0001:
		s *= 10.0
		d += 1
	return d


func _update_slider_label(key: String) -> void:
	var info: Dictionary = _controls[key]
	var sl: HSlider = info["control"]
	var vl: Label = info["value_label"]
	vl.text = "%s%s" % [String.num(sl.value, int(info["decimals"])), str(info["suffix"])]


func _on_bool_toggled(pressed: bool, key: String) -> void:
	setting_changed.emit(key, pressed)


func _on_enum_selected(index: int, key: String) -> void:
	setting_changed.emit(key, index)


func _on_slider_changed(value: float, key: String) -> void:
	_update_slider_label(key)
	var info: Dictionary = _controls[key]
	if str(info["type"]) == "int":
		setting_changed.emit(key, int(roundf(value)))
	else:
		setting_changed.emit(key, value)


func _on_button_pressed(key: String) -> void:
	action_pressed.emit(key)


## Keeps the settings panel as tall as its content but never taller than the window.
func _fit_settings_height() -> void:
	if _settings_panel == null or not _settings_panel.visible:
		return
	var vp_h: float = _root.get_viewport().get_visible_rect().size.y
	var want: float = _settings_vbox.get_combined_minimum_size().y
	var limit: float = vp_h - 2.0 * MARGIN - 18.0
	_settings_scroll.custom_minimum_size = Vector2(0.0, clampf(want, 40.0, maxf(limit, 40.0)))
