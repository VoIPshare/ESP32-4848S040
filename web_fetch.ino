// ==================== Direct data fetches ====================
// Schedules the fetches in direct_fetch.cpp (stocks, calendar, MakerWorld,
// package tracking, live flight status) and copies their results into the
// screens' data. Each service is called directly from the ESP32 - this
// replaces the Google Apps Script web app the dashboard used to read
// everything through, the same way the e-ink dashboard
// (ESP32-eInk-Dashboard) does it.
//
// Everything here runs on network_task, never on the LVGL thread: results
// are copied in under data_lock() and a *_needs_ui_refresh flag tells
// loop() to redraw. Weather and Proxmox keep their own fetchers
// (fetch_weather() in ESP32-4848S040.ino, proxmox_fetch() in proxmox.ino).
//
// This file is named to sort alphabetically after calendar.ino/
// makerworld.ino/stocks.ino/tracking.ino, so the variables it writes into
// (calendar, stocks[], makerworld_stats, tracking[], ...) are already
// declared by the time this compiles - Arduino auto-prototypes functions
// across every tab regardless of order, but plain variables still have to
// be declared before their first use in the concatenated file.

#define STOCKS_FETCH_INTERVAL_MS (10UL * 60UL * 1000UL)
#define CALENDAR_FETCH_INTERVAL_MS (30UL * 60UL * 1000UL)
#define MAKERWORLD_FETCH_INTERVAL_MS (60UL * 60UL * 1000UL) // ~1 MB download, so not too often
#define TRACKING_FETCH_INTERVAL_MS (2UL * 60UL * 60UL * 1000UL)
#define TRACKING_EXPIRE_CHECK_MS (10UL * 60UL * 1000UL)
#define FLIGHT_CHECK_INTERVAL_MS (60UL * 1000UL)
#define CLOCK_RETRY_FETCH_MS (15UL * 1000UL) // calendar retry while the clock isn't set yet

#define FLIGHT_LIVE_BEFORE_S (6 * 3600)     // live flight status starts 6 h before departure
#define FLIGHT_LIVE_REFRESH_S (30 * 60)     // and is refreshed every 30 minutes until landing,
#define FLIGHT_LIVE_FAST_S (10 * 60)        // every 10 minutes within an hour of departure or landing
#define FLIGHT_LIVE_AFTER_MAX_S (3 * 3600)  // safety: never follow a flight more than 3 h past its expected landing
#define FLIGHT_LIVE_MAX_REQUESTS 40         // safety: at most this many AeroDataBox requests per flight
#define FLIGHT_SCHEDULE_REFRESH_S (24 * 3600) // before the live window: real schedule once a day
#define FLIGHT_DEST_WEATHER_S (60 * 60)     // destination weather: hourly

static uint32_t last_stocks_fetch_ms = 0;
static uint32_t last_calendar_fetch_ms = 0;
static uint32_t last_makerworld_fetch_ms = 0;
static bool makerworld_fetch_ok = false; // last fetch worked - for the setup page
static uint32_t last_tracking_fetch_ms = 0;
static uint32_t last_tracking_expire_ms = 0;
static uint32_t last_flight_check_ms = 0;

static bool clock_is_set()
{
  return time(nullptr) > 1700000000;
}

void fetch_stocks()
{
  last_stocks_fetch_ms = millis();
  static DfQuote quotes[STOCK_COUNT];
  int n = 0, failed = 0;
  bool ok = df_fetch_stocks(settings.stock_symbols, quotes, STOCK_COUNT, &n, &failed);
  // Every symbol failed: keep the previous quotes on screen.
  if (!ok && settings.stock_symbols[0]) return;

  data_lock();
  for (int i = 0; i < STOCK_COUNT; i++)
  {
    StockQuote &s = stocks[i];
    if (i < n)
    {
      strlcpy(s.symbol, quotes[i].symbol, sizeof(s.symbol));
      s.price = quotes[i].price;
      s.change_pct = quotes[i].prev_close != 0 ? (quotes[i].price - quotes[i].prev_close) / quotes[i].prev_close * 100.0f : 0.0f;
      s.valid = quotes[i].price > 0;
      s.prev_close = quotes[i].prev_close;
      s.spark_n = quotes[i].spark_n;
      memcpy(s.spark, quotes[i].spark, sizeof(s.spark));
    }
    else
    {
      s.symbol[0] = '\0';
      s.valid = false;
    }
  }
  data_unlock();
  stocks_needs_ui_refresh = true;
  if (failed) Serial.printf("[Stocks] %d symbol(s) failed\n", failed);
}

void fetch_calendar()
{
  if (!calendar_has_feeds())
  {
    last_calendar_fetch_ms = millis();
    data_lock();
    calendar_have_data = false;
    data_unlock();
    calendar_needs_ui_refresh = true;
    return;
  }
  // Recurrence and day boundaries need the local date: retry soon until NTP lands.
  if (!clock_is_set())
  {
    last_calendar_fetch_ms = millis() - CALENDAR_FETCH_INTERVAL_MS + CLOCK_RETRY_FETCH_MS;
    return;
  }
  last_calendar_fetch_ms = millis();

  static CalendarData *staging = NULL;
  if (!staging) staging = (CalendarData *)psram_calloc(sizeof(CalendarData));
  if (!staging) return;

  int failed = 0;
  bool ok = df_fetch_calendar(settings.ics_urls, ICS_MAX_FEEDS, staging, &failed);

  data_lock();
  CalendarData *c = calendar_data();
  if (ok && c)
  {
    memcpy(c, staging, sizeof(CalendarData));
    calendar_have_data = true;
  }
  calendar_fetch_failed = !ok;
  data_unlock();
  calendar_needs_ui_refresh = true;
  if (failed) Serial.printf("[ICS] %d feed(s) failed\n", failed);
}

// The month browsed on the Calendar screen (not this one), when the screen
// asks for it - see cal_month_arrow_cb() in calendar.ino.
void fetch_calendar_view()
{
  cal_view_fetch_req = false;
  int y = cal_view_req_year, m = cal_view_req_month;
  static CalendarData *staging = NULL;
  if (!staging) staging = (CalendarData *)psram_calloc(sizeof(CalendarData));
  if (!staging) return;
  int failed = 0;
  bool ok = df_fetch_calendar(settings.ics_urls, ICS_MAX_FEEDS, staging, &failed, y, m);
  data_lock();
  if (!calendar_view) calendar_view = (CalendarData *)psram_calloc(sizeof(CalendarData));
  if (y == cal_view_req_year && m == cal_view_req_month)
  {
    if (ok && calendar_view)
    {
      memcpy(calendar_view, staging, sizeof(CalendarData));
      cal_view_loaded = true;
    }
    cal_view_failed = !ok;
  }
  data_unlock();
  calendar_needs_ui_refresh = true;
}

void fetch_makerworld()
{
  last_makerworld_fetch_ms = millis();
  if (!settings.makerworld_uid[0])
  {
    makerworld_needs_ui_refresh = true;
    return;
  }

  static DfMakerWorld mw; // ~250 bytes of titles - kept off the task stack
  bool ok = df_fetch_makerworld(settings.makerworld_uid, &mw);
  DfMakerWorldProfile profile;
  bool profile_ok = ok && df_fetch_makerworld_profile(settings.makerworld_uid, &profile);

  data_lock();
  makerworld_fetch_attempted = true;
  makerworld_fetch_ok = ok;
  // A failed fetch keeps the previous totals on screen.
  if (ok)
  {
    MakerWorldStats &s = makerworld_stats;
    s.counter[MW_LIKES] = mw.likes;
    s.counter[MW_DOWNLOADS] = mw.downloads;
    s.counter[MW_PRINTS] = mw.prints;
    s.counter[MW_COLLECTIONS] = mw.collections;
    s.counter[MW_BOOSTS] = mw.boosts;
    s.designs = mw.designs;
    s.top_count = mw.top_count;
    memcpy(s.top_title, mw.top_title, sizeof(s.top_title));
    memcpy(s.top_downloads, mw.top_downloads, sizeof(s.top_downloads));
    memcpy(s.top_likes, mw.top_likes, sizeof(s.top_likes));
    if (profile_ok)
    {
      s.followers = profile.followers;
      s.level = profile.level;
    }
    makerworld_update_today();
    s.valid = true;
  }
  data_unlock();
  makerworld_needs_ui_refresh = true;
}

void fetch_tracking()
{
  last_tracking_fetch_ms = millis();
  if (!settings.pkge_api_key[0])
  {
    data_lock();
    tracking_count = 0;
    data_unlock();
    tracking_needs_ui_refresh = true;
    return;
  }

  TrackingItem found[TRACKING_MAX];
  int n = 0;
  bool ok = df_fetch_tracking(settings.pkge_api_key, found, TRACKING_MAX, &n);

  data_lock();
  tracking_fetch_attempted = true;
  tracking_fetch_ok = ok;
  // A failed fetch keeps the previous list on screen.
  if (ok)
  {
    memcpy(tracking, found, sizeof(TrackingItem) * n);
    tracking_count = n;
  }
  data_unlock();
  tracking_needs_ui_refresh = true;
}

// Delivered parcels stay for a day; drop them without a download.
void tracking_expire()
{
  last_tracking_expire_ms = millis();
  data_lock();
  int before = tracking_count;
  tracking_count = df_tracking_drop_expired(tracking, tracking_count);
  bool changed = tracking_count != before;
  data_unlock();
  if (changed) tracking_needs_ui_refresh = true;
}

// Follows the next flight from the calendar from 6 hours before departure
// until it lands (AeroDataBox), with request caps so a missing "landed"
// status can't burn through the API quota. Returns true if it fetched.
bool flight_maintain()
{
  last_flight_check_ms = millis();
  if (!clock_is_set()) return false;
  time_t now = time(nullptr);

  UpcomingEvent next = {};
  LiveFlight f;
  data_lock();
  if (calendar && calendar_have_data) next = calendar->next_flight;
  f = live_flight;
  data_unlock();

  bool changed = false;
  // A new flight in the calendar (up to 7 days ahead): start following it.
  if (next.start && next.start != f.cal_start)
  {
    f = {};
    f.cal_start = next.start;
    f.cal_end = next.end;
    df_extract_flight_number(next.title, f.number, sizeof(f.number));
    changed = true;
  }

  // Stop 1 h after the actual landing, and in any case at most
  // FLIGHT_LIVE_AFTER_MAX_S after the expected landing (scheduled arrival,
  // else the calendar end), even if "landed" is never reported.
  time_t expected_landing = f.arr_scheduled ? f.arr_scheduled : (f.cal_end > f.cal_start ? f.cal_end : f.cal_start);
  time_t live_limit = expected_landing + FLIGHT_LIVE_AFTER_MAX_S;
  if (f.arr_actual && f.arr_actual + 3600 < live_limit) live_limit = f.arr_actual + 3600;
  bool live_window = f.cal_start && now >= f.cal_start - FLIGHT_LIVE_BEFORE_S && now < live_limit;
  bool finished = f.valid && (!strcmp(f.status, "Arrived") || !strcmp(f.status, "Canceled") || !strcmp(f.status, "Diverted"));
  time_t dep = f.dep_actual ? f.dep_actual : (f.dep_scheduled ? f.dep_scheduled : f.cal_start);
  time_t arr = f.arr_actual ? f.arr_actual : f.arr_scheduled;
  bool near_movement = (now > dep - 3600 && now < dep + 1800) || (arr && now > arr - 3600 && now < arr + 1800);
  time_t refresh = near_movement ? FLIGHT_LIVE_FAST_S : FLIGHT_LIVE_REFRESH_S;
  bool can_fetch = !finished && f.number[0] && settings.aerodatabox_key[0] && f.requests < FLIGHT_LIVE_MAX_REQUESTS;
  bool due = can_fetch && live_window && (f.last_fetch == 0 || now - f.last_fetch >= refresh);
  // The calendar entry only identifies the flight: fetch the real schedule
  // as soon as it appears, then once a day until the live window starts.
  bool schedule_due = can_fetch && !live_window && f.cal_start && now < f.cal_start &&
                      (f.last_fetch == 0 || now - f.last_fetch >= FLIGHT_SCHEDULE_REFRESH_S);
  due = due || schedule_due;

  uint8_t change = 0;
  if (due)
  {
    LiveFlight before = f;
    bool ok = df_fetch_flight(settings.aerodatabox_key, &f);
    // What changed since the last good answer (not on the first one).
    if (ok && before.valid)
    {
      if (strcmp(before.dep_local, f.dep_local)) change |= FLIGHT_CHG_DEP;
      if (strcmp(before.arr_local, f.arr_local)) change |= FLIGHT_CHG_ARR;
      if (strcmp(before.dep_gate, f.dep_gate)) change |= FLIGHT_CHG_GATE;
      if (strcmp(before.dep_terminal, f.dep_terminal)) change |= FLIGHT_CHG_TERMINAL;
      if (strcmp(before.status, f.status)) change |= FLIGHT_CHG_STATUS;
      if (change) Serial.printf("[Flight] Changed (mask 0x%02x)\n", change);
    }
    f.last_fetch = time(nullptr); // also after a failure: retried at the next interval
    f.requests++;
    changed = true;
  }

  // Current weather at the destination, for the Flight screen.
  bool weather_due = f.valid && f.arr_has_location && now < live_limit &&
                     (f.dest_fetch == 0 || now - f.dest_fetch >= FLIGHT_DEST_WEATHER_S);
  if (weather_due)
  {
    f.dest_fetch = now;
    f.dest_valid = df_fetch_current_weather(f.arr_lat, f.arr_lon, &f.dest_temp, &f.dest_wcode) || f.dest_valid;
    changed = true;
  }

  if (changed)
  {
    data_lock();
    live_flight = f;
    data_unlock();
    calendar_needs_ui_refresh = true; // redraws the Home strip
  }
  if (change)
  {
    flight_change_mask |= change;
    flight_change_pending = true; // loop() shows the Flight screen
  }
  return due || weather_due;
}

// Everything again - right after Wi-Fi connects. One per network_task pass, so
// Home Assistant's alarms, /notify and calls don't wait for all of them (each
// one runs into its timeout when the router is back but the internet isn't).
// MakerWorld goes last since it's by far the slowest download.
static void (*const REFETCH[])() = {fetch_weather, proxmox_fetch, fetch_stocks, fetch_calendar, fetch_tracking,
                                    [] { flight_maintain(); }, fetch_makerworld};
#define REFETCH_COUNT (sizeof(REFETCH) / sizeof(REFETCH[0]))
static uint8_t refetch_next = REFETCH_COUNT; // REFETCH_COUNT: done

void refetch_all() { refetch_next = 0; }

// Runs the next one; false when there's none left.
bool refetch_step()
{
  if (refetch_next >= REFETCH_COUNT) return false;
  REFETCH[refetch_next++]();
  return true;
}

// Called on every network_task pass while connected. Runs at most one
// fetch per call, so MQTT and the web portal get serviced in between.
void direct_fetch_maintain()
{
  uint32_t now_ms = millis();

  // Right after midnight on the 1st the per-day data still describes last
  // month: refetch as soon as that's noticed.
  bool month_changed = false;
  if (clock_is_set())
  {
    time_t now = time(nullptr);
    struct tm lt;
    localtime_r(&now, &lt);
    data_lock();
    month_changed = calendar && calendar_have_data && (calendar->month != lt.tm_mon || calendar->year != lt.tm_year + 1900);
    data_unlock();
  }

  if (cal_view_fetch_req && clock_is_set())
  {
    fetch_calendar_view();
    return;
  }
  if (now_ms - last_calendar_fetch_ms > CALENDAR_FETCH_INTERVAL_MS ||
      (month_changed && now_ms - last_calendar_fetch_ms > 60000UL))
  {
    fetch_calendar();
    return;
  }
  if (now_ms - last_flight_check_ms > FLIGHT_CHECK_INTERVAL_MS && flight_maintain()) return;
  if (now_ms - last_stocks_fetch_ms > STOCKS_FETCH_INTERVAL_MS) { fetch_stocks(); return; }
  if (now_ms - last_tracking_fetch_ms > TRACKING_FETCH_INTERVAL_MS) { fetch_tracking(); return; }
  if (now_ms - last_tracking_expire_ms > TRACKING_EXPIRE_CHECK_MS) tracking_expire();
  if (now_ms - last_makerworld_fetch_ms > MAKERWORLD_FETCH_INTERVAL_MS) { fetch_makerworld(); return; }
}
