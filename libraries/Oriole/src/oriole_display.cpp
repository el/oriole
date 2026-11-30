// Custom CO5300 (QSPI) display driver for Oriole.
//
// SPI2 bus is exclusively ours (in AmoledBoard it was shared with Arduino_GFX and acquired per frame — 0.06 ms,
// and the first band's window went through the driver — another 0.21 ms). The ESP-IDF driver is only used at startup
// to initialize the panel and configure SPI registers for three transfer shapes, which we snapshot and replay from IRAM.
//
// CO5300 protocol:
//   * command — 1-line: byte 0x02, address 0x00 cmd 0x00, data;
//   * pixels — 4-line: byte 0x32, address 0x00 0x3C 0x00 ("memory write continue"), big-endian RGB565;
//   * window: CASET (0x2A, columns offset by 6), PASET (0x2B, rows), RAMWR (0x2C). Window start is even,
//     end is odd. Window extends to the bottom of the screen: a subsequent band directly below with the same columns
//     needs no window commands;
//   * CS (GPIO12) — manual: held low for the duration of each transfer.
// Band queue: each band has its own DMA buffer. Sent from the DMA channel TOTAL_EOF ISR: as soon as one band finishes,
// the next starts immediately. Waiting for a free buffer blocks on a semaphore (core sleeps instead of busy-waiting,
// which cost 2–4 ms/frame in AmoledBoard).
#include "oriole_internal.h"

#include <driver/gpio.h>
#include <driver/spi_master.h>
#include <esp_intr_alloc.h>
#include <hal/dma_types.h>
#include <hal/gdma_ll.h>
#include <hal/spi_ll.h>
#include <soc/gdma_channel.h>

#define X_OFFSET 6          // panel column offset
#define MAX_PX (ORIOLE_ROWS * ORIOLE_W)
#define MAX_BUFS 4

static spi_device_handle_t dev_init, dev_fast;
static DRAM_ATTR uint32_t clock_init, clock_fast;  // GPSPI2.clock register values: 40 MHz (panel spec) and fast pixel bus

struct Shape {  // SPI registers for one transfer kind, as configured by the driver
  uint32_t ctrl, user, user1, user2, misc;
};
enum { SHAPE_CMD4, SHAPE_CMD0, SHAPE_PX };
static DRAM_ATTR Shape shapes[3];
static DRAM_ATTR dma_descriptor_t desc[(MAX_PX * 2 + 4091) / 4092];
static int dma_ch = -1;
static intr_handle_t dma_intr;

struct Job {
  const uint16_t *buf;
  int bytes;
  bool win;
  uint32_t caset, paset;  // 4 window data bytes, formatted for W0 register
  uint16_t y;
};
static uint16_t *bufs[MAX_BUFS];
static int nbufs, next_buf;
static DRAM_ATTR Job jobs[MAX_BUFS];
static DRAM_ATTR volatile int q_head, q_count, fly = -1;
static DRAM_ATTR uint32_t fly_t;
static DRAM_ATTR SemaphoreHandle_t free_sem;
static portMUX_TYPE q_mux = portMUX_INITIALIZER_UNLOCKED;
static int last_x = -1, last_w, last_y;  // previous band's window

// ---------- Custom transfers (IRAM) ----------
static inline void IRAM_ATTR cs_low() {
  REG_WRITE(GPIO_OUT_W1TC_REG, 1u << ORIOLE_PIN_CS);
}
static inline void IRAM_ATTR cs_high() {
  REG_WRITE(GPIO_OUT_W1TS_REG, 1u << ORIOLE_PIN_CS);
}

static void IRAM_ATTR set_shape(int kind, uint32_t addr) {
  spi_dev_t *hw = &GPSPI2;
  const Shape &s = shapes[kind];
  spi_ll_clear_int_stat(hw);
  hw->ctrl.val = s.ctrl, hw->user.val = s.user, hw->user1.val = s.user1, hw->user2.val = s.user2;
  hw->misc.val = s.misc;
  hw->addr = addr << 8;  // 24-bit address is left-aligned in the register
}

static inline void IRAM_ATTR go() {
  cs_low();
  spi_ll_apply_config(&GPSPI2);
  spi_ll_user_start(&GPSPI2);
}

static inline void IRAM_ATTR finish() {
  while (!spi_ll_usr_is_done(&GPSPI2)) {
  }
  cs_high();
}

// Command with 0..4 data bytes (from W0 register, no DMA) — ~1 us, busy-wait in place
static void IRAM_ATTR own_cmd(uint8_t cmd, uint32_t data, int n) {
  spi_dev_t *hw = &GPSPI2;
  set_shape(n ? SHAPE_CMD4 : SHAPE_CMD0, (uint32_t)cmd << 8);
  spi_ll_dma_tx_enable(hw, 0);
  if (n) {
    hw->data_buf[0] = data;
    spi_ll_set_mosi_bitlen(hw, n * 8);
  }
  go();
  finish();
}

// Control command at CO5300 spec clock (40 MHz) with CS-high guard time (bus must be idle)
static void own_cmd_slow(uint8_t cmd, uint32_t data, int n) {
  if (clock_init) GPSPI2.clock.val = clock_init;
  own_cmd(cmd, data, n);
  esp_rom_delay_us(15);
  if (clock_fast) GPSPI2.clock.val = clock_fast, spi_ll_apply_config(&GPSPI2);
}

static void IRAM_ATTR own_px(const uint16_t *buf, int bytes) {  // pixels via DMA, fire-and-forget
  spi_dev_t *hw = &GPSPI2;
  const uint8_t *p = (const uint8_t *)buf;
  int n = 0;
  for (int left = bytes; left > 0; n++) {
    const int len = left > 4092 ? 4092 : left;
    desc[n].dw0.size = len;
    desc[n].dw0.length = len;
    desc[n].dw0.suc_eof = 0;
    desc[n].dw0.owner = DMA_DESCRIPTOR_BUFFER_OWNER_DMA;
    desc[n].buffer = (void *)p;
    desc[n].next = &desc[n + 1];
    p += len, left -= len;
  }
  desc[n - 1].dw0.suc_eof = 1;
  desc[n - 1].next = nullptr;
  set_shape(SHAPE_PX, 0x003C00);  // Memory Write Continue
  spi_ll_set_mosi_bitlen(hw, bytes * 8);
  gdma_ll_tx_reset_channel(&GDMA, dma_ch);
  spi_ll_dma_tx_fifo_reset(hw);
  spi_ll_outfifo_empty_clr(hw);
  spi_ll_dma_tx_enable(hw, 1);
  gdma_ll_tx_clear_interrupt_status(&GDMA, dma_ch, GDMA_LL_EVENT_TX_TOTAL_EOF);
  gdma_ll_tx_set_desc_addr(&GDMA, dma_ch, (uint32_t)desc);
  gdma_ll_tx_start(&GDMA, dma_ch);
  // Start SPI only once DMA has filled the FIFO: started on an empty one, it shifts out garbage (a glitch strip)
  for (int i = 0; i < 2000 && !GDMA.channel[dma_ch].out.outfifo_status.outfifo_full_l1; i++) {  // ~20 turns
  }
  go();
}

static void IRAM_ATTR kick() {  // under q_mux: bus is idle — launch next queued band
  if (fly >= 0 || !q_count) return;
  const int i = q_head;
  const Job &j = jobs[i];
  if (j.win) own_cmd(0x2A, j.caset, 4), own_cmd(0x2B, j.paset, 4), own_cmd(0x2C, 0, 0);
  fly = i;
  fly_t = oriole_trace_on ? trace_now() : 0;
  q_head = (i + 1) % nbufs, q_count--;
  own_px(j.buf, j.bytes);
}

static void IRAM_ATTR dma_isr(void *) {
  const uint32_t st = gdma_ll_tx_get_interrupt_status(&GDMA, dma_ch, false);
  gdma_ll_tx_clear_interrupt_status(&GDMA, dma_ch, st);
  if (!(st & GDMA_LL_EVENT_TX_TOTAL_EOF)) return;
  bool freed = false;
  portENTER_CRITICAL_ISR(&q_mux);
  if (fly >= 0) {
    finish();  // DMA done feeding SPI — wait for final bytes (~2 us) and raise CS
    if (fly_t) trace_span(TR_DMA, fly_t, jobs[fly].y);
    fly = -1, freed = true;
    kick();
  }
  portEXIT_CRITICAL_ISR(&q_mux);
  if (!freed) return;
  BaseType_t woken = pdFALSE;
  xSemaphoreGiveFromISR(free_sem, &woken);  // outside critical section
  if (woken) portYIELD_FROM_ISR();
}

// ---------- Queue watchdog ----------
// While Wi-Fi is active, DMA occasionally fails to feed bytes in time: SPI finishes clocking its bits and stops
// (usr = 0), while DMA still has data queued — TOTAL_EOF never fires and frames would hang forever (observed: sys
// showed dma busy, spi2 usr 0, fifo full). Independent of bus speed (same at 40 MHz) and DMA channel priority.
// AmoledBoard treats a band as done as soon as SPI finishes (blit_poll) — we do the same: if no buffer frees within
// 3 ms (a band takes 0.4 ms), SPI is idle, and TOTAL_EOF hasn't fired, reset the channel, launch the next band, and
// mark this band damaged (its rows may have shifted out garbage) to redraw on the next frame
static volatile uint32_t stalls;

static void take_free() {
  while (xSemaphoreTake(free_sem, pdMS_TO_TICKS(3)) != pdTRUE) {
    int y = -1;
    portENTER_CRITICAL(&q_mux);
    if (fly >= 0 && spi_ll_usr_is_done(&GPSPI2) &&
        !(gdma_ll_tx_get_interrupt_status(&GDMA, dma_ch, true) & GDMA_LL_EVENT_TX_TOTAL_EOF)) {
      gdma_ll_tx_stop(&GDMA, dma_ch);
      gdma_ll_tx_reset_channel(&GDMA, dma_ch);
      spi_ll_dma_tx_fifo_reset(&GPSPI2);
      gdma_ll_tx_clear_interrupt_status(&GDMA, dma_ch, 0xFF);
      cs_high();
      y = jobs[fly].y, fly = -1;
      kick();
    }
    portEXIT_CRITICAL(&q_mux);
    if (y < 0) continue;
    xSemaphoreGive(free_sem);
    oriole_damage(0, y, ORIOLE_W - 1, y + ORIOLE_ROWS - 1);
    if (++stalls == 1 || stalls % 100 == 0) LOG("display: DMA stalled %lu times (SPI ended first), queue restarted\n",
                                                (unsigned long)stalls);
  }
}

uint16_t *hd_buffer() {
  if (uxSemaphoreGetCount(free_sem) == 0) {
    const uint32_t t0 = trace_now();
    take_free();
    trace_span(TR_BLIT_WAIT, t0);
  } else {
    xSemaphoreTake(free_sem, 0);
  }
  return bufs[next_buf];
}

void hd_send(int x0, int y, int w, int rows) {
  const bool cont = x0 == last_x && w == last_w && y == last_y;
  const int x1 = x0 + X_OFFSET, x2 = x1 + w - 1, y2 = ORIOLE_H - 1;  // window extends to bottom of screen
  const uint8_t win[2][4] = {{(uint8_t)(x1 >> 8), (uint8_t)x1, (uint8_t)(x2 >> 8), (uint8_t)x2},
                             {(uint8_t)(y >> 8), (uint8_t)y, (uint8_t)(y2 >> 8), (uint8_t)y2}};
  last_x = x0, last_w = w, last_y = y + rows;
  Job j = {bufs[next_buf], w * rows * 2, !cont, 0, 0, (uint16_t)y};
  memcpy(&j.caset, win[0], 4);
  memcpy(&j.paset, win[1], 4);
  portENTER_CRITICAL(&q_mux);
  jobs[(q_head + q_count) % nbufs] = j;
  q_count++;
  kick();
  portEXIT_CRITICAL(&q_mux);
  next_buf = (next_buf + 1) % nbufs;
}

void hd_wait_idle() {
  for (int i = 0; i < nbufs; i++) take_free();
  for (int i = 0; i < nbufs; i++) xSemaphoreGive(free_sem);
  last_x = -1;  // first band of the next frame always sends window commands
}

static uint8_t cur_bright = 180;
static bool panel_on = true, panel_idle = false, te_enabled = false;

void hd_te_enable(bool on) {
  if (te_enabled == on) return;
  te_enabled = on;
  if (on) gpio_intr_enable((gpio_num_t)ORIOLE_PIN_TE);
  else gpio_intr_disable((gpio_num_t)ORIOLE_PIN_TE);
}

bool hd_panel_is_on() {
  return panel_on;
}

void hd_set_brightness(uint8_t level) {  // bus is idle (between frames)
  cur_bright = level;
  if (panel_on) own_cmd_slow(0x51, level, 1);
}

void hd_restore_brightness() {
  if (panel_on) own_cmd_slow(0x51, cur_bright, 1);
}

void hd_set_idle(bool on) {  // CO5300 Idle Mode: 0x39 (8 colors, lower refresh rate) / 0x38 (normal mode)
  if (panel_idle == on) return;
  panel_idle = on;
  if (panel_on) own_cmd_slow(on ? 0x39 : 0x38, 0, 0);
}

void hd_set_power(bool on) {  // false: 0x28 + 0x10 (Sleep-In); true: hardware RST + full 40 MHz init + 0x29
  if (panel_on == on) return;
  if (!on) {
    panel_on = false;
    hd_te_enable(false);
    if (panel_idle) own_cmd_slow(0x38, 0, 0), panel_idle = false;
    own_cmd_slow(0x28, 0, 0);  // Display Off
    own_cmd_slow(0x34, 0, 0);  // TE Off
    own_cmd_slow(0x10, 0, 0);  // Sleep In: powers down panel converters and oscillator
    vTaskDelay(pdMS_TO_TICKS(5));
  } else {
    // Hardware reset + full 40 MHz CO5300 init sequence (identical to hd_begin: recovers reliably even after hours off)
    gpio_set_level((gpio_num_t)ORIOLE_PIN_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level((gpio_num_t)ORIOLE_PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(60));
    own_cmd_slow(0x11, 0, 0);     // Sleep Out
    vTaskDelay(pdMS_TO_TICKS(120));
    own_cmd_slow(0xFE, 0x00, 1);
    own_cmd_slow(0xC4, 0x80, 1);  // SPI mode control
    own_cmd_slow(0x3A, 0x55, 1);  // 16 bits per pixel
    own_cmd_slow(0x53, 0x20, 1);  // brightness controlled by 0x51
    own_cmd_slow(0x63, 0xFF, 1);  // HBM brightness
    own_cmd_slow(0x36, 0x00, 1);  // MADCTL: no rotation, RGB
    own_cmd_slow(0x20, 0, 0);     // inversion off
    own_cmd_slow(panel_idle ? 0x39 : 0x38, 0, 0);
    own_cmd_slow(0x58, 0x00, 1);  // disable contrast enhancement
    own_cmd_slow(0x51, 0x00, 1);  // keep black until the fresh wake frame is in GRAM (no stale/noise flash)
    own_cmd_slow(0x35, 0x00, 1);  // TE On
    own_cmd_slow(0x29, 0, 0);     // Display On
    vTaskDelay(pdMS_TO_TICKS(10));
    last_x = -1;
    panel_on = true;
    hd_te_enable(true);
  }
}

int hd_buffers() {
  return nbufs;
}

void hd_regs(char *out, int n) {
  if (dma_ch < 0) return (void)snprintf(out, n, "no dma");
  snprintf(out, n, "gdma ch%d: peri %lu, int raw %02lx ena %02lx, fifo %08lx, link %08lx, state %08lx; spi2 usr %d",
           dma_ch, (unsigned long)GDMA.channel[dma_ch].out.peri_sel.sel,
           (unsigned long)GDMA.channel[dma_ch].out.int_raw.val, (unsigned long)GDMA.channel[dma_ch].out.int_ena.val,
           (unsigned long)GDMA.channel[dma_ch].out.outfifo_status.val, (unsigned long)GDMA.channel[dma_ch].out.link.val,
           (unsigned long)GDMA.channel[dma_ch].out.state.val, (int)GPSPI2.cmd.usr);
  snprintf(out + strlen(out), n - strlen(out), "; stalls %lu", (unsigned long)stalls);
}

void hd_state(int *f, int *queued, int *free_bufs) {
  *f = fly, *queued = q_count, *free_bufs = free_sem ? (int)uxSemaphoreGetCount(free_sem) : -1;
}

// ---------- TE signal ----------
static DRAM_ATTR volatile uint32_t te_rise, te_period, te_count, te_blank = 616;
static DRAM_ATTR volatile TaskHandle_t te_waiter;
static portMUX_TYPE te_mux = portMUX_INITIALIZER_UNLOCKED;  // TE count and timestamp read as a pair (hd_te_snapshot)

static void IRAM_ATTR te_isr(void *) {
  const uint32_t now = (uint32_t)esp_timer_get_time();
  if ((REG_READ(GPIO_IN_REG) >> ORIOLE_PIN_TE) & 1) {  // start of blanking interval between scans
    if (oriole_trace_on) oriole_trace_put(TR_TE, now, 0, 0);
    portENTER_CRITICAL_ISR(&te_mux);
    // Period is only measured between adjacent pulses: after sleep or panel pause, the gap would span the whole sleep
    // and stretch the scan estimate (making behind-the-scan wait for seconds)
    if (te_rise && now - te_rise < 25000) te_period = now - te_rise;
    te_rise = now;
    te_count++;
    portEXIT_CRITICAL_ISR(&te_mux);
    TaskHandle_t w = te_waiter;
    if (w) {
      BaseType_t woken = pdFALSE;
      vTaskNotifyGiveFromISR(w, &woken);
      if (woken) portYIELD_FROM_ISR();
    }
  } else {  // start of active row scan
    if (now - te_rise < 2000) te_blank = now - te_rise;
    if (oriole_trace_on) oriole_trace_put(TR_SCAN, now, 0, 0);
  }
}

// Waiter is registered before checking the counter so a pulse arriving between check and sleep is not missed
bool hd_wait_te(uint32_t count, uint32_t timeout_ms) {
  te_waiter = xTaskGetCurrentTaskHandle();
  ulTaskNotifyTake(pdTRUE, 0);  // stale notifications don't count — rely on the counter
  bool ok = true;
  while (ok && (int32_t)(te_count - count) < 0) ok = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(timeout_ms)) > 0;
  te_waiter = nullptr;
  return ok;
}

void hd_te_snapshot(uint32_t *count, uint32_t *rise) {
  portENTER_CRITICAL(&te_mux);
  *count = te_count, *rise = te_rise;
  portEXIT_CRITICAL(&te_mux);
}

uint32_t hd_te_count() {
  return te_count;
}
uint32_t hd_te_period() {
  return (uint32_t)esp_timer_get_time() - te_rise < 100000 ? te_period : 0;
}
uint32_t hd_te_rise() {
  return te_rise;
}
uint32_t hd_te_blank() {
  return te_blank;
}

// ---------- Startup ----------
static void IRAM_ATTR cb_cs_low(spi_transaction_t *) {
  cs_low();
}
static void IRAM_ATTR cb_cs_high(spi_transaction_t *) {
  cs_high();
}

static spi_device_handle_t add_dev(uint32_t hz) {
  spi_device_interface_config_t c = {};
  c.command_bits = 8;
  c.address_bits = 24;
  c.mode = 0;
  c.clock_source = SPI_CLK_SRC_DEFAULT;
  c.clock_speed_hz = hz;
  c.spics_io_num = -1;  // CS driven manually
  c.flags = SPI_DEVICE_HALFDUPLEX;
  c.queue_size = 1;
  c.pre_cb = cb_cs_low;
  c.post_cb = cb_cs_high;
  spi_device_handle_t h = nullptr;
  spi_bus_add_device(SPI2_HOST, &c, &h);
  return h;
}

// Transfer via ESP-IDF driver (startup only); shape >= 0 snapshots its registers
static void idf_tx(spi_device_handle_t d, uint8_t cmd, const void *data, int bytes, bool quad, int shape = -1) {
  spi_transaction_t t = {};
  t.cmd = quad ? 0x32 : 0x02;
  t.addr = quad ? 0x003C00 : (uint32_t)cmd << 8;
  t.flags = quad ? SPI_TRANS_MODE_QIO : 0;
  if (bytes && bytes <= 4 && !quad) {
    t.flags |= SPI_TRANS_USE_TXDATA;
    memcpy(t.tx_data, data, bytes);
  } else {
    t.tx_buffer = bytes ? data : nullptr;  // must be nullptr when bytes == 0, else the driver rejects it (assert)
  }
  t.length = bytes * 8;
  spi_device_polling_start(d, &t, portMAX_DELAY);
  if (d == dev_init) clock_init = GPSPI2.clock.val;
  else if (d == dev_fast) clock_fast = GPSPI2.clock.val;
  if (shape >= 0) {
    spi_dev_t *hw = &GPSPI2;
    shapes[shape] = {hw->ctrl.val, hw->user.val, hw->user1.val, hw->user2.val, hw->misc.val};
  }
  spi_device_polling_end(d, portMAX_DELAY);
}

static void panel_cmd(uint8_t cmd, int data = -1) {
  const uint8_t d = data;
  idf_tx(dev_init, cmd, &d, data >= 0 ? 1 : 0, false);
}

bool hd_begin(uint32_t hz, int buffers, uint8_t brightness) {
  // A crash during sleep leaves the touch and IMU pins configured for level wakeup with interrupts enabled — this
  // survives reboot, causing an interrupt storm as soon as the ISR service is installed here, triggering a second
  // consecutive crash and safe mode with a black screen (oriole_power.cpp). Clear them first
  for (int p : {ORIOLE_PIN_TP_INT, ORIOLE_PIN_IMU_INT1, ORIOLE_PIN_BOOT})
    gpio_wakeup_disable((gpio_num_t)p), gpio_intr_disable((gpio_num_t)p);
  gpio_set_direction((gpio_num_t)ORIOLE_PIN_CS, GPIO_MODE_OUTPUT);
  gpio_set_level((gpio_num_t)ORIOLE_PIN_CS, 1);
  gpio_set_direction((gpio_num_t)ORIOLE_PIN_RST, GPIO_MODE_OUTPUT);

  spi_bus_config_t bus = {};
  bus.mosi_io_num = ORIOLE_PIN_SD0;
  bus.miso_io_num = ORIOLE_PIN_SD1;
  bus.quadwp_io_num = ORIOLE_PIN_SD2;
  bus.quadhd_io_num = ORIOLE_PIN_SD3;
  bus.sclk_io_num = ORIOLE_PIN_SCLK;
  bus.data4_io_num = bus.data5_io_num = bus.data6_io_num = bus.data7_io_num = -1;
  bus.max_transfer_sz = MAX_PX * 2;
  bus.flags = SPICOMMON_BUSFLAG_MASTER | SPICOMMON_BUSFLAG_GPIO_PINS | SPICOMMON_BUSFLAG_QUAD;
  hc_stage(1);
  if (spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK) {
    LOG("display: SPI bus init failed\n");
    return false;
  }
  dev_init = add_dev(40000000);  // panel init at spec clock
  dev_fast = add_dev(hz);
  if (!dev_init || !dev_fast) return false;

  hc_stage(2);
  // Reset and init (Waveshare sequence)
  gpio_set_level((gpio_num_t)ORIOLE_PIN_RST, 1);
  delay(10);
  gpio_set_level((gpio_num_t)ORIOLE_PIN_RST, 0);
  delay(120);
  gpio_set_level((gpio_num_t)ORIOLE_PIN_RST, 1);
  delay(120);
  panel_cmd(0x11);  // Sleep Out
  delay(120);
  panel_cmd(0xFE, 0x00);
  panel_cmd(0xC4, 0x80);  // SPI mode control
  panel_cmd(0x3A, 0x55);  // 16 bits per pixel
  panel_cmd(0x53, 0x20);  // brightness controlled by 0x51
  panel_cmd(0x63, 0xFF);  // HBM brightness
  panel_cmd(0x36, 0x00);  // MADCTL: no rotation, RGB
  panel_cmd(0x20);        // inversion off
  panel_cmd(0x38);        // Idle Mode Off (60 Hz normal mode)

  // Buffers and first pixel transfer via driver — clears screen to black and captures transfer shape registers
  nbufs = constrain(buffers, 2, MAX_BUFS);
  for (int i = 0; i < nbufs; i++) {
    bufs[i] = (uint16_t *)heap_caps_aligned_alloc(16, MAX_PX * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!bufs[i]) {
      LOG("display: no DMA memory\n");
      return false;
    }
    memset(bufs[i], 0, MAX_PX * 2);
  }
  const uint8_t caset[4] = {0, X_OFFSET, (uint8_t)((X_OFFSET + ORIOLE_W - 1) >> 8), (uint8_t)(X_OFFSET + ORIOLE_W - 1)};
  const uint8_t paset[4] = {0, 0, (uint8_t)((ORIOLE_H - 1) >> 8), (uint8_t)(ORIOLE_H - 1)};
  idf_tx(dev_fast, 0x2A, caset, 4, false, SHAPE_CMD4);
  idf_tx(dev_fast, 0x2B, paset, 4, false);
  idf_tx(dev_fast, 0x2C, nullptr, 0, false, SHAPE_CMD0);
  for (int y = 0; y < ORIOLE_H; y += ORIOLE_ROWS)
    idf_tx(dev_fast, 0, bufs[0], min(ORIOLE_ROWS, ORIOLE_H - y) * ORIOLE_W * 2, true, SHAPE_PX);

  hc_stage(3);
  // Find the GDMA channel attached to SPI2 by the driver and install our TOTAL_EOF ISR
  for (int ch = 0; ch < SOC_GDMA_PAIRS_PER_GROUP; ch++)
    if (GDMA.channel[ch].out.peri_sel.sel == SOC_GDMA_TRIG_PERIPH_SPI2) dma_ch = ch;
  if (dma_ch < 0 || esp_intr_alloc(ETS_DMA_OUT_CH0_INTR_SOURCE + dma_ch, ESP_INTR_FLAG_IRAM, dma_isr, nullptr,
                                   &dma_intr) != ESP_OK) {
    LOG("display: no DMA interrupt\n");
    return false;
  }
  gdma_ll_tx_enable_interrupt(&GDMA, dma_ch, GDMA_LL_EVENT_TX_TOTAL_EOF, true);
  free_sem = xSemaphoreCreateCounting(nbufs, nbufs);
  spi_device_acquire_bus(dev_fast, portMAX_DELAY);  // own the bus permanently: driver won't touch it again

  cur_bright = brightness, panel_on = true, panel_idle = false;
  own_cmd_slow(0x29, 0, 0);           // Display On — already black
  own_cmd_slow(0x51, brightness, 1);  // brightness
  own_cmd_slow(0x58, 0x00, 1);        // disable contrast enhancement
  own_cmd_slow(0x35, 0x00, 1);        // TE: line goes high during blanking between scans

  gpio_config_t te = {};
  te.pin_bit_mask = 1ull << ORIOLE_PIN_TE;
  te.mode = GPIO_MODE_INPUT;
  te.intr_type = GPIO_INTR_ANYEDGE;
  gpio_config(&te);
  gpio_install_isr_service(ESP_INTR_FLAG_IRAM);  // harmless if already installed
  gpio_isr_handler_add((gpio_num_t)ORIOLE_PIN_TE, te_isr, nullptr);
  te_enabled = true;
  LOG("display: CO5300 ok, bus %lu MHz, %d DMA buffers, DMA channel %d\n", (unsigned long)(hz / 1000000), nbufs,
      dma_ch);
  return true;
}
