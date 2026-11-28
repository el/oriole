// Internal Oriole interfaces shared across library files. Not needed by sketches.
#pragma once

#include "Oriole.h"

// Board pins (Waveshare ESP32-S3-Touch-AMOLED-1.75C schematic)
#define ORIOLE_PIN_SD0 4
#define ORIOLE_PIN_SD1 5
#define ORIOLE_PIN_SD2 6
#define ORIOLE_PIN_SD3 7
#define ORIOLE_PIN_SCLK 38
#define ORIOLE_PIN_CS 12
#define ORIOLE_PIN_RST 1
#define ORIOLE_PIN_TE 13
#define ORIOLE_PIN_SDA 15
#define ORIOLE_PIN_SCL 14
#define ORIOLE_PIN_TP_INT 11
#define ORIOLE_PIN_TP_RST 2
#define ORIOLE_PIN_BOOT 0
#define ORIOLE_PIN_IMU_INT1 21  // QMI8658 INT1 (QMI_INT1 net on schematic; INT2 is not connected)
// Audio: I2S to ES8311 codec (speaker) and speaker amplifier
#define ORIOLE_PIN_MCLK 16
#define ORIOLE_PIN_BCLK 9
#define ORIOLE_PIN_LRCK 45
#define ORIOLE_PIN_DOUT 8
#define ORIOLE_PIN_DIN 10  // ES7210 SDOUT1: the microphones
#define ORIOLE_PIN_PA 46

// ---------- Display (oriole_display.cpp) ----------
bool hd_begin(uint32_t hz, int buffers, uint8_t brightness);
uint16_t *hd_buffer();                       // free DMA buffer (waits if all are queued)
void hd_send(int x0, int y, int w, int rows);  // enqueue buffer returned by hd_buffer (non-blocking)
void hd_wait_idle();                         // wait until all queued transfers reach the display
bool hd_wait_te(uint32_t count, uint32_t timeout_ms);  // wait until TE counter reaches count (returns immediately if already reached)
void hd_te_snapshot(uint32_t *count, uint32_t *rise);   // latest TE number and timestamp as a consistent pair
uint32_t hd_te_count();
uint32_t hd_te_period();
uint32_t hd_te_rise();
uint32_t hd_te_blank();                    // TE blanking pause: row scanout starts when it ends
void hd_set_brightness(uint8_t level);       // between frames (called by the engine)
void hd_restore_brightness();                // restore last brightness (after waking from 0x10)
void hd_set_power(bool on);                  // panel visible (0x11+0x29) / sleeping (0x28+0x10) — between frames
void hd_set_idle(bool on);                   // CO5300 Idle Mode (0x39 / 0x38) — for Always On
void hd_te_enable(bool on);                  // enable/disable TE interrupt (avoid 120 IRQ/s while idle)
bool hd_panel_is_on();                       // panel is physically not in Sleep-In (TE is active)
int hd_buffers();
void hd_state(int *fly, int *queued, int *free_bufs);  // output queue state — for sys (who is waiting on what)
void hd_regs(char *out, int n);  // DMA channel and SPI2 registers — for sys (hang diagnostics)

// Touch I2C bus (oriole_touch.cpp): another device on it (400 kHz), nullptr if no response or bus unavailable
struct i2c_master_dev_t;
i2c_master_dev_t *ht_i2c_device(uint8_t addr);
// Bus busy lock: touch task holds it during transactions, sleep holds it while sleeping (don't sleep mid-transaction)
void ht_bus_lock();
void ht_bus_unlock();
void ht_kick();  // read a touch report now (its interrupt may have been disabled during sleep)
void ht_set_idle(bool idle);  // poll PMU/battery less frequently while idle

// ---------- Sleep (oriole_power.cpp) ----------
void hp_set_frame_task(TaskHandle_t h);  // frame task: wake via notification from awake-idle
void hp_kick_awake();                    // wake sleep_awake loop (e.g. for shot) without exiting sleep
void IRAM_ATTR hp_wake_from_isr();       // wake sleep_awake from an ISR (touch, IMU, BOOT)
void hp_frame_end();  // called by engine once frame is on screen: sleep if requested; wait for wake if pretending
void hf_service_idle();  // from sleep_awake: serve a deferred shot while the screen is asleep
void hu_swallow_touch();  // wake touch: ignore press until the finger is lifted (oriole_ui.cpp)
void hf_swallow_boot();   // wake BOOT press: do not count as a click (oriole_frame.cpp)

// ---------- Touch (oriole_touch.cpp) ----------
bool ht_begin();

// ---------- UI (oriole_ui.cpp) ----------
void hu_begin();  // default springs, synthetic touch commands
// Timestamp at which to sample the real finger for the upcoming frame (us, board clock): set by the engine before
// update at a constant lead time before frame display so finger motion stays even (oriole_frame.cpp)
extern uint32_t hf_finger_t;

// Per-element-type profiler (oriole_ui.cpp writes, oriole_frame.cpp prints on the prof command)
#define HP_PARTS 11  // 0..8 — OrioleItem kinds, 9 — black band background, 10 — everything else in draw
#define HP_CLEAR 9
extern volatile bool hp_on;
extern uint32_t hp_cyc[2][HP_PARTS];

// ---------- Core (oriole_core.cpp) ----------
void hc_begin(const char *name);
void hc_trace_setup();
void hc_loop();
void hc_send_image(const uint16_t *px, int w, int h);  // for shot: SHOT w h / pixels / SHOT END checksum
void hc_stage(int s);   // boot stage (0 core, 1 display bus, 2 panel, 3 dma, 4 touch, 5 tasks, 6 first frame, 7 running)
bool hc_safe_mode();    // crashed twice in a row — boot without display
void hc_boot_done();    // boot finished: remove watchdog from setup()
