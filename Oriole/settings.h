// settings.h — the "Settings" screen: a list of sections as the gallery's cards ("Watch face": its style, the clock's
// color and 12/24 hours, face.h; "Display": the screen's brightness, display.h; "Sound": volume and the microphone,
// sound.h; "Wi-Fi": the network, its status, signal and address; "Battery": the level and its history, battery.h; "Device": restart, turn off). A tap opens the section
// right over the settings (oriole_nav_open from an open screen; back — swipe from the left edge, to the face — down from
// the top or up from the bottom edge). Watch face and Device are lists of the same cards (CardList): a tap on a row
// steps its value (saved as a setting, config.h: cfg_ui_set) or, tapped twice within 3 s, restarts or turns off.
//
// What is set here is kept in flash (NVS, namespace "oriole": the brightness — "bright", the lock — "lock"): read in
// setup() before oriole_begin (the panel starts at the saved brightness, locked or not), written from loop() (a flash
// write stalls the other core for a moment — not in the middle of a frame); the brightness 0.8 s after the last change
// (not on every step of a drag), the lock at once.
//
// The transition to the Weather screen used to be chosen here (Zoom, Fade, Slide; radio buttons and "Try it") — now it
// is Fade, fixed (docs/oriole.md, section 10; the command fx N still switches it until a reboot, to compare).
// Included from Oriole.ino after display.h and battery.h.
#include <Preferences.h>

static Preferences se_prefs;
static volatile bool dnd_on;  // Do Not Disturb (Quick settings): notifications kept, no banner or ding
static bool se_dnd_saved;
static int se_saved = -1, se_seen = -1;  // the brightness in flash; the last one seen and when it changed
static uint32_t se_changed_at;

static bool se_lock_saved;

static void settings_load() {
  se_prefs.begin("oriole", false);
  se_saved = se_seen = constrain((int)se_prefs.getUChar("bright", DP_DEFAULT), 0, DP_STEPS);
  slider_init(dp_sl, DP_SL_Y, DP_STEPS, se_saved);
  dp_locked = se_lock_saved = cfg.screen_lock && se_prefs.getBool("lock", false);
  dnd_on = se_dnd_saved = se_prefs.getBool("dnd", false);
}
static void settings_save_poll(bool now = false) {  // from loop(); now — at once (before a restart)
  if (dp_locked != se_lock_saved) se_lock_saved = dp_locked, se_prefs.putBool("lock", se_lock_saved);  // at once
  if (dnd_on != se_dnd_saved) se_dnd_saved = dnd_on, se_prefs.putBool("dnd", se_dnd_saved);
  const int v = dp_sl.value;
  if (v != se_seen) se_seen = v, se_changed_at = millis();
  if (v != se_saved && (now || millis() - se_changed_at > 800)) {
    se_prefs.putUChar("bright", v), se_saved = v;
    LOG("brightness %d/%d (%d) saved\n", v, DP_STEPS, DP_LEVEL[v]);
  }
}

// ---------- A list of cards (the gallery's look): a header, rows with an optional icon disc, a title and a subtitle ----------
struct CardRow {
  const char *title, *icon;  // the icon — Font Awesome (ic24), or nullptr: no disc
  uint32_t color;
  const char *(*sub)();      // the subtitle, asked every frame (a value that changes)
  void (*tap)();
  // Rows made at run time (History, World clock): the same three by the row's index, in place of the ones above
  const char *(*title_i)(int);
  const char *(*sub_i)(int);
  void (*tap_i)(int);
};
#define CL_MAX 20
struct CardList {
  const char *head;
  const CardRow *rows;
  int n;
  OrioleList list;
  ListChrome chrome;
  Press press[CL_MAX];
  int armed;
  float mid_head;
  OrioleItem head_it, bg[CL_MAX], disc[CL_MAX], icon[CL_MAX], title[CL_MAX], sub[CL_MAX];
  OrioleItem wifi[CL_MAX][5];  // CL_WIFI / CL_BT rows: the symbol drawn with arcs and lines (the icon font has none)
  OrioleItem drawn[CL_MAX][12];  // IC_* rows (the menu's drawn icons, Oriole.ino)
};
static float cl_mid_icon;
static const char CL_WIFI[] = "wifi", CL_BT[] = "bt";  // as a row's icon: the Wi-Fi or the Bluetooth symbol

static void cl_build(CardList &c) {
  float h[CL_MAX + 1];
  h[0] = M_HEAD_H;
  for (int i = 0; i < c.n; i++) h[i + 1] = M_ITEM_H;
  oriole_list_init(c.list, h, c.n + 1, 64, 330, true);
  c.mid_head = oriole_text_mid(t_title, c.head);
  cl_mid_icon = oriole_text_mid(ic24, "");
}

static void cl_resize(CardList &c, int n, bool reset = true) {  // update row count on a dynamic CardList, clearing removed items
  n = constrain(n, 0, CL_MAX);
  for (int k = n; k < c.n; k++) {
    c.bg[k].alpha = c.disc[k].alpha = c.icon[k].alpha = c.title[k].alpha = c.sub[k].alpha = 0;
    oriole_item_commit(c.bg[k]), oriole_item_commit(c.disc[k]), oriole_item_commit(c.icon[k]);
    oriole_item_commit(c.title[k]), oriole_item_commit(c.sub[k]);
    for (auto &w : c.wifi[k]) w.alpha = 0, oriole_item_commit(w);
    for (auto &w : c.drawn[k]) w.alpha = 0, oriole_item_commit(w);
  }
  const bool same = (c.n == n && c.list.n == n + 1);
  const float prev_scroll = c.list.scroll;
  c.n = n;
  if (!same || reset) {
    cl_build(c);
    if (reset) {
      oriole_list_reset(c.list);
    } else {
      const float mn = fminf(c.list.top, oriole_list_min(c.list));
      c.list.scroll = c.list.last = constrain(prev_scroll, mn, c.list.top);
      if (oriole_finger.owner == &c.list) c.list.g_start = c.list.scroll, c.list.g_ref = oriole_finger.y;
      oriole_list_update(c.list, 0, false);
    }
    c.armed = -1;
  } else {
    c.mid_head = oriole_text_mid(t_title, c.head);
  }
}

static void se_fit(char *dst, size_t cap, const OrioleFont &f, const char *src, float max_w) {
  strlcpy(dst, src, cap);
  if (oriole_text_width(f, dst) <= max_w) return;
  size_t len = strlen(dst);
  while (len > 1) {
    len--;
    if (len + 4 <= cap) {
      memcpy(dst + len, "...", 4);
      if (oriole_text_width(f, dst) <= max_w) return;
    }
    dst[len] = 0;
  }
}

static void cl_enter(CardList &c) {  // from the top
  oriole_list_reset(c.list);
  lc_enter(c.chrome);
  c.armed = -1;
  for (int i = 0; i < c.n; i++) oriole_spring_set(c.press[i].s, 0), c.press[i].going_down = false;
}

static void cl_update(CardList &c, float dt) {
  OrioleFinger &f = oriole_finger;
  oriole_list_update(c.list, dt);
  if (f.pressed) {  // which row the finger came down on (rows are the list's items 1..); not a banner's (ancs)
    const int i = f.owner ? -1 : oriole_list_hit(c.list, f.y0) - 1;
    c.armed = i >= 0 && i < c.n && fabsf(f.x0 - CX) < M_ITEM_W / 2 * c.list.fx[i + 1].s ? i : -1;
  }
  if (f.dragging) c.armed = -1;
  if (f.tap && c.armed >= 0) {
    const CardRow &r = c.rows[c.armed];
    if (r.tap_i) r.tap_i(c.armed);
    else if (r.tap) r.tap();
  }
  for (int i = 0; i < c.n; i++) press_update(c.press[i], i == c.armed && f.down, dt);
  if (!f.down) c.armed = -1;
  lc_update(c.chrome, c.list, dt);
}

static void cl_layout(CardList &c, const OrioleView &v) {
  const OrioleListFx &h = c.list.fx[0];
  if (c.list.moving && v.a > 0 && v.s >= 0.999f) oriole_subpixel = true;
  text_mid(c.head_it, t_title, c.head, c.mid_head, CX, h.top + M_HEAD_H / 2, 1, TEXT, h.a_bg, &oriole_black);
  c.head_it.on_black = true;
  oriole_view_commit(c.head_it, v);
  for (int k = 0; k < c.n; k++) {  // a card as in the gallery: a colored circle with the icon, the title, the subtitle
    const OrioleListFx &f = c.list.fx[k + 1];
    const CardRow &d = c.rows[k];
    const bool vis = oriole_list_item_visible(c.list, k + 1);
    const float s = f.s, hh = M_ITEM_H * s, w = M_ITEM_W * s, x0 = CX - w / 2, y0 = f.top;
    const float p = oriole_clamp01(c.press[k].s.x), ac = vis ? f.a_c : 0, ix = x0 + 56 * s, iy = y0 + hh / 2;
    const float tx = x0 + (d.icon ? 104 : 56) * s;
    OrioleItem &bg = c.bg[k];  // pressed — the corners squeeze (26 dp -> 18 dp)
    bg.kind = HI_RRECT, bg.x = CX, bg.y = y0 + hh / 2, bg.w = M_ITEM_W, bg.h = M_ITEM_H, bg.scale = s;
    bg.r = 52 + (36 - 52) * p, bg.color = CARD_HI, bg.alpha = vis ? f.a_bg : 0, bg.on_black = true;
    OrioleItem &dc = c.disc[k];
    dc.kind = HI_CIRCLE, dc.x = ix, dc.y = iy, dc.r = 32, dc.scale = s, dc.color = d.color, dc.alpha = d.icon ? ac : 0;
    dc.on_black = true;
    const bool wifi = d.icon == CL_WIFI, bt = d.icon == CL_BT, gem = d.icon == IC_GEMINI, lst = d.icon == IC_LIST;
    drawn_icon(c.drawn[k], gem ? IC_GEMINI : lst ? IC_LIST : "", ix, iy, s, (gem || lst) ? ac : 0, v, d.color);
    text_mid(c.icon[k], ic24, d.icon && !wifi && !bt && !gem && !lst ? d.icon : "", cl_mid_icon, ix, iy, s, 0x1B1B1F, d.icon ? ac : 0, &dc);
    for (int i = 0; i < 5; i++) {
      OrioleItem &w = c.wifi[k][i];
      w.color = 0x1B1B1F, w.on_black = false, w.alpha = 0;
      if (wifi && i < 4) {  // a dot and three arcs of ±45° around it
        w.kind = i ? HI_ARC : HI_CIRCLE, w.x = ix, w.y = iy + 9 * s, w.scale = s;
        w.r = i ? 7.0f * i : 3.5f, w.w = 4, w.a0 = -ORIOLE_PI / 4, w.a1 = ORIOLE_PI / 4, w.alpha = ac;
      } else if (bt) {  // the rune: the stem and the two loops' four strokes
        static const float P[5][4] = {{0, -13, 0, 13}, {0, -13, 7, -6}, {7, -6, -7, 7}, {0, 13, 7, 6}, {7, 6, -7, -7}};
        w.kind = HI_LINE, w.scale = 1, w.r = 1.9f * s, w.alpha = ac;
        w.x = ix + P[i][0] * s, w.y = iy + P[i][1] * s, w.w = ix + P[i][2] * s, w.h = iy + P[i][3] * s;
      }
      oriole_view_commit(w, v);
    }
    const char *title = d.title ? d.title : d.title_i ? d.title_i(k) : "", *sub = d.sub ? d.sub() : d.sub_i ? d.sub_i(k) : "";
    text_base(c.title[k], t24, title, tx, y0 + 46 * s, s, TEXT, ac, &bg);
    text_base(c.sub[k], t20, sub, tx, y0 + 80 * s, s, d.icon ? DIM : d.color, ac, &bg);
    oriole_view_commit(bg, v), oriole_view_commit(dc, v), oriole_view_commit(c.icon[k], v);
    oriole_view_commit(c.title[k], v), oriole_view_commit(c.sub[k], v);
  }
  lc_layout(c.chrome, c.list, v);
}

static void cl_draw(CardList &c) {
  oriole_item_draw(c.head_it);
  for (int k = 0; k < c.n; k++) {
    oriole_item_draw(c.bg[k]), oriole_item_draw(c.disc[k]), oriole_item_draw(c.icon[k]);
    oriole_item_draw(c.title[k]), oriole_item_draw(c.sub[k]);
    for (auto &w : c.wifi[k]) oriole_item_draw(w);
    for (auto &w : c.drawn[k]) oriole_item_draw(w);
  }
  lc_draw(c.chrome);
}

static CardList &cl_new(const char *head, const CardRow *rows, int n) {  // in PSRAM (Oriole.ino: psram_new)
  CardList &c = psram_new<CardList>();
  c.head = head, c.rows = rows, c.n = n;
  return c;
}

// A screen of a CardList (OrioleScreen takes plain functions)
#define CL_SCREEN(name, list)                                                                                    \
  static const OrioleScreen name = {[] { cl_enter(list); }, [](float dt) { cl_update(list, dt); },                   \
                                  [](const OrioleView &v) { cl_layout(list, v); }, [] { cl_draw(list); }, false, \
                                  ORIOLE_HOME_DOWN}

// ---------- Watch face: a tap steps the value (face.h shows it at once; in flash 0.6 s later) ----------
#define SE_VALUE 0xA8C7FA  // a row's value, in place of a subtitle
static const CardRow WF_ROWS[] = {
    {"Style", nullptr, SE_VALUE, [] { return FACE_STYLE[face_style()]; },
     [] { cfg_ui_set("face_style", (face_style() + 1) % FS_N); }},
    {"Clock color", nullptr, SE_VALUE, [] { return FACE_COLOR_NAME[constrain(cfg.face_color, 0, 4)]; },
     [] { cfg_ui_set("face_color", (cfg.face_color + 1) % 5); }},
    {"Clock", nullptr, SE_VALUE, [] { return cfg.clock24 ? "24-hour" : "12-hour"; },
     [] { cfg_ui_set("clock24", !cfg.clock24); }},
    {"Night mode", nullptr, SE_VALUE, [] { return NIGHT_NAME[constrain(cfg.night, 0, 3)]; },
     [] { cfg_ui_set("night", (cfg.night + 1) % 4); }},
    {"Dial 1 (Left)", nullptr, SE_VALUE, [] { return COMP_NAME[face_dial_get(0)]; },
     [] { face_dial_set(0, (face_dial_get(0) + 1) % COMP_N); }},
    {"Dial 2 (Center)", nullptr, SE_VALUE, [] { return COMP_NAME[face_dial_get(1)]; },
     [] { face_dial_set(1, (face_dial_get(1) + 1) % COMP_N); }},
    {"Dial 3 (Right)", nullptr, SE_VALUE, [] { return COMP_NAME[face_dial_get(2)]; },
     [] { face_dial_set(2, (face_dial_get(2) + 1) % COMP_N); }},
};
static CardList &wf_list = cl_new("Watch face", WF_ROWS, sizeof(WF_ROWS) / sizeof(WF_ROWS[0]));
CL_SCREEN(WATCHFACE_SCREEN, wf_list);

// ---------- Device: restart and turn off — the first tap asks, a second within 3 s does it (from loop()) ----------
enum : uint8_t { DV_NONE, DV_RESTART, DV_OFF, DV_FORGET };
static uint8_t dv_asked;           // the row tapped once, waiting for the second tap
static uint32_t dv_asked_at;
static volatile uint8_t dv_do;     // for loop(): restart or turn off
static void dv_tap(uint8_t what) {
  if (dv_asked == what && millis() - dv_asked_at < 3000) dv_do = what;
  else dv_asked = what, dv_asked_at = millis();
}
static const char *dv_sub(uint8_t what, const char *idle, const char *ask) {
  if (dv_do == what) return what == DV_OFF ? "Turning off..." : "Restarting...";
  return dv_asked == what && millis() - dv_asked_at < 3000 ? ask : idle;
}
static const CardRow DV_ROWS[] = {
    {"Restart", nullptr, SE_VALUE, [] { return dv_sub(DV_RESTART, "start again", "Tap again to restart"); },
     [] { dv_tap(DV_RESTART); }},
    {"Turn off", nullptr, 0xF2B8B5, [] { return dv_sub(DV_OFF, "PWR turns it back on", "Tap again to turn off"); },
     [] { dv_tap(DV_OFF); }},
};
static CardList &dv_list = cl_new("Device", DV_ROWS, sizeof(DV_ROWS) / sizeof(DV_ROWS[0]));
CL_SCREEN(DEVICE_SCREEN, dv_list);

// ---------- Wi-Fi: status, on-device scan/join, manual entry, and dynamic saved network list ----------
static char wi_ssid[40], wi_status[40], wi_signal[32], wi_ip[20], wi_idle[24];
static uint32_t wi_ref_at;

struct WiUi {
  NetScanAp aps[NET_SCAN_MAX];
  int ap_n;
  WifiNet saved[WIFI_MAX];
  int saved_n;
  char scan_t[CL_MAX][40], scan_s[CL_MAX][40];
  char saved_t[WIFI_MAX][40], saved_s[WIFI_MAX][40];
  char pending_ssid[33];
  char item_head[36];
  uint32_t scan_seen, saved_seen;
  uint8_t saved_st;
  bool scan_was_busy, scan_joined;
  int edit_idx;
  uint32_t remove_at;
};
static WiUi &wiu = psram_new<WiUi>();

static void wi_refresh() {
  if (wi_ref_at && millis() - wi_ref_at < 1000) return;
  wi_ref_at = millis() | 1;
  {
    const int n = wifi_list_copy(wiu.saved, WIFI_MAX);
    wiu.saved_n = n;
    if (!n) strcpy(wi_ssid, "None saved");
    else if (n > 1) {
      char s[24];
      se_fit(s, sizeof(s), t20, wiu.saved[0].ssid, 150);
      snprintf(wi_ssid, sizeof(wi_ssid), "%s +%d more", s, n - 1);
    } else se_fit(wi_ssid, sizeof(wi_ssid), t20, wiu.saved[0].ssid, 260);
    CfgLock l;
    snprintf(wi_idle, sizeof(wi_idle), "%d s without use", cfg.net_idle);
  }
  const uint8_t st = net_state;
  static const char *const ST[] = {"Off (tap to connect)", "Connecting...", "Connected", "Failed (tap to retry)",
                                   "Tap Add Wi-Fi above"};
  strlcpy(wi_status, ST[st], sizeof(wi_status));
  if (st == NET_UP) {
    se_fit(wi_ssid, sizeof(wi_ssid), t20, WiFi.SSID().c_str(), 260);
    const int r = WiFi.RSSI();
    snprintf(wi_signal, sizeof(wi_signal), "%s, %d dBm",
             r >= -55 ? "Excellent" : r >= -67 ? "Good" : r >= -75 ? "Fair" : r >= -85 ? "Weak" : "Very weak", r);
    strlcpy(wi_ip, WiFi.localIP().toString().c_str(), sizeof(wi_ip));
  } else {
    strcpy(wi_signal, "-"), strcpy(wi_ip, "-");
  }
}

static CardRow wi_scan_rows[CL_MAX], wi_saved_rows[WIFI_MAX + 2], wi_item_rows[3];
static CardList &wi_scan_list = cl_new("Add Wi-Fi", wi_scan_rows, 2);
static CardList &wi_saved_list = cl_new("Saved Wi-Fi", wi_saved_rows, 1);
static CardList &wi_item_list = cl_new("Wi-Fi", wi_item_rows, 3);

static void wi_open_scan();
static void wi_open_saved();

static void wi_on_scan_pass(const char *pass) {
  wifi_list_upsert(wiu.pending_ssid, pass);
  wi_ref_at = 0;
  wiu.scan_joined = true;
}

static void wi_on_manual_pass(const char *pass) {
  wifi_list_upsert(wiu.pending_ssid, pass);
  wi_ref_at = 0;
  wiu.scan_joined = true;
}

static void wi_on_manual_ssid(const char *ssid) {
  strlcpy(wiu.pending_ssid, ssid, sizeof(wiu.pending_ssid));
  kb_open("Password", "", 64, true, wi_on_manual_pass, true);
}

static void wi_scan_rebuild(bool scanning) {
  int n = 0;
  if (scanning) {
    wi_scan_rows[0] = {nullptr, CL_WIFI, 0x7FCFFF, nullptr, nullptr,
                       [](int) -> const char * { return "Scanning..."; },
                       [](int) -> const char * { return "Searching 2.4 GHz..."; }, [](int) {}};
    n = 1;
  } else {
    if (!wiu.ap_n) {
      wi_scan_rows[0] = {nullptr, nullptr, DIM, nullptr, nullptr,
                         [](int) -> const char * { return "No networks found"; },
                         [](int) -> const char * { return "2.4 GHz only"; }, [](int) {}};
      n = 1;
    } else {
      for (int i = 0; i < wiu.ap_n && n < CL_MAX - 2; i++) {
        const NetScanAp &ap = wiu.aps[i];
        se_fit(wiu.scan_t[i], sizeof(wiu.scan_t[i]), t24, ap.ssid, 235);
        const char *q = ap.rssi >= -55 ? "Excellent" : ap.rssi >= -67 ? "Good" : ap.rssi >= -75 ? "Fair" : "Weak";
        snprintf(wiu.scan_s[i], sizeof(wiu.scan_s[i]), "%s · %s", q, ap.open ? "Open" : "Secured");
        const uint32_t col = ap.rssi >= -60 ? 0x5CF08A : ap.rssi >= -75 ? 0x7FCFFF : 0xFDD663;
        wi_scan_rows[n] = {nullptr, CL_WIFI, col, nullptr, nullptr,
                           [](int k) -> const char * { return wiu.scan_t[k]; },
                           [](int k) -> const char * { return wiu.scan_s[k]; },
                           [](int k) {
                             if (k >= wiu.ap_n) return;
                             strlcpy(wiu.pending_ssid, wiu.aps[k].ssid, sizeof(wiu.pending_ssid));
                             if (wiu.aps[k].open) {
                               wifi_list_upsert(wiu.pending_ssid, "");
                               wi_ref_at = 0;
                               oriole_nav_back();
                             } else {
                               kb_open("Password", "", 64, true, wi_on_scan_pass, false);
                             }
                           }};
        n++;
      }
    }
    // Scan again row
    strlcpy(wiu.scan_t[n], "Scan again", sizeof(wiu.scan_t[n]));
    strlcpy(wiu.scan_s[n], "Refresh nearby networks", sizeof(wiu.scan_s[n]));
    wi_scan_rows[n] = {nullptr, CL_WIFI, 0x7FCFFF, nullptr, nullptr,
                       [](int k) -> const char * { return wiu.scan_t[k]; },
                       [](int k) -> const char * { return wiu.scan_s[k]; },
                       [](int) {
                         wiu.scan_was_busy = true;
                         net_scan_start();
                         wi_scan_rebuild(true);
                       }};
    n++;
  }
  // Enter manually row (always available, even while scanning)
  strlcpy(wiu.scan_t[n], "Enter manually", sizeof(wiu.scan_t[n]));
  strlcpy(wiu.scan_s[n], "Type network name", sizeof(wiu.scan_s[n]));
  wi_scan_rows[n] = {nullptr, "\uf067", 0xA8C7FA, nullptr, nullptr,
                     [](int k) -> const char * { return wiu.scan_t[k]; },
                     [](int k) -> const char * { return wiu.scan_s[k]; },
                     [](int) { kb_open("Wi-Fi name", "", 32, false, wi_on_manual_ssid, false); }};
  n++;
  cl_resize(wi_scan_list, n);
}

static void wi_scan_enter() {
  wiu.scan_joined = false;
  wiu.scan_seen = net_scan_ver;
  wiu.scan_was_busy = true;
  net_scan_start();
  wi_scan_rebuild(true);
  cl_enter(wi_scan_list);
}

static void wi_scan_update(float dt) {
  if (wiu.scan_joined) {
    wiu.scan_joined = false;
    oriole_nav_back();
    return;
  }
  if (!net_scan_busy && (net_scan_ver != wiu.scan_seen || wiu.scan_was_busy)) {
    wiu.scan_seen = net_scan_ver;
    wiu.scan_was_busy = false;
    wiu.ap_n = net_scan_copy(wiu.aps, NET_SCAN_MAX);
    wi_scan_rebuild(false);
  }
  cl_update(wi_scan_list, dt);
}

static const OrioleScreen WIFI_SCAN_SCREEN = {
    wi_scan_enter, wi_scan_update, [](const OrioleView &v) { cl_layout(wi_scan_list, v); },
    [] { cl_draw(wi_scan_list); }, false, ORIOLE_HOME_DOWN};

static void wi_on_item_pass(const char *pass) {
  if (wiu.edit_idx < 0 || wiu.edit_idx >= wiu.saved_n) return;
  wifi_list_update(wiu.edit_idx, wiu.saved[wiu.edit_idx].ssid, pass);
  wiu.saved_n = wifi_list_copy(wiu.saved, WIFI_MAX);
  wi_ref_at = 0;
}

static void wi_on_item_ssid(const char *ssid) {
  if (wiu.edit_idx < 0 || wiu.edit_idx >= wiu.saved_n) return;
  wifi_list_update(wiu.edit_idx, ssid, wiu.saved[wiu.edit_idx].pass);
  wiu.saved_n = wifi_list_copy(wiu.saved, WIFI_MAX);
  wi_ref_at = 0;
  se_fit(wiu.item_head, sizeof(wiu.item_head), t_title, ssid, 320);
  wi_item_list.mid_head = oriole_text_mid(t_title, wi_item_list.head);
}

static void wi_item_enter() {
  wiu.remove_at = 0;
  wiu.saved_n = wifi_list_copy(wiu.saved, WIFI_MAX);
  const char *s = (wiu.edit_idx >= 0 && wiu.edit_idx < wiu.saved_n) ? wiu.saved[wiu.edit_idx].ssid : "Wi-Fi";
  se_fit(wiu.item_head, sizeof(wiu.item_head), t_title, s, 320);
  wi_item_list.head = wiu.item_head;
  wi_item_list.mid_head = oriole_text_mid(t_title, wi_item_list.head);
  cl_enter(wi_item_list);
}

static const OrioleScreen WIFI_ITEM_SCREEN = {
    wi_item_enter, [](float dt) { cl_update(wi_item_list, dt); },
    [](const OrioleView &v) { cl_layout(wi_item_list, v); }, [] { cl_draw(wi_item_list); }, false, ORIOLE_HOME_DOWN};

static void wi_saved_rebuild() {
  wiu.saved_seen = wifi_list_ver;
  wiu.saved_st = net_state;
  wiu.saved_n = wifi_list_copy(wiu.saved, WIFI_MAX);
  const bool up = net_state == NET_UP;
  String cur = up ? WiFi.SSID() : String();
  int n = 0;
  for (int i = 0; i < wiu.saved_n; i++) {
    const WifiNet &w = wiu.saved[i];
    se_fit(wiu.saved_t[i], sizeof(wiu.saved_t[i]), t24, w.ssid, 235);
    const bool conn = up && cur == w.ssid;
    if (conn) strcpy(wiu.saved_s[i], "Connected");
    else strcpy(wiu.saved_s[i], w.pass[0] ? "Saved · tap to edit" : "Open · tap to edit");
    wi_saved_rows[n++] = {nullptr, CL_WIFI, conn ? 0x5CF08Au : 0x7FCFFFu, nullptr, nullptr,
                          [](int k) -> const char * { return wiu.saved_t[k]; },
                          [](int k) -> const char * { return wiu.saved_s[k]; },
                          [](int k) {
                            wiu.edit_idx = k;
                            oriole_nav_open(WIFI_ITEM_SCREEN);
                          }};
  }
  if (wiu.saved_n < WIFI_MAX) {
    wi_saved_rows[n++] = {"Add Wi-Fi", "\uf067", 0x7FCFFF, [] { return "Scan nearby or type name"; },
                          [] { wi_open_scan(); }};
  }
  cl_resize(wi_saved_list, n);
}

static void wi_saved_enter() {
  wi_saved_rebuild();
  cl_enter(wi_saved_list);
}

static void wi_saved_update(float dt) {
  if (wifi_list_ver != wiu.saved_seen || net_state != wiu.saved_st) wi_saved_rebuild();
  cl_update(wi_saved_list, dt);
}

static const OrioleScreen WIFI_SAVED_SCREEN = {
    wi_saved_enter, wi_saved_update, [](const OrioleView &v) { cl_layout(wi_saved_list, v); },
    [] { cl_draw(wi_saved_list); }, false, ORIOLE_HOME_DOWN};

static void wi_open_scan() {
  oriole_nav_open(WIFI_SCAN_SCREEN);
}

static void wi_open_saved() {
  oriole_nav_open(WIFI_SAVED_SCREEN);
}

static const CardRow WI_ROWS[] = {
    {"Add Wi-Fi", "\uf067", 0x7FCFFF, [] { return "Scan nearby or type name"; }, [] { wi_open_scan(); }},
    {"Saved networks", CL_WIFI, 0xA8C7FA, [] { return wi_refresh(), (const char *)wi_ssid; }, [] { wi_open_saved(); }},
    {"Status", nullptr, SE_VALUE, [] { return wi_refresh(), (const char *)wi_status; },
     [] {
       if (net_state != NET_UP && net_state != NET_NO_SSID) net_poke();
     }},
    {"Signal", nullptr, SE_VALUE, [] { return wi_refresh(), (const char *)wi_signal; }, [] {}},
    {"IP address", nullptr, SE_VALUE, [] { return wi_refresh(), (const char *)wi_ip; }, [] {}},
    {"Turns off after", nullptr, SE_VALUE, [] { return wi_refresh(), (const char *)wi_idle; }, [] {}},
};
static CardList &wi_list = cl_new("Wi-Fi", WI_ROWS, sizeof(WI_ROWS) / sizeof(WI_ROWS[0]));
CL_SCREEN(WIFI_SCREEN, wi_list);

// ---------- Weather settings: °F/°C units and dynamic list of locations (add, edit, make primary, remove) ----------
struct WxSetUi {
  char names[WX_PAGES][48];
  char disp[WX_PAGES][40];
  int n;
  int edit_idx;
  char city_head[36];
  uint32_t rm_at;
  bool dirty;
};
static WxSetUi &wxsu = psram_new<WxSetUi>();

static CardRow wxs_rows[WX_PAGES + 2], wxc_rows[3];
static CardList &wxs_list = cl_new("Weather", wxs_rows, 2);
static CardList &wxc_list = cl_new("Location", wxc_rows, 3);

static void wxs_load() {
  char raw[sizeof(cfg.cities)];
  {
    CfgLock l;
    strlcpy(raw, cfg.cities, sizeof(raw));
  }
  wxsu.n = 0;
  for (char *p = raw; *p && wxsu.n < WX_PAGES;) {
    char *sep = strchr(p, ';');
    if (sep) *sep = 0;
    while (*p == ' ') p++;
    size_t len = strlen(p);
    while (len && p[len - 1] == ' ') p[--len] = 0;
    if (len) strlcpy(wxsu.names[wxsu.n++], p, sizeof(wxsu.names[0]));
    if (!sep) break;
    p = sep + 1;
  }
}

static void wxs_save() {
  char out[sizeof(cfg.cities)] = "";
  for (int i = 0; i < wxsu.n; i++) {
    if (i) strlcat(out, ";", sizeof(out));
    strlcat(out, wxsu.names[i], sizeof(out));
  }
  cfg_ui_set_str("wx_cities", out);
  wxsu.dirty = true;
}

static void wxs_rebuild();
static void wxc_open(int idx);

static void wxs_on_add(const char *city) {
  if (wxsu.n >= WX_PAGES) return;
  char c[48];
  strlcpy(c, city, sizeof(c));
  wx_trim(c);
  if (!c[0]) return;
  strlcpy(wxsu.names[wxsu.n++], c, sizeof(wxsu.names[0]));
  wxs_save();
}

static void wxs_on_rename(const char *city) {
  if (wxsu.edit_idx < 0 || wxsu.edit_idx >= wxsu.n) return;
  char c[48];
  strlcpy(c, city, sizeof(c));
  wx_trim(c);
  if (!c[0]) return;
  strlcpy(wxsu.names[wxsu.edit_idx], c, sizeof(wxsu.names[0]));
  se_fit(wxsu.city_head, sizeof(wxsu.city_head), t_title, c, 320);
  wxc_list.mid_head = oriole_text_mid(t_title, wxc_list.head);
  wxs_save();
}

static void wxc_rebuild() {
  int n = 0;
  wxc_rows[n++] = {"Edit location", nullptr, SE_VALUE, [] { return "Type a new name or lat,lon"; },
                   [] { kb_open("Location", wxsu.names[wxsu.edit_idx], 40, false, wxs_on_rename, false); }};
  if (wxsu.edit_idx > 0) {
    wxc_rows[n++] = {"Make primary", nullptr, SE_VALUE, [] { return "Show on the clock face"; },
                     [] {
                       char tmp[48];
                       strlcpy(tmp, wxsu.names[wxsu.edit_idx], sizeof(tmp));
                       for (int i = wxsu.edit_idx; i > 0; i--)
                         strlcpy(wxsu.names[i], wxsu.names[i - 1], sizeof(wxsu.names[0]));
                       strlcpy(wxsu.names[0], tmp, sizeof(wxsu.names[0]));
                       wxs_save();
                       oriole_nav_back();
                     }};
  }
  wxc_rows[n++] = {"Remove location", nullptr, 0xF2B8B5,
                   [] { return wxsu.rm_at && millis() - wxsu.rm_at < 3000 ? "Tap again to remove" : "Delete from weather list"; },
                   [] {
                     if (wxsu.rm_at && millis() - wxsu.rm_at < 3000) {
                       for (int i = wxsu.edit_idx; i + 1 < wxsu.n; i++)
                         strlcpy(wxsu.names[i], wxsu.names[i + 1], sizeof(wxsu.names[0]));
                       wxsu.n--;
                       wxs_save();
                       oriole_nav_back();
                     } else {
                       wxsu.rm_at = millis() | 1;
                     }
                   }};
  cl_resize(wxc_list, n);
}

static void wxc_enter() {
  wxsu.rm_at = 0;
  se_fit(wxsu.city_head, sizeof(wxsu.city_head), t_title, wxsu.names[wxsu.edit_idx], 320);
  wxc_list.head = wxsu.city_head;
  wxc_list.mid_head = oriole_text_mid(t_title, wxc_list.head);
  wxc_rebuild();
  cl_enter(wxc_list);
}

static const OrioleScreen WEATHER_CITY_SCREEN = {
    wxc_enter, [](float dt) { cl_update(wxc_list, dt); },
    [](const OrioleView &v) { cl_layout(wxc_list, v); }, [] { cl_draw(wxc_list); }, false, ORIOLE_HOME_DOWN};

static void wxc_open(int idx) {
  wxsu.edit_idx = idx;
  oriole_nav_open(WEATHER_CITY_SCREEN);
}

static void wxs_rebuild() {
  int n = 0;
  wxs_rows[n++] = {"Units", nullptr, SE_VALUE, [] { return cfg.fahrenheit ? "Fahrenheit (°F)" : "Celsius (°C)"; },
                   [] { cfg_ui_set("wx_fahrenheit", !cfg.fahrenheit); }};
  for (int i = 0; i < wxsu.n; i++) {
    se_fit(wxsu.disp[i], sizeof(wxsu.disp[i]), t24, wxsu.names[i], 280);
    wxs_rows[n++] = {nullptr, nullptr, SE_VALUE, nullptr, nullptr,
                     [](int k) -> const char * { return wxsu.disp[k - 1]; },
                     [](int k) -> const char * { return k == 1 ? "Primary (clock face)" : "Tap to edit or remove"; },
                     [](int k) { wxc_open(k - 1); }};
  }
  if (wxsu.n < WX_PAGES) {
    wxs_rows[n++] = {"Add location", "\uf067", 0xFFB030, [] { return "City name or lat,lon"; },
                     [] { kb_open("Add location", "", 40, false, wxs_on_add, false); }};
  }
  cl_resize(wxs_list, n);
}

static void wxs_enter() {
  wxsu.dirty = false;
  wxs_load();
  wxs_rebuild();
  cl_enter(wxs_list);
}

static void wxs_update(float dt) {
  if (wxsu.dirty) {
    wxsu.dirty = false;
    wxs_load();
    wxs_rebuild();
  }
  cl_update(wxs_list, dt);
}

static const OrioleScreen WEATHER_SET_SCREEN = {
    wxs_enter, wxs_update, [](const OrioleView &v) { cl_layout(wxs_list, v); },
    [] { cl_draw(wxs_list); }, false, ORIOLE_HOME_DOWN};

static void wxs_open() {
  oriole_nav_open(WEATHER_SET_SCREEN);
}

// ---------- Assistant: Gemini's voice, the language of the replies, Google Search (in flash; the next session uses them) ----------
static const char *const AS_VOICE[] = {"Puck", "Charon", "Kore", "Fenrir", "Aoede", "Leda", "Orus", "Zephyr"};
static const char *const AS_LANG[][2] = {{"", "Auto"},          {"en-US", "English"},  {"es-US", "Spanish"},
                                         {"fr-FR", "French"},   {"de-DE", "German"},   {"it-IT", "Italian"},
                                         {"pt-BR", "Portuguese"}, {"ja-JP", "Japanese"}, {"ko-KR", "Korean"},
                                         {"cmn-CN", "Chinese"}, {"hi-IN", "Hindi"},    {"tr-TR", "Turkish"},
                                         {"ru-RU", "Russian"}};
#define AS_NV (int)(sizeof(AS_VOICE) / sizeof(AS_VOICE[0]))
#define AS_NL (int)(sizeof(AS_LANG) / sizeof(AS_LANG[0]))
static int as_voice_i() {  // the setting's index; another name (set from the controller) — −1
  for (int i = 0; i < AS_NV; i++)
    if (!strcasecmp(cfg.voice, AS_VOICE[i])) return i;
  return -1;
}
static int as_lang_i() {
  for (int i = 0; i < AS_NL; i++)
    if (!strcasecmp(cfg.lang, AS_LANG[i][0])) return i;
  return -1;
}
static const CardRow AS_ROWS[] = {
    {"Voice", nullptr, SE_VALUE, [] { return as_voice_i() >= 0 ? AS_VOICE[as_voice_i()] : (const char *)cfg.voice; },
     [] { cfg_ui_set_str("ai_voice", AS_VOICE[(as_voice_i() + 1) % AS_NV]); }},
    {"Language", nullptr, SE_VALUE, [] { return as_lang_i() >= 0 ? AS_LANG[as_lang_i()][1] : (const char *)cfg.lang; },
     [] { cfg_ui_set_str("ai_lang", AS_LANG[(as_lang_i() + 1) % AS_NL][0]); }},
    {"Google Search", nullptr, SE_VALUE, [] { return cfg.search ? "On: answers can use the web" : "Off"; },
     [] { cfg_ui_set("ai_search", !cfg.search); }},
};
static CardList &asst_list = cl_new("Gemini", AS_ROWS, sizeof(AS_ROWS) / sizeof(AS_ROWS[0]));
CL_SCREEN(ASSISTANT_SET_SCREEN, asst_list);

// ---------- Bluetooth: phone notifications & media (ancs.h: iOS ANCS + Android Gadgetbridge) ----------
static const CardRow BT_ROWS[] = {
    {"Status", nullptr, SE_VALUE,
     [] {
       if (bt_state == BT_PAUSED && bt_night_pause) return "Paused (Night mode)";
       static const char *const S[] = {"Off", "Waiting for a phone", "Connected, pairing...", "Paired, setting up...",
                                       "Phone connected", "Connected, no notifications",
                                       "Paused while Wi-Fi is on"};
       return S[bt_state];
     },
     [] {}},
    {"Phone battery", nullptr, SE_VALUE,
     [] {
       static char b[16];
       if (bt_state != BT_READY || phone_batt < 0) return "Not known";
       return snprintf(b, sizeof(b), "%d%%", phone_batt), (const char *)b;
     },
     [] {}},
    {"Bluetooth", nullptr, SE_VALUE, [] { return cfg.bt_on ? "On (low-power idle)" : "Off"; },
     [] { cfg_ui_set("bt_on", !cfg.bt_on); }},
    {"Bluetooth name", nullptr, SE_VALUE, [] { return cfg.bt_gb ? "Bangle.js Oriole" : "Oriole"; },
     [] { cfg_ui_set("bt_gb", !cfg.bt_gb); }},
    {"Find my phone", nullptr, SE_VALUE,
     [] {
       return find_phone_on ? "Ringing... tap to stop"
            : (bt_peer == BT_PEER_GB && gb_sub) ? "Tap to ring Android phone"
            : "Android via Gadgetbridge";
     },
     [] {
       if (bt_peer == BT_PEER_GB && gb_sub) bt_find_phone(!find_phone_on);
     }},
    {"Forget phone", nullptr, 0xF2B8B5, [] { return dv_sub(DV_FORGET, "then forget Oriole on the phone", "Tap again to forget"); },
     [] { dv_tap(DV_FORGET); }},
};
static CardList &bt_list = cl_new("Bluetooth", BT_ROWS, sizeof(BT_ROWS) / sizeof(BT_ROWS[0]));
CL_SCREEN(BT_SCREEN, bt_list);
static const char BT_HOW[] = "Pair in Bluetooth, or Gadgetbridge";

static void open_tiles_settings();  // panels.h

// ---------- Settings ----------
static const CardRow SE_ROWS[] = {
    {"Clock face", "", 0xA8C7FA, [] { return "style, color, dials"; }, [] { oriole_nav_open(WATCHFACE_SCREEN); }},
    {"Tiles", IC_LIST, 0x8BE3B9, [] { return "order and visible tiles"; }, [] { open_tiles_settings(); }},
    {"Display", "", 0xFDD663, [] { return "brightness, always on, lock"; }, [] { oriole_nav_open(DISPLAY_SCREEN); }},
    {"Sound", "", 0xF6AEA9, [] { return "volume, microphone"; }, [] { oriole_nav_open(SOUND_SCREEN); }},
    {"Gemini", IC_GEMINI, 0xA8C7FA, [] { return "voice, language"; }, [] { oriole_nav_open(ASSISTANT_SET_SCREEN); }},
    {"Bluetooth", CL_BT, 0x8AB4F8, [] { return bt_state == BT_READY ? "Phone connected" : "Phone notifications"; },
     [] { oriole_nav_open(BT_SCREEN); }},
    {"Wi-Fi", CL_WIFI, 0x7FCFFF, [] { return "scan, saved, status"; }, [] { oriole_nav_open(WIFI_SCREEN); }},
    {"Weather", "", 0xFFB030, [] { return "units and locations"; }, [] { wxs_open(); }},
    {"Battery", "", 0x5CF08A, [] { return "level and history"; }, [] { oriole_nav_open(BATTERY_SCREEN); }},
    {"Device", "", 0xC9B6FF, [] { return "restart, turn off"; }, [] { oriole_nav_open(DEVICE_SCREEN); }},
};
static CardList &se_list = cl_new("Settings", SE_ROWS, sizeof(SE_ROWS) / sizeof(SE_ROWS[0]));

static void settings_build() {
  wi_item_rows[0] = {"Edit password", nullptr, SE_VALUE, [] { return "Enter new password"; },
                     [] {
                       if (wiu.edit_idx < 0 || wiu.edit_idx >= wiu.saved_n) return;
                       kb_open("Password", wiu.saved[wiu.edit_idx].pass, 64, true, wi_on_item_pass, true);
                     }};
  wi_item_rows[1] = {"Edit name", nullptr, SE_VALUE, [] { return "Rename network SSID"; },
                     [] {
                       if (wiu.edit_idx < 0 || wiu.edit_idx >= wiu.saved_n) return;
                       kb_open("Wi-Fi name", wiu.saved[wiu.edit_idx].ssid, 32, false, wi_on_item_ssid, false);
                     }};
  wi_item_rows[2] = {"Remove network", nullptr, 0xF2B8B5,
                     [] { return wiu.remove_at && millis() - wiu.remove_at < 3000 ? "Tap again to remove" : "Delete from saved list"; },
                     [] {
                       if (wiu.remove_at && millis() - wiu.remove_at < 3000) {
                         wifi_list_remove(wiu.edit_idx);
                         wi_ref_at = 0;
                         oriole_nav_back();
                       } else {
                         wiu.remove_at = millis() | 1;
                       }
                     }};
  cl_build(se_list), cl_build(wf_list), cl_build(dv_list), cl_build(wi_list), cl_build(asst_list), cl_build(bt_list);
  cl_build(wi_scan_list), cl_build(wi_saved_list), cl_build(wi_item_list), cl_build(wxs_list), cl_build(wxc_list);
}

// The device's restart or power-off, from loop(): first everything still waiting is saved
static void device_poll() {
  if (dv_do == DV_FORGET) return dv_do = DV_NONE, dv_asked = DV_NONE, bt_forget();
  if (!dv_do) return;
  settings_save_poll(true), cfg_ui_poll(true);
  LOG("device: %s\n", dv_do == DV_OFF ? "turning off" : "restarting");
  delay(300);  // the last frame ("Restarting...") shown, the log out
  if (dv_do == DV_RESTART) esp_restart();
  oriole_display_on(false);
  delay(100);
  uint8_t r = 0;  // AXP2101, register 0x10 (common configuration), bit 0: soft power-off
  OrioleI2c pmu = oriole_i2c(0x34);
  if (pmu && oriole_i2c_read(pmu, 0x10, &r, 1)) oriole_i2c_write(pmu, 0x10, r | 1);
  delay(1000);
  LOG("device: still on (the power chip did not answer)\n");
  dv_do = DV_NONE, oriole_display_on(true);
}

// To the face — both ways, as on the gallery list: down from the top edge or up from the bottom edge (only from the very
// edge: the rest of the screen scrolls the list)
CL_SCREEN(SETTINGS, se_list);
