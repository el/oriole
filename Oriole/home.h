// home.h — the Home app: Home Assistant entities to see and control (with .local mDNS support via net.h).
// Lights open a dimmer slider, climate entities open a thermostat slider, sensors show live readings with units,
// and switches/fans/scenes/scripts/buttons/locks act on tap. Included from Oriole.ino after apps.h.

#define HA_N 12
enum : uint8_t { HA_TOGGLE, HA_LIGHT, HA_CLIMATE, HA_SENSOR, HA_ACTION };
struct HaItem {
  char id[64], name[48], state[24], unit[12];
  uint8_t kind;
  int bri;                                       // light brightness 0..100 (-1 unknown)
  float cur_temp, set_temp, min_temp, max_temp;  // climate
  bool busy;                                     // an action on its way
};
struct HaStore {
  int n;
  HaItem it[HA_N];
  char error[48];  // the last failure ("" — none)
};
static HaStore &ha = psram_new<HaStore>();
static portMUX_TYPE ha_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile uint32_t ha_ver;
static volatile int ha_tap = -1;       // toggle/action item index
static volatile int ha_val_idx = -1;   // slider update item index
static volatile float ha_val_num;      // brightness % (light) or target temp (climate)
static volatile bool ha_want_refresh;
static TaskHandle_t ha_task_h;
static volatile uint32_t ha_seen_ms;   // the screen was last up then (its 30 s refreshes)

static uint8_t ha_kind_of(const char *id) {
  if (!strncmp(id, "light.", 6)) return HA_LIGHT;
  if (!strncmp(id, "climate.", 8)) return HA_CLIMATE;
  if (!strncmp(id, "sensor.", 7) || !strncmp(id, "binary_sensor.", 14)) return HA_SENSOR;
  if (!strncmp(id, "scene.", 6) || !strncmp(id, "script.", 7) || !strncmp(id, "button.", 7) ||
      !strncmp(id, "input_button.", 13))
    return HA_ACTION;
  return HA_TOGGLE;
}

static bool ha_js_num(char *buf, const char *key, float *out) {
  const char *p = js_find(buf, key);
  if (!p || (*p != '-' && (*p < '0' || *p > '9'))) return false;
  *out = strtof(p, nullptr);
  return true;
}

static void home_refresh() {  // any task: read the states again (cfg_changed, the screen)
  ha_want_refresh = true;
  if (ha_task_h) xTaskNotifyGive(ha_task_h);
}

static void ha_parse_items() {  // the ha_items setting into the list (names and states kept if the id is the same)
  char list[300];
  {
    CfgLock l;
    strlcpy(list, cfg.ha_items, sizeof(list));
  }
  static HaStore &old = psram_new<HaStore>();
  portENTER_CRITICAL(&ha_mux);
  old = ha;
  portEXIT_CRITICAL(&ha_mux);
  int n = 0;
  HaItem it[HA_N];
  for (char *save = nullptr, *tok = strtok_r(list, ";, \n", &save); tok && n < HA_N; tok = strtok_r(nullptr, ";, \n", &save)) {
    if (!strchr(tok, '.')) continue;
    HaItem &h = it[n++];
    memset(&h, 0, sizeof(h));
    strlcpy(h.id, tok, sizeof(h.id));
    h.kind = ha_kind_of(tok), h.bri = -1, h.min_temp = 15, h.max_temp = 30, h.set_temp = 21, h.cur_temp = NAN;
    for (int k = 0; k < old.n; k++)
      if (!strcmp(old.it[k].id, tok)) h = old.it[k], h.busy = false, h.kind = ha_kind_of(tok);
    if (!h.name[0]) strlcpy(h.name, strchr(tok, '.') + 1, sizeof(h.name));
  }
  portENTER_CRITICAL(&ha_mux);
  ha.n = n;
  for (int i = 0; i < n; i++) ha.it[i] = it[i];
  ha_ver++;
  portEXIT_CRITICAL(&ha_mux);
}

static void ha_error(const char *fmt, int v) {
  portENTER_CRITICAL(&ha_mux);
  snprintf(ha.error, sizeof(ha.error), fmt, v), ha_ver++;
  portEXIT_CRITICAL(&ha_mux);
}

static bool ha_read(int i, const char *base, const char *token, char *buf, int cap) {  // one entity's state, name & attributes
  char url[200], id[64];
  uint8_t kind;
  portENTER_CRITICAL(&ha_mux);
  strlcpy(id, ha.it[i].id, sizeof(id)), kind = ha.it[i].kind;
  portEXIT_CRITICAL(&ha_mux);
  snprintf(url, sizeof(url), "%s/api/states/%s", base, id);
  const int st = net_request(false, url, token, nullptr, buf, cap);
  if (st != 200) return ha_error(st < 0 ? "Home Assistant did not answer" : "Home Assistant: error %d", st), false;
  char state[24] = "", name[48] = "", unit[12] = "";
  js_str(js_find(buf, "state"), state, sizeof(state));
  js_str(js_find(buf, "friendly_name"), name, sizeof(name));
  js_str(js_find(buf, "unit_of_measurement"), unit, sizeof(unit));
  float v = 0;
  int bri = -1;
  float cur_t = NAN, set_t = NAN, min_t = 15, max_t = 30;
  if (kind == HA_LIGHT) {
    if (!strcmp(state, "off")) bri = 0;
    else if (ha_js_num(buf, "brightness", &v)) bri = constrain((int)lroundf(v * 100.0f / 255.0f), 1, 100);
    else if (!strcmp(state, "on")) bri = 100;
  } else if (kind == HA_CLIMATE) {
    if (ha_js_num(buf, "current_temperature", &v)) cur_t = v;
    if (ha_js_num(buf, "temperature", &v)) set_t = v;
    if (ha_js_num(buf, "min_temp", &v)) min_t = v;
    if (ha_js_num(buf, "max_temp", &v)) max_t = v;
    if (max_t <= min_t) min_t = 15, max_t = 30;
  }
  portENTER_CRITICAL(&ha_mux);
  if (i < ha.n && !strcmp(ha.it[i].id, id)) {
    HaItem &h = ha.it[i];
    strlcpy(h.state, state, sizeof(h.state));
    if (name[0]) strlcpy(h.name, name, sizeof(h.name));
    strlcpy(h.unit, unit, sizeof(h.unit));
    if (kind == HA_LIGHT) h.bri = bri;
    if (kind == HA_CLIMATE) {
      h.cur_temp = cur_t, h.min_temp = min_t, h.max_temp = max_t;
      if (!isnan(set_t)) h.set_temp = set_t;
    }
    h.busy = false, ha_ver++;
  }
  portEXIT_CRITICAL(&ha_mux);
  return true;
}

static void ha_act(int i, const char *base, const char *token) {  // toggle / activate / press / climate on-off
  char id[64], state[24];
  uint8_t kind;
  portENTER_CRITICAL(&ha_mux);
  strlcpy(id, ha.it[i].id, sizeof(id)), strlcpy(state, ha.it[i].state, sizeof(state)), kind = ha.it[i].kind;
  portEXIT_CRITICAL(&ha_mux);
  if (kind == HA_SENSOR) return;
  char domain[32];
  strlcpy(domain, id, min(sizeof(domain), (size_t)(strchr(id, '.') - id + 1)));
  const char *svc = !strcmp(domain, "scene") || !strcmp(domain, "script") ? "turn_on"
                  : !strcmp(domain, "button") || !strcmp(domain, "input_button") ? "press"
                  : !strcmp(domain, "lock") ? (!strcmp(state, "locked") ? "unlock" : "lock")
                  : !strcmp(domain, "climate") ? (!strcmp(state, "off") ? "turn_on" : "turn_off")
                  : "toggle";
  char url[200], body[100];
  snprintf(url, sizeof(url), "%s/api/services/%s/%s", base, domain, svc);
  snprintf(body, sizeof(body), "{\"entity_id\":\"%s\"}", id);
  const int st = net_request(true, url, token, body, nullptr, 0);
  if (st != 200) ha_error(st < 0 ? "Home Assistant did not answer" : "Home Assistant: error %d", st);
  LOG("home: %s %s -> %d\n", svc, id, st);
}

static void ha_set_value(int i, float val, const char *base, const char *token) {  // light dimmer or climate setpoint
  char id[64];
  uint8_t kind;
  portENTER_CRITICAL(&ha_mux);
  strlcpy(id, ha.it[i].id, sizeof(id)), kind = ha.it[i].kind;
  portEXIT_CRITICAL(&ha_mux);
  char url[200], body[140];
  if (kind == HA_LIGHT) {
    const int pct = constrain((int)lroundf(val), 0, 100);
    if (pct <= 0) {
      snprintf(url, sizeof(url), "%s/api/services/light/turn_off", base);
      snprintf(body, sizeof(body), "{\"entity_id\":\"%s\"}", id);
    } else {
      snprintf(url, sizeof(url), "%s/api/services/light/turn_on", base);
      snprintf(body, sizeof(body), "{\"entity_id\":\"%s\",\"brightness_pct\":%d}", id, pct);
    }
  } else if (kind == HA_CLIMATE) {
    snprintf(url, sizeof(url), "%s/api/services/climate/set_temperature", base);
    snprintf(body, sizeof(body), "{\"entity_id\":\"%s\",\"temperature\":%.1f}", id, val);
  } else {
    return;
  }
  const int st = net_request(true, url, token, body, nullptr, 0);
  if (st != 200) ha_error(st < 0 ? "Home Assistant did not answer" : "Home Assistant: error %d", st);
  LOG("home: set %s = %.1f -> %d\n", id, val, st);
}

static void ha_task(void *) {
  static char *buf = (char *)heap_caps_malloc(4096, MALLOC_CAP_SPIRAM);
  uint32_t last = 0;
  for (;;) {
    const bool up_now = ha_seen_ms && millis() - ha_seen_ms < 2000;
    ulTaskNotifyTake(pdTRUE, up_now ? pdMS_TO_TICKS(1000) : portMAX_DELAY);
    const int tap = ha_tap, vi = ha_val_idx;
    const float vv = ha_val_num;
    const bool up = ha_seen_ms && millis() - ha_seen_ms < 2000;
    const bool due = ha_want_refresh || tap >= 0 || vi >= 0 || (up && millis() - last > 30000);
    if (!due) continue;
    ha_want_refresh = false, ha_tap = -1, ha_val_idx = -1, last = millis();
    ha_parse_items();
    char base[96], token[256];
    {
      CfgLock l;
      strlcpy(base, cfg.ha_url, sizeof(base)), strlcpy(token, cfg.ha_token, sizeof(token));
    }
    while (base[0] && base[strlen(base) - 1] == '/') base[strlen(base) - 1] = 0;
    if (!base[0] || !token[0] || !ha.n || !buf) continue;
    if (!net_acquire(20000)) {
      ha_error("No Wi-Fi", 0);
      continue;
    }
    ha_error("", 0);
    if (vi >= 0 && vi < ha.n) ha_set_value(vi, vv, base, token), vTaskDelay(pdMS_TO_TICKS(350)), ha_read(vi, base, token, buf, 4096);
    else if (tap >= 0 && tap < ha.n) ha_act(tap, base, token), vTaskDelay(pdMS_TO_TICKS(400)), ha_read(tap, base, token, buf, 4096);
    else
      for (int i = 0; i < ha.n; i++)
        if (!ha_read(i, base, token, buf, 4096)) break;
    net_release();
  }
}

// ---------- The list screen & light/climate detail slider screen ----------
struct HaUi {
  HaStore copy;
  char sub[HA_N][36], name[HA_N][48];
};
static HaUi &hu = psram_new<HaUi>();
static uint32_t hu_seen = ~0u;
static CardRow ha_rows[HA_N];
static CardList &ha_list = cl_new("Home", ha_rows, HA_N);

static const char *ha_state_text(const HaItem &h, char *tmp, size_t n) {
  if (h.busy) return "...";
  if (h.kind == HA_ACTION) {
    if (!strncmp(h.id, "scene.", 6)) return "Tap to activate";
    if (!strncmp(h.id, "script.", 7)) return "Tap to run";
    return "Tap to press";
  }
  if (!h.state[0]) return "Loading...";
  if (!strcmp(h.state, "unavailable")) return "Unavailable";
  if (h.kind == HA_LIGHT) {
    if (!strcmp(h.state, "off")) return "Off · tap for dimmer";
    if (h.bri >= 0) return snprintf(tmp, n, "On · %d%%", h.bri), tmp;
    return "On";
  }
  if (h.kind == HA_CLIMATE) {
    if (!isnan(h.cur_temp)) return snprintf(tmp, n, "%.0f° -> %.0f° (%s)", h.cur_temp, h.set_temp, h.state), tmp;
    return snprintf(tmp, n, "Target %.0f° (%s)", h.set_temp, h.state), tmp;
  }
  if (h.kind == HA_SENSOR && h.unit[0]) return snprintf(tmp, n, "%s %s", h.state, h.unit), tmp;
  if (!strcmp(h.state, "on")) return "On";
  if (!strcmp(h.state, "off")) return "Off";
  return h.state;
}

static void hu_snapshot() {
  hu_seen = ha_ver;
  portENTER_CRITICAL(&ha_mux);
  hu.copy = ha;
  portEXIT_CRITICAL(&ha_mux);
  const HaStore &c = hu.copy;
  for (int i = 0; i < c.n; i++) {
    fit_text(hu.name[i], 48, t24, c.it[i].name, 290);
    char tmp[36];
    strlcpy(hu.sub[i], ha_state_text(c.it[i], tmp, sizeof(tmp)), sizeof(hu.sub[i]));
  }
  if (!c.n || c.error[0]) {  // the first card says what is wrong (or how to set it up)
    bool set;
    {
      CfgLock l;
      set = cfg.ha_url[0] && cfg.ha_token[0] && cfg.ha_items[0];
    }
    if (!c.n) strlcpy(hu.name[0], set ? "No entities" : "Not set up", 48);
    fit_text(hu.sub[0], 36, t20, c.error[0] ? c.error : set ? "Check the list in the controller" : "In the web controller", 290);
  }
  cl_resize(ha_list, max(1, c.n), false);
}

// ---------- Light dimmer / Climate thermostat detail screen ----------
struct HaDetailUi {
  int idx;
  Slider sl;
  Button btn;
  OrioleItem head, sub, val;
  char head_s[48], sub_s[48], val_s[24];
  int last_sl;
  uint32_t sl_at;
  bool sl_dirty;
  uint32_t ver;
};
static HaDetailUi &hd_ha = psram_new<HaDetailUi>();

static int hd_ha_steps(const HaItem &h) {
  if (h.kind == HA_LIGHT) return 10;  // 0..100% in 10% steps
  return constrain((int)lroundf(h.max_temp - h.min_temp), 4, SL_MAX_DOTS + 1);
}
static float hd_ha_step_to_val(const HaItem &h, int step) {
  if (h.kind == HA_LIGHT) return step * 10.0f;
  const int st = hd_ha_steps(h);
  return h.min_temp + (h.max_temp - h.min_temp) * step / (float)st;
}
static int hd_ha_val_to_step(const HaItem &h) {
  const int st = hd_ha_steps(h);
  if (h.kind == HA_LIGHT) return constrain((h.bri >= 0 ? h.bri : 0) / 10, 0, st);
  return constrain((int)lroundf((h.set_temp - h.min_temp) / fmaxf(1.0f, h.max_temp - h.min_temp) * st), 0, st);
}

static void hd_ha_sync() {
  hd_ha.ver = ha_ver;
  if (hu_seen != ha_ver) hu_snapshot();
  if (hd_ha.idx < 0 || hd_ha.idx >= hu.copy.n) return;
  const HaItem &h = hu.copy.it[hd_ha.idx];
  fit_text(hd_ha.head_s, sizeof(hd_ha.head_s), t_title, h.name, 310);
  if (!hd_ha.sl_dirty) {
    slider_init(hd_ha.sl, 254, hd_ha_steps(h), hd_ha_val_to_step(h));
    hd_ha.last_sl = hd_ha.sl.value;
  }
}

static void hd_ha_enter() {
  hd_ha.sl_dirty = false;
  hd_ha_sync();
  slider_enter(hd_ha.sl);
  hd_ha.btn = {CX, 376, 210, 68, true};
}

static void hd_ha_update(float dt) {
  ha_seen_ms = millis();
  if (ha_ver != hd_ha.ver) hd_ha_sync();
  if (hd_ha.idx < 0 || hd_ha.idx >= hu.copy.n) return;
  const HaItem &h = hu.copy.it[hd_ha.idx];
  slider_tick(hd_ha.sl, dt);
  slider_update(hd_ha.sl, dt);
  if (hd_ha.sl.value != hd_ha.last_sl) {
    hd_ha.last_sl = hd_ha.sl.value, hd_ha.sl_dirty = true, hd_ha.sl_at = millis();
  }
  if (hd_ha.sl_dirty && millis() - hd_ha.sl_at > 350) {
    hd_ha.sl_dirty = false;
    ha_val_num = hd_ha_step_to_val(h, hd_ha.sl.value);
    ha_val_idx = hd_ha.idx;
    portENTER_CRITICAL(&ha_mux);
    if (hd_ha.idx < ha.n) ha.it[hd_ha.idx].busy = true, ha_ver++;
    portEXIT_CRITICAL(&ha_mux);
    if (ha_task_h) xTaskNotifyGive(ha_task_h);
  }
  if (btn_update(hd_ha.btn, dt, true)) {
    portENTER_CRITICAL(&ha_mux);
    if (hd_ha.idx < ha.n) ha.it[hd_ha.idx].busy = true, ha_ver++;
    portEXIT_CRITICAL(&ha_mux);
    ha_tap = hd_ha.idx;
    if (ha_task_h) xTaskNotifyGive(ha_task_h);
  }
}

static void hd_ha_layout(const OrioleView &v) {
  if (hd_ha.idx < 0 || hd_ha.idx >= hu.copy.n) return;
  const HaItem &h = hu.copy.it[hd_ha.idx];
  const float val = hd_ha_step_to_val(h, hd_ha.sl.value);
  if (h.kind == HA_LIGHT) {
    snprintf(hd_ha.val_s, sizeof(hd_ha.val_s), "%d%%", (int)lroundf(val));
    strlcpy(hd_ha.sub_s, h.busy ? "Updating..." : "Brightness", sizeof(hd_ha.sub_s));
  } else {
    snprintf(hd_ha.val_s, sizeof(hd_ha.val_s), "%.0f°", val);
    if (!isnan(h.cur_temp)) snprintf(hd_ha.sub_s, sizeof(hd_ha.sub_s), "Now %.1f° · %s", h.cur_temp, h.state);
    else snprintf(hd_ha.sub_s, sizeof(hd_ha.sub_s), "Target · %s", h.state);
  }
  text_mid(hd_ha.head, t_title, hd_ha.head_s, ap_mid_head, CX, 78, 1, TEXT, 1, &oriole_black);
  text_mid(hd_ha.val, n48, hd_ha.val_s, cm_mid, CX, 134, 1, 0xFFB74D, 1, &oriole_black);
  text_mid(hd_ha.sub, t20, hd_ha.sub_s, ap_mid_t20, CX, 174, 1, DIM, 1, &oriole_black);
  for (OrioleItem *it : {&hd_ha.head, &hd_ha.val, &hd_ha.sub}) it->on_black = true, oriole_view_commit(*it, v);
  slider_layout(hd_ha.sl, v);
  const bool is_off = !strcmp(h.state, "off");
  btn_layout(hd_ha.btn, is_off ? "Turn on" : "Turn off", v, 1);
}

static void hd_ha_draw() {
  oriole_item_draw(hd_ha.head), oriole_item_draw(hd_ha.val), oriole_item_draw(hd_ha.sub);
  slider_draw(hd_ha.sl);
  btn_draw(hd_ha.btn);
}

static const OrioleScreen HOME_DETAIL_SCREEN = {hd_ha_enter, hd_ha_update, hd_ha_layout, hd_ha_draw, false, ORIOLE_HOME_BOTH};

static void ha_tap_row(int k) {
  uint8_t kind = HA_TOGGLE;
  bool ok = false;
  portENTER_CRITICAL(&ha_mux);
  if (k < ha.n) ok = true, kind = ha.it[k].kind;
  portEXIT_CRITICAL(&ha_mux);
  if (!ok) return;
  if (kind == HA_LIGHT || kind == HA_CLIMATE) {
    hd_ha.idx = k;
    oriole_nav_open(HOME_DETAIL_SCREEN);
    return;
  }
  if (kind == HA_SENSOR) return home_refresh();
  portENTER_CRITICAL(&ha_mux);
  if (k < ha.n) ha.it[k].busy = true, ha_ver++;
  portEXIT_CRITICAL(&ha_mux);
  ha_tap = k;
  if (ha_task_h) xTaskNotifyGive(ha_task_h);
}

// Complication dial helper (face.h): first Home sensor reading, or first configured entity
static bool face_home_dial(char *val, size_t vn, char *lab, size_t ln) {
  if (hu_seen != ha_ver) hu_snapshot();
  const HaStore &c = hu.copy;
  if (!c.n) return strlcpy(val, "--", vn), strlcpy(lab, "Home", ln), false;
  int pick = 0;
  for (int i = 0; i < c.n; i++)
    if (c.it[i].kind == HA_SENSOR && c.it[i].state[0]) { pick = i; break; }
  const HaItem &h = c.it[pick];
  if (!h.state[0]) strlcpy(val, "--", vn);
  else if (h.kind == HA_SENSOR && h.unit[0]) snprintf(val, vn, "%.4s%.3s", h.state, h.unit);
  else if (h.kind == HA_CLIMATE && !isnan(h.cur_temp)) snprintf(val, vn, "%.0f°", h.cur_temp);
  else if (!strcmp(h.state, "on")) strlcpy(val, "On", vn);
  else if (!strcmp(h.state, "off")) strlcpy(val, "Off", vn);
  else strlcpy(val, h.state, vn);
  // Short label: first word of friendly name (up to 8 chars)
  char nm[12];
  strlcpy(nm, h.name[0] ? h.name : "Home", sizeof(nm));
  if (char *sp = strchr(nm, ' ')) *sp = 0;
  strlcpy(lab, nm, ln);
  return h.state[0] && strcmp(h.state, "off") != 0 && strcmp(h.state, "unavailable") != 0;
}

static const OrioleScreen HOME_SCREEN = {[] { ha_seen_ms = millis(), home_refresh(), hu_snapshot(), cl_enter(ha_list); },
                                       [](float dt) {
                                         ha_seen_ms = millis();
                                         if (ha_ver != hu_seen) hu_snapshot();
                                         cl_update(ha_list, dt);
                                       },
                                       [](const OrioleView &v) { cl_layout(ha_list, v); }, [] { cl_draw(ha_list); },
                                       false, ORIOLE_HOME_DOWN};

static void home_begin() {
  for (int i = 0; i < HA_N; i++)
    ha_rows[i] = {nullptr, nullptr, SE_VALUE, nullptr, nullptr, [](int k) { return (const char *)hu.name[k]; },
                  [](int k) { return (const char *)hu.sub[k]; }, ha_tap_row};
  cl_build(ha_list);
  ha_parse_items();
  xTaskCreatePinnedToCoreWithCaps(ha_task, "home", 6144, nullptr, 2, &ha_task_h, 0, MALLOC_CAP_SPIRAM);
}
