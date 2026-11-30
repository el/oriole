// power.h — Always On and sleep (lib/Oriole: oriole_sleep; docs/oriole.md, section 12; tried first in experiments/SleepLab).
//
// 15 s without touches and motion: the screen fades out (0.25 s, display.h's brightness spring) and, at zero, only
// the face's date and clock come back, dim on black — Always On. The board sleeps (light sleep: memory and program
// stay) and wakes once a minute for one frame: new digits, set without rolling (asleep there is no time to play a
// roll), and the pair a few pixels elsewhere (AMOLED burn-in: 8 places on a 7 px circle). The panel keeps the picture
// by itself. (BOOT is the assistant's push-to-talk now, assistant.h: it no longer turns the screen off.)
// A touch, BOOT or picking the board up (after it lay still) — the screen where it was, at full brightness, at once;
// the waking touch presses nothing, the waking BOOT is already talking. A touch while the screen is fading out — it
// stays. While the assistant listens, thinks or speaks the screen stays on and the board does not really sleep (the
// sound needs the processor): oriole_stay_awake; while Wi-Fi is on — neither (net.h). On USB power it does not either
// (Oriole: the USB port would go quiet and the board could not be flashed) — the same screens and wake-ups, the frames
// just go on.
// Commands: aod on|off (Always On, or dark when idle), idle N (s; 0 — never), sleep (Always On now), wake (as a
// touch — only while the board stays up: on USB), usb on|off (really sleep on USB too — the port then goes quiet:
// wake the board by hand before flashing it).
// Included from Oriole.ino after gemini.h, before assistant.h.
#include <sys/time.h>

#define PW_AOD_BRIGHT 22            // CO5300 Idle Mode (0x39) brightness (of 255)
#define PW_AOD_TIMEOUT_MS 300000u   // 5 minutes for "On for 5m" Always On mode
#define PW_TIME 0xB8B2A8            // Always On clock (RGB MSBs >= 0x80 for CO5300 8-color idle mode)
#define PW_DATE 0x888A90            // Always On date  (RGB MSBs >= 0x80 so it stays crisp in 0x39 mode)

enum : uint8_t { AOD_OFF = 0, AOD_5M = 1, AOD_FULL = 2 };
enum { PW_ACTIVE, PW_FADING, PW_AOD, PW_DARK };
static int pw_mode = PW_ACTIVE;
static bool pw_to_aod;         // where the fade goes: Always On or dark
static float pw_k;             // Always On brightness ramp, 0..1
static int64_t pw_active_us;   // the last touch or motion
static int64_t pw_aod_since_us;
static uint32_t pw_motion;
static bool pw_held;           // oriole_stay_awake held for the assistant
static bool pw_palm_fade;      // fade triggered by palm cover: ignore wrist motion jiggle during fade
static volatile bool pw_cmd_sleep, pw_cmd_wake;
static bool pw_woke_boot, pw_boot_cmd;  // assistant.h: woke via BOOT (don't treat release as home click) / serial `boot` click

static uint32_t pw_ms_to_minute() {  // until the next minute, +30 ms to be sure it has turned
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  return 60000 - (uint32_t)((tv.tv_sec % 60) * 1000 + tv.tv_usec / 1000) + 30;
}

// Milliseconds until the next scheduled Night Mode start/end boundary (0 if unscheduled or clock unset)
static uint32_t pw_ms_to_night_change() {
  if (!oriole_clock_valid() || (cfg.night != 1 && cfg.night != 2)) return 0;
  const int start_h = cfg.night == 1 ? 22 : 23, end_h = cfg.night == 1 ? 7 : 6;
  const time_t now = time(nullptr) + fc_offset;
  struct tm tm;
  localtime_r(&now, &tm);
  const int32_t sec_now = tm.tm_hour * 3600 + tm.tm_min * 60 + tm.tm_sec;
  int32_t delta = (fc_night_on ? end_h : start_h) * 3600 - sec_now;
  if (delta <= 0) delta += 86400;
  return (uint32_t)(delta + 2) * 1000u;
}

static uint32_t pw_dark_sleep_ms() {
  uint32_t ms = pw_ms_to_night_change();
  const int32_t t = timer_ms_left();
  if (t >= 0) {
    const uint32_t tm_ms = (uint32_t)t + 20;
    ms = ms ? min(ms, tm_ms) : tm_ms;
  }
  return ms;
}

static uint32_t pw_aod_sleep_ms(int64_t now) {
  uint32_t ms = pw_ms_to_minute();
  if (cfg.aod_mode == AOD_5M) {
    const int64_t rem = (int64_t)PW_AOD_TIMEOUT_MS - (now - pw_aod_since_us) / 1000;
    ms = min<uint32_t>(ms, rem > 50 ? (uint32_t)rem : 50u);
  }
  const int32_t t = timer_ms_left();
  if (t >= 0 && (uint32_t)t + 20 < ms) ms = (uint32_t)t + 20;
  return ms;
}

static void pw_enter_dark(bool night) {
  pw_mode = PW_DARK, pw_active_flag = false, pw_keep_lit = false, pw_bright = -1;
  oriole_display_idle(false);
  if (oriole_display_is_on()) oriole_display_on(false), LOG("screen off%s\n", night ? " (night)" : "");
  oriole_sleep_wake_sources(!dp_locked, !night);
  oriole_motion_enable(!night);  // Night Mode: power down QMI8658 accelerometer
  bt_set_night_pause(night);     // Night Mode: pause BLE so ESP32 enters true light sleep
  oriole_sleep(pw_dark_sleep_ms());
}

static void pw_fade(bool to_aod) {
  pw_mode = PW_FADING, pw_active_flag = false, pw_to_aod = pw_keep_lit = to_aod, dp_power.target = 0;
}

static void pw_wake(uint8_t w) {  // the screen where it was, at full brightness, at once
  static const char *const NAMES[] = {"", "touch", "BOOT", "motion", "timer", "event"};
  LOG("power: woke by %s\n", w < 6 ? NAMES[w] : "?");
  pw_mode = PW_ACTIVE, pw_active_flag = true, pw_bright = -1, pw_keep_lit = false, pw_active_us = esp_timer_get_time();
  oriole_display_idle(false);
  oriole_motion_enable(true);
  bt_set_night_pause(false);
  oriole_sleep_wake_sources(true, true);
  face_still(false);
  if (!oriole_display_is_on()) oriole_display_on(true), dp_sent = -1;
  oriole_spring_set(dp_power, 1);
  oriole_damage_all();
  wx_on_wake();  // run deferred Weather/Calendar sync if stale
}

// Every frame, first (before the face: Always On wants its digits without rolling)
static void power_tick(float dt) {
  const OrioleFinger &f = oriole_finger;
  const int64_t now = esp_timer_get_time();
  const bool moved = oriole_motion_count() != pw_motion;
  const bool busy = ai_busy();
  if (f.down || moved || busy) pw_active_us = now;  // touched, moved or talking — not idle
  pw_motion = oriole_motion_count();
  if (busy != pw_held) pw_held = busy, oriole_stay_awake(pw_held);
  uint8_t w = oriole_woke();
  if (pw_cmd_wake) {
    pw_cmd_wake = false;
    if (pw_mode == PW_AOD || pw_mode == PW_DARK) w = (w && w != ORIOLE_WAKE_TIMER) ? w : ORIOLE_WAKE_EXT;
  }
  if (w == ORIOLE_WAKE_BOOT && (pw_mode == PW_AOD || pw_mode == PW_DARK)) pw_woke_boot = true;
  const bool boot_ev = oriole_boot_click();
  if (boot_ev && digitalRead(0) != LOW && pw_mode == PW_ACTIVE) pw_boot_cmd = true;  // serial `boot` command
  const bool boot = boot_ev || (digitalRead(0) == LOW && pw_mode == PW_FADING);  // BOOT cancels a fade
  const bool palm = oriole_palm_event();
  switch (pw_mode) {
    case PW_ACTIVE: {
      pw_active_flag = true, pw_palm_fade = false;
      const int idle_s = cfg.idle_s;
      if (palm || pw_cmd_sleep || (idle_s && now - pw_active_us > idle_s * 1000000ll)) {
        if (palm) {
          if (pwr_menu_on) pwr_menu_on = false;
          pw_palm_fade = true;
          LOG("power: palm -> %s\n", (!face_night_window() && cfg.aod_mode != AOD_OFF) ? "AOD" : "dark");
        }
        fc_night_on = face_night_window();
        pw_fade(!fc_night_on && cfg.aod_mode != AOD_OFF);
      }
      break;
    }
    case PW_FADING:
      // Touched, BOOT, picked up, or Power Menu opened while fading out — the screen stays
      // (during a palm-triggered fade, ignore accelerometer motion so covering the watch on your wrist doesn't cancel it)
      if (f.down || boot || busy || (moved && !pw_palm_fade) || pwr_menu_on) {
        pw_mode = PW_ACTIVE, pw_active_flag = true, pw_keep_lit = false, pw_palm_fade = false;
        dp_power.target = 1, pw_active_us = now;
      } else if (dp_power.x < 0.01f) {
        pw_palm_fade = false;
        fc_night_on = face_night_window();
        if (pw_to_aod && !fc_night_on && cfg.aod_mode != AOD_OFF) {
          pw_mode = PW_AOD, pw_active_flag = false, pw_k = 0, pw_bright = 0, pw_aod_since_us = now;
          oriole_display_idle(true);  // CO5300 Idle Mode (0x39)
          oriole_sleep_wake_sources(!dp_locked, true);
          face_still(true);
          oriole_damage_all();
        } else {
          pw_enter_dark(fc_night_on);
        }
      }
      break;
    case PW_AOD:
      oriole_sleep_wake_sources(!dp_locked, !fc_night_on);
      if (w && w != ORIOLE_WAKE_TIMER) {
        pw_wake(w);
      } else {
        if (w == ORIOLE_WAKE_TIMER) fc_check = true, fc_night_on = face_night_window();
        const bool aod_expired = cfg.aod_mode == AOD_5M && (now - pw_aod_since_us) >= (int64_t)PW_AOD_TIMEOUT_MS * 1000ll;
        if (fc_night_on || cfg.aod_mode == AOD_OFF || aod_expired) {
          pw_enter_dark(fc_night_on);
        } else if (pw_k < 1) {  // Always On comes up in 0.4 s, then sleep until the next minute / 5m cutoff
          pw_k = fminf(1, pw_k + dt / 0.4f), pw_bright = (int)lroundf(PW_AOD_BRIGHT * pw_k);
        } else if (!oriole_asleep()) {
          oriole_sleep(pw_aod_sleep_ms(now));
        }
      }
      break;
    case PW_DARK:
      if (w && w != ORIOLE_WAKE_TIMER) {
        pw_wake(w);
      } else if (w == ORIOLE_WAKE_TIMER) {
        fc_night_on = face_night_window();
        if (!fc_night_on && cfg.aod_mode == AOD_FULL) {  // morning arrived with Full AOD: resume daytime AOD & BLE
          oriole_motion_enable(true);
          bt_set_night_pause(false);
          pw_mode = PW_AOD, pw_active_flag = false, pw_k = 0, pw_bright = 0, pw_keep_lit = true, pw_aod_since_us = now;
          oriole_display_idle(true);
          oriole_sleep_wake_sources(!dp_locked, true);
          if (!oriole_display_is_on()) oriole_display_on(true), dp_sent = -1;
          face_still(true);
          oriole_damage_all();
        } else {
          pw_enter_dark(fc_night_on);
        }
      }
      break;
  }
  pw_cmd_sleep = false;  // sent while already asleep — it must not put the board back to sleep right after it wakes
}

// Always On: the face's date and clock, dim, a few pixels elsewhere every minute
static void power_layout() {
  static const int8_t SX[8] = {0, 5, 7, 5, 0, -5, -7, -5}, SY[8] = {-7, -5, 0, 5, 7, 5, 0, -5};
  const int i = fc_min >= 0 ? fc_min & 7 : 0;
  const OrioleView v;
  const int st = face_style();  // the face's style (face.h): dim, no seconds, no rings
  const float dy = fc_dy.target, x = CX + SX[i];
  const bool an = face_analog(st);
  const float date_y = an ? 0 : st == FS_STACKED ? fc_st_date_y : FACE_DATE_Y + dy;
  oriole_roll_layout(r_date, x, date_y + SY[i], fnc(PW_DATE), an ? 0 : fc_date_a.target, &oriole_black, v);
  oriole_roll_layout(r_time, x, FACE_TIME_Y + dy + SY[i], fnc(PW_TIME), an || st == FS_STACKED ? 0 : 1,
                   &oriole_black, v);
  const float sa = st == FS_STACKED ? 1 : 0;
  oriole_roll_layout(r_hh, x, fc_st_hh_y + SY[i], fnc(PW_TIME), sa, &oriole_black, v);
  oriole_roll_layout(r_mm, x, fc_st_mm_y + SY[i], fnc(PW_DATE), sa, &oriole_black, v);
  face_hands(x, CX + SY[i], PW_TIME, false, an ? 1 : 0, v);
}

static void power_draw() {
  oriole_roll_draw(r_date), oriole_roll_draw(r_time), oriole_roll_draw(r_hh), oriole_roll_draw(r_mm);
  for (auto &h : fc_hand) oriole_item_draw(h);
  oriole_item_draw(fc_cap[0]), oriole_item_draw(fc_cap[1]);
}

static void power_build() {  // after oriole_begin: the motion sensor is on its I2C bus
  oriole_motion_begin(250);  // 250 mg @ 21 Hz LP: fewer false wakes while carried
  pw_active_us = esp_timer_get_time();
  oriole_command("aod", [](const char *a) {
    const int m = !strcmp(a, "off") || !strcmp(a, "0") ? AOD_OFF
                : !strcmp(a, "5m") || !strcmp(a, "1")  ? AOD_5M
                                                       : AOD_FULL;
    cfg_ui_set("aod_mode", m);
    LOG("aod: %s\n", m == AOD_OFF ? "off" : m == AOD_5M ? "5m" : "full");
  });
  oriole_command("idle", [](const char *a) {
    const int s = constrain(atoi(a), 0, 300);
    cfg_ui_set("idle_s", s);
    LOG("idle: %d s\n", s);
  });
  oriole_command("sleep", [](const char *) { pw_cmd_sleep = true; });
  oriole_command("wake", [](const char *) { pw_cmd_wake = true, oriole_wake_notify(); });
  oriole_command("usb", [](const char *a) { oriole_sleep_on_usb(strcmp(a, "off") != 0); });
}
