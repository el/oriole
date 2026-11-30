// Oriole — custom UI library for Waveshare ESP32-S3-Touch-AMOLED-1.75C, built from scratch for this hardware.
// No LVGL, Arduino_GFX, or sensor libraries: custom CO5300 display driver (QSPI + DMA, TE signal), custom
// CST9217 touch driver, custom frame engine and renderer. Uses Arduino only for setup()/loop() and Serial commands.
//
// Main difference from AmoledMotion: only what changed is sent to the screen. The display has its own RAM and the bus
// is the bottleneck (full circle takes 9.6 ms out of 16.7, docs/instruments.md). The sketch reports what changed
// (oriole_damage), the engine redraws and sends only the dirty row bands, and if nothing changed the frame is skipped.
//
// Frame pipeline (as in AmoledMotion, docs/smooth-motion.md, section 17):
//   TE signal → dirty 16-row bands: each core renders its half directly into a DMA buffer → DMA queue
//   → update(dt) — next frame state (core 1), while waiting for the next TE.
//
// Example:
//   static float x = 100;
//   static void update(float dt) { x += 60 * dt; oriole_damage_all(); }
//   static void draw() { oriole_circle(x, 233, 30, 0x40C4FF); }
//   void setup() { oriole_begin(update, draw); Serial.println("setup done"); }
//   void loop() { oriole_loop(); }
#pragma once

#include <Arduino.h>
#include <esp_timer.h>

#pragma GCC push_options
#pragma GCC optimize("O3", "fast-math")

#define ORIOLE_W 466
#define ORIOLE_H 466
#define ORIOLE_ROWS 16                                // rows per band
#define ORIOLE_BANDS ((ORIOLE_H + ORIOLE_ROWS - 1) / ORIOLE_ROWS)
#define ORIOLE_HOT IRAM_ATTR __attribute__((noinline))  // hot drawing code in internal IRAM

// ---------- Startup ----------
struct OrioleConfig {
  const char *name = "oriole";  // "<name> start" in log and prefix of the speed line
  uint8_t brightness = 180;   // 0..255
  uint32_t bus_hz = 80000000; // display bus: 80 MHz — full circle in 9.6 ms
  uint8_t buffers = 3;        // DMA buffers of 15 KB each in internal RAM
  bool two_cores = true;      // split wide bands across both cores
  bool touch = true;
  uint16_t report_ms = 5000;  // speed report interval in log (0 — disabled)
};
typedef void (*OrioleUpdate)(float dt);  // core 1, once per frame: animations, finger → oriole_damage
typedef void (*OrioleDraw)();            // both cores, per dirty band: draw everything intersecting it
bool oriole_begin(OrioleUpdate update, OrioleDraw draw, const OrioleConfig &cfg = OrioleConfig());
void oriole_loop();  // in loop(): serial commands, logging, instrumentation
void oriole_brightness(uint8_t level);
// Display: turn panel off (0x28 + 0x10 Sleep-In) — controller enters sleep; turn on — 0x11 + 120 ms + 0x29.
// Smooth brightness — call oriole_brightness each frame; Idle Mode (0x39/0x38) — for Always On (8 colors, lower current).
void oriole_display_on(bool on);
void oriole_display_idle(bool on);
bool oriole_display_is_on();
bool oriole_boot_click();  // BOOT button (GPIO0) pressed this frame, once per press (serial command `boot` does the same)
// PWR button — read by the AXP2101 PMIC (polled every 100 ms): events since last call as ORIOLE_PWR_* bits.
// Short press fires on release; long press after ~1.5 s while still held (holding 6–10 s powers off the board in hardware).
// Serial commands `pwr` and `pwr long` trigger the same. Requires touch (cfg.touch): PMIC shares its bus
enum : uint8_t { ORIOLE_PWR_CLICK = 1, ORIOLE_PWR_LONG = 2 };
uint8_t oriole_pwr_event();
bool oriole_palm_event();   // CST9217 hardware palm-cover detected since last call (serial command `palm` does the same)
bool oriole_palm_active();  // true while palm is covering the screen (or during brief post-lift debounce)
// Battery — from the same PMIC, updated every 2 s (callable from any task; serial command `battery` logs it)
struct OrioleBattery {
  bool ok;          // PMIC responded (ok = false — no data yet)
  bool present;     // battery connected
  bool usb;         // powered via USB
  bool charging;    // charging
  int8_t percent;   // 0..100 (PMIC fuel gauge), −1 — no battery
  uint16_t mv;      // battery voltage
};
OrioleBattery oriole_battery();
// Shared I2C bus (touch, AXP2101, codec, QMI8658 IMU — 0x6B), 400 kHz: device handle (nullptr if no response
// or touch disabled) and register access. The bus driver arbitrates tasks — safe from any task. Requires touch (cfg.touch)
struct i2c_master_dev_t;
typedef i2c_master_dev_t *OrioleI2c;
OrioleI2c oriole_i2c(uint8_t addr);
bool oriole_i2c_write(OrioleI2c d, uint8_t reg, uint8_t val);
bool oriole_i2c_read(OrioleI2c d, uint8_t reg, uint8_t *buf, int n);
// Audio: speaker (ES8311 codec + amp). fill(buf, n) is called from the audio task (core 0): write n mono 16-bit samples,
// return how many were written (fewer than n — rest is silence; >150 ms of silence shuts off the amp). Sample rate for
// MCLK = 256·fs (16 000 … 48 000). Requires touch (cfg.touch): codec shares its bus. Call only when audio is needed:
// I2S takes ~6 KB of internal RAM
typedef int (*OrioleAudioFill)(int16_t *buf, int n);
bool oriole_audio_begin(OrioleAudioFill fill, int sample_rate = 22050);
void oriole_audio_volume(int v);  // 0..100 (codec volume; 60 — same as AmoledAudio)
int oriole_audio_get_volume();
int oriole_audio_rate();          // the I2S sample rate (0 — oriole_audio_begin not called yet)
uint32_t oriole_audio_underruns();  // times the speaker ran out of samples while on (the sound task was late)
void oriole_audio_wake();           // wake codec/I2S immediately when audio/chime starts
// Microphones: the ES7210 (I2C 0x40, two mics), on the speaker's I2S in full duplex — the same sample rate
// (oriole_audio_begin first). On: the sink is called from the mic task (core 0) with n mono 16-bit samples (256 at a
// time); off: the channel stops and the mics power down. Gain 0..37 dB (steps of 3, then 34.5, 36, 37.5); channel:
// 0 — both mics mixed, 1 — MIC1 (left), 2 — MIC2 (right)
typedef void (*OrioleMicSink)(const int16_t *buf, int n);
bool oriole_mic_on(OrioleMicSink sink);
void oriole_mic_off();
bool oriole_mic_is_on();
void oriole_mic_gain(int db);
void oriole_mic_channel(int ch);
// Touch: disable (lock) — finger is hidden from everything; oriole_finger_blocked() — touched while disabled (once per
// touch, e.g. to show a hint)
void oriole_touch_on(bool on);
bool oriole_touch_is_on();
bool oriole_finger_blocked();

// ---------- Sleep: ESP32 light sleep (docs/oriole.md, section 12) ----------
// RAM and program state are preserved — on wake the board resumes where it left off, image appears in ~20–35 ms.
// To sleep, call oriole_sleep(ms) from update: the board sleeps once the frame reaches the screen. Display stays as the
// sketch left it: turn it off beforehand (oriole_display_on(false)) or leave a dim clock — the panel holds the image.
// Wakes on touch (does not trigger presses until released), BOOT (also not counted as a click), motion (if
// oriole_motion_begin), and timer (ms > 0). Next update sees oriole_woke(). On USB the board does not truly sleep by
// default (serial goes silent after sleep and flashing fails), and instead simulates sleep: same wake sources, same
// oriole_woke(), frames keep running as usual.
// PWR button cannot wake: its signal is not wired to the ESP32. Sleep time is tracked by fast RC ÷ 256: ~0.03% drift
// (default slow RC ran 0.5% fast)
enum : uint8_t { ORIOLE_WAKE_TOUCH = 1, ORIOLE_WAKE_BOOT, ORIOLE_WAKE_MOTION, ORIOLE_WAKE_TIMER, ORIOLE_WAKE_EXT };
void oriole_sleep(uint32_t ms = 0);  // from update; if already in simulated sleep — only updates the timer
uint8_t oriole_woke();               // in update: first frame after sleep — wake cause (ORIOLE_WAKE_*), else 0
bool oriole_asleep();                // in simulated sleep (on USB/BLE): update is paused until woken
void oriole_sleep_on_usb(bool on);   // allow real light sleep even on USB (for testing; off by default)
void oriole_stay_awake(bool hold);   // prevent real sleep while held (Wi-Fi, audio): refcounted, pair true/false
void oriole_wake_notify();           // wake a sleeping (awake-idle) frame task: notification, call, PWR, command
void oriole_sleep_wake_sources(bool touch, bool motion);  // which external sources can wake from sleep
// QMI8658 motion sensor (I2C 0x6B): Wake-on-Motion — monitors accelerometer autonomously and toggles INT1
// (GPIO21) on each sample above threshold (21 Hz low-power). Still board stays quiet, raising it triggers.
// Wakes only after the board has been still for 1.5 s: putting it to sleep in hand (BOOT) won't wake until set down
// and picked up again.
// Call in setup (waits up to 0.5 s for sensor); no other data in this mode. Requires touch (cfg.touch): shares its bus
bool oriole_motion_begin(int mg = 250);
void oriole_motion_enable(bool on);  // power down / restore QMI8658 accelerometer (e.g. Night Mode); safe from any task
bool oriole_motion_data(bool on);  // true: wake-on-motion off, so oriole_accel has data; false: back on (I2C)
bool oriole_accel(float *x, float *y, float *z);  // the accelerometer, g (after oriole_motion_begin; not from the frame task)
uint32_t oriole_motion_count();      // number of motion triggers since boot (increments while board is moving)

// ---------- Damage tracking ----------
// Region (inclusive) will be redrawn next frame. Call from update (or from commands).
// If nothing is damaged in a frame, nothing is rendered or sent over the bus.
void oriole_damage(int x0, int y0, int x1, int y1);
void oriole_damage_f(float x0, float y0, float x1, float y1);  // fractional edges — padded by 1 px
void oriole_damage_all();

// ---------- Band currently being rendered by this task ----------
struct OrioleBand {
  uint16_t *buf;  // DMA buffer in display pixel format
  int y, rows;    // band rows
  int x0, x1;     // columns owned by THIS task (only touch these)
  int bx, w;      // first column of buffer and its width
};
extern __thread OrioleBand hb;
static inline uint16_t *oriole_row(int y) {
  return hb.buf + (y - hb.y) * hb.w - hb.bx;
}
static inline bool oriole_hits(float x0, float y0, float x1, float y1) {  // whether a shape intersects this task's slice of the band
  return y1 >= hb.y && y0 < hb.y + hb.rows && x1 >= hb.x0 && x0 <= hb.x1;
}

// ---------- Color: RGB565 in display byte order (big-endian) ----------
static inline uint16_t oriole_565(uint32_t rgb) {
  const uint16_t c = ((rgb >> 8) & 0xF800) | ((rgb >> 5) & 0x07E0) | ((rgb >> 3) & 0x001F);
  return __builtin_bswap16(c);
}
// Color × brightness k (0..256) — over black, this is equivalent to alpha
static inline uint32_t oriole_dim(uint32_t rgb, int k) {
  return (((rgb >> 16 & 255) * k >> 8) << 16) | (((rgb >> 8 & 255) * k >> 8) << 8) | ((rgb & 255) * k >> 8);
}
// Blend pixel with color (r5, g6, b5 already in 565) at alpha a (0..256)
static inline void oriole_blend(uint16_t *p, int r5, int g6, int b5, int a) {
  const uint32_t v = __builtin_bswap16(*p);
  int R = v >> 11, G = (v >> 5) & 63, B = v & 31;
  R += ((r5 - R) * a + 128) >> 8;
  G += ((g6 - G) * a + 128) >> 8;
  B += ((b5 - B) * a + 128) >> 8;
  *p = __builtin_bswap16((R << 11) | (G << 5) | B);
}
// Fill row columns x0..x1 with a single color — two pixels per write
static inline void oriole_span(uint16_t *row, int x0, int x1, uint16_t c) {
  if (x0 > x1) return;
  uint16_t *p = row + x0, *e = row + x1 + 1;
  if ((uintptr_t)p & 2) *p++ = c;
  const uint32_t cc = c | ((uint32_t)c << 16);
  uint32_t *q = (uint32_t *)p;
  int n = (e - p) >> 1;  // 2-pixel words; 8 words per loop iteration
  for (; n >= 8; n -= 8, q += 8) q[0] = cc, q[1] = cc, q[2] = cc, q[3] = cc, q[4] = cc, q[5] = cc, q[6] = cc, q[7] = cc;
  for (; n > 0; n--) *q++ = cc;
  if ((uint16_t *)q < e) *(uint16_t *)q = c;
}

// ---------- Drawing (only inside draw) ----------
// Colors are 0xRRGGBB, alpha is 0..1. Shape edges are antialiased.
void oriole_rect(int x0, int y0, int x1, int y1, uint32_t rgb);                                   // opaque
void oriole_rrect(float x0, float y0, float x1, float y1, float r, uint32_t rgb, float alpha = 1);  // rounded
void oriole_circle(float cx, float cy, float r, uint32_t rgb, float alpha = 1);
// Ring of centerline radius r and thickness w: arc clockwise from 12 o'clock for fraction frac (0..1) in rgb,
// remainder in track color (0 — no track); rounded arc caps
void oriole_ring(float cx, float cy, float r, float w, float frac, uint32_t rgb, uint32_t track = 0, float alpha = 1);
// Arc with rounded caps from angle a0 to a1 (radians clockwise from 12 o'clock, a0 < a1) on circle of radius r,
// thickness 2·hw: edge scroll indicator, page indicator worm
void oriole_arc(float cx, float cy, float r, float hw, float a0, float a1, uint32_t rgb, float alpha = 1);
// A thick line from (x0, y0) to (x1, y1), half-thickness hw, round ends (antialiased: by distance to the segment)
void oriole_line(float x0, float y0, float x1, float y1, float hw, uint32_t rgb, float alpha = 1);
// Edge button (EdgeButton): pill of width 2·hw starting at row top with rounded top corners rc, sides and bottom
// following an ellipse centered at (cx, cy): vertical radius R (bottom follows screen circle), horizontal R − pad
// (sides inset by pad); junction of top pill and ellipse filleted with radius f
void oriole_edge(float cx, float cy, float R, float top, float hw, float rc, float pad, float f, uint32_t rgb,
               float alpha = 1);
// Black out everything already drawn in the band outside the circle (antialiased edge): keeps a scaled-down screen circular
void oriole_clip_circle(float cx, float cy, float r);
// Dim by factor k (0..1) everything already drawn inside the circle (antialiased edge): fades an entire layer at once,
// such as a page during swiping. Draw the layer at full brightness, then dim: background, icons, and text darken via
// one multiply per pixel and a shared 4×4 dither threshold — uniformly, without color shifts
void oriole_fade_circle(float cx, float cy, float r, float k);

// ---------- Glyphs and icons (assets built by tools/oriole_assets.py) ----------
// Mask: 4 bits per pixel (0..15), row stride is (w+1)/2 bytes, left pixel in upper 4 bits. Font glyphs and
// monochrome icons share the same format (icons are tinted on draw). ext stores first and last non-empty column
// per row to skip empty spans. Pixels are directly addressable, so masks can be smoothly scaled.
struct OrioleMask {
  int16_t w, h;
  int16_t ox, oy, adv;  // for glyphs: offset from pen (oy from line top), pen advance
  const uint8_t *bits;
  const uint8_t *ext;   // 2 bytes per row; first > last means empty row
};
struct OrioleFont {
  int16_t size, line, ascent;  // font size, line height, distance from line top to baseline
  uint16_t count;
  const uint32_t *codes;       // sorted Unicode code points
  const OrioleMask *glyphs;
};
// Color icon (e.g. weather): premultiplied by alpha ("as on black"), RGB565 in display byte order,
// plus 4-bit alpha so it can be drawn over any background
struct OrioleImage {
  int16_t w, h;
  const uint16_t *px;
  const uint8_t *alpha;  // same layout as mask bits
  const uint8_t *ext;
};
// Width of a UTF-8 string in pixels
const OrioleMask *oriole_glyph(const OrioleFont &f, uint32_t code);  // font glyph (nullptr if missing)
uint32_t oriole_utf8_next(const char *&s);                       // next code point from UTF-8 string
int oriole_text_width(const OrioleFont &f, const char *s, int spacing = 0);
// Text: (x, y) — top-left of line; align: 0 — left at x, 1 — centered at x, 2 — right at x. scale ≠ 1 scales it.
// bg ≥ 0 — solid background color bg (0xRRGGBB): glyph edges use precomputed colors without blending (much faster)
void oriole_text(const OrioleFont &f, const char *s, float x, float y, uint32_t rgb, float alpha = 1, int align = 0,
               float scale = 1, int spacing = 0, int32_t bg = -1);
void oriole_mask(const OrioleMask &m, float x, float y, uint32_t rgb, float alpha = 1, float scale = 1, int32_t bg = -1);
void oriole_image(const OrioleImage &im, float x, float y, float alpha = 1, float scale = 1);
// Vertical midpoint of the string's ink from the line top. Centers text by actual glyph ink rather than line box:
// ink midpoint at cy → line top = cy − mid·scale (matches AmoledWear text_center)
float oriole_text_mid(const OrioleFont &f, const char *s);
// Render 1× glyphs and masks with subpixel vertical positioning instead of integer rows. Used while a list scrolls
// vertically so text doesn't jitter by half a pixel relative to cards (whose edges are fractional). Reset before each
// update; set to true in update if needed (don't use `= cond`, other screens in the frame may set it); applies to the whole frame
extern bool oriole_subpixel;
// Render curved text along the screen edge (e.g. top clock, Wear OS style) into a mask. Rebuild when text changes
// (expensive: each glyph is rotated), then draw as a regular mask via oriole_mask or HI_MASK. mid — glyph midpoint
// (oriole_text_mid), rad — radius it lies on, angle — midpoint angle (0 = 12 o'clock, clockwise), bottom — along the
// bottom (reads left to right, glyph tops point toward center). *x, *y — top-left screen position of the mask.
// Frees the previous mask m if it was allocated by this function
bool oriole_text_arc(OrioleMask &m, const OrioleFont &f, const char *s, float mid, float rad, float angle, bool bottom = false,
                   int spacing = 0, float *x = nullptr, float *y = nullptr);

// ---------- Touch ----------
struct OrioleTouchSample {
  int16_t x, y;
  uint32_t t_us;  // touch interrupt timestamp
};
// Recent touch samples, newest first; 0 if no finger. Safe to call from any task
int oriole_touch_samples(OrioleTouchSample *out, int max);

// ---------- Finger: press, drag, tap, edge origin ----------
// Call oriole_finger_update() once per frame at the start of update. Synthetic finger for automated testing (serial):
//   tap X Y | press X Y [ms] | swipe up|down|left|right [edge] | drag X0 Y0 X1 Y1 [ms]
//   fling X Y VELOCITY [DIST] [up|down|left|right] — fling: steady motion then release in flight (px/s)
// edge — swipe from screen edge (top shade, bottom list). Driven by animation clock: works with pause/step.
enum : uint8_t { ORIOLE_EDGE_NONE, ORIOLE_EDGE_TOP, ORIOLE_EDGE_BOTTOM, ORIOLE_EDGE_LEFT, ORIOLE_EDGE_RIGHT };
struct OrioleFinger {
  bool down;            // finger is on screen
  bool pressed;         // touched down this frame
  bool released;        // lifted this frame
  bool tap;             // released quickly with minimal movement
  bool dragging;        // moved past threshold (10 px) — gesture, not a tap
  bool drag_start;      // became a gesture this frame: direction decided (claim it here via oriole_finger_claim)
  bool horiz;           // gesture is predominantly horizontal (decided at drag_start)
  uint8_t edge;         // where it started: ORIOLE_EDGE_…
  float x, y, x0, y0;   // current position and touch-down position
  float vx, vy;         // velocity, px/s (over the last 60 ms)
  uint32_t t0;          // touch-down time (oriole_ms)
  const void *owner;    // who claimed the gesture (oriole_finger_claim) — others ignore it
};
extern OrioleFinger oriole_finger;
void oriole_finger_update();
static inline bool oriole_finger_claim(const void *who) {  // claim gesture; true if granted
  if (!oriole_finger.owner) oriole_finger.owner = who;
  return oriole_finger.owner == who;
}

// ---------- Springs (exact per-frame 2×2 matrix step, as in Compose for Wear OS) ----------
// response — approximate seconds to reach target; damping < 1 overshoots, 1 is critically damped.
// Changing target preserves current velocity (animations can be retargeted mid-flight).
struct OrioleSpring {
  float x, v, target;
};
struct OrioleSpringK {
  float m00, m01, m10, m11;
};
OrioleSpringK oriole_spring(float response, float damping);
void oriole_spring_run(OrioleSpring &s, const OrioleSpringK &k, float dt);  // snaps to target once settled
static inline void oriole_spring_set(OrioleSpring &s, float v) {
  s.x = s.target = v, s.v = 0;
}
// Material 3 springs (androidx MotionScheme): spatial without overshoot, expressive with slight overshoot
#define ORIOLE_M3_DEFAULT 0.281f, 1.0f
#define ORIOLE_M3_FAST 0.168f, 1.0f
#define ORIOLE_M3_SLOW 0.390f, 1.0f
#define ORIOLE_M3X_DEFAULT 0.336f, 0.75f
#define ORIOLE_M3X_FAST 0.222f, 0.70f
#define ORIOLE_M3X_SLOW 0.444f, 0.80f
#define ORIOLE_M3_PAGER 0.1405f, 1.0f  // page settle (Horologist, stiffness 2000)
// Compose stiffness → response
static inline float oriole_stiff(float k) {
  return 2 * 3.14159265f / sqrtf(k);
}

// ---------- Easing curves (cubic-bezier, as in CSS and Compose) ----------
// 65-point lookup table computed once; per frame — linear interpolation between two neighbors
struct OrioleEase {
  float v[65];
};
void oriole_ease_make(OrioleEase &e, float x1, float y1, float x2, float y2);
static inline float oriole_ease(const OrioleEase &e, float t) {
  t = (t < 0 ? 0 : t > 1 ? 1 : t) * 64;
  const int i = (int)t;
  return i >= 64 ? e.v[64] : e.v[i] + (e.v[i + 1] - e.v[i]) * (t - i);
}
// Rubber-banding past an edge: finger overscroll d → visual offset (stiffer the further it pulls, iOS-style)
float oriole_rubber(float d, float k = 0.55f);

// ---------- Items: auto-detect changes and damage their old and new bounds ----------
// In update, set fields and call oriole_item_commit; in draw, call oriole_item_draw. alpha = 0 hides the item.
enum : uint8_t { HI_TEXT, HI_MASK, HI_IMAGE, HI_RRECT, HI_CIRCLE, HI_RING, HI_ARC, HI_EDGE, HI_LINE };
struct OrioleItem {
  uint8_t kind = HI_TEXT;
  float x = 0, y = 0;            // center; for text, x follows align (0 left, 1 center, 2 right), y is line midpoint
  float scale = 1, alpha = 1;
  uint32_t color = 0xFFF8EE;
  uint32_t color2 = 0;           // ring: track color
  const OrioleFont *font = nullptr;
  const char *text = nullptr;    // sketch-owned string: content changes are detected automatically
  int8_t align = 1, spacing = 0;
  const OrioleMask *mask = nullptr;
  const OrioleImage *image = nullptr;
  float w = 0, h = 0, r = 0, v = 0;  // rrect: w×h, corner r; circle: r; ring: r, w = thickness, v = arc fraction
  float a0 = 0, a1 = 0;              // arc (HI_ARC): r, w = thickness, from angle a0 to a1 (radians from 12 o'clock)
  // Line (HI_LINE, a watch hand): from (x, y) to (w, h), r — half the thickness, round ends
  // Edge button (HI_EDGE, Wear OS EdgeButton): (x, y) — screen circle center, r — bottom arc radius;
  // h — height up from the bottom of that circle, w — top width, v — top corner radius; sides follow the screen
  // curvature inset by 20 px (ellipse), bottom is a smooth arc, top-to-side fillet is 24 px. Scales from circle center
  // Item sits on black (or on an item that fades on black the same way): alpha is rendered by dimming the color
  // instead of blending — identical on black, 5× faster (42 cycles/px → 7)
  bool on_black = false;
  // Text or mask lies entirely inside this item — a solid rrect or circle with on_black (or black screen:
  // &oriole_black): glyph edges use 16 precomputed colors over its fill, avoiding per-pixel blending (much faster)
  const OrioleItem *on = nullptr;
  // internal
  float b[4] = {0, 0, -1, -1};
  uint32_t hash = 0;
  bool shown = false;
};
void oriole_item_commit(OrioleItem &it);
void oriole_item_draw(const OrioleItem &it);
extern const OrioleItem oriole_black;  // "black screen" target for OrioleItem.on

// ---------- Horizontal pager with bottom dots (as in WearKit gallery) ----------
struct OriolePager {
  int count = 1, page = 0;
  OrioleSpring off = {0, 0, 0};  // offset in pages: 0 is first
  bool drag = false;
  OrioleItem dots[8];
};
void oriole_pager_begin(OriolePager &p, int count);
void oriole_pager_update(OriolePager &p, float dt, bool enabled = true);  // finger (horizontal swipe) + spring
static inline float oriole_pager_x(const OriolePager &p, int i) {  // x offset of page i
  return (i - p.off.x) * ORIOLE_W;
}
static inline bool oriole_pager_visible(const OriolePager &p, int i) {
  return fabsf(i - p.off.x) < 0.999f;
}
void oriole_pager_go(OriolePager &p, int page);
void oriole_pager_draw(const OriolePager &p);  // page dots

// ---------- Wear OS card list (TransformingLazyColumn) — as in AmoledWear (projects/WearKit) ----------
// 1:1 finger tracking, inertia on release, rubber-band and spring back past edges. Layout radiates from the anchor
// item (closest to screen center): it tracks the finger directly while neighbors attach already scaled — near the
// circular edges cards scale down to 0.6 and fade. Example: projects/Oriole.
//   oriole_list_init(menu, heights, n, 64, 300, true);   // on startup: heights, resting top, min bottom of last item
//   in update: oriole_list_update(menu, dt);  for (i…) if (oriole_list_item_visible(menu, i)) — menu.fx[i]: pos & fx
#define ORIOLE_LIST_MAX 24
struct OrioleListFx {
  float top, s, a_bg, a_c;  // screen top, scale, background alpha, content alpha
};
struct OrioleList {
  int n;
  float h[ORIOLE_LIST_MAX], cum[ORIOLE_LIST_MAX], total;
  float top, bottom;  // resting top of first item; bottom of last item won't scroll above bottom
  float gap, edge;    // spacing (8 px) and edge scale (0.6)
  bool header;        // item 0 is a header: does not scale down, fades only at bottom edge
  float scroll;       // top of first item (before layout)
  float fling_v;      // px/s
  bool flinging, back_on, moving;
  OrioleSpring back;    // edge spring: dock, bounce, or return from past the edge
  OrioleSpringK back_k; // per-event stiffness (depends on velocity)
  float g_start, g_ref, last;
  OrioleListFx fx[ORIOLE_LIST_MAX];
};
void oriole_list_init(OrioleList &l, const float *heights, int n, float top, float bottom, bool header = false);
void oriole_list_reset(OrioleList &l);  // jump to top at rest (no inertia or spring), lay out immediately
// In update after oriole_finger_update. take_touch — whether the list may claim a vertical drag
void oriole_list_update(OrioleList &l, float dt, bool take_touch = true);
static inline float oriole_list_min(const OrioleList &l) {
  return l.bottom - l.total;
}
float oriole_list_progress(const OrioleList &l);  // scroll position: 0 at start, 1 at end (for scroll indicator)
float oriole_list_visible(const OrioleList &l);   // fraction of list currently visible
static inline bool oriole_list_item_visible(const OrioleList &l, int i) {
  return l.h[i] > 0.5f && l.fx[i].a_bg > 0.004f && l.fx[i].top < ORIOLE_H && l.fx[i].top + l.h[i] * l.fx[i].s > 0;
}
int oriole_list_hit(const OrioleList &l, float y);  // index of item at screen y (−1 if none)

// ---------- Rolling text (clock digits, date, temperature) ----------
// When a character changes, the old one slides up and fades out while the new one rises from below and fades in
// (spring with slight overshoot); multiple changing characters cascade right-to-left (like a mechanical counter).
// Variable-width characters shift neighbors smoothly via springs, as does total width (for a backing pill). Each
// character is its own item, so only changing glyphs hit the bus. Example: watch face in projects/Oriole (face.h).
//   oriole_roll_init(clock, f_time, "0123456789");   on startup (glyph midpoint measured from this string)
//   oriole_roll_set(clock, "09:42");                 update with animation (animate = false for instant)
//   in update: oriole_roll_update(clock, dt);  oriole_roll_layout(clock, 233, 219, 0xFFFFFF, 1, &oriole_black, v);
//   in draw: oriole_roll_draw(clock);
#define ORIOLE_ROLL_MAX 16
struct OrioleView;
struct OrioleRollCell {
  uint32_t code, old;  // current character and outgoing one (0 — none)
  OrioleSpring x;        // left edge of character relative to anchor, px
  OrioleSpring t;        // transition progress: 0 → 1
  float wait;          // remaining delay before transition starts (cascade), s
  OrioleItem in, out;
};
struct OrioleRoll {
  const OrioleFont *font = nullptr;
  int8_t align = 1, spacing = 0;  // 0 — left at x, 1 — centered, 2 — right at x
  float mid = 0;                  // glyph midpoint from line top (oriole_text_mid)
  float rise = 0;                 // travel distance in px (0 — 0.4× digit height)
  float stagger = 0.07f;          // delay between cascading characters, s (total cascade capped at 0.3 s)
  // Tabular digits (set before oriole_roll_init): each digit gets a fixed-width cell (widest digit in font), centered
  // in its cell (non-digits centered in theirs). "11:11" and "08:58" then have equal width, nothing shifts when digits
  // change, and a centered "HH:MM" keeps its colon fixed at the anchor point
  bool tabular = false;
  float cell = 0;                 // digit cell width (computed by oriole_roll_init)
  int n = 0;
  OrioleSpring w;                   // string width (animates alongside characters)
  OrioleRollCell c[ORIOLE_ROLL_MAX];
};
void oriole_roll_init(OrioleRoll &r, const OrioleFont &f, const char *mid_ref, int align = 1, int spacing = 0);
void oriole_roll_set(OrioleRoll &r, const char *s, bool animate = true);
void oriole_roll_update(OrioleRoll &r, float dt);
// (x, y): x follows align, y is glyph midpoint. on — backing item: &oriole_black or a solid pill with on_black
// (so glyphs fade toward the pill color rather than black). Transformed through view v like oriole_view_commit
void oriole_roll_layout(OrioleRoll &r, float x, float y, uint32_t color, float alpha, const OrioleItem *on, const OrioleView &v);
void oriole_roll_draw(const OrioleRoll &r);
static inline float oriole_roll_width(const OrioleRoll &r) {  // current string width (intermediate during animation)
  return r.w.x;
}
bool oriole_roll_busy(const OrioleRoll &r);  // true while rolling or repositioning
// Final ink bounds once transition settles: ink spans x0..x1 relative to the anchor (x in oriole_roll_layout);
// false if empty. Lets neighbors align to actual digit width rather than layout slots. from, to — subset of
// character indices (e.g. digits without the degree sign)
bool oriole_roll_ink(const OrioleRoll &r, float &x0, float &x1, int from = 0, int to = ORIOLE_ROLL_MAX);

// ---------- Navigation (Wear OS 6): home screen and pushed screens ----------
// Open — Android 16 transition (incoming slides from right and scales from 0.8; home scales to 0.85, shifts left,
// and dims to 0.6); back — swipe from left edge tracking finger (or `back` command). Constants match AmoledWear
// (wear_nav.cpp, docs/wear-motion.md). No screenshots: both screens render live — each positions its items through a
// view (offset, center scale, alpha), so transitions start on the same frame.
//   static void menu_layout(const OrioleView &v) { title.x = 233, title.y = 100; …; oriole_view_commit(title, v); }
//   oriole_nav_begin({nullptr, menu_update, menu_layout, menu_draw});   in update: oriole_nav_update(dt);  in draw: oriole_nav_draw();
//   in menu_update: if (item tapped) oriole_nav_open({detail_enter, detail_update, detail_layout, detail_draw});
struct OrioleView {
  float x = 0, y = 0, s = 1, a = 1;  // offset, scale from screen center, alpha (0 — hidden)
  bool over = false;                 // screen drawn over another: blend when a < 1 (background is not black)
};
static inline float oriole_view_x(const OrioleView &v, float x) {
  return ORIOLE_W / 2.0f + v.x + (x - ORIOLE_W / 2.0f) * v.s;
}
static inline float oriole_view_y(const OrioleView &v, float y) {
  return ORIOLE_H / 2.0f + v.y + (y - ORIOLE_H / 2.0f) * v.s;
}
// Transform a resting item through the screen view and call oriole_item_commit. This mutates the item's fields,
// so reset x, y, scale, alpha (and on_black, on) EVERY frame even if constant (e.g. scale = 1),
// otherwise transition scaling will compound
void oriole_view_commit(OrioleItem &it, const OrioleView &v);
struct OrioleScreen {
  void (*enter)();                    // called on open (that frame's touch is withheld)
  void (*update)(float dt);           // touch & springs — only while screen is settled (frozen during transitions)
  void (*layout)(const OrioleView &v);  // every frame: commit items through view (a = 0 hides them)
  void (*draw)();                     // call oriole_item_draw for screen items
  // Screen fills its circle with an opaque background (as in Oriole pages): no black backing circle is needed
  // while fading in — the semi-transparent screen background already dims home underneath
  bool opaque;
  // Gesture from this screen (home or pushed) to watch face (oriole_nav_face) — matches how the screen scrolls:
  // ORIOLE_HOME_*; 0 — swipe down from top edge
  uint8_t home;
};
enum : uint8_t {
  ORIOLE_HOME_DOWN = 1,  // swipe down from top edge: everything exits downward (lists, like gallery)
  ORIOLE_HOME_UP = 2,    // swipe up from bottom edge: everything exits upward, page dots stretch (pagers, like weather)
  ORIOLE_HOME_BOTH = 3,  // both; on a list, edge-only (top 90 px, bottom 70 px), rest scrolls
};
void oriole_nav_begin(const OrioleScreen &home);
// Watch face underneath everything: boot starts on it; transitions to/from home use finger-tracked fade. Swipe up on
// watch face opens home; from home or a pushed screen, its gesture returns (OrioleScreen::home: down from top edge
// starting above zone px, or up from bottom starting below H − 70, or both). Returning to watch face closes any pushed
// screen and calls enter on home so it reopens at the top (going back via left-edge swipe keeps home where it was).
// Serial commands: `face` (to watch face), `face off` (to home)
void oriole_nav_face(const OrioleScreen &face, float zone = 90);
bool oriole_nav_on_face();  // watch face is visible and settled
void oriole_nav_to_face(bool face);  // go to watch face / home (same as `face`, `face off`; from home or pushed screen)
// Open a screen directly over the watch face (e.g. tapping a weather complication): fx transition from the element
// centered at (x, y) with size w×h. Dismiss via swipe up from bottom edge (starting below H − 70): tracks finger,
// closes if released past 1/3 or flung up, else springs back (also `back` command). Gallery does not slide in
enum : uint8_t {
  ORIOLE_FX_ZOOM,   // screen grows out of the element while watch face zooms into it and fades (app-from-icon style)
  ORIOLE_FX_FADE,   // Material fade through: watch face fades out, then screen fades in scaling from 0.92 — cheapest
  ORIOLE_FX_SLIDE,  // everything slides up: screen enters from bottom, watch face exits top; back reverses
  ORIOLE_FX_COUNT
};
extern const char *const ORIOLE_FX_NAME[ORIOLE_FX_COUNT];
void oriole_nav_face_open(const OrioleScreen &screen, uint8_t fx, float x, float y, float w, float h);
float oriole_nav_pull();       // bottom-edge back/to-face pull distance in px (springs back to 0 on release); 0 if not pulling
float oriole_nav_home_hint();  // 0..1 visibility of temporary bottom overlay after first swipe-up in an app
void oriole_nav_home();        // return to watch face from any screen (over-face, main menu, or pushed app)
// From home or a pushed screen (stack up to 4 levels); if home is still settling, snaps it into place.
// Back (left-edge swipe or oriole_nav_back) pops one level; from home, returns to watch face
bool oriole_nav_open(const OrioleScreen &screen);  // false — not now (a transition is under way, or the stack is full)
void oriole_nav_back();
void oriole_nav_back_zone(float x);  // back swipe triggers when started left of x (default 60 px = 30 dp, Android 16)
void oriole_nav_update(float dt);    // in update after oriole_finger_update
void oriole_nav_draw();              // in draw
bool oriole_nav_at_home();  // home is settled (with watch face — also while settling after release): safe to open a screen

// ---------- Animation clock (virtual when paused / stepping) ----------
// Advances with frames: in update it is the timestamp when the upcoming frame will be scanned out, and dt is the step
// between those timestamps (multiples of 1/60 s). All gesture/animation timing uses this so pause/step reproduces any
// moment deterministically. Commands: pause, step N, resume, clock fixed|real
uint32_t oriole_us();
uint32_t oriole_ms();

// ---------- Commands, logging ----------
void oriole_command(const char *name, void (*fn)(const char *args));
extern volatile bool oriole_quiet;  // binary serial output in progress — suppress logs
void oriole_logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define LOG(...) oriole_logf(__VA_ARGS__)
void oriole_serial_binary(bool on);  // custom binary output: suppresses logs, port waits for reader

// ---------- Instrumentation: trace (AmoledBoard format, read by tools/trace.py) ----------
enum : uint8_t {
  TR_TE = 1, TR_SCAN, TR_DMA, TR_WIN, TR_BLIT_WAIT, TR_TOUCH, TR_TOUCH_READ, TR_LVGL, TR_LVGL_FLUSH, TR_CMD,
  TR_HEAP = 12, TR_HEAP_BLOCK, TR_PSRAM, TR_LOAD0, TR_LOAD1, TR_TEMP,
  TR_FRAME = 20, TR_PREPARE, TR_BAND, TR_WAIT_HALF, TR_FINISH, TR_REC, TR_STEP, TR_CLOCK, TR_FINGER,
  TR_USER = 40, TR_LAST = 63,
};
extern volatile bool oriole_trace_on;
void oriole_trace_put(uint8_t ev, uint32_t t, uint16_t a, uint16_t b);
// Always inlined: also called from display ISRs (in IRAM). An out-of-line copy placed in flash by the compiler
// crashed the board when an ISR fired during a flash write on the other core (Wi-Fi, NVS): "Cache disabled
// but cached memory region accessed" — whenever tracing was enabled
#define ORIOLE_INLINE static inline __attribute__((always_inline))
ORIOLE_INLINE uint32_t trace_now() {
  return (uint32_t)esp_timer_get_time();
}
ORIOLE_INLINE void trace_mark(uint8_t ev, uint16_t a = 0, uint16_t b = 0) {
  if (oriole_trace_on) oriole_trace_put(ev, trace_now(), a, b);
}
ORIOLE_INLINE void trace_span(uint8_t ev, uint32_t t0, uint16_t b = 0, uint32_t t1 = 0) {
  if (!oriole_trace_on) return;
  const uint32_t d = (t1 ? t1 : trace_now()) - t0;
  oriole_trace_put(ev, t0, d > 65535 ? 65535 : d, b);
}
ORIOLE_INLINE void trace_count(uint8_t ev, uint16_t v) {
  if (oriole_trace_on) oriole_trace_put(ev, trace_now(), v, 0);
}
void oriole_trace_name(uint8_t ev, const char *name, char kind);
void oriole_trace_pump();

// ---------- Fast replacements for slow ops on ESP32-S3 ----------
#define ORIOLE_PI 3.14159265f
static inline float oriole_sqrt(float x) {  // 1/√x bit hack + 2 Newton steps: ~20 cycles instead of ~300
  if (x <= 0) return 0;
  union {
    float f;
    uint32_t i;
  } u = {x};
  u.i = 0x5f3759df - (u.i >> 1);
  float y = u.f;
  y = y * (1.5f - 0.5f * x * y * y);
  y = y * (1.5f - 0.5f * x * y * y);
  return x * y;
}
static inline int oriole_floor(float x) {
  const int i = (int)x;
  return i - (x < i);
}
static inline float oriole_clamp01(float v) {
  return v < 0 ? 0 : v > 1 ? 1 : v;
}

#pragma GCC pop_options
