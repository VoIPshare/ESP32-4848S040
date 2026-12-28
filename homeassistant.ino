// ==================== Home Assistant ====================
// Up to HA_MAX entities from Home Assistant, as tiles: name and state, lit
// when "on". Tapping a light/switch/fan/input_boolean/automation tile
// toggles it. Needs the HA address, a long-lived access token (HA profile ->
// Security) and the entity IDs, on the setup page.
//
// Alarm entities (up to HA_ALARM_MAX, e.g. water leak sensors): while one
// is "on" (or open/detected/triggered) an urgent red banner shows (alerts.ino,
// id = the entity ID, so a /notify from an automation for the same sensor
// updates that banner instead of adding a second); it clears when the entity
// goes back to normal.
//
// Live: a websocket to /api/websocket, subscribe_entities for just these
// entities - HA pushes every change the moment it happens, and toggles go
// out as call_service on the same connection. If the websocket can't be
// used (connecting, or an HA older than 2022.4) the REST API is polled as
// before: tiles every 10 s while the screen shows (5 min otherwise), alarms
// every 30 s.
//
// Everything network runs on network_task (ha_maintain()); the screen is
// refreshed from loop() when ha_take_ui_refresh() says so.

#include <mbedtls/base64.h>

#define HA_MAX 8
#define HA_ALARM_MAX 8
#define HA_FETCH_VISIBLE_MS (10UL * 1000UL)  // REST fallback, while the screen shows
#define HA_FETCH_HIDDEN_MS (5UL * 60UL * 1000UL)
#define HA_ALARM_POLL_MS (30UL * 1000UL)     // REST fallback for alarm entities
#define HA_ALARM_LOST_MS (5UL * 60UL * 1000UL) // not watched for this long: say so on Home
#define HA_WS_PING_MS (30UL * 1000UL)
#define HA_WS_SILENT_MS (75UL * 1000UL)      // nothing heard for this long: reconnect
#define HA_WS_BACKOFF_MIN_MS (5UL * 1000UL)
#define HA_WS_BACKOFF_MAX_MS (5UL * 60UL * 1000UL)
#define HA_WS_MSG_MAX (64 * 1024)            // bigger messages are skipped

// struct HaEntity: ha_types.h
static HaEntity ha[HA_MAX];
static int ha_count = 0;
static HaEntity ha_alarm[HA_ALARM_MAX];
static int ha_alarm_count = 0;
static bool ha_fetched = false;
static volatile bool ha_ui_refresh = false;
static volatile int ha_toggle_index = -1; // set by a tap, done by network_task
static volatile uint32_t ha_toggle_ms = 0; // when (TAP_EXPIRE_MS)
static bool ha_rest_down = false;          // the last REST poll couldn't connect
static uint32_t last_ha_fetch_ms = 0;
static uint32_t last_ha_alarm_poll_ms = 0;

static lv_obj_t *ha_status_lab = NULL;
static lv_obj_t *ha_tile[HA_MAX], *ha_tile_name[HA_MAX], *ha_tile_state[HA_MAX];

// The Home Assistant screen: address, token and tile entities.
bool ha_configured()
{
  return settings.ha_url[0] && settings.ha_token[0] && settings.ha_entities[0];
}

// Anything to talk to HA about: tiles or alarms.
bool ha_link_configured()
{
  return settings.ha_url[0] && settings.ha_token[0] && (settings.ha_entities[0] || settings.ha_alarms[0]);
}

// Lights, switches & co. can be toggled with homeassistant.toggle.
static bool ha_toggleable(const char *id)
{
  static const char *DOMAINS[] = {"light.", "switch.", "fan.", "input_boolean.", "automation.", "script."};
  for (const char *d : DOMAINS)
    if (strncmp(id, d, strlen(d)) == 0) return true;
  return false;
}

// Splits a list ("light.desk, switch.fan") into arr[]; returns the count.
// An entry whose ID didn't change keeps its state.
static int ha_parse_list(const char *p, HaEntity *arr, int max)
{
  int n = 0;
  while (*p && n < max)
  {
    while (*p == ' ' || *p == ',') p++;
    const char *start = p;
    while (*p && *p != ',') p++;
    int len = p - start;
    while (len > 0 && start[len - 1] == ' ') len--;
    if (len <= 0) continue;
    if (len >= (int)sizeof(arr[n].id)) len = sizeof(arr[n].id) - 1;
    if (strncmp(arr[n].id, start, len) != 0 || arr[n].id[len] != '\0')
    {
      memset(&arr[n], 0, sizeof(arr[n]));
      memcpy(arr[n].id, start, len);
      arr[n].active = -1;
    }
    n++;
  }
  return n;
}

static void ha_parse_entities()
{
  ha_count = ha_parse_list(settings.ha_entities, ha, HA_MAX);
  ha_alarm_count = ha_parse_list(settings.ha_alarms, ha_alarm, HA_ALARM_MAX);
}

static void ha_compose_state(HaEntity &e)
{
  snprintf(e.state, sizeof(e.state), "%s%s%s", e.raw, e.unit[0] ? " " : "", e.unit);
}

// ---------- Alarms ----------

static bool ha_state_alarming(const char *s)
{
  return !strcmp(s, "on") || !strcmp(s, "open") || !strcmp(s, "detected") || !strcmp(s, "wet") || !strcmp(s, "triggered");
}

static const char *ha_alarm_label(const HaEntity &e)
{
  static const struct { const char *dc, *label; } L[] = {
      {"moisture", "WATER LEAK"}, {"smoke", "SMOKE"}, {"gas", "GAS"}, {"carbon_monoxide", "CARBON MONOXIDE"},
      {"heat", "HEAT"}, {"cold", "COLD"}, {"safety", "SAFETY"}, {"problem", "PROBLEM"}, {"tamper", "TAMPER"},
      {"door", "OPEN"}, {"window", "OPEN"}, {"opening", "OPEN"}, {"garage_door", "OPEN"}, {"lock", "UNLOCKED"},
      {"motion", "MOTION"}, {"occupancy", "MOTION"}, {"vibration", "VIBRATION"}, {"sound", "SOUND"}};
  for (auto &l : L)
    if (!strcmp(e.dclass, l.dc)) return l.label;
  return "ALARM";
}

// Under data_lock, after an alarm entity's state changed (or first came in).
static void ha_alarm_eval(HaEntity &e)
{
  if (!e.ok || !e.raw[0] || !strcmp(e.raw, "unavailable") || !strcmp(e.raw, "unknown")) return;
  int8_t now = ha_state_alarming(e.raw) ? 1 : 0;
  if (now == e.active) return;
  e.active = now;
  if (now)
  {
    char text[96];
    snprintf(text, sizeof(text), "%s: %s", ha_alarm_label(e), e.name[0] ? e.name : e.id);
    Serial.printf("[HA] alarm %s (%s)\n", e.id, e.raw);
    alert_post(text, 0xC62828, 0, true, e.id);
  }
  else
  {
    Serial.printf("[HA] alarm over %s (%s)\n", e.id, e.raw);
    alert_clear(e.id);
  }
}

// ---------- REST (fallback, and the original way) ----------

// GET or POST against the HA API. Plain http:// or https:// (a LAN HA with
// a self-signed certificate is accepted, like Proxmox).
static int ha_request(const char *path, const char *body, String *out)
{
  String url = String(settings.ha_url);
  while (url.endsWith("/")) url.remove(url.length() - 1);
  url += path;
  bool https = url.startsWith("https://");
  WiFiClient plain;
  WiFiClientSecure secure;
  if (https) secure.setInsecure();
  net_request_prepare(secure);
  HTTPClient http;
  http.setTimeout(8000);
  if (!http.begin(https ? (WiFiClient &)secure : plain, url)) return -1;
  http.addHeader("Authorization", String("Bearer ") + settings.ha_token);
  http.addHeader("Content-Type", "application/json");
  int code = body ? http.POST((uint8_t *)body, strlen(body)) : http.GET();
  if (out && code == 200) *out = http.getString();
  http.end();
  return code;
}

// Under data_lock: a failed REST answer for e.
static void ha_fetch_failed(HaEntity &e, int code)
{
  e.ok = false;
  strlcpy(e.name, e.id, sizeof(e.name));
  snprintf(e.state, sizeof(e.state), code == 401 ? "bad token" : code == 404 ? "not found" : "error %d", code);
}

// One entity over REST into e (ha[] or ha_alarm[]). Returns the HTTP code,
// < 0 when HA didn't answer.
static int ha_fetch_one(HaEntity &e, bool alarm)
{
  char path[80];
  data_lock();
  snprintf(path, sizeof(path), "/api/states/%.47s", e.id);
  data_unlock();
  String body;
  int code = ha_request(path, NULL, &body);
  JsonDocument doc;
  bool ok = code == 200 && !deserializeJson(doc, body);
  data_lock();
  if (ok)
  {
    e.ok = true;
    strlcpy(e.name, doc["attributes"]["friendly_name"] | e.id, sizeof(e.name));
    strlcpy(e.unit, doc["attributes"]["unit_of_measurement"] | "", sizeof(e.unit));
    strlcpy(e.dclass, doc["attributes"]["device_class"] | "", sizeof(e.dclass));
    strlcpy(e.raw, doc["state"] | "?", sizeof(e.raw));
    ha_compose_state(e);
    if (alarm) ha_alarm_eval(e);
  }
  else ha_fetch_failed(e, code);
  data_unlock();
  return code;
}

// The first n of arr[] over REST. Stops at the first one HA doesn't answer:
// the others would each wait for the same timeout, holding up everything
// else on network_task.
static void ha_fetch_list(HaEntity *arr, int n, bool alarm)
{
  for (int i = 0; i < n; i++)
  {
    int code = ha_fetch_one(arr[i], alarm);
    ha_rest_down = code < 0;
    if (!ha_rest_down) continue;
    data_lock();
    while (++i < n) ha_fetch_failed(arr[i], code);
    data_unlock();
  }
}

static void ha_fetch_all()
{
  last_ha_fetch_ms = millis();
  data_lock();
  ha_parse_entities();
  int n = ha_count;
  data_unlock();
  ha_fetch_list(ha, n, false);
  ha_fetched = true;
  ha_ui_refresh = true;
}

static void ha_poll_alarms()
{
  last_ha_alarm_poll_ms = millis();
  data_lock();
  ha_parse_entities();
  int n = ha_alarm_count;
  data_unlock();
  ha_fetch_list(ha_alarm, n, true);
}

// ---------- Websocket (live) ----------
// A small RFC 6455 client: just what HA's API needs (text frames, ping/pong,
// close; client frames masked). Runs on network_task only.

enum { HWS_OFF, HWS_AUTH, HWS_LIVE };
static WiFiClient ha_ws_plain;
static WiFiClientSecure ha_ws_tls;
static bool ha_ws_is_tls = false;
static uint8_t ha_ws_state = HWS_OFF;
static volatile bool ha_ws_live = false;    // for the setup page
static bool ha_ws_unsupported = false;      // HA said no to subscribe_entities: REST until restart
static uint32_t ha_ws_next_try_ms = 0;
static uint32_t ha_ws_backoff_ms = HA_WS_BACKOFF_MIN_MS;
static uint32_t ha_ws_last_rx_ms = 0, ha_ws_last_ping_ms = 0;
static uint32_t ha_ws_id = 0, ha_ws_sub_id = 0;
static char *ha_ws_buf = NULL; // message being assembled (PSRAM)
static size_t ha_ws_len = 0, ha_ws_cap = 0;
static char ha_ws_error[48] = "";

static Client &ha_ws_client() { return ha_ws_is_tls ? (Client &)ha_ws_tls : (Client &)ha_ws_plain; }

// "http://ha.local:8123/..." -> host, port, TLS.
static bool ha_url_parts(char *host, size_t hn, uint16_t *port, bool *tls)
{
  const char *u = settings.ha_url;
  *tls = !strncasecmp(u, "https://", 8);
  if (*tls) u += 8;
  else if (!strncasecmp(u, "http://", 7)) u += 7;
  size_t i = 0;
  while (*u && *u != ':' && *u != '/' && i + 1 < hn) host[i++] = *u++;
  host[i] = '\0';
  *port = *tls ? 443 : 80;
  if (*u == ':') *port = (uint16_t)atoi(u + 1);
  return host[0] && *port;
}

static void ha_ws_close(const char *why)
{
  if (ha_ws_state != HWS_OFF) Serial.printf("[HA] websocket closed: %s\n", why);
  strlcpy(ha_ws_error, why, sizeof(ha_ws_error));
  ha_ws_client().stop();
  ha_ws_state = HWS_OFF;
  ha_ws_live = false;
  free(ha_ws_buf);
  ha_ws_buf = NULL;
  ha_ws_len = ha_ws_cap = 0;
  ha_ws_next_try_ms = millis() + ha_ws_backoff_ms;
  ha_ws_backoff_ms = min(ha_ws_backoff_ms * 2, HA_WS_BACKOFF_MAX_MS);
}

static bool ha_ws_read_exact(uint8_t *dst, size_t n, uint32_t timeout_ms)
{
  Client &c = ha_ws_client();
  size_t got = 0;
  uint32_t t0 = millis();
  while (got < n)
  {
    int a = c.available();
    if (a > 0)
    {
      int r = c.read(dst + got, min(n - got, (size_t)a));
      if (r > 0) { got += r; t0 = millis(); }
    }
    else
    {
      if (!c.connected() || millis() - t0 > timeout_ms) return false;
      delay(2);
    }
  }
  return true;
}

static bool ha_ws_send_frame(uint8_t opcode, const uint8_t *data, size_t n)
{
  Client &c = ha_ws_client();
  uint8_t hdr[14];
  int h = 0;
  hdr[h++] = 0x80 | opcode;
  if (n < 126) hdr[h++] = 0x80 | n;
  else if (n < 65536) { hdr[h++] = 0x80 | 126; hdr[h++] = n >> 8; hdr[h++] = n & 0xFF; }
  else
  {
    hdr[h++] = 0x80 | 127;
    for (int i = 7; i >= 0; i--) hdr[h++] = i < 4 ? (uint8_t)(n >> (8 * i)) : 0;
  }
  uint32_t m = esp_random();
  uint8_t *mask = hdr + h;
  memcpy(mask, &m, 4);
  h += 4;
  if (c.write(hdr, h) != (size_t)h) return false;
  uint8_t chunk[128];
  for (size_t off = 0; off < n; off += sizeof(chunk))
  {
    size_t k = min(sizeof(chunk), n - off);
    for (size_t i = 0; i < k; i++) chunk[i] = data[off + i] ^ mask[(off + i) & 3];
    if (c.write(chunk, k) != k) return false;
  }
  return true;
}

static bool ha_ws_send_json(JsonDocument &doc)
{
  String s;
  serializeJson(doc, s);
  return ha_ws_send_frame(0x1, (const uint8_t *)s.c_str(), s.length());
}

static bool ha_ws_connect()
{
  char host[64];
  uint16_t port;
  if (!ha_url_parts(host, sizeof(host), &port, &ha_ws_is_tls))
  {
    ha_ws_close("bad address");
    return false;
  }
  Client &c = ha_ws_client();
  net_request_prepare(ha_ws_tls);
  bool ok;
  if (ha_ws_is_tls)
  {
    ha_ws_tls.setInsecure(); // a LAN HA often has a self-signed certificate
    ok = ha_ws_tls.connect(host, port, 6000);
  }
  else ok = ha_ws_plain.connect(host, port, 6000);
  if (!ok)
  {
    ha_ws_state = HWS_AUTH; // so the close is logged
    ha_ws_close("can't connect");
    return false;
  }
  uint8_t key_raw[16];
  esp_fill_random(key_raw, sizeof(key_raw));
  unsigned char key[32];
  size_t key_len = 0;
  mbedtls_base64_encode(key, sizeof(key), &key_len, key_raw, sizeof(key_raw));
  key[key_len] = '\0';
  char req[256];
  int n = snprintf(req, sizeof(req),
                   "GET /api/websocket HTTP/1.1\r\nHost: %s:%u\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                   "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n",
                   host, port, (const char *)key);
  c.write((const uint8_t *)req, n);
  // Status line, then headers up to the blank line.
  char line[128];
  bool first = true, upgraded = false;
  for (;;)
  {
    size_t len = 0;
    uint8_t ch;
    for (;;)
    {
      if (!ha_ws_read_exact(&ch, 1, 6000))
      {
        ha_ws_state = HWS_AUTH;
        ha_ws_close("no handshake reply");
        return false;
      }
      if (ch == '\n') break;
      if (ch != '\r' && len + 1 < sizeof(line)) line[len++] = ch;
    }
    line[len] = '\0';
    if (first)
    {
      upgraded = strstr(line, " 101") != NULL;
      first = false;
      if (!upgraded)
      {
        Serial.printf("[HA] websocket refused: %s\n", line);
        ha_ws_state = HWS_AUTH;
        ha_ws_close("handshake refused");
        return false;
      }
    }
    if (!len) break;
  }
  ha_ws_state = HWS_AUTH;
  ha_ws_last_rx_ms = millis();
  Serial.printf("[HA] websocket open to %s:%u%s\n", host, port, ha_ws_is_tls ? " (TLS)" : "");
  return true;
}

static void ha_ws_subscribe()
{
  JsonDocument doc;
  ha_ws_sub_id = ++ha_ws_id;
  doc["id"] = ha_ws_sub_id;
  doc["type"] = "subscribe_entities";
  JsonArray ids = doc["entity_ids"].to<JsonArray>();
  data_lock();
  ha_parse_entities();
  for (int i = 0; i < ha_count; i++) ids.add(ha[i].id);
  for (int i = 0; i < ha_alarm_count; i++) ids.add(ha_alarm[i].id);
  data_unlock();
  ha_ws_send_json(doc);
}

// Under data_lock. One entity's full state ("a") or a diff ("c" -> "+").
static void ha_ws_apply(HaEntity &e, JsonObject o, bool full, bool alarm)
{
  JsonObject a = o["a"];
  if (full)
  {
    strlcpy(e.name, a["friendly_name"] | e.id, sizeof(e.name));
    strlcpy(e.unit, a["unit_of_measurement"] | "", sizeof(e.unit));
    strlcpy(e.dclass, a["device_class"] | "", sizeof(e.dclass));
  }
  else if (!a.isNull())
  {
    if (a["friendly_name"].is<const char *>()) strlcpy(e.name, a["friendly_name"], sizeof(e.name));
    if (a["unit_of_measurement"].is<const char *>()) strlcpy(e.unit, a["unit_of_measurement"], sizeof(e.unit));
    if (a["device_class"].is<const char *>()) strlcpy(e.dclass, a["device_class"], sizeof(e.dclass));
  }
  if (o["s"].is<const char *>()) strlcpy(e.raw, o["s"], sizeof(e.raw));
  e.ok = true;
  ha_compose_state(e);
  if (alarm) ha_alarm_eval(e);
}

static void ha_ws_apply_to(const char *id, JsonObject o, bool full)
{
  for (int i = 0; i < ha_count; i++)
    if (!strcmp(ha[i].id, id)) ha_ws_apply(ha[i], o, full, false);
  for (int i = 0; i < ha_alarm_count; i++)
    if (!strcmp(ha_alarm[i].id, id)) ha_ws_apply(ha_alarm[i], o, full, true);
}

static void ha_ws_handle(char *msg, size_t len)
{
  JsonDocument doc;
  if (deserializeJson(doc, msg, len)) return;
  const char *type = doc["type"] | "";
  if (!strcmp(type, "auth_required"))
  {
    JsonDocument a;
    a["type"] = "auth";
    a["access_token"] = settings.ha_token;
    ha_ws_send_json(a);
  }
  else if (!strcmp(type, "auth_ok"))
  {
    Serial.printf("[HA] websocket logged in (HA %s)\n", (const char *)(doc["ha_version"] | "?"));
    ha_ws_state = HWS_LIVE;
    ha_ws_backoff_ms = HA_WS_BACKOFF_MIN_MS;
    ha_ws_last_ping_ms = millis();
    ha_ws_subscribe();
  }
  else if (!strcmp(type, "auth_invalid"))
  {
    ha_ws_backoff_ms = HA_WS_BACKOFF_MAX_MS;
    ha_ws_close("bad token");
    data_lock();
    for (int i = 0; i < ha_count; i++) { ha[i].ok = false; strlcpy(ha[i].state, "bad token", sizeof(ha[i].state)); }
    data_unlock();
    ha_fetched = true;
    ha_ui_refresh = true;
  }
  else if (!strcmp(type, "result") && (doc["id"] | 0u) == ha_ws_sub_id && !(doc["success"] | false))
  {
    Serial.printf("[HA] subscribe_entities refused (%s) - polling instead\n", (const char *)(doc["error"]["message"] | "?"));
    ha_ws_unsupported = true;
    ha_ws_close("not supported by this HA");
  }
  else if (!strcmp(type, "event") && (doc["id"] | 0u) == ha_ws_sub_id)
  {
    if (!ha_ws_live) ha_ws_live = true;
    JsonObject ev = doc["event"];
    data_lock();
    JsonObject added = ev["a"], changed = ev["c"];
    JsonArray removed = ev["r"];
    for (JsonPair p : added) ha_ws_apply_to(p.key().c_str(), p.value().as<JsonObject>(), true);
    for (JsonPair p : changed) ha_ws_apply_to(p.key().c_str(), p.value()["+"].as<JsonObject>(), false);
    for (JsonVariant r : removed)
    {
      const char *id = r | "";
      for (int i = 0; i < ha_count; i++)
        if (!strcmp(ha[i].id, id)) { ha[i].ok = false; strlcpy(ha[i].state, "removed", sizeof(ha[i].state)); }
      for (int i = 0; i < ha_alarm_count; i++)
        if (!strcmp(ha_alarm[i].id, id)) ha_alarm[i].ok = false; // ha_alarms_watch() reports it
    }
    data_unlock();
    ha_fetched = true;
    ha_ui_refresh = true;
    last_ha_fetch_ms = millis();
  }
}

// Reads one frame if one is waiting. false = the connection is done.
static bool ha_ws_poll_frame()
{
  Client &c = ha_ws_client();
  if (c.available() < 2) return c.connected();
  uint8_t h[2];
  if (!ha_ws_read_exact(h, 2, 3000)) return false;
  uint8_t op = h[0] & 0x0F;
  bool fin = h[0] & 0x80;
  uint64_t n = h[1] & 0x7F;
  if (n == 126)
  {
    uint8_t x[2];
    if (!ha_ws_read_exact(x, 2, 3000)) return false;
    n = (x[0] << 8) | x[1];
  }
  else if (n == 127)
  {
    uint8_t x[8];
    if (!ha_ws_read_exact(x, 8, 3000)) return false;
    n = 0;
    for (int i = 0; i < 8; i++) n = (n << 8) | x[i];
  }
  uint8_t mask[4] = {0, 0, 0, 0};
  bool masked = h[1] & 0x80;
  if (masked && !ha_ws_read_exact(mask, 4, 3000)) return false;
  ha_ws_last_rx_ms = millis();

  if (op >= 0x8) // control: ping, pong, close
  {
    uint8_t p[125];
    if (n > sizeof(p) || !ha_ws_read_exact(p, n, 3000)) return false;
    if (masked)
      for (size_t i = 0; i < n; i++) p[i] ^= mask[i & 3];
    if (op == 0x8) return false;
    if (op == 0x9) ha_ws_send_frame(0xA, p, n);
    return true;
  }
  if (ha_ws_len + n > HA_WS_MSG_MAX)
  {
    // Too big to hold: read it away and drop the message.
    Serial.printf("[HA] websocket message too big (%llu bytes), skipped\n", (unsigned long long)(ha_ws_len + n));
    uint8_t sink[128];
    for (uint64_t left = n; left;)
    {
      size_t k = min((uint64_t)sizeof(sink), left);
      if (!ha_ws_read_exact(sink, k, 3000)) return false;
      left -= k;
    }
    ha_ws_len = 0;
    return true;
  }
  if (ha_ws_len + n + 1 > ha_ws_cap)
  {
    size_t cap = ha_ws_len + n + 1 + 1024;
    char *b = (char *)heap_caps_realloc(ha_ws_buf, cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!b) return false;
    ha_ws_buf = b;
    ha_ws_cap = cap;
  }
  if (!ha_ws_read_exact((uint8_t *)ha_ws_buf + ha_ws_len, n, 5000)) return false;
  if (masked)
    for (size_t i = 0; i < n; i++) ha_ws_buf[ha_ws_len + i] ^= mask[i & 3];
  ha_ws_len += n;
  if (!fin) return true; // more fragments to come
  ha_ws_buf[ha_ws_len] = '\0';
  if (op == 0x1 || op == 0x0) ha_ws_handle(ha_ws_buf, ha_ws_len);
  ha_ws_len = 0;
  return true;
}

static void ha_ws_maintain()
{
  if (ha_ws_state == HWS_OFF)
  {
    if ((int32_t)(millis() - ha_ws_next_try_ms) < 0) return;
    if (!ha_ws_connect()) return;
  }
  for (int i = 0; i < 20 && ha_ws_state != HWS_OFF; i++)
  {
    Client &c = ha_ws_client();
    if (!c.connected()) { ha_ws_close("connection lost"); return; }
    if (c.available() < 2) break;
    if (!ha_ws_poll_frame()) { ha_ws_close("closed by HA"); return; }
  }
  if (ha_ws_state == HWS_OFF) return;
  uint32_t now = millis();
  if (now - ha_ws_last_rx_ms > HA_WS_SILENT_MS) { ha_ws_close("no reply"); return; }
  if (ha_ws_state == HWS_LIVE && now - ha_ws_last_ping_ms > HA_WS_PING_MS)
  {
    ha_ws_last_ping_ms = now;
    JsonDocument p;
    p["id"] = ++ha_ws_id;
    p["type"] = "ping";
    ha_ws_send_json(p);
  }
}

static bool ha_ws_call_toggle(const char *id)
{
  JsonDocument d;
  d["id"] = ++ha_ws_id;
  d["type"] = "call_service";
  d["domain"] = "homeassistant";
  d["service"] = "toggle";
  d["service_data"]["entity_id"] = id;
  return ha_ws_send_json(d);
}

// ---------- Main entry ----------

// network_task, when Wi-Fi (re)connects: goes live again right away instead of
// waiting for the old connection to time out or for the next retry.
void ha_wifi_back()
{
  if (!ha_link_configured()) return;
  if (ha_ws_state != HWS_OFF) ha_ws_close("Wi-Fi reconnected");
  ha_ws_backoff_ms = HA_WS_BACKOFF_MIN_MS;
  ha_ws_next_try_ms = millis();
  last_ha_fetch_ms = last_ha_alarm_poll_ms = 0; // if it can't: REST now
  uint32_t t0 = millis();
  while (!ha_ws_unsupported && !ha_ws_live && millis() - t0 < 5000)
  {
    ha_ws_maintain();
    if (ha_ws_state == HWS_OFF) break; // refused or unreachable
    delay(20);
  }
  if (!ha_ws_live) ha_maintain();
}

// network_task, every pass.
void ha_maintain()
{
  if (!ha_link_configured()) return;
  if (!ha_ws_unsupported) ha_ws_maintain();
  bool live = ha_ws_live;

  int t = ha_toggle_index;
  if (t >= 0 && t < ha_count)
  {
    ha_toggle_index = -1;
    if (millis() - ha_toggle_ms > TAP_EXPIRE_MS)
    {
      Serial.println("[HA] toggle dropped: too long ago");
      ha_ui_refresh = true; // the tile's state back instead of "..."
      return;
    }
    char id[48];
    data_lock();
    strlcpy(id, ha[t].id, sizeof(id));
    data_unlock();
    if (live && ha_ws_call_toggle(id))
    {
      Serial.printf("[HA] toggle %s (websocket)\n", id);
      return; // the new state comes back as an event
    }
    char body[80];
    snprintf(body, sizeof(body), "{\"entity_id\":\"%s\"}", id);
    int code = ha_request("/api/services/homeassistant/toggle", body, NULL);
    Serial.printf("[HA] toggle %s: HTTP %d\n", id, code);
    delay(300); // let HA apply it before reading it back
    ha_fetch_all();
    return;
  }
  if (live) return;
  // Not live (yet): poll over REST.
  if (settings.ha_entities[0])
  {
    uint32_t every = (current_screen == HA_SCREEN_INDEX && !in_subscreen) ? HA_FETCH_VISIBLE_MS : HA_FETCH_HIDDEN_MS;
    if (ha_rest_down) every = max(every, HA_ALARM_POLL_MS); // each try holds up network_task for seconds
    if (last_ha_fetch_ms == 0 || millis() - last_ha_fetch_ms > every) ha_fetch_all();
  }
  if (settings.ha_alarms[0] && (last_ha_alarm_poll_ms == 0 || millis() - last_ha_alarm_poll_ms > HA_ALARM_POLL_MS)) ha_poll_alarms();
}

// Setup page status: "live", "polling", why the websocket isn't up.
const char *ha_link_mode()
{
  if (ha_ws_live) return "live";
  if (ha_ws_unsupported) return "polling (HA too old for live)";
  return ha_ws_error[0] ? "polling" : "connecting";
}

// ---------- Alarm sensors not being watched ----------
// An alarm entity that can't raise its alarm - Home Assistant unreachable or
// refusing the token, the entity unavailable (a dead battery) or not found -
// is reported on Home after HA_ALARM_LOST_MS (a restart of HA takes less).

static volatile int ha_alarms_lost = 0; // also read by the setup page

// LVGL thread, from weather_slot_tick(). Returns how many are lost; why gets
// the reason, or the sensors' names.
int ha_alarms_watch(char *why, size_t n)
{
  static uint32_t bad_since[HA_ALARM_MAX] = {}; // 0 = fine
  why[0] = '\0';
  if (!ha_link_configured() || !settings.ha_alarms[0]) return 0;
  int lost = 0;
  bool no_link = false, bad_token = false;
  uint32_t now = millis();
  data_lock();
  if (!ha_alarm_count) ha_parse_entities(); // no Wi-Fi since the start
  for (int i = 0; i < ha_alarm_count; i++)
  {
    HaEntity &e = ha_alarm[i];
    bool good = wifi_connected && e.ok && e.raw[0] && strcmp(e.raw, "unavailable") && strcmp(e.raw, "unknown");
    if (good) { bad_since[i] = 0; continue; }
    if (!bad_since[i]) bad_since[i] = now ? now : 1;
    if (now - bad_since[i] < HA_ALARM_LOST_MS) continue;
    lost++;
    if (!strcmp(e.state, "bad token")) bad_token = true;
    else if (!wifi_connected || (!e.ok && !ha_ws_live && strcmp(e.state, "not found"))) no_link = true;
    if (why[0]) strlcat(why, ", ", n);
    strlcat(why, e.name[0] ? e.name : e.id, n);
  }
  data_unlock();
  if (no_link) strlcpy(why, tr(S_HA_NO_LINK), n);
  else if (bad_token) strlcpy(why, tr(S_HA_BAD_TOKEN), n);
  ha_alarms_lost = lost;
  return lost;
}

int ha_alarms_active(int *total)
{
  int n = 0;
  data_lock();
  *total = ha_alarm_count;
  for (int i = 0; i < ha_alarm_count; i++)
    if (ha_alarm[i].active == 1) n++;
  data_unlock();
  return n;
}

bool ha_take_ui_refresh()
{
  if (!ha_ui_refresh) return false;
  ha_ui_refresh = false;
  return true;
}

void ha_apply_to_ui()
{
  if (!ha_status_lab) return;
  data_lock();
  if (!ha_configured()) lv_label_set_text(ha_status_lab, "Set the Home Assistant address, token and entities on the setup page");
  else if (!ha_fetched) lv_label_set_text(ha_status_lab, "Connecting to Home Assistant...");
  else lv_label_set_text(ha_status_lab, "");

  for (int i = 0; i < HA_MAX; i++)
  {
    if (i >= ha_count || !ha_fetched)
    {
      lv_obj_add_flag(ha_tile[i], LV_OBJ_FLAG_HIDDEN);
      continue;
    }
    lv_obj_clear_flag(ha_tile[i], LV_OBJ_FLAG_HIDDEN);
    bool on = strcmp(ha[i].state, "on") == 0 || strcmp(ha[i].state, "open") == 0 || strcmp(ha[i].state, "home") == 0 ||
              strcmp(ha[i].state, "playing") == 0;
    lv_label_set_text(ha_tile_name[i], ha[i].name[0] ? ha[i].name : ha[i].id);
    // States like "on"/"off" read better capitalized.
    char st[40];
    strlcpy(st, ha[i].state, sizeof(st));
    if (st[0] >= 'a' && st[0] <= 'z') st[0] -= 32;
    lv_label_set_text(ha_tile_state[i], st);
    lv_obj_set_style_bg_color(ha_tile[i], on ? lv_color_hex(0x3A3220) : COLOR_BG_LIGHT, LV_PART_MAIN);
    lv_obj_set_style_border_width(ha_tile[i], on ? 2 : 0, LV_PART_MAIN);
    lv_obj_set_style_text_color(ha_tile_state[i], !ha[i].ok ? lv_color_hex(0xEF5350) : on ? COLOR_WARNING : lv_color_hex(0xFFFFFF), LV_PART_MAIN);
  }
  data_unlock();
}

void ha_tile_clicked_cb(lv_event_t *e)
{
  int i = (int)(intptr_t)lv_event_get_user_data(e);
  if (i >= ha_count || !ha_toggleable(ha[i].id)) return;
  if (!wifi_connected) return;
  lv_label_set_text(ha_tile_state[i], "...");
  ha_toggle_ms = millis();
  ha_toggle_index = i;
}

// ==================== Screen 9: Home Assistant ====================
lv_obj_t *create_ha_screen()
{
  lv_obj_t *scr = lv_obj_create(NULL);
  lv_obj_set_style_bg_color(scr, COLOR_BG, LV_PART_MAIN);
  lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *title = lv_label_create(scr);
  lv_label_set_text(title, "Home");
  lv_obj_set_style_text_color(title, COLOR_PRIMARY, LV_PART_MAIN);
  lv_obj_set_style_text_font(title, &lv_font_ui_28, LV_PART_MAIN);
  lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 20);

  ha_status_lab = lv_label_create(scr);
  lv_label_set_text(ha_status_lab, "");
  lv_obj_set_style_text_color(ha_status_lab, COLOR_TEXT_MUTED, LV_PART_MAIN);
  lv_obj_set_style_text_font(ha_status_lab, &lv_font_ui_14, LV_PART_MAIN);
  lv_obj_set_width(ha_status_lab, 400);
  lv_obj_set_style_text_align(ha_status_lab, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
  lv_obj_align(ha_status_lab, LV_ALIGN_CENTER, 0, 0);

  // 2 columns x 4 rows.
  for (int i = 0; i < HA_MAX; i++)
  {
    lv_obj_t *tile = lv_obj_create(scr);
    lv_obj_set_size(tile, 212, 86);
    lv_obj_set_pos(tile, 20 + (i % 2) * 228, 72 + (i / 2) * 94);
    lv_obj_set_style_bg_color(tile, COLOR_BG_LIGHT, LV_PART_MAIN);
    lv_obj_set_style_border_color(tile, COLOR_WARNING, LV_PART_MAIN);
    lv_obj_set_style_border_width(tile, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(tile, 16, LV_PART_MAIN);
    lv_obj_set_style_pad_all(tile, 12, LV_PART_MAIN);
    lv_obj_clear_flag(tile, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(tile, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(tile, ha_tile_clicked_cb, LV_EVENT_SHORT_CLICKED, (void *)(intptr_t)i);
    lv_obj_add_flag(tile, LV_OBJ_FLAG_HIDDEN);
    ha_tile[i] = tile;

    ha_tile_name[i] = lv_label_create(tile);
    lv_label_set_text(ha_tile_name[i], "");
    lv_obj_set_width(ha_tile_name[i], 188);
    lv_label_set_long_mode(ha_tile_name[i], LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_color(ha_tile_name[i], COLOR_TEXT_MUTED, LV_PART_MAIN);
    lv_obj_set_style_text_font(ha_tile_name[i], &lv_font_ui_14, LV_PART_MAIN);
    lv_obj_align(ha_tile_name[i], LV_ALIGN_TOP_LEFT, 0, 0);

    ha_tile_state[i] = lv_label_create(tile);
    lv_label_set_text(ha_tile_state[i], "");
    lv_obj_set_width(ha_tile_state[i], 188);
    lv_label_set_long_mode(ha_tile_state[i], LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(ha_tile_state[i], &lv_font_ui_24, LV_PART_MAIN);
    lv_obj_align(ha_tile_state[i], LV_ALIGN_BOTTOM_LEFT, 0, 0);
  }

  ha_apply_to_ui();
  return scr;
}
