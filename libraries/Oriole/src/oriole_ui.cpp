// Oriole UI layer: finger input (real and synthetic), exact springs, dirty-tracked items, pager.
#include "oriole_internal.h"

#pragma GCC optimize("O3", "fast-math")

// ---------- Springs ----------
OrioleSpringK oriole_spring(float response, float damping) {
  const float dt = 1.0f / 60, w = 2 * ORIOLE_PI / response, zw = damping * w, e = expf(-zw * dt);
  OrioleSpringK k;
  if (damping < 0.999f) {  // underdamped (overshoot)
    const float wd = w * sqrtf(1 - damping * damping), c = cosf(wd * dt), s = sinf(wd * dt);
    k = {e * (c + zw / wd * s), e * s / wd, -e * w * w / wd * s, e * (c - zw / wd * s)};
  } else {  // no overshoot (critically damped)
    k = {e * (1 + w * dt), e * dt, -e * w * w * dt, e * (1 - w * dt)};
  }
  return k;
}

void oriole_spring_run(OrioleSpring &s, const OrioleSpringK &k, float dt) {
  int n = (int)(dt * 60 + 0.5f);  // delayed frame: take multiple exact steps
  n = n < 1 ? 1 : n > 6 ? 6 : n;
  for (int i = 0; i < n; i++) {
    const float d = s.x - s.target, nd = k.m00 * d + k.m01 * s.v;
    s.v = k.m10 * d + k.m11 * s.v;
    s.x = s.target + nd;
  }
  // Snap to target when close: otherwise "almost 1" keeps triggering scaling and redraws indefinitely
  if (fabsf(s.x - s.target) < 0.0015f && fabsf(s.v) < 0.02f) s.x = s.target, s.v = 0;
}

// ---------- Easing curves ----------
void oriole_ease_make(OrioleEase &e, float x1, float y1, float x2, float y2) {
  for (int i = 0; i <= 64; i++) {  // for each t, solve curve parameter u where x(u) = t via bisection
    const float t = i / 64.0f;
    float lo = 0, hi = 1, u = t;
    for (int k = 0; k < 30; k++) {
      u = (lo + hi) / 2;
      const float x = 3 * (1 - u) * (1 - u) * u * x1 + 3 * (1 - u) * u * u * x2 + u * u * u;
      if (x < t) lo = u;
      else hi = u;
    }
    e.v[i] = 3 * (1 - u) * (1 - u) * u * y1 + 3 * (1 - u) * u * u * y2 + u * u * u;
  }
  e.v[0] = 0, e.v[64] = 1;
}

float oriole_rubber(float d, float k) {
  const float r = (1 - 1 / (fabsf(d) * k / ORIOLE_W + 1)) * ORIOLE_W;
  return d < 0 ? -r : r;
}

// ---------- Finger ----------
OrioleFinger oriole_finger;

static volatile bool syn_req, syn_lin_req;
static volatile float syn_arg[5];
static struct {
  bool on, lin;  // lin: constant velocity and releases in motion (fling); otherwise ease-in-out
  float t, dur, x0, y0, x1, y1;
} syn;
static uint32_t syn_us;

static void syn_start(float x0, float y0, float x1, float y1, float dur, bool lin = false) {
  syn_arg[0] = x0, syn_arg[1] = y0, syn_arg[2] = x1, syn_arg[3] = y1, syn_arg[4] = dur;
  syn_lin_req = lin;
  syn_req = true;
  oriole_wake_notify();
}

// Current finger position: synthetic (animation clock) or real (touch samples; velocity over last 60 ms)
static bool finger_now(float *x, float *y, float *vx, float *vy) {
  if (syn_req) {
    // Previous gesture still running: emit a "finger up" frame first, like a real finger,
    // otherwise the new gesture continues the old one (position jumps while gesture owner stays the same)
    if (syn.on) {
      syn.on = false;
      return false;
    }
    syn = {true, syn_lin_req, 0, syn_arg[4], syn_arg[0], syn_arg[1], syn_arg[2], syn_arg[3]};
    syn_req = false;
    syn_us = oriole_us();
  }
  if (syn.on) {
    const uint32_t now = oriole_us();
    syn.t += (int32_t)(now - syn_us) / 1e6f;
    syn_us = now;
    if (syn.t > syn.dur) {
      syn.on = false;
      return false;
    }
    const float u = syn.t / syn.dur, e = syn.lin ? u : u * u * (3 - 2 * u);  // linear or smoothstep
    *x = syn.x0 + (syn.x1 - syn.x0) * e, *y = syn.y0 + (syn.y1 - syn.y0) * e;
    const float de = syn.lin ? 1 / syn.dur : 6 * u * (1 - u) / syn.dur;
    *vx = (syn.x1 - syn.x0) * de, *vy = (syn.y1 - syn.y0) * de;
    return true;
  }
  OrioleTouchSample s[8];
  const int n = oriole_touch_samples(s, 8);
  if (!n) return false;
  int k = 0;
  while (k + 1 < n && s[0].t_us - s[k + 1].t_us <= 60000) k++;
  if (k) {
    const float span = (int32_t)(s[0].t_us - s[k].t_us) / 1e6f;
    *vx = (s[0].x - s[k].x) / span, *vy = (s[0].y - s[k].y) / span;
  } else {
    *vx = *vy = 0;
  }
  // Sample finger position at hf_finger_t — a fixed lead time before frame presentation (engine, oriole_frame.cpp).
  // Touch reports arrive at ~100 Hz unsynced with display refresh; previously we took the latest sample and extrapolated
  // by velocity to "now" (up to 8 ms), causing uneven drag steps on the weather page (6 px ± 2.7). Now, like Android:
  // linearly interpolate between adjacent samples, or extrapolate past the latest by up to 8 ms (± 0.5 px, 9 ms lag)
  const uint32_t ft = hf_finger_t;
  int j = 0;  // s[j]: first sample at or before ft (or oldest)
  while (j + 1 < n && (int32_t)(s[j].t_us - ft) > 0) j++;
  if (j == 0) {
    const float ahead = fminf((int32_t)(ft - s[0].t_us) / 1e6f, 0.008f);
    *x = s[0].x + *vx * ahead, *y = s[0].y + *vy * ahead;
  } else if ((int32_t)(s[j].t_us - ft) > 0) {  // finger touched down after ft: use first touch as-is
    *x = s[j].x, *y = s[j].y;
  } else {
    const float u = (float)(int32_t)(ft - s[j].t_us) / (float)(int32_t)(s[j - 1].t_us - s[j].t_us);
    *x = s[j].x + (s[j - 1].x - s[j].x) * u, *y = s[j].y + (s[j - 1].y - s[j].y) * u;
  }
  if (oriole_trace_on) oriole_trace_put(TR_FINGER, ft, (uint16_t)constrain(*x * 64, 0.0f, 65535.0f), (uint16_t)constrain((int)*y, 0, 511));
  return true;
}

static volatile bool touch_on = true;
static bool raw_was, touch_blocked;
static bool swallow;  // touch woke the board (oriole_power.cpp): ignore until finger is lifted

void hu_swallow_touch() {
  swallow = true;
}

void oriole_touch_on(bool on) {
  touch_on = on;
}

bool oriole_touch_is_on() {
  return touch_on;
}

bool oriole_finger_blocked() {
  const bool b = touch_blocked;
  touch_blocked = false;
  return b;
}

void oriole_finger_update() {
  OrioleFinger &f = oriole_finger;
  float x, y, vx, vy;
  // Palm cover cancels any in-progress touch immediately without firing tap/released
  if (oriole_palm_active()) {
    swallow = true, raw_was = false;
    f.down = f.pressed = f.released = f.tap = f.dragging = f.drag_start = false;
    f.owner = nullptr;
    return;
  }
  // Display off or touch disabled (locked) ignores finger input; flag touch attempts while disabled
  const bool raw = finger_now(&x, &y, &vx, &vy);
  if (!raw) swallow = false;
  const bool down = raw && !swallow && oriole_display_is_on() && touch_on;
  if (raw && !raw_was && !touch_on) touch_blocked = true;
  raw_was = raw;
  const bool was = f.down;
  f.pressed = down && !was;
  f.released = !down && was;
  f.tap = false;
  f.drag_start = false;
  if (f.pressed) {
    f.x0 = x, f.y0 = y, f.t0 = oriole_ms();
    f.dragging = false, f.owner = nullptr;
    f.edge = y < 46 ? ORIOLE_EDGE_TOP : y > ORIOLE_H - 46 ? ORIOLE_EDGE_BOTTOM : x < 36 ? ORIOLE_EDGE_LEFT
             : x > ORIOLE_W - 36 ? ORIOLE_EDGE_RIGHT : ORIOLE_EDGE_NONE;
  }
  if (down) {
    f.x = x, f.y = y, f.vx = vx, f.vy = vy;
    if (!f.dragging && (fabsf(x - f.x0) > 10 || fabsf(y - f.y0) > 10)) {
      f.dragging = f.drag_start = true;
      f.horiz = fabsf(x - f.x0) > fabsf(y - f.y0);
    }
  }
  if (f.released && !f.dragging && oriole_ms() - f.t0 < 400) f.tap = true;
  if (!down && !f.released) f.owner = nullptr;
  f.down = down;
}

static void finger_commands() {
  oriole_command("tap", [](const char *a) {
    float x = 233, y = 233;
    sscanf(a, "%f %f", &x, &y);
    syn_start(x, y, x, y, 0.08f);
  });
  oriole_command("press", [](const char *a) {
    float x = 233, y = 233, ms = 800;
    sscanf(a, "%f %f %f", &x, &y, &ms);
    syn_start(x, y, x, y, ms / 1000);
  });
  oriole_command("drag", [](const char *a) {
    float x0, y0, x1, y1, ms = 280;
    if (sscanf(a, "%f %f %f %f %f", &x0, &y0, &x1, &y1, &ms) < 4) return (void)Serial.println("drag X0 Y0 X1 Y1 [ms]");
    syn_start(x0, y0, x1, y1, ms / 1000);
  });
  // Fling: finger moves at constant speed and releases in motion, like a real swipe (unlike drag, which decelerates
  // and releases with near-zero velocity). fling X Y SPEED_PX_S [DIST_PX] [up|down|left|right]
  oriole_command("fling", [](const char *a) {
    float x = 233, y = 233, v = 1000, len = 120;
    char dir[8] = "down";
    if (sscanf(a, "%f %f %f %f %7s", &x, &y, &v, &len, dir) < 3) return (void)Serial.println("fling X Y px/s [dist] [up|down|left|right]");
    const float dx = !strcmp(dir, "left") ? -len : !strcmp(dir, "right") ? len : 0;
    const float dy = !strcmp(dir, "up") ? -len : !strcmp(dir, "down") ? len : 0;
    syn_start(x, y, x + dx, y + dy, len / fmaxf(v, 1), true);
  });
  oriole_command("swipe", [](const char *a) {
    const bool edge = strstr(a, "edge");
    float x0 = 233, y0 = 233, x1 = 233, y1 = 233;
    if (strstr(a, "up")) y0 = edge ? 456 : 360, y1 = edge ? 200 : 110;
    else if (strstr(a, "down")) y0 = edge ? 10 : 110, y1 = edge ? 300 : 360;
    else if (strstr(a, "left")) x0 = edge ? 456 : 360, x1 = 110;
    else if (strstr(a, "right")) x0 = edge ? 10 : 110, x1 = 360;  // from left edge: back gesture
    else return (void)Serial.println("swipe up|down|left|right [edge]");
    syn_start(x0, y0, x1, y1, 0.28f);
  });
}

// ---------- Items ----------
static inline uint32_t mix(uint32_t h, uint32_t v) {
  return (h ^ v) * 16777619u;
}
static inline uint32_t qf(float v, float k) {
  return (uint32_t)(int32_t)(v * k + (v >= 0 ? 0.5f : -0.5f));
}

static void bounds(const OrioleItem &it, float b[4]) {
  const float s = it.scale;
  float hw = 0, hh = 0, cx = it.x, cy = it.y;
  switch (it.kind) {
    case HI_TEXT: {
      const float tw = (it.font && it.text ? oriole_text_width(*it.font, it.text, it.spacing) : 0) * s;
      hw = tw / 2 + 2, hh = (it.font ? it.font->line : 0) * s / 2 + 2;
      cx = it.align == 0 ? it.x + tw / 2 : it.align == 2 ? it.x - tw / 2 : it.x;
      break;
    }
    case HI_MASK:
      if (it.mask) hw = it.mask->w * s / 2 + 1, hh = it.mask->h * s / 2 + 1;
      break;
    case HI_IMAGE:
      if (it.image) hw = it.image->w * s / 2 + 1, hh = it.image->h * s / 2 + 1;
      break;
    case HI_RRECT:
      hw = it.w * s / 2 + 1, hh = it.h * s / 2 + 1;
      break;
    case HI_CIRCLE:
      hw = hh = it.r * s + 1;
      break;
    case HI_RING:
      hw = hh = (it.r + it.w / 2) * s + 1;
      break;
    case HI_EDGE:  // from button top to circle bottom; width at top
      b[0] = it.x - it.w * s / 2 - 1, b[1] = it.y + (it.r - it.h) * s - 1;
      b[2] = it.x + it.w * s / 2 + 1, b[3] = it.y + it.r * s + 1;
      return;
    case HI_LINE: {
      const float e = it.r * s + 1;
      b[0] = fminf(it.x, it.w) - e, b[1] = fminf(it.y, it.h) - e, b[2] = fmaxf(it.x, it.w) + e;
      b[3] = fmaxf(it.y, it.h) + e;
      return;
    }
    case HI_ARC: {  // arc centerline (endpoints plus 12, 3, 6, 9 o'clock if inside) + half thickness
      const float r = it.r * s, e = it.w * s / 2 + 1;
      float x0 = fminf(sinf(it.a0), sinf(it.a1)), x1 = fmaxf(sinf(it.a0), sinf(it.a1));
      float y0 = fminf(-cosf(it.a0), -cosf(it.a1)), y1 = fmaxf(-cosf(it.a0), -cosf(it.a1));
      for (int k = 0; k < 4; k++) {
        float ak = k * (ORIOLE_PI / 2);
        while (ak < it.a0) ak += 2 * ORIOLE_PI;
        if (ak > it.a1) continue;
        if (k == 0) y0 = -1;
        if (k == 1) x1 = 1;
        if (k == 2) y1 = 1;
        if (k == 3) x0 = -1;
      }
      b[0] = it.x + x0 * r - e, b[1] = it.y + y0 * r - e, b[2] = it.x + x1 * r + e, b[3] = it.y + y1 * r + e;
      return;
    }
  }
  b[0] = cx - hw, b[1] = cy - hh, b[2] = cx + hw, b[3] = cy + hh;
}

void oriole_item_commit(OrioleItem &it) {
  const bool vis = it.alpha > 0.004f;
  uint32_t h = 2166136261u;
  if (vis) {
    h = mix(h, it.kind), h = mix(h, qf(it.x, 16)), h = mix(h, qf(it.y, 16)), h = mix(h, qf(it.scale, 2048));
    h = mix(h, qf(it.alpha, 512)), h = mix(h, it.color), h = mix(h, it.color2), h = mix(h, it.align);
    h = mix(h, qf(it.w, 16)), h = mix(h, qf(it.h, 16)), h = mix(h, qf(it.r, 16)), h = mix(h, qf(it.v, 4096));
    h = mix(h, qf(it.a0, 4096)), h = mix(h, qf(it.a1, 4096)), h = mix(h, it.on_black);
    h = mix(h, (uint32_t)(uintptr_t)it.on);
    h = mix(h, (uint32_t)(uintptr_t)it.font), h = mix(h, (uint32_t)(uintptr_t)it.mask);
    // Dynamically generated mask (oriole_text_arc): new mask has new pixels at a new address
    if (it.mask) h = mix(h, (uint32_t)(uintptr_t)it.mask->bits), h = mix(h, it.mask->w), h = mix(h, it.mask->h);
    h = mix(h, (uint32_t)(uintptr_t)it.image);
    if (it.text)
      for (const char *p = it.text; *p; p++) h = mix(h, (uint8_t)*p);
  }
  if (vis == it.shown && (!vis || h == it.hash)) return;  // unchanged: nothing to redraw
  if (it.shown) oriole_damage_f(it.b[0], it.b[1], it.b[2], it.b[3]);  // old bounds
  it.shown = vis, it.hash = h;
  if (!vis) return;
  bounds(it, it.b);
  oriole_damage_f(it.b[0], it.b[1], it.b[2], it.b[3]);  // new bounds
}

volatile bool hp_on;
uint32_t hp_cyc[2][HP_PARTS];

const OrioleItem oriole_black{};

// Solid background color under text or mask (it.on); -1 if non-solid (must blend)
static int32_t under(const OrioleItem &it) {
  const OrioleItem *o = it.on;
  if (!o || (it.kind != HI_TEXT && it.kind != HI_MASK)) return -1;
  if (o == &oriole_black) return 0;
  if (!o->shown || !o->on_black) return -1;
  return oriole_dim(o->color, (int)(o->alpha * 256 + 0.5f)) & 0xFFFFFF;
}

static void item_draw(const OrioleItem &it, int32_t bg);

void oriole_item_draw(const OrioleItem &it) {
  if (!it.shown || !oriole_hits(it.b[0], it.b[1], it.b[2], it.b[3])) return;
  if (!hp_on) return item_draw(it, under(it));
  const uint32_t c0 = esp_cpu_get_cycle_count();
  item_draw(it, under(it));
  hp_cyc[xPortGetCoreID()][it.kind] += esp_cpu_get_cycle_count() - c0;
}

static void item_draw(const OrioleItem &it, int32_t bg) {
  const float s = it.scale;
  if (it.on_black && it.alpha < 0.999f) {  // on black: dim the color instead of alpha blending
    OrioleItem d = it;
    const int k = (int)(it.alpha * 256 + 0.5f);
    d.color = oriole_dim(it.color, k), d.color2 = oriole_dim(it.color2, k), d.alpha = 1, d.on_black = false;
    if (it.kind != HI_IMAGE) return item_draw(d, bg);
  }
  switch (it.kind) {
    case HI_TEXT:
      if (it.font && it.text)
        oriole_text(*it.font, it.text, it.x, it.y - it.font->line * s / 2, it.color, it.alpha, it.align, s, it.spacing, bg);
      break;
    case HI_MASK:
      if (it.mask) oriole_mask(*it.mask, it.x - it.mask->w * s / 2, it.y - it.mask->h * s / 2, it.color, it.alpha, s, bg);
      break;
    case HI_IMAGE:
      if (it.image) oriole_image(*it.image, it.x - it.image->w * s / 2, it.y - it.image->h * s / 2, it.alpha, s);
      break;
    case HI_RRECT:
      oriole_rrect(it.x - it.w * s / 2, it.y - it.h * s / 2, it.x + it.w * s / 2, it.y + it.h * s / 2, it.r * s, it.color,
                 it.alpha);
      break;
    case HI_CIRCLE:
      oriole_circle(it.x, it.y, it.r * s, it.color, it.alpha);
      break;
    case HI_RING:
      oriole_ring(it.x, it.y, it.r * s, it.w * s, it.v, it.color, it.color2, it.alpha);
      break;
    case HI_ARC:
      oriole_arc(it.x, it.y, it.r * s, it.w * s / 2, it.a0, it.a1, it.color, it.alpha);
      break;
    case HI_LINE:
      oriole_line(it.x, it.y, it.w, it.h, it.r * s, it.color, it.alpha);
      break;
    case HI_EDGE:
      oriole_edge(it.x, it.y, it.r * s, it.y + (it.r - it.h) * s, it.w * s / 2, it.v * s, 20 * s, 24 * s, it.color,
                it.alpha);
      break;
  }
}

// ---------- Pager ----------
static OrioleSpringK K_PAGER;

void oriole_pager_begin(OriolePager &p, int count) {
  p.count = constrain(count, 1, 8);
  p.page = 0;
  oriole_spring_set(p.off, 0);
  for (int i = 0; i < p.count; i++) p.dots[i].kind = HI_CIRCLE;
}

void oriole_pager_go(OriolePager &p, int page) {
  p.page = constrain(page, 0, p.count - 1);
  p.off.target = p.page;
}

void oriole_pager_update(OriolePager &p, float dt, bool enabled) {
  OrioleFinger &f = oriole_finger;
  // Horizontal drag not starting from top/bottom edge: pages follow finger (with rubber-banding at ends)
  if (enabled && f.down && f.dragging && f.horiz && f.edge != ORIOLE_EDGE_TOP && f.edge != ORIOLE_EDGE_BOTTOM &&
      oriole_finger_claim(&p)) {
    p.drag = true;
    float o = p.page - (f.x - f.x0) / ORIOLE_W;
    if (o < 0) o = -0.25f * (1 - 1 / (1 - o * 2));  // rubber-band: stiffer the further pulled
    if (o > p.count - 1) o = p.count - 1 + 0.25f * (1 - 1 / (1 + (o - p.count + 1) * 2));
    p.off.x = o, p.off.target = o, p.off.v = -f.vx / ORIOLE_W;
  } else if (p.drag) {  // released: advance by velocity or if dragged past a third
    p.drag = false;
    const float moved = p.off.x - p.page, v = p.off.v;
    int to = p.page;
    if (v > 0.6f || (moved > 0.33f && v > -0.6f)) to++;
    else if (v < -0.6f || (moved < -0.33f && v < 0.6f)) to--;
    oriole_pager_go(p, to);
  }
  if (!p.drag) oriole_spring_run(p.off, K_PAGER, dt);
  // Page dots: active is white and slightly larger, others gray; smoothly interpolated between pages
  const float gap = 14, x0 = 233 - (p.count - 1) * gap / 2;
  for (int i = 0; i < p.count; i++) {
    OrioleItem &d = p.dots[i];
    const float near = oriole_clamp01(1 - fabsf(p.off.x - i));
    d.x = x0 + i * gap, d.y = 448, d.r = 3.5f + 1.0f * near;
    const int k = (int)(90 + 165 * near);
    d.color = (k << 16) | (k << 8) | k;
    oriole_item_commit(d);
  }
}

void oriole_pager_draw(const OriolePager &p) {
  for (int i = 0; i < p.count; i++) oriole_item_draw(p.dots[i]);
}

void hu_begin() {
  K_PAGER = oriole_spring(0.1405f, 1.0f);  // page settle spring (Horologist, stiffness 2000)
  finger_commands();
  oriole_trace_name(TR_FINGER, "finger", 'i');  // real finger per frame: timestamp, x * 64, y (verified by trace.py)
}
