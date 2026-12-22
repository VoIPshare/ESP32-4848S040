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
//
// History: the last ALERT_HISTORY_MAX banners, with when they came and how
// they ended (tapped, cleared, timed out...), for the setup page.

#define ALERT_BLINKS 6
#define ALERT_URGENT_REBLINK_S 30
#define ALERT_QUEUE_MAX 8
#define ALERT_HISTORY_MAX 10

enum AlertEnd : uint8_t { AE_WAITING, AE_SHOWING, AE_TAPPED, AE_CLEARED, AE_TIMED_OUT, AE_DROPPED };
static const char *const ALERT_END_NAMES[] = {"waiting", "on the screen", "tapped", "cleared", "timed out", "dropped (queue full)"};

struct AlertLog
{
  uint32_t seq;     // 0 = empty slot
  time_t when;      // 0 if the clock wasn't set yet
  uint32_t up_ms;   // millis() then, for "x min ago" without a clock
  char text[96];
  uint32_t rgb;
  bool urgent;
  uint8_t end;      // AlertEnd
};
static AlertLog alert_log[ALERT_HISTORY_MAX]; // ring, under data_lock
static uint32_t alert_log_seq = 0;

struct AlertItem
{
  bool used;
  bool urgent;
  char text[96];
  char id[48]; // as long as HaEntity.id: Home Assistant alarms use the entity ID
  uint32_t rgb;
  uint32_t show_ms; // 0 = until tapped or cleared
  uint32_t seq;     // order of arrival
  uint32_t log_seq; // its alert_log entry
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

// Under data_lock. Index of that history entry if still in the ring, else -1
// (an int, not a pointer: Arduino's generated prototypes come before the struct).
static int alert_log_find(uint32_t seq)
{
  for (int i = 0; i < ALERT_HISTORY_MAX; i++)
    if (alert_log[i].seq && alert_log[i].seq == seq) return i;
  return -1;
}

static void alert_log_end(int item, uint8_t end)
{
  if (item < 0) return;
  int l = alert_log_find(alert_items[item].log_seq);
  if (l >= 0) alert_log[l].end = end;
}

// Same id? A longer one is compared as it was stored (cut to fit).
static bool alert_id_is(int item, const char *id)
{
  return !strncmp(alert_items[item].id, id, sizeof(alert_items[item].id) - 1);
}

// Any thread. Queues a banner (see the top of this file); id "" = no id.
void alert_post(const char *text, uint32_t rgb, uint32_t show_ms, bool urgent, const char *id)
{
  data_lock();
  int slot = -1;
  if (id && id[0])
    for (int i = 0; i < ALERT_QUEUE_MAX; i++)
      if (alert_items[i].used && alert_id_is(i, id)) slot = i;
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
      if (slot >= 0)
      {
        Serial.printf("[Alert] queue full, dropped: %s\n", alert_items[slot].text);
        alert_log_end(slot, AE_DROPPED);
      }
    }
    if (slot >= 0)
    {
      alert_items[slot].seq = ++alert_seq;
      AlertLog &l = alert_log[alert_log_seq % ALERT_HISTORY_MAX];
      l.seq = ++alert_log_seq;
      time_t now = time(nullptr);
      l.when = now > 1700000000 ? now : 0;
      l.up_ms = millis();
      l.end = AE_WAITING;
      alert_items[slot].log_seq = l.seq;
    }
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
    int l = alert_log_find(a.log_seq);
    if (l >= 0)
    {
      strlcpy(alert_log[l].text, text, sizeof(alert_log[l].text));
      alert_log[l].rgb = rgb;
      alert_log[l].urgent = urgent;
    }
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
    if (alert_items[i].used && (!id || !id[0] || alert_id_is(i, id)))
    {
      alert_log_end(i, AE_CLEARED);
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
    alert_log_end(alert_cur, AE_TAPPED);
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
    alert_log_end(alert_cur, AE_WAITING);
    alert_cur = -1;
  }
  if (alert_cur < 0 && best >= 0)
  {
    alert_cur = best;
    alert_log_end(best, AE_SHOWING);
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
    if (alert_cur >= 0)
    {
      alert_log_end(alert_cur, AE_TIMED_OUT);
      alert_items[alert_cur].used = false;
    }
    data_unlock();
    alert_service();
  }
}

// From loop(): the queue changed on another thread.
void alert_poll()
{
  if (alert_dirty) alert_service();
}

// Setup page: the history table, newest first. Any thread.
String alert_history_html()
{
  AlertLog copy[ALERT_HISTORY_MAX];
  data_lock();
  memcpy(copy, alert_log, sizeof(copy));
  uint32_t last = alert_log_seq;
  data_unlock();
  if (!last) return "<p class='hint'>No messages since the last restart.</p>";
  String h = "<table class='hist'>";
  for (uint32_t k = 0; k < ALERT_HISTORY_MAX && k < last; k++)
  {
    const AlertLog &l = copy[(last - 1 - k) % ALERT_HISTORY_MAX];
    if (!l.seq) continue;
    char when[24];
    struct tm t;
    if (l.when && localtime_r(&l.when, &t)) strftime(when, sizeof(when), "%d/%m %H:%M:%S", &t);
    else snprintf(when, sizeof(when), "%lu min ago", (unsigned long)((millis() - l.up_ms) / 60000UL));
    // LVGL's symbol glyphs (U+F000-F8FF, UTF-8 EF 80-A3 xx) mean nothing in a browser.
    String text;
    for (const char *p = l.text; *p; p++)
    {
      if ((uint8_t)p[0] == 0xEF && (uint8_t)p[1] >= 0x80 && (uint8_t)p[1] <= 0xA3 && p[2]) { p += 2; continue; }
      text += *p;
    }
    text.trim();
    char dot[128];
    snprintf(dot, sizeof(dot), "<span style='display:inline-block;width:10px;height:10px;border-radius:5px;background:#%06lX'></span> ",
             (unsigned long)l.rgb);
    h += String("<tr><td>") + when + "</td><td>" + dot + html_escape(text) + (l.urgent ? " <b>(urgent)</b>" : "") +
         "</td><td>" + ALERT_END_NAMES[l.end < 6 ? l.end : 0] + "</td></tr>";
  }
  return h + "</table>";
}
