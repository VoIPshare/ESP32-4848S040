// ==================== Alerts ====================
// A colored banner across the top of every screen for things worth noticing
// right away: a package delivered (tracking.ino), a failed print (bambu.ino),
// a /notify from Home Assistant.
// (A Proxmox node going offline uses Home's red card instead, see proxmox.ino.) It blinks a few times,
// stays for a minute, or as long as a /notify asks (a tap dismisses it) and lights the screen up -
// except at night (see night_now()), when it waits quietly for a touch.
// An urgent one (a /notify with "urgent": true, e.g. a water leak) lights the
// screen at night too, keeps it out of night dimming and blinks again every
// 30 s until it's tapped, cleared ({"clear": true}) or its time is up.
// Opaque and only ever shown/hidden, never faded (see blackout_overlay).
//
// Queue: one banner shows at a time; the others wait (the banner shows "+N")
// and come up one after the other as each is tapped, cleared or runs out.
// Urgent ones go first and push a normal one off the banner (it comes back
// afterwards with the time it had left). A message with an "id" replaces the
// one with the same id instead of queueing again, and {"clear": true, "id": ...}
// removes just that one; a clear without an id removes them all.
// A wait's time only starts once it is on the banner.

#define ALERT_BLINKS 6
#define ALERT_URGENT_REBLINK_S 30
#define ALERT_QUEUE_MAX 8

struct AlertItem
{
  bool used;
  bool urgent;
  char text[96];
  char id[40];
  uint32_t rgb;
  uint32_t show_ms; // 0 = until tapped or cleared
  uint32_t seq;     // order of arrival
};

// Under data_lock: alert_post()/alert_clear() run on any thread (the web
// server on core 0), alert_service() on the LVGL thread.
static AlertItem alert_items[ALERT_QUEUE_MAX];
static uint32_t alert_seq = 0;
static int alert_cur = -1;              // index of the item on the banner, -1 none
static bool alert_cur_changed = false;  // same id posted again while showing
static volatile bool alert_dirty = false;

// LVGL thread only: the banner and the showing item's blink/timer.
static lv_obj_t *alert_banner = NULL;
static lv_obj_t *alert_lab = NULL;
static uint32_t alert_until_ms = 0;
static uint32_t alert_shown_ms = 0;
static uint8_t alert_blinks_left = 0;
static uint8_t alert_reblink_s = 0;
static bool alert_showing_urgent = false;
static bool alert_showing_forever = false;
static char alert_label_now[112] = "";

// Read by night_dim_active(): an urgent banner keeps the screen bright.
bool alert_urgent_showing() { return alert_cur >= 0 && alert_showing_urgent; }

// Any thread. Queues a banner (see the top of this file); id "" = no id.
void alert_post(const char *text, uint32_t rgb, uint32_t show_ms, bool urgent, const char *id)
{
  data_lock();
  int slot = -1;
  if (id && id[0])
    for (int i = 0; i < ALERT_QUEUE_MAX; i++)
      if (alert_items[i].used && !strcmp(alert_items[i].id, id)) slot = i;
  if (slot >= 0)
  {
    if (slot == alert_cur) alert_cur_changed = true;
  }
  else
  {
    for (int i = 0; i < ALERT_QUEUE_MAX && slot < 0; i++)
      if (!alert_items[i].used) slot = i;
    if (slot < 0)
    {
      // Full: drop the oldest waiting one, a normal one before an urgent one.
      for (int pass = 0; pass < 2 && slot < 0; pass++)
        for (int i = 0; i < ALERT_QUEUE_MAX; i++)
        {
          if (i == alert_cur || (pass == 0 && alert_items[i].urgent)) continue;
          if (slot < 0 || alert_items[i].seq < alert_items[slot].seq) slot = i;
        }
      if (slot >= 0) Serial.printf("[Alert] queue full, dropped: %s\n", alert_items[slot].text);
    }
    if (slot >= 0) alert_items[slot].seq = ++alert_seq;
  }
  if (slot >= 0)
  {
    AlertItem &a = alert_items[slot];
    a.used = true;
    a.urgent = urgent;
    a.rgb = rgb;
    a.show_ms = show_ms;
    strlcpy(a.text, text, sizeof(a.text));
    strlcpy(a.id, id ? id : "", sizeof(a.id));
    Serial.printf("[Alert] %s%s%s%s\n", urgent ? "(urgent) " : "", text, a.id[0] ? "  id=" : "", a.id);
  }
  data_unlock();
  alert_dirty = true;
}

// Older callers (tracking.ino, bambu.ino): a banner without an id.
void alert_show(const char *text, uint32_t rgb, uint32_t show_ms, bool urgent)
{
  alert_post(text, rgb, show_ms, urgent, "");
}

// Any thread. Removes the banner(s) with that id; id "" = all of them.
// Returns how many were removed.
int alert_clear(const char *id)
{
  int n = 0;
  data_lock();
  for (int i = 0; i < ALERT_QUEUE_MAX; i++)
    if (alert_items[i].used && (!id || !id[0] || !strcmp(alert_items[i].id, id)))
    {
      alert_items[i].used = false;
      n++;
    }
  data_unlock();
  if (n) Serial.printf("[Alert] cleared %d%s%s\n", n, id && id[0] ? " id=" : "", id ? id : "");
  alert_dirty = true;
  return n;
}

void alert_dismiss_cb(lv_event_t *e)
{
  data_lock();
  if (alert_cur >= 0)
  {
    Serial.printf("[Alert] dismissed: %s\n", alert_items[alert_cur].text);
    alert_items[alert_cur].used = false;
  }
  data_unlock();
  alert_service();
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

// LVGL thread: puts the right item on the banner. From loop() when the
// queue changed, from a tap and from alert_tick().
void alert_service()
{
  if (!alert_banner) return;
  alert_dirty = false;
  bool show_new = false;
  char text[sizeof(alert_label_now)];
  uint32_t rgb = 0, show_ms = 0;
  bool urgent = false;

  data_lock();
  if (alert_cur >= 0 && !alert_items[alert_cur].used) alert_cur = -1;
  // Next in line: urgent first, then by arrival.
  int best = -1;
  for (int i = 0; i < ALERT_QUEUE_MAX; i++)
  {
    if (!alert_items[i].used || i == alert_cur) continue;
    if (best < 0 || alert_items[i].urgent > alert_items[best].urgent ||
        (alert_items[i].urgent == alert_items[best].urgent && alert_items[i].seq < alert_items[best].seq))
      best = i;
  }
  if (alert_cur >= 0 && best >= 0 && alert_items[best].urgent && !alert_items[alert_cur].urgent)
  {
    // Pushed off by an urgent one: back in line with the time it had left.
    AlertItem &c = alert_items[alert_cur];
    if (c.show_ms)
    {
      int32_t left = (int32_t)(alert_until_ms - millis());
      c.show_ms = left > 5000 ? left : 5000;
    }
    alert_cur = -1;
  }
  if (alert_cur < 0 && best >= 0)
  {
    alert_cur = best;
    show_new = true;
  }
  if (alert_cur >= 0 && alert_cur_changed) show_new = true;
  alert_cur_changed = false;
  int waiting = 0;
  for (int i = 0; i < ALERT_QUEUE_MAX; i++)
    if (alert_items[i].used && i != alert_cur) waiting++;
  if (alert_cur >= 0)
  {
    AlertItem &c = alert_items[alert_cur];
    if (waiting) snprintf(text, sizeof(text), "%s   +%d", c.text, waiting);
    else strlcpy(text, c.text, sizeof(text));
    rgb = c.rgb;
    show_ms = c.show_ms;
    urgent = c.urgent;
  }
  int cur = alert_cur;
  data_unlock();

  if (cur < 0)
  {
    alert_showing_urgent = false;
    alert_label_now[0] = '\0';
    lv_obj_add_flag(alert_banner, LV_OBJ_FLAG_HIDDEN);
    return;
  }
  if (strcmp(text, alert_label_now)) // only when it changed: keeps the scroll going
  {
    strlcpy(alert_label_now, text, sizeof(alert_label_now));
    lv_label_set_text(alert_lab, text);
  }
  if (!show_new) return;
  lv_obj_set_style_bg_color(alert_banner, lv_color_hex(rgb), LV_PART_MAIN);
  lv_obj_clear_flag(alert_banner, LV_OBJ_FLAG_HIDDEN);
  lv_obj_move_foreground(alert_banner);
  alert_showing_urgent = urgent;
  alert_showing_forever = show_ms == 0;
  alert_shown_ms = millis();
  alert_until_ms = alert_shown_ms + show_ms;
  alert_blinks_left = ALERT_BLINKS;
  alert_reblink_s = ALERT_URGENT_REBLINK_S;
  alert_wake();
}

// Lights a dimmed screen / ends the screensaver - except at night, unless urgent.
void alert_wake()
{
  if (night_now() && !alert_showing_urgent) return;
  last_activity_ms = millis();
  dim_forced = false;
  backlight_update();
  screensaver_update();
}

// Every second from clock_tick_cb(): blink, then expire.
void alert_tick()
{
  if (alert_cur < 0) return;
  if (alert_blinks_left)
  {
    alert_blinks_left--;
    (alert_blinks_left % 2 ? lv_obj_add_flag : lv_obj_clear_flag)(alert_banner, LV_OBJ_FLAG_HIDDEN);
  }
  else if (alert_showing_urgent && --alert_reblink_s == 0)
  {
    alert_reblink_s = ALERT_URGENT_REBLINK_S;
    alert_blinks_left = ALERT_BLINKS;
  }
  if (!alert_showing_forever && (int32_t)(alert_until_ms - millis()) <= 0)
  {
    data_lock();
    if (alert_cur >= 0) alert_items[alert_cur].used = false;
    data_unlock();
    alert_service();
  }
}

// From loop(): the queue changed on another thread.
void alert_poll()
{
  if (alert_dirty) alert_service();
}
