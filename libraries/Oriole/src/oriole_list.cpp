// Oriole UI layer: Wear OS card list (TransformingLazyColumn) — ported from AmoledWear (wear_core.cpp)
// with the same constants: 1:1 finger tracking, inertia, rubber-band past the edges, spring back, cards near the
// circular edge scale down to 0.6 and fade along an S-curve (0.3, 0, 0.7, 1). Oriole finger velocity is in px/s
// (AmoledWear used px/ms).
//
// Edge behavior depends on velocity (AmoledWear used one stiff spring for all speeds: inertia decelerates at
// 1-3k px/s², while the edge spring hit 17-230k, stopping in a frame and bouncing; on a slow swipe it felt like
// hitting a wall):
//   * slow — within 80 px of the edge the list eases smoothly to a stop without overshoot;
//   * medium — small soft overshoot past the edge, scaling with speed;
//   * fast (1500+ px/s at the edge) — impact and bounce, as before;
//   * dragged past the edge and released — returns softer the slower it was released (0.42 s → 0.28 s).
#include "oriole_internal.h"

#pragma GCC optimize("O3", "fast-math")

static OrioleEase EASE_LIST;  // cards near the edge

#define DOCK_ZONE 80       // distance (px) from the edge where approach behavior is decided
#define DOCK_SOFT 350      // edge velocity (px/s) below which it docks without overshoot
#define DOCK_FAST 1500     // edge velocity (px/s) above which it hits and bounces as before

// Critically damped spring (no overshoot) with frequency w, d px from the edge, velocity v toward it: how far it
// overshoots the edge. x(t) = (x0 + (v + w·x0)·t)·e^(−wt), x0 = −d; peak is where x'(t) = 0
static float dock_over(float d, float v, float w) {
  const float a = v - w * d;
  if (a <= 0) return 0;  // docks without crossing the edge
  const float t = v / (w * a);
  return (-d + a * t) * expf(-w * t);
}
// Frequency that overshoots the edge by exactly over px (0 — docks without overshoot): lower frequency = more overshoot
static float dock_w(float d, float v, float over) {
  const float w0 = fmaxf(v / d, 3);
  if (over <= 0.05f) return w0;
  float lo = 0.5f, hi = w0;
  for (int i = 0; i < 24; i++) {
    const float m = (lo + hi) / 2;
    (dock_over(d, v, m) > over ? lo : hi) = m;
  }
  return (lo + hi) / 2;
}
// Return from past the edge: slower means softer (0.42 s slow, 0.28 s as before at 1500+ px/s)
static OrioleSpringK back_k(float v) {
  return oriole_spring(0.42f - 0.14f * oriole_clamp01(fabsf(v) / DOCK_FAST), 1);
}
// Inverse of oriole_rubber: finger offset needed to stretch the list past the edge by r (grabbing mid-bounce without a jump)
static float rubber_inv(float r) {
  const float a = fminf(fabsf(r) / ORIOLE_W, 0.95f), d = (1 / (1 - a) - 1) * ORIOLE_W / 0.55f;
  return r < 0 ? -d : d;
}

static void layout(OrioleList &l, float base);

void oriole_list_init(OrioleList &l, const float *heights, int n, float top, float bottom, bool header) {
  if (EASE_LIST.v[64] != 1) {
    oriole_ease_make(EASE_LIST, 0.3f, 0, 0.7f, 1);
  }
  l = {};
  l.n = min(n, ORIOLE_LIST_MAX);
  l.gap = 8, l.edge = 0.6f, l.header = header;  // 4 dp gap
  l.top = top, l.bottom = bottom;
  for (int i = 0; i < l.n; i++) {
    l.h[i] = heights[i];
    l.cum[i] = l.total;
    l.total += l.h[i] + l.gap;
  }
  l.total -= l.gap;
  l.scroll = top;
  l.last = -1e9f;
  layout(l, l.scroll);  // lay out immediately: the list may be visible before its first update (sliding over the watch face)
}

// Item near the top or bottom circular edge scales down and fades. top, bottom — unscaled positions
static OrioleListFx fx_at(const OrioleList &l, int i, float top, float bottom) {
  const float tf = top / ORIOLE_H, bf = bottom / ORIOLE_H, rel = bf - tf;
  // Where the transition zone starts: taller items start farther from the edge (ResponsiveTransformationSpec, large)
  float line = 0.40f + 0.20f * oriole_clamp01((rel - 0.15f) * (1 / 0.30f));
  line = fminf(line, (1 + rel) / 2);
  const float edge = bf < 1 - tf ? bf : 1 - tf;  // closer to top — use bottom edge; closer to bottom — use top edge
  const float e = oriole_ease(EASE_LIST, edge / line);
  OrioleListFx f;
  f.top = top;
  f.s = l.edge + (1 - l.edge) * e;
  f.a_bg = 0.5f + 0.5f * e;
  f.a_c = f.a_bg * f.a_bg;  // content sits inside the background layer: 0.5 × 0.5 at the edge
  if (!i && l.header) {     // header does not scale down and only fades at the bottom edge (as on Pixel Watch)
    f.s = 1;
    if (top + bottom < ORIOLE_H) f.a_bg = f.a_c = 1;
  }
  return f;
}

static void layout(OrioleList &l, float base) {
  int a = 0;
  float best = 1e9f;
  for (int i = 0; i < l.n; i++) {
    const float d = fabsf(base + l.cum[i] + l.h[i] / 2 - ORIOLE_H / 2.0f);
    if (d < best) best = d, a = i;
  }
  auto gap = [&](int i) { return l.h[i] > 0.5f ? l.gap : 0.0f; };  // collapsed item has no gap
  auto up = [](float v) { return (float)-oriole_floor(-v); };
  const float ya = base + l.cum[a];
  l.fx[a] = fx_at(l, a, ya, ya + l.h[a]);
  float y = ya + up(l.fx[a].s * l.h[a]) + gap(a);
  for (int i = a + 1; i < l.n; i++) {  // downward: top edge is known
    l.fx[i] = fx_at(l, i, y, y + l.h[i]);
    y += up(l.fx[i].s * l.h[i]) + gap(i);
  }
  float yb = ya - (a > 0 ? gap(a - 1) : 0);
  for (int i = a - 1; i >= 0; i--) {  // upward: bottom edge is known
    l.fx[i] = fx_at(l, i, yb - l.h[i], yb);
    const float th = up(l.fx[i].s * l.h[i]);
    l.fx[i].top = yb - th;
    yb -= th + (i > 0 ? gap(i - 1) : 0);
  }
}

void oriole_list_reset(OrioleList &l) {
  l.scroll = l.last = l.top, l.fling_v = 0, l.flinging = l.back_on = l.moving = false;
  layout(l, l.scroll);
}

void oriole_list_update(OrioleList &l, float dt, bool take_touch) {
  OrioleFinger &f = oriole_finger;
  const float mn = fminf(l.top, oriole_list_min(l));
  if (f.pressed) l.flinging = false;  // touching stops a flinging list
  if (f.drag_start && !f.horiz && take_touch && oriole_finger_claim(&l)) {
    // Grabbed past the edge (mid-bounce) — resume rubber-band from the same spot without a jump
    l.g_start = l.scroll > l.top ? l.top + rubber_inv(l.scroll - l.top) : l.scroll < mn ? mn + rubber_inv(l.scroll - mn) : l.scroll;
    l.g_ref = f.y, l.back_on = false;
  }
  if (f.owner == &l) {
    if (f.down) {  // dragging — 1:1 with finger, rubber-band past the edges
      const float raw = l.g_start + f.y - l.g_ref;
      l.scroll = raw > l.top ? l.top + oriole_rubber(raw - l.top) : raw < mn ? mn + oriole_rubber(raw - mn) : raw;
    } else if (f.released) {
      l.fling_v = f.vy, l.flinging = true;
    }
  }
  if (l.flinging) {
    // Approaching an edge: decide based on the velocity it would have upon reaching it (inertia decays by 3.2 px/s per
    // pixel traveled). Slow and medium — spring that docks at the edge and overshoots by over px
    const float edge = l.fling_v > 0 ? l.top : mn, d = fabsf(edge - l.scroll), v = fabsf(l.fling_v);
    const bool inside = l.scroll <= l.top && l.scroll >= mn;
    if (inside && d > 0.5f && d <= DOCK_ZONE) {
      const float ve = v - 3.2f * d;
      if (ve > 0 && ve < DOCK_FAST) {
        const float u = oriole_clamp01((ve - DOCK_SOFT) / (DOCK_FAST - DOCK_SOFT)), over = u * u * (3 - 2 * u) * ve / 60.8f;
        l.back = {l.scroll, l.fling_v, edge};
        l.back_k = oriole_spring(2 * ORIOLE_PI / dock_w(d, v, over), 1);
        l.back_on = true, l.flinging = false;
      }
    }
  }
  if (l.flinging) {  // inertia decays; past the edge — spring back keeping the current velocity
    l.scroll += l.fling_v * dt;
    l.fling_v *= expf(-dt * 3.2f);
    if (l.scroll > l.top || l.scroll < mn) {
      l.flinging = false;
      l.back = {l.scroll, l.fling_v, l.scroll > l.top ? l.top : mn};
      l.back_k = back_k(l.fling_v);
      l.back_on = true;
    } else if (fabsf(l.fling_v) < 8) {
      l.flinging = false;
    }
  } else if (!(f.owner == &l && f.down) && !l.back_on && (l.scroll > l.top + 0.05f || l.scroll < mn - 0.05f)) {
    l.back = {l.scroll, 0, l.scroll > l.top ? l.top : mn};  // released past the edge
    l.back_k = back_k(0);
    l.back_on = true;
  }
  if (l.back_on) {
    oriole_spring_run(l.back, l.back_k, dt);
    l.scroll = l.back.x;
    if (fabsf(l.back.x - l.back.target) < 0.05f && fabsf(l.back.v) < 2) l.scroll = l.back.target, l.back_on = false;
  }
  l.moving = fabsf(l.scroll - l.last) > 0.01f;
  l.last = l.scroll;
  layout(l, l.scroll);
}

float oriole_list_progress(const OrioleList &l) {
  const float range = l.top - oriole_list_min(l);
  return range > 1 ? oriole_clamp01((l.top - l.scroll) / range) : 0;
}

float oriole_list_visible(const OrioleList &l) {
  return oriole_clamp01((l.bottom - l.top) / fmaxf(l.total, 1));
}

int oriole_list_hit(const OrioleList &l, float y) {
  for (int i = 0; i < l.n; i++)
    if (y >= l.fx[i].top && y <= l.fx[i].top + l.h[i] * l.fx[i].s) return i;
  return -1;
}
