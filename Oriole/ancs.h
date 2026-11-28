// ancs.h — Phone link over Bluetooth LE:
//   - iPhone: native Apple ANCS (notifications + remote clear), AMS (media), CTS (time + zone), BAS (battery), no app.
//   - Android: Gadgetbridge (Bangle.js protocol over Nordic UART Service: notifications + remote clear, media metadata &
//     controls, volume, time + timezone). Toggle Settings -> Bluetooth -> Bluetooth name ("Bangle.js Oriole") for auto-discovery.
//   - Both: BLE HID Consumer Control (Camera app shutter via Volume Up, plus fallback media remote keys).
//
// NimBLE runs in its own task (core 0); everything it touches here is copied under nt_mux / md_mux.
// Memory: Bluetooth takes 72 KB of internal RAM and Wi-Fi about as much — together they do not fit. So they take turns
// in the net task (bt_radio): Wi-Fi comes on only when needed, Bluetooth stops and gives its memory back, then restarts
// when Wi-Fi is off and the phone reconnects automatically.
// Included from Oriole.ino after power.h.
#include <esp_bt.h>
#include <nvs.h>
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "store/config/ble_store_config.h"

extern "C" void ble_store_config_init(void);  // NimBLE's bond store in NVS (no header declares it)

extern "C" bool btInUse() {  // keep the core from freeing the Bluetooth controller's memory at boot
  return true;
}

#define NT_N 20
#define NT_TITLE 64
#define NT_MSG 256
struct Notif {
  uint32_t uid, epoch;
  uint8_t cat;  // ANCS category: 1 incoming call, 4 social, 6 email, ...
  char app[24], title[NT_TITLE], msg[NT_MSG];
};
struct NotifStore {
  int count, head;  // a ring, newest at head − 1
  Notif e[NT_N];
};
static NotifStore &nt = psram_new<NotifStore>();
static portMUX_TYPE nt_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile uint32_t nt_ver;       // bumped on every change: the screen takes a new copy
static volatile uint32_t nt_new_ver;   // bumped by a notification worth a banner
static volatile int nt_unread;         // such ones since the Notifications screen was opened (the face's dot)
static Notif &nt_banner = psram_new<Notif>();  // that notification (under nt_mux)

// Active incoming call (iOS ANCS cat==1 or Android Gadgetbridge t=="call") & Find My Phone / Find Oriole
struct CallState {
  bool active;
  uint32_t uid;
  uint8_t peer;  // BT_PEER_IOS, BT_PEER_GB, or BT_PEER_NONE (simulated)
  char name[64], number[64];
};
static CallState &call_st = psram_new<CallState>();
static volatile uint32_t call_ver;
static volatile int8_t gb_call_act;      // 1 ACCEPT, -1 REJECT (sent from bt_poll)
static volatile bool find_me_on;         // Phone -> Oriole (Gadgetbridge t:"find")
static volatile uint32_t find_me_ver;
static volatile bool find_phone_on;      // Oriole -> Phone (Gadgetbridge t:"findPhone")
static volatile int8_t find_phone_req;   // 1 start, -1 stop (sent from bt_poll)

enum : uint8_t { BT_OFF, BT_ADV, BT_CONN, BT_SECURE, BT_READY, BT_NO_ANCS, BT_PAUSED };
static const char *const BT_NAME[] = {"off", "advertising", "connected", "encrypted", "ready", "no ANCS", "paused"};
enum : uint8_t { BT_PEER_NONE, BT_PEER_IOS, BT_PEER_GB };
static volatile uint8_t bt_peer = BT_PEER_NONE;
static char bt_down[16];          // when Bluetooth last stopped, as ANCS dates are ("20261126T213245", local time)
static volatile bool bt_forget_req, bt_restart_req, bt_night_pause;
static volatile uint8_t bt_state = BT_OFF;
static volatile bool bt_inited;
static bool bt_held, bt_adv_slow, bt_lp_sent;
static volatile uint32_t bt_lp_at;
static uint16_t bt_conn = BLE_HS_CONN_HANDLE_NONE;
static uint8_t bt_addr_type;
static volatile bool gb_sub;  // Gadgetbridge NUS TX subscribed (Android companion)

static const ble_uuid128_t ANCS_SVC =
    BLE_UUID128_INIT(0xD0, 0x00, 0x2D, 0x12, 0x1E, 0x4B, 0x0F, 0xA4, 0x99, 0x4E, 0xCE, 0xB5, 0x31, 0xF4, 0x05, 0x79);
static const ble_uuid128_t ANCS_NS =
    BLE_UUID128_INIT(0xBD, 0x1D, 0xA2, 0x99, 0xE6, 0x25, 0x58, 0x8C, 0xD9, 0x42, 0x01, 0x63, 0x0D, 0x12, 0xBF, 0x9F);
static const ble_uuid128_t ANCS_CP =
    BLE_UUID128_INIT(0xD9, 0xD9, 0xAA, 0xFD, 0xBD, 0x9B, 0x21, 0x98, 0xA8, 0x49, 0xE1, 0x45, 0xF3, 0xD8, 0xD1, 0x69);
static const ble_uuid128_t ANCS_DS =
    BLE_UUID128_INIT(0xFB, 0x7B, 0x7C, 0xCE, 0x6A, 0xB3, 0x44, 0xBE, 0xB5, 0x4B, 0xD6, 0x24, 0xE9, 0xC6, 0xEA, 0x22);
static uint16_t an_start, an_end, an_ns, an_cp, an_ds, an_ns_cccd, an_ds_cccd;

// ---------- Fetching attributes: one request at a time, from a small queue ----------
struct NtReq {
  uint32_t uid;
  uint8_t cat;
  bool pre;    // already on the phone when we connected (a banner only if it came after Bluetooth stopped)
  bool quiet;  // modified: no banner
};
static NtReq an_q[24];
static volatile int an_qh, an_qt;          // ring
static volatile bool an_busy;              // a request is out
static volatile uint32_t an_busy_at;
static NtReq an_cur;
static uint8_t an_buf[NT_TITLE + NT_MSG + 64];
static int an_len;

static void an_next();
static void am_begin();  // AMS (below), once ANCS is set up
static void cts_begin();  // CTS (below), once AMS is

static const char *nt_app_name(const char *id, char *out, size_t n) {  // a bundle ID -> a short name
  static const char *const MAP[][2] = {
      {"com.apple.MobileSMS", "Messages"}, {"com.apple.mobilephone", "Phone"},  {"com.apple.mobilemail", "Mail"},
      {"com.apple.mobilecal", "Calendar"}, {"com.apple.reminders", "Reminders"}, {"com.apple.facetime", "FaceTime"},
      {"net.whatsapp.WhatsApp", "WhatsApp"}, {"ph.telegra.Telegraph", "Telegram"}, {"com.google.Gmail", "Gmail"},
      {"com.facebook.Messenger", "Messenger"}, {"com.burbn.instagram", "Instagram"}, {"com.tinyspeck.chatlyio", "Slack"},
  };
  for (auto &m : MAP)
    if (!strcmp(id, m[0])) return strlcpy(out, m[1], n), out;
  const char *dot = strrchr(id, '.');
  strlcpy(out, dot && dot[1] ? dot + 1 : id, n);  // the last part of the ID: "com.foo.Bar" -> "Bar"
  if (*out >= 'a' && *out <= 'z') *out -= 32;
  return out;
}

static void nt_push(uint32_t uid, uint8_t cat, const char *app, const char *title, const char *msg, bool quiet) {
  portENTER_CRITICAL(&nt_mux);
  for (int k = 0; k < nt.count; k++) {  // modified: replace it in place
    Notif &e = nt.e[(nt.head + NT_N - 1 - k) % NT_N];
    if (e.uid == uid) {
      strlcpy(e.title, title, NT_TITLE), strlcpy(e.msg, msg, NT_MSG);
      nt_ver++;
      portEXIT_CRITICAL(&nt_mux);
      return;
    }
  }
  Notif &e = nt.e[nt.head];
  e.uid = uid, e.cat = cat, e.epoch = oriole_clock_valid() ? (uint32_t)time(nullptr) : 0;
  strlcpy(e.app, app, sizeof(e.app)), strlcpy(e.title, title, NT_TITLE), strlcpy(e.msg, msg, NT_MSG);
  nt.head = (nt.head + 1) % NT_N;
  if (nt.count < NT_N) nt.count++;
  nt_ver++;
  if (!quiet) nt_banner = e, nt_new_ver++, nt_unread++;
  portEXIT_CRITICAL(&nt_mux);
  if (!quiet) oriole_wake_notify();
}

static void call_set(bool active, uint32_t uid, uint8_t peer, const char *name, const char *num) {
  portENTER_CRITICAL(&nt_mux);
  call_st.active = active, call_st.uid = uid, call_st.peer = peer;
  strlcpy(call_st.name, name ? name : "", sizeof(call_st.name));
  strlcpy(call_st.number, num ? num : "", sizeof(call_st.number));
  call_ver++;
  portEXIT_CRITICAL(&nt_mux);
  if (active) oriole_wake_notify();
}

static void an_store(const char *app_id, const char *title, const char *msg, const char *date) {
  const bool is_call = an_cur.cat == 1 && !an_cur.pre;
  const bool quiet = is_call || an_cur.quiet || (an_cur.pre && (!bt_down[0] || strcmp(date, bt_down) <= 0));
  char app[24];
  nt_app_name(app_id, app, sizeof(app));
  if (is_call) call_set(true, an_cur.uid, BT_PEER_IOS, title[0] ? title : "Incoming call", msg);
  nt_push(an_cur.uid, an_cur.cat, app, title, msg, quiet);
}

static void nt_remove(uint32_t uid) {
  portENTER_CRITICAL(&nt_mux);
  int w = 0;  // keep the order: copy the others down, oldest first
  static NotifStore &tmp = psram_new<NotifStore>();
  Notif *keep = tmp.e;
  for (int k = nt.count - 1; k >= 0; k--) {
    const Notif &e = nt.e[(nt.head + NT_N - 1 - k) % NT_N];
    if (e.uid != uid) keep[w++] = e;
  }
  if (w != nt.count) {
    for (int i = 0; i < w; i++) nt.e[i] = keep[i];
    nt.count = w, nt.head = w % NT_N, nt_ver++;
  }
  portEXIT_CRITICAL(&nt_mux);
}

// The Data Source answer: [0][UID 4] then (ID, length 2, bytes) for App, Title, Message, Date; may come in pieces
static void an_data(const uint8_t *d, int n) {
  if (!an_busy) return;
  if (an_len + n > (int)sizeof(an_buf)) an_len = 0;  // nonsense: start over
  memcpy(an_buf + an_len, d, n), an_len += n;
  if (an_len < 5) return;
  struct Fields {
    char f[4][NT_MSG];
  };
  static Fields &ff = psram_new<Fields>();  // the NimBLE task only; in PSRAM
  auto &f = ff.f;
  int pos = 5, got = 0;
  while (got < 4 && pos + 3 <= an_len) {
    const int len = an_buf[pos + 1] | an_buf[pos + 2] << 8;
    if (pos + 3 + len > an_len) return;  // the rest comes in the next packet
    const int k = min(len, NT_MSG - 1);
    memcpy(f[got], an_buf + pos + 3, k), f[got][k] = 0;
    pos += 3 + len, got++;
  }
  if (got < 4) return;
  an_store(f[0], f[1], f[2], f[3]);
  an_busy = false, an_len = 0;
  an_next();
}

// Cleared on the watch or answered/declined: ANCS Perform Notification Action (0 Positive, 1 Negative).
// One control point write at a time: an_next
#define AN_DQ 24
struct AnAct {
  uint32_t uid;
  uint8_t action;  // 0 Positive (accept call), 1 Negative (decline call / dismiss notification)
};
static AnAct an_dq[AN_DQ];
static volatile int an_dh, an_dt;
static portMUX_TYPE an_mux = portMUX_INITIALIZER_UNLOCKED;  // an_next runs in NimBLE's task and in loop() (bt_poll)

static void nt_clear(uint32_t uid, uint8_t cat) {  // the frame task: gone here at once, on the phone soon (ANCS or Gadgetbridge)
  nt_remove(uid);
  if (cat == 1 || (bt_peer != BT_PEER_IOS && bt_peer != BT_PEER_GB)) return;  // an incoming call: Negative/DISMISS would decline it
  const int nx = (an_dt + 1) % AN_DQ;
  if (nx != an_dh) an_dq[an_dt] = {uid, 1}, an_dt = nx;
}

static void call_respond(bool accept) {  // from the frame task: Answer (true) or Decline (false)
  uint32_t uid = 0;
  uint8_t peer = BT_PEER_NONE;
  portENTER_CRITICAL(&nt_mux);
  const bool active = call_st.active;
  uid = call_st.uid, peer = call_st.peer;
  call_st.active = false, call_ver++;
  portEXIT_CRITICAL(&nt_mux);
  if (!active) return;
  nt_remove(uid);
  if (peer == BT_PEER_IOS) {
    const int nx = (an_dt + 1) % AN_DQ;
    if (nx != an_dh) an_dq[an_dt] = {uid, (uint8_t)(accept ? 0 : 1)}, an_dt = nx;
  } else if (peer == BT_PEER_GB) {
    gb_call_act = accept ? 1 : -1;
  }
  LOG("call: %s\n", accept ? "accepted" : "declined");
}

static void bt_find_phone(bool on) {  // Android Gadgetbridge: ring/stop phone
  if (bt_peer != BT_PEER_GB || !gb_sub) {
    find_phone_on = false;
    return;
  }
  find_phone_on = on, find_phone_req = on ? 1 : -1;
  LOG("find phone: %s\n", on ? "on" : "off");
}

static int an_acted(uint16_t, const ble_gatt_error *e, ble_gatt_attr *, void *) {
  if (e->status) LOG("bluetooth: action on the phone failed (%d)\n", e->status);
  an_busy = false;
  an_next();
  return 0;
}

static void an_next() {  // an action to send, or the next queued notification's attributes
  if (!an_cp || bt_conn == BLE_HS_CONN_HANDLE_NONE) return;
  portENTER_CRITICAL(&an_mux);
  const bool go = !an_busy && (an_dh != an_dt || an_qh != an_qt);
  if (go) an_busy = true;
  portEXIT_CRITICAL(&an_mux);
  if (!go) return;
  an_busy_at = millis(), an_len = 0;
  if (an_dh != an_dt) {
    const AnAct act = an_dq[an_dh];
    const uint32_t u = act.uid;
    an_dh = (an_dh + 1) % AN_DQ;
    const uint8_t cmd[] = {2, (uint8_t)u, (uint8_t)(u >> 8), (uint8_t)(u >> 16), (uint8_t)(u >> 24), act.action};
    if (ble_gattc_write_flat(bt_conn, an_cp, cmd, sizeof(cmd), an_acted, nullptr)) an_busy = false;
    return;
  }
  an_cur = an_q[an_qh], an_qh = (an_qh + 1) % 24;
  const uint32_t u = an_cur.uid;
  const uint8_t cmd[] = {0,    (uint8_t)u, (uint8_t)(u >> 8), (uint8_t)(u >> 16), (uint8_t)(u >> 24),
                         0,                                         // App identifier
                         1,    NT_TITLE - 4, 0,                     // Title, at most
                         3,    (uint8_t)(NT_MSG - 6), 0,            // Message, at most
                         5};                                        // Date
  if (ble_gattc_write_flat(bt_conn, an_cp, cmd, sizeof(cmd), nullptr, nullptr)) an_busy = false;
}

// Notification Source: [event][flags][category][count][UID 4]
static void an_source(const uint8_t *d, int n) {
  if (n < 8) return;
  const uint32_t uid = d[4] | d[5] << 8 | d[6] << 16 | (uint32_t)d[7] << 24;
  if (d[0] == 2) {
    portENTER_CRITICAL(&nt_mux);
    if (call_st.active && call_st.uid == uid) call_st.active = false, call_ver++;
    portEXIT_CRITICAL(&nt_mux);
    return nt_remove(uid);
  }
  const int nx = (an_qt + 1) % 24;
  if (nx == an_qh) an_qh = (an_qh + 1) % 24;  // full: the oldest request goes
  an_q[an_qt] = {uid, d[2], (d[1] & 0x04) != 0, d[0] == 1}, an_qt = nx;
  an_next();
}

// ---------- Discovery: the service, its characteristics, their CCCDs; then subscribe (Data Source first) ----------
static int an_subscribed(uint16_t, const ble_gatt_error *e, ble_gatt_attr *, void *arg) {
  if (e->status) return LOG("bluetooth: subscribe failed (%d)\n", e->status), 0;
  if (arg) {  // Data Source done: now the Notification Source (the iPhone then sends all it has: the list anew)
    portENTER_CRITICAL(&nt_mux);
    nt.count = nt.head = 0, nt_ver++;
    portEXIT_CRITICAL(&nt_mux);
    static const uint8_t on[2] = {1, 0};
    ble_gattc_write_flat(bt_conn, an_ns_cccd, on, 2, an_subscribed, nullptr);
  } else {
    bt_peer = BT_PEER_IOS, bt_state = BT_READY;
    LOG("bluetooth: ANCS ready\n");
    am_begin();  // then the music
  }
  return 0;
}

static int an_dsc(uint16_t, const ble_gatt_error *e, uint16_t, const ble_gatt_dsc *d, void *) {
  if (e->status == 0 && ble_uuid_u16(&d->uuid.u) == BLE_GATT_DSC_CLT_CFG_UUID16) {
    uint16_t owner = 0;  // the characteristic value just before this descriptor
    for (uint16_t h : {an_ns, an_cp, an_ds})
      if (h && h < d->handle && h > owner) owner = h;
    if (owner == an_ns) an_ns_cccd = d->handle;
    if (owner == an_ds) an_ds_cccd = d->handle;
  } else if (e->status == BLE_HS_EDONE) {
    if (!an_ns_cccd || !an_ds_cccd) return LOG("bluetooth: ANCS without notifications\n"), bt_state = BT_NO_ANCS, 0;
    static const uint8_t on[2] = {1, 0};
    ble_gattc_write_flat(bt_conn, an_ds_cccd, on, 2, an_subscribed, (void *)1);
  }
  return 0;
}

static int an_chr(uint16_t, const ble_gatt_error *e, const ble_gatt_chr *c, void *) {
  if (e->status == 0) {
    if (!ble_uuid_cmp(&c->uuid.u, &ANCS_NS.u)) an_ns = c->val_handle;
    if (!ble_uuid_cmp(&c->uuid.u, &ANCS_CP.u)) an_cp = c->val_handle;
    if (!ble_uuid_cmp(&c->uuid.u, &ANCS_DS.u)) an_ds = c->val_handle;
  } else if (e->status == BLE_HS_EDONE) {
    if (!an_ns || !an_cp || !an_ds) return bt_state = BT_NO_ANCS, 0;
    ble_gattc_disc_all_dscs(bt_conn, an_start, an_end, an_dsc, nullptr);  // the CCCDs, whatever the order
  }
  return 0;
}

static int an_svc(uint16_t, const ble_gatt_error *e, const ble_gatt_svc *s, void *) {
  static bool found;
  if (e->status == 0) {
    found = true, an_start = s->start_handle, an_end = s->end_handle;
    ble_gattc_disc_all_chrs(bt_conn, s->start_handle, s->end_handle, an_chr, nullptr);
  } else if (e->status == BLE_HS_EDONE && !found) {
    if (!gb_sub) bt_state = BT_NO_ANCS;
    LOG("bluetooth: no ANCS (%s)\n", gb_sub ? "Gadgetbridge active" : "Android without Gadgetbridge, or not paired");
  } else if (e->status != BLE_HS_EDONE) {
    LOG("bluetooth: ANCS disc err (%d)\n", e->status);
  }
  if (e->status) found = false;
  return 0;
}

// ---------- Apple Media Service (AMS): what plays on the iPhone, and its remote (the Music screen, apps.h) ----------
// The same pairing as ANCS. After ANCS is set up: the service, its Remote Command and Entity Update characteristics,
// the latter subscribed, then two registrations — the Track (artist, album, title, duration) and the Player (its
// app's name, "state,rate,elapsed", volume); the iPhone sends their values now and on every change: [entity][attr]
// [flags][value]. No artwork: AMS carries none.
static const ble_uuid128_t AMS_SVC =
    BLE_UUID128_INIT(0xDC, 0xF8, 0x55, 0xAD, 0x02, 0xC5, 0xF4, 0x8E, 0x3A, 0x43, 0x36, 0x0F, 0x2B, 0x50, 0xD3, 0x89);
static const ble_uuid128_t AMS_RC =
    BLE_UUID128_INIT(0xC2, 0x51, 0xCA, 0xF7, 0x56, 0x0E, 0xDF, 0xB8, 0x8A, 0x4A, 0xB1, 0x57, 0xD8, 0x81, 0x3C, 0x9B);
static const ble_uuid128_t AMS_EU =
    BLE_UUID128_INIT(0x02, 0xC1, 0x96, 0xBA, 0x92, 0xBB, 0x0C, 0x9A, 0x1F, 0x41, 0x8D, 0x80, 0xCE, 0xAB, 0x7C, 0x2F);
static uint16_t am_start, am_end, am_rc, am_eu, am_eu_cccd;
enum : uint8_t { AMS_PLAY = 0, AMS_PAUSE = 1, AMS_TOGGLE = 2, AMS_NEXT = 3, AMS_PREV = 4, AMS_VOL_UP = 5, AMS_VOL_DOWN = 6 };

struct Media {
  bool valid;              // AMS is set up (an iPhone that has it, connected)
  char player[24], title[96], artist[64], album[64];
  float duration, elapsed, rate, volume;
  uint8_t state;           // 0 paused, 1 playing, 2 rewinding, 3 fast-forwarding
  uint32_t at_ms;          // when elapsed was true
};
static Media &md = psram_new<Media>();
static portMUX_TYPE md_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile uint32_t md_ver;

static void am_update(const uint8_t *d, int n) {  // an Entity Update notification
  if (n < 3) return;
  char v[96];
  const int k = min(n - 3, (int)sizeof(v) - 1);
  memcpy(v, d + 3, k), v[k] = 0;
  portENTER_CRITICAL(&md_mux);
  if (d[0] == 0 && d[1] == 0) strlcpy(md.player, v, sizeof(md.player));
  if (d[0] == 0 && d[1] == 1) {
    unsigned st = 0;
    float r = 0, e = 0;
    sscanf(v, "%u,%f,%f", &st, &r, &e);
    md.state = st, md.rate = r, md.elapsed = e, md.at_ms = millis();
  }
  if (d[0] == 0 && d[1] == 2) md.volume = strtof(v, nullptr);
  if (d[0] == 2 && d[1] == 0) strlcpy(md.artist, v, sizeof(md.artist));
  if (d[0] == 2 && d[1] == 1) strlcpy(md.album, v, sizeof(md.album));
  if (d[0] == 2 && d[1] == 2) strlcpy(md.title, v, sizeof(md.title));
  if (d[0] == 2 && d[1] == 3) md.duration = strtof(v, nullptr);
  md_ver++;
  portEXIT_CRITICAL(&md_mux);
}

static int am_registered(uint16_t, const ble_gatt_error *e, ble_gatt_attr *, void *arg) {
  if (e->status) return LOG("bluetooth: AMS registration failed (%d)\n", e->status), 0;
  if (arg) {  // the Track is registered: now the Player
    static const uint8_t player[] = {0, 0, 1, 2};
    ble_gattc_write_flat(bt_conn, am_eu, player, sizeof(player), am_registered, nullptr);
  } else {
    portENTER_CRITICAL(&md_mux);
    md.valid = true, md_ver++;
    portEXIT_CRITICAL(&md_mux);
    LOG("bluetooth: AMS ready\n");
    cts_begin();  // then the time
  }
  return 0;
}

static int am_subscribed(uint16_t, const ble_gatt_error *e, ble_gatt_attr *, void *) {
  if (e->status) return LOG("bluetooth: AMS subscribe failed (%d)\n", e->status), 0;
  static const uint8_t track[] = {2, 0, 1, 2, 3};
  ble_gattc_write_flat(bt_conn, am_eu, track, sizeof(track), am_registered, (void *)1);
  return 0;
}

static int am_dsc(uint16_t, const ble_gatt_error *e, uint16_t, const ble_gatt_dsc *d, void *) {
  if (e->status == 0 && ble_uuid_u16(&d->uuid.u) == BLE_GATT_DSC_CLT_CFG_UUID16 && am_eu && d->handle > am_eu &&
      (am_rc < am_eu || d->handle < am_rc))  // the CCCD after Entity Update (not Remote Command's)
    if (!am_eu_cccd) am_eu_cccd = d->handle;
  if (e->status == BLE_HS_EDONE && am_eu_cccd) {
    static const uint8_t on[2] = {1, 0};
    ble_gattc_write_flat(bt_conn, am_eu_cccd, on, 2, am_subscribed, nullptr);
  }
  return 0;
}

static int am_chr(uint16_t, const ble_gatt_error *e, const ble_gatt_chr *c, void *) {
  if (e->status == 0) {
    if (!ble_uuid_cmp(&c->uuid.u, &AMS_RC.u)) am_rc = c->val_handle;
    if (!ble_uuid_cmp(&c->uuid.u, &AMS_EU.u)) am_eu = c->val_handle;
  } else if (e->status == BLE_HS_EDONE && am_rc && am_eu) {
    ble_gattc_disc_all_dscs(bt_conn, am_start, am_end, am_dsc, nullptr);
  }
  return 0;
}

static int am_svc(uint16_t, const ble_gatt_error *e, const ble_gatt_svc *s, void *) {
  static bool found;
  if (e->status == 0) {
    found = true, am_start = s->start_handle, am_end = s->end_handle;
    ble_gattc_disc_all_chrs(bt_conn, am_start, am_end, am_chr, nullptr);
  } else if (e->status == BLE_HS_EDONE && !found) {
    cts_begin();  // no AMS: the time anyway
  }
  if (e->status) found = false;
  return 0;
}

static void am_begin() {  // after ANCS is set up (one discovery at a time)
  am_rc = am_eu = am_eu_cccd = 0;
  ble_gattc_disc_svc_by_uuid(bt_conn, &AMS_SVC.u, am_svc, nullptr);
}

static void am_lost() {  // disconnected or stopped: nothing is known to play
  portENTER_CRITICAL(&md_mux);
  md.valid = false, md_ver++;
  portEXIT_CRITICAL(&md_mux);
}

static bool gb_media_cmd(uint8_t c);
static bool hid_press(uint8_t mask = 1);

static bool ams_cmd(uint8_t c) {  // the Music screen's buttons (any task: NimBLE locks itself)
  if (!bt_inited || bt_conn == BLE_HS_CONN_HANDLE_NONE) return false;
  if (bt_peer == BT_PEER_IOS && am_rc) return ble_gattc_write_flat(bt_conn, am_rc, &c, 1, nullptr, nullptr) == 0;
  if (gb_sub) return gb_media_cmd(c);
  if (c == AMS_VOL_UP) return hid_press(1);
  if (c == AMS_VOL_DOWN) return hid_press(2);
  return false;
}

// ---------- Current Time Service (CTS): the clock and the time zone from the iPhone (no Wi-Fi needed) ----------
// Local Time Information (0x2A0F): the zone in 15-minute steps and the DST offset; Current Time (0x2A2B): the
// iPhone's local date and time. Together: UTC exactly, and the "auto" time zone where the phone is (net.h)
static uint16_t ct_time, ct_info;
static int8_t ct_zone = -128;  // 15-minute steps; −128 — not known
static uint8_t ct_dst = 255;   // 15-minute steps; 255 — not known

static int64_t ct_days(int y, int m, int d) {  // days since 1970-01-01 (Howard Hinnant's days_from_civil)
  y -= m <= 2;
  const int era = (y >= 0 ? y : y - 399) / 400, yoe = y - era * 400;
  const int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1, doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return (int64_t)era * 146097 + doe - 719468;
}

static void bas_begin();

// One read at a time: with the battery's read out together, NimBLE handed each answer to the other's callback (the
// battery read the clock's 10 bytes: "234%", the year's low byte). So the battery comes after the clock, whatever it did
static void ct_apply(const ble_gatt_error *e, ble_gatt_attr *a) {
  uint8_t b[10];
  if (e->status || OS_MBUF_PKTLEN(a->om) < 7) return;
  os_mbuf_copydata(a->om, 0, 7, b);
  const int y = b[0] | b[1] << 8;
  if (y < 2020 || ct_zone == -128 || ct_dst == 255) return (void)LOG("bluetooth: the phone's time has no zone\n");
  const int32_t off = (ct_zone + ct_dst) * 15 * 60;  // seconds east of UTC, DST included
  const int64_t local = ct_days(y, b[2], b[3]) * 86400 + b[4] * 3600 + b[5] * 60 + b[6];
  net_set_auto_offset(off, true);
  net_time_set((time_t)(local - off), "phone");
  LOG("bluetooth: time from the phone, UTC%+.2g h\n", off / 3600.0f);
}
static int ct_got_time(uint16_t, const ble_gatt_error *e, ble_gatt_attr *a, void *) {
  ct_apply(e, a);
  bas_begin();
  return 0;
}

static int ct_got_info(uint16_t, const ble_gatt_error *e, ble_gatt_attr *a, void *) {
  uint8_t b[2];
  if (!e->status && OS_MBUF_PKTLEN(a->om) >= 2) os_mbuf_copydata(a->om, 0, 2, b), ct_zone = (int8_t)b[0], ct_dst = b[1];
  if (ct_time) ble_gattc_read(bt_conn, ct_time, ct_got_time, nullptr);
  else bas_begin();
  return 0;
}

static int ct_chr(uint16_t, const ble_gatt_error *e, const ble_gatt_chr *c, void *) {
  if (e->status == 0) {
    const uint16_t u = ble_uuid_u16(&c->uuid.u);
    if (u == 0x2A2B) ct_time = c->val_handle;
    if (u == 0x2A0F) ct_info = c->val_handle;
  } else if (e->status == BLE_HS_EDONE) {
    if (ct_info) ble_gattc_read(bt_conn, ct_info, ct_got_info, nullptr);
    else if (ct_time) ble_gattc_read(bt_conn, ct_time, ct_got_time, nullptr);
    else bas_begin();
  }
  return 0;
}

static int ct_svc(uint16_t, const ble_gatt_error *e, const ble_gatt_svc *s, void *) {
  static bool found;
  if (e->status == 0) found = true, ble_gattc_disc_all_chrs(bt_conn, s->start_handle, s->end_handle, ct_chr, nullptr);
  else if (!found) bas_begin();  // no clock service: the battery now
  else found = false;
  return 0;
}

static void cts_begin() {
  static const ble_uuid16_t CTS = BLE_UUID16_INIT(0x1805);
  ct_time = ct_info = 0, ct_zone = -128, ct_dst = 255;
  ble_gattc_disc_svc_by_uuid(bt_conn, &CTS.u, ct_svc, nullptr);  // then the battery (ct_got_time)
}

// ---------- The phone's battery (BAS 0x180F on iOS) ----------
static uint16_t bas_level;
static volatile int phone_batt = -1;  // %, −1 — not known (shown: Settings -> Bluetooth, Quick settings, faces)
static uint32_t bas_at;

static int bas_got(uint16_t, const ble_gatt_error *e, ble_gatt_attr *a, void *) {
  uint8_t v = 0;
  const int n = e->status ? 0 : OS_MBUF_PKTLEN(a->om);
  if (n >= 1) os_mbuf_copydata(a->om, 0, 1, &v);
  LOG("bluetooth: phone battery %d%% (status %d, %d bytes)\n", v, e->status, n);
  if (n == 1 && v <= 100) phone_batt = v;  // a level: one byte, 0..100 — anything else is not one
  return 0;
}

static int bas_chr(uint16_t, const ble_gatt_error *e, const ble_gatt_chr *c, void *) {
  if (e->status == 0 && ble_uuid_u16(&c->uuid.u) == 0x2A19) bas_level = c->val_handle;
  else if (e->status == BLE_HS_EDONE && bas_level) ble_gattc_read(bt_conn, bas_level, bas_got, nullptr), bas_at = millis();
  return 0;
}

static int bas_svc(uint16_t, const ble_gatt_error *e, const ble_gatt_svc *s, void *) {
  if (e->status == 0) ble_gattc_disc_all_chrs(bt_conn, s->start_handle, s->end_handle, bas_chr, nullptr);
  return 0;
}

static void bas_begin() {
  static const ble_uuid16_t BAS = BLE_UUID16_INIT(0x180F);
  bas_level = 0;
  ble_gattc_disc_svc_by_uuid(bt_conn, &BAS.u, bas_svc, nullptr);
  if (!bt_lp_sent) bt_lp_at = millis() + 2500;  // discovery almost done -> switch to low-power BLE params soon
}

// ---------- Camera remote: BLE HID Consumer Control (0x1812, Volume Up / Volume Down) ----------
// 1-byte input report: bit 0 Vol+ (Camera shutter), bit 1 Vol-. Exact v2.1.0 descriptor.
static const uint8_t HID_MAP[] = {0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01, 0x85, 0x01, 0x15, 0x00, 0x25, 0x01, 0x75,
                                  0x01, 0x95, 0x02, 0x09, 0xE9, 0x09, 0xEA, 0x81, 0x02, 0x95, 0x06, 0x81, 0x03, 0xC0};
static const uint8_t HID_INFO[] = {0x11, 0x01, 0x00, 0x02};   // HID 1.11, no country, normally connectable
static const uint8_t HID_REF[] = {0x01, 0x01};                // report 1, input
static const uint8_t PNP_ID[] = {0x02, 0x3A, 0x30, 0x01, 0x00, 0x01, 0x00};  // USB vendor 0x303A (Espressif)
static uint8_t hid_report, hid_mode = 1;
static uint16_t hid_report_h;
static volatile bool hid_ready;  // the phone subscribed to the report: HID shutter & remote work

static int hid_access(uint16_t, uint16_t, ble_gatt_access_ctxt *ctxt, void *arg) {
  const uintptr_t what = (uintptr_t)arg;
  auto put = [&](const void *d, size_t n) { return os_mbuf_append(ctxt->om, d, n) ? BLE_ATT_ERR_INSUFFICIENT_RES : 0; };
  if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
    if (what == 5) os_mbuf_copydata(ctxt->om, 0, 1, &hid_mode);
    return 0;  // the control point (suspend / exit suspend) and the protocol mode: taken as they come
  }
  switch (what) {
    case 1: return put(HID_INFO, sizeof(HID_INFO));
    case 2: return put(HID_MAP, sizeof(HID_MAP));
    case 3: return put(&hid_report, 1);
    case 4: return put(HID_REF, sizeof(HID_REF));
    case 5: return put(&hid_mode, 1);
    case 6: return put(PNP_ID, sizeof(PNP_ID));
    case 7: return put("Oriole", 6);
  }
  return BLE_ATT_ERR_UNLIKELY;
}

// ---------- Gadgetbridge (Bangle.js protocol over Nordic UART Service, Android) ----------
// Service 6e400001-b5a3-f393-e0a9-e50e24dcca9e, RX 6e400002 (write), TX 6e400003 (notify).
// Incoming lines: setTime(<utc>);E.setTimeZone(<hours>); and GB({...}) JSON messages.
// Outgoing lines: \r\n{"t":...}\r\n (status, ver, music controls, notify DISMISS).
static const ble_uuid128_t NUS_SVC =
    BLE_UUID128_INIT(0x9E, 0xCA, 0xDC, 0x24, 0x0E, 0xE5, 0xA9, 0xE0, 0x93, 0xF3, 0xA3, 0xB5, 0x01, 0x00, 0x40, 0x6E);
static const ble_uuid128_t NUS_RX =
    BLE_UUID128_INIT(0x9E, 0xCA, 0xDC, 0x24, 0x0E, 0xE5, 0xA9, 0xE0, 0x93, 0xF3, 0xA3, 0xB5, 0x02, 0x00, 0x40, 0x6E);
static const ble_uuid128_t NUS_TX =
    BLE_UUID128_INIT(0x9E, 0xCA, 0xDC, 0x24, 0x0E, 0xE5, 0xA9, 0xE0, 0x93, 0xF3, 0xA3, 0xB5, 0x03, 0x00, 0x40, 0x6E);
static uint16_t gb_tx_h;
static volatile uint32_t gb_info_at, gb_bat_at;
struct GbRx {
  char line[1024];
  int len;
  char t[24], src[24], title[NT_TITLE], body[NT_MSG], tmp[NT_MSG];
};
static GbRx &gb_rx = psram_new<GbRx>();

// Locate a top-level JSON key ("key":) skipping string literals so keys inside message bodies never match
static const char *gb_find(const char *j, const char *key) {
  const size_t kl = strlen(key);
  int depth = 0;
  for (const char *p = j; *p; p++) {
    if (*p == '{' || *p == '[') { depth++; continue; }
    if (*p == '}' || *p == ']') { if (depth > 0) depth--; continue; }
    if (*p != '"') continue;
    const char *s = ++p;
    while (*p && *p != '"') { if (*p == '\\' && p[1]) p++; p++; }
    if (depth == 1 && (size_t)(p - s) == kl && !memcmp(s, key, kl)) {
      const char *q = *p ? p + 1 : p;
      while (*q == ' ' || *q == '\t') q++;
      if (*q == ':') {
        q++;
        while (*q == ' ' || *q == '\t') q++;
        return q;
      }
    }
    if (!*p) break;
  }
  return nullptr;
}

static bool gb_str(const char *j, const char *key, char *out, size_t cap) {
  out[0] = 0;
  const char *p = gb_find(j, key);
  if (!p || *p != '"') return false;
  p++;
  size_t w = 0;
  while (*p && *p != '"') {
    if (*p == '\\' && p[1]) {
      p++;
      if (*p == 'n') { if (w + 1 < cap) out[w++] = '\n'; }
      else if (*p == 'r') { /* skip CR */ }
      else if (*p == 't') { if (w + 1 < cap) out[w++] = ' '; }
      else if (*p == 'u' && p[1] && p[2] && p[3] && p[4]) {
        char hx[5] = {p[1], p[2], p[3], p[4], 0};
        const uint32_t cp = (uint32_t)strtoul(hx, nullptr, 16);
        p += 4;
        if (cp < 0x80) { if (w + 1 < cap) out[w++] = (char)cp; }
        else if (cp < 0x800) { if (w + 2 < cap) out[w++] = (char)(0xC0 | (cp >> 6)), out[w++] = (char)(0x80 | (cp & 0x3F)); }
        else { if (w + 3 < cap) out[w++] = (char)(0xE0 | (cp >> 12)), out[w++] = (char)(0x80 | ((cp >> 6) & 0x3F)), out[w++] = (char)(0x80 | (cp & 0x3F)); }
      } else { if (w + 1 < cap) out[w++] = *p; }
    } else {
      if (w + 1 < cap) out[w++] = *p;
    }
    p++;
  }
  out[w] = 0;
  return true;
}

static bool gb_num(const char *j, const char *key, double *out) {
  const char *p = gb_find(j, key);
  if (!p || (*p != '-' && (*p < '0' || *p > '9'))) return false;
  *out = strtod(p, nullptr);
  return true;
}

static bool gb_bool(const char *j, const char *key, bool *out) {
  const char *p = gb_find(j, key);
  if (!p) return false;
  if (!strncmp(p, "true", 4) || *p == '1') return *out = true, true;
  if (!strncmp(p, "false", 5) || *p == '0') return *out = false, true;
  return false;
}

static bool gb_send_raw(const char *s, size_t n) {
  if (!gb_sub || bt_conn == BLE_HS_CONN_HANDLE_NONE || !gb_tx_h) return false;
  for (size_t off = 0; off < n; off += 20) {
    const size_t k = min<size_t>(20, n - off);
    if (ble_gatts_notify_custom(bt_conn, gb_tx_h, ble_hs_mbuf_from_flat(s + off, k)) != 0) return false;
    if (off + k < n) delay(15);
  }
  return true;
}

static bool gb_send_json(const char *json) {
  char buf[192];
  const int n = snprintf(buf, sizeof(buf), "\r\n%s\r\n", json);
  return n > 0 && gb_send_raw(buf, min<size_t>(n, sizeof(buf) - 1));
}

static bool gb_media_cmd(uint8_t c) {
  static const char *const CMD[7] = {"play", "pause", nullptr, "next", "previous", "volumeup", "volumedown"};
  if (c >= 7) return false;
  const char *act = c == AMS_TOGGLE ? (md.state == 1 ? "pause" : "play") : CMD[c];
  char b[64];
  snprintf(b, sizeof(b), "{\"t\":\"music\",\"n\":\"%s\"}", act);
  return gb_send_json(b);
}

static void gb_send_battery() {
  const OrioleBattery b = oriole_battery();
  const int pct = b.ok && b.percent >= 0 ? constrain(b.percent, 0, 100) : 100;
  char s[64];
  snprintf(s, sizeof(s), "{\"t\":\"status\",\"bat\":%d,\"chg\":%d}", pct, b.ok && b.charging ? 1 : 0);
  gb_send_json(s);
  gb_bat_at = millis();
}

static void gb_handshake() {
  gb_send_battery();
  delay(30);
  gb_send_json("{\"t\":\"ver\",\"fw\":\"2.2.3\",\"hw\":2}");
  LOG("bluetooth: Gadgetbridge ready\n");
}

static void gb_handle_json(const char *j) {
  if (!gb_str(j, "t", gb_rx.t, sizeof(gb_rx.t))) return;
  const char *t = gb_rx.t;
  LOG("gadgetbridge: %s\n", t);
  if (!strcmp(t, "notify") || !strcmp(t, "notify~")) {
    double id = 0;
    if (!gb_num(j, "id", &id)) id = millis();
    if (!gb_str(j, "src", gb_rx.src, sizeof(gb_rx.src)) || !gb_rx.src[0]) strlcpy(gb_rx.src, "Phone", sizeof(gb_rx.src));
    if (!gb_str(j, "title", gb_rx.title, sizeof(gb_rx.title)) || !gb_rx.title[0]) {
      if (!gb_str(j, "sender", gb_rx.title, sizeof(gb_rx.title)) || !gb_rx.title[0])
        strlcpy(gb_rx.title, gb_rx.src, sizeof(gb_rx.title));
    }
    if (!gb_str(j, "body", gb_rx.body, sizeof(gb_rx.body)) || !gb_rx.body[0])
      gb_str(j, "subject", gb_rx.body, sizeof(gb_rx.body));
    const uint8_t cat = (!strcasecmp(gb_rx.src, "Gmail") || !strcasecmp(gb_rx.src, "Mail")) ? 6 : 4;
    nt_push((uint32_t)id, cat, gb_rx.src, gb_rx.title, gb_rx.body, !strcmp(t, "notify~"));
  } else if (!strcmp(t, "notify-")) {
    double id = 0;
    if (gb_num(j, "id", &id)) nt_remove((uint32_t)id);
  } else if (!strcmp(t, "call")) {
    gb_str(j, "cmd", gb_rx.tmp, sizeof(gb_rx.tmp));
    if (!strcmp(gb_rx.tmp, "incoming") || !strcmp(gb_rx.tmp, "ringing")) {
      if (!gb_str(j, "name", gb_rx.title, sizeof(gb_rx.title)) || !gb_rx.title[0])
        if (!gb_str(j, "number", gb_rx.title, sizeof(gb_rx.title)) || !gb_rx.title[0])
          strlcpy(gb_rx.title, "Incoming call", sizeof(gb_rx.title));
      gb_str(j, "number", gb_rx.body, sizeof(gb_rx.body));
      call_set(true, 0xCA11, BT_PEER_GB, gb_rx.title, gb_rx.body);
      nt_push(0xCA11, 1, "Phone", gb_rx.title, gb_rx.body[0] ? gb_rx.body : "Incoming call", true);
    } else {
      call_set(false, 0, BT_PEER_NONE, "", "");
      nt_remove(0xCA11);
    }
  } else if (!strcmp(t, "find")) {
    bool on = true;
    gb_bool(j, "n", &on);
    find_me_on = on, find_me_ver++;
    if (on) oriole_wake_notify();
    LOG("gadgetbridge: find device %s\n", on ? "on" : "off");
  } else if (!strcmp(t, "musicinfo")) {
    char tr[96], ar[64], al[64];
    const bool has_tr = gb_str(j, "track", tr, sizeof(tr));
    const bool has_ar = gb_str(j, "artist", ar, sizeof(ar));
    const bool has_al = gb_str(j, "album", al, sizeof(al));
    double dur = -1;
    const bool has_d = gb_num(j, "dur", &dur);
    portENTER_CRITICAL(&md_mux);
    md.valid = true;
    if (!md.player[0]) strlcpy(md.player, "Music", sizeof(md.player));
    if (has_tr) strlcpy(md.title, tr, sizeof(md.title));
    if (has_ar) strlcpy(md.artist, ar, sizeof(md.artist));
    if (has_al) strlcpy(md.album, al, sizeof(md.album));
    if (has_d) md.duration = (float)fmax(0.0, dur);
    md_ver++;
    portEXIT_CRITICAL(&md_mux);
  } else if (!strcmp(t, "musicstate")) {
    gb_str(j, "state", gb_rx.tmp, sizeof(gb_rx.tmp));
    double pos = -1;
    const bool has_p = gb_num(j, "position", &pos);
    portENTER_CRITICAL(&md_mux);
    md.valid = true;
    md.state = !strcmp(gb_rx.tmp, "play") ? 1 : 0;
    md.rate = md.state == 1 ? 1.0f : 0.0f;
    if (has_p) md.elapsed = (float)fmax(0.0, pos);
    md.at_ms = millis();
    md_ver++;
    portEXIT_CRITICAL(&md_mux);
  } else if (!strcmp(t, "audio")) {
    double v = -1;
    if (gb_num(j, "v", &v) && v >= 0 && v <= 100) {
      portENTER_CRITICAL(&md_mux);
      md.valid = true, md.volume = (float)v / 100.0f, md_ver++;
      portEXIT_CRITICAL(&md_mux);
    }
  }
}

static void gb_line(const char *s) {
  while (*s && (uint8_t)*s <= 0x20) s++;  // strip \x10 (Ctrl+P), \x03, spaces
  if (!*s) return;
  if (const char *tz = strstr(s, "E.setTimeZone(")) {
    const float h = strtof(tz + 14, nullptr);
    if (h >= -12.0f && h <= 14.0f) {
      const int32_t off = (int32_t)lroundf(h * 3600.0f);
      net_set_auto_offset(off, true);
      LOG("bluetooth: timezone from Gadgetbridge, UTC%+.2g h\n", off / 3600.0f);
    }
  }
  if (const char *st = strstr(s, "setTime(")) {
    const double ep = strtod(st + 8, nullptr);
    if (ep > 1577836800.0) net_time_set((time_t)ep, "Gadgetbridge"), LOG("bluetooth: time from Gadgetbridge\n");
  }
  if (const char *gb = strstr(s, "GB(")) {
    const char *j = strchr(gb + 3, '{');
    if (j) gb_handle_json(j);
  }
}

static int gb_access(uint16_t, uint16_t, ble_gatt_access_ctxt *ctxt, void *) {
  if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) return 0;
  uint8_t b[256];
  const int n = min<int>(OS_MBUF_PKTLEN(ctxt->om), sizeof(b));
  if (n <= 0) return 0;
  os_mbuf_copydata(ctxt->om, 0, n, b);
  for (int i = 0; i < n; i++) {
    const char c = (char)b[i];
    if (c == '\n' || c == '\r') {
      if (gb_rx.len > 0) gb_rx.line[gb_rx.len] = 0, gb_line(gb_rx.line), gb_rx.len = 0;
    } else if (gb_rx.len + 1 < (int)sizeof(gb_rx.line)) {
      gb_rx.line[gb_rx.len++] = c;
    }
  }
  return 0;
}

static const ble_uuid16_t U_HID = BLE_UUID16_INIT(0x1812), U_INFO = BLE_UUID16_INIT(0x2A4A),
                          U_MAP = BLE_UUID16_INIT(0x2A4B), U_CP = BLE_UUID16_INIT(0x2A4C),
                          U_REP = BLE_UUID16_INIT(0x2A4D), U_MODE = BLE_UUID16_INIT(0x2A4E),
                          U_REF = BLE_UUID16_INIT(0x2908), U_DIS = BLE_UUID16_INIT(0x180A),
                          U_PNP = BLE_UUID16_INIT(0x2A50), U_MAKER = BLE_UUID16_INIT(0x2A29);
static ble_gatt_dsc_def HID_REP_DSC[] = {{(const ble_uuid_t *)&U_REF, BLE_ATT_F_READ, 0, hid_access, (void *)4}, {}};
static ble_gatt_chr_def HID_CHRS[] = {
    {(const ble_uuid_t *)&U_INFO, hid_access, (void *)1, nullptr, BLE_GATT_CHR_F_READ},
    {(const ble_uuid_t *)&U_MAP, hid_access, (void *)2, nullptr, BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC},
    {(const ble_uuid_t *)&U_CP, hid_access, (void *)0, nullptr, BLE_GATT_CHR_F_WRITE_NO_RSP},
    {(const ble_uuid_t *)&U_REP, hid_access, (void *)3, HID_REP_DSC,
     BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY | BLE_GATT_CHR_F_READ_ENC, 0, &hid_report_h},
    {(const ble_uuid_t *)&U_MODE, hid_access, (void *)5, nullptr, BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE_NO_RSP},
    {}};
static ble_gatt_chr_def DIS_CHRS[] = {{(const ble_uuid_t *)&U_PNP, hid_access, (void *)6, nullptr, BLE_GATT_CHR_F_READ},
                                      {(const ble_uuid_t *)&U_MAKER, hid_access, (void *)7, nullptr, BLE_GATT_CHR_F_READ},
                                      {}};
static ble_gatt_chr_def NUS_CHRS[] = {
    {(const ble_uuid_t *)&NUS_RX, gb_access, nullptr, nullptr, BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP},
    {(const ble_uuid_t *)&NUS_TX, gb_access, nullptr, nullptr, BLE_GATT_CHR_F_NOTIFY, 0, &gb_tx_h},
    {}};
static const ble_gatt_svc_def GATT_SVCS_IOS[] = {
    {BLE_GATT_SVC_TYPE_PRIMARY, (const ble_uuid_t *)&U_HID, nullptr, HID_CHRS},
    {BLE_GATT_SVC_TYPE_PRIMARY, (const ble_uuid_t *)&U_DIS, nullptr, DIS_CHRS},
    {}};
static const ble_gatt_svc_def GATT_SVCS_GB[] = {
    {BLE_GATT_SVC_TYPE_PRIMARY, (const ble_uuid_t *)&U_HID, nullptr, HID_CHRS},
    {BLE_GATT_SVC_TYPE_PRIMARY, (const ble_uuid_t *)&U_DIS, nullptr, DIS_CHRS},
    {BLE_GATT_SVC_TYPE_PRIMARY, (const ble_uuid_t *)&NUS_SVC, nullptr, NUS_CHRS},
    {}};

static bool hid_press(uint8_t mask) {  // press consumer control bitmask for 80 ms, then release
  if (!hid_ready || bt_conn == BLE_HS_CONN_HANDLE_NONE) return false;
  for (uint8_t v : {mask, (uint8_t)0}) {
    hid_report = v;
    ble_gatts_notify_custom(bt_conn, hid_report_h, ble_hs_mbuf_from_flat(&hid_report, 1));
    if (v) delay(80);
  }
  return true;
}

// ---------- Connection ----------
static void bt_advertise(bool slow = false);
static const char *bt_dev_name() {
  return cfg.bt_gb ? "Bangle.js Oriole" : "Oriole";
}

static int bt_gap(ble_gap_event *ev, void *) {
  switch (ev->type) {
    case BLE_GAP_EVENT_CONNECT: {
      // A bonded phone may encrypt before this event is handled (ENC_CHANGE first): then all is under way already
      if (ev->connect.status) return bt_advertise(false), 0;
      bt_conn = ev->connect.conn_handle;
      bt_adv_slow = false, bt_lp_sent = false, bt_lp_at = millis() + 6000;
      esp_ble_tx_power_set(ESP_BLE_PWR_TYPE_CONN_HDL0, ESP_PWR_LVL_P3);
      ble_gap_conn_desc d;
      const bool have_d = !ble_gap_conn_find(bt_conn, &d);
      if (have_d) LOG("bluetooth: connected (%02x:%02x, enc=%d)\n", d.peer_ota_addr.val[1], d.peer_ota_addr.val[0], d.sec_state.encrypted);
      else LOG("bluetooth: connected\n");
      if (have_d && d.sec_state.encrypted) break;
      if (bt_state < BT_CONN || bt_state == BT_PAUSED) bt_state = BT_CONN;
      if (!cfg.bt_gb) ble_gap_security_initiate(bt_conn);  // iPhone: ANCS needs an encrypted link right away
      break;
    }
    case BLE_GAP_EVENT_DISCONNECT:
      LOG("bluetooth: disconnected (%d)\n", ev->disconnect.reason);
      bt_conn = BLE_HS_CONN_HANDLE_NONE, an_busy = false, am_lost(), hid_ready = false, bas_level = 0;
      bt_lp_at = 0, bt_lp_sent = false, bt_adv_slow = false;
      gb_sub = false, gb_info_at = 0, gb_bat_at = 0, gb_rx.len = 0, bt_peer = BT_PEER_NONE;
      find_phone_on = false, find_phone_req = 0, gb_call_act = 0;
      call_set(false, 0, BT_PEER_NONE, "", "");
      if (bt_state != BT_OFF && bt_state != BT_PAUSED) bt_advertise(false);  // not while it is being stopped
      break;
    case BLE_GAP_EVENT_ENC_CHANGE:
      if (ev->enc_change.status) return LOG("bluetooth: pairing failed (%d)\n", ev->enc_change.status), 0;
      bt_conn = ev->enc_change.conn_handle;
      if (!gb_sub) bt_state = BT_SECURE;
      an_ns = an_cp = an_ds = an_ns_cccd = an_ds_cccd = 0, an_busy = false, an_qh = an_qt = 0, an_dh = an_dt;  // UIDs are per connection: no clears carried over
      LOG("bluetooth: encrypted\n");
      if (!cfg.bt_gb && !gb_sub) ble_gattc_disc_svc_by_uuid(bt_conn, &ANCS_SVC.u, an_svc, nullptr);
      break;
    case BLE_GAP_EVENT_REPEAT_PAIRING: {  // the phone forgot us and pairs again: drop the old bond
      ble_gap_conn_desc d;
      if (!ble_gap_conn_find(ev->repeat_pairing.conn_handle, &d)) ble_store_util_delete_peer(&d.peer_id_addr);
      return BLE_GAP_REPEAT_PAIRING_RETRY;
    }
    case BLE_GAP_EVENT_NOTIFY_RX: {
      uint8_t b[256];
      const int n = min<int>(OS_MBUF_PKTLEN(ev->notify_rx.om), sizeof(b));
      os_mbuf_copydata(ev->notify_rx.om, 0, n, b);
      if (ev->notify_rx.attr_handle == an_ns) an_source(b, n);
      else if (ev->notify_rx.attr_handle == an_ds) an_data(b, n);
      else if (ev->notify_rx.attr_handle == am_eu) am_update(b, n);
      break;
    }
    case BLE_GAP_EVENT_SUBSCRIBE:
      if (hid_report_h && ev->subscribe.attr_handle == hid_report_h) {
        hid_ready = ev->subscribe.cur_notify;
        LOG("bluetooth: HID remote %s\n", hid_ready ? "ready" : "off");
      } else if (gb_tx_h && ev->subscribe.attr_handle == gb_tx_h) {
        gb_sub = ev->subscribe.cur_notify;
        if (gb_sub) {
          bt_peer = BT_PEER_GB, bt_state = BT_READY, gb_info_at = millis() + 1500;
          if (!bt_lp_sent) bt_lp_at = millis() + 4000;
          portENTER_CRITICAL(&md_mux);
          md.valid = true, md.volume = -1, md_ver++;
          portEXIT_CRITICAL(&md_mux);
        }
        LOG("bluetooth: Gadgetbridge %s\n", gb_sub ? "subscribed" : "unsubscribed");
      }
      break;
    case BLE_GAP_EVENT_CONN_UPDATE: {
      ble_gap_conn_desc d;
      if (!ev->conn_update.status && !ble_gap_conn_find(ev->conn_update.conn_handle, &d))
        LOG("bluetooth: conn params %.1f ms, latency %u, timeout %u ms\n", d.conn_itvl * 1.25f,
            (unsigned)d.conn_latency, (unsigned)(d.supervision_timeout * 10));
      break;
    }
    case BLE_GAP_EVENT_ADV_COMPLETE:
      if (bt_state == BT_ADV) bt_advertise(true);  // fast 60 s done -> drop to low-power 1 s advertising
      break;
  }
  return 0;
}

static void bt_advertise(bool slow) {
  if (bt_conn != BLE_HS_CONN_HANDLE_NONE) return;
  const char *name = bt_dev_name();
  ble_hs_adv_fields f = {};
  f.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
  f.appearance = 0x00C0, f.appearance_is_present = 1;
  ble_hs_adv_fields r = {};
  r.name = (const uint8_t *)name, r.name_len = strlen(name), r.name_is_complete = 1;
  if (cfg.bt_gb) {  // Gadgetbridge mode: NUS in adv (25 B), "Bangle.js Oriole" in scan response (18 B)
    f.uuids128 = &NUS_SVC, f.num_uuids128 = 1, f.uuids128_is_complete = 1;
  } else {          // iPhone mode (exact v2.1.0 adv): ANCS sol in adv (25 B), "Oriole" in scan response (8 B)
    f.sol_uuids128 = &ANCS_SVC, f.sol_num_uuids128 = 1;
  }
  const int e1 = ble_gap_adv_set_fields(&f);
  const int e2 = ble_gap_adv_rsp_set_fields(&r);
  if (e1 || e2) LOG("bluetooth: adv fields failed (%d, %d)\n", e1, e2);
  ble_gap_adv_params p = {};
  p.conn_mode = BLE_GAP_CONN_MODE_UND, p.disc_mode = BLE_GAP_DISC_MODE_GEN;
  // Fast 300–400 ms for 60 s after boot/disconnect, then slow ~1.0–1.3 s (Apple ADG low-power tier)
  p.itvl_min = BLE_GAP_ADV_ITVL_MS(slow ? 1022 : 300);
  p.itvl_max = BLE_GAP_ADV_ITVL_MS(slow ? 1285 : 400);
  bt_adv_slow = slow;
  if (!ble_gap_adv_start(bt_addr_type, nullptr, slow ? BLE_HS_FOREVER : 60000, &p, bt_gap, nullptr)) bt_state = BT_ADV;
}

static void bt_on_sync() {
  ble_hs_id_infer_auto(0, &bt_addr_type);
  if (cfg.bt_on && !bt_night_pause) bt_advertise(false);
}

static void bt_host_task(void *) {
  nimble_port_run();
  nimble_port_freertos_deinit();
}

static void bt_nvs_wipe() {  // ble_store_clear() skips RPA/CSFC records in ESP-IDF NimBLE; erase the NVS namespace directly
  nvs_handle_t h;
  if (nvs_open("nimble_bond", NVS_READWRITE, &h) == ESP_OK) {
    nvs_erase_all(h);
    nvs_commit(h);
    nvs_close(h);
  }
}

static void bt_start() {  // the net task
  const bool forget = bt_forget_req;
  if (forget) bt_forget_req = false, bt_nvs_wipe();
  const size_t before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  // Configure controller with modem sleep (MAIN_XTAL) and +3 dBm TX power (instead of +9 dBm default)
  esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
  bt_cfg.sleep_mode = ESP_BT_SLEEP_MODE_1;
  bt_cfg.sleep_clock = ESP_BT_SLEEP_CLOCK_MAIN_XTAL;
  bt_cfg.txpwr_dft = ESP_PWR_LVL_P3;
  if (esp_bt_controller_init(&bt_cfg) != ESP_OK) return LOG("bluetooth: ctrl init failed\n");
  if (esp_bt_controller_enable(ESP_BT_MODE_BLE) != ESP_OK) {
    esp_bt_controller_deinit();
    return LOG("bluetooth: ctrl enable failed\n");
  }
  const esp_err_t slp_err = esp_bt_sleep_enable();
  esp_ble_tx_power_set(ESP_BLE_PWR_TYPE_DEFAULT, ESP_PWR_LVL_P3);
  esp_ble_tx_power_set(ESP_BLE_PWR_TYPE_ADV, ESP_PWR_LVL_N0);  // 0 dBm advertising
  if (esp_nimble_init() != ESP_OK) {
    esp_bt_sleep_disable();
    esp_bt_controller_disable();
    esp_bt_controller_deinit();
    return LOG("bluetooth: could not start\n");
  }
  ble_hs_cfg.sync_cb = bt_on_sync, ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
  ble_hs_cfg.sm_io_cap = BLE_HS_IO_NO_INPUT_OUTPUT, ble_hs_cfg.sm_bonding = 1, ble_hs_cfg.sm_sc = 1;
  ble_hs_cfg.sm_our_key_dist = ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
  ble_svc_gap_init(), ble_svc_gatt_init();
  hid_report_h = 0, gb_tx_h = 0;
  const ble_gatt_svc_def *svcs = cfg.bt_gb ? GATT_SVCS_GB : GATT_SVCS_IOS;
  if (ble_gatts_count_cfg(svcs) || ble_gatts_add_svcs(svcs)) LOG("bluetooth: GATT services failed\n");
  ble_svc_gap_device_name_set(bt_dev_name());
  ble_svc_gap_device_appearance_set(0x00C0);
  ble_store_config_init();
  if (forget) ble_store_clear(), LOG("bluetooth: phone forgotten\n");
  nimble_port_freertos_init(bt_host_task);
  bt_inited = true;
  LOG("bluetooth: on as \"%s\" (modem sleep %s, %u KB internal)\n", bt_dev_name(),
      slp_err == ESP_OK ? "on" : "off",
      (unsigned)((before - heap_caps_get_free_size(MALLOC_CAP_INTERNAL)) / 1024));
}

static void bt_stop(uint8_t why) {  // the net task: everything freed (BT_PAUSED — Wi-Fi/night, BT_OFF — Settings)
  bt_state = why;
  if (bt_conn != BLE_HS_CONN_HANDLE_NONE) ble_gap_terminate(bt_conn, BLE_ERR_REM_USER_CONN_TERM), delay(150);
  ble_gap_adv_stop();
  nimble_port_stop();
  esp_bt_sleep_disable();
  nimble_port_deinit();
  bt_inited = false, bt_conn = BLE_HS_CONN_HANDLE_NONE, an_busy = false, bt_state = why;
  bt_lp_at = 0, bt_lp_sent = false, bt_adv_slow = false;
  hid_ready = false, bas_level = 0;
  gb_sub = false, gb_info_at = 0, gb_bat_at = 0, gb_rx.len = 0, bt_peer = BT_PEER_NONE;
  find_phone_on = false, find_phone_req = 0, gb_call_act = 0;
  call_set(false, 0, BT_PEER_NONE, "", "");
  am_lost();
  if (oriole_clock_valid()) {
    const time_t t = time(nullptr);
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(bt_down, sizeof(bt_down), "%Y%m%dT%H%M%S", &tm);
  }
  LOG("bluetooth: %s\n", why == BT_PAUSED ? (bt_night_pause ? "paused for Night mode" : "paused for Wi-Fi") : "off");
}

// From the net task, every round: Bluetooth runs when it is on in Settings, not paused for Night mode, and Wi-Fi is off
static void bt_radio(bool wifi) {
  const bool want_bt = cfg.bt_on && !bt_night_pause;
  const bool want = want_bt && !wifi;
  if (want_bt != bt_held) bt_held = want_bt, oriole_stay_awake(bt_held);  // released during Night Mode -> true light sleep
  if (want && !bt_inited) bt_restart_req = false, bt_start();
  else if (!want && bt_inited) bt_stop((wifi || bt_night_pause) && cfg.bt_on ? BT_PAUSED : BT_OFF);
  else if (!want && bt_state != ((wifi || bt_night_pause) && cfg.bt_on ? BT_PAUSED : BT_OFF))
    bt_state = (wifi || bt_night_pause) && cfg.bt_on ? BT_PAUSED : BT_OFF;
  if (want && (bt_forget_req || bt_restart_req)) {  // forget or name changed: restart cleanly
    bt_restart_req = false;
    bt_stop(BT_OFF);
    bt_start();
  }
}

static void bt_set_night_pause(bool on) {  // power.h: pause BLE during Night Mode idle for true light sleep
  if (bt_night_pause == on) return;
  bt_night_pause = on;
  if (net_task_h) xTaskNotifyGive(net_task_h);
}

static void bt_forget() {  // the bond goes; the phone must forget "Oriole" too, then pair again
  bt_forget_req = true;
  if (net_task_h) xTaskNotifyGive(net_task_h);
}

static void bt_apply() {  // the bt_on setting changed (cfg_changed, loop): the net task applies it
  if (net_task_h) xTaskNotifyGive(net_task_h);
}

static void bt_restart() {  // bt_gb toggled: restart advertising with the new name
  bt_restart_req = true;
  if (net_task_h) xTaskNotifyGive(net_task_h);
}

static void bt_poll() {  // from loop(): timeouts, queued clears, call actions, find phone, battery refresh, Gadgetbridge handshake
  if (an_busy && millis() - an_busy_at > 4000) an_busy = false, an_len = 0, an_next();
  if (bt_peer == BT_PEER_IOS && !an_busy && an_dh != an_dt) an_next();  // clear or call action on iOS (ANCS)
  if (bt_peer == BT_PEER_GB && gb_sub && an_dh != an_dt) {              // a clear from the device (Gadgetbridge)
    const uint32_t u = an_dq[an_dh].uid;
    an_dh = (an_dh + 1) % AN_DQ;
    char b[64];
    snprintf(b, sizeof(b), "{\"t\":\"notify\",\"n\":\"DISMISS\",\"id\":%lu}", (unsigned long)u);
    gb_send_json(b);
  }
  if (gb_call_act) {
    const int8_t act = gb_call_act;
    gb_call_act = 0;
    if (bt_peer == BT_PEER_GB && gb_sub)
      gb_send_json(act > 0 ? "{\"t\":\"call\",\"n\":\"ACCEPT\"}" : "{\"t\":\"call\",\"n\":\"REJECT\"}");
  }
  if (find_phone_req) {
    const int8_t req = find_phone_req;
    find_phone_req = 0;
    if (bt_peer == BT_PEER_GB && gb_sub)
      gb_send_json(req > 0 ? "{\"t\":\"findPhone\",\"n\":true}" : "{\"t\":\"findPhone\",\"n\":false}");
  }
  if (bas_level && bt_conn != BLE_HS_CONN_HANDLE_NONE && millis() - bas_at > 600000)  // iOS BAS battery refresh
    bas_at = millis(), ble_gattc_read(bt_conn, bas_level, bas_got, nullptr);
  if (bt_conn != BLE_HS_CONN_HANDLE_NONE && !bt_lp_sent && bt_lp_at && (int32_t)(millis() - bt_lp_at) >= 0) {
    // Request Apple ADG & Android compliant low-power connection params (75–120 ms, slave latency 6 -> ~0.84 s idle wake)
    ble_gap_upd_params up = {};
    up.itvl_min = 60, up.itvl_max = 96, up.latency = 6, up.supervision_timeout = 500;
    ble_gap_update_params(bt_conn, &up);
    bt_lp_sent = true, bt_lp_at = 0;
  }
  if (gb_sub && gb_info_at && (int32_t)(millis() - gb_info_at) >= 0) gb_info_at = 0, gb_handshake();
  if (gb_sub && gb_bat_at && millis() - gb_bat_at > 600000) gb_send_battery();
}
