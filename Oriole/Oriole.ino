// Oriole — a watch with a voice assistant, on its own UI library Oriole.
//
// Hold BOOT and talk, let go and the answer is spoken: Gemini Live over Wi-Fi (gemini.h — the engine, assistant.h —
// the screen and push-to-talk). Everything is set up from a web page over USB — Wi-Fi, the API key, the voice and
// the prompt, the weather cities, the clock — with a live log (web/controller.html in Chrome; the serial protocol —
// config.h).
//
// The home is the watch face (face.h): the date, a big clock (from the internet: net.h) and the weather pill (real
// weather from Open-Meteo: weather.h); a tap on the pill — the Weather screen right over the face (Fade; back — swipe
// up from the bottom edge). Swipe up on the face — the gallery (Fade), swipe down from its top edge — back to the face
// (oriole_nav_face); from any screen of the gallery — its own gesture to the face. Back on the face — next time the
// gallery starts from the top.
//
// The gallery — the WearKit carousel one to one: a Wear OS card list (TransformingLazyColumn: cards shrink and fade
// near the circle's edges, inertia, rubber past the ends), the time along the top arc (scrolls away), a scroll
// indicator on the right (fades after 2 s), a tap on a card — the Android 16 transition, back — swipe from the left
// edge following the finger. Its title is "Oriole". Three cards: "Assistant", "Weather" (weather.h), "Settings"
// (settings.h: "Watch face" — face.h, "Display" — display.h, "Sound" — sound.h, "Battery" — battery.h, "Device"). PWR locks the touch screen (display.h), a long press unlocks.
// Left alone, the watch dims to Always On and sleeps (power.h).
//
// What comes from where (lib/Oriole, docs/oriole.md): the list — oriole_list_*, transitions — oriole_nav_*, arcs — HI_ARC, the
// time along the arc — oriole_text_arc, sound and the microphones — oriole_audio_*, oriole_mic_*. Only what changed goes to
// the display: at rest no frames are drawn at all.
// Commands: face / face off (the face / the gallery), open N (0 Gemini, 1 Music, 2 Calendar, 3 Weather, 4 World clock, 5 Home,
// 6 Camera, 7 Timer, 8 Stopwatch, 9 Level, 10 Noise, 11 Games, 12 Settings), back, tap/press/
// swipe/drag/fling (an artificial finger); the controller's: cfg, set, status, time, wifi, weather, ai, ask, mic test,
// reboot; instruments — trace, rec, shot, prof, sys, log.
#pragma GCC optimize("O3", "fast-math")
#include <Oriole.h>
#include "src/oriole_assets.h"
#include "psram.h"   // psram_new: big UI state in PSRAM
#include "config.h"  // settings in flash; the web controller's serial protocol
#include "net.h"     // Wi-Fi on demand, the clock from the internet, HTTPS (before the short macros below: W, CX, DP)

#define W 466
#define CX 233.0f
#define DP 2.0f  // 1 Wear OS dp ≈ 2 pixels on this display
// Colors — matching AmoledWear
#define TEXT 0xFFF8EE     // warm white
#define DIM 0x9E9E9E      // secondary
#define CARD_HI 0x2E3034  // button (surfaceContainerHigh)

static OrioleSpringK K_M3_DEFAULT, K_PRESS, K_RELEASE, K_SC_VIS, K_PAGER;
struct Press {  // button press state (see press_update below)
  OrioleSpring s;
  bool going_down;
};

// Text centered vertically by glyph midpoint (mid — oriole_text_mid) at (x, y), matching WearKit (text_center).
// on — surface it sits on (solid card, circle, or &oriole_black): glyph edges use precomputed colors without blending
static void text_mid(OrioleItem &it, const OrioleFont &f, const char *s, float mid, float x, float y, float sc,
                     uint32_t color, float alpha, const OrioleItem *on) {
  it.kind = HI_TEXT, it.font = &f, it.text = s, it.align = 1, it.color = color, it.on_black = false, it.on = on;
  it.x = x, it.y = y + (f.line / 2.0f - mid) * sc, it.scale = sc, it.alpha = alpha;
}
// Text left-aligned at x, with baseline at y
static void text_base(OrioleItem &it, const OrioleFont &f, const char *s, float x, float y, float sc, uint32_t color,
                      float alpha, const OrioleItem *on) {
  it.kind = HI_TEXT, it.font = &f, it.text = s, it.align = 0, it.color = color, it.on_black = false, it.on = on;
  it.x = x, it.y = y + (f.line / 2.0f - f.ascent) * sc, it.scale = sc, it.alpha = alpha;
}

// ---------- Press animation (matching Wear OS buttons: RoundButton.kt) ----------
// 0 — released, 1 — pressed. Press uses a very fast spring (fast x 9); release is slower with slight overshoot.
// Even a short tap plays the press down to at least 0.75 before releasing so the press is always visible
static void press_update(Press &p, bool held, float dt, const OrioleSpringK &k_down = K_PRESS) {
  if (held) p.going_down = true;
  else if (p.going_down && p.s.x >= 0.75f) p.going_down = false;
  p.s.target = p.going_down ? 1 : 0;
  oriole_spring_run(p.s, p.going_down ? k_down : K_RELEASE, dt);
}

// ---------- Cards ----------
struct Entry {
  const char *title, *sub, *icon;  // icon — Font Awesome (ic24 font)
  uint32_t color;
};
static const char IC_CLOCK[] = "clock", IC_WATCH[] = "stopwatch", IC_LIST[] = "list", IC_TIMER[] = "timer";  // drawn
static const char IC_GEMINI[] = "gemini", IC_LEVEL[] = "level", IC_GAMES[] = "games";  // drawn too
static const char IC_CAL[] = "calendar", IC_HOME[] = "home", IC_CAM[] = "camera";
static const Entry ENTRIES[] = {  // in the order of APP_SCREENS (below the includes)
    {"Gemini", "hold BOOT to talk", IC_GEMINI, 0xA8C7FA},
    {"Music", "what plays on your phone", "\uf001", 0xF28B82},
    {"Calendar", "the next 7 days", IC_CAL, 0x8AB4F8},
    {"Weather", "now and hourly", "\uf185", 0xFFB030},
    {"World clock", "your cities", IC_CLOCK, 0x7FCFFF},
    {"Home", "Home Assistant", IC_HOME, 0xFFB74D},
    {"Camera", "the phone's shutter", IC_CAM, 0xE8EAED},
    {"Timer", "with an alarm", IC_TIMER, 0xFFC56B},
    {"Stopwatch", "to the hundredth", IC_WATCH, 0xF6AEA9},
    {"Level", "tilt to see", IC_LEVEL, 0x8BE3B9},
    {"Noise", "how loud it is", "\uf130", 0xFDD663},
    {"Games", "nine to play", IC_GAMES, 0xF7A8C4},
    {"Settings", "face, sound, Wi-Fi", "\uf013", 0xA8C7FA},
};
#define N_ENTRIES (int)(sizeof(ENTRIES) / sizeof(ENTRIES[0]))

// ---------- Menu: card list ----------
#define M_ITEM_H 104.0f  // button with subtitle: 52 dp
#define M_ITEM_W 410.0f
#define M_HEAD_H 64.0f
#define TT_R 219.0f      // radius of the top arc time glyph midpoint (2 dp from edge)
static OrioleList menu;
static Press m_press[N_ENTRIES];
static int m_armed = -1, open_req = -1, cur;  // cur — currently opened item
static volatile int cmd_open = -1;
static float ui_lock;              // lock state (display.h): 0..1 — top time fades over first half, then lock shows
static int pw_bright = -1;         // Always On (power.h): panel brightness in AOD (-1 — display.h controls it)
static bool pw_keep_lit;           // dimming into Always On or already in it: don't turn panel off at 0 brightness
static OrioleMask tt_mask;           // top time baked along the arc into a mask (once per minute)
static float tt_x, tt_y, mid_head, mid_icon, mid_time;
static char time_str[8] = "--:--";
static int clock_h = -1, clock_m = -1;
static OrioleItem m_head;

// Reusable Wear OS scroll chrome: curved top time (ScrollAway) + right-side arc ScrollIndicator
struct ListChrome {
  float tt_k = 1;                // top time: 1 — in place, 0 — scrolled away (ScrollAway)
  OrioleSpring sc_pos, sc_vis;   // scroll indicator: position + visibility (fades after 2 s idle)
  uint32_t sc_idle_ms;
  bool sc_seen;
  OrioleItem time_it, sc[3];
};
static ListChrome m_chrome;

static void lc_enter(struct ListChrome &c) {
  c.tt_k = 1;
  oriole_spring_set(c.sc_pos, 0), oriole_spring_set(c.sc_vis, 0);
  c.sc_idle_ms = oriole_ms(), c.sc_seen = true;
}

static void lc_update(struct ListChrome &c, const OrioleList &l, float dt) {
  // Top time scrolls away and shrinks over the first 36 dp of scroll (ScrollAway: 24 dp shift, down to 0.5)
  c.tt_k = 1 - oriole_clamp01((l.top - l.scroll) / (36 * DP));
  const bool scrollable = l.top - oriole_list_min(l) > 1;
  c.sc_pos.target = oriole_list_progress(l);
  oriole_spring_run(c.sc_pos, K_M3_DEFAULT, dt);
  if (scrollable && (l.moving || oriole_finger.owner == &l)) c.sc_idle_ms = oriole_ms(), c.sc_seen = true;
  c.sc_vis.target = scrollable && c.sc_seen && (oriole_ms() - c.sc_idle_ms < 2000);
  oriole_spring_run(c.sc_vis, K_SC_VIS, dt);
}

static void lc_layout(struct ListChrome &c, const OrioleList &l, const OrioleView &v) {
  // Curved time along top arc: shifts up 24 dp on scroll, shrinks and fades to 0.5, then disappears
  // (mask baked once per minute; scaled from top center)
  const float k = 0.5f + 0.5f * c.tt_k, top = tt_y - 24 * DP * (1 - c.tt_k), left = CX - (CX - tt_x) * k;
  c.time_it.kind = HI_MASK, c.time_it.mask = &tt_mask, c.time_it.color = 0xC6C6C6, c.time_it.on_black = true;
  c.time_it.on = &oriole_black;
  c.time_it.x = left + tt_mask.w * k / 2, c.time_it.y = top + tt_mask.h * k / 2, c.time_it.scale = k;
  c.time_it.alpha = c.tt_k > 0.02f && tt_mask.bits ? k * (1 - oriole_clamp01(ui_lock * 2)) : 0;
  oriole_view_commit(c.time_it, v);
  // Right-side scroll indicator (ScrollIndicator): 50 dp arc track, thumb 0.3..0.7 of length, 3 dp gaps,
  // 6 dp stroke width, rounded caps
  const float r = 233 - 2 * DP - 3 * DP, len = 50 * DP / r, gap = (6 + 3) * DP / r;
  const float a0 = ORIOLE_PI / 2 - len / 2, size = len * constrain(oriole_list_visible(l), 0.3f, 0.7f);
  const float t0 = a0 + (len - size) * oriole_clamp01(c.sc_pos.x), t1 = t0 + size;
  const float a = c.sc_vis.x > 0.01f ? c.sc_vis.x : 0;
  const float from[3] = {a0, t1 + gap, t0}, to[3] = {t0 - gap, a0 + len, t1};  // track before, track after, thumb
  for (int i = 0; i < 3; i++) {
    OrioleItem &it = c.sc[i];
    it.kind = HI_ARC, it.x = CX, it.y = CX, it.r = r, it.w = 6 * DP, it.scale = 1, it.a0 = from[i], it.a1 = to[i];
    it.color = i == 2 ? 0xC6C6C6 : 0x333333, it.on_black = true, it.alpha = from[i] < to[i] ? a : 0;
    oriole_view_commit(it, v);
  }
}

static void lc_draw(struct ListChrome &c) {
  oriole_item_draw(c.time_it);
  for (auto &it : c.sc) oriole_item_draw(it);
}
struct MenuDrawn {  // the cards' items, in PSRAM: internal RAM is for Wi-Fi and Bluetooth
  OrioleItem it[N_ENTRIES][12];
  OrioleItem bg[N_ENTRIES], disc[N_ENTRIES], icon[N_ENTRIES], title[N_ENTRIES], sub[N_ENTRIES];
};
static MenuDrawn &m_drawn = psram_new<MenuDrawn>();
static OrioleItem (&m_bg)[N_ENTRIES] = m_drawn.bg, (&m_disc)[N_ENTRIES] = m_drawn.disc, (&m_icon)[N_ENTRIES] = m_drawn.icon;
static OrioleItem (&m_title)[N_ENTRIES] = m_drawn.title, (&m_sub)[N_ENTRIES] = m_drawn.sub;

// An icon drawn with rings and lines (IC_*), on the card's disc (its color: bg); a = 0 hides it. 12 items
static void drawn_icon(OrioleItem *it, const char *kind, float x, float y, float s, float a, const OrioleView &v,
                       uint32_t bg = 0) {
  const uint32_t c = 0x1B1B1F;
  for (int i = 0; i < 12; i++) it[i].kind = HI_LINE, it[i].color = c, it[i].color2 = c, it[i].scale = 1, it[i].alpha = 0;
  auto line = [&](OrioleItem &l, float x0, float y0, float x1, float y1, float hw) {
    l.kind = HI_LINE, l.x = x + x0 * s, l.y = y + y0 * s, l.w = x + x1 * s, l.h = y + y1 * s, l.r = hw * s, l.alpha = a;
  };
  auto ring = [&](OrioleItem &r, float cx, float cy, float rr) {
    r.kind = HI_RING, r.x = x + cx * s, r.y = y + cy * s, r.r = rr * s, r.w = 3.5f * s, r.v = 1, r.alpha = a;
  };
  if (kind == IC_CLOCK) ring(it[0], 0, 0, 12), line(it[1], 0, 0, 0, -7, 1.8f), line(it[2], 0, 0, 6, 0, 1.8f);
  else if (kind == IC_WATCH)
    ring(it[0], 0, 2, 11), line(it[1], 0, 2, 4, -3, 1.6f), line(it[2], 0, -12, 0, -15, 2.4f),
        line(it[3], 9, -7, 11, -9, 1.8f);
  else if (kind == IC_TIMER)  // an hourglass
    line(it[0], -8, -12, 8, -12, 1.8f), line(it[1], -8, 12, 8, 12, 1.8f), line(it[2], -6, -11, 6, 11, 1.8f),
        line(it[3], 6, -11, -6, 11, 1.8f);
  else if (kind == IC_GEMINI)  // Gemini's sparkle: four narrow spikes, three strokes each
    for (int d = 0; d < 4; d++) {
      const float dx = d == 1 ? 1 : d == 3 ? -1 : 0, dy = d == 0 ? -1 : d == 2 ? 1 : 0, L = 13, wd = 3.2f;
      line(it[d * 3], -dy * wd, dx * wd, dx * L, dy * L, 1.7f), line(it[d * 3 + 1], dy * wd, -dx * wd, dx * L, dy * L, 1.7f);
      line(it[d * 3 + 2], 0, 0, dx * L, dy * L, 2.4f);
    }
  else if (kind == IC_LEVEL)  // a ring, its crosshair and the bubble off center
    ring(it[0], 0, 0, 12), line(it[1], -6, 0, 6, 0, 1.2f), line(it[2], 0, -6, 0, 6, 1.2f), line(it[3], 4, -3, 4, -3, 4.5f);
  else if (kind == IC_GAMES) {  // a die: a dark square with four dots in the disc's color
    it[0].kind = HI_RRECT, it[0].x = x, it[0].y = y, it[0].w = 24 * s, it[0].h = 24 * s, it[0].r = 6 * s, it[0].alpha = a;
    for (int i = 0; i < 4; i++) {
      OrioleItem &d = it[1 + i];
      d.kind = HI_CIRCLE, d.x = x + (i % 2 ? 5.5f : -5.5f) * s, d.y = y + (i / 2 ? 5.5f : -5.5f) * s, d.r = 2.6f * s;
      d.color = bg, d.alpha = a;
    }
  } else if (kind == IC_CAL) {  // a page: the dark sheet, its lighter face, two rings on top
    it[0].kind = HI_RRECT, it[0].x = x, it[0].y = y + 1 * s, it[0].w = 24 * s, it[0].h = 22 * s, it[0].r = 4 * s;
    it[0].alpha = a;
    it[1].kind = HI_RRECT, it[1].x = x, it[1].y = y + 4 * s, it[1].w = 18 * s, it[1].h = 11 * s, it[1].r = 2 * s;
    it[1].color = bg, it[1].alpha = a;
    line(it[2], -6, -13, -6, -8, 1.8f), line(it[3], 6, -13, 6, -8, 1.8f);
  } else if (kind == IC_HOME) {  // a roof and a house with a door
    line(it[0], -12, -1, 0, -12, 2.2f), line(it[1], 0, -12, 12, -1, 2.2f);
    it[2].kind = HI_RRECT, it[2].x = x, it[2].y = y + 5 * s, it[2].w = 18 * s, it[2].h = 14 * s, it[2].r = 2 * s;
    it[2].alpha = a;
    it[3].kind = HI_RRECT, it[3].x = x, it[3].y = y + 8 * s, it[3].w = 6 * s, it[3].h = 9 * s, it[3].r = 1.5f * s;
    it[3].color = bg, it[3].alpha = a;
  } else if (kind == IC_CAM) {  // a body, its bump, the lens
    it[0].kind = HI_RRECT, it[0].x = x, it[0].y = y + 2 * s, it[0].w = 26 * s, it[0].h = 18 * s, it[0].r = 4 * s;
    it[0].alpha = a;
    it[1].kind = HI_RRECT, it[1].x = x - 4 * s, it[1].y = y - 8 * s, it[1].w = 10 * s, it[1].h = 6 * s, it[1].r = 2 * s;
    it[1].alpha = a;
    it[2].kind = HI_CIRCLE, it[2].x = x, it[2].y = y + 2 * s, it[2].r = 6 * s, it[2].color = bg, it[2].alpha = a;
    it[3].kind = HI_CIRCLE, it[3].x = x, it[3].y = y + 2 * s, it[3].r = 3 * s, it[3].alpha = a;
  } else if (kind == IC_LIST)
    for (int i = 0; i < 3; i++) line(it[i], -10, -8 + 8 * i, 10, -8 + 8 * i, 1.8f);
  for (int i = 0; i < 12; i++) oriole_view_commit(it[i], v);
}

// Returned to the watch face (oriole_nav_face calls home's enter): next time the gallery starts from the top
static void menu_enter() {
  oriole_list_reset(menu);
  m_armed = -1;
  lc_enter(m_chrome);
  for (auto &p : m_press) oriole_spring_set(p.s, 0), p.going_down = false;
}

static void menu_update(float dt) {
  OrioleFinger &f = oriole_finger;
  oriole_list_update(menu, dt);
  // Press on a card — play press animation; release — open
  if (f.pressed) {
    const int i = f.owner ? -1 : oriole_list_hit(menu, f.y0);  // a touch a banner took (ancs) is not a card's
    m_armed = i >= 1 ? i - 1 : -1;
    if (m_armed >= 0 && fabsf(f.x0 - CX) > M_ITEM_W / 2 * menu.fx[i].s) m_armed = -1;
  }
  if (f.dragging) m_armed = -1;
  if (f.tap && m_armed >= 0) open_req = m_armed;
  for (int i = 0; i < N_ENTRIES; i++) press_update(m_press[i], i == m_armed && f.down, dt);
  if (!f.down) m_armed = -1;
  lc_update(m_chrome, menu, dt);
}

static void menu_layout(const OrioleView &v) {
  const OrioleListFx &h = menu.fx[0];
  if (menu.moving && v.a > 0 && v.s >= 0.999f) oriole_subpixel = true;  // list moving — subpixel text to avoid jitter
  text_mid(m_head, t_title, "Oriole", mid_head, CX, h.top + M_HEAD_H / 2, 1, TEXT, h.a_bg, &oriole_black);
  m_head.on_black = true;
  oriole_view_commit(m_head, v);
  for (int k = 0; k < N_ENTRIES; k++) {
    const OrioleListFx &f = menu.fx[k + 1];
    const Entry &d = ENTRIES[k];
    const bool vis = oriole_list_item_visible(menu, k + 1);
    const float s = f.s, h = M_ITEM_H * s, w = M_ITEM_W * s, x0 = CX - w / 2, y0 = f.top;
    const float p = oriole_clamp01(m_press[k].s.x), ac = vis ? f.a_c : 0, ix = x0 + 56 * s, iy = y0 + h / 2;
    // Background: pressed button reduces corner radius (shape "squeezes": 26 dp -> 18 dp)
    OrioleItem &bg = m_bg[k];
    bg.kind = HI_RRECT, bg.x = CX, bg.y = y0 + h / 2, bg.w = M_ITEM_W, bg.h = M_ITEM_H, bg.scale = s;
    bg.r = 52 + (36 - 52) * p, bg.color = CARD_HI, bg.alpha = vis ? f.a_bg : 0, bg.on_black = true;
    // Icon disc — opaque over the card; icon and text use content alpha
    OrioleItem &dc = m_disc[k];
    dc.kind = HI_CIRCLE, dc.x = ix, dc.y = iy, dc.r = 32, dc.scale = s, dc.color = d.color, dc.alpha = ac;
    dc.on_black = true;
    const bool drawn = d.icon == IC_CLOCK || d.icon == IC_WATCH || d.icon == IC_LIST || d.icon == IC_TIMER ||
                       d.icon == IC_GEMINI || d.icon == IC_LEVEL || d.icon == IC_GAMES || d.icon == IC_CAL ||
                       d.icon == IC_HOME || d.icon == IC_CAM;
    text_mid(m_icon[k], ic24, drawn ? "" : d.icon, mid_icon, ix, iy, s, 0x1B1B1F, ac, &dc);
    drawn_icon(m_drawn.it[k], drawn ? d.icon : "", ix, iy, s, drawn ? ac : 0, v, d.color);
    text_base(m_title[k], t24, d.title, x0 + 104 * s, y0 + 46 * s, s, TEXT, ac, &bg);
    text_base(m_sub[k], t20, d.sub, x0 + 104 * s, y0 + 80 * s, s, DIM, ac, &bg);
    oriole_view_commit(bg, v), oriole_view_commit(dc, v), oriole_view_commit(m_icon[k], v);
    oriole_view_commit(m_title[k], v), oriole_view_commit(m_sub[k], v);
  }
  lc_layout(m_chrome, menu, v);
}

static void menu_draw() {
  oriole_item_draw(m_head);
  for (int k = 0; k < N_ENTRIES; k++) {
    oriole_item_draw(m_bg[k]), oriole_item_draw(m_disc[k]), oriole_item_draw(m_icon[k]);
    oriole_item_draw(m_title[k]), oriole_item_draw(m_sub[k]);
    for (auto &it : m_drawn.it[k]) oriole_item_draw(it);
  }
  lc_draw(m_chrome);
}

// Top time: when the minute changes, re-bake along the arc
static void clock_tick() {
  static uint32_t checked;
  if (oriole_ms() - checked < 250 || !oriole_clock_valid()) return;
  checked = oriole_ms();
  const time_t now = time(nullptr);
  struct tm t;
  localtime_r(&now, &t);
  static bool c24 = cfg.clock24;
  if (t.tm_min == clock_m && t.tm_hour == clock_h && c24 == cfg.clock24) return;
  c24 = cfg.clock24;
  clock_h = t.tm_hour, clock_m = t.tm_min;
  snprintf(time_str, sizeof(time_str), "%d:%02d", cfg.clock24 ? clock_h : clock_h % 12 ? clock_h % 12 : 12, clock_m);
  oriole_text_arc(tt_mask, t24, time_str, mid_time, TT_R, 0, false, 1, &tt_x, &tt_y);
}

static void menu_build() {
  float heights[N_ENTRIES + 1];
  heights[0] = M_HEAD_H;
  for (int i = 0; i < N_ENTRIES; i++) heights[i + 1] = M_ITEM_H;
  // Bottom of the last card at the end of the list is 333 (same as with a bottom edge button under it)
  oriole_list_init(menu, heights, N_ENTRIES + 1, 64, 333, true);
  mid_head = oriole_text_mid(t_title, "Oriole");
  mid_icon = oriole_text_mid(ic24, ENTRIES[1].icon);  // all icons share one midpoint (as in WearKit)
  mid_time = oriole_text_mid(t24, "0123456789");
  oriole_text_arc(tt_mask, t24, time_str, mid_time, TT_R, 0, false, 1, &tt_x, &tt_y);
}

static volatile bool pw_active_flag = true;  // power.h: true only while PW_ACTIVE (defers background Wi-Fi in idle)
static void bt_set_night_pause(bool on);     // ancs.h: pause BLE during Night Mode idle for true light sleep

#include "calendar.h"   // the next 7 days from a private iCal link (read with the weather)
#include "weather.h"    // Weather screen (from design/weather_mockup.webp), live data from Open-Meteo
#include "face.h"       // watch face (from design/face_mockup.webp)
#include "display.h"    // Display screen: brightness, Always On, timeout, PWR lock
#include "sound.h"      // the Sound screen: volume, the microphone's gain
#include "battery.h"    // Battery screen: level, charging, 24h chart; history stored in flash
#include "history.h"    // the assistant's last answers, kept in flash (LittleFS)
#include "gemini.h"     // the assistant's engine: Gemini Live over a WebSocket
#include "power.h"      // Always On and sleep: dims to AOD / sleeps after idle timeout
#include "assistant.h"  // the Assistant screen, push-to-talk on BOOT
#include "ancs.h"       // iPhone notifications over Bluetooth LE (ANCS)
#include "keyboard.h"   // reusable Wear OS T9 multi-tap keyboard screen
#include "settings.h"   // Settings: Watch face, Display, Sound, Assistant, Wi-Fi, Weather, Battery, Device; storage in flash
#include "apps.h"       // Notifications, Music, History, World clock, Timer, Stopwatch; the face's iPhone bits
#include "games.h"      // Level and the games
#include "home.h"       // Home Assistant
#include "noise.h"      // the Noise app
#include "panels.h"     // beside the face: Quick settings (down from the top), Tiles (left)
#include "status.h"     // the controller's `status`; reactions to changed settings

// ---------- Frame ----------
// Return-to-face gesture matches how each screen moves: pager with dots (Weather) — swipe up from bottom edge, same
// as returning from Weather over the face; Settings — both edges (down from top 90 px, up from bottom 70 px), the rest
// scrolls the list; Assistant — both; the gallery itself — only down from the top edge
static const OrioleScreen MENU = {menu_enter, menu_update, menu_layout, menu_draw};
static const OrioleScreen *const APP_SCREENS[N_ENTRIES] = {
    &ASSISTANT,     &MUSIC_SCREEN,     &CALENDAR_SCREEN, &WEATHER,      &WORLD_SCREEN, &HOME_SCREEN,
    &CAMERA_SCREEN, &TIMER_SCREEN,     &STOPWATCH_SCREEN, &LEVEL_SCREEN, &NOISE_SCREEN, &GAMES_SCREEN, &SETTINGS};
static const OrioleScreen FACE = {nullptr, face_update, [](const OrioleView &v) { face_layout(v), face_pick_layout(v); },
                                face_draw};

// Temporary bottom overlay after the first swipe-up inside an app (second swipe-up returns to watch face)
static OrioleItem hh_bg, hh_ch[2], hh_txt;
static float hh_mid;

static void home_hint_overlay_layout() {
  const float h = oriole_nav_home_hint();
  const float a = h > 0.01f ? h : 0;
  const float dy = 34.0f * (1 - h);
  if (!hh_mid) hh_mid = oriole_text_mid(t20, "Swipe up again");
  hh_bg.kind = HI_EDGE, hh_bg.x = CX, hh_bg.y = CX + dy, hh_bg.r = 229.0f, hh_bg.h = 72.0f, hh_bg.w = 268.0f;
  hh_bg.v = 24.0f, hh_bg.scale = 1, hh_bg.color = 0x252A34, hh_bg.alpha = a, hh_bg.on_black = false;
  oriole_item_commit(hh_bg);
  const float cy = 409.0f + dy;
  hh_ch[0].kind = HI_LINE, hh_ch[0].x = CX - 9, hh_ch[0].y = cy + 5, hh_ch[0].w = CX, hh_ch[0].h = cy - 2;
  hh_ch[1].kind = HI_LINE, hh_ch[1].x = CX, hh_ch[1].y = cy - 2, hh_ch[1].w = CX + 9, hh_ch[1].h = cy + 5;
  for (auto &c : hh_ch) {
    c.r = 2.0f, c.scale = 1, c.color = 0xA8C7FA, c.alpha = a, c.on_black = false;
    oriole_item_commit(c);
  }
  text_mid(hh_txt, t20, "Swipe up again", hh_mid, CX, 431.0f + dy, 1, 0xF1F3F4, a, &hh_bg);
  oriole_item_commit(hh_txt);
}

static void home_hint_overlay_draw() {
  oriole_item_draw(hh_bg);
  oriole_item_draw(hh_ch[0]), oriole_item_draw(hh_ch[1]);
  oriole_item_draw(hh_txt);
}

static void update(float dt) {
  oriole_finger_update();  // sample finger once per frame, at the start
  timer_tick();          // the timer rings (and wakes the board) — before power_tick sees the wake
  notif_tick();          // a new notification: the screen on, a ding
  call_tick();           // incoming call / Find Oriole: wake & ring before power_tick
  noise_tick();          // the Noise screen gone: the mics off
  power_tick(dt);        // Always On and sleep — before watch face so AOD digits update without rolling
  assistant_tick(dt);    // BOOT held — talking (after power_tick: BOOT wakes the board there first)
  clock_tick();
  face_tick(dt);  // time, date, and watch face animations — every frame, even when covered by the gallery
  display_tick(dt);     // smooth brightness and lock state — everywhere
  if (pw_mode == PW_AOD) return power_layout();  // Always On: dim date and time only
  if (pw_mode == PW_DARK) return;                // Screen Off: nothing to lay out
  if (cmd_open >= 0) open_req = cmd_open, cmd_open = -1;
  // A long press in Quick settings (panels.h): it closes; then Notifications over the face, or Settings and its page
  if (qs_goto_app == -3) {
    if (oriole_nav_on_face()) oriole_nav_face_open(NOTIF_FACE_SCREEN, ORIOLE_FX_ZOOM, CX, 40, 240, 80), qs_goto_app = -2;
  } else if (qs_goto_app > -2) {
    if (oriole_nav_on_face() && !oriole_nav_at_home()) oriole_nav_to_face(false);
    if (oriole_nav_at_home()) {
      int app = qs_goto_app;
      for (int i = 0; app < 0 && i < N_ENTRIES; i++)
        if (APP_SCREENS[i] == &SETTINGS) app = i;
      open_req = app, qs_goto_app = -2;
    }
  } else if (qs_goto_page && oriole_nav_open(*qs_goto_page)) qs_goto_page = nullptr;  // once Settings is in place
  if (open_req >= 0 && oriole_nav_at_home()) {  // open: Android 16 transition
    cur = open_req;
    oriole_nav_open(*APP_SCREENS[cur]);
  }
  open_req = -1;
  call_overlay_update(dt);  // full-screen incoming call / Find Oriole overlay: takes priority over everything
  banner_update(dt);        // a notification's banner: before the screens, a tap on it is its own
  oriole_nav_update(dt);    // swipes to face and back, transitions, screen update and layout
  display_overlay_layout();    // lock hint — above everything
  assistant_overlay_layout();  // the assistant's dot, on the other screens
  home_hint_overlay_layout();  // two-phase swipe-up bottom overlay
  banner_layout();             // a new notification, over everything
  call_overlay_layout();       // incoming call / Find Oriole, above everything
}

static void draw() {  // both cores, each drawing its half of a strip of rows
  if (pw_mode == PW_AOD) return power_draw();
  if (pw_mode == PW_DARK) return;
  oriole_nav_draw();
  display_overlay_draw();
  assistant_overlay_draw();
  home_hint_overlay_draw();
  banner_draw();
  call_overlay_draw();
}

void setup() {
  setenv("TZ", "UTC0", 1), tzset();  // until the time zone is known (net.h)
  cfg_load();  // the controller's settings — from flash, before anything uses them
  K_M3_DEFAULT = oriole_spring(ORIOLE_M3_DEFAULT);
  K_PRESS = oriole_spring(0.222f / 3, 0.70f);  // press: 3x faster than expressive fast (stiffness x 9)
  K_RELEASE = oriole_spring(ORIOLE_M3X_SLOW);    // release: slow with slight overshoot
  K_SC_VIS = oriole_spring(oriole_stiff(400), 1);
  K_PAGER = oriole_spring(ORIOLE_M3_PAGER);
  menu_build();
  weather_build();
  settings_load();  // load brightness from flash
  face_build();
  display_build();
  battery_load();   // load battery history from flash
  battery_build();
  assistant_build();
  sound_build();
  keyboard_build();
  settings_build();
  apps_build();
  games_build();
  home_begin();          // Home Assistant: its list and its task
  panels_build();
  noise_build();
  oriole_nav_begin(MENU);  // home is the menu; `back` command returns
  oriole_nav_face(FACE);   // watch face underneath: starts here
  oriole_command("open", [](const char *a) { cmd_open = constrain(atoi(a), 0, N_ENTRIES - 1), oriole_wake_notify(); });
  OrioleConfig cfg;
  cfg.name = "Oriole";
  cfg.brightness = dp_start_level();
  cfg.buffers = 2;  // two DMA strips, not three: 15 KB of internal RAM back for Bluetooth (double buffering still); saved brightness (or minimum if locked) from frame 1
  oriole_begin(update, draw, cfg);
  power_build();
  config_commands();     // cfg, set, reboot
  net_begin();
  hist_begin();
  bt_apply();            // Bluetooth (the bt_on setting): the net task starts it once Wi-Fi is off; history file on LittleFS ("ffat"); Wi-Fi for clock/weather
  weather_net_begin();   // Open-Meteo, every wx_every minutes
  ai_begin();            // the assistant: speaker and mic, the session task; commands ai, ask, mic
  status_begin();
  Serial.println("setup done");
}

void loop() {
  oriole_loop();
  settings_save_poll();  // save brightness to flash (outside frame task)
  cfg_ui_poll();         // settings changed on the watch (Watch face, Sound) — into flash
  device_poll();         // Settings -> Device: restart, turn off
  battery_poll();
  bt_poll();             // an ANCS request the phone never answered
  tilt_poll();           // the accelerometer, while Level or a game is up
  games_save_poll();     // save a new best score to flash (battery polled every 5 s, history to flash)
}
