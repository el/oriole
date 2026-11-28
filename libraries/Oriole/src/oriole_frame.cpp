// Oriole frame engine: on TE, renders and transmits only bands with damage.
//
//   frame task (core 1)                            helper (core 0)
//     waits for TE
//     damage from last update → dirty bands
//     for each: buffer (waits on semaphore) ───→     right half (if band is wide): black fill + draw
//               left half: black fill + draw
//               waits for helper ←───                done
//               enqueue DMA (non-blocking)
//     waits for all DMA transfers to finish
//     update(dt) — next frame; if no damage, next frame is skipped completely
//
// Within a band, only damaged columns are redrawn and sent (horizontal union per band), not the entire circle.
//
// Tear-free (the display scans its GRAM top-to-bottom 60 times/s, ~34 us/row, starting at the end of TE blanking).
// All rows of a frame must land in the same scan pass; there are two modes:
//   * ahead of the scan — light frame: write immediately after TE so every band finishes before the scan reaches it
//     (0.6 ms budget at top row, 16 ms at bottom). Lower latency from update to glass;
//   * behind the scan — heavy frame: send each band only after the current scan has passed it, so the next scan
//     displays the complete frame. Every band gets nearly the full 16.6 ms period, at +1 scan of latency.
// Choice is estimated from per-band draw costs (from recent frames) and bus queueing vs each band's "ahead" deadline.
//
// Even motion cadence (like Android Choreographer: frame timestamp comes from display vsync, not compute time):
//   * animation clock — the moment the display will show the frame: before update we decide which TE the frame starts
//     on and whether it chases the scan, and take that scan's start time. Using update's wall time jitters with frame
//     cost (light frame ends 2 ms after TE, heavy at 10 ms), causing visible motion step jitter;
//   * mode does not flip mid-motion: switching ahead → behind shows the previous frame twice; the reverse (two frames
//     in one scan) drops one completely. Once chasing, stay chasing until motion stops (an unchanged frame) or frames
//     stay comfortably light for a while; when returning to ahead, wait an extra TE so two frames don't share one scan
//     (it lands on the same scan it would have behind the scan — nothing is lost).
// Oriole benchmark (feed fling): previously 10 mode flips in 80 frames — 6 doubled frames, 6 dropped frames, motion
// step jitter up to 14 ms (tools/trace.py: "frames on screen").
#include "oriole_internal.h"

#pragma GCC optimize("O3", "fast-math")

__thread OrioleBand hb;
uint32_t hf_finger_t;

static OrioleConfig cfg;
static OrioleUpdate m_update;
static OrioleDraw m_draw;

// ---------- Damage tracking: dirty column span per band ----------
static int16_t dmg_x0[ORIOLE_BANDS], dmg_x1[ORIOLE_BANDS];  // x1 < x0 means band is clean
static portMUX_TYPE dmg_mux = portMUX_INITIALIZER_UNLOCKED;
static int16_t chord_x0[ORIOLE_BANDS], chord_x1[ORIOLE_BANDS];  // circular screen chord per band (even..odd)

static void chords() {
  const float c = (ORIOLE_W - 1) / 2.0f, R = ORIOLE_W / 2.0f;
  for (int b = 0; b < ORIOLE_BANDS; b++) {
    const int y = b * ORIOLE_ROWS, rows = min(ORIOLE_ROWS, ORIOLE_H - y);
    const float dy = (y <= c && y + rows >= c) ? 0 : fminf(fabsf(y - c), fabsf(y + rows - c));
    const float half = oriole_sqrt(fmaxf(0, R * R - dy * dy)) + 2;
    chord_x0[b] = max(0, (int)(c - half)) & ~1;
    chord_x1[b] = min(ORIOLE_W - 1, (int)(c + half)) | 1;
    dmg_x0[b] = ORIOLE_W, dmg_x1[b] = -1;
  }
}

void oriole_damage(int x0, int y0, int x1, int y1) {
  x0 = max(x0, 0), y0 = max(y0, 0), x1 = min(x1, ORIOLE_W - 1), y1 = min(y1, ORIOLE_H - 1);
  if (x0 > x1 || y0 > y1) return;
  portENTER_CRITICAL(&dmg_mux);
  for (int b = y0 / ORIOLE_ROWS; b <= y1 / ORIOLE_ROWS; b++) {
    if (x0 < dmg_x0[b]) dmg_x0[b] = x0;
    if (x1 > dmg_x1[b]) dmg_x1[b] = x1;
  }
  portEXIT_CRITICAL(&dmg_mux);
}

void oriole_damage_f(float x0, float y0, float x1, float y1) {
  oriole_damage(oriole_floor(x0) - 1, oriole_floor(y0) - 1, oriole_floor(x1) + 2, oriole_floor(y1) + 2);
}

void oriole_damage_all() {
  oriole_damage(0, 0, ORIOLE_W - 1, ORIOLE_H - 1);
}

// ---------- Animation clock ----------
static uint64_t m_clock;
static volatile bool vt_paused, vt_fixed;
static volatile int vt_steps;
static volatile float slowmo = 1;

uint32_t oriole_us() {
  return (uint32_t)m_clock;
}
uint32_t oriole_ms() {
  return (uint32_t)(m_clock / 1000);
}

// ---------- Frame recorder (rec): like AmoledMotion, but each frame stores deltas over the previous ----------
// Records (even byte length): 'F' 0 num(2) TE(4) start_us(4) clock_us(4) 0(4); 'S' 0 num(2) y(2) x0(2)
// pixels(2) words(2) words...; 'E' 0 num(2) frame_us(4) missed_TE(2) 0(2). RLE: word with bit 0x8000 =
// run of that many black pixels; otherwise that many literal pixels follow. Reconstructed incrementally on Mac
static uint8_t *rec_pool[2];
static uint32_t rec_cap, rec_len[2];
static volatile int rec_left;
static volatile bool rec_half, rec_cur, rec_over, rec_first;
static uint16_t rec_no;

static void rec_put(int pool, char kind, const uint32_t *v, int n32, uint16_t extra) {
  uint8_t *h = rec_pool[pool] + rec_len[pool];
  h[0] = kind, h[1] = 0;
  memcpy(h + 2, &rec_no, 2);
  memcpy(h + 4, v, n32 * 4);
  memcpy(h + 4 + n32 * 4, &extra, 2);
  h[6 + n32 * 4] = h[7 + n32 * 4] = 0;
  rec_len[pool] += 8 + n32 * 4;
}

static void __attribute__((noinline, noclone)) rec_band(int pool) {  // in flash: only needed when recording
  const int step = rec_half ? 2 : 1;
  const int n = (hb.x1 - hb.x0) / step + 1;
  if (n <= 0) return;
  for (int r = 0; r < hb.rows; r++) {
    const int y = hb.y + r;
    if (rec_half && (y & 1)) continue;
    if (rec_len[pool] + 12 + n * 3 + 8 > rec_cap) {
      rec_over = true;
      return;
    }
    uint16_t *h = (uint16_t *)(rec_pool[pool] + rec_len[pool]);
    uint16_t *o = h + 6;
    const uint16_t *src = hb.buf + r * hb.w + (hb.x0 - hb.bx);
    for (int i = 0; i < n;) {
      int j = i;
      if (!src[i * step]) {
        while (j < n && !src[j * step] && j - i < 0x7FFF) j++;
        *o++ = 0x8000 | (j - i);
      } else {
        uint16_t *cnt = o++;
        while (j < n && src[j * step] && j - i < 0x7FFF) *o++ = src[j * step], j++;
        *cnt = j - i;
      }
      i = j;
    }
    const int words = o - (h + 6);
    h[0] = 'S', h[1] = rec_no, h[2] = y, h[3] = hb.x0, h[4] = n, h[5] = words;
    rec_len[pool] += 12 + words * 2;
  }
}

static void cmd_rec(const char *a) {
  if (!strncmp(a, "dump", 4)) {
    rec_left = 0;
    delay(40);
    if (!rec_pool[0] || !rec_pool[1]) rec_len[0] = rec_len[1] = 0;
    uint32_t sum = 0;
    for (int p = 0; p < 2; p++)
      for (uint32_t i = 0; i < rec_len[p]; i++) sum += rec_pool[p][i];
    oriole_serial_binary(true);
    // 6th field = 1: frames are deltas over the previous frame (record.py composites them sequentially)
    Serial.printf("REC %lu %lu %d %u %d 1\n", (unsigned long)rec_len[0], (unsigned long)rec_len[1], rec_half ? 2 : 1,
                  (unsigned)rec_no, ORIOLE_W);
    for (int p = 0; p < 2; p++)
      for (uint32_t off = 0; off < rec_len[p];) off += Serial.write(rec_pool[p] + off, min<uint32_t>(rec_len[p] - off, 4096));
    Serial.printf("\nREC END %lu\n", (unsigned long)sum);
    oriole_serial_binary(false);
    return;
  }
  if (!strncmp(a, "free", 4)) {
    rec_left = 0;
    delay(40);
    for (auto &p : rec_pool) free(p), p = nullptr;
    rec_cap = rec_len[0] = rec_len[1] = rec_no = 0;
    return;
  }
  int n = 0;
  float mb = 0;
  char mode[8] = "half";
  if (sscanf(a, "%d %7s %f", &n, mode, &mb) < 1 || n <= 0) {
    Serial.println("rec N [half|full] [MB] | rec dump | rec free");
    return;
  }
  rec_left = 0;
  delay(40);
  const uint32_t free_ps = heap_caps_get_free_size(MALLOC_CAP_SPIRAM) + rec_cap * 2;
  uint32_t total = mb > 0 ? (uint32_t)(mb * 1048576) : 4u << 20;
  total = min<uint32_t>(total, free_ps > (3u << 19) ? free_ps - (3u << 19) : 0) & ~15u;
  if (total / 2 != rec_cap) {
    for (auto &p : rec_pool) free(p), p = nullptr;
    rec_cap = total / 2;
    for (auto &p : rec_pool) p = (uint8_t *)heap_caps_malloc(rec_cap, MALLOC_CAP_SPIRAM);
    if (!rec_pool[0] || !rec_pool[1]) {
      for (auto &p : rec_pool) free(p), p = nullptr;
      rec_cap = 0;
      LOG("rec: no memory\n");
      return;
    }
  }
  rec_len[0] = rec_len[1] = 0;
  rec_no = 0;
  rec_over = false;
  rec_half = strcmp(mode, "full") != 0;
  rec_first = true;
  rec_left = n;
  oriole_damage_all();  // first recorded frame is full, subsequent frames are deltas
  LOG("rec: %d frames, %s, %lu KB\n", n, rec_half ? "half" : "full", (unsigned long)(rec_cap * 2 / 1024));
}

// ---------- Core 0 helper ----------
static SemaphoreHandle_t half_go, half_done;
static volatile int job_y, job_rows, job_x0, job_x1, job_bx, job_w;
static uint16_t *volatile job_buf;
static volatile uint32_t job_us;

static void clear_part() {  // fill this core's slice of the band with black
  const uint32_t c0 = hp_on ? esp_cpu_get_cycle_count() : 0;
  for (int r = 0; r < hb.rows; r++) memset(hb.buf + r * hb.w + (hb.x0 - hb.bx), 0, (hb.x1 - hb.x0 + 1) * 2);
  if (hp_on) hp_cyc[xPortGetCoreID()][HP_CLEAR] += esp_cpu_get_cycle_count() - c0;
}

static void helper_task(void *) {
  for (;;) {
    xSemaphoreTake(half_go, portMAX_DELAY);
    const uint32_t t0 = trace_now();
    hb = {job_buf, job_y, job_rows, job_x0, job_x1, job_bx, job_w};
    clear_part();
    m_draw();
    if (rec_cur) rec_band(0);
    job_us = trace_now() - t0;
    trace_span(TR_BAND, t0, job_y / ORIOLE_ROWS, t0 + job_us);
    xSemaphoreGive(half_done);
  }
}

// ---------- Screenshot & benchmark: render full frame on one core into RAM ----------
static uint16_t *volatile shot_buf;
static volatile bool shot_req, shot_ready, bench_ring_req;

static void render_full(uint16_t *dst, bool swap) {  // dst is 466×466 in PSRAM
  // Band buffer in internal RAM like a real frame, otherwise bench lies (PSRAM writes are slow)
  static uint16_t *tmp;  // in PSRAM: kept for good, and internal RAM is for Wi-Fi and Bluetooth (bench reads slower)
  if (!tmp) tmp = (uint16_t *)heap_caps_malloc(ORIOLE_ROWS * ORIOLE_W * 2, MALLOC_CAP_SPIRAM);
  if (!tmp) tmp = (uint16_t *)heap_caps_malloc(ORIOLE_ROWS * ORIOLE_W * 2, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!tmp) return;
  const OrioleBand saved = hb;
  for (int y = 0; y < ORIOLE_H; y += ORIOLE_ROWS) {
    hb = {tmp, y, min(ORIOLE_ROWS, ORIOLE_H - y), 0, ORIOLE_W - 1, 0, ORIOLE_W};
    clear_part();
    m_draw();
    if (!dst) continue;
    for (int i = 0; i < hb.rows * ORIOLE_W; i++) dst[y * ORIOLE_W + i] = swap ? __builtin_bswap16(tmp[i]) : tmp[i];
  }
  hb = saved;
}

// ---------- Frame task ----------
struct Stats {
  uint32_t ticks, drawn, bands, px, sum_us, max_us, missed, update_us, update_max, chased, late;
};
static Stats stats, report;
static uint32_t hp_report[2][HP_PARTS];
static volatile bool report_ready;
static volatile int bright_req = -1, power_req = -1, idle_req = -1;
static volatile bool disp_on = true, boot_cmd;
static int16_t split[ORIOLE_BANDS];
// Frame number when this band was last split: a stale split comes from a different screen (e.g. idle screen switched
// completely: first frame of Settings transition took 18 ms on right core, 6 ms on left), so restart from midpoint
static uint32_t split_seq[ORIOLE_BANDS], frame_seq;
// Per-band draw time from recent frames (us): middle bands with rings/digits are much heavier than edges — an average
// mispredicted the mode. Draw time only: buffer wait (bus queue) is modeled explicitly below — behind-the-scan has no
// queue wait, which otherwise made ahead-of-scan look lighter than it really is
static float band_cost[ORIOLE_BANDS];
static float us_per_px;  // bus time per pixel: QSPI = 4 bits/clock, 2 bytes/pixel

// Whether the frame fits ahead of the scan: each band must hit the bus before the scan reaches it. Each band waits for
// a free buffer (rendering runs ahead of the bus by at most nb bands), draws (recent cost × k), and queues on the bus.
// start is us elapsed since TE
static bool fits_ahead(const int16_t *fx0, const int16_t *fx1, float start, float blank, float row_us, float k) {
  const int nb = hd_buffers();
  float draw = start + 100, bus = draw, ends[4] = {};  // ends: when each recent band's buffer becomes free
  int n = 0;
  for (int b = 0; b < ORIOLE_BANDS; b++) {
    if (fx0[b] > fx1[b]) continue;
    const int x0 = max(fx0[b] & ~1, (int)chord_x0[b]), x1 = min(fx1[b] | 1, (int)chord_x1[b]);
    if (x0 > x1) continue;
    if (n >= nb) draw = fmaxf(draw, ends[n % nb]);
    draw += band_cost[b] * k + 20;
    const float go = fmaxf(draw, bus);
    if (go + 250 > blank + b * ORIOLE_ROWS * row_us) return false;
    bus = go + (x1 - x0 + 1) * min(ORIOLE_ROWS, ORIOLE_H - b * ORIOLE_ROWS) * us_per_px + 10;
    ends[n++ % nb] = bus;
  }
  return true;
}

// Wait until timestamp t (us): sleep for the bulk, spin for the remainder
static void wait_until(uint32_t t) {
  int32_t left = (int32_t)(t - trace_now());
  if (left > 2500) vTaskDelay(pdMS_TO_TICKS(left / 1000 - 1));
  while ((int32_t)(t - trace_now()) > 0) {
  }
}

static void bench_ring();

static void frame_task(void *) {
  hp_set_frame_task(xTaskGetCurrentTaskHandle());
  for (auto &c : band_cost) c = 300;
  us_per_px = 4e6f / cfg.bus_hz;
  chords();
  oriole_damage_all();
  oriole_subpixel = false;
  m_update(1.0f / 60);
  uint32_t report_at = millis() + cfg.report_ms;
  bool frame_new = true;
  uint32_t frame_clock = 0;
  // Next frame plan (decided before update): which TE to start on, whether to chase the scan, which scan will show it
  // and when. Scan s is the scan starting after TE number s
  uint32_t plan_te = hd_te_count() + 1, plan_show = plan_te, show_t = trace_now(), last_show = 0;
  bool plan_chase = false, sticky = false;
  int roomy = 0;  // consecutive behind-the-scan frames that would have easily fit ahead
  float lead_avg = 16000;  // average time from frame compute to display, us
  for (;;) {
    // Wake panel from 0x10 Sleep-In before waiting for TE (no TE pulses while asleep)
    const bool woke_panel = (power_req == 1);
    if (woke_panel) hd_set_power(true), power_req = -1;
    // Wait for planned TE; if it already fired while rendering the previous frame (heavy, behind scan), start right away
    if (hd_panel_is_on()) hd_wait_te(plan_te, 50);
    const uint32_t te = hd_te_count();
    if (!stats.ticks && !report.ticks) hc_stage(6);  // first frame
    stats.ticks++;
    if (idle_req >= 0) hd_set_idle(idle_req != 0), idle_req = -1;
    if (!woke_panel && bright_req >= 0) hd_set_brightness(bright_req), bright_req = -1;
    if (power_req == 0) hd_set_power(false), power_req = -1;

    int16_t fx0[ORIOLE_BANDS], fx1[ORIOLE_BANDS];
    portENTER_CRITICAL(&dmg_mux);
    memcpy(fx0, dmg_x0, sizeof(fx0));
    memcpy(fx1, dmg_x1, sizeof(fx1));
    for (int b = 0; b < ORIOLE_BANDS; b++) dmg_x0[b] = ORIOLE_W, dmg_x1[b] = -1;
    portEXIT_CRITICAL(&dmg_mux);

    const uint32_t t0 = trace_now();
    int bands = 0, px = 0;
    // Ahead of or behind the scan: follow the plan, but fall back to behind if ahead won't make it (prevent tearing)
    const uint32_t te_t = hd_te_rise(), blank = hd_te_blank(), period = hd_te_period() ? hd_te_period() : 16650;
    const float row_us = (float)(period - blank) / ORIOLE_H;
    const uint32_t scan = te_t + blank;  // start of active scan after this TE
    const bool chase = plan_chase || !fits_ahead(fx0, fx1, t0 - te_t, blank, row_us, 1.15f);
    const bool light = chase && fits_ahead(fx0, fx1, 0, blank, row_us, 1.5f);  // would fit ahead with headroom
    rec_cur = rec_left > 0 && (frame_new || rec_first) && !rec_over && rec_len[1] + 64 < rec_cap;
    frame_seq++;
    for (int b = 0; hd_panel_is_on() && b < ORIOLE_BANDS; b++) {
      if (fx0[b] > fx1[b]) continue;
      const int x0 = max(fx0[b] & ~1, (int)chord_x0[b]), x1 = min(fx1[b] | 1, (int)chord_x1[b]);
      if (x0 > x1) continue;
      if (!bands && rec_cur) {
        const uint32_t v[3] = {te, t0, frame_clock};
        rec_put(1, 'F', v, 3, 0);
        rec_first = false;
      }
      const int y = b * ORIOLE_ROWS, rows = min(ORIOLE_ROWS, ORIOLE_H - y), w = x1 - x0 + 1;
      uint16_t *buf = hd_buffer();
      const uint32_t c0 = trace_now();
      if (cfg.two_cores && w >= 160) {  // wide band — split across cores; shift split toward lighter side
        const bool fresh = frame_seq - split_seq[b] <= 3;  // split in one of the last 3 frames
        int sx = fresh && split[b] > x0 + 32 && split[b] < x1 - 32 ? split[b] : ((x0 + x1) / 2) & ~1;
        job_buf = buf, job_y = y, job_rows = rows, job_x0 = sx, job_x1 = x1, job_bx = x0, job_w = w;
        xSemaphoreGive(half_go);
        hb = {buf, y, rows, x0, sx - 1, x0, w};
        clear_part();
        m_draw();
        if (rec_cur) rec_band(1);
        const uint32_t c1 = trace_now();
        trace_span(TR_BAND, c0, b, c1);
        xSemaphoreTake(half_done, portMAX_DELAY);
        const uint32_t c2 = trace_now();
        if (c2 - c1 >= 5) trace_span(TR_WAIT_HALF, c1, b, c2);
        const int left = c1 - c0, right = job_us, tot = left + right;
        const int step = tot > 0 ? constrain((int)((left - right) * (float)w / (2.0f * tot)), -64, 64) : 0;
        split[b] = constrain(sx - step, x0 + 32, x1 - 32) & ~1, split_seq[b] = frame_seq;
      } else {
        hb = {buf, y, rows, x0, x1, x0, w};
        clear_part();
        m_draw();
        if (rec_cur) rec_band(1);
        trace_span(TR_BAND, c0, b);
      }
      band_cost[b] = band_cost[b] * 0.5f + 0.5f * (float)(trace_now() - c0);
      if (chase) wait_until(scan + (uint32_t)((y + rows) * row_us) + 40);  // current scan has passed this band
      hd_send(x0, y, w, rows);
      bands++, px += w * rows;
    }
    uint32_t frame_us = 0, missed = 0;
    if (bands) {
      const uint32_t f0 = trace_now();
      hd_wait_idle();
      trace_span(TR_FINISH, f0);
      frame_us = trace_now() - t0;
      missed = (int32_t)(te - plan_te) > 0 ? te - plan_te : 0;  // frame started past its planned TE
      trace_span(TR_FRAME, t0, min(missed, (uint32_t)255) | (chase ? 256 : 0), t0 + frame_us);
      stats.drawn++, stats.bands += bands, stats.px += px, stats.sum_us += frame_us, stats.missed += missed;
      stats.chased += chase;
      stats.max_us = max(stats.max_us, frame_us);
      // Shown on a different scan than its timestamp was computed for: fell back from ahead (prev doubled) or started
      // late
      last_show = te + chase;
      stats.late += last_show != plan_show;
      // Stay behind the scan until motion ends; return to ahead only after half a second of consecutive light frames
      roomy = light ? roomy + 1 : 0;
      sticky = chase && roomy < 30;
    } else {
      sticky = false, roomy = 0;  // nothing moving — safe to switch mode invisibly
    }
    if (woke_panel) {  // fresh frame is now in GRAM — restore brightness without flashing the stale frame
      if (bright_req >= 0) hd_set_brightness(bright_req), bright_req = -1;
      else hd_restore_brightness();
    }
    if (rec_cur && bands) {
      if (!rec_over) {
        const uint32_t v[1] = {frame_us};
        rec_put(1, 'E', v, 1, missed);
        rec_no++;
      }
      if (rec_over || --rec_left <= 0) {
        if (rec_over) LOG("rec: memory is full after %u frames\n", (unsigned)rec_no);
        rec_left = 0;
      }
    }
    rec_cur = false;
    hp_frame_end();  // sketch requested sleep (oriole_sleep) — handle here while frame is on screen and bus is idle

    // Plan the next frame: start on the nearest TE (immediately if already arrived), keep current mode. Never put two
    // frames in the same scan: switching behind → ahead waits one extra TE
    const uint32_t p0 = trace_now();
    uint32_t te_now, te_now_t;
    hd_te_snapshot(&te_now, &te_now_t);
    plan_chase = sticky;
    plan_te = te_now != te ? te_now : te_now + 1;
    if ((int32_t)(plan_te + plan_chase - last_show) <= 0) plan_te = last_show + 1 - plan_chase;
    plan_show = plan_te + plan_chase;
    // Animation clock — start of the scan that will show the frame. If TE is absent (panel silent), use board clock
    const uint32_t te_per = hd_te_period(), show_prev = show_t;
    show_t = te_per ? te_now_t + (plan_show - te_now) * te_per + hd_te_blank() : p0;
    trace_mark(TR_CLOCK, (uint16_t)constrain((int32_t)(show_t - p0), 0, 65535), plan_chase);
    // Finger sample time: (avg compute→display + 8 ms) before display — matches frame cadence and almost always falls
    // between two touch reports (~10 ms apart, unsynced to display). Average rather than instantaneous to avoid jitter
    lead_avg += (constrain((int32_t)(show_t - p0), 0, 50000) - lead_avg) * 0.05f;
    hf_finger_t = show_t - (uint32_t)(lead_avg + 8000);
    // Virtual clock — while paused, advances only on explicit steps (exact 1/60 s)
    float dt = constrain((int32_t)(show_t - show_prev) / 1e6f, 0.001f, 0.1f);
    frame_new = !vt_paused || vt_steps > 0;
    if (vt_paused && frame_new) vt_steps--, trace_mark(TR_STEP, vt_steps);
    if (vt_paused || vt_fixed) dt = 1.0f / 60;
    if (frame_new) {
      m_clock += (uint32_t)(dt * 1e6f + 0.5f);
      frame_clock = (uint32_t)m_clock;
      oriole_subpixel = false;  // reset every frame: opt in during update if needed
      m_update(vt_paused || vt_fixed ? dt : dt * slowmo);
      const uint32_t u = trace_now() - p0;
      trace_span(TR_PREPARE, p0, 0, p0 + u);
      stats.update_us += u, stats.update_max = max(stats.update_max, u);
    }
    if (shot_req) {
      render_full(shot_buf, true);
      shot_req = false, shot_ready = true;
    }
    if (bench_ring_req) bench_ring(), bench_ring_req = false;
    if (cfg.report_ms && (int32_t)(millis() - report_at) >= 0) {
      // After sleep, millis() jumps forward: don't catch up missed intervals (would log once per frame)
      report_at = (int32_t)(millis() - report_at) >= cfg.report_ms ? millis() + cfg.report_ms : report_at + cfg.report_ms;
      if (!report_ready) {
        report = stats, report_ready = true;
        memcpy(hp_report, hp_cyc, sizeof(hp_report));
      }
      stats = {};
      memset(hp_cyc, 0, sizeof(hp_cyc));
    }
    oriole_trace_pump();
  }
}

void hf_service_idle() {
  if (shot_req) {
    render_full(shot_buf, true);
    shot_req = false, shot_ready = true;
  }
}

// ---------- Commands ----------
static void cmd_shot(const char *) {
  if (!shot_buf) shot_buf = (uint16_t *)heap_caps_malloc(ORIOLE_W * ORIOLE_H * 2, MALLOC_CAP_SPIRAM);
  if (!shot_buf) return;
  shot_ready = false, shot_req = true;
  hp_kick_awake();
  const uint32_t t0 = millis();
  while (!shot_ready && millis() - t0 < 1000) delay(2);
  if (shot_ready) hc_send_image(shot_buf, ORIOLE_W, ORIOLE_H);
}

// bench ring — one ring (r 100, thickness 20) into an internal-RAM band across variants: cycles per ring pixel
static void bench_ring() {
  static uint16_t *tmp = (uint16_t *)heap_caps_malloc(ORIOLE_ROWS * ORIOLE_W * 2, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  const OrioleBand saved = hb;
  const float area = 2 * ORIOLE_PI * 100 * 20;
  struct V {
    const char *name;
    float frac;
    uint32_t track;
  } vs[] = {{"full", 1, 0}, {"arc 0.7", 0.7f, 0}, {"arc 0.7 + track", 0.7f, 0x303030}, {"arc 0.3 + track", 0.3f, 0x303030}};
  for (auto &v : vs) {
    uint32_t cyc = 0;
    for (int y = 0; y < ORIOLE_H; y += ORIOLE_ROWS) {
      hb = {tmp, y, min(ORIOLE_ROWS, ORIOLE_H - y), 0, ORIOLE_W - 1, 0, ORIOLE_W};
      const uint32_t c0 = esp_cpu_get_cycle_count();
      oriole_ring(233, 233, 100, 20, v.frac, 0xFF3060, v.track);
      cyc += esp_cpu_get_cycle_count() - c0;
    }
    LOG("bench ring %s: %.2f ms, %.0f cycles/px\n", v.name, cyc / 240000.0f, cyc / area);
  }
  struct R {
    const char *name;
    float x0, y0, x1, y1, r, a;
  } rs[] = {{"panel 466x466 r120", 0, -100, 466, 366, 120, 1}, {"row 300x62 r31", 83, 200, 383, 262, 31, 1},
            {"row 300x62 r31 alpha 0.5", 83, 200, 383, 262, 31, 0.5f}};
  for (auto &v : rs) {
    uint32_t cyc = 0;
    for (int y = 0; y < ORIOLE_H; y += ORIOLE_ROWS) {
      hb = {tmp, y, min(ORIOLE_ROWS, ORIOLE_H - y), 0, ORIOLE_W - 1, 0, ORIOLE_W};
      const uint32_t c0 = esp_cpu_get_cycle_count();
      oriole_rrect(v.x0, v.y0, v.x1, v.y1, v.r, 0x202024, v.a);
      cyc += esp_cpu_get_cycle_count() - c0;
    }
    const float area = (v.x1 - v.x0) * (fminf(v.y1, 466) - fmaxf(v.y0, 0));
    LOG("bench rrect %s: %.2f ms, %.1f cycles/px\n", v.name, cyc / 240000.0f, cyc / area);
  }
  hb = saved;
}

static volatile bool bench_req;
static void cmd_bench(const char *a) {  // full frame on one core without display output — measures raw draw cost
  if (!strcmp(a, "ring")) {  // run in frame task between frames so nothing preempts it
    bench_ring_req = true;
    return;
  }
  static uint16_t *dummy;
  vt_paused = true;  // freeze state while benchmarking
  delay(40);
  const uint32_t t0 = trace_now();
  for (int k = 0; k < 5; k++) render_full(dummy, false);
  LOG("bench: full frame on one core %.2f ms\n", (trace_now() - t0) / 5000.0f);
  vt_paused = false;
}

void oriole_brightness(uint8_t level) {
  bright_req = level;
}

void oriole_display_on(bool on) {
  disp_on = on, power_req = on ? 1 : 0;
}

void oriole_display_idle(bool on) {
  idle_req = on ? 1 : 0;
}

bool oriole_display_is_on() {
  return disp_on;
}

// BOOT button — GPIO0 (active low): a click registers after two consecutive pressed frames following two released
// frames (contact bounce is shorter than a frame). The serial "boot" command simulates the same click
static bool boot_swallow;  // BOOT woke the board (oriole_power.cpp): this press is already consumed

void hf_swallow_boot() {
  boot_swallow = true;
}

bool oriole_boot_click() {
  static uint8_t hist = 0xFF;
  static bool down;
  hist = hist << 1 | (gpio_get_level(GPIO_NUM_0) ? 1 : 0);
  if (boot_cmd) return boot_cmd = false, true;
  if (boot_swallow) boot_swallow = false, down = true;
  if (!down && (hist & 3) == 0) return down = true;
  if (down && (hist & 3) == 3) down = false;
  return false;
}

bool oriole_begin(OrioleUpdate update, OrioleDraw draw, const OrioleConfig &c) {
  cfg = c;
  m_update = update;
  m_draw = draw;
  hc_begin(cfg.name);
  if (hc_safe_mode()) return false;
  if (!hd_begin(cfg.bus_hz, cfg.buffers, cfg.brightness)) return hc_boot_done(), false;
  hc_stage(4);
  if (cfg.touch) ht_begin();
  pinMode(0, INPUT_PULLUP);  // BOOT button
  hc_stage(5);
  hc_boot_done();
  hu_begin();
  half_go = xSemaphoreCreateBinary();
  half_done = xSemaphoreCreateBinary();
  oriole_trace_name(TR_FRAME, "frame", 'X');
  oriole_trace_name(TR_PREPARE, "prepare", 'X');
  oriole_trace_name(TR_BAND, "band", 'X');
  oriole_trace_name(TR_WAIT_HALF, "wait right half", 'X');
  oriole_trace_name(TR_FINISH, "last band out", 'X');
  oriole_trace_name(TR_REC, "rec", 'X');
  oriole_trace_name(TR_STEP, "step", 'i');
  oriole_trace_name(TR_CLOCK, "clock", 'i');  // before update: us until display shows frame; 1 = behind scan
  oriole_command("shot", cmd_shot);
  oriole_command("bench", cmd_bench);
  oriole_command("rec", cmd_rec);
  oriole_command("pause", [](const char *) { vt_steps = 0, vt_paused = true; });
  oriole_command("resume", [](const char *) { vt_steps = 0, vt_paused = false; });
  oriole_command("step", [](const char *a) { vt_steps += max(1, atoi(a)), vt_paused = true; });
  oriole_command("clock", [](const char *a) { vt_fixed = !strcmp(a, "fixed"); });
  oriole_command("slow", [](const char *a) { slowmo = 1 / constrain(atof(a), 1.0f, 100.0f); });
  oriole_command("bright", [](const char *a) { oriole_brightness(atoi(a)); });
  oriole_command("boot", [](const char *) { boot_cmd = true, oriole_wake_notify(); });
  oriole_command("redraw", [](const char *) { oriole_damage_all(); });
  oriole_command("prof", [](const char *) { hp_on = !hp_on; });
  if (cfg.two_cores) xTaskCreatePinnedToCore(helper_task, "oriole_helper", 4096, nullptr, 10, nullptr, 0);
  xTaskCreatePinnedToCore(frame_task, "oriole_frames", 6144, nullptr, 5, nullptr, 1);
  LOG("oriole: started, free internal %u KB, psram %u KB\n", heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024,
      heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024);
  return true;
}

void oriole_loop() {
  hc_loop();
  if (report_ready) {
    const OrioleBattery b = oriole_battery();
    if (!b.ok || b.usb) {  // skip periodic FPS/idle log spam on battery
      const Stats &s = report;
      const float sec = cfg.report_ms / 1000.0f;
      if (s.drawn)
        LOG("%s: %.0f fps drawn of %.0f (%lu%% behind the scan), frame %.2f ms (max %.2f), %.1f bands %.0f%% of "
            "screen, update %.2f ms (max %.2f), missed %lu, late %lu\n", cfg.name, s.drawn / sec, s.ticks / sec,
            (unsigned long)(100 * s.chased / s.drawn), s.sum_us / 1000.0f / s.drawn, s.max_us / 1000.0f,
            (float)s.bands / s.drawn, 100.0f * s.px / s.drawn / (ORIOLE_W * ORIOLE_H),
            s.update_us / 1000.0f / max((uint32_t)1, s.ticks), s.update_max / 1000.0f, (unsigned long)s.missed,
            (unsigned long)s.late);
      else
        LOG("%s: idle (%.0f ticks/s), update %.2f ms\n", cfg.name, s.ticks / sec, s.update_us / 1000.0f / max((uint32_t)1, s.ticks));
      if (hp_on && s.drawn) {  // ms per drawn frame: core 1 / core 0
        static const char *const N[HP_PARTS] = {"text", "mask", "image", "rrect", "circle", "ring", "arc", "edge", "line", "clear", "-"};
        char line[280];
        int n = snprintf(line, sizeof(line), "%s prof ms/frame (core1/core0):", cfg.name);
        for (int i = 0; i < HP_PARTS - 1; i++)
          n += snprintf(line + n, sizeof(line) - n, " %s %.2f/%.2f", N[i], hp_report[1][i] / 240000.0f / s.drawn,
                        hp_report[0][i] / 240000.0f / s.drawn);
        LOG("%s\n", line);
      }
    }
    report_ready = false;
  }
  if (!Serial.available()) delay(oriole_asleep() ? 100 : 5);
}
