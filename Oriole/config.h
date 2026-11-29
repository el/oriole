// config.h — the watch's settings that the web controller (web/controller.html, over USB in Chrome) reads and writes:
// Wi-Fi, the Gemini API key and the assistant's model, voice and prompt, the weather cities and units, the clock.
//
// Kept in flash (NVS namespace "hwcfg"), read in setup() before anything uses them. Changed only by the serial command
// `set` (it runs in loop(), so flash writes never land in the middle of a frame). Other tasks (Wi-Fi, the assistant,
// the weather) read them under cfg_lock(): a copy of what they need, taken when they start a connection.
//
// Serial protocol (115200, one line per command; replies are single lines that start with a tag, so the controller
// can tell them from the log):
//   cfg                 -> CFG {json}            all settings; secrets masked ("ai_key":"…AbCd", "wifi_pass_set":true)
//   set KEY VALUE       -> OK KEY | ERR KEY why  VALUE is the rest of the line; "\n" and "\\" escapes (the prompt)
//   status              -> STATUS {json}         Wi-Fi, clock, assistant, weather, battery, memory (status.h)
//   time EPOCH [OFFSET] -> OK time               set the clock (the controller sends the computer's), OFFSET —
//                                                minutes east of UTC, used while the time zone is "auto"
//   reboot
// Included from Oriole.ino first of the app's headers.
#include <Preferences.h>

struct Cfg {
  char ssid[33], pass[65], ssid2[33], pass2[65], ssid3[33], pass3[65];  // up to three networks
  char key[128], model[96], voice[32], lang[16];
  char prompt[1200];
  bool search, auto_vad;
  int vol, gain, mic_ch, keep_s;
  char cities[512], tz[64];
  bool fahrenheit, clock24;
  int face_style, face_color;
  char face_dials[16], tiles[64];        // face.h: Modular/Utility dials ("0,1,2"); panels.h: tile order
  bool bt_on, bt_gb;
  int night;
  int aod_mode, idle_s;                  // power.h / display.h: AOD (0 off, 1 5 min, 2 full on) & screen timeout (s)
  bool screen_lock;                      // display.h: allow PWR button / Quick settings to lock touch (off by default)
  char cal_url[300];                     // calendar.h
  char ha_url[96], ha_token[256], ha_items[300];  // home.h
  int wx_every, net_idle;
};
static Cfg &cfg = psram_new<Cfg>();  // in PSRAM: internal RAM is for Wi-Fi and Bluetooth
static Preferences cfg_prefs;
static SemaphoreHandle_t cfg_mx;
static volatile uint32_t cfg_ver;  // bumped on every change: modules re-read what they use

#define CFG_DEFAULT_MODEL "gemini-3.1-flash-live-preview"
#define CFG_DEFAULT_PROMPT                                                                                         \
  "You are a friendly voice assistant on a small round smartwatch. Keep answers short and conversational: one to " \
  "three sentences, unless the user asks for more. No lists or markdown: your words are spoken aloud. Answer in "  \
  "the language the user speaks."

struct CfgLock {
  CfgLock() {
    if (cfg_mx) xSemaphoreTake(cfg_mx, portMAX_DELAY);
  }
  ~CfgLock() {
    if (cfg_mx) xSemaphoreGive(cfg_mx);
  }
};

enum : uint8_t { CF_STR, CF_BOOL, CF_INT };
struct CfgField {
  const char *name;  // in `set` and in the JSON; also the NVS key (NVS keys are at most 15 characters)
  uint8_t type;
  void *p;
  int size_or_min, max;  // CF_STR: buffer size; CF_INT: range
  bool secret;
  const char *def;  // default: the string, "1"/"0", or the number
};
static const CfgField CFG_FIELDS[] = {
    {"wifi_ssid", CF_STR, cfg.ssid, sizeof(cfg.ssid), 0, false, ""},
    {"wifi_pass", CF_STR, cfg.pass, sizeof(cfg.pass), 0, true, ""},
    {"wifi_ssid2", CF_STR, cfg.ssid2, sizeof(cfg.ssid2), 0, false, ""},  // more networks: the strongest is used
    {"wifi_pass2", CF_STR, cfg.pass2, sizeof(cfg.pass2), 0, true, ""},
    {"wifi_ssid3", CF_STR, cfg.ssid3, sizeof(cfg.ssid3), 0, false, ""},
    {"wifi_pass3", CF_STR, cfg.pass3, sizeof(cfg.pass3), 0, true, ""},
    {"ai_key", CF_STR, cfg.key, sizeof(cfg.key), 0, true, ""},
    {"ai_model", CF_STR, cfg.model, sizeof(cfg.model), 0, false, CFG_DEFAULT_MODEL},
    {"ai_voice", CF_STR, cfg.voice, sizeof(cfg.voice), 0, false, "Puck"},
    {"ai_lang", CF_STR, cfg.lang, sizeof(cfg.lang), 0, false, ""},
    {"ai_prompt", CF_STR, cfg.prompt, sizeof(cfg.prompt), 0, false, CFG_DEFAULT_PROMPT},
    {"ai_search", CF_BOOL, &cfg.search, 0, 0, false, "1"},
    {"ai_auto_vad", CF_BOOL, &cfg.auto_vad, 0, 0, false, "1"},  // gemini-3.1-flash-live closes manual turns: 1007
    {"ai_keep", CF_INT, &cfg.keep_s, 0, 3600, false, "45"},
    {"volume", CF_INT, &cfg.vol, 0, 100, false, "70"},
    {"mic_gain", CF_INT, &cfg.gain, 0, 37, false, "30"},
    {"mic_channel", CF_INT, &cfg.mic_ch, 0, 2, false, "0"},
    {"wx_cities", CF_STR, cfg.cities, sizeof(cfg.cities), 0, false, "San Francisco;New York;Boston;Seattle"},
    {"wx_fahrenheit", CF_BOOL, &cfg.fahrenheit, 0, 0, false, "1"},
    {"wx_every", CF_INT, &cfg.wx_every, 10, 360, false, "30"},
    {"tz", CF_STR, cfg.tz, sizeof(cfg.tz), 0, false, ""},
    {"clock24", CF_BOOL, &cfg.clock24, 0, 0, false, "0"},
    {"face_style", CF_INT, &cfg.face_style, 0, 10, false, "0"},  // face.h: FACE_STYLE (0..10 including Photo)
    {"face_color", CF_INT, &cfg.face_color, 0, 4, false, "0"},   // face.h: FACE_COLOR
    {"face_dials", CF_STR, cfg.face_dials, sizeof(cfg.face_dials), 0, false, "0,1,2"},  // Modular/Utility complications
    {"tiles", CF_STR, cfg.tiles, sizeof(cfg.tiles), 0, false, "weather,event,music,timer,home"},  // panels.h order
    {"bt_on", CF_BOOL, &cfg.bt_on, 0, 0, false, "1"},            // ancs.h: phone link over BLE
    {"bt_gb", CF_BOOL, &cfg.bt_gb, 0, 0, false, "0"},            // ancs.h: advertise as "Bangle.js Oriole" for Gadgetbridge
    {"night", CF_INT, &cfg.night, 0, 3, false, "0"},             // face.h: night mode (0 off, 1 22-7, 2 23-6, 3 always)
    {"aod_mode", CF_INT, &cfg.aod_mode, 0, 2, false, "1"},       // power.h: Always On (0 off, 1 on for 5m, 2 full on)
    {"idle_s", CF_INT, &cfg.idle_s, 0, 300, false, "15"},        // power.h: screen timeout, s (0 never)
    {"screen_lock", CF_BOOL, &cfg.screen_lock, 0, 0, false, "0"}, // display.h: PWR screen lock (disabled by default)
    {"cal_url", CF_STR, cfg.cal_url, sizeof(cfg.cal_url), 0, true, ""},     // calendar.h: a private iCal link
    {"ha_url", CF_STR, cfg.ha_url, sizeof(cfg.ha_url), 0, false, ""},       // home.h: Home Assistant
    {"ha_token", CF_STR, cfg.ha_token, sizeof(cfg.ha_token), 0, true, ""},
    {"ha_items", CF_STR, cfg.ha_items, sizeof(cfg.ha_items), 0, false, ""},
    {"net_idle", CF_INT, &cfg.net_idle, 10, 3600, false, "20"},
};
#define CFG_N (int)(sizeof(CFG_FIELDS) / sizeof(CFG_FIELDS[0]))
static_assert(sizeof(CFG_FIELDS) / sizeof(CFG_FIELDS[0]) <= 64, "cfg_ui_dirty: a bit per field");

static void cfg_apply(const CfgField &f, const char *v) {  // the value into its field (no saving)
  if (f.type == CF_STR) strlcpy((char *)f.p, v, f.size_or_min);
  else if (f.type == CF_BOOL) *(bool *)f.p = !strcmp(v, "1") || !strcasecmp(v, "true") || !strcasecmp(v, "on");
  else *(int *)f.p = constrain(atoi(v), f.size_or_min, f.max);
}

static void wifi_list_load();

static void cfg_load() {
  cfg_mx = xSemaphoreCreateMutex();
  cfg_prefs.begin("hwcfg", false);
  for (const CfgField &f : CFG_FIELDS) {
    cfg_apply(f, f.def);
    if (!cfg_prefs.isKey(f.name)) continue;
    if (f.type == CF_STR) cfg_prefs.getString(f.name, (char *)f.p, f.size_or_min);
    else if (f.type == CF_BOOL) *(bool *)f.p = cfg_prefs.getBool(f.name);
    else *(int *)f.p = constrain((int)cfg_prefs.getInt(f.name), f.size_or_min, f.max);
  }
  wifi_list_load();
}

// ---------- JSON out: a growing buffer in PSRAM ----------
struct JBuf {
  char *p = nullptr;
  size_t n = 0, cap = 0;
  ~JBuf() {
    free(p);
  }
  void put(const char *s, size_t k) {
    if (n + k + 1 > cap) {
      const size_t c = max(cap * 2, n + k + 256);
      char *q = (char *)heap_caps_realloc(p, c, MALLOC_CAP_SPIRAM);
      if (!q) return;
      p = q, cap = c;
    }
    memcpy(p + n, s, k), n += k, p[n] = 0;
  }
  void put(const char *s) {
    put(s, strlen(s));
  }
  void f(const char *fmt, ...) __attribute__((format(printf, 2, 3))) {
    char b[160];
    va_list ap;
    va_start(ap, fmt);
    const int k = vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    put(b, min(k, (int)sizeof(b) - 1));
  }
  void str(const char *s) {  // a JSON string, escaped
    put("\"", 1);
    for (; *s; s++) {
      const uint8_t c = *s;
      if (c == '"' || c == '\\') put("\\", 1), put((const char *)&c, 1);
      else if (c == '\n') put("\\n", 2);
      else if (c == '\r') put("\\r", 2);
      else if (c == '\t') put("\\t", 2);
      else if (c < 0x20) f("\\u%04x", c);
      else put((const char *)&c, 1);
    }
    put("\"", 1);
  }
  void key(const char *k) {  // ,"k": (no comma before the first key)
    if (n && p[n - 1] != '{' && p[n - 1] != '[') put(",", 1);
    str(k), put(":", 1);
  }
  void line(const char *tag) {  // out to the serial port as one line: TAG {json}
    if (!p) return;
    Serial.printf("%s ", tag);
    Serial.write((const uint8_t *)p, n);
    Serial.write('\n');
  }
};

static void wifi_list_json_locked(JBuf &j, bool include_secrets);

static void cfg_json(JBuf &j, bool include_secrets = false) {
  CfgLock l;
  j.put("{");
  for (const CfgField &f : CFG_FIELDS) {
    if (!include_secrets && f.type == CF_STR && f.secret) {  // a secret: whether it is set, and for the key its last 4 characters
      const char *s = (const char *)f.p;
      char k[24];
      snprintf(k, sizeof(k), "%s_set", f.name);
      j.key(k), j.put(*s ? "true" : "false");
      if (*s && !strcmp(f.name, "ai_key")) {
        const size_t n = strlen(s);
        j.key(f.name), j.str(n > 4 ? s + n - 4 : "");
      }
      continue;
    }
    j.key(f.name);
    if (f.type == CF_STR) j.str((const char *)f.p);
    else if (f.type == CF_BOOL) j.put(*(bool *)f.p ? "true" : "false");
    else j.f("%d", *(int *)f.p);
  }
  wifi_list_json_locked(j, include_secrets);
  j.put("}");
}

static void cfg_unescape(char *s) {  // "\n" -> newline, "\\" -> "\", in place
  char *o = s;
  for (; *s; s++) {
    if (*s == '\\' && s[1] == 'n') *o++ = '\n', s++;
    else if (*s == '\\' && s[1] == '\\') *o++ = '\\', s++;
    else *o++ = *s;
  }
  *o = 0;
}

static void cfg_changed(const char *name);  // the app reacts (Oriole.ino: volume, mic, weather, time zone)

static void cfg_save(const CfgField &f) {  // into flash, then the app reacts; from loop() only
  if (f.type == CF_STR) cfg_prefs.putString(f.name, (const char *)f.p);
  else if (f.type == CF_BOOL) cfg_prefs.putBool(f.name, *(bool *)f.p);
  else cfg_prefs.putInt(f.name, *(int *)f.p);
  cfg_ver++;
  LOG("setting %s %s\n", f.name, f.secret ? "(secret) saved" : "saved");
  cfg_changed(f.name);
}

static void wifi_list_sync_from_legacy();

static void cmd_set(const char *args) {
  static char name[24];
  static char *val = (char *)heap_caps_malloc(1300, MALLOC_CAP_SPIRAM);  // a prompt can be long
  const char *sp = strchr(args, ' ');
  const size_t nl = sp ? (size_t)(sp - args) : strlen(args);
  if (!nl || nl >= sizeof(name)) return (void)Serial.println("ERR ? usage: set KEY VALUE");
  memcpy(name, args, nl), name[nl] = 0;
  strlcpy(val, sp ? sp + 1 : "", 1300);
  cfg_unescape(val);
  const CfgField *f = nullptr;
  for (const CfgField &c : CFG_FIELDS)
    if (!strcmp(c.name, name)) f = &c;
  if (!f) return (void)Serial.printf("ERR %s unknown setting\n", name);
  if (f->type == CF_STR && strlen(val) >= (size_t)f->size_or_min)
    return (void)Serial.printf("ERR %s too long (max %d)\n", name, f->size_or_min - 1);
  {
    CfgLock l;  // short: other tasks copy settings under it (the flash write below can take tens of ms)
    cfg_apply(*f, val);
  }
  if (!strncmp(name, "wifi_", 5)) wifi_list_sync_from_legacy();
  cfg_save(*f);
  Serial.printf("OK %s\n", name);
}

// ---------- Dynamic Wi-Fi network list (stored in NVS "wifi_list", mirrored into legacy wifi_ssid..3 for controller) ----------
#define WIFI_MAX 12
struct WifiNet {
  char ssid[33];
  char pass[65];
};
struct WifiStore {
  WifiNet net[WIFI_MAX];
  int n;
  char last_ssid[33];
  char raw[WIFI_MAX * 100 + 4];  // serialization scratch in PSRAM
};
static WifiStore &wifi_store = psram_new<WifiStore>();
static volatile uint32_t wifi_list_ver;
static volatile bool wifi_list_dirty, wifi_last_dirty;
static volatile uint32_t wifi_list_dirty_at;

static void wifi_list_mirror_locked() {  // caller holds CfgLock
  char *S[3] = {cfg.ssid, cfg.ssid2, cfg.ssid3};
  char *P[3] = {cfg.pass, cfg.pass2, cfg.pass3};
  for (int i = 0; i < 3; i++) {
    if (i < wifi_store.n) {
      strlcpy(S[i], wifi_store.net[i].ssid, 33);
      strlcpy(P[i], wifi_store.net[i].pass, 65);
    } else {
      S[i][0] = 0, P[i][0] = 0;
    }
  }
}

static void wifi_list_save_nvs() {  // from loop() only
  {
    CfgLock l;
    char *o = wifi_store.raw;
    size_t cap = sizeof(wifi_store.raw), pos = 0;
    o[0] = 0;
    for (int i = 0; i < wifi_store.n; i++) {
      const int k = snprintf(o + pos, cap - pos, "%s\x1f%s\x1e", wifi_store.net[i].ssid, wifi_store.net[i].pass);
      if (k > 0 && pos + (size_t)k < cap) pos += (size_t)k;
    }
    wifi_list_mirror_locked();
  }
  cfg_prefs.putString("wifi_list", wifi_store.raw);
  // Mirror top 3 into legacy NVS keys so the web controller stays in sync
  const char *SK[3] = {"wifi_ssid", "wifi_ssid2", "wifi_ssid3"};
  const char *PK[3] = {"wifi_pass", "wifi_pass2", "wifi_pass3"};
  const char *SV[3] = {cfg.ssid, cfg.ssid2, cfg.ssid3};
  const char *PV[3] = {cfg.pass, cfg.pass2, cfg.pass3};
  for (int i = 0; i < 3; i++) cfg_prefs.putString(SK[i], SV[i]), cfg_prefs.putString(PK[i], PV[i]);
  cfg_ver++;
  LOG("wifi list saved (%d networks)\n", wifi_store.n);
  cfg_changed("wifi_ssid");
}

static void wifi_list_load() {  // called once in cfg_load() before tasks start
  wifi_store.n = 0;
  if (cfg_prefs.isKey("wifi_list")) {
    cfg_prefs.getString("wifi_list", wifi_store.raw, sizeof(wifi_store.raw));
    for (char *p = wifi_store.raw; *p && wifi_store.n < WIFI_MAX;) {
      char *rec = strchr(p, '\x1e');
      if (rec) *rec = 0;
      char *sep = strchr(p, '\x1f');
      if (sep) {
        *sep = 0;
        if (*p) {
          WifiNet &w = wifi_store.net[wifi_store.n++];
          strlcpy(w.ssid, p, sizeof(w.ssid));
          strlcpy(w.pass, sep + 1, sizeof(w.pass));
        }
      }
      if (!rec) break;
      p = rec + 1;
    }
  }
  // Migrate any legacy wifi_ssid..3 entries not yet in wifi_list
  const char *S[3] = {cfg.ssid, cfg.ssid2, cfg.ssid3};
  const char *P[3] = {cfg.pass, cfg.pass2, cfg.pass3};
  for (int i = 0; i < 3; i++) {
    if (!S[i][0]) continue;
    bool found = false;
    for (int j = 0; j < wifi_store.n; j++)
      if (!strcmp(wifi_store.net[j].ssid, S[i])) found = true;
    if (!found && wifi_store.n < WIFI_MAX) {
      WifiNet &w = wifi_store.net[wifi_store.n++];
      strlcpy(w.ssid, S[i], sizeof(w.ssid));
      strlcpy(w.pass, P[i], sizeof(w.pass));
    }
  }
  if (cfg_prefs.isKey("wifi_last")) cfg_prefs.getString("wifi_last", wifi_store.last_ssid, sizeof(wifi_store.last_ssid));
  else wifi_store.last_ssid[0] = 0;
  wifi_list_ver++;
}

static void wifi_last_get(char *out, size_t cap) {
  CfgLock l;
  strlcpy(out, wifi_store.last_ssid, cap);
}

static void wifi_last_set(const char *ssid) {
  if (!ssid || !*ssid) return;
  bool changed = false;
  {
    CfgLock l;
    if (strcmp(wifi_store.last_ssid, ssid)) {
      strlcpy(wifi_store.last_ssid, ssid, sizeof(wifi_store.last_ssid));
      changed = true;
    }
  }
  if (changed) wifi_last_dirty = true;
}

static void wifi_list_sync_from_legacy() {  // USB `set wifi_*` -> update dynamic list
  {
    CfgLock l;
    const char *S[3] = {cfg.ssid, cfg.ssid2, cfg.ssid3};
    const char *P[3] = {cfg.pass, cfg.pass2, cfg.pass3};
    for (int i = 0; i < 3; i++) {
      if (!S[i][0]) continue;
      int idx = -1;
      for (int j = 0; j < wifi_store.n; j++)
        if (!strcmp(wifi_store.net[j].ssid, S[i])) { idx = j; break; }
      if (idx >= 0) {
        strlcpy(wifi_store.net[idx].pass, P[i], sizeof(wifi_store.net[idx].pass));
      } else if (wifi_store.n < WIFI_MAX) {
        WifiNet &w = wifi_store.net[wifi_store.n++];
        strlcpy(w.ssid, S[i], sizeof(w.ssid));
        strlcpy(w.pass, P[i], sizeof(w.pass));
      }
    }
    wifi_list_ver++;
  }
  wifi_list_save_nvs();
}

static int wifi_list_count() {
  CfgLock l;
  return wifi_store.n;
}

static int wifi_list_copy(WifiNet *out, int cap) {
  CfgLock l;
  const int n = min(wifi_store.n, cap);
  for (int i = 0; i < n; i++) out[i] = wifi_store.net[i];
  return n;
}

static void wifi_list_upsert(const char *ssid, const char *pass) {
  if (!ssid || !*ssid) return;
  {
    CfgLock l;
    int idx = -1;
    for (int i = 0; i < wifi_store.n; i++)
      if (!strcmp(wifi_store.net[i].ssid, ssid)) { idx = i; break; }
    if (idx < 0) {
      if (wifi_store.n >= WIFI_MAX) return;
      idx = wifi_store.n++;
    }
    strlcpy(wifi_store.net[idx].ssid, ssid, sizeof(wifi_store.net[idx].ssid));
    strlcpy(wifi_store.net[idx].pass, pass ? pass : "", sizeof(wifi_store.net[idx].pass));
    strlcpy(wifi_store.last_ssid, ssid, sizeof(wifi_store.last_ssid));
    wifi_list_mirror_locked();
    wifi_list_ver++;
  }
  wifi_last_dirty = true;
  wifi_list_dirty = true, wifi_list_dirty_at = millis();
}

static void wifi_list_update(int idx, const char *ssid, const char *pass) {
  if (!ssid || !*ssid) return;
  {
    CfgLock l;
    if (idx < 0 || idx >= wifi_store.n) return;
    strlcpy(wifi_store.net[idx].ssid, ssid, sizeof(wifi_store.net[idx].ssid));
    strlcpy(wifi_store.net[idx].pass, pass ? pass : "", sizeof(wifi_store.net[idx].pass));
    strlcpy(wifi_store.last_ssid, ssid, sizeof(wifi_store.last_ssid));
    wifi_list_mirror_locked();
    wifi_list_ver++;
  }
  wifi_last_dirty = true;
  wifi_list_dirty = true, wifi_list_dirty_at = millis();
}

static void wifi_list_remove(int idx) {
  {
    CfgLock l;
    if (idx < 0 || idx >= wifi_store.n) return;
    for (int i = idx; i + 1 < wifi_store.n; i++) wifi_store.net[i] = wifi_store.net[i + 1];
    wifi_store.n--;
    wifi_list_mirror_locked();
    wifi_list_ver++;
  }
  wifi_list_dirty = true, wifi_list_dirty_at = millis();
}

static void wifi_list_json_locked(JBuf &j, bool include_secrets) {  // caller holds CfgLock
  j.key("wifi_nets"), j.put("[");
  for (int i = 0; i < wifi_store.n; i++) {
    if (i) j.put(",");
    j.put("{"), j.key("ssid"), j.str(wifi_store.net[i].ssid);
    if (include_secrets) j.key("pass"), j.str(wifi_store.net[i].pass);
    else j.key("pass_set"), j.put(wifi_store.net[i].pass[0] ? "true" : "false");
    j.put("}");
  }
  j.put("]");
}

static bool wifi_list_cmd(const char *a) {  // from loop() via `wifi ...` USB command
  if (!strncmp(a, "upsert ", 7)) {
    const char *s = a + 7, *tab = strchr(s, '\t');
    char ssid[33], pass[65];
    if (tab) {
      const size_t n = min<size_t>((size_t)(tab - s), sizeof(ssid) - 1);
      memcpy(ssid, s, n), ssid[n] = 0;
      strlcpy(pass, tab + 1, sizeof(pass));
    } else {
      strlcpy(ssid, s, sizeof(ssid)), pass[0] = 0;
    }
    if (!ssid[0]) return Serial.println("ERR wifi empty ssid"), true;
    {
      CfgLock l;
      int idx = -1;
      for (int i = 0; i < wifi_store.n; i++)
        if (!strcmp(wifi_store.net[i].ssid, ssid)) { idx = i; break; }
      if (idx < 0) {
        if (wifi_store.n >= WIFI_MAX) return Serial.println("ERR wifi list full"), true;
        idx = wifi_store.n++;
        wifi_store.net[idx].pass[0] = 0;
      }
      strlcpy(wifi_store.net[idx].ssid, ssid, sizeof(wifi_store.net[idx].ssid));
      if (tab) strlcpy(wifi_store.net[idx].pass, pass, sizeof(wifi_store.net[idx].pass));
      wifi_list_mirror_locked();
      wifi_list_ver++;
    }
    wifi_list_save_nvs();
    Serial.println("OK wifi");
    return true;
  }
  if (!strncmp(a, "rename ", 7)) {
    const char *s = a + 7, *tab = strchr(s, '\t');
    if (!tab || !tab[1]) return Serial.println("ERR wifi usage: wifi rename OLD\\tNEW"), true;
    char old_s[33], new_s[33];
    const size_t n = min<size_t>((size_t)(tab - s), sizeof(old_s) - 1);
    memcpy(old_s, s, n), old_s[n] = 0;
    strlcpy(new_s, tab + 1, sizeof(new_s));
    {
      CfgLock l;
      for (int i = 0; i < wifi_store.n; i++) {
        if (!strcmp(wifi_store.net[i].ssid, old_s)) {
          strlcpy(wifi_store.net[i].ssid, new_s, sizeof(wifi_store.net[i].ssid));
          wifi_list_mirror_locked();
          wifi_list_ver++;
          break;
        }
      }
    }
    wifi_list_save_nvs();
    Serial.println("OK wifi");
    return true;
  }
  if (!strncmp(a, "remove ", 7)) {
    const char *ssid = a + 7;
    {
      CfgLock l;
      for (int i = 0; i < wifi_store.n; i++) {
        if (!strcmp(wifi_store.net[i].ssid, ssid)) {
          for (int j = i; j + 1 < wifi_store.n; j++) wifi_store.net[j] = wifi_store.net[j + 1];
          wifi_store.n--;
          wifi_list_mirror_locked();
          wifi_list_ver++;
          break;
        }
      }
    }
    wifi_list_save_nvs();
    Serial.println("OK wifi");
    return true;
  }
  if (!strcmp(a, "clear")) {
    {
      CfgLock l;
      wifi_store.n = 0;
      wifi_list_mirror_locked();
      wifi_list_ver++;
    }
    wifi_list_save_nvs();
    Serial.println("OK wifi");
    return true;
  }
  return false;
}

// From the watch's own screens (the frame task): the value at once, in flash from loop() 0.6 s after the last change
// (cfg_ui_poll; a drag on a slider is one write, and a flash write never lands in the middle of a frame)
static volatile uint64_t cfg_ui_dirty;  // a bit per CFG_FIELDS index
static volatile uint32_t cfg_ui_at;

static void cfg_ui_set(const char *name, int v) {  // CF_INT or CF_BOOL
  for (int i = 0; i < CFG_N; i++) {
    const CfgField &f = CFG_FIELDS[i];
    if (strcmp(f.name, name)) continue;
    {
      CfgLock l;
      if (f.type == CF_BOOL) *(bool *)f.p = v != 0;
      else if (f.type == CF_INT) *(int *)f.p = constrain(v, f.size_or_min, f.max);
    }
    __atomic_or_fetch(&cfg_ui_dirty, 1ull << i, __ATOMIC_RELAXED), cfg_ui_at = millis();
    return;
  }
}

static void cfg_ui_set_str(const char *name, const char *v) {  // CF_STR (not secrets)
  for (int i = 0; i < CFG_N; i++) {
    const CfgField &f = CFG_FIELDS[i];
    if (strcmp(f.name, name) || f.type != CF_STR) continue;
    {
      CfgLock l;
      strlcpy((char *)f.p, v, f.size_or_min);
    }
    __atomic_or_fetch(&cfg_ui_dirty, 1ull << i, __ATOMIC_RELAXED), cfg_ui_at = millis();
    return;
  }
}

static void cfg_ui_poll(bool now = false) {  // from loop(); now — at once (before a restart)
  if (wifi_last_dirty) {
    wifi_last_dirty = false;
    char s[33];
    wifi_last_get(s, sizeof(s));
    cfg_prefs.putString("wifi_last", s);
  }
  if (wifi_list_dirty && (now || millis() - wifi_list_dirty_at >= 600)) {
    wifi_list_dirty = false;
    wifi_list_save_nvs();
  }
  if (!cfg_ui_dirty || (!now && millis() - cfg_ui_at < 600)) return;
  const uint64_t d = __atomic_exchange_n(&cfg_ui_dirty, 0, __ATOMIC_RELAXED);
  for (int i = 0; i < CFG_N; i++)
    if (d & 1ull << i) cfg_save(CFG_FIELDS[i]);
}

static void config_commands() {
  oriole_command("cfg", [](const char *a) {
    JBuf j;
    if (!strcmp(a, "export")) cfg_json(j, true), j.line("EXPORT");
    else cfg_json(j, false), j.line("CFG");
  });
  oriole_command("set", cmd_set);
  oriole_command("reboot", [](const char *) {
    Serial.println("OK reboot");
    Serial.flush();
    delay(100);
    esp_restart();
  });
}
