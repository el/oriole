// weather.h — the "Weather" screen, laid out 1:1 like design/weather2_mockup.webp (the Pixel Watch weather tile):
// the city, the current weather icon with the temperature and today's high and low, and a dark pill with the next three
// hours (icon and time). Real weather from Open-Meteo (no key needed; at the bottom of this file): one page per city
// of the wx_cities setting (up to four, "Name" or "Name, Country" or "lat,lon", separated by ";"), every wx_every
// minutes (30) and when the cities change; page 0 is also the face's pill. Instead of the mockup's icon at the top — our clock along the top edge, as on the gallery;
// the weather icons are ours (assets/gen_icons.py), sized like the mockup's. Four pages — four cities — slide
// sideways exactly like the gallery's "Pages": the leaving page shrinks to its edge and dims, the dot at the bottom
// stretches like a worm. Page 0 is "here": the same weather as the watch face shows (the face changes it).
//
// Opened from the gallery (back — swipe from the left edge) or by a tap on the face's weather pill (back — swipe up
// from the bottom edge: the dots lift and the current one stretches up after the finger; oriole_nav_face_open).
//
// Everything sits on black and nothing moves at rest, so Oriole sends nothing to the display after the screen
// has been drawn once. Positions are measured from the mockup (screen circle 1229 px -> 466 px, scale 0.3792), in
// board pixels: text by the middle of its letters (oriole_text_mid) and by its ink — centered or right-aligned, as
// the mockup shows it, whatever the side bearings of the digits (wx_ink_x); icons by their centers. Font sizes come
// from the letter heights, weights from the amount of "ink" (assets/oriole.conf). The whole screen is then drawn
// WX_SCALE times larger around the screen center (asked for: closer to the edges); fonts and icons are made at that
// size, not stretched at runtime.
// Included from Oriole.ino after the shared helpers (TEXT, the baked clock mask tt_mask, K_PAGER).

#define WX_WHITE 0xF9F9F9
#define WX_LO 0xA2A2A2   // today's low: gray
#define WX_PILL 0x2E3132 // the hourly pill
#define WX_PAGES 12
#define WX_HOURS 3

enum : uint8_t { WX_PARTLY, WX_SUN, WX_CLOUD, WX_RAIN };
struct WxDay {
  int8_t now, hi, lo;
  uint8_t kind;
  uint8_t hour_kind[WX_HOURS];  // this hour and the next two
  int32_t utc_off;               // the place's UTC offset, s (the World clock, apps.h)
  bool off_ok;
  // The week (the Forecast screen, apps.h): today and six more days; sunrise and sunset today, minutes after 0:00
  uint8_t days, wk_kind[7];
  int8_t wk_hi[7], wk_lo[7];
  int16_t rise, set;  // −1 — not known
};
// What the pages show (the frame task's copy; the fetch task fills wx_next and bumps wx_next_ver)
static int wx_n = 1;                  // pages: one per city (1..WX_PAGES)
static WxDay wx_days[WX_PAGES];
static bool wx_ok[WX_PAGES];          // has data (else "--")
static char wx_city_name[WX_PAGES][32] = {"Weather"};
static const OrioleImage *const WX_BIG[4] = {&img_wx, &img_wsun, &img_wcloud, &img_wrain};
static const OrioleImage *const WX_SM[4] = {&img_wx_sm, &img_wsun_sm, &img_wcloud_sm, &img_wrain_sm};

#define WX_SCALE 1.2f  // the screen is 1.2x the mockup (keep in sync with oriole.conf and WX2_SCALE in gen_icons.py)
// Mockup coordinates -> screen, scaled around the screen center; sizes — just times WX_SCALE
static inline float wsc(float v) {
  return CX + (v - CX) * WX_SCALE;
}
// The whole page up by WX_LIFT: from the city to the bottom of the pill it was 12 px below the circle's center (and
// 29 px above the page dots against 54 px under the clock); now it is centered and the gaps above and below are even
#define WX_LIFT 12.0f
// Mockup measurements, board px
#define WX_CITY_X wsc(234.6f)            // ink center of the city
#define WX_CITY_Y (wsc(115.4f) - WX_LIFT)  // middle of its letters
// The row "icon — temperature — high/low" (the user's rules): the temperature's digits are exactly at the screen
// center, in cells of one width (tabular: 1 or 8 — nothing moves; the degree sign hangs after them, as on the
// mockup); two lines along the top and the bottom of the digits — the icon of any kind fills the space between them
// (gen_icons.py makes each one exactly as tall as the digits), the high's top is on the upper line, the low's bottom on
// the lower one; from the icon's rightmost pixel to the digits — the gap plus the degree sign's width, from the degree
// sign to the high/low — the gap: around the digits themselves both sides are equal
#define WX_ROW_GAP (27.0f * WX_SCALE)  // the mockup's gap between its icon and its temperature
#define WX_ICON_NEAR 0.7f  // the icon side: (gap + degree sign) × 0.7 — the full one looked too far (picked on the board)
#define WX_NOW_Y (wsc(195.95f) - WX_LIFT)  // middle of the temperature's digits
#define WX_PILL_X wsc(232.7f)   // the pill: center and size (a capsule; its ends are 15 px from the screen edge)
#define WX_PILL_Y (wsc(314.45f) - WX_LIFT)
#define WX_PILL_W (293.2f * WX_SCALE)
#define WX_PILL_H (136.9f * WX_SCALE)
#define WX_HICON_Y (wsc(299.85f) - WX_LIFT)  // hourly icons: centers
#define WX_HTIME_Y (wsc(346.1f) - WX_LIFT)   // hourly times: middle of the letters
static const float WX_COL[WX_HOURS] = {147.8f, 233.3f, 317.65f};  // hourly columns, mockup px (icons and times share them)

struct WxPage {
  char now[8], hi[8], lo[8];
  OrioleRoll t_now;  // the temperature: tabular digits, a new value rolls in
  OrioleItem city, icon, t_hi, t_lo, pill, hicon[WX_HOURS], htime[WX_HOURS];
};
struct WxPages {
  WxPage p[WX_PAGES];
};
static WxPage (&wxp)[WX_PAGES] = psram_new<WxPages>().p;  // in PSRAM (Oriole.ino: psram_new)
static char wx_hour[WX_HOURS][8];  // "7AM" ... — the same on every page
static OrioleItem wx_clock, wx_dot[WX_PAGES], wx_worm, wx_pull;
static OrioleSpring wx_pg;  // page (fractional while paging)
static float wx_g0, wx_mid_city, wx_mid_hl, wx_mid_hour;
// Digit rows from the line top (ink, as drawn): the temperature's and the high/low's
static float wx_now_top, wx_now_bottom, wx_hl_top, wx_hl_bottom;
static bool wx_drag;

static const WxDay &wx_day(int page) {
  return wx_days[page];
}

// Strings of all pages; hours — this one and the next two, as on the mockup: "7AM" (12 hours, as everywhere)
static void wx_fill(bool animate = false) {
  for (int p = 0; p < WX_PAGES; p++) {
    const WxDay &d = wx_day(p);
    WxPage &w = wxp[p];
    if (wx_ok[p]) {
      snprintf(w.now, sizeof(w.now), "%d°", d.now);
      snprintf(w.hi, sizeof(w.hi), "%d", d.hi);
      snprintf(w.lo, sizeof(w.lo), "%d", d.lo);
    } else {
      strcpy(w.now, "--°"), strcpy(w.hi, "--"), strcpy(w.lo, "--");
    }
    oriole_roll_set(w.t_now, w.now, animate);
  }
  int h = 12;
  if (oriole_clock_valid()) {
    const time_t now = time(nullptr);
    struct tm t;
    localtime_r(&now, &t);
    h = t.tm_hour;
  }
  for (int i = 0; i < WX_HOURS; i++) {
    const int hh = (h + i) % 24;
    snprintf(wx_hour[i], sizeof(wx_hour[i]), "%d%s", hh % 12 ? hh % 12 : 12, hh < 12 ? "AM" : "PM");
  }
}

// Digits of a font, as Oriole draws them: from the line top to the first and past the last row with ink (glyph ext rows)
// — by the flat digits "1" and "4": round ones (0, 3, 6, 8, 9) overshoot a row up and down, as in every font, and the
// lines go along the flat ones (gen_icons.py, digit_band — the same reference)
static void wx_digit_rows(const OrioleFont &f, float &top, float &bottom) {
  top = 1e9f, bottom = -1e9f;
  for (uint32_t d : {(uint32_t)'1', (uint32_t)'4'}) {
    const OrioleMask *g = oriole_glyph(f, d);
    if (!g) continue;
    for (int r = 0; r < g->h; r++)
      if (g->ext[2 * r] <= g->ext[2 * r + 1]) top = fminf(top, g->oy + r), bottom = fmaxf(bottom, g->oy + r + 1);
  }
}

// What an image really draws: the first and past the last column and row with ink (ext rows)
static void wx_image_ink(const OrioleImage &im, float &x0, float &x1, float &y0, float &y1) {
  x0 = y0 = 1e9f, x1 = y1 = -1e9f;
  for (int r = 0; r < im.h; r++)
    if (im.ext[2 * r] <= im.ext[2 * r + 1])
      x0 = fminf(x0, im.ext[2 * r]), x1 = fmaxf(x1, im.ext[2 * r + 1] + 1), y0 = fminf(y0, r), y1 = fmaxf(y1, r + 1);
}

static void weather_build() {
  for (auto &d : wx_days) d = {0, 0, 0, WX_PARTLY, {WX_PARTLY, WX_PARTLY, WX_PARTLY}};
  wx_mid_city = oriole_text_mid(t_title, "San Francisco");
  wx_mid_hl = oriole_text_mid(w_hl, "0123456789");
  for (auto &w : wxp) {
    w.t_now.tabular = true;
    oriole_roll_init(w.t_now, w_now, "0123456789", 0);
  }
  wx_digit_rows(w_now, wx_now_top, wx_now_bottom);
  wx_digit_rows(w_hl, wx_hl_top, wx_hl_bottom);
  wx_mid_hour = oriole_text_mid(w_hour, "7AM");
  wx_fill();
}

static void wx_open_forecast(int page);  // apps.h: the Forecast screen for a city

static void weather_enter() {
  wx_fill();  // no rolling: the screen opens with its values in place
  oriole_spring_set(wx_pg, 0);
  wx_drag = false;
}

// Paging — as on "Pages": sideways (not from the left edge: that is the gallery's swipe back); past 10 % or a flick
// faster than 400 px/s — to the neighbour; a 2000/1 spring
static void weather_update(float dt) {
  OrioleFinger &f = oriole_finger;
  if (f.drag_start && f.horiz && !f.owner && f.x0 > 30 * DP && oriole_finger_claim(&wx_pg)) wx_g0 = wx_pg.x, wx_drag = true;
  if (wx_drag && f.owner == &wx_pg) {
    if (f.down) {
      const float raw = wx_g0 - (f.x - f.x0) / W;
      wx_pg.x = raw < 0 ? oriole_rubber(raw * W) / W
              : raw > wx_n - 1 ? wx_n - 1 + oriole_rubber((raw - wx_n + 1) * W) / W : raw;
      wx_pg.v = -f.vx / W;
    } else {
      const int p = (int)lroundf(wx_g0);
      const float fr = wx_pg.x - p;
      int to = p;
      if (fr > 0.1f || f.vx < -400) to = p + 1;
      if (fr < -0.1f || f.vx > 400) to = p - 1;
      wx_pg.target = constrain(to, 0, wx_n - 1);
      wx_drag = false;
    }
  }
  if (!wx_drag) wx_pg.target = constrain(wx_pg.target, 0, wx_n - 1), oriole_spring_run(wx_pg, K_PAGER, dt);
  if (f.tap && !f.owner && !wx_drag) wx_open_forecast((int)lroundf(wx_pg.x));  // a tap: the week (apps.h)
  for (auto &w : wxp) oriole_roll_update(w.t_now, dt);
}

static void image_at(OrioleItem &it, const OrioleImage &im, float x, float y, float s, float a) {
  it.kind = HI_IMAGE, it.image = &im, it.x = x, it.y = y, it.scale = s, it.alpha = a, it.on_black = false;
}

// Where the anchor of a line goes (align 1 — its center, 2 — its right end) so that its ink, not its advance box, is
// centered at / ends at x: digits have side bearings, and the mockup aligns what is drawn
// What a line really draws: ink from ink0 to ink1 from its pen start, the pen advances by pen; false — nothing
static bool wx_ink(const OrioleFont &f, const char *s, float &ink0, float &ink1, float &pen) {
  pen = 0, ink0 = 1e9f, ink1 = -1e9f;
  while (*s) {
    const OrioleMask *g = oriole_glyph(f, oriole_utf8_next(s));
    if (!g) continue;
    ink0 = fminf(ink0, pen + g->ox), ink1 = fmaxf(ink1, pen + g->ox + g->w), pen += g->adv;
  }
  return ink0 <= ink1;
}
static float wx_ink_w(const OrioleFont &f, const char *s) {
  float i0, i1, pen;
  return wx_ink(f, s, i0, i1, pen) ? i1 - i0 : 0;
}
static float wx_ink_x(const OrioleFont &f, const char *s, int align, float x, float sc) {
  float ink0, ink1, pen;
  if (!wx_ink(f, s, ink0, ink1, pen)) return x;
  return align == 2 ? x + (pen - ink1) * sc : x + (pen / 2 - (ink0 + ink1) / 2) * sc;
}

// A line of text by the middle of its letters at y, aligned by align at x; it lies on `on` (black or the pill)
static void wx_text(OrioleItem &it, const OrioleFont &f, const char *s, float mid, int align, float x, float y, float sc,
                    uint32_t color, float alpha, const OrioleItem *on) {
  it.kind = HI_TEXT, it.font = &f, it.text = s, it.align = align, it.color = color, it.on = on, it.on_black = true;
  it.x = wx_ink_x(f, s, align, x, sc), it.y = y + (f.line / 2.0f - mid) * sc, it.scale = sc, it.alpha = alpha;
}

static void weather_layout(const OrioleView &v) {
  // Clock along the top edge: the same baked arc as on the gallery, at rest
  wx_clock.kind = HI_MASK, wx_clock.mask = &tt_mask, wx_clock.color = 0xC6C6C6, wx_clock.on_black = true;
  wx_clock.on = &oriole_black, wx_clock.x = tt_x + tt_mask.w / 2.0f, wx_clock.y = tt_y + tt_mask.h / 2.0f;
  wx_clock.scale = 1, wx_clock.alpha = tt_mask.bits ? 1 - oriole_clamp01(ui_lock * 2) : 0;  // locked — gives way to the lock
  oriole_view_commit(wx_clock, v);
  const float p = wx_pg.x;
  for (int i = 0; i < WX_PAGES; i++) {
    // The leaving page: scale 1 -> 0.55 toward the edge it leaves through, dims to 0.5 (as on "Pages")
    const float off = i - p, f = oriole_clamp01(fabsf(off)), s = 1 - 0.45f * f;
    const float k = fabsf(off) < 0.999f && i < wx_n ? 1 - 0.5f * f : 0;  // pages past the last city: hidden
    const float pivot = off < 0 ? 0 : W, cx = pivot + (CX + off * W - pivot) * s;
    auto X = [&](float x) { return cx + (x - CX) * s; };
    auto Y = [&](float y) { return CX + (y - CX) * s; };
    WxPage &w = wxp[i];
    const WxDay &d = wx_day(i);
    // City; the current weather icon, the temperature, today's high and low
    wx_text(w.city, t_title, wx_city_name[i], wx_mid_city, 1, X(WX_CITY_X), Y(WX_CITY_Y), s, WX_WHITE, k, &oriole_black);
    // The row (WX_ROW_GAP above): the temperature's digits centered at CX by their cells, then everything around it by
    // what is really drawn
    int nd = 0;
    while (w.now[nd] >= '0' && w.now[nd] <= '9') nd++;
    // The lines in whole pixels, as the letters are drawn (a line's top lands on a whole row): the high/low and the
    // icon are put so that their first and last rows land exactly on them
    const float now_line = oriole_floor(WX_NOW_Y - w.t_now.mid + 0.5f);
    const float anchor = CX - nd * w.t_now.cell / 2, top = now_line + wx_now_top, bottom = now_line + wx_now_bottom;
    float t0 = 0, t1 = 0, d0 = 0, d1 = 0;
    oriole_roll_ink(w.t_now, t0, t1);         // the digits and the degree sign
    oriole_roll_ink(w.t_now, d0, d1, 0, nd);  // the digits alone
    const float ink_l = anchor + d0, ink_r = anchor + t1, degree = t1 - d1;
    const OrioleImage &im = *WX_BIG[d.kind];
    float ix0, ix1, iy0, iy1;
    wx_image_ink(im, ix0, ix1, iy0, iy1);
    const float icon_x = ink_l - (WX_ROW_GAP + degree) * WX_ICON_NEAR - ix1 + im.w / 2.0f, icon_y = top - iy0 + im.h / 2.0f;
    const float hl_r = ink_r + WX_ROW_GAP + fmaxf(wx_ink_w(w_hl, w.hi), wx_ink_w(w_hl, w.lo));
    image_at(w.icon, im, X(icon_x), Y(icon_y), s, k);
    const OrioleView pv = {v.x + (cx - CX) * v.s, v.y, s * v.s, v.a, v.over};  // the page's place and size, in the view
    oriole_roll_layout(w.t_now, anchor, now_line + w.t_now.mid, WX_WHITE, k, &oriole_black, pv);  // on a whole row
    wx_text(w.t_hi, w_hl, w.hi, wx_mid_hl, 2, X(hl_r), Y(top - wx_hl_top + wx_mid_hl), s, WX_WHITE, k, &oriole_black);
    wx_text(w.t_lo, w_hl, w.lo, wx_mid_hl, 2, X(hl_r), Y(bottom - wx_hl_bottom + wx_mid_hl), s, WX_LO, k, &oriole_black);
    oriole_view_commit(w.city, v), oriole_view_commit(w.icon, v);
    oriole_view_commit(w.t_hi, v), oriole_view_commit(w.t_lo, v);
    // The pill with the next three hours: icon and time
    OrioleItem &pl = w.pill;
    pl.kind = HI_RRECT, pl.x = X(WX_PILL_X), pl.y = Y(WX_PILL_Y), pl.w = WX_PILL_W, pl.h = WX_PILL_H, pl.r = WX_PILL_H / 2;
    pl.scale = s, pl.color = WX_PILL, pl.alpha = k, pl.on_black = true;
    oriole_view_commit(pl, v);
    for (int j = 0; j < WX_HOURS; j++) {
      image_at(w.hicon[j], *WX_SM[d.hour_kind[j]], X(wsc(WX_COL[j])), Y(WX_HICON_Y), s, k);
      wx_text(w.htime[j], w_hour, wx_hour[j], wx_mid_hour, 1, X(wsc(WX_COL[j])), Y(WX_HTIME_Y), s, WX_WHITE, k, &pl);
      oriole_view_commit(w.hicon[j], v), oriole_view_commit(w.htime[j], v);
    }
  }
  // Page dots along the bottom arc (as on "Pages": 12 px every 20 px on r = 217, the current one — a worm). While the
  // swipe back is pulled from the bottom, the dots lift a little and the current one stretches up after the finger
  const float P = oriole_nav_pull(), lift = 26 * (1 - expf(-P / 140)), stretch = 30 * (1 - expf(-P / 120));
  const float R = 217, step = 20 / R, a0 = ORIOLE_PI + step * (wx_n - 1) / 2;
  for (int i = 0; i < WX_PAGES; i++) {  // one city: no dots at all
    const float a = a0 - i * step;
    OrioleItem &d = wx_dot[i];
    d.kind = HI_CIRCLE, d.x = CX + R * sinf(a), d.y = CX - R * cosf(a) - lift, d.r = 6, d.scale = 1, d.color = 0xFFFFFF;
    d.alpha = i < wx_n && wx_n > 1 ? 0.3f : 0, d.on_black = true;
    oriole_view_commit(d, v);
  }
  const float pc = wx_n > 1 ? oriole_clamp01(p / (wx_n - 1)) * (wx_n - 1) : 0;
  const int i0 = (int)pc;
  const float fr = pc - i0, head = fminf(1, fr * 2), tail = fmaxf(0, fr * 2 - 1);
  const float aa = a0 - (i0 + tail) * step, ab = a0 - (i0 + head) * step;
  const bool pulled = stretch > 0.3f;
  wx_worm.kind = HI_ARC, wx_worm.x = CX, wx_worm.y = CX - lift, wx_worm.r = R, wx_worm.w = 12, wx_worm.scale = 1;
  wx_worm.a0 = fminf(aa, ab), wx_worm.a1 = fmaxf(aa, ab) + 0.0001f, wx_worm.color = 0xFFFFFF;
  wx_worm.alpha = pulled || wx_n < 2 ? 0 : 1, wx_worm.on_black = true;
  oriole_view_commit(wx_worm, v);
  // Pulled: the current dot becomes a capsule growing upward from its place
  const float ac = a0 - lroundf(pc) * step, dx = CX + R * sinf(ac), dy = CX - R * cosf(ac) - lift;
  wx_pull.kind = HI_RRECT, wx_pull.x = dx, wx_pull.y = dy - stretch / 2, wx_pull.w = 12, wx_pull.h = 12 + stretch;
  wx_pull.r = 6, wx_pull.scale = 1, wx_pull.color = 0xFFFFFF, wx_pull.alpha = pulled && wx_n > 1 ? 1 : 0;
  wx_pull.on_black = true;
  oriole_view_commit(wx_pull, v);
}

static void weather_draw() {
  oriole_item_draw(wx_clock);
  for (auto &w : wxp) {
    oriole_item_draw(w.city), oriole_item_draw(w.icon), oriole_roll_draw(w.t_now);
    oriole_item_draw(w.t_hi), oriole_item_draw(w.t_lo), oriole_item_draw(w.pill);
    for (int j = 0; j < WX_HOURS; j++) oriole_item_draw(w.hicon[j]), oriole_item_draw(w.htime[j]);
  }
  for (auto &d : wx_dot) oriole_item_draw(d);
  oriole_item_draw(wx_worm), oriole_item_draw(wx_pull);
}

// In the gallery: to the face — swipe up from the bottom edge, as back over the face
static const OrioleScreen WEATHER = {weather_enter, weather_update, weather_layout, weather_draw, false, ORIOLE_HOME_UP};

// ---------- Open-Meteo: geocoding (once per city name) and the forecast ----------
// https://open-meteo.com — free, no key. The forecast: the current temperature and weather code, today's high and
// low, the weather codes of this hour and the next two; the time zone of the place ("timezone=auto": its UTC offset
// becomes the watch's when the tz setting is "auto", net.h). WMO weather codes -> our four icons.
struct WxCity {
  char query[48];  // as typed
  char name[32];   // shown
  float lat, lon;
  bool geo;        // lat/lon known
};
static WxCity wx_cities[WX_PAGES];
static WxDay wx_next[WX_PAGES];
static bool wx_next_ok[WX_PAGES];
static char wx_next_name[WX_PAGES][32];
static int wx_next_n = 1;
static volatile uint32_t wx_next_ver, wx_seen_ver;
static portMUX_TYPE wx_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool wx_cmd_update;
static volatile uint32_t wx_updated_ms;  // the last successful update (0 — never)
static volatile uint32_t wx_last_try;
static volatile uint8_t wx_fail_streak;
static TaskHandle_t wx_task_h;

static uint8_t wx_kind(int wmo) {
  if (wmo <= 1) return WX_SUN;                   // clear, mainly clear
  if (wmo == 2) return WX_PARTLY;                // partly cloudy
  if (wmo == 3 || wmo == 45 || wmo == 48) return WX_CLOUD;  // overcast, fog
  if ((wmo >= 71 && wmo <= 77) || wmo == 85 || wmo == 86) return WX_CLOUD;  // snow: no icon of its own
  return WX_RAIN;                                // drizzle, rain, showers, thunderstorms
}

static void wx_urlenc(const char *s, char *out, size_t cap_) {
  size_t n = 0;
  for (; *s && n + 4 < cap_; s++) {
    const uint8_t c = *s;
    if (isalnum(c) || c == '-' || c == '.' || c == '_') out[n++] = c;
    else n += snprintf(out + n, cap_ - n, "%%%02X", c);
  }
  out[n] = 0;
}

static void wx_trim(char *s) {
  char *a = s;
  while (*a == ' ') a++;
  memmove(s, a, strlen(a) + 1);
  for (size_t n = strlen(s); n && s[n - 1] == ' ';) s[--n] = 0;
}

static bool wx_geocode(WxCity &c, char *buf, int cap_) {
  float la, lo;
  char extra;
  if (sscanf(c.query, "%f , %f%c", &la, &lo, &extra) == 2) {  // "lat,lon"
    c.lat = la, c.lon = lo, c.geo = true;
    snprintf(c.name, sizeof(c.name), "%.2f, %.2f", la, lo);
    return true;
  }
  char name[48], hint[48] = "", enc[100], url[220];
  strlcpy(name, c.query, sizeof(name));
  if (char *comma = strchr(name, ',')) strlcpy(hint, comma + 1, sizeof(hint)), *comma = 0;
  wx_trim(name), wx_trim(hint);
  strlcpy(c.name, name, sizeof(c.name));
  wx_urlenc(name, enc, sizeof(enc));
  snprintf(url, sizeof(url), "https://geocoding-api.open-meteo.com/v1/search?name=%s&count=10&language=en&format=json", enc);
  if (net_get(url, buf, cap_) < 0) return false;
  char *res = js_find(buf, "results");
  if (!res) return LOG("weather: \"%s\" not found\n", c.query), false;
  // The first result, or the first whose country / region / country code matches what came after the comma
  char *pick = nullptr;
  for (char *p = res; (p = strstr(p, "\"latitude\"")); p++) {
    if (!pick) pick = p;
    if (!*hint) break;
    char *end = strchr(p, '{');  // the next result (results hold no nested objects)
    char save = 0;
    if (end) save = *end, *end = 0;
    char *back = p;  // the result's object starts a little before its latitude
    while (back > res && *back != '{') back--;
    const bool match = strcasestr(back, hint) != nullptr;
    if (end) *end = save;
    if (match) {
      pick = p;
      break;
    }
  }
  if (!pick) return false;
  c.lat = strtof(js_find(pick, "latitude"), nullptr);
  char *lon = js_find(pick, "longitude");
  if (!lon) return false;
  c.lon = strtof(lon, nullptr), c.geo = true;
  LOG("weather: %s -> %.3f, %.3f\n", c.query, c.lat, c.lon);
  return true;
}

static float wx_first_num(char *from, const char *key) {  // "key":[x, ...] or "key":x
  char *v = from ? js_find(from, key) : nullptr;
  if (!v) return NAN;
  if (*v == '[') v++;
  return strtof(v, nullptr);
}

static bool wx_forecast(const WxCity &c, WxDay &d, bool first, char *buf, int cap_) {
  char url[400];
  snprintf(url, sizeof(url),
           "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f&current=temperature_2m,weather_code"
           "&hourly=weather_code&daily=temperature_2m_max,temperature_2m_min,weather_code,sunrise,sunset"
           "&forecast_days=7&forecast_hours=3"
           "&timezone=auto&temperature_unit=%s",
           c.lat, c.lon, cfg.fahrenheit ? "fahrenheit" : "celsius");
  if (net_get(url, buf, cap_) < 0) return false;
  char *cur = js_find(buf, "current"), *daily = js_find(buf, "daily"), *hourly = js_find(buf, "hourly");
  const float t = wx_first_num(cur, "temperature_2m"), code = wx_first_num(cur, "weather_code");
  const float hi = wx_first_num(daily, "temperature_2m_max"), lo = wx_first_num(daily, "temperature_2m_min");
  if (isnan(t) || isnan(code) || isnan(hi) || isnan(lo)) return LOG("weather: unexpected reply for %s\n", c.name), false;
  d.now = constrain(lroundf(t), -99, 127), d.hi = constrain(lroundf(hi), -99, 127), d.lo = constrain(lroundf(lo), -99, 127);
  d.kind = wx_kind((int)code);
  char *hc = hourly ? js_find(hourly, "weather_code") : nullptr;
  for (int i = 0; i < WX_HOURS; i++) {
    d.hour_kind[i] = d.kind;
    if (hc && (*hc == '[' || *hc == ',')) d.hour_kind[i] = wx_kind(strtol(hc + 1, &hc, 10));
  }
  // The week: daily arrays of up to 7; sunrise/sunset today as "2026-11-27T07:38"
  auto nums = [&](const char *key, float *out) {
    int n = 0;
    char *p = daily ? js_find(daily, key) : nullptr;
    if (p && *p == '[')
      for (p++; n < 7 && *p && *p != ']';) {
        out[n++] = strtof(p, &p);
        while (*p == ',' || *p == ' ') p++;
      }
    return n;
  };
  float mx[7], mn[7], wc[7];
  const int nd = min(nums("temperature_2m_max", mx), min(nums("temperature_2m_min", mn), nums("weather_code", wc)));
  d.days = nd;
  for (int i = 0; i < nd; i++)
    d.wk_hi[i] = constrain(lroundf(mx[i]), -99, 127), d.wk_lo[i] = constrain(lroundf(mn[i]), -99, 127),
    d.wk_kind[i] = wx_kind((int)wc[i]);
  auto hm = [&](const char *key) -> int16_t {  // the first time in the array: minutes after midnight
    char *p = daily ? js_find(daily, key) : nullptr;
    p = p ? strchr(p, 'T') : nullptr;
    return p ? (int16_t)(atoi(p + 1) * 60 + atoi(p + 4)) : -1;
  };
  d.rise = hm("sunrise"), d.set = hm("sunset");
  const float off = wx_first_num(buf, "utc_offset_seconds");
  d.off_ok = !isnan(off), d.utc_off = d.off_ok ? (int32_t)off : 0;
  if (first && d.off_ok) net_set_auto_offset(d.utc_off);
  return true;
}

static bool wx_update(bool have_net) {
  // The cities from the setting; a changed name is looked up again
  char list[sizeof(cfg.cities)];
  {
    CfgLock l;
    strlcpy(list, cfg.cities, sizeof(list));
  }
  int n = 0;
  for (char *save = nullptr, *tok = strtok_r(list, ";", &save); tok && n < WX_PAGES; tok = strtok_r(nullptr, ";", &save)) {
    wx_trim(tok);
    if (!*tok) continue;
    WxCity &c = wx_cities[n++];
    if (strcmp(c.query, tok)) strlcpy(c.query, tok, sizeof(c.query)), c.geo = false, strlcpy(c.name, tok, sizeof(c.name));
  }
  if (!n) n = 1, strcpy(wx_cities[0].query, ""), strcpy(wx_cities[0].name, "Set a city"), wx_cities[0].geo = false;
  static char *buf = (char *)heap_caps_malloc(24 * 1024, MALLOC_CAP_SPIRAM);
  static WxDay d[WX_PAGES];
  memset(d, 0, sizeof(d));
  bool ok[WX_PAGES] = {}, any = false;
  if (buf && *wx_cities[0].query && have_net) {
    for (int i = 0; i < n; i++) {
      WxCity &c = wx_cities[i];
      if (!c.geo) wx_geocode(c, buf, 24 * 1024);
      if (c.geo) ok[i] = wx_forecast(c, d[i], i == 0, buf, 24 * 1024);
      if (!ok[i] && wx_seen_ver) {  // keep the last good numbers of a city that failed this time
        portENTER_CRITICAL(&wx_mux);
        if (i < wx_next_n && wx_next_ok[i] && !strcmp(wx_next_name[i], c.name)) d[i] = wx_next[i], ok[i] = true;
        portEXIT_CRITICAL(&wx_mux);
      }
      any |= ok[i];
    }
  }
  portENTER_CRITICAL(&wx_mux);
  wx_next_n = n;
  for (int i = 0; i < n; i++) wx_next[i] = d[i], wx_next_ok[i] = ok[i], strlcpy(wx_next_name[i], wx_cities[i].name, 32);
  wx_next_ver++;
  portEXIT_CRITICAL(&wx_mux);
  if (any) wx_updated_ms = millis() | 1;
  LOG("weather: %s (%d %s)\n", any ? "updated" : "no data", n, n == 1 ? "city" : "cities");
  return any;
}

// Refresh interval with exponential backoff when Wi-Fi is unreachable (2m -> 5m -> 15m -> 30m+)
static uint32_t wx_wait_ms() {
  const uint32_t every = (uint32_t)cfg.wx_every * 60000u;
  if (wx_updated_ms) {
    return wx_fail_streak >= 2 ? max<uint32_t>(every, 1800000u) : every;
  }
  static const uint32_t BACKOFF[4] = {120000u, 300000u, 900000u, 1800000u};
  const uint8_t s = wx_fail_streak;
  if (s == 0) return 0;
  return max<uint32_t>(BACKOFF[min<int>(s - 1, 3)], s >= 4 ? every : 0u);
}

static void wx_on_wake() {  // from power.h on wake: trigger deferred sync if stale
  if (!wx_task_h) return;
  if (!wx_last_try || (uint32_t)(millis() - wx_last_try) >= wx_wait_ms()) xTaskNotifyGive(wx_task_h);
}

static void wx_task(void *) {
  vTaskDelay(pdMS_TO_TICKS(1500));  // let Wi-Fi come up with the clock first
  for (;;) {
    if (!wx_cmd_update && !pw_active_flag) {  // idle/asleep: defer background Wi-Fi until woken
      ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
      continue;
    }
    const uint32_t now = millis(), wait_iv = wx_wait_ms();
    const bool due = !wx_last_try || (uint32_t)(now - wx_last_try) >= wait_iv;
    // Not on any setting: a face or a volume change would turn Wi-Fi on (and pause Bluetooth) for nothing. The wx_
    // settings ask for an update themselves (status.h: wx_cmd_update)
    if (due || wx_cmd_update) {
      if (wx_cmd_update) wx_fail_streak = 0;
      wx_cmd_update = false, wx_last_try = now;
      bool want_wx = false;
      {
        CfgLock l;
        want_wx = cfg.cities[0] != 0;
      }
      const bool want_cal = cal_has_work();
      if (want_wx || want_cal) {
        const bool net_ok = net_acquire(25000);
        const bool wx_ok_now = wx_update(net_ok);
        if (net_ok) {
          cal_update(true);  // share the single Wi-Fi session with weather
          net_release_soon();
        }
        if (net_ok && (wx_ok_now || !want_wx)) wx_fail_streak = 0;
        else if (wx_fail_streak < 6) wx_fail_streak++;
      } else {
        wx_update(false);
      }
      continue;
    }
    const uint32_t el = millis() - wx_last_try;
    const uint32_t rem = el < wait_iv ? wait_iv - el : 1000u;
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(min<uint32_t>(rem, 60000u)));
  }
}

// The frame task, every frame: new numbers from the fetch task — onto the pages (rolling) and the face
static bool wx_apply() {
  if (wx_next_ver == wx_seen_ver) return false;
  portENTER_CRITICAL(&wx_mux);
  wx_seen_ver = wx_next_ver, wx_n = wx_next_n;
  for (int i = 0; i < WX_PAGES; i++) {
    wx_ok[i] = i < wx_n && wx_next_ok[i];
    if (i < wx_n) wx_days[i] = wx_next[i], strlcpy(wx_city_name[i], wx_next_name[i], 32);
  }
  portEXIT_CRITICAL(&wx_mux);
  wx_fill(true);
  return true;
}

static void weather_net_begin() {
  xTaskCreatePinnedToCoreWithCaps(wx_task, "weather", 8192, nullptr, 2, &wx_task_h, 0, MALLOC_CAP_SPIRAM);  // as ai_task
  oriole_command("weather", [](const char *) {
    wx_cmd_update = true;
    xTaskNotifyGive(wx_task_h);
    Serial.println("OK weather");
  });
}
