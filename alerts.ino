// ==================== Alerts ====================
// A colored banner across the top of every screen for things worth noticing
// right away: a package delivered (tracking.ino), a failed print (bambu.ino).
// (A Proxmox node going offline uses Home's red card instead, see proxmox.ino.) It blinks a few times,
// stays for a minute, or as long as a /notify asks (a tap dismisses it) and lights the screen up -
// except at night (see night_now()), when it waits quietly for a touch.
// An urgent one (a /notify with "urgent": true, e.g. a water leak) lights the
// screen at night too, keeps it out of night dimming and blinks again every
// 30 s until it's tapped, cleared ({"clear": true}) or its time is up.
// Opaque and only ever shown/hidden, never faded (see blackout_overlay).

#define ALERT_BLINKS 6
#define ALERT_URGENT_REBLINK_S 30

static lv_obj_t *alert_banner = NULL;
static lv_obj_t *alert_lab = NULL;
static uint32_t alert_until_ms = 0;
static uint8_t alert_blinks_left = 0;
static bool alert_active = false;
static bool alert_urgent = false;   // see the top of this file
static bool alert_forever = false;  // show_ms 0: until tapped or cleared
static uint8_t alert_reblink_s = 0;

// Read by night_dim_active(): an urgent banner keeps the screen bright.
bool alert_urgent_showing() { return alert_active && alert_urgent; }

void alert_dismiss_cb(lv_event_t *e)
{
  if (alert_active) Serial.println("[Alert] dismissed");
  alert_active = false;
  alert_urgent = false;
  alert_forever = false;
  alert_until_ms = 0;
  alert_blinks_left = 0;
  lv_obj_add_flag(alert_banner, LV_OBJ_FLAG_HIDDEN);
}

void create_alert_banner()
{
  alert_banner = lv_obj_create(lv_disp_get_layer_top(NULL));
  // In the top strip, above Home's clock (which starts at y ~60) and to the
  // right of the top-left menu hotspot (80 px wide), so neither is covered.
  lv_obj_set_size(alert_banner, 388, 48);
  lv_obj_align(alert_banner, LV_ALIGN_TOP_RIGHT, -8, 6);
  lv_obj_set_style_border_width(alert_banner, 0, LV_PART_MAIN);
  lv_obj_set_style_radius(alert_banner, 14, LV_PART_MAIN);
  lv_obj_set_style_pad_hor(alert_banner, 14, LV_PART_MAIN);
  lv_obj_clear_flag(alert_banner, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_event_cb(alert_banner, alert_dismiss_cb, LV_EVENT_CLICKED, NULL);
  lv_obj_add_flag(alert_banner, LV_OBJ_FLAG_HIDDEN);

  alert_lab = lv_label_create(alert_banner);
  lv_obj_set_width(alert_lab, 360);
  lv_label_set_long_mode(alert_lab, LV_LABEL_LONG_SCROLL_CIRCULAR); // narrower now: scroll long texts
  lv_obj_set_style_text_color(alert_lab, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
  lv_obj_set_style_text_font(alert_lab, &lv_font_ui_18, LV_PART_MAIN);
  lv_obj_center(alert_lab);
}

// LVGL thread only (the *_apply_to_ui() functions call it). show_ms 0 =
// until tapped or cleared.
void alert_show(const char *text, lv_color_t color, uint32_t show_ms, bool urgent)
{
  if (!alert_banner) return;
  Serial.printf("[Alert] %s%s\n", urgent ? "(urgent) " : "", text);
  lv_label_set_text(alert_lab, text);
  lv_obj_set_style_bg_color(alert_banner, color, LV_PART_MAIN);
  lv_obj_clear_flag(alert_banner, LV_OBJ_FLAG_HIDDEN);
  lv_obj_move_foreground(alert_banner);
  alert_active = true;
  alert_urgent = urgent;
  alert_forever = show_ms == 0;
  alert_until_ms = millis() + show_ms;
  alert_blinks_left = ALERT_BLINKS;
  alert_reblink_s = ALERT_URGENT_REBLINK_S;
  alert_wake();
}

// Lights a dimmed screen / ends the screensaver - except at night, unless urgent.
void alert_wake()
{
  if (night_now() && !alert_urgent) return;
  last_activity_ms = millis();
  dim_forced = false;
  backlight_update();
  screensaver_update();
}

// Every second from clock_tick_cb(): blink, then expire.
void alert_tick()
{
  if (!alert_active) return;
  if (alert_blinks_left)
  {
    alert_blinks_left--;
    (alert_blinks_left % 2 ? lv_obj_add_flag : lv_obj_clear_flag)(alert_banner, LV_OBJ_FLAG_HIDDEN);
  }
  else if (alert_urgent && --alert_reblink_s == 0)
  {
    alert_reblink_s = ALERT_URGENT_REBLINK_S;
    alert_blinks_left = ALERT_BLINKS;
  }
  if (!alert_forever && (int32_t)(alert_until_ms - millis()) <= 0) alert_dismiss_cb(NULL);
}
