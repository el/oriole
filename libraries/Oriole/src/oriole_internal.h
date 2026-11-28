// Внутреннее устройство Oriole: то, чем файлы библиотеки пользуются друг у друга. Скетчу не нужно.
#pragma once

#include "Oriole.h"

// Пины платы (схема Waveshare ESP32-S3-Touch-AMOLED-1.75C)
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
#define ORIOLE_PIN_IMU_INT1 21  // QMI8658 INT1 (сеть QMI_INT1 на схеме; INT2 не подведён)
// Звук: I2S к кодеку ES8311 (динамик) и усилитель динамика
#define ORIOLE_PIN_MCLK 16
#define ORIOLE_PIN_BCLK 9
#define ORIOLE_PIN_LRCK 45
#define ORIOLE_PIN_DOUT 8
#define ORIOLE_PIN_DIN 10  // ES7210 SDOUT1: the microphones
#define ORIOLE_PIN_PA 46

// ---------- Дисплей (oriole_display.cpp) ----------
bool hd_begin(uint32_t hz, int buffers, uint8_t brightness);
uint16_t *hd_buffer();                       // свободный DMA-буфер (ждёт, если все в очереди)
void hd_send(int x0, int y, int w, int rows);  // буфер, выданный hd_buffer, — в очередь (не ждёт)
void hd_wait_idle();                         // всё ушло на дисплей
bool hd_wait_te(uint32_t count, uint32_t timeout_ms);  // ждать, пока счётчик TE дойдёт до count (дошёл — сразу)
void hd_te_snapshot(uint32_t *count, uint32_t *rise);   // номер последнего TE и его время — согласованной парой
uint32_t hd_te_count();
uint32_t hd_te_period();
uint32_t hd_te_rise();
uint32_t hd_te_blank();                    // пауза TE: с её концом начинается проход по строкам
void hd_set_brightness(uint8_t level);       // между кадрами (зовёт движок)
void hd_restore_brightness();                // вернуть последнюю яркость (после пробуждения из 0x10)
void hd_set_power(bool on);                  // панель видна (0x11+0x29) / в сне (0x28+0x10) — между кадрами
void hd_set_idle(bool on);                   // CO5300 Idle Mode (0x39 / 0x38) — для Always On
void hd_te_enable(bool on);                  // вкл/выкл прерывание TE (в простое не дёргаем 120 IRQ/с)
bool hd_panel_is_on();                       // физически панель не в Sleep-In (TE идёт)
int hd_buffers();
void hd_state(int *fly, int *queued, int *free_bufs);  // очередь вывода — для sys (кто чего ждёт)
void hd_regs(char *out, int n);  // регистры канала DMA и SPI2 — для sys (разбор зависаний)

// Шина I2C тача (oriole_touch.cpp): ещё одно устройство на ней (400 кГц), nullptr — не ответило или шины нет
struct i2c_master_dev_t;
i2c_master_dev_t *ht_i2c_device(uint8_t addr);
// Шина занята: задача тача держит её на время своих обменов, сон — на время сна (не уснуть посреди обмена)
void ht_bus_lock();
void ht_bus_unlock();
void ht_kick();  // прочитать отчёт тача сейчас (его прерывание могло быть выключено — сон)
void ht_set_idle(bool idle);  // в простое реже опрашивать PMU/батарею

// ---------- Сон (oriole_power.cpp) ----------
void hp_set_frame_task(TaskHandle_t h);  // задача кадров: будить уведомлением из awake-idle
void hp_kick_awake();                    // разбудить цикл sleep_awake (например, для shot) без выхода из сна
void IRAM_ATTR hp_wake_from_isr();       // разбудить sleep_awake из прерывания (тач, IMU, BOOT)
void hp_frame_end();  // движок, когда кадр уже на экране: уснуть, если просили; «притворяясь» — ждать пробуждения
void hf_service_idle();  // из sleep_awake: отдать отложенный shot, пока экран спит
void hu_swallow_touch();  // касание, которое разбудило: не нажатие, пока палец не отпустят (oriole_ui.cpp)
void hf_swallow_boot();   // нажатие BOOT, которое разбудило: не нажатие (oriole_frame.cpp)

// ---------- Тач (oriole_touch.cpp) ----------
bool ht_begin();

// ---------- Интерфейс (oriole_ui.cpp) ----------
void hu_begin();  // пружины по умолчанию, команды искусственного пальца
// Момент, в котором брать настоящий палец для готовящегося кадра (мкс, часы платы): движок ставит его перед update —
// на одном и том же расстоянии до показа кадра, чтобы шаг под пальцем был ровным (oriole_frame.cpp)
extern uint32_t hf_finger_t;

// Профайлер по видам элементов (oriole_ui.cpp пишет, oriole_frame.cpp печатает по команде prof)
#define HP_PARTS 11  // 0..8 — виды OrioleItem, 9 — чёрный фон пачки, 10 — остальное в draw
#define HP_CLEAR 9
extern volatile bool hp_on;
extern uint32_t hp_cyc[2][HP_PARTS];

// ---------- Ядро (oriole_core.cpp) ----------
void hc_begin(const char *name);
void hc_trace_setup();
void hc_loop();
void hc_send_image(const uint16_t *px, int w, int h);  // для shot: SHOT w h / пиксели / SHOT END сумма
void hc_stage(int s);   // шаг запуска (0 core, 1 display bus, 2 panel, 3 dma, 4 touch, 5 tasks, 6 first frame, 7 running)
bool hc_safe_mode();    // упали два раза подряд — запуск без экрана
void hc_boot_done();    // запуск кончился: снять сторожевой таймер с setup()
