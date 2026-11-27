// games.h — the Level, and small games for the round screen:
//   Pop   — bubbles grow and shrink at random places; tap them before they are gone (30 s)
//   Tilt  — tilt the watch to roll the ball onto the target (30 s)
//   Orbit — a dot circles the ring: tap while it is inside the amber arc; faster each time
//   Echo  — four pads light up with their tones, one more each round: tap them back in order
//   Quick — wait for green, then tap: the reaction time (the best is the lowest)
//   Dodge — tilt to keep the ball away from the rocks crossing the arena: seconds survived
//   Break — circular brick breaker: slide your finger around the rim to bounce the ball
//   2048  — swipe to slide and merge tiles on a 4x4 grid
//   Dice  — shake the device (IMU) or tap to roll 1 die, 2 dice, or flip a coin
// Tilt comes from the accelerometer, read in loop() while one of these screens is up (I2C does not belong in the
// frame task). The best scores are kept in flash (se_prefs, written from loop()). Included from Oriole.ino after
// apps.h.

// ---------- Tilt, from loop() ----------
// The board's axes against the screen, measured: the left edge lifted gives +y, the top edge lifted +x (screen x
// grows to the right, y downwards: tl_x / tl_y point downhill)
#define TL_SX (1.0f)
#define TL_SY (1.0f)
static volatile float tl_x, tl_y, tl_z = 1;  // g, smoothed; tl_x / tl_y — along the screen's x and y
static volatile uint32_t tl_want_ms;
static float tl_ox, tl_oy;  // "level" is here (a tap anywhere on Level or in a Tilt round): until the screen is left

static void tilt_zero() {  // the tilt now counts as level
  tl_ox = tl_x, tl_oy = tl_y;
}
static float tilt_dx() {
  return tl_x - tl_ox;
}
static float tilt_dy() {
  return tl_y - tl_oy;
}

static void tilt_want() {  // the frame task: a screen needs the tilt now
  tl_want_ms = millis();
}

static void tilt_poll() {  // loop(): ~50 times a second while wanted
  static uint32_t at;
  static bool data;  // wake-on-motion off: the chip gives readings (Oriole: oriole_motion_data)
  const bool want = millis() - tl_want_ms < 300;
  if (want != data) data = want, oriole_motion_data(want);  // off again a moment after the screen is left
  if (!want || millis() - at < 20) return;
  at = millis();
  float x, y, z;
  if (!oriole_accel(&x, &y, &z)) return;
  const float k = 0.35f;
  tl_x += (TL_SX * y - tl_x) * k, tl_y += (TL_SY * x - tl_y) * k, tl_z += (z - tl_z) * k;
}

// ---------- Level: a bubble that floats to the high side; green within 1° ----------
struct LevelUi {
  OrioleItem ring, target, h, vline, bubble, deg, hint;
  char deg_s[8];
  float bx, by;  // the bubble, smoothed (px from the middle)
};
static LevelUi &lv = psram_new<LevelUi>();
static float lv_mid_deg;

static void level_layout(const OrioleView &v) {
  tilt_want();
  const float gx = tilt_dx(), gy = tilt_dy(), ang = atan2f(hypotf(gx, gy), fabsf(tl_z)) * 180 / ORIOLE_PI;
  float tx = -gx * 420, ty = -gy * 420;  // the bubble goes up the slope
  const float d = hypotf(tx, ty);
  if (d > 150) tx *= 150 / d, ty *= 150 / d;
  lv.bx += (tx - lv.bx) * 0.25f, lv.by += (ty - lv.by) * 0.25f;
  const bool flat = ang < 1;
  snprintf(lv.deg_s, sizeof(lv.deg_s), "%d°", (int)lroundf(ang));
  lv.ring.kind = HI_RING, lv.ring.x = lv.ring.y = CX, lv.ring.r = 190, lv.ring.w = 3, lv.ring.v = 1, lv.ring.scale = 1;
  lv.ring.color = lv.ring.color2 = 0x5F6368, lv.ring.alpha = 1, lv.ring.on_black = true;
  lv.target.kind = HI_RING, lv.target.x = lv.target.y = CX, lv.target.r = 36, lv.target.w = 3, lv.target.v = 1;
  lv.target.scale = 1, lv.target.color = lv.target.color2 = flat ? 0x8BE3B9 : 0x9AA0A6, lv.target.alpha = 1;
  lv.target.on_black = true;
  for (OrioleItem *l : {&lv.h, &lv.vline}) l->kind = HI_LINE, l->r = 1, l->scale = 1, l->color = 0x3C4043, l->alpha = 1;
  lv.h.x = CX - 190, lv.h.w = CX + 190, lv.h.y = lv.h.h = CX;
  lv.vline.y = CX - 190, lv.vline.h = CX + 190, lv.vline.x = lv.vline.w = CX;
  lv.bubble.kind = HI_CIRCLE, lv.bubble.x = CX + lv.bx, lv.bubble.y = CX + lv.by, lv.bubble.r = 28, lv.bubble.scale = 1;
  lv.bubble.color = flat ? 0x8BE3B9 : 0xE8EAED, lv.bubble.alpha = 1, lv.bubble.on_black = false;
  oriole_subpixel = true;  // it glides
  text_mid(lv.deg, n48, lv.deg_s, lv_mid_deg, CX, 100, 1, flat ? 0x8BE3B9 : TEXT, 1, &oriole_black);
  const bool zeroed = tl_ox != 0 || tl_oy != 0;
  text_mid(lv.hint, t20, zeroed ? "Leveled here: tap to redo" : "Tap to level here", ap_mid_t20, CX, 448, 1, DIM, 1,
           &oriole_black);
  lv.deg.on_black = lv.hint.on_black = true;
  for (OrioleItem *it : {&lv.ring, &lv.h, &lv.vline, &lv.target, &lv.bubble, &lv.deg, &lv.hint}) oriole_view_commit(*it, v);
}

static void level_update(float) {  // a tap anywhere: level is here now
  const OrioleFinger &f = oriole_finger;
  if (f.tap && !f.owner) tilt_zero();
}

static void level_draw() {
  for (OrioleItem *it : {&lv.ring, &lv.h, &lv.vline, &lv.target, &lv.bubble, &lv.deg, &lv.hint}) oriole_item_draw(*it);
}
static const OrioleScreen LEVEL_SCREEN = {[] { tl_ox = tl_oy = 0; }, level_update, level_layout, level_draw, false,
                                        ORIOLE_HOME_BOTH};

// ---------- The games: one table, one frame (Start, the score, game over, the best one kept) ----------
enum : uint8_t { GM_IDLE, GM_PLAY, GM_OVER };
enum : uint8_t { G_POP, G_TILT, G_ORBIT, G_ECHO, G_QUICK, G_DODGE, G_BREAK, G_2048, G_DICE, G_N };
struct GameDef {
  const char *name, *hint, *key;  // the key — its best score in flash
  bool timed;                     // a 30 s round (or until a mistake)
  bool low;                       // the lower the better (Quick: milliseconds)
};
static const GameDef GD[G_N] = {
    {"Pop", "Tap the bubbles", "g_pop", true, false},
    {"Tilt", "Tilt to roll the ball", "g_tilt", true, false},
    {"Orbit", "Tap when the dot is in the arc", "g_orbit", false, false},
    {"Echo", "Watch, then tap the same", "g_echo", false, false},
    {"Quick", "Tap when it turns green", "g_quick", false, true},
    {"Dodge", "Tilt to miss the rocks", "g_dodge", false, false},
    {"Break", "Slide rim to break bricks", "g_break", false, false},
    {"2048", "Swipe to merge tiles", "g_2048", false, false},
    {"Dice", "Shake or tap to roll", "g_dice", false, false},
};
#define GM_ROUND_MS 30000
static int gm_best[G_N];
static volatile bool gm_dirty;
static float gm_mid_big;

struct GameUi {
  uint8_t state;
  int score;
  uint32_t end_ms;
  Button start;
  OrioleItem title, line1, line2, score_t, clock;
  char title_s[16], line1_s[32], line2_s[24], score_s[12];
};

static void gm_begin(GameUi &g) {
  g.state = GM_PLAY, g.score = 0, g.end_ms = millis() + GM_ROUND_MS;
}

static void gm_finish(GameUi &g, int which) {  // over: a new best? a ding
  g.state = GM_OVER;
  const bool better = GD[which].low ? g.score > 0 && (!gm_best[which] || g.score < gm_best[which])
                                    : g.score > gm_best[which];
  if (better) gm_best[which] = g.score, gm_dirty = true;
  ai_chime_mode = 1, ai_chime_until = millis() + 300;  // gemini.h
}

static bool gm_tick(GameUi &g, int which) {  // true while playing; a timed round ends by itself
  if (g.state != GM_PLAY) return false;
  if (GD[which].timed && (int32_t)(millis() - g.end_ms) >= 0) return gm_finish(g, which), false;
  return true;
}

static bool gm_update(GameUi &g, float dt) {  // the Start button, when not playing; true — a round just began
  g.start.x = CX, g.start.y = 382, g.start.w = 190, g.start.h = 72, g.start.primary = true;
  if (btn_update(g.start, dt, g.state != GM_PLAY) && g.state != GM_PLAY) return gm_begin(g), true;
  return false;
}

static void gm_score_text(char *s, size_t n, int which, int v) {
  snprintf(s, n, GD[which].low ? "%d ms" : "%d", v);
}

static void gm_layout(GameUi &g, int which, const OrioleView &v, bool big = true) {
  const GameDef &d = GD[which];
  const bool play = g.state == GM_PLAY;
  gm_score_text(g.score_s, sizeof(g.score_s), which, g.score);
  text_mid(g.score_t, n48, g.score_s, gm_mid_big, CX, 72, 1, TEXT, play && big ? 1 : 0, &oriole_black);
  const char *over = d.timed ? "Time's up" : d.low ? (g.score ? "Your time" : "Too soon") : "Game over";
  strlcpy(g.title_s, g.state == GM_OVER ? over : d.name, sizeof(g.title_s));
  if (g.state == GM_OVER) {
    char sc[16];
    gm_score_text(sc, sizeof(sc), which, g.score);
    snprintf(g.line1_s, sizeof(g.line1_s), d.low ? "%s" : "Score %s", g.score || !d.low ? sc : "Wait for green");
  } else {
    strlcpy(g.line1_s, d.hint, sizeof(g.line1_s));
  }
  if (gm_best[which]) {
    char b[16];
    gm_score_text(b, sizeof(b), which, gm_best[which]);
    snprintf(g.line2_s, sizeof(g.line2_s), "Best %s", b);
  } else {
    strlcpy(g.line2_s, "No best yet", sizeof(g.line2_s));
  }
  const float ia = play ? 0 : 1;
  text_mid(g.title, t_title, g.title_s, ap_mid_head, CX, 150, 1, TEXT, ia, &oriole_black);
  text_mid(g.line1, t24, g.line1_s, ap_mid_t24, CX, 214, 1, g.state == GM_OVER ? 0xF7A8C4 : DIM, ia, &oriole_black);
  text_mid(g.line2, t20, g.line2_s, ap_mid_t20, CX, 260, 1, DIM, ia, &oriole_black);
  g.score_t.on_black = g.title.on_black = g.line1.on_black = g.line2.on_black = true;
  for (OrioleItem *it : {&g.score_t, &g.title, &g.line1, &g.line2}) oriole_view_commit(*it, v);
  // A timed round: the time left as a ring at the edge (in 1/360 steps)
  const float left = play && d.timed ? oriole_clamp01((int32_t)(g.end_ms - millis()) / (float)GM_ROUND_MS) : 0;
  g.clock.kind = HI_RING, g.clock.x = g.clock.y = CX, g.clock.r = 226, g.clock.w = 6, g.clock.scale = 1;
  g.clock.v = floorf(left * 360) / 360, g.clock.color = 0xF7A8C4, g.clock.color2 = FACE_TRACK;
  g.clock.alpha = play && d.timed ? 1 : 0, g.clock.on_black = true;
  oriole_view_commit(g.clock, v);
  btn_layout(g.start, g.state == GM_OVER ? "Again" : "Start", v, ia);
}

static void gm_draw(const GameUi &g) {
  for (const OrioleItem *it : {&g.clock, &g.score_t, &g.title, &g.line1, &g.line2}) oriole_item_draw(*it);
  btn_draw(g.start);
}

static float rnd01() {
  return (esp_random() & 0xFFFF) / 65535.0f;
}

// ---------- Pop ----------
#define POP_N 4
#define POP_LIFE 1.8f
static const uint32_t POP_COLOR[] = {0x8AB4F8, 0xF7A8C4, 0x8BE3B9, 0xFFC56B, 0xC9B6FF};
struct PopUi {
  GameUi g;
  struct { float x, y, t; bool on; uint32_t color; } b[POP_N];
  float next;  // seconds to the next bubble
  OrioleItem it[POP_N];
};
static PopUi &pp = psram_new<PopUi>();

static float pop_r(float t) {  // a bubble grows and shrinks over its life
  return 46 * sinf(ORIOLE_PI * oriole_clamp01(t / POP_LIFE));
}

static void pop_update(float dt) {
  GameUi &g = pp.g;
  gm_update(g, dt);
  if (!gm_tick(g, G_POP)) {
    for (auto &b : pp.b) b.on = false;
    return;
  }
  const OrioleFinger &f = oriole_finger;
  for (auto &b : pp.b) {
    if (!b.on) continue;
    b.t += dt;
    if (b.t >= POP_LIFE) b.on = false;  // gone, no point
    else if (f.pressed && hypotf(f.x0 - b.x, f.y0 - b.y) < pop_r(b.t) + 12) b.on = false, g.score++;
  }
  pp.next -= dt;
  if (pp.next <= 0) {
    pp.next = 0.35f + rnd01() * 0.4f;
    for (auto &b : pp.b)
      if (!b.on) {
        const float a = rnd01() * 2 * ORIOLE_PI, r = 30 + rnd01() * 120;
        b.x = CX + r * cosf(a), b.y = CX + 20 + r * sinf(a), b.t = 0, b.on = true;
        b.color = POP_COLOR[esp_random() % 5];
        break;
      }
  }
}

static void pop_layout(const OrioleView &v) {
  for (int i = 0; i < POP_N; i++) {
    OrioleItem &c = pp.it[i];
    const auto &b = pp.b[i];
    c.kind = HI_CIRCLE, c.x = b.x, c.y = b.y, c.r = b.on ? pop_r(b.t) : 0, c.scale = 1, c.color = b.color;
    c.alpha = b.on && c.r > 1 ? 1 : 0, c.on_black = true;
    oriole_view_commit(c, v);
  }
  gm_layout(pp.g, G_POP, v);
}

static void pop_draw() {
  for (auto &c : pp.it) oriole_item_draw(c);
  gm_draw(pp.g);
}
static const OrioleScreen POP_SCREEN = {[] { pp.g.state = GM_IDLE; }, pop_update, pop_layout, pop_draw, false,
                                      ORIOLE_HOME_BOTH};

// ---------- Tilt ----------
#define TB_ARENA 206.0f  // the ball stays inside this radius
#define TB_R 15.0f
struct TiltUi {
  GameUi g;
  float x, y, vx, vy, tx, ty;  // the ball and the target, px from the middle
  OrioleItem arena, ball, target;
};
static TiltUi &tb = psram_new<TiltUi>();

static void tb_target() {
  const float a = rnd01() * 2 * ORIOLE_PI, r = 40 + rnd01() * 120;
  tb.tx = r * cosf(a), tb.ty = r * sinf(a);
}

// The ball by the tilt (downhill), kept inside the arena with a soft bounce; shared with Dodge
static void ball_step(float &x, float &y, float &vx, float &vy, float r, float dt) {
  vx += tilt_dx() * 1400 * dt, vy += tilt_dy() * 1400 * dt;
  const float damp = powf(0.35f, dt);
  vx *= damp, vy *= damp;
  x += vx * dt, y += vy * dt;
  const float d = hypotf(x, y), lim = TB_ARENA - r;
  if (d > lim) {  // the wall: back inside, the velocity's outward part reflected (and softened)
    const float nx = x / d, ny = y / d, vn = vx * nx + vy * ny;
    x = nx * lim, y = ny * lim;
    if (vn > 0) vx -= 1.6f * vn * nx, vy -= 1.6f * vn * ny;
  }
}

static void tilt_update(float dt) {
  GameUi &g = tb.g;
  if (gm_update(g, dt)) return tb.x = tb.y = tb.vx = tb.vy = 0, tb_target();  // the Start tap is not a game tap
  if (!gm_tick(g, G_TILT)) return;
  if (oriole_finger.tap && !oriole_finger.owner) tilt_zero();  // a tap anywhere: level here (the ball stays put)
  ball_step(tb.x, tb.y, tb.vx, tb.vy, TB_R, dt);
  if (hypotf(tb.x - tb.tx, tb.y - tb.ty) < TB_R + 17) g.score++, tb_target();
}

static void arena_ring(OrioleItem &a, bool on, const OrioleView &v) {
  a.kind = HI_RING, a.x = a.y = CX, a.r = TB_ARENA + 2, a.w = 3, a.v = 1, a.scale = 1;
  a.color = a.color2 = 0x3C4043, a.alpha = on ? 1 : 0, a.on_black = true;
  oriole_view_commit(a, v);
}

static void tilt_layout(const OrioleView &v) {
  tilt_want();
  const bool play = tb.g.state == GM_PLAY;
  arena_ring(tb.arena, play, v);
  tb.target.kind = HI_CIRCLE, tb.target.x = CX + tb.tx, tb.target.y = CX + tb.ty, tb.target.r = 17, tb.target.scale = 1;
  tb.target.color = 0xFFC56B, tb.target.alpha = play ? 1 : 0, tb.target.on_black = true;
  tb.ball.kind = HI_CIRCLE, tb.ball.x = CX + tb.x, tb.ball.y = CX + tb.y, tb.ball.r = TB_R, tb.ball.scale = 1;
  tb.ball.color = 0xE8EAED, tb.ball.alpha = play ? 1 : 0, tb.ball.on_black = false;
  if (play) oriole_subpixel = true;
  for (OrioleItem *it : {&tb.target, &tb.ball}) oriole_view_commit(*it, v);
  gm_layout(tb.g, G_TILT, v);
}

static void tilt_draw() {
  for (OrioleItem *it : {&tb.arena, &tb.target, &tb.ball}) oriole_item_draw(*it);
  gm_draw(tb.g);
}
static const OrioleScreen TILT_SCREEN = {[] { tb.g.state = GM_IDLE, tl_ox = tl_oy = 0; }, tilt_update, tilt_layout,
                                       tilt_draw, false, ORIOLE_HOME_BOTH};

// ---------- Orbit: tap while the dot is inside the arc ----------
#define OB_R 196.0f
struct OrbitUi {
  GameUi g;
  float a, w, ta, tw;  // the dot's angle and speed (rad, rad/s); the target's middle and half-width (rad)
  int passes;          // how often the dot went past the target without a tap
  bool inside;
  OrioleItem track, target, dot;
};
static OrbitUi &ob = psram_new<OrbitUi>();

static float ob_diff(float a, float b) {  // a − b, wrapped into −π..π
  float d = fmodf(a - b + 3 * ORIOLE_PI, 2 * ORIOLE_PI) - ORIOLE_PI;
  return d;
}

static void ob_target() {  // somewhere ahead of the dot, at least a quarter turn
  ob.ta = ob.a + ORIOLE_PI / 2 + rnd01() * ORIOLE_PI, ob.tw = fmaxf(0.16f, 0.36f - ob.g.score * 0.012f);
  ob.passes = 0, ob.inside = false;
}

static void orbit_update(float dt) {
  GameUi &g = ob.g;
  if (gm_update(g, dt)) return ob.a = 0, ob.w = 2.2f, ob_target();  // the Start tap is not a game tap
  if (!gm_tick(g, G_ORBIT)) return;
  ob.a += ob.w * dt;
  const bool in = fabsf(ob_diff(ob.a, ob.ta)) < ob.tw;
  if (ob.inside && !in && ++ob.passes >= 2) return gm_finish(g, G_ORBIT);  // let it go past twice: over
  ob.inside = in;
  if (oriole_finger.tap && !oriole_finger.owner) {
    if (!in) return gm_finish(g, G_ORBIT);
    g.score++, ob.w *= 1.07f, ob_target();
  }
}

static void orbit_layout(const OrioleView &v) {
  const bool play = ob.g.state == GM_PLAY;
  ob.track.kind = HI_RING, ob.track.x = ob.track.y = CX, ob.track.r = OB_R, ob.track.w = 10, ob.track.v = 1;
  ob.track.scale = 1, ob.track.color = ob.track.color2 = 0x2A2C30, ob.track.alpha = play ? 1 : 0, ob.track.on_black = true;
  ob.target.kind = HI_ARC, ob.target.x = ob.target.y = CX, ob.target.r = OB_R, ob.target.w = 16, ob.target.scale = 1;
  const float t0 = fmodf(ob.ta - ob.tw + 8 * ORIOLE_PI, 2 * ORIOLE_PI);
  ob.target.a0 = t0, ob.target.a1 = t0 + 2 * ob.tw, ob.target.color = 0xFFC56B, ob.target.alpha = play ? 1 : 0;
  ob.target.on_black = true;
  ob.dot.kind = HI_CIRCLE, ob.dot.x = CX + OB_R * sinf(ob.a), ob.dot.y = CX - OB_R * cosf(ob.a), ob.dot.r = 12;
  ob.dot.scale = 1, ob.dot.color = 0xE8EAED, ob.dot.alpha = play ? 1 : 0, ob.dot.on_black = false;
  if (play) oriole_subpixel = true;
  for (OrioleItem *it : {&ob.track, &ob.target, &ob.dot}) oriole_view_commit(*it, v);
  gm_layout(ob.g, G_ORBIT, v);
}

static void orbit_draw() {
  for (OrioleItem *it : {&ob.track, &ob.target, &ob.dot}) oriole_item_draw(*it);
  gm_draw(ob.g);
}
static const OrioleScreen ORBIT_SCREEN = {[] { ob.g.state = GM_IDLE; }, orbit_update, orbit_layout, orbit_draw, false,
                                        ORIOLE_HOME_BOTH};

// ---------- Echo: watch the pads light up, then tap them back ----------
#define EC_MAX 32
static const uint32_t EC_COLOR[4] = {0x8AB4F8, 0xF7A8C4, 0x8BE3B9, 0xFFC56B};
static const uint16_t EC_HZ[4] = {523, 659, 784, 988};  // C, E, G, B
struct EchoUi {
  GameUi g;
  uint8_t seq[EC_MAX];
  int len, pos;      // the sequence so far; where the player (or the playback) is in it
  bool showing;      // the watch plays it now
  float t;           // seconds into the current step of the playback
  int lit;           // the pad lit now (−1 none)
  uint32_t lit_until;
  OrioleItem pad[4];
};
static EchoUi &ec = psram_new<EchoUi>();

static void ec_light(int p, uint32_t ms) {  // a pad lit, with its tone
  ec.lit = p, ec.lit_until = millis() + ms;
  ai_tone_hz = EC_HZ[p], ai_chime_mode = 2, ai_chime_until = millis() + ms;
}

static void ec_next_round() {
  if (ec.len < EC_MAX) ec.seq[ec.len++] = esp_random() % 4;
  ec.showing = true, ec.pos = 0, ec.t = -0.6f;  // a breath before it starts
}

#define EC_D 104.0f  // a pad's middle, along each diagonal, from the screen's middle
#define EC_R 70.0f
static float ec_x(int i) {  // pads clockwise from the top right
  return CX + (i == 0 || i == 1 ? EC_D : -EC_D);
}
static float ec_y(int i) {
  return CX + (i == 1 || i == 2 ? EC_D : -EC_D);
}
static int ec_pad_at(float x, float y) {  // the pad under a touch (−1 none)
  for (int i = 0; i < 4; i++)
    if (hypotf(x - ec_x(i), y - ec_y(i)) < EC_R + 16) return i;
  return -1;
}

static void echo_update(float dt) {
  GameUi &g = ec.g;
  if (gm_update(g, dt)) return ec.len = 0, ec.lit = -1, ec_next_round();
  if ((int32_t)(millis() - ec.lit_until) >= 0) ec.lit = -1;
  if (!gm_tick(g, G_ECHO)) return;
  if (ec.showing) {  // 0.45 s a step, 0.15 s between
    ec.t += dt;
    if (ec.t >= 0 && ec.pos < ec.len && ec.lit < 0 && ec.t >= 0.6f * ec.pos) ec_light(ec.seq[ec.pos], 450), ec.pos++;
    if (ec.pos >= ec.len && ec.lit < 0 && ec.t > 0.6f * ec.len) ec.showing = false, ec.pos = 0;
    return;
  }
  const OrioleFinger &f = oriole_finger;
  if (!f.pressed || f.owner) return;
  const int p = ec_pad_at(f.x0, f.y0);
  if (p < 0) return;
  ec_light(p, 250);
  if (p != ec.seq[ec.pos]) return gm_finish(g, G_ECHO);  // the wrong one
  if (++ec.pos >= ec.len) g.score = ec.len, ec_next_round();
}

static void echo_layout(const OrioleView &v) {
  const bool play = ec.g.state == GM_PLAY;
  for (int i = 0; i < 4; i++) {
    OrioleItem &a = ec.pad[i];
    const bool on = ec.lit == i;
    a.kind = HI_CIRCLE, a.x = ec_x(i), a.y = ec_y(i), a.r = on ? EC_R + 6 : EC_R, a.scale = 1;
    a.color = on ? EC_COLOR[i] : oriole_dim(EC_COLOR[i], 80), a.alpha = play ? 1 : 0, a.on_black = true;
    oriole_view_commit(a, v);
  }
  gm_layout(ec.g, G_ECHO, v, false);
}

static void echo_draw() {
  for (auto &a : ec.pad) oriole_item_draw(a);
  gm_draw(ec.g);
}
static const OrioleScreen ECHO_SCREEN = {[] { ec.g.state = GM_IDLE, ec.lit = -1; }, echo_update, echo_layout, echo_draw,
                                       false, ORIOLE_HOME_BOTH};

// ---------- Quick: wait for green, then tap ----------
struct QuickUi {
  GameUi g;
  uint32_t go_at;  // when it turns green
  OrioleItem disc, word;
};
static QuickUi &qk = psram_new<QuickUi>();

static void quick_update(float dt) {
  GameUi &g = qk.g;
  if (gm_update(g, dt)) return (void)(qk.go_at = millis() + 1500 + esp_random() % 2500);
  if (!gm_tick(g, G_QUICK)) return;
  const OrioleFinger &f = oriole_finger;
  if (!f.pressed || f.owner) return;
  const int32_t ms = (int32_t)(millis() - qk.go_at);
  g.score = ms < 0 ? 0 : ms;  // before green: too soon (no score)
  gm_finish(g, G_QUICK);
}

static void quick_layout(const OrioleView &v) {
  const bool play = qk.g.state == GM_PLAY, go = play && (int32_t)(millis() - qk.go_at) >= 0;
  qk.disc.kind = HI_CIRCLE, qk.disc.x = qk.disc.y = CX, qk.disc.r = 130, qk.disc.scale = 1;
  qk.disc.color = go ? 0x34A853 : 0x3C4043, qk.disc.alpha = play ? 1 : 0, qk.disc.on_black = true;
  text_mid(qk.word, t_title, go ? "Tap!" : "Wait...", ap_mid_head, CX, CX, 1, TEXT, play ? 1 : 0, &qk.disc);
  oriole_view_commit(qk.disc, v), oriole_view_commit(qk.word, v);
  gm_layout(qk.g, G_QUICK, v, false);
}

static void quick_draw() {
  oriole_item_draw(qk.disc), oriole_item_draw(qk.word);
  gm_draw(qk.g);
}
static const OrioleScreen QUICK_SCREEN = {[] { qk.g.state = GM_IDLE; }, quick_update, quick_layout, quick_draw, false,
                                        ORIOLE_HOME_BOTH};

// ---------- Dodge: tilt the ball away from the rocks; seconds survived ----------
#define DG_N 6
struct DodgeUi {
  GameUi g;
  float x, y, vx, vy, t, next;  // the ball; seconds survived; to the next rock
  struct { float x, y, vx, vy, r; bool on; } rk[DG_N];
  OrioleItem arena, ball, rock[DG_N];
};
static DodgeUi &dg = psram_new<DodgeUi>();

static void dodge_update(float dt) {
  GameUi &g = dg.g;
  if (gm_update(g, dt)) {  // the Start tap is not a game tap
    dg.x = dg.y = dg.vx = dg.vy = dg.t = 0, dg.next = 1;
    for (auto &r : dg.rk) r.on = false;
    return;
  }
  if (!gm_tick(g, G_DODGE)) return;
  if (oriole_finger.tap && !oriole_finger.owner) tilt_zero();
  dg.t += dt, g.score = (int)dg.t;
  ball_step(dg.x, dg.y, dg.vx, dg.vy, TB_R, dt);
  const float speed = 110 + dg.t * 6;  // faster as it goes on
  dg.next -= dt;
  for (auto &r : dg.rk) {
    if (!r.on) {
      if (dg.next > 0) continue;
      dg.next = fmaxf(0.35f, 1.1f - dg.t * 0.02f);
      const float a = rnd01() * 2 * ORIOLE_PI, aim = a + ORIOLE_PI + (rnd01() - 0.5f) * 1.2f;  // across, roughly
      r.x = 215 * cosf(a), r.y = 215 * sinf(a), r.vx = speed * cosf(aim), r.vy = speed * sinf(aim);
      r.r = 12 + rnd01() * 10, r.on = true;
      continue;
    }
    r.x += r.vx * dt, r.y += r.vy * dt;
    if (hypotf(r.x, r.y) > 240) r.on = false;  // out of the circle
    else if (hypotf(r.x - dg.x, r.y - dg.y) < r.r + TB_R - 2) return gm_finish(g, G_DODGE);
  }
}

static void dodge_layout(const OrioleView &v) {
  tilt_want();
  const bool play = dg.g.state == GM_PLAY;
  arena_ring(dg.arena, play, v);
  dg.ball.kind = HI_CIRCLE, dg.ball.x = CX + dg.x, dg.ball.y = CX + dg.y, dg.ball.r = TB_R, dg.ball.scale = 1;
  dg.ball.color = 0x8AB4F8, dg.ball.alpha = play ? 1 : 0, dg.ball.on_black = false;
  oriole_view_commit(dg.ball, v);
  for (int i = 0; i < DG_N; i++) {
    OrioleItem &c = dg.rock[i];
    const auto &r = dg.rk[i];
    c.kind = HI_CIRCLE, c.x = CX + r.x, c.y = CX + r.y, c.r = r.r, c.scale = 1, c.color = 0x9AA0A6;
    c.alpha = play && r.on ? 1 : 0, c.on_black = false;
    oriole_view_commit(c, v);
  }
  if (play) oriole_subpixel = true;
  gm_layout(dg.g, G_DODGE, v);
}

static void dodge_draw() {
  oriole_item_draw(dg.arena);
  for (auto &c : dg.rock) oriole_item_draw(c);
  oriole_item_draw(dg.ball);
  gm_draw(dg.g);
}
static const OrioleScreen DODGE_SCREEN = {[] { dg.g.state = GM_IDLE, tl_ox = tl_oy = 0; }, dodge_update, dodge_layout,
                                        dodge_draw, false, ORIOLE_HOME_BOTH};

// ---------- Break: circular brick breaker (slide your finger around the rim) ----------
#define BK_R 206.0f
#define BK_PAD_HW 0.36f
#define BK_N 14  // inner ring 6 + outer ring 8
struct BreakUi {
  GameUi g;
  float pad, bx, by, vx, vy, spd;
  bool alive[BK_N];
  int level;
  OrioleItem arena, paddle, ball, brick[BK_N];
};
static BreakUi &bk = psram_new<BreakUi>();

static float bk_wrap_pi(float a) {
  while (a > ORIOLE_PI) a -= 2 * ORIOLE_PI;
  while (a < -ORIOLE_PI) a += 2 * ORIOLE_PI;
  return a;
}
static void bk_brick_geom(int i, float &r, float &a0, float &a1) {
  const bool outer = i >= 6;
  const int cnt = outer ? 8 : 6, idx = outer ? i - 6 : i;
  const float step = 2 * ORIOLE_PI / cnt, gap = outer ? 0.06f : 0.08f;
  r = outer ? 96.0f : 58.0f;
  a0 = idx * step + gap, a1 = (idx + 1) * step - gap;
}
static void bk_spawn_bricks() {
  for (int i = 0; i < BK_N; i++) bk.alive[i] = true;
}
static void bk_reset_ball() {
  bk.bx = 0, bk.by = 148;
  const float a = -0.35f + rnd01() * 0.7f;
  bk.vx = sinf(a) * bk.spd, bk.vy = -cosf(a) * bk.spd;
}
static void break_update(float dt) {
  if (gm_update(bk.g, dt)) {
    bk.pad = ORIOLE_PI, bk.level = 1, bk.spd = 175.0f;
    bk_spawn_bricks(), bk_reset_ball();
  }
  if (!gm_tick(bk.g, G_BREAK)) return;
  OrioleFinger &f = oriole_finger;
  if (f.down && (!f.owner || f.owner == &bk)) {
    if (!f.owner) oriole_finger_claim(&bk);
    const float dx = f.x - CX, dy = f.y - CX;
    if (hypotf(dx, dy) > 20) {
      float a = atan2f(dx, -dy);
      if (a < 0) a += 2 * ORIOLE_PI;
      bk.pad = a;
    }
  }
  bk.bx += bk.vx * dt, bk.by += bk.vy * dt;
  const float d = hypotf(bk.bx, bk.by);
  float ba = atan2f(bk.bx, -bk.by);
  if (ba < 0) ba += 2 * ORIOLE_PI;
  // Brick collisions
  int left = 0;
  for (int i = 0; i < BK_N; i++) {
    if (!bk.alive[i]) continue;
    left++;
    float r, a0, a1;
    bk_brick_geom(i, r, a0, a1);
    if (fabsf(d - r) < 17 && ba >= a0 - 0.08f && ba <= a1 + 0.08f) {
      bk.alive[i] = false, left--, bk.g.score += 10;
      const float nx = d > 1 ? bk.bx / d : 0, ny = d > 1 ? bk.by / d : -1;
      const float dot = bk.vx * nx + bk.vy * ny;
      bk.vx -= 2 * dot * nx, bk.vy -= 2 * dot * ny;
      ai_tone_hz = 520 + (i % 8) * 55, ai_chime_mode = 2, ai_chime_until = millis() + 55;
      break;
    }
  }
  if (!left) {
    bk.level++, bk.spd = fminf(bk.spd + 22.0f, 300.0f);
    bk_spawn_bricks(), bk_reset_ball();
    ai_tone_hz = 1040, ai_chime_mode = 2, ai_chime_until = millis() + 140;
    return;
  }
  // Paddle collision along the circular rim
  const float nx = d > 1 ? bk.bx / d : 0, ny = d > 1 ? bk.by / d : 1;
  const float out_v = bk.vx * nx + bk.vy * ny;
  if (d >= BK_R - 14 && out_v > 0) {
    const float diff = bk_wrap_pi(ba - bk.pad);
    if (d <= BK_R + 12 && fabsf(diff) <= BK_PAD_HW + 0.1f) {
      // Bounce inward with slight angle steering by hit offset on paddle
      const float in_ang = atan2f(-bk.bx, bk.by) + diff * 1.15f;
      bk.spd = fminf(bk.spd + 1.5f, 310.0f);
      bk.vx = sinf(in_ang) * bk.spd, bk.vy = -cosf(in_ang) * bk.spd;
      bk.bx = nx * (BK_R - 15), bk.by = ny * (BK_R - 15);
      ai_tone_hz = 390, ai_chime_mode = 2, ai_chime_until = millis() + 45;
    } else if (d > BK_R + 18) {
      gm_finish(bk.g, G_BREAK);
    }
  }
}
static void break_layout(const OrioleView &v) {
  const bool play = bk.g.state == GM_PLAY;
  bk.arena.kind = HI_RING, bk.arena.x = bk.arena.y = CX, bk.arena.r = BK_R + 6, bk.arena.w = 2, bk.arena.v = 1;
  bk.arena.scale = 1, bk.arena.color = bk.arena.color2 = 0x2A2C30, bk.arena.alpha = play ? 1 : 0, bk.arena.on_black = true;
  oriole_view_commit(bk.arena, v);
  const float pa = bk.pad < BK_PAD_HW ? bk.pad + 2 * ORIOLE_PI : bk.pad;
  bk.paddle.kind = HI_ARC, bk.paddle.x = bk.paddle.y = CX, bk.paddle.r = BK_R, bk.paddle.w = 12, bk.paddle.scale = 1;
  bk.paddle.a0 = pa - BK_PAD_HW, bk.paddle.a1 = pa + BK_PAD_HW, bk.paddle.color = 0x8AB4F8;
  bk.paddle.alpha = play ? 1 : 0, bk.paddle.on_black = true;
  oriole_view_commit(bk.paddle, v);
  bk.ball.kind = HI_CIRCLE, bk.ball.x = CX + bk.bx, bk.ball.y = CX + bk.by, bk.ball.r = 8, bk.ball.scale = 1;
  bk.ball.color = TEXT, bk.ball.alpha = play ? 1 : 0, bk.ball.on_black = false;
  oriole_view_commit(bk.ball, v);
  static const uint32_t BCOL[8] = {0xF28B82, 0xFFB74D, 0xFDD663, 0x81C995, 0x78D9EC, 0x8AB4F8, 0xC58AF9, 0xF7A8C4};
  for (int i = 0; i < BK_N; i++) {
    float r, a0, a1;
    bk_brick_geom(i, r, a0, a1);
    OrioleItem &b = bk.brick[i];
    b.kind = HI_ARC, b.x = b.y = CX, b.r = r, b.w = 16, b.scale = 1, b.a0 = a0, b.a1 = a1;
    b.color = BCOL[i % 8], b.alpha = play && bk.alive[i] ? 1 : 0, b.on_black = true;
    oriole_view_commit(b, v);
  }
  if (play) oriole_subpixel = true;
  gm_layout(bk.g, G_BREAK, v, true);
}
static void break_draw() {
  oriole_item_draw(bk.arena), oriole_item_draw(bk.paddle);
  for (auto &b : bk.brick) oriole_item_draw(b);
  oriole_item_draw(bk.ball);
  gm_draw(bk.g);
}
static const OrioleScreen BREAK_SCREEN = {[] { bk.g.state = GM_IDLE; }, break_update, break_layout, break_draw, false,
                                        ORIOLE_HOME_BOTH};

// ---------- 2048: swipe to slide & merge tiles on a 4×4 board ----------
struct G2048Ui {
  GameUi g;
  uint16_t b[4][4];
  float sx, sy;
  OrioleItem cell[16], txt[16], sc_lbl;
  char num[16][6], sc_s[20];
};
static G2048Ui &g2 = psram_new<G2048Ui>();

static void g2_spawn() {
  int empty[16], n = 0;
  for (int r = 0; r < 4; r++)
    for (int c = 0; c < 4; c++)
      if (!g2.b[r][c]) empty[n++] = r * 4 + c;
  if (!n) return;
  const int p = empty[esp_random() % n];
  g2.b[p / 4][p % 4] = (esp_random() % 10 == 0) ? 4 : 2;
}
static bool g2_can_move() {
  for (int r = 0; r < 4; r++)
    for (int c = 0; c < 4; c++) {
      if (!g2.b[r][c]) return true;
      if (c < 3 && g2.b[r][c] == g2.b[r][c + 1]) return true;
      if (r < 3 && g2.b[r][c] == g2.b[r + 1][c]) return true;
    }
  return false;
}
static bool g2_slide_line(uint16_t v[4], int &add) {
  uint16_t out[4] = {};
  int w = 0;
  for (int i = 0; i < 4; i++)
    if (v[i]) out[w++] = v[i];
  for (int i = 0; i + 1 < w; i++) {
    if (out[i] && out[i] == out[i + 1]) {
      out[i] *= 2, add += out[i];
      for (int j = i + 1; j < 3; j++) out[j] = out[j + 1];
      out[3] = 0, w--;
    }
  }
  bool ch = false;
  for (int i = 0; i < 4; i++) {
    if (v[i] != out[i]) ch = true;
    v[i] = out[i];
  }
  return ch;
}
static bool g2_move(int dir) {  // 0 left, 1 right, 2 up, 3 down
  bool moved = false;
  int add = 0;
  for (int i = 0; i < 4; i++) {
    uint16_t ln[4];
    for (int j = 0; j < 4; j++)
      ln[j] = dir == 0 ? g2.b[i][j] : dir == 1 ? g2.b[i][3 - j] : dir == 2 ? g2.b[j][i] : g2.b[3 - j][i];
    if (g2_slide_line(ln, add)) moved = true;
    for (int j = 0; j < 4; j++) {
      uint16_t &dst = dir == 0 ? g2.b[i][j] : dir == 1 ? g2.b[i][3 - j] : dir == 2 ? g2.b[j][i] : g2.b[3 - j][i];
      dst = ln[j];
    }
  }
  if (moved) {
    g2.g.score += add;
    g2_spawn();
    if (add) ai_tone_hz = 440 + min(add * 2, 700), ai_chime_mode = 2, ai_chime_until = millis() + 45;
    if (!g2_can_move()) gm_finish(g2.g, G_2048);
  }
  return moved;
}
static void g2048_update(float dt) {
  if (gm_update(g2.g, dt)) {
    memset(g2.b, 0, sizeof(g2.b));
    g2_spawn(), g2_spawn();
  }
  if (!gm_tick(g2.g, G_2048)) return;
  OrioleFinger &f = oriole_finger;
  // Leave a narrow 44 px left strip for the back gesture; swipes anywhere else control the board
  if (f.pressed && !f.owner && f.x0 >= 44 && f.y0 <= W - 64) {
    oriole_finger_claim(&g2);
    g2.sx = f.x0, g2.sy = f.y0;
  }
  if (f.released && f.owner == &g2) {
    const float dx = f.x - g2.sx, dy = f.y - g2.sy;
    if (hypotf(dx, dy) > 26) {
      if (fabsf(dx) > fabsf(dy)) g2_move(dx < 0 ? 0 : 1);
      else g2_move(dy < 0 ? 2 : 3);
    }
  }
}
static uint32_t g2_color(uint16_t v) {
  switch (v) {
    case 0: return 0x222428;
    case 2: return 0x3C4048;
    case 4: return 0x4E535E;
    case 8: return 0xE6A96B;
    case 16: return 0xEB8A5E;
    case 32: return 0xE86A5A;
    case 64: return 0xDF524A;
    case 128: return 0xE8C864;
    case 256: return 0xE8BC4A;
    case 512: return 0x81C995;
    case 1024: return 0x78D9EC;
    default: return 0xA8C7FA;
  }
}
static void g2048_layout(const OrioleView &v) {
  const bool play = g2.g.state == GM_PLAY;
  snprintf(g2.sc_s, sizeof(g2.sc_s), "Score %d", g2.g.score);
  text_mid(g2.sc_lbl, t24, g2.sc_s, ap_mid_t24, CX, 56, 1, TEXT, play ? 1 : 0, &oriole_black);
  g2.sc_lbl.on_black = true;
  oriole_view_commit(g2.sc_lbl, v);
  const float pitch = 66.0f, x0 = CX - 1.5f * pitch, y0 = CX + 14 - 1.5f * pitch;
  for (int i = 0; i < 16; i++) {
    const int r = i / 4, c = i % 4;
    const uint16_t val = g2.b[r][c];
    const float cx = x0 + c * pitch, cy = y0 + r * pitch;
    OrioleItem &bg = g2.cell[i];
    bg.kind = HI_RRECT, bg.x = cx, bg.y = cy, bg.w = 60, bg.h = 60, bg.r = 12, bg.scale = 1;
    bg.color = g2_color(val), bg.alpha = play ? 1 : 0, bg.on_black = true;
    oriole_view_commit(bg, v);
    if (val) snprintf(g2.num[i], sizeof(g2.num[i]), "%u", val);
    else g2.num[i][0] = 0;
    const bool dark_ink = val >= 8;
    const OrioleFont &fn = val >= 1000 ? t20 : t24;
    text_mid(g2.txt[i], fn, g2.num[i], val >= 1000 ? ap_mid_t20 : ap_mid_t24, cx, cy, 1, dark_ink ? 0x131416 : TEXT,
             play && val ? 1 : 0, &bg);
    oriole_view_commit(g2.txt[i], v);
  }
  gm_layout(g2.g, G_2048, v, false);
}
static void g2048_draw() {
  oriole_item_draw(g2.sc_lbl);
  for (int i = 0; i < 16; i++) oriole_item_draw(g2.cell[i]), oriole_item_draw(g2.txt[i]);
  gm_draw(g2.g);
}
static const OrioleScreen G2048_SCREEN = {[] { g2.g.state = GM_IDLE; }, g2048_update, g2048_layout, g2048_draw, false,
                                        ORIOLE_HOME_BOTH};

// ---------- Dice & Coin: shake the IMU (or tap) to roll 1 die, 2 dice, or flip a coin ----------
struct DiceUi {
  uint8_t mode;          // 0: 1 Die, 1: 2 Dice, 2: Coin
  uint8_t val[2];        // 1..6 for dice, 0..1 (Heads/Tails) for coin
  float roll_t, tick_t;  // >0 while tumbling
  float px, py, pz;      // previous accel sample for shake detection
  bool have_prev;
  Button mode_btn;
  OrioleItem head, sub, die[2], pip[2][7], coin, coin_ring, coin_txt;
  char sub_s[32];
};
static DiceUi &dc = psram_new<DiceUi>();

static void dc_start_roll() {
  dc.roll_t = 0.55f, dc.tick_t = 0;
  gm_best[G_DICE]++, gm_dirty = true;  // count total rolls
}
static void dice_enter() {
  dc.roll_t = 0, dc.have_prev = false;
  if (!dc.val[0]) dc.val[0] = 6, dc.val[1] = 4;
  dc.mode_btn = {CX, 386, 190, 64, false};
}
static void dice_update(float dt) {
  tilt_want();
  // Shake detection from smoothed QMI8658 accel
  if (dc.have_prev && dc.roll_t <= 0) {
    const float jerk = fabsf(tl_x - dc.px) + fabsf(tl_y - dc.py) + fabsf(tl_z - dc.pz);
    if (jerk > 0.52f) dc_start_roll();
  }
  dc.px = tl_x, dc.py = tl_y, dc.pz = tl_z, dc.have_prev = true;
  if (btn_update(dc.mode_btn, dt, true)) {
    dc.mode = (dc.mode + 1) % 3;
    dc_start_roll();
  }
  OrioleFinger &f = oriole_finger;
  if (f.tap && !f.owner && f.y < 340) dc_start_roll();
  if (dc.roll_t > 0) {
    dc.roll_t = fmaxf(0, dc.roll_t - dt);
    dc.tick_t -= dt;
    if (dc.tick_t <= 0 || dc.roll_t == 0) {
      dc.tick_t = 0.065f;
      if (dc.mode == 2) dc.val[0] = esp_random() & 1;
      else dc.val[0] = 1 + (esp_random() % 6), dc.val[1] = 1 + (esp_random() % 6);
      ai_tone_hz = dc.roll_t == 0 ? 880 : (460 + (esp_random() % 280));
      ai_chime_mode = 2, ai_chime_until = millis() + (dc.roll_t == 0 ? 75 : 25);
    }
  }
}
static void dice_layout(const OrioleView &v) {
  static const char *const MODE_LAB[3] = {"1 Die", "2 Dice", "Coin"};
  text_mid(dc.head, t_title, dc.mode == 2 ? "Coin" : "Dice", ap_mid_head, CX, 68, 1, TEXT, 1, &oriole_black);
  if (dc.roll_t > 0) strcpy(dc.sub_s, dc.mode == 2 ? "Flipping..." : "Rolling...");
  else if (dc.mode == 2) strcpy(dc.sub_s, dc.val[0] ? "Heads · shake or tap" : "Tails · shake or tap");
  else if (dc.mode == 1) snprintf(dc.sub_s, sizeof(dc.sub_s), "Total %d · shake or tap", dc.val[0] + dc.val[1]);
  else snprintf(dc.sub_s, sizeof(dc.sub_s), "Rolled %d · shake or tap", dc.val[0]);
  text_mid(dc.sub, t20, dc.sub_s, ap_mid_t20, CX, 326, 1, DIM, 1, &oriole_black);
  dc.head.on_black = dc.sub.on_black = true;
  oriole_view_commit(dc.head, v), oriole_view_commit(dc.sub, v);

  const float wob = dc.roll_t > 0 ? sinf(dc.roll_t * 36.0f) * 8.0f : 0;
  const float sc = dc.roll_t > 0 ? 1.0f + 0.06f * sinf(dc.roll_t * 28.0f) : 1.0f;
  // Standard 3×3 pip coordinates for faces 1..6 (normalized -1..1)
  static const int8_t PX[7] = {-1, 1, -1, 0, 1, -1, 1};
  static const int8_t PY[7] = {-1, -1, 0, 0, 0, 1, 1};
  static const uint8_t MASK[7] = {0, 0x08, 0x41, 0x49, 0x63, 0x6B, 0x77};  // bits 0..6 for values 1..6
  const int nd = dc.mode == 0 ? 1 : dc.mode == 1 ? 2 : 0;
  for (int d = 0; d < 2; d++) {
    const bool show = d < nd;
    const float sz = nd == 1 ? 136.0f : 114.0f;
    const float dx = nd == 1 ? CX : CX + (d ? 72.0f : -72.0f);
    const float dy = 204.0f + (d ? -wob : wob);
    OrioleItem &box = dc.die[d];
    box.kind = HI_RRECT, box.x = dx, box.y = dy, box.w = sz, box.h = sz, box.r = sz * 0.2f;
    box.scale = sc, box.color = 0xECEEF2, box.alpha = show ? 1 : 0, box.on_black = true;
    oriole_view_commit(box, v);
    const uint8_t m = MASK[constrain((int)dc.val[d], 1, 6)];
    const float step = sz * 0.27f * sc;
    for (int p = 0; p < 7; p++) {
      OrioleItem &dot = dc.pip[d][p];
      dot.kind = HI_CIRCLE, dot.x = dx + PX[p] * step, dot.y = dy + PY[p] * step, dot.r = sz * 0.095f;
      dot.scale = sc, dot.color = 0x1B1B1F, dot.alpha = (show && (m & (1 << p))) ? 1 : 0, dot.on_black = false;
      oriole_view_commit(dot, v);
    }
  }
  const bool coin = dc.mode == 2;
  const uint32_t cc = dc.val[0] ? 0xFDD663 : 0xC6CDD8;
  dc.coin.kind = HI_CIRCLE, dc.coin.x = CX, dc.coin.y = 204 + wob, dc.coin.r = 74, dc.coin.scale = sc;
  dc.coin.color = cc, dc.coin.alpha = coin ? 1 : 0, dc.coin.on_black = true;
  dc.coin_ring.kind = HI_RING, dc.coin_ring.x = CX, dc.coin_ring.y = 204 + wob, dc.coin_ring.r = 62, dc.coin_ring.w = 4;
  dc.coin_ring.v = 1, dc.coin_ring.scale = sc, dc.coin_ring.color = dc.coin_ring.color2 = 0x1B1B1F;
  dc.coin_ring.alpha = coin ? 0.35f : 0, dc.coin_ring.on_black = false;
  text_mid(dc.coin_txt, t_title, dc.val[0] ? "H" : "T", ap_mid_head, CX, 204 + wob, 1.4f * sc, 0x1B1B1F, coin ? 1 : 0, &dc.coin);
  oriole_view_commit(dc.coin, v), oriole_view_commit(dc.coin_ring, v), oriole_view_commit(dc.coin_txt, v);
  if (dc.roll_t > 0) oriole_subpixel = true;
  btn_layout(dc.mode_btn, MODE_LAB[dc.mode], v, 1);
}
static void dice_draw() {
  oriole_item_draw(dc.head), oriole_item_draw(dc.sub);
  for (int d = 0; d < 2; d++) {
    oriole_item_draw(dc.die[d]);
    for (int p = 0; p < 7; p++) oriole_item_draw(dc.pip[d][p]);
  }
  oriole_item_draw(dc.coin), oriole_item_draw(dc.coin_ring), oriole_item_draw(dc.coin_txt);
  btn_draw(dc.mode_btn);
}
static const OrioleScreen DICE_SCREEN = {dice_enter, dice_update, dice_layout, dice_draw, false, ORIOLE_HOME_BOTH};

// ---------- The Games list ----------
static const OrioleScreen *const GM_SCREEN[G_N] = {&POP_SCREEN,  &TILT_SCREEN,  &ORBIT_SCREEN,
                                                 &ECHO_SCREEN, &QUICK_SCREEN, &DODGE_SCREEN,
                                                 &BREAK_SCREEN, &G2048_SCREEN, &DICE_SCREEN};
static char gm_sub[G_N][24];
static CardRow gm_rows[G_N];
static CardList &gm_list = cl_new("Games", gm_rows, G_N);
CL_SCREEN(GAMES_SCREEN, gm_list);

static void games_build() {  // after settings_load (se_prefs) and apps_build (the fonts' middles)
  oriole_command("tilt", [](const char *) {  // the accelerometer now (raw, g) and the smoothed tilt
    float x = 0, y = 0, z = 0;
    const bool ok = oriole_accel(&x, &y, &z);
    Serial.printf("TILT %s raw %.3f %.3f %.3f, smoothed %.3f %.3f %.3f\n", ok ? "ok" : "no data", x, y, z, tl_x, tl_y,
                  tl_z);
  });
  lv_mid_deg = gm_mid_big = oriole_text_mid(n48, "0123456789");
  for (int i = 0; i < G_N; i++) {
    gm_best[i] = se_prefs.getInt(GD[i].key, 0);
    gm_rows[i] = {GD[i].name, nullptr, SE_VALUE, nullptr, nullptr, nullptr,
                  [](int k) {
                    if (k == G_DICE) {
                      snprintf(gm_sub[k], sizeof(gm_sub[k]), gm_best[k] ? "%d rolls" : "Shake or tap", gm_best[k]);
                      return (const char *)gm_sub[k];
                    }
                    char b[16];
                    gm_score_text(b, sizeof(b), k, gm_best[k]);
                    snprintf(gm_sub[k], sizeof(gm_sub[k]), gm_best[k] ? "Best %s" : "Not played yet", b);
                    return (const char *)gm_sub[k];
                  },
                  [](int k) { oriole_nav_open(*GM_SCREEN[k]); }};
  }
  cl_build(gm_list);
}

static void games_save_poll() {  // loop(): a new best into flash
  if (!gm_dirty) return;
  gm_dirty = false;
  for (int i = 0; i < G_N; i++) se_prefs.putInt(GD[i].key, gm_best[i]);
}
