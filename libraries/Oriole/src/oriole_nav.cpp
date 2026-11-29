// Oriole UI layer: Wear OS 6-style navigation — main screen and screens opened on top of it.
//
// Motion tokens match AmoledWear (wear_nav.cpp, docs/research/notes/motion_tokens.md):
//   open (Android 16, PredictiveBackNavHost): incoming — slide from W/2 (300/0.8), scale from 0.8 (500/1), fade in
//   (1500/1); outgoing — scale to 0.85 (150/1), slide to -W/2 (200/0.8), dim to 0.6 (1400/1);
//   back — swipe from left edge (30 dp): finger drives progress; top screen slides out to W and scales down to
//   0.8, underlying screen emerges from -W/2, scale 0.8, alpha 0.5; released past halfway or flung at 800 dp/s —
//   settles with 1500/1 spring, otherwise snaps back.
//
// In AmoledWear both screens are PSRAM snapshots during transitions (sliding/scaling a pre-rendered image, ~13 ms/frame,
// and the transition starts 3-5 frames late while the new screen renders into its snapshot). Here there are no snapshots:
// each screen places its items through a view (OrioleView: offset, scale about center, alpha) and renders live — the
// transition starts on the same frame, and only changed regions are sent over the bus as usual in Oriole. Matching snapshots:
//   * the scaled-down underlying screen stays circular — everything outside its circle is clipped to black (oriole_clip_circle);
//   * under the incoming screen sits a black circle of its size: translucent while fading in, then opaque.
//
// Watch face underneath everything (oriole_nav_face): main screen sits above it, transitioning between them like Fade
// for an over-face screen (single spring p: 0 = face, 1 = main). Swipe up on face: p = finger_travel / 280, face moves
// up by 70*p, scales toward 0.92 and fades out over the first half; main enters from below in the second half (70*(1 - p) -> 0),
// scaling from 1.08 to 1 and fading in. Swipe down from the top edge of main — exact mirror: main exits downward,
// face enters from above. They are never visible simultaneously, and main does not slide across the whole screen:
// previously it slid the full screen height, causing off-edge content (e.g. a scrolled-out list header) to glide over the face.
// From a screen opened on top of main, its own gesture applies (OrioleScreen::home): down from top edge works the same,
// up from bottom edge is mirrored (screen exits upward, face enters from below, page dots stretch — like back from weather over face).
// Arriving on the face closes any open screen and resets main to the start (calls its enter).
//
// Screen directly over the face (oriole_nav_face_open): single spring q (0 = face, 1 = screen) with per-effect views
// derived from q (ORIOLE_FX_*). Back gesture from bottom scrubs the same transition: q = 1 - travel/280,
// and content also tracks the finger slightly (quarter of travel, springing back on release). Both have black backgrounds,
// so no backing circle, no clipping, and no full-screen redraw are needed: items report their own damage and only those
// go out over the bus.
#include "oriole_internal.h"

#pragma GCC optimize("O3", "fast-math")

#define CX (ORIOLE_W / 2.0f)

enum { V_HOME, V_TOP, V_OPEN, V_BACK };
// Screen stack: scr[0] is main, scr[1..depth] are opened on top (from main or from an open screen, up to NAV_MAX).
// Android 16 transition and swipe-back always operate between the top two: scr[depth - 1] ("lower", view v_home) and
// scr[depth] (view v_top); back pops one level. Any lower screens remain hidden.
#define NAV_MAX 6
static OrioleScreen scr[NAV_MAX + 1];
static int depth;
static int view = V_HOME;
static bool back_drag, clip, settle_frame;
static volatile bool cmd_back;
static float back_zone = 60;
static OrioleSpring t_slide, t_scale, t_fade, t_oscale, t_oslide, t_ofade, back_p;
static OrioleSpringK K_IN_SLIDE, K_IN_SCALE, K_IN_FADE, K_OUT_SCALE, K_OUT_SLIDE, K_OUT_FADE, K_DONE;
static struct {
  float nx, ns, na, ox, os, oa;  // incoming/top (n) and outgoing/main (o): offset, scale, alpha
} T;
static OrioleView v_home, v_top;
static OrioleItem cover;  // black circle under the open screen during transition
static bool hide_under; // top screen is opaque this frame — skip drawing underlying screen beneath it
static int nav_owner;   // back-gesture owner token (address for oriole_finger_claim)

// Watch face underneath everything
static OrioleScreen face;
static bool has_face, sheet_drag;
static bool sheet_in;  // transitioning toward main (leaving face); false = toward face
static bool main_seen;  // main was visible since last arriving on face (on arrival: close stack and reset)
static float sheet_dir = 1;  // 1 = up to main (down to face), -1 = up to face (bottom-edge gesture)
static OrioleSpring sheet = {1, 0, 1};  // 0 = face, 1 = main
static OrioleSpring sheet_pull;  // bottom-edge gesture to face: pull distance in px (for page dots)
static float sheet_g0, face_zone = 90;
static volatile int cmd_face = -1;
static int sheet_owner;
static OrioleView v_face;

// Screen directly over watch face
#define OVER_ZONE 70.0f     // back gesture: swipe up starting below H - 70
#define OVER_TRAVEL 280.0f  // upward finger travel in px for full return to face
const char *const ORIOLE_FX_NAME[ORIOLE_FX_COUNT] = {"Zoom", "Fade", "Slide"};
static OrioleScreen over;
static bool over_on, over_drag, over_closing;
static uint8_t over_fx;
static float over_x, over_y, over_s;  // launch origin: item center and size relative to screen
static OrioleSpring over_q, over_pull;  // 0 = face, 1 = screen; bottom pull distance in px
static OrioleSpringK K_OVER_IN, K_OVER_OUT, K_PULL;
static int over_owner;
static OrioleView v_over;
static OrioleItem over_cover;  // Zoom: black "card" under the screen so the face doesn't bleed through

// Two-phase swipe-up from apps: first swipe-up shows a temporary bottom overlay, second returns to watch face
#define HINT_MS 2500u
static uint32_t hint_until;
static OrioleSpring hint_s;
static OrioleSpringK K_HINT;
static int hint_owner;

static void hint_clear() {
  hint_until = 0;
}
static bool hint_active() {
  return hint_until && (int32_t)(oriole_ms() - hint_until) < 0;
}
static void hint_arm() {
  hint_until = (oriole_ms() + HINT_MS) | 1;
}

void oriole_view_commit(OrioleItem &it, const OrioleView &v) {
  it.x = oriole_view_x(v, it.x), it.y = oriole_view_y(v, it.y);
  if (it.kind == HI_LINE) it.w = oriole_view_x(v, it.w), it.h = oriole_view_y(v, it.h);  // the line's other end
  it.scale *= v.s, it.alpha *= v.a;
  if (v.over && v.a < 0.999f) it.on_black = false, it.on = nullptr;  // background under screen is neither black nor solid
  oriole_item_commit(it);
}

void oriole_nav_begin(const OrioleScreen &h) {
  scr[0] = h;
  K_IN_SLIDE = oriole_spring(oriole_stiff(300), 0.8f);
  K_IN_SCALE = oriole_spring(oriole_stiff(500), 1);
  K_IN_FADE = oriole_spring(oriole_stiff(1500), 1);
  K_OUT_SCALE = oriole_spring(oriole_stiff(150), 1);
  K_OUT_SLIDE = oriole_spring(oriole_stiff(200), 0.8f);
  K_OUT_FADE = oriole_spring(oriole_stiff(1400), 1);
  K_DONE = oriole_spring(oriole_stiff(1500), 1);
  K_HINT = oriole_spring(0.22f, 1);
  cover.kind = HI_CIRCLE, cover.color = 0, cover.alpha = 0;
  oriole_command("back", [](const char *) { cmd_back = true; });
}

bool oriole_nav_open(const OrioleScreen &s) {
  hint_clear();
  if (has_face && over_on && over_q.target > 0.5f) {
    // Opened from a screen over the face (e.g. Weather -> Forecast, Gemini -> History, or tapping a banner):
    // show it as the over-face screen instead of mutating the hidden main stack while sheet == 0
    if (over.layout) over.layout({0, 0, 1, 0});
    over = s, over_closing = false, over_drag = false;
    if (over.enter) over.enter();
    const void *owner = oriole_finger.owner;
    oriole_finger.owner = &over_owner;
    if (over.update) over.update(0);
    oriole_finger.owner = owner;
    return true;
  }
  if (has_face && (sheet_drag || sheet.target < 0.5f)) return false;  // never open on hidden main stack while on/going to face
  if ((view != V_HOME && view != V_TOP) || depth >= NAV_MAX) return false;
  if (has_face && !sheet_drag && sheet.target == 1) oriole_spring_set(sheet, 1);  // main was still settling — snap in place
  OrioleScreen &top = scr[++depth];
  top = s;
  if (top.enter) top.enter();
  const void *owner = oriole_finger.owner;  // don't pass this frame's finger to the newly opened screen
  oriole_finger.owner = &nav_owner;
  if (top.update) top.update(0);
  oriole_finger.owner = owner;
  t_slide = t_scale = t_fade = t_oscale = t_oslide = t_ofade = {0, 0, 1};
  view = V_OPEN;
  return true;
}

void oriole_nav_back() {
  hint_clear();
  cmd_back = true;
}

void oriole_nav_back_zone(float x) {
  back_zone = x;
}

bool oriole_nav_at_home() {  // main is settled or already settling into view (released) and visible
  return view == V_HOME && (!has_face || (!sheet_drag && sheet.target == 1 && sheet.x > 0.5f));
}

void oriole_nav_face(const OrioleScreen &f, float zone) {
  face = f, has_face = true, face_zone = zone;
  oriole_spring_set(sheet, 0);
  K_OVER_IN = oriole_spring(0.45f, 0.9f);  // open: ~0.45 s, minimal overshoot
  K_OVER_OUT = oriole_spring(0.38f, 1);    // close (with finger velocity)
  K_PULL = oriole_spring(0.3f, 1);
  over_cover.kind = HI_CIRCLE, over_cover.color = 0, over_cover.alpha = 0;
  if (face.enter) face.enter();
  oriole_command("face", [](const char *a) { cmd_face = strstr(a, "off") ? 1 : 0; });
}

void oriole_nav_to_face(bool f) {
  hint_clear();
  cmd_face = f ? 0 : 1;
}

bool oriole_nav_on_face() {
  return has_face && !over_on && !sheet_drag && sheet.x == 0 && sheet.target == 0;
}

void oriole_nav_home() {
  hint_clear();
  if (!has_face) return;
  if (over_on && over_q.target > 0.5f) cmd_back = true;
  else if (!oriole_nav_on_face()) cmd_face = 0;
}

float oriole_nav_home_hint() {
  return oriole_clamp01(hint_s.x);
}

void oriole_nav_face_open(const OrioleScreen &s, uint8_t fx, float x, float y, float w, float h) {
  if (!oriole_nav_on_face()) return;
  hint_clear();
  over = s, over_on = true, over_fx = fx < ORIOLE_FX_COUNT ? fx : 0, over_closing = false, over_drag = false;
  over_x = x, over_y = y, over_s = fmaxf(w, h) / ORIOLE_W;
  oriole_spring_set(over_q, 0), oriole_spring_set(over_pull, 0);
  over_q.target = 1;
  if (over.enter) over.enter();
  const void *owner = oriole_finger.owner;  // don't pass this frame's tap to the newly opened screen
  oriole_finger.owner = &over_owner;
  if (over.update) over.update(0);
  oriole_finger.owner = owner;
}

float oriole_nav_pull() {
  return fmaxf(0, over_on ? over_pull.x : sheet_pull.x);
}

// Screen over watch face: bottom back gesture and springs; returns true if screen is open or being dragged
// (owns finger), false if absent or already closing (finger goes to face/main while close finishes)
static bool over_update(float dt) {
  if (!over_on) return false;
  OrioleFinger &f = oriole_finger;
  // Accept back gesture only while open or opening. Once closing (released and springing shut), ignore gestures:
  // otherwise an immediate swipe-up to open main after "back" would grab the closing screen as a new back drag,
  // snapping its progress back near open and flashing the weather screen for a split second
  const bool open = over_q.target > 0.5f;
  // Over-face gesture: menus (ORIOLE_HOME_DOWN) disable bottom swipe-up (close via top-edge swipe-down or own back);
  // apps (ORIOLE_HOME_UP / ORIOLE_HOME_BOTH) require two-phased swipe-up (first shows bottom overlay, second returns home)
  if (open && f.drag_start && !f.horiz && !over_drag) {
    if (over.home == ORIOLE_HOME_DOWN) {
      if (f.y > f.y0 && f.y0 < face_zone && oriole_finger_claim(&over_owner))
        hint_clear(), over_closing = true, over_q.target = 0;
    } else if (over.home & ORIOLE_HOME_UP) {
      if (f.y < f.y0 && f.y0 > ORIOLE_H - OVER_ZONE) {
        if (hint_active()) {
          if (oriole_finger_claim(&over_owner)) hint_clear(), over_drag = over_closing = true;
        } else if (oriole_finger_claim(&hint_owner)) {
          hint_arm();
        }
      }
    }
  }
  if (cmd_back) {
    cmd_back = false;
    hint_clear();
    if (!over_drag) over_closing = true, over_q.target = 0;
  }
  if (over_drag) {
    if (f.down && f.owner == &over_owner) {  // transition follows finger
      const float d = fmaxf(0, f.y0 - f.y);
      over_pull.x = d, over_pull.v = -f.vy, over_pull.target = 0;
      over_q.x = 1 - oriole_clamp01(d / OVER_TRAVEL), over_q.v = f.vy / OVER_TRAVEL;
    } else {  // released: past a third of travel or upward fling > 700 px/s -> close, else snap back
      over_drag = false;
      over_q.target = over_q.x < 0.67f || f.vy < -700 ? 0 : 1;
    }
  }
  if (!over_drag) {
    oriole_spring_run(over_q, over_q.target > 0.5f ? K_OVER_IN : K_OVER_OUT, dt);
    oriole_spring_run(over_pull, K_PULL, dt);
  }
  const bool rest = !over_drag && over_q.x == over_q.target;
  if (rest && over_q.x == 1) {
    over_closing = false;
    if (over_pull.x == 0 && over.update) over.update(dt);  // run screen input and springs only when settled
  }
  if (rest && over_q.x == 0 && over_pull.x == 0) {  // closed: hide and clear
    if (over.layout) over.layout({0, 0, 1, 0});
    over = {}, over_on = false;
  }
  return over_on && (over_drag || over_q.target > 0.5f);  // when closing, hand finger back to face and main
}

// Compute views for the face (vf) and over-face screen (vo) from transition spring q
static void over_views(OrioleView &vf, OrioleView &vo) {
  const float q = over_q.x, lift = 0.25f * over_pull.x;
  switch (over_fx) {
    case ORIOLE_FX_ZOOM: {
      // Screen expands from the tapped item (starting at its size and center) and fades in over the first third;
      // face fades out beneath it. Back reverses the path, but face fades in earlier so it's visible while dragging.
      // A black circle of the screen's size (over_cover) sits underneath so the screen reads as an opaque card rather
      // than text floating over watch digits. Face stays unscaled: previously it also zoomed in (up to 1.35x),
      // but scaling huge watch digits is the most expensive work in a frame (1.2x face -> 16 ms/core and tearing)
      const float s = over_s + (1 - over_s) * q;
      vo = {(over_x - CX) * (1 - q), (over_y - CX) * (1 - q) - lift, s, oriole_clamp01(q * 3), true};
      vf = {0, 0, 1, oriole_clamp01(1 - q / (over_closing ? 0.65f : 0.35f))};
      break;
    }
    case ORIOLE_FX_FADE: {
      // Material fade through: outgoing fades out in the first 35%, incoming fades in after while scaling from 0.92;
      // they are never visible simultaneously. Back is one continuous upward motion along q (both during and after drag):
      // screen moves up by T*(1 - q), scales toward 0.92 and fades out in the first half; face enters from below at the
      // same speed (T*q -> 0), scaling from 1.08 to 1 and fading in — exact mirror. T = 70 px (quarter of finger travel).
      // Because they never overlap, scaling huge digits on a black background fits within the frame budget
      if (!over_closing) {
        const float k = oriole_clamp01((q - 0.35f) / 0.65f);
        vo = {0, -lift, 0.92f + 0.08f * k, k, true};
        vf = {0, 0, 1, oriole_clamp01(1 - q / 0.35f)};
      } else {
        const float T = 0.25f * OVER_TRAVEL, k = oriole_clamp01((q - 0.5f) / 0.5f), kf = oriole_clamp01((0.5f - q) / 0.5f);
        vo = {0, -(1 - q) * T, 0.92f + 0.08f * k, k, true};
        vf = {0, q * T, 1 + 0.08f * (1 - kf), kf};
      }
      break;
    }
    default: {  // ORIOLE_FX_SLIDE: both shift up by 0.3 of screen height on open and back (matching finger direction);
      // like fade through, they never overlap: outgoing fades out first, then incoming fades in
      const float D = ORIOLE_H * 0.3f;
      if (!over_closing) {
        vo = {0, (1 - q) * D, 1, oriole_clamp01((q - 0.4f) / 0.6f), true};
        vf = {0, -q * D, 1, oriole_clamp01(1 - q / 0.4f)};
      } else {
        vo = {0, -(1 - q) * D, 1, oriole_clamp01((q - 0.5f) / 0.5f), true};
        vf = {0, q * D, 1, oriole_clamp01((0.5f - q) / 0.5f)};
      }
      break;
    }
  }
  // Sub-percent scale deltas are invisible, while scaled rendering is much more expensive: snap near 1 to 1
  if (fabsf(vo.s - 1) < 0.006f) vo.s = 1;
  if (fabsf(vf.s - 1) < 0.006f) vf.s = 1;
  // When face is invisible or covered by the black card, background is black: dim color directly instead of blending (much faster)
  over_cover.alpha = 0;
  if (over_fx == ORIOLE_FX_ZOOM && vf.a > 0) {
    // Card reaches full opacity by 1/6 of the transition while still small: a translucent black circle blends every
    // pixel underneath (10 ms/frame when large), whereas an opaque one is a fast fill and skips drawing the face beneath
    over_cover.x = CX + vo.x, over_cover.y = CX + vo.y, over_cover.r = CX * vo.s;
    over_cover.alpha = over_closing ? vo.a : oriole_clamp01(q * 6);
  }
  if (vf.a <= 0 || over_cover.alpha > 0) vo.over = false;
}

// Arrived on watch face: close any screen opened on main and reset main to the start (enter) so it opens fresh
// next time. In contrast, swiping back from left edge on an open screen leaves main where it was
static void face_arrived() {
  hint_clear();
  if (!main_seen && view == V_HOME && depth == 0) return;
  const bool was_main = main_seen;
  main_seen = false;
  if (view != V_HOME || depth > 0) {
    for (; depth > 0; depth--)
      if (scr[depth].layout) scr[depth].layout({0, 0, 1, 0});
    view = V_HOME, back_drag = false;
  }
  if (was_main && scr[0].enter) scr[0].enter();
}

// Gesture from main to watch face: 1 = swipe down from top edge, -1 = up from bottom edge, 0 = none.
// Determined by the top open screen or main itself (OrioleScreen::home; 0 defaults to down).
// Restricted to the edge so the rest of the screen stays available for list scrolling
static float home_gesture(const OrioleFinger &f) {
  uint8_t g = scr[depth].home;
  if (!g) g = ORIOLE_HOME_DOWN;
  if (g & ORIOLE_HOME_DOWN && f.y > f.y0 && f.y0 < face_zone) return hint_clear(), 1;
  if (g & ORIOLE_HOME_UP && f.y < f.y0 && f.y0 > ORIOLE_H - OVER_ZONE) {
    if (hint_active()) return hint_clear(), -1;
    if (oriole_finger_claim(&hint_owner)) hint_arm();
    return 0;
  }
  return 0;
}

// Watch face and main above it: gesture handling and spring settle; returns true when main may receive finger input
// (settled or settling into view after release). While main is being dragged, returns false; once released, the next
// touch already belongs to main so lists can be scrolled while settling (otherwise swipes during that ~0.4 s were lost)
static bool sheet_update(float dt) {
  OrioleFinger &f = oriole_finger;
  const bool up = sheet.target > 0.5f;
  const bool here = view == V_HOME || view == V_TOP;  // not mid-Android-16 transition between stack screens
  // Swipe up anywhere on face; from main or a screen on top of it, use its configured home gesture
  if (f.drag_start && !f.horiz && here && !sheet_drag) {
    const float dir = up ? home_gesture(f) : f.y < f.y0 ? 1 : 0;
    if (dir != 0 && oriole_finger_claim(&sheet_owner)) {
      // Caught mid-flight moving the same direction: continue smoothly without jumping. Opposite direction
      // (e.g. left weather upward then immediately swiped up to main): finish previous immediately, start fresh
      if (sheet.x != sheet.target && dir != sheet_dir) {
        oriole_spring_set(sheet, sheet.target), oriole_spring_set(sheet_pull, 0);
        if (sheet.x == 0) face_arrived();
      }
      // Decide transition direction only from rest so the currently visible screen's scale doesn't jump if caught mid-flight
      if (sheet.x == sheet.target) sheet_in = sheet.x < 0.5f, sheet_dir = dir;
      sheet_drag = true, sheet_g0 = sheet.x;
      // If an over-face screen was still finishing its close, snap it shut: the new gesture is for something else
      if (over_on) oriole_spring_set(over_q, 0), oriole_spring_set(over_pull, 0);
    }
  }
  if (cmd_face >= 0) {
    if ((here || cmd_face == 0) && !sheet_drag) {
      if (sheet.x == sheet.target) {  // from rest; mid-flight keeps the current transition direction
        sheet_in = cmd_face == 1;
        sheet_dir = cmd_face == 0 && view == V_TOP && scr[depth].home == ORIOLE_HOME_UP ? -1 : 1;
      }
      sheet.target = cmd_face;
    }
    cmd_face = -1;
  }
  if (sheet_drag) {
    if (f.down && f.owner == &sheet_owner) {  // transition follows finger: 280 px travel, same as over-face back
      const float d = (f.y0 - f.y) * sheet_dir;  // px toward main
      sheet.x = oriole_clamp01(sheet_g0 + d / OVER_TRAVEL), sheet.v = -f.vy * sheet_dir / OVER_TRAVEL;
      sheet_pull = {sheet_dir < 0 ? fmaxf(0, f.y0 - f.y) : 0, -f.vy, 0};
    } else {  // released: fling faster than 700 px/s follows fling direction, otherwise past one-third of travel
      sheet_drag = false;
      const float u = -f.vy * sheet_dir;  // velocity toward main, px/s
      sheet.target = u > 700 ? 1 : u < -700 ? 0 : sheet_in ? (sheet.x > 0.33f ? 1 : 0) : (sheet.x < 0.67f ? 0 : 1);
    }
  }
  if (!sheet_drag) {
    oriole_spring_run(sheet, sheet.target > 0.5f ? K_OVER_IN : K_OVER_OUT, dt);  // same springs as Fade
    oriole_spring_run(sheet_pull, K_PULL, dt);
  }
  if (sheet.x > 0) main_seen = true;
  const bool rest = !sheet_drag && sheet.x == sheet.target;
  if (rest && sheet.x == 0) {
    face_arrived();
    if (face.update) face.update(dt);  // run face input and springs only when settled
  }
  return !sheet_drag && sheet.target == 1;
}

void oriole_nav_update(float dt) {
  OrioleFinger &f = oriole_finger;
  const bool main_on = !has_face || (!over_update(dt) && sheet_update(dt));
  if (!main_on && !over_on) cmd_back = false;  // nowhere to go back on the face: don't queue for the next screen
  if (main_on) switch (view) {
    case V_HOME:  // back from main (left-edge swipe or back command) returns to face
      if (has_face && (cmd_back || (f.drag_start && f.horiz && f.x > f.x0 && f.x0 < back_zone &&
                                    oriole_finger_claim(&nav_owner))))
        cmd_face = 0;
      cmd_back = false;
      if (scr[0].update) scr[0].update(dt);  // may open a screen (oriole_nav_open), switching view to V_OPEN below
      break;
    case V_TOP: {
      bool go = f.drag_start && f.horiz && f.x > f.x0 && f.x0 < back_zone && oriole_finger_claim(&nav_owner);
      if (cmd_back) cmd_back = false, go = true;
      if (go) {
        hint_clear();
        back_drag = f.owner == &nav_owner && f.down;
        back_p = {0, 0, back_drag ? 0.0f : 1.0f};
        view = V_BACK;
        break;
      }
      if (scr[depth].update) scr[depth].update(dt);  // may push another screen on top, switching to V_OPEN
      break;
    }
    case V_OPEN:
      oriole_spring_run(t_slide, K_IN_SLIDE, dt), oriole_spring_run(t_scale, K_IN_SCALE, dt);
      oriole_spring_run(t_fade, K_IN_FADE, dt), oriole_spring_run(t_oscale, K_OUT_SCALE, dt);
      oriole_spring_run(t_oslide, K_OUT_SLIDE, dt), oriole_spring_run(t_ofade, K_OUT_FADE, dt);
      if (fabsf(t_slide.x - 1) < 0.002f && fabsf(t_slide.v) < 0.05f && fabsf(t_scale.x - 1) < 0.002f) view = V_TOP;
      break;
    case V_BACK:
      if (back_drag) {
        if (f.down) {
          back_p.x = oriole_clamp01((f.x - f.x0) / (ORIOLE_W - f.x0)), back_p.v = 0;
        } else {  // released: past halfway or fling faster than 800 dp/s -> go back, else cancel
          back_drag = false;
          back_p.target = back_p.x > 0.5f || f.vx > 1600 ? 1 : 0;
          back_p.v = f.vx / ORIOLE_W;
        }
      }
      if (!back_drag) oriole_spring_run(back_p, K_DONE, dt);
      if (!back_drag && fabsf(back_p.x - back_p.target) < 0.002f && fabsf(back_p.v) < 0.05f) {
        if (back_p.target > 0.5f) {  // popped top screen: hide it and step down a level
          if (scr[depth].layout) scr[depth].layout({0, 0, 1, 0});
          depth--;
        }
        view = depth ? V_TOP : V_HOME;
      }
      break;
  }
  // Screen views for this frame
  const OrioleView id{}, hidden = {0, 0, 1, 0};
  clip = false;
  if (view == V_OPEN) {
    T.nx = (1 - t_slide.x) * ORIOLE_W / 2, T.ns = fminf(1, 0.8f + 0.2f * t_scale.x), T.na = oriole_clamp01(t_fade.x);
    T.ox = -t_oslide.x * ORIOLE_W / 2, T.os = 1 - 0.15f * t_oscale.x, T.oa = 1 - 0.4f * oriole_clamp01(t_ofade.x);
  } else if (view == V_BACK) {
    const float p = oriole_clamp01(back_p.x);
    T.nx = p * ORIOLE_W, T.ns = 1 - 0.2f * p, T.na = 1;
    T.ox = -(1 - p) * ORIOLE_W / 2, T.os = 0.8f + 0.2f * p, T.oa = 0.5f + 0.5f * p;
  }
  if ((view == V_OPEN || view == V_BACK) && (!has_face || sheet.x > 0.0005f)) {
    v_home = {T.ox, 0, T.os, T.oa};
    v_top = {T.nx, 0, T.ns, T.na, true};
    clip = true;
    cover.x = CX + T.nx, cover.y = CX, cover.r = CX * T.ns;
    // Black circle under the open screen becomes opaque by a quarter of its fade-in: a translucent circle blends
    // every pixel underneath (the scaled-down main screen with cards), costing 2-4 ms/core (22 ms frames in Settings).
    // Once opaque, it's a fast fill, main underneath is skipped, and top screen items dim directly on black
    cover.alpha = view == V_OPEN && scr[depth].opaque && T.na < 0.999f ? 0 : oriole_clamp01(T.na * 4);
    hide_under = cover.alpha >= 0.999f;
    if (hide_under) v_top.over = false;
    oriole_damage_all();  // scaled-down main is circle-clipped — simpler to redraw everything (all of it changes anyway)
    settle_frame = true;
  } else {
    v_home = view == V_HOME ? id : hidden;
    v_top = view == V_TOP ? id : hidden;
    cover.alpha = 0, hide_under = false;
    if (settle_frame) oriole_damage_all(), settle_frame = false;  // clean redraw on the frame after transition
  }
  // Face and main along progress p (0 = face, 1 = main): outgoing fades out over the first half and scales toward
  // 0.92, incoming fades in over the second half scaling from 1.08 to 1 (like Fade back). Both track the finger by a
  // quarter of its travel (up toward main, down toward face). Both have black backgrounds and never overlap —
  // no backing circle and no full-screen redraw needed: items report their own damage
  if (has_face) {
    const float p = sheet.x, T = 0.25f * OVER_TRAVEL, oy = sheet_dir * (1 - p) * T;  // sheet_dir < 0 = mirrored
    if (p <= 0.0005f) {
      v_face = id, v_home = v_top = hidden;
    } else if (p >= 0.9995f) {
      v_face = hidden, v_home.y += oy, v_top.y += oy;
    } else {
      const float kf = oriole_clamp01(1 - p / 0.5f), km = oriole_clamp01((p - 0.5f) / 0.5f);  // face / main alpha
      float sf = sheet_in ? 0.92f + 0.08f * kf : 1 + 0.08f * (1 - kf);
      float sm = sheet_in ? 1 + 0.08f * (1 - km) : 0.92f + 0.08f * km;
      if (fabsf(sf - 1) < 0.006f) sf = 1;  // sub-percent scale is invisible, while scaled rendering is costly
      if (fabsf(sm - 1) < 0.006f) sm = 1;
      v_face = {0, -sheet_dir * p * T, sf, kf};
      for (OrioleView *v : {&v_home, &v_top}) v->y += oy, v->s *= sm, v->a *= km, v->over = false;
    }
    if (p != sheet.target || sheet_drag || sheet_pull.x != 0) oriole_subpixel = true, settle_frame = true;
    if (over_on) {  // screen over face (main is tucked below)
      over_views(v_face, v_over);
      if (over_drag || over_q.x != over_q.target || over_pull.x != 0) oriole_subpixel = true;
    }
    if (face.layout) face.layout(v_face);
  }
  // v_home goes to the lower of the top two (main itself when depth == 0), v_top goes to the top screen
  if (depth == 0) {
    if (scr[0].layout) scr[0].layout(v_home);
  } else {
    if (scr[depth - 1].layout) scr[depth - 1].layout(v_home);
    if (scr[depth].layout) scr[depth].layout(v_top);
  }
  if (over_on && over.layout) over.layout(v_over);
  if (!over_on) over_cover.alpha = 0;
  hint_s.target = hint_active() ? 1.0f : 0.0f;
  oriole_spring_run(hint_s, K_HINT, dt);
  oriole_item_commit(over_cover);
  oriole_item_commit(cover);
}

// Band is completely covered by circle (cx, cy, r): both top and bottom rows lie inside it across the full screen chord
static bool band_under(float cx, float cy, float r) {
  for (int k = 0; k < 2; k++) {
    const float y = k ? hb.y + hb.rows - 0.5f : hb.y + 0.5f, ds = y - CX, dc = y - cy;
    if (fabsf(dc) >= r) return false;
    const float hs = oriole_sqrt(fmaxf(0, CX * CX - ds * ds)), hc = oriole_sqrt(r * r - dc * dc);
    if (fmaxf(hb.x0, CX - hs) < cx - hc || fminf(hb.x1, CX + hs) > cx + hc) return false;
  }
  return true;
}

void oriole_nav_draw() {
  // Draw face only on rows not fully covered by main (which has a black backing circle) or by the Zoom black card:
  // where the card covers the entire row, skip both the face and the card itself
  const bool card = over_cover.shown && over_cover.alpha >= 0.999f;
  const bool under = card && band_under(over_cover.x, over_cover.y, over_cover.r);
  if (has_face && !under) {
    // Under an opaque card, only draw the face in this band to the left and right of what the card covers across all
    // band rows (using the row farthest from the card center): drawing huge digits behind the card is wasted work
    const int x0 = hb.x0, x1 = hb.x1;
    float hc = -1;
    if (card) {
      const float dm = fmaxf(fabsf(hb.y + 0.5f - over_cover.y), fabsf(hb.y + hb.rows - 0.5f - over_cover.y));
      if (dm < over_cover.r) hc = oriole_sqrt(over_cover.r * over_cover.r - dm * dm);
    }
    const int c0 = (int)(over_cover.x - hc) + 1, c1 = (int)(over_cover.x + hc) - 1;  // fully occluded span
    if (hc > 2 && c0 < c1) {
      if (c0 > x0) hb.x1 = min(x1, c0 - 1), face.draw ? face.draw() : (void)0, oriole_item_draw(over_cover);
      if (c1 < x1) hb.x0 = max(x0, c1 + 1), hb.x1 = x1, face.draw ? face.draw() : (void)0, oriole_item_draw(over_cover);
      hb.x0 = x0, hb.x1 = x1;
    } else {
      if (face.draw) face.draw();
      oriole_item_draw(over_cover);
    }
  }
  if (over_on && over.draw) over.draw();  // screen over watch face
  // Main is occluded behind an opaque open screen: draw it only to the left of the open screen's circle across all
  // rows of the band (left edge taken at the row farthest from center), like slide_draw in AmoledWear
  const int x0 = hb.x0, x1 = hb.x1;
  if (hide_under) {
    const float cx = CX + T.nx, r = CX * T.ns;
    const float dm = fmaxf(fabsf(hb.y + 0.5f - CX), fabsf(hb.y + hb.rows - 0.5f - CX));
    if (dm < r) hb.x1 = min(x1, (int)(cx - oriole_sqrt(r * r - dm * dm)) + 1);
  }
  const OrioleScreen &lo = scr[depth ? depth - 1 : 0];
  if (hb.x0 <= hb.x1) {
    if (lo.draw) lo.draw();
    if (clip) oriole_clip_circle(CX + T.ox, CX, CX * T.os);
  }
  hb.x0 = x0, hb.x1 = x1;
  oriole_item_draw(cover);
  if (depth && scr[depth].draw) scr[depth].draw();
}
