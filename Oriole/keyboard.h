// keyboard.h — reusable Wear OS T9 multi-tap keyboard screen for Oriole (466 x 466 round display).
//
// Layout:
//   - Top: short title label + recessed text input pill (auto-scrolls tail; password mode masks with dots and peeks
//     the active multi-tap or just-typed character; tap the pill to reveal/hide password).
//   - Middle: 3 x 4 T9 keypad grid (1..9, Mode [abc / ABC / 123 / #+=], Space/0, Backspace) inset inside x = 66..400
//     so Oriole's left-edge swipe back (x < 60) cancels cleanly without conflicting with keys.
//   - Bottom: curved Wear OS EdgeButton (HI_EDGE) checkmark to confirm.
//
// Usage:
//   kb_open("Password", "", 64, true, my_callback);
// Calling kb_open() from inside on_done chains seamlessly to the next field in place (e.g. SSID -> Password)
// without popping and pushing the navigation stack.
// Included from Oriole.ino before settings.h.

#define KB_MAX 64
#define KB_DOTS_MAX 18
#define KB_MULTITAP_MS 850u
#define KB_PEEK_MS 600u

#define KB_PILL_Y 84.0f
#define KB_PILL_W 304.0f
#define KB_PILL_H 46.0f
#define KB_KEY_W 106.0f
#define KB_KEY_H 58.0f
#define KB_KEY_GAP 8.0f
#define KB_GRID_Y0 148.0f  // center Y of row 0
#define KB_GRID_DY (KB_KEY_H + KB_KEY_GAP)
#define KB_EDGE_R 230.0f
#define KB_EDGE_H 74.0f
#define KB_EDGE_W 186.0f

#define KB_ACCENT 0xA8C7FA
#define KB_ON_ACCENT 0x0B2A5C
#define KB_PILL_BG 0x1E2024
#define KB_UTIL_BG 0x252830
#define KB_ACT_BG 0x363D4D

enum : uint8_t { KB_MODE_LOW, KB_MODE_UP, KB_MODE_NUM, KB_MODE_SYM };

static const char *const KB_MODE_LABEL[4] = {"abc", "ABC", "123", "#+="};
static const char *const KB_LOW_SET[9] = {".,?!-_@1", "abc", "def", "ghi", "jkl", "mno", "pqrs", "tuv", "wxyz"};
static const char *const KB_UP_SET[9] = {".,?!-_@1", "ABC", "DEF", "GHI", "JKL", "MNO", "PQRS", "TUV", "WXYZ"};
static const char *const KB_LOW_LBL[9] = {".,?!", "abc", "def", "ghi", "jkl", "mno", "pqrs", "tuv", "wxyz"};
static const char *const KB_UP_LBL[9] = {".,?!", "ABC", "DEF", "GHI", "JKL", "MNO", "PQRS", "TUV", "WXYZ"};
static const char *const KB_NUM_SET[11] = {"1", "2", "3", "4", "5", "6", "7", "8", "9", "", "0"};
// All 32 printable ASCII symbols across keys 0..8 and 10
static const char *const KB_SYM_SET[11] = {"!@#", "$%^", "&*(", ")-_", "+=?", "/\\|", ".,:", ";'\"", "~<>`", "", "[]{}"};

struct KbUi {
  char title[36];
  char buf[KB_MAX + 1];
  int len, max_len;
  bool password, masked, allow_empty;
  void (*on_done)(const char *);
  bool in_cb, chained;
  uint8_t mode;

  // Multi-tap and brief password peek
  int pend_key, pend_idx;
  uint32_t pend_at, peek_until, cursor_at;

  // Touch & press springs: 0..11 grid keys, 12 confirm edge button, 13 text pill
  int armed;
  uint32_t del_at;
  Press press[14];

  // Display text buffers (owned by KbUi so OrioleItem::text pointers remain valid)
  char vis_pre[KB_MAX + 4];
  char vis_act[2];

  // Font vertical midpoints
  float mid_title, mid_t24, mid_t20, mid_num;

  // Items
  OrioleItem it_title, it_pill, it_pre, it_act, it_cur, it_ul, it_ph;
  OrioleItem it_dots[KB_DOTS_MAX];
  OrioleItem it_eye[4];       // upper arc, lower arc, pupil, slash
  OrioleItem k_bg[12];
  OrioleItem k_top[12];       // small digit on top in abc/ABC mode
  OrioleItem k_main[12];      // letters / digits / symbols / mode text
  OrioleItem k_space[3];      // drawn space bracket on key 10
  OrioleItem k_del[7];        // drawn backspace icon on key 11 (5-edge shield + X)
  OrioleItem it_edge;         // bottom curved confirm button
  OrioleItem it_chk[2];       // drawn checkmark on confirm button
};
static KbUi &kb = psram_new<KbUi>();

static const char *kb_charset(uint8_t mode, int key) {
  if (key == 9 || key == 11) return "";
  if (mode == KB_MODE_LOW) return key == 10 ? " " : KB_LOW_SET[key];
  if (mode == KB_MODE_UP) return key == 10 ? " " : KB_UP_SET[key];
  if (mode == KB_MODE_NUM) return KB_NUM_SET[key];
  return KB_SYM_SET[key];
}

static void kb_key_pos(int idx, float &kx, float &ky) {
  const int col = idx % 3, row = idx / 3;
  kx = CX + (col - 1) * (KB_KEY_W + KB_KEY_GAP);
  ky = KB_GRID_Y0 + row * KB_GRID_DY;
}

static void kb_commit_pending() {
  kb.pend_key = -1;
}

static void kb_backspace() {
  while (kb.len > 0 && ((uint8_t)kb.buf[kb.len - 1] & 0xC0) == 0x80) kb.len--;  // skip UTF-8 continuation bytes
  if (kb.len > 0) kb.len--;
  kb.buf[kb.len] = 0;
  kb.pend_key = -1;
  kb.peek_until = 0;
  kb.cursor_at = oriole_ms();
}

static void kb_tap_char_key(int k) {
  const char *set = kb_charset(kb.mode, k);
  const int n = (int)strlen(set);
  if (n <= 0) return;
  const uint32_t now = oriole_ms();
  kb.cursor_at = now;
  if (n == 1) {
    kb_commit_pending();
    if (kb.len < kb.max_len) {
      kb.buf[kb.len++] = set[0];
      kb.buf[kb.len] = 0;
      if (kb.password && kb.masked) kb.peek_until = now + KB_PEEK_MS;
    }
    return;
  }
  if (kb.pend_key == k && kb.len > 0) {
    kb.pend_idx = (kb.pend_idx + 1) % n;
    kb.buf[kb.len - 1] = set[kb.pend_idx];
    kb.pend_at = now;
  } else {
    kb_commit_pending();
    if (kb.len < kb.max_len) {
      kb.buf[kb.len++] = set[0];
      kb.buf[kb.len] = 0;
      kb.pend_key = k;
      kb.pend_idx = 0;
      kb.pend_at = now;
      kb.peek_until = 0;
    }
  }
}

static void kb_confirm() {
  kb_commit_pending();
  if (!kb.allow_empty && kb.len == 0) return;
  char result[KB_MAX + 1];
  strlcpy(result, kb.buf, sizeof(result));
  void (*cb)(const char *) = kb.on_done;
  kb.on_done = nullptr;
  kb.chained = false;
  kb.in_cb = true;
  if (cb) cb(result);
  kb.in_cb = false;
  if (!kb.chained) oriole_nav_back();
}

static int kb_hit(float x, float y) {
  // Top text pill (tap to toggle mask on password fields)
  if (fabsf(y - KB_PILL_Y) <= KB_PILL_H / 2 + 6 && fabsf(x - CX) <= KB_PILL_W / 2 + 6) return 13;
  // 3 x 4 T9 keypad grid
  for (int i = 0; i < 12; i++) {
    float kx, ky;
    kb_key_pos(i, kx, ky);
    if (fabsf(x - kx) <= (KB_KEY_W + KB_KEY_GAP) / 2 && fabsf(y - ky) <= (KB_KEY_H + KB_KEY_GAP) / 2) return i;
  }
  // Bottom curved Confirm EdgeButton
  if (y >= CX + (KB_EDGE_R - KB_EDGE_H) - 6 && fabsf(x - CX) <= KB_EDGE_W / 2 + 16) return 12;
  return -1;
}

static void kb_reset_transient() {
  kb.armed = -1;
  kb.pend_key = -1;
  kb.pend_idx = 0;
  kb.peek_until = 0;
  kb.cursor_at = oriole_ms();
  for (int i = 0; i < 14; i++) oriole_spring_set(kb.press[i].s, 0), kb.press[i].going_down = false;
}

static void kb_enter() {
  kb_reset_transient();
}

static void kb_update(float dt) {
  OrioleFinger &f = oriole_finger;
  const uint32_t now = oriole_ms();

  // Expire multi-tap window
  if (kb.pend_key >= 0 && now - kb.pend_at >= KB_MULTITAP_MS) {
    kb_commit_pending();
    kb.cursor_at = now;
  }
  // Expire single-tap password peek
  if (kb.peek_until && (int32_t)(now - kb.peek_until) >= 0) kb.peek_until = 0;

  if (f.pressed) {
    kb.armed = f.owner ? -1 : kb_hit(f.x0, f.y0);
    if (kb.armed == 11) kb.del_at = now + 450;
  }
  if (f.dragging) kb.armed = -1;
  // Hold-to-repeat on Backspace (key 11)
  if (kb.armed == 11 && f.down && (int32_t)(now - kb.del_at) >= 0) {
    kb_backspace();
    kb.del_at = now + 90;
  }
  if (f.tap && kb.armed >= 0) {
    const int k = kb.armed;
    if (k == 9) {
      kb_commit_pending();
      kb.mode = (kb.mode + 1) % 4;
    } else if (k == 11) {
      kb_backspace();
    } else if (k == 12) {
      kb_confirm();
    } else if (k == 13) {
      if (kb.password) kb.masked = !kb.masked, kb.peek_until = 0;
    } else {
      kb_tap_char_key(k);
    }
  }
  for (int i = 0; i < 14; i++) press_update(kb.press[i], i == kb.armed && f.down, dt);
  if (!f.down) kb.armed = -1;
}

static void kb_layout(const OrioleView &v) {
  const uint32_t now = oriole_ms();

  // 1. Title
  text_mid(kb.it_title, t20, kb.title, kb.mid_title, CX, 40, 1, KB_ACCENT, 1, &oriole_black);
  kb.it_title.on_black = true;
  oriole_view_commit(kb.it_title, v);

  // 2. Text input pill
  const float pp = oriole_clamp01(kb.press[13].s.x);
  kb.it_pill.kind = HI_RRECT, kb.it_pill.x = CX, kb.it_pill.y = KB_PILL_Y;
  kb.it_pill.w = KB_PILL_W, kb.it_pill.h = KB_PILL_H, kb.it_pill.r = 23 - 4 * pp;
  kb.it_pill.scale = 1, kb.it_pill.color = kb.password && pp > 0.1f ? 0x2A2D34 : KB_PILL_BG;
  kb.it_pill.alpha = 1, kb.it_pill.on_black = true;
  oriole_view_commit(kb.it_pill, v);

  // Compute displayed text / masked dots inside the pill
  const float x_left = CX - KB_PILL_W / 2 + 20.0f;
  const float x_right = CX + KB_PILL_W / 2 - (kb.password ? 46.0f : 20.0f);
  const float max_w = x_right - x_left;
  const bool pend = kb.pend_key >= 0 && kb.len > 0;
  const bool peeking = pend || (kb.password && kb.masked && kb.len > 0 && kb.peek_until && (int32_t)(kb.peek_until - now) > 0);
  const bool cur_vis = !pend && (((now - kb.cursor_at) / 530u) % 2u == 0u);

  // Reset dot items
  for (int i = 0; i < KB_DOTS_MAX; i++) {
    kb.it_dots[i].kind = HI_CIRCLE, kb.it_dots[i].r = 4.2f, kb.it_dots[i].scale = 1;
    kb.it_dots[i].color = TEXT, kb.it_dots[i].alpha = 0, kb.it_dots[i].on_black = false;
  }

  kb.vis_pre[0] = 0;
  kb.vis_act[0] = 0;
  float cur_x = x_left, ul_x0 = 0, ul_x1 = 0;
  bool show_ul = false;

  if (kb.len == 0) {
    text_mid(kb.it_ph, t20, kb.password ? "Enter password" : "Type here", kb.mid_t20, x_left + 8, KB_PILL_Y, 1, 0x6A6E76, 1,
             &kb.it_pill);
    kb.it_ph.align = 0;
    text_mid(kb.it_pre, t24, "", kb.mid_t24, x_left, KB_PILL_Y, 1, TEXT, 0, &kb.it_pill);
    kb.it_pre.align = 0;
    text_mid(kb.it_act, t24, "", kb.mid_t24, x_left, KB_PILL_Y, 1, KB_ACCENT, 0, &kb.it_pill);
    kb.it_act.align = 0;
  } else if (kb.password && kb.masked) {
    text_mid(kb.it_ph, t20, "", kb.mid_t20, x_left, KB_PILL_Y, 1, DIM, 0, &kb.it_pill);
    kb.it_ph.align = 0;
    text_mid(kb.it_pre, t24, "", kb.mid_t24, x_left, KB_PILL_Y, 1, TEXT, 0, &kb.it_pill);
    kb.it_pre.align = 0;
    int act_w = 0;
    if (peeking) {
      kb.vis_act[0] = kb.buf[kb.len - 1], kb.vis_act[1] = 0;
      act_w = oriole_text_width(t24, kb.vis_act);
    }
    const int n_dots_total = peeking ? kb.len - 1 : kb.len;
    const float dot_step = 13.0f;
    const int max_dots = min(KB_DOTS_MAX, max(0, (int)((max_w - act_w - 8.0f) / dot_step)));
    const int n_dots = min(n_dots_total, max_dots);
    float x = x_left + 4.5f;
    for (int i = 0; i < n_dots; i++) {
      kb.it_dots[i].x = x, kb.it_dots[i].y = KB_PILL_Y, kb.it_dots[i].alpha = 1;
      x += dot_step;
    }
    const float after_dots = n_dots ? (x - dot_step + 9.0f) : x_left;
    if (peeking) {
      text_mid(kb.it_act, t24, kb.vis_act, kb.mid_t24, after_dots, KB_PILL_Y, 1, pend ? KB_ACCENT : TEXT, 1, &kb.it_pill);
      kb.it_act.align = 0;
      if (pend) show_ul = true, ul_x0 = after_dots, ul_x1 = after_dots + max(10, act_w);
      cur_x = after_dots + act_w + 3.0f;
    } else {
      text_mid(kb.it_act, t24, "", kb.mid_t24, after_dots, KB_PILL_Y, 1, KB_ACCENT, 0, &kb.it_pill);
      kb.it_act.align = 0;
      cur_x = after_dots + 2.0f;
    }
  } else {
    text_mid(kb.it_ph, t20, "", kb.mid_t20, x_left, KB_PILL_Y, 1, DIM, 0, &kb.it_pill);
    kb.it_ph.align = 0;
    int act_w = 0;
    if (pend) {
      kb.vis_act[0] = kb.buf[kb.len - 1], kb.vis_act[1] = 0;
      act_w = oriole_text_width(t24, kb.vis_act);
    }
    const int pre_len = pend ? kb.len - 1 : kb.len;
    // Find longest suffix of committed text that fits inside max_w - act_w - 6
    int start = 0;
    const float pre_budget = max_w - act_w - 6.0f;
    while (start < pre_len) {
      char tmp[KB_MAX + 1];
      const int n = pre_len - start;
      memcpy(tmp, kb.buf + start, n), tmp[n] = 0;
      if (oriole_text_width(t24, tmp) <= pre_budget) break;
      start++;
      while (start < pre_len && ((uint8_t)kb.buf[start] & 0xC0) == 0x80) start++;
    }
    const int n = pre_len - start;
    memcpy(kb.vis_pre, kb.buf + start, n), kb.vis_pre[n] = 0;
    const int pre_w = n ? oriole_text_width(t24, kb.vis_pre) : 0;
    text_mid(kb.it_pre, t24, kb.vis_pre, kb.mid_t24, x_left, KB_PILL_Y, 1, TEXT, n ? 1.0f : 0.0f, &kb.it_pill);
    kb.it_pre.align = 0;
    const float ax = x_left + pre_w;
    text_mid(kb.it_act, t24, kb.vis_act, kb.mid_t24, ax, KB_PILL_Y, 1, KB_ACCENT, pend ? 1.0f : 0.0f, &kb.it_pill);
    kb.it_act.align = 0;
    if (pend) show_ul = true, ul_x0 = ax, ul_x1 = ax + max(10, act_w);
    cur_x = ax + act_w + 3.0f;
  }

  for (int i = 0; i < KB_DOTS_MAX; i++) oriole_view_commit(kb.it_dots[i], v);
  oriole_view_commit(kb.it_ph, v);
  oriole_view_commit(kb.it_pre, v);
  oriole_view_commit(kb.it_act, v);

  // Blinking cursor bar
  kb.it_cur.kind = HI_RRECT, kb.it_cur.x = cur_x, kb.it_cur.y = KB_PILL_Y, kb.it_cur.w = 2.4f, kb.it_cur.h = 22.0f;
  kb.it_cur.r = 1.2f, kb.it_cur.scale = 1, kb.it_cur.color = KB_ACCENT, kb.it_cur.alpha = cur_vis ? 1.0f : 0.0f;
  kb.it_cur.on_black = false;
  oriole_view_commit(kb.it_cur, v);

  // Pending multi-tap underline
  kb.it_ul.kind = HI_LINE, kb.it_ul.x = ul_x0, kb.it_ul.y = KB_PILL_Y + 14.0f, kb.it_ul.w = ul_x1, kb.it_ul.h = KB_PILL_Y + 14.0f;
  kb.it_ul.r = 1.4f, kb.it_ul.scale = 1, kb.it_ul.color = KB_ACCENT, kb.it_ul.alpha = show_ul ? 1.0f : 0.0f;
  kb.it_ul.on_black = false;
  oriole_view_commit(kb.it_ul, v);

  // Password eye icon at right end of pill
  const float ex = CX + KB_PILL_W / 2 - 24.0f, ey = KB_PILL_Y;
  const float ea = kb.password ? 1.0f : 0.0f;
  const uint32_t ec = kb.masked ? DIM : KB_ACCENT;
  // Upper lid arc (centered below eye), lower lid arc (centered above eye)
  kb.it_eye[0].kind = HI_ARC, kb.it_eye[0].x = ex, kb.it_eye[0].y = ey + 7.5f, kb.it_eye[0].r = 13.0f, kb.it_eye[0].w = 2.4f;
  kb.it_eye[0].a0 = -0.82f, kb.it_eye[0].a1 = 0.82f, kb.it_eye[0].scale = 1, kb.it_eye[0].color = ec, kb.it_eye[0].alpha = ea;
  kb.it_eye[0].on_black = false;
  kb.it_eye[1].kind = HI_ARC, kb.it_eye[1].x = ex, kb.it_eye[1].y = ey - 7.5f, kb.it_eye[1].r = 13.0f, kb.it_eye[1].w = 2.4f;
  kb.it_eye[1].a0 = ORIOLE_PI - 0.82f, kb.it_eye[1].a1 = ORIOLE_PI + 0.82f, kb.it_eye[1].scale = 1, kb.it_eye[1].color = ec;
  kb.it_eye[1].alpha = ea, kb.it_eye[1].on_black = false;
  kb.it_eye[2].kind = HI_CIRCLE, kb.it_eye[2].x = ex, kb.it_eye[2].y = ey, kb.it_eye[2].r = 3.2f, kb.it_eye[2].scale = 1;
  kb.it_eye[2].color = ec, kb.it_eye[2].alpha = ea, kb.it_eye[2].on_black = false;
  kb.it_eye[3].kind = HI_LINE, kb.it_eye[3].x = ex - 9.0f, kb.it_eye[3].y = ey + 8.0f, kb.it_eye[3].w = ex + 9.0f;
  kb.it_eye[3].h = ey - 8.0f, kb.it_eye[3].r = 1.4f, kb.it_eye[3].scale = 1, kb.it_eye[3].color = ec;
  kb.it_eye[3].alpha = kb.password && kb.masked ? 1.0f : 0.0f, kb.it_eye[3].on_black = false;
  for (int i = 0; i < 4; i++) oriole_view_commit(kb.it_eye[i], v);

  // 3. 3 x 4 T9 Keypad Grid
  const bool alpha = kb.mode == KB_MODE_LOW || kb.mode == KB_MODE_UP;
  for (int i = 0; i < 12; i++) {
    float kx, ky;
    kb_key_pos(i, kx, ky);
    const float p = oriole_clamp01(kb.press[i].s.x);
    const bool active = (kb.pend_key == i);
    const bool util = (i == 9 || i == 11);
    const uint32_t bg_c = active ? KB_ACT_BG : p > 0.25f ? 0x3C4048 : util ? KB_UTIL_BG : CARD_HI;

    OrioleItem &bg = kb.k_bg[i];
    bg.kind = HI_RRECT, bg.x = kx, bg.y = ky, bg.w = KB_KEY_W, bg.h = KB_KEY_H;
    bg.r = 22.0f + (14.0f - 22.0f) * p, bg.scale = 1.0f - 0.04f * p, bg.color = bg_c, bg.alpha = 1, bg.on_black = true;
    oriole_view_commit(bg, v);

    const char *top_s = "", *main_s = "";
    const OrioleFont *mf = &t24;
    float m_mid = kb.mid_t24, m_sc = 0.96f, m_y = ky;
    uint32_t m_col = active ? KB_ACCENT : TEXT;

    if (i < 9) {
      if (alpha) {
        top_s = KB_NUM_SET[i];
        main_s = kb.mode == KB_MODE_LOW ? KB_LOW_LBL[i] : KB_UP_LBL[i];
        m_y = ky + 9.5f;
        m_sc = 0.90f;
      } else if (kb.mode == KB_MODE_NUM) {
        main_s = KB_NUM_SET[i];
        mf = &t_title, m_mid = kb.mid_num, m_sc = 0.88f, m_y = ky;
      } else {
        main_s = KB_SYM_SET[i];
        m_sc = 0.94f, m_y = ky;
      }
    } else if (i == 9) {  // Mode toggle
      main_s = KB_MODE_LABEL[kb.mode];
      mf = &t20, m_mid = kb.mid_t20, m_sc = 1.0f, m_y = ky;
      m_col = KB_ACCENT;
    } else if (i == 10) {  // Space / 0 / []{}
      if (kb.mode == KB_MODE_NUM) {
        main_s = "0";
        mf = &t_title, m_mid = kb.mid_num, m_sc = 0.88f, m_y = ky;
      } else if (kb.mode == KB_MODE_SYM) {
        main_s = KB_SYM_SET[10];
        m_sc = 0.90f, m_y = ky;
      }
    }

    text_mid(kb.k_top[i], t20, top_s, kb.mid_t20, kx, ky - 14.5f, 0.72f * (1.0f - 0.04f * p), active ? KB_ACCENT : DIM,
             *top_s ? 1.0f : 0.0f, &bg);
    text_mid(kb.k_main[i], *mf, main_s, m_mid, kx, m_y, m_sc * (1.0f - 0.04f * p), m_col, *main_s ? 1.0f : 0.0f, &bg);
    oriole_view_commit(kb.k_top[i], v);
    oriole_view_commit(kb.k_main[i], v);
  }

  // Drawn space bracket icon on key 10 in abc / ABC mode
  {
    float kx, ky;
    kb_key_pos(10, kx, ky);
    const float sc = 1.0f - 0.04f * oriole_clamp01(kb.press[10].s.x);
    const float sa = alpha ? 1.0f : 0.0f;
    static const float SP[3][4] = {{-15, -2, -15, 5}, {-15, 5, 15, 5}, {15, 5, 15, -2}};
    for (int i = 0; i < 3; i++) {
      OrioleItem &l = kb.k_space[i];
      l.kind = HI_LINE, l.x = kx + SP[i][0] * sc, l.y = ky + SP[i][1] * sc;
      l.w = kx + SP[i][2] * sc, l.h = ky + SP[i][3] * sc;
      l.r = 1.9f * sc, l.scale = 1, l.color = TEXT, l.alpha = sa, l.on_black = false;
      oriole_view_commit(l, v);
    }
  }

  // Drawn backspace icon on key 11
  {
    float kx, ky;
    kb_key_pos(11, kx, ky);
    const float sc = 1.0f - 0.04f * oriole_clamp01(kb.press[11].s.x);
    const uint32_t dc = kb.len ? TEXT : DIM;
    static const float DL[7][4] = {
        {-15, 0, -6, -9}, {-6, -9, 13, -9}, {13, -9, 13, 9}, {13, 9, -6, 9},
        {-6, 9, -15, 0},  {0, -4, 8, 4},    {8, -4, 0, 4}};
    for (int i = 0; i < 7; i++) {
      OrioleItem &l = kb.k_del[i];
      l.kind = HI_LINE, l.x = kx + DL[i][0] * sc, l.y = ky + DL[i][1] * sc;
      l.w = kx + DL[i][2] * sc, l.h = ky + DL[i][3] * sc;
      l.r = 1.6f * sc, l.scale = 1, l.color = dc, l.alpha = 1, l.on_black = false;
      oriole_view_commit(l, v);
    }
  }

  // 4. Bottom curved Confirm EdgeButton
  {
    const float ep = oriole_clamp01(kb.press[12].s.x);
    const bool ready = kb.allow_empty || kb.len > 0;
    kb.it_edge.kind = HI_EDGE, kb.it_edge.x = CX, kb.it_edge.y = CX;
    kb.it_edge.r = KB_EDGE_R, kb.it_edge.h = KB_EDGE_H, kb.it_edge.w = KB_EDGE_W, kb.it_edge.v = 24.0f;
    kb.it_edge.scale = 1.0f - 0.02f * ep;
    kb.it_edge.color = ready ? (ep > 0.25f ? 0xC6DCFF : KB_ACCENT) : 0x2B303A;
    kb.it_edge.alpha = 1, kb.it_edge.on_black = true;
    oriole_view_commit(kb.it_edge, v);

    const float cy = 424.0f, sc = 1.0f - 0.04f * ep;
    const uint32_t cc = ready ? KB_ON_ACCENT : 0x6E737D;
    static const float CK[2][4] = {{-12, 1, -3, 10}, {-3, 10, 14, -8}};
    for (int i = 0; i < 2; i++) {
      OrioleItem &l = kb.it_chk[i];
      l.kind = HI_LINE, l.x = CX + CK[i][0] * sc, l.y = cy + CK[i][1] * sc;
      l.w = CX + CK[i][2] * sc, l.h = cy + CK[i][3] * sc;
      l.r = 2.8f * sc, l.scale = 1, l.color = cc, l.alpha = 1, l.on_black = false;
      oriole_view_commit(l, v);
    }
  }
}

static void kb_draw() {
  oriole_item_draw(kb.it_title);
  oriole_item_draw(kb.it_pill);
  for (int i = 0; i < KB_DOTS_MAX; i++) oriole_item_draw(kb.it_dots[i]);
  oriole_item_draw(kb.it_ph);
  oriole_item_draw(kb.it_pre);
  oriole_item_draw(kb.it_act);
  oriole_item_draw(kb.it_cur);
  oriole_item_draw(kb.it_ul);
  for (int i = 0; i < 4; i++) oriole_item_draw(kb.it_eye[i]);
  for (int i = 0; i < 12; i++) {
    oriole_item_draw(kb.k_bg[i]);
    oriole_item_draw(kb.k_top[i]);
    oriole_item_draw(kb.k_main[i]);
  }
  for (int i = 0; i < 3; i++) oriole_item_draw(kb.k_space[i]);
  for (int i = 0; i < 7; i++) oriole_item_draw(kb.k_del[i]);
  oriole_item_draw(kb.it_edge);
  for (int i = 0; i < 2; i++) oriole_item_draw(kb.it_chk[i]);
}

// home = ORIOLE_HOME_DOWN so tapping the bottom Confirm button never conflicts with swipe-up-to-face
static const OrioleScreen KEYBOARD_SCREEN = {kb_enter, kb_update, kb_layout, kb_draw, false, ORIOLE_HOME_DOWN};

static void keyboard_build() {
  kb.mid_title = oriole_text_mid(t20, "Ag");
  kb.mid_t24 = oriole_text_mid(t24, "Ag");
  kb.mid_t20 = oriole_text_mid(t20, "Ag");
  kb.mid_num = oriole_text_mid(t_title, "0123456789");
}

// Open the reusable T9 keyboard screen (or seamlessly chain to the next field if called from on_done).
static void kb_open(const char *title, const char *initial, int max_len, bool is_password,
                    void (*on_done)(const char *), bool allow_empty = false) {
  strlcpy(kb.title, title ? title : "", sizeof(kb.title));
  kb.max_len = constrain(max_len, 1, KB_MAX);
  strlcpy(kb.buf, initial ? initial : "", kb.max_len + 1);
  kb.len = (int)strlen(kb.buf);
  kb.password = is_password;
  kb.masked = is_password;
  kb.allow_empty = allow_empty;
  kb.on_done = on_done;
  kb.mode = KB_MODE_LOW;
  kb_reset_transient();
  if (kb.in_cb) {
    kb.chained = true;
  } else {
    oriole_nav_open(KEYBOARD_SCREEN);
  }
}
