// Custom CST9217 touch driver (I2C 0x5A) for Oriole.
//
// While a finger is on the screen, the chip pulls INT (GPIO11) low ~60 times/s to signal a new report. The ISR records
// the timestamp and wakes the reader task (core 0). Report read: write 0xD0 0x00, read 15 bytes, ack with 0xD0 0x00 0xAB.
//   byte 6 — 0xAB (valid report); byte 5 & 0x7F — finger count;
//   finger: [id << 4 | state (6 = down)] [x >> 4] [y >> 4] [x & 15 << 4 | y & 15];
//   axes are mirrored: x = 466 - x, y = 466 - y.
// When the finger is lifted, a zero-finger report arrives — release immediately (also after 60 ms with no reports).
//
// The AXP2101 PMU (0x34) shares the same bus: it reads the PWR button rather than the ESP32. The same task polls its
// interrupt flags every 100 ms (reg 0x49: bit 3 = short press on release; bit 2 = long press, ~1.5 s while held) and
// clears them by writing the same bits back. The i2c_master driver shares one bus across both chips and arbitrates them.
// Every 2 s — battery: present (0x00, bit 3), USB (0x00 bit 5 and 0x01 bit 3 = 0), charging (0x01, bits 6..5 = 1),
// percentage (0xA4 — chip fuel gauge, enabled by bit 3 in 0x18), voltage (0x34/0x35, mV — ADC enabled by bit 0 in 0x30).
#include "oriole_internal.h"

#include <driver/gpio.h>
#include <driver/i2c_master.h>

static i2c_master_bus_handle_t bus;
static i2c_master_dev_handle_t dev, pmu;
static SemaphoreHandle_t bus_mx;  // touch task holds the bus during transfers; sleep holds it while asleep

void ht_bus_lock() {
  if (bus_mx) xSemaphoreTake(bus_mx, portMAX_DELAY);
}
void ht_bus_unlock() {
  if (bus_mx) xSemaphoreGive(bus_mx);
}
static volatile uint8_t pwr_ev;  // ORIOLE_PWR_* since the last oriole_pwr_event()
static volatile bool touch_idle;
static uint32_t pmu_at, batt_at;
static OrioleBattery batt;
static portMUX_TYPE batt_mux = portMUX_INITIALIZER_UNLOCKED;

static uint8_t pmu_reg(uint8_t r) {
  uint8_t v = 0;
  i2c_master_transmit_receive(pmu, &r, 1, &v, 1, 20);
  return v;
}

static void pmu_set_bits(uint8_t r, uint8_t bits) {
  const uint8_t w[2] = {r, (uint8_t)(pmu_reg(r) | bits)};
  i2c_master_transmit(pmu, w, 2, 20);
}

static void battery_poll() {
  const uint32_t period = touch_idle ? 15000u : 2000u;
  if (!pmu || (batt.ok && millis() - batt_at < period)) return;
  batt_at = millis();
  const uint8_t s1 = pmu_reg(0x00), s2 = pmu_reg(0x01);
  OrioleBattery b;
  b.ok = true, b.present = s1 & 0x08, b.usb = (s1 & 0x20) && !(s2 & 0x08), b.charging = (s2 >> 5) == 1;
  b.percent = b.present ? (int8_t)min(100, (int)pmu_reg(0xA4)) : -1;
  b.mv = b.present ? (uint16_t)((pmu_reg(0x34) & 0x1F) << 8 | pmu_reg(0x35)) : 0;
  portENTER_CRITICAL(&batt_mux);
  batt = b;
  portEXIT_CRITICAL(&batt_mux);
}

OrioleBattery oriole_battery() {
  portENTER_CRITICAL(&batt_mux);
  const OrioleBattery b = batt;
  portEXIT_CRITICAL(&batt_mux);
  return b;
}
static TaskHandle_t task;
static DRAM_ATTR volatile uint32_t irq_us;

#define HIST 8
static OrioleTouchSample hist[HIST];
static int hist_n, hist_head;
static portMUX_TYPE hist_mux = portMUX_INITIALIZER_UNLOCKED;

int oriole_touch_samples(OrioleTouchSample *out, int max) {
  portENTER_CRITICAL(&hist_mux);
  const int n = min(max, hist_n);
  for (int i = 0; i < n; i++) out[i] = hist[(hist_head - i + HIST) % HIST];
  portEXIT_CRITICAL(&hist_mux);
  return n;
}

static void IRAM_ATTR tp_isr(void *) {
  irq_us = (uint32_t)esp_timer_get_time();
  if (oriole_trace_on) oriole_trace_put(TR_TOUCH, irq_us, 0, 0);
  BaseType_t woken = pdFALSE;
  if (task) vTaskNotifyGiveFromISR(task, &woken);
  hp_wake_from_isr();
  if (woken) portYIELD_FROM_ISR();
}

// For logging: touch-down/release coordinates and report count
static int16_t down_x, down_y, last_x, last_y;
static uint16_t reports;

// CST9217 hardware palm-cover detection (byte 4 bit 7 = 0x80): suppresses touch and fires oriole_palm_event() once
static volatile bool palm_down, palm_ev;
static volatile uint32_t palm_cool_until;

bool oriole_palm_event() {
  return __atomic_exchange_n(&palm_ev, false, __ATOMIC_RELAXED);
}

bool oriole_palm_active() {
  return palm_down || (palm_cool_until && (int32_t)(millis() - palm_cool_until) < 0);
}

static void release(const char *why) {
  portENTER_CRITICAL(&hist_mux);
  hist_n = 0;
  portEXIT_CRITICAL(&hist_mux);
  if (reports) LOG("touch up %d,%d: moved %+d,%+d, %u reports (%s)\n", last_x, last_y, last_x - down_x, last_y - down_y,
                   reports, why);
  reports = 0;
}

// PWR button: PMU interrupt flags polled every 100 ms (250 ms when idle)
static void pmu_poll() {
  const uint32_t period = touch_idle ? 250u : 100u;
  if (!pmu || millis() - pmu_at < period) return;
  pmu_at = millis();
  uint8_t reg = 0x49, st = 0;
  if (i2c_master_transmit_receive(pmu, &reg, 1, &st, 1, 20) != ESP_OK || !(st &= 0x0C)) return;
  const uint8_t clr[2] = {0x49, st};
  i2c_master_transmit(pmu, clr, 2, 20);
  const uint8_t ev = (st & 0x08 ? ORIOLE_PWR_CLICK : 0) | (st & 0x04 ? ORIOLE_PWR_LONG : 0);
  __atomic_fetch_or(&pwr_ev, ev, __ATOMIC_RELAXED);
  oriole_wake_notify();
  LOG("pwr:%s%s\n", ev & ORIOLE_PWR_CLICK ? " click" : "", ev & ORIOLE_PWR_LONG ? " long" : "");
}

uint8_t oriole_pwr_event() {
  return __atomic_exchange_n(&pwr_ev, 0, __ATOMIC_RELAXED);
}

static void touch_task(void *) {
  for (;;) {
    ht_bus_lock();
    pmu_poll();
    battery_poll();
    ht_bus_unlock();
    const uint32_t wait_ms = (hist_n || palm_down) ? 60u : touch_idle ? 250u : 100u;
    if (!ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait_ms))) {  // 60 ms with no reports — finger/palm lifted
      if (hist_n) release("timeout");
      if (palm_down) palm_down = false, palm_cool_until = millis() + 200;
      continue;
    }
    const uint32_t t = irq_us;
    static const uint8_t cmd[2] = {0xD0, 0x00}, ack[3] = {0xD0, 0x00, 0xAB};
    uint8_t b[15] = {};
    ht_bus_lock();
    const bool ok = i2c_master_transmit_receive(dev, cmd, 2, b, sizeof(b), 20) == ESP_OK;
    if (ok) i2c_master_transmit(dev, ack, 3, 20);
    ht_bus_unlock();
    if (!ok) continue;
    if (b[6] != 0xAB) continue;
    const bool palm = (b[4] & 0x80) != 0;
    const int n = b[5] & 0x7F;
    const bool active = n > 0 && (b[0] & 0x0F) == 6;
    if (palm) {
      if (!palm_down) {
        palm_down = true;
        __atomic_store_n(&palm_ev, true, __ATOMIC_RELAXED);
        LOG("touch: palm cover\n");
      }
      palm_cool_until = millis() + 250;
      if (hist_n) release("palm");
      continue;
    }
    if (palm_down || (palm_cool_until && (int32_t)(millis() - palm_cool_until) < 0)) {
      if (!active) palm_down = false;
      else palm_cool_until = millis() + 200;  // trailing contact while lifting palm: keep suppressing
      continue;
    }
    palm_cool_until = 0;
    if (!active) {
      release("lift");
      continue;
    }
    const int x = ORIOLE_W - ((b[1] << 4) | (b[3] >> 4)), y = ORIOLE_H - ((b[2] << 4) | (b[3] & 0x0F));
    const OrioleTouchSample s = {(int16_t)constrain(x, 0, ORIOLE_W - 1), (int16_t)constrain(y, 0, ORIOLE_H - 1), t};
    portENTER_CRITICAL(&hist_mux);
    hist_head = (hist_head + 1) % HIST;
    hist[hist_head] = s;
    if (hist_n < HIST) hist_n++;
    portEXIT_CRITICAL(&hist_mux);
    trace_mark(TR_TOUCH_READ, s.x, s.y);
    if (!reports++) down_x = s.x, down_y = s.y, LOG("touch down %d,%d\n", s.x, s.y);
    last_x = s.x, last_y = s.y;
  }
}

void ht_kick() {  // read a report now (its interrupt may have been missed: oriole_power.cpp turns it off in sleep)
  if (task) xTaskNotifyGive(task);
}

void ht_set_idle(bool idle) {
  touch_idle = idle;
  if (!idle && task) xTaskNotifyGive(task);
}

i2c_master_dev_t *ht_i2c_device(uint8_t addr) {
  if (!bus || i2c_master_probe(bus, addr, 50) != ESP_OK) return nullptr;
  i2c_device_config_t dc = {};
  dc.dev_addr_length = I2C_ADDR_BIT_LEN_7, dc.device_address = addr, dc.scl_speed_hz = 400000;
  i2c_master_dev_handle_t h = nullptr;
  return i2c_master_bus_add_device(bus, &dc, &h) == ESP_OK ? h : nullptr;
}

OrioleI2c oriole_i2c(uint8_t addr) {
  return ht_i2c_device(addr);
}

bool oriole_i2c_write(OrioleI2c d, uint8_t reg, uint8_t val) {
  const uint8_t w[2] = {reg, val};
  if (!d) return false;
  ht_bus_lock();
  const bool ok = i2c_master_transmit(d, w, 2, 20) == ESP_OK;
  ht_bus_unlock();
  return ok;
}

bool oriole_i2c_read(OrioleI2c d, uint8_t reg, uint8_t *buf, int n) {
  if (!d) return false;
  ht_bus_lock();
  const bool ok = i2c_master_transmit_receive(d, &reg, 1, buf, n, 20) == ESP_OK;
  ht_bus_unlock();
  return ok;
}

bool ht_begin() {
  bus_mx = xSemaphoreCreateMutex();
  i2c_master_bus_config_t bc = {};
  bc.i2c_port = I2C_NUM_0;
  bc.sda_io_num = (gpio_num_t)ORIOLE_PIN_SDA;
  bc.scl_io_num = (gpio_num_t)ORIOLE_PIN_SCL;
  bc.clk_source = I2C_CLK_SRC_DEFAULT;
  bc.glitch_ignore_cnt = 7;
  bc.flags.enable_internal_pullup = 1;
  if (i2c_new_master_bus(&bc, &bus) != ESP_OK) return false;
  i2c_device_config_t dc = {};
  dc.dev_addr_length = I2C_ADDR_BIT_LEN_7;
  dc.device_address = 0x5A;
  dc.scl_speed_hz = 400000;
  if (i2c_master_bus_add_device(bus, &dc, &dev) != ESP_OK) return false;

  gpio_set_direction((gpio_num_t)ORIOLE_PIN_TP_RST, GPIO_MODE_OUTPUT);  // reset: low for 10 ms
  gpio_set_level((gpio_num_t)ORIOLE_PIN_TP_RST, 0);
  delay(10);
  gpio_set_level((gpio_num_t)ORIOLE_PIN_TP_RST, 1);
  delay(50);
  const bool found = i2c_master_probe(bus, 0x5A, 50) == ESP_OK;
  // PMU: enable PWR short/long press interrupts (reg 0x41, bits 3 and 2) and clear stale flags
  dc.device_address = 0x34;
  if (i2c_master_probe(bus, 0x34, 50) == ESP_OK && i2c_master_bus_add_device(bus, &dc, &pmu) == ESP_OK) {
    uint8_t reg = 0x41, en = 0;
    i2c_master_transmit_receive(pmu, &reg, 1, &en, 1, 20);
    const uint8_t w[2] = {0x41, (uint8_t)(en | 0x0C)}, c[2] = {0x49, 0x0F};
    i2c_master_transmit(pmu, w, 2, 20);
    i2c_master_transmit(pmu, c, 2, 20);
    pmu_set_bits(0x30, 0x01), pmu_set_bits(0x68, 0x01), pmu_set_bits(0x18, 0x08);  // battery ADC, detection, fuel gauge
  } else {
    pmu = nullptr;
  }
  oriole_command("battery", [](const char *) {
    const OrioleBattery b = oriole_battery();
    LOG("battery: %s, %d%%, %u mV, usb %s, %s\n", b.present ? "present" : "none", b.percent, b.mv, b.usb ? "yes" : "no",
        b.charging ? "charging" : "not charging");
  });
  oriole_command("pwr", [](const char *a) {  // pwr / pwr long — same as pressing the PWR button
    __atomic_fetch_or(&pwr_ev, strstr(a, "long") ? ORIOLE_PWR_LONG : ORIOLE_PWR_CLICK, __ATOMIC_RELAXED);
    oriole_wake_notify();
  });
  oriole_command("palm", [](const char *) {
    palm_cool_until = millis() + 250;
    __atomic_store_n(&palm_ev, true, __ATOMIC_RELAXED);
  });

  xTaskCreatePinnedToCore(touch_task, "oriole_touch", 3072, nullptr, 12, &task, 0);
  gpio_config_t io = {};
  io.pin_bit_mask = 1ull << ORIOLE_PIN_TP_INT;
  io.mode = GPIO_MODE_INPUT;
  io.pull_up_en = GPIO_PULLUP_ENABLE;
  io.intr_type = GPIO_INTR_NEGEDGE;
  gpio_config(&io);
  gpio_install_isr_service(ESP_INTR_FLAG_IRAM);
  gpio_isr_handler_add((gpio_num_t)ORIOLE_PIN_TP_INT, tp_isr, nullptr);
  LOG("touch: CST9217 %s, PWR button (AXP2101) %s\n", found ? "ok" : "NOT FOUND", pmu ? "ok" : "NOT FOUND");
  return found;
}
