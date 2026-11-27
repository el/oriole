// ancs.h — Phone link over Bluetooth LE:
//   - iPhone: native Apple ANCS (notifications + remote clear), AMS (media), CTS (time + zone), BAS (battery), no app.
//   - Android: Chronos companion app over Nordic UART Service (notifications, media, time, battery, camera).
//   - Both: BLE HID Consumer Control (Camera shutter via Volume Up, plus fallback media remote keys).
//
// The device advertises as "Oriole" with ANCS solicitation + HID in the adv packet and the Chronos NUS UUID in the scan
// response. Pair once in iPhone Settings -> Bluetooth, or connect from the Chronos app on Android.
//
// NimBLE runs in its own task (core 0); everything it touches here is copied under nt_mux / md_mux.
// Memory: Bluetooth takes 72 KB of internal RAM and Wi-Fi about as much — together they do not fit. So they take turns
// in the net task (bt_radio): Wi-Fi comes on only when needed, Bluetooth stops and gives its memory back, then restarts
// when Wi-Fi is off and the phone reconnects automatically.
// Included from Oriole.ino after power.h.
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

enum : uint8_t { BT_OFF, BT_ADV, BT_CONN, BT_SECURE, BT_READY, BT_NO_ANCS, BT_PAUSED };
static const char *const BT_NAME[] = {"off", "advertising", "connected", "encrypted", "ready", "no ANCS", "paused"};
enum : uint8_t { BT_PEER_NONE, BT_PEER_IOS, BT_PEER_CHRONOS };
static volatile uint8_t bt_peer = BT_PEER_NONE;
static char bt_down[16];          // when Bluetooth last stopped, as ANCS dates are ("20261126T213245", local time)
static volatile bool bt_forget_req;
static volatile uint8_t bt_state = BT_OFF;
static volatile bool bt_inited;
static bool bt_held;
static uint16_t bt_conn = BLE_HS_CONN_HANDLE_NONE;
static uint8_t bt_addr_type;
static volatile bool cs_sub;      // Chronos NUS TX subscribed (Android companion)
static volatile uint32_t bt_sec_at;  // delayed security_initiate: gives Chronos time to subscribe without forcing pairing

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
}

static void an_store(const char *app_id, const char *title, const char *msg, const char *date) {
  const bool quiet = an_cur.quiet || (an_cur.pre && (!bt_down[0] || strcmp(date, bt_down) <= 0));
  char app[24];
  nt_app_name(app_id, app, sizeof(app));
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

// Cleared on the watch: also cleared on the iPhone (ANCS Perform Notification Action, Negative), or the iPhone sends
// it again on the next connection (it sends its whole list then). One control point write at a time: an_next
#define AN_DQ 24
static uint32_t an_dq[AN_DQ];
static volatile int an_dh, an_dt;
static portMUX_TYPE an_mux = portMUX_INITIALIZER_UNLOCKED;  // an_next runs in NimBLE's task and in loop() (bt_poll)

static void nt_clear(uint32_t uid, uint8_t cat) {  // the frame task: gone here at once, on iPhone soon (ANCS)
  nt_remove(uid);
  if (cat == 1 || bt_peer != BT_PEER_IOS) return;  // an incoming call: Negative would decline it; Chronos clears locally
  const int nx = (an_dt + 1) % AN_DQ;
  if (nx != an_dh) an_dq[an_dt] = uid, an_dt = nx;
}

static int an_acted(uint16_t, const ble_gatt_error *e, ble_gatt_attr *, void *) {
  if (e->status) LOG("bluetooth: clear on the phone failed (%d)\n", e->status);
  an_busy = false;
  an_next();
  return 0;
}

static void an_next() {  // a clear to send, or the next queued notification's attributes
  if (!an_cp || bt_conn == BLE_HS_CONN_HANDLE_NONE) return;
  portENTER_CRITICAL(&an_mux);
  const bool go = !an_busy && (an_dh != an_dt || an_qh != an_qt);
  if (go) an_busy = true;
  portEXIT_CRITICAL(&an_mux);
  if (!go) return;
  an_busy_at = millis(), an_len = 0;
  if (an_dh != an_dt) {
    const uint32_t u = an_dq[an_dh];
    an_dh = (an_dh + 1) % AN_DQ;
    const uint8_t cmd[] = {2, (uint8_t)u, (uint8_t)(u >> 8), (uint8_t)(u >> 16), (uint8_t)(u >> 24), 1};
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
  if (d[0] == 2) return nt_remove(uid);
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
    if (!cs_sub) bt_state = BT_NO_ANCS;
    LOG("bluetooth: no ANCS (%s)\n", cs_sub ? "Chronos active" : "Android without Chronos, or not paired");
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

static bool cs_media_cmd(uint8_t c);
static bool hid_press(uint8_t mask = 1);

static bool ams_cmd(uint8_t c) {  // the Music screen's buttons (any task: NimBLE locks itself)
  if (!bt_inited || bt_conn == BLE_HS_CONN_HANDLE_NONE) return false;
  if (bt_peer == BT_PEER_IOS && am_rc) return ble_gattc_write_flat(bt_conn, am_rc, &c, 1, nullptr, nullptr) == 0;
  if (cs_sub) return cs_media_cmd(c);
  static const uint8_t HID_M[7] = {4, 4, 4, 8, 16, 1, 2};  // play, pause, toggle, next, prev, vol+, vol-
  return c < 7 ? hid_press(HID_M[c]) : false;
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

// ---------- The phone's battery (BAS 0x180F on iOS; Chronos 0x91 on Android) ----------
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
}

// ---------- Camera & media remote: BLE HID Consumer Control (0x1812) ----------
// 1-byte input report: bit 0 Vol+ (Camera shutter), bit 1 Vol-, bit 2 Play/Pause, bit 3 Next, bit 4 Previous.
// Works natively on iPhone and Android (even without the Chronos app).
static const uint8_t HID_MAP[] = {0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01, 0x85, 0x01, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01,
                                  0x95, 0x05, 0x09, 0xE9, 0x09, 0xEA, 0x09, 0xCD, 0x09, 0xB5, 0x09, 0xB6, 0x81, 0x02,
                                  0x95, 0x03, 0x81, 0x03, 0xC0};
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

// ---------- Chronos companion protocol over Nordic UART Service (Android: Chronos app on Google Play) ----------
// Service 6e400001-b5a3-f393-e0a9-e50e24dcca9e, RX 6e400002 (write), TX 6e400003 (notify).
// Packets start with [0xAB, lenHi, lenLo, 0xFF|0xFE, cmd, ...]; longer payloads arrive in 20-byte chunks [seq, 19 B].
static const ble_uuid128_t CS_SVC =
    BLE_UUID128_INIT(0x9E, 0xCA, 0xDC, 0x24, 0x0E, 0xE5, 0xA9, 0xE0, 0x93, 0xF3, 0xA3, 0xB5, 0x01, 0x00, 0x40, 0x6E);
static const ble_uuid128_t CS_RX =
    BLE_UUID128_INIT(0x9E, 0xCA, 0xDC, 0x24, 0x0E, 0xE5, 0xA9, 0xE0, 0x93, 0xF3, 0xA3, 0xB5, 0x02, 0x00, 0x40, 0x6E);
static const ble_uuid128_t CS_TX =
    BLE_UUID128_INIT(0x9E, 0xCA, 0xDC, 0x24, 0x0E, 0xE5, 0xA9, 0xE0, 0x93, 0xF3, 0xA3, 0xB5, 0x03, 0x00, 0x40, 0x6E);
static uint16_t cs_tx_h;
static volatile bool cs_cam_ready, cs_send_esp;
static volatile uint32_t cs_info_at, cs_bat_at;
static uint32_t cs_uid, cs_call_uid;
struct CsRx {
  uint8_t data[512];
  int len;
  char text[NT_MSG], title[NT_TITLE], msg[NT_MSG];
};
static CsRx &cs_rx = psram_new<CsRx>();

static const char *cs_app_name(uint8_t id) {
  switch (id) {
    case 0x01: return "Phone";
    case 0x03: return "Messages";
    case 0x04: return "Mail";
    case 0x07: return "QQ";
    case 0x08: return "Skype";
    case 0x09: return "WeChat";
    case 0x0A: return "WhatsApp";
    case 0x0B: return "Gmail";
    case 0x0E: return "Line";
    case 0x0F: return "X";
    case 0x10: return "Facebook";
    case 0x11: return "Messenger";
    case 0x12: return "Instagram";
    case 0x13: return "Weibo";
    case 0x14: return "KakaoTalk";
    case 0x16: return "Viber";
    case 0x17: return "VK";
    case 0x18: return "Telegram";
    case 0x1B: return "DingTalk";
    case 0x20: return "WhatsApp";
    case 0xC0: return "Chronos";
    default: return "Message";
  }
}

static bool cs_send(const uint8_t *d, size_t n) {  // notify on CS_TX; chunks >20 B match ChronosESP32
  if (!cs_sub || bt_conn == BLE_HS_CONN_HANDLE_NONE || !cs_tx_h) return false;
  if (n <= 20) return ble_gatts_notify_custom(bt_conn, cs_tx_h, ble_hs_mbuf_from_flat(d, n)) == 0;
  if (ble_gatts_notify_custom(bt_conn, cs_tx_h, ble_hs_mbuf_from_flat(d, 20)) != 0) return false;
  delay(20);
  uint8_t seq = 0, ch[20];
  for (size_t off = 20; off < n; off += 19) {
    const size_t k = min<size_t>(19, n - off);
    ch[0] = seq++;
    memcpy(ch + 1, d + off, k);
    if (ble_gatts_notify_custom(bt_conn, cs_tx_h, ble_hs_mbuf_from_flat(ch, k + 1)) != 0) return false;
    delay(20);
  }
  return true;
}

static bool cs_media_cmd(uint8_t c) {
  static const uint8_t HI[7] = {0x9D, 0x9D, 0x99, 0x9D, 0x9D, 0x99, 0x99};
  static const uint8_t LO[7] = {0x00, 0x01, 0x00, 0x03, 0x02, 0xA1, 0xA2};
  if (c >= 7) return false;
  const uint8_t cmd[] = {0xAB, 0x00, 0x04, 0xFF, HI[c], 0x80, LO[c]};
  return cs_send(cmd, sizeof(cmd));
}

static void cs_send_battery() {
  const OrioleBattery b = oriole_battery();
  const uint8_t pct = b.ok && b.percent >= 0 ? (uint8_t)constrain(b.percent, 0, 100) : 100;
  const uint8_t cmd[] = {0xAB, 0x00, 0x05, 0xFF, 0x91, 0x80, (uint8_t)(b.ok && b.charging ? 1 : 0), pct};
  cs_send(cmd, sizeof(cmd));
  cs_bat_at = millis();
}

static void cs_handshake() {  // sent ~2 s after Chronos subscribes: device info (466x466 AMOLED = 0x82), battery, phone battery
  static const uint8_t info[] = {0xAB, 0x00, 0x11, 0xFF, 0x92, 0xC0, 1, 91, 0x00, 0xFB,
                                 0x1E, 0x40, 0xC0, 0x0E, 0x32, 0x28, 0x00, 0xE2, 0x82, 0x80};
  static const uint8_t pbat[] = {0xAB, 0x00, 0x04, 0xFE, 0x91, 0x80, 0x01};
  static const uint8_t sync[] = {0xAB, 0x00, 0x03, 0xFE, 0x23, 0x80};
  cs_send(info, sizeof(info)), delay(30);
  cs_send_battery(), delay(30);
  cs_send(pbat, sizeof(pbat)), delay(30);
  cs_send(sync, sizeof(sync));
  LOG("bluetooth: Chronos ready\n");
}

static void cs_dispatch() {
  const uint8_t *d = cs_rx.data;
  const int len = cs_rx.len;
  if (len < 6 || d[0] != 0xAB) return;
  LOG("chronos: cmd 0x%02x (0x%02x, %d B)\n", d[4], d[3], len);
  switch (d[4]) {
    case 0x72: {  // notification or incoming call
      if (len < 8) break;
      const uint8_t icon = d[6], st = d[7];
      const int n = min(len - 8, (int)sizeof(cs_rx.text) - 1);
      memcpy(cs_rx.text, d + 8, n), cs_rx.text[n] = 0;
      if (icon == 0x01) {  // incoming call
        cs_call_uid = ++cs_uid;
        nt_push(cs_call_uid, 1, "Phone", cs_rx.text[0] ? cs_rx.text : "Incoming call", "Incoming call", false);
        break;
      }
      if (icon == 0x02) {  // call ended
        if (cs_call_uid) nt_remove(cs_call_uid), cs_call_uid = 0;
        break;
      }
      if (st == 0x02) {
        const char *app = cs_app_name(icon);
        const char *colon = strchr(cs_rx.text, ':'), *nl = strchr(cs_rx.text, '\n');
        if (colon && colon - cs_rx.text < 30 && (!nl || nl > colon)) {
          const size_t tl = min<size_t>((size_t)(colon - cs_rx.text), NT_TITLE - 1);
          memcpy(cs_rx.title, cs_rx.text, tl), cs_rx.title[tl] = 0;
          const char *m = colon + 1;
          while (*m == ' ') m++;
          strlcpy(cs_rx.msg, m, NT_MSG);
        } else {
          strlcpy(cs_rx.title, app, NT_TITLE), strlcpy(cs_rx.msg, cs_rx.text, NT_MSG);
        }
        const uint8_t cat = icon == 0x04 || icon == 0x0B ? 6 : 4;
        nt_push(++cs_uid, cat, app, cs_rx.title, cs_rx.msg, false);
      }
      break;
    }
    case 0x79:  // camera remote ready state
      if (len >= 7) cs_cam_ready = d[6] == 1;
      break;
    case 0x91:  // phone battery (0xFE)
      if (d[3] == 0xFE && len >= 8 && d[7] <= 100) {
        phone_batt = d[7];
        LOG("bluetooth: phone battery %d%% (Chronos)\n", phone_batt);
      }
      break;
    case 0x93: {  // local date & time from Chronos: [7..8]=year, [9]=mon, [10]=day, [11]=h, [12]=m, [13]=s
      if (len < 14) break;
      const int y = (d[7] << 8) | d[8], mon = d[9], day = d[10], hr = d[11], mn = d[12], sc = d[13];
      if (y < 2020 || mon < 1 || mon > 12 || day < 1 || day > 31 || hr > 23 || mn > 59 || sc > 59) break;
      const int64_t local = ct_days(y, mon, day) * 86400 + hr * 3600 + mn * 60 + sc;
      if (oriole_clock_valid()) {  // derive the phone's UTC offset from the known UTC clock (rounded to 15 min)
        const int64_t diff = local - (int64_t)time(nullptr);
        const int32_t off = (int32_t)((diff + (diff >= 0 ? 450 : -450)) / 900) * 900;
        if (off >= -12 * 3600 && off <= 14 * 3600) {
          net_set_auto_offset(off, true);
          net_time_set((time_t)(local - off), "Chronos");
          LOG("bluetooth: time from Chronos, UTC%+.2g h\n", off / 3600.0f);
          break;
        }
      }
      struct tm tm = {};
      tm.tm_year = y - 1900, tm.tm_mon = mon - 1, tm.tm_mday = day, tm.tm_hour = hr, tm.tm_min = mn, tm.tm_sec = sc;
      tm.tm_isdst = -1;
      const time_t t = mktime(&tm);
      if (t > 1577836800) net_time_set(t, "Chronos"), LOG("bluetooth: time from Chronos\n");
      break;
    }
    case 0x9D: {  // music metadata (0xFE): 0x80 state+app, 0x81 title, 0x82 artist
      if (d[3] != 0xFE || len < 7) break;
      auto copy_z = [&](int off, char *out, size_t cap) {
        size_t i = 0;
        while (off + (int)i < len && d[off + i] && i + 1 < cap) out[i] = (char)d[off + i], i++;
        out[i] = 0;
      };
      portENTER_CRITICAL(&md_mux);
      md.valid = true, md.duration = 0, md.volume = -1;
      if (d[5] == 0x80 && len >= 14) md.state = d[6], copy_z(13, md.player, sizeof(md.player));
      else if (d[5] == 0x81) copy_z(7, md.title, sizeof(md.title));
      else if (d[5] == 0x82) copy_z(7, md.artist, sizeof(md.artist));
      md_ver++;
      portEXIT_CRITICAL(&md_mux);
      break;
    }
    case 0xCA:
      if (d[3] == 0xFE) cs_send_esp = true;
      break;
  }
}

static int cs_access(uint16_t, uint16_t, ble_gatt_access_ctxt *ctxt, void *) {
  if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) return 0;
  uint8_t b[256];
  const int n = min<int>(OS_MBUF_PKTLEN(ctxt->om), sizeof(b));
  if (n <= 0) return 0;
  os_mbuf_copydata(ctxt->om, 0, n, b);
  if (n >= 4 && (b[0] == 0xAB || b[0] == 0xEA) && (b[3] == 0xFE || b[3] == 0xFF)) {
    cs_rx.len = min((b[1] << 8 | b[2]) + 3, (int)sizeof(cs_rx.data));
    const int k = min(n, (int)sizeof(cs_rx.data));
    memcpy(cs_rx.data, b, k);
    if (cs_rx.len <= k) cs_dispatch(), cs_rx.len = 0;
  } else if (cs_rx.len > 0 && n >= 2) {
    const int j = 20 + b[0] * 19;
    if (j < (int)sizeof(cs_rx.data)) {
      const int k = min(n - 1, (int)sizeof(cs_rx.data) - j);
      memcpy(cs_rx.data + j, b + 1, k);
      if (j + k >= cs_rx.len) cs_dispatch(), cs_rx.len = 0;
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
static ble_gatt_chr_def CS_CHRS[] = {
    {(const ble_uuid_t *)&CS_RX, cs_access, nullptr, nullptr, BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP},
    {(const ble_uuid_t *)&CS_TX, cs_access, nullptr, nullptr, BLE_GATT_CHR_F_NOTIFY, 0, &cs_tx_h},
    {}};
static const ble_gatt_svc_def GATT_SVCS[] = {
    {BLE_GATT_SVC_TYPE_PRIMARY, (const ble_uuid_t *)&U_HID, nullptr, HID_CHRS},
    {BLE_GATT_SVC_TYPE_PRIMARY, (const ble_uuid_t *)&U_DIS, nullptr, DIS_CHRS},
    {BLE_GATT_SVC_TYPE_PRIMARY, (const ble_uuid_t *)&CS_SVC, nullptr, CS_CHRS},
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

static bool camera_ready() {
  return hid_ready || (cs_sub && cs_cam_ready);
}

static bool camera_shutter() {
  if (cs_sub && cs_cam_ready) {
    static const uint8_t cmd[] = {0xAB, 0x00, 0x04, 0xFF, 0x79, 0x80, 0x01};
    return cs_send(cmd, sizeof(cmd));
  }
  return hid_press(1);
}

// ---------- Connection ----------
static void bt_advertise();

static int bt_gap(ble_gap_event *ev, void *) {
  switch (ev->type) {
    case BLE_GAP_EVENT_CONNECT: {
      // A bonded phone may encrypt before this event is handled (ENC_CHANGE first): then all is under way already
      if (ev->connect.status) return bt_advertise(), 0;
      bt_conn = ev->connect.conn_handle;
      ble_gap_conn_desc d;
      const bool have_d = !ble_gap_conn_find(bt_conn, &d);
      if (have_d) LOG("bluetooth: connected (%02x:%02x, enc=%d)\n", d.peer_ota_addr.val[1], d.peer_ota_addr.val[0], d.sec_state.encrypted);
      else LOG("bluetooth: connected\n");
      if (have_d && d.sec_state.encrypted) break;
      if (bt_state < BT_CONN || bt_state == BT_PAUSED) bt_state = BT_CONN;
      bt_sec_at = millis() + 2500;  // wait briefly: Chronos subscribes without pairing, iPhone pairs/encrypts for ANCS
      break;
    }
    case BLE_GAP_EVENT_DISCONNECT:
      LOG("bluetooth: disconnected (%d)\n", ev->disconnect.reason);
      bt_conn = BLE_HS_CONN_HANDLE_NONE, an_busy = false, am_lost(), hid_ready = false, bas_level = 0, bt_sec_at = 0;
      cs_sub = false, cs_cam_ready = false, cs_info_at = 0, cs_send_esp = false, cs_rx.len = 0, bt_peer = BT_PEER_NONE;
      if (bt_state != BT_OFF && bt_state != BT_PAUSED) bt_advertise();  // not while it is being stopped
      break;
    case BLE_GAP_EVENT_ENC_CHANGE:
      bt_sec_at = 0;
      if (ev->enc_change.status) return LOG("bluetooth: pairing failed (%d)\n", ev->enc_change.status), 0;
      bt_conn = ev->enc_change.conn_handle;
      if (!cs_sub) bt_state = BT_SECURE;
      an_ns = an_cp = an_ds = an_ns_cccd = an_ds_cccd = 0, an_busy = false, an_qh = an_qt = 0, an_dh = an_dt;  // UIDs are per connection: no clears carried over
      LOG("bluetooth: encrypted\n");
      ble_svc_gatt_changed(0x0001, 0xFFFF);  // look at our services again: the camera remote may be new to it
      ble_gattc_disc_svc_by_uuid(bt_conn, &ANCS_SVC.u, an_svc, nullptr);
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
      if (ev->subscribe.attr_handle == hid_report_h) {
        hid_ready = ev->subscribe.cur_notify;
        LOG("bluetooth: HID remote %s\n", hid_ready ? "ready" : "off");
      } else if (ev->subscribe.attr_handle == cs_tx_h) {
        cs_sub = ev->subscribe.cur_notify;
        if (cs_sub) {
          bt_sec_at = 0, bt_peer = BT_PEER_CHRONOS, bt_state = BT_READY, cs_info_at = millis() + 1500;
          portENTER_CRITICAL(&md_mux);
          md.valid = true, md.duration = 0, md.volume = -1, md_ver++;
          portEXIT_CRITICAL(&md_mux);
        }
        LOG("bluetooth: Chronos %s\n", cs_sub ? "subscribed" : "unsubscribed");
      }
      break;
    case BLE_GAP_EVENT_ADV_COMPLETE:
      if (bt_state == BT_ADV) bt_advertise();
      break;
  }
  return 0;
}

static void bt_advertise() {
  if (bt_conn != BLE_HS_CONN_HANDLE_NONE) return;
  ble_hs_adv_fields f = {};
  f.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
  f.sol_uuids128 = &ANCS_SVC, f.sol_num_uuids128 = 1;  // iPhone: list Oriole in Settings -> Bluetooth
  f.appearance = 0x00C0, f.appearance_is_present = 1;
  const int e1 = ble_gap_adv_set_fields(&f);
  ble_hs_adv_fields r = {};
  r.name = (const uint8_t *)"Oriole", r.name_len = 6, r.name_is_complete = 1;
  r.uuids128 = &CS_SVC, r.num_uuids128 = 1, r.uuids128_is_complete = 1;  // Chronos (Android)
  const int e2 = ble_gap_adv_rsp_set_fields(&r);
  if (e1 || e2) LOG("bluetooth: adv fields failed (%d, %d)\n", e1, e2);
  ble_gap_adv_params p = {};
  p.conn_mode = BLE_GAP_CONN_MODE_UND, p.disc_mode = BLE_GAP_DISC_MODE_GEN;
  p.itvl_min = BLE_GAP_ADV_ITVL_MS(300), p.itvl_max = BLE_GAP_ADV_ITVL_MS(400);
  if (!ble_gap_adv_start(bt_addr_type, nullptr, BLE_HS_FOREVER, &p, bt_gap, nullptr)) bt_state = BT_ADV;
}

static void bt_on_sync() {
  ble_hs_id_infer_auto(0, &bt_addr_type);
  if (cfg.bt_on) bt_advertise();
}

static void bt_host_task(void *) {
  nimble_port_run();
  nimble_port_freertos_deinit();
}

static void bt_start() {  // the net task
  const size_t before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  if (nimble_port_init() != ESP_OK) return LOG("bluetooth: could not start\n");
  ble_hs_cfg.sync_cb = bt_on_sync, ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
  ble_hs_cfg.sm_io_cap = BLE_HS_IO_NO_INPUT_OUTPUT, ble_hs_cfg.sm_bonding = 1, ble_hs_cfg.sm_sc = 1;
  ble_hs_cfg.sm_our_key_dist = ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
  ble_svc_gap_init(), ble_svc_gatt_init();
  if (ble_gatts_count_cfg(GATT_SVCS) || ble_gatts_add_svcs(GATT_SVCS)) LOG("bluetooth: GATT services failed\n");
  ble_svc_gap_device_name_set("Oriole");
  ble_svc_gap_device_appearance_set(0x00C0);
  ble_store_config_init();
  if (bt_forget_req) bt_forget_req = false, ble_store_clear(), LOG("bluetooth: phone forgotten\n");
  nimble_port_freertos_init(bt_host_task);
  bt_inited = true;
  LOG("bluetooth: on (%u KB of internal memory)\n",
      (unsigned)((before - heap_caps_get_free_size(MALLOC_CAP_INTERNAL)) / 1024));
}

static void bt_stop(uint8_t why) {  // the net task: everything freed (BT_PAUSED — for Wi-Fi, BT_OFF — in Settings)
  bt_state = why;
  if (bt_conn != BLE_HS_CONN_HANDLE_NONE) ble_gap_terminate(bt_conn, BLE_ERR_REM_USER_CONN_TERM), delay(150);
  ble_gap_adv_stop();
  nimble_port_stop();
  nimble_port_deinit();
  bt_inited = false, bt_conn = BLE_HS_CONN_HANDLE_NONE, an_busy = false, bt_state = why, bt_sec_at = 0;
  hid_ready = false, bas_level = 0;
  cs_sub = false, cs_cam_ready = false, cs_info_at = 0, cs_send_esp = false, cs_rx.len = 0, bt_peer = BT_PEER_NONE;
  am_lost();
  if (oriole_clock_valid()) {
    const time_t t = time(nullptr);
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(bt_down, sizeof(bt_down), "%Y%m%dT%H%M%S", &tm);
  }
  LOG("bluetooth: %s\n", why == BT_PAUSED ? "paused for Wi-Fi" : "off");
}

// From the net task, every round: Bluetooth runs when it is on in Settings and Wi-Fi is off
static void bt_radio(bool wifi) {
  const bool want = cfg.bt_on && !wifi;
  if (cfg.bt_on != bt_held) bt_held = cfg.bt_on, oriole_stay_awake(bt_held);  // its controller cannot sleep
  if (want && !bt_inited) bt_start();
  else if (!want && bt_inited) bt_stop(wifi ? BT_PAUSED : BT_OFF);
  else if (!want && bt_state != (wifi && cfg.bt_on ? BT_PAUSED : BT_OFF)) bt_state = wifi && cfg.bt_on ? BT_PAUSED : BT_OFF;
  if (want && bt_forget_req) {  // forget, while it runs: drop the link and the bond, start again clean
    bt_stop(BT_OFF);
    bt_start();
  }
}

static void bt_apply() {  // the bt_on setting changed (cfg_changed, loop): the net task applies it
  if (net_task_h) xTaskNotifyGive(net_task_h);
}

static void bt_forget() {  // the bond goes; the phone must forget "Oriole" too, then pair again
  bt_forget_req = true;
  if (net_task_h) xTaskNotifyGive(net_task_h);
}

static void bt_poll() {  // from loop(): timeouts, queued clears, battery refresh, Chronos handshake
  if (bt_sec_at && bt_conn != BLE_HS_CONN_HANDLE_NONE && !cs_sub && (int32_t)(millis() - bt_sec_at) >= 0)
    bt_sec_at = 0, ble_gap_security_initiate(bt_conn);
  if (an_busy && millis() - an_busy_at > 4000) an_busy = false, an_len = 0, an_next();
  if (!an_busy && an_dh != an_dt) an_next();  // a clear from the device (ANCS)
  if (bas_level && bt_conn != BLE_HS_CONN_HANDLE_NONE && millis() - bas_at > 600000)  // iOS BAS battery refresh
    bas_at = millis(), ble_gattc_read(bt_conn, bas_level, bas_got, nullptr);
  if (cs_sub && cs_info_at && (int32_t)(millis() - cs_info_at) >= 0) cs_info_at = 0, cs_handshake();
  if (cs_sub && cs_bat_at && millis() - cs_bat_at > 600000) cs_send_battery();
  if (cs_sub && cs_send_esp) {
    cs_send_esp = false;
    static const char info[] = "Oriole\nESP32-S3\n466x466 AMOLED";
    uint8_t pkt[6 + sizeof(info) - 1];
    const size_t n = sizeof(info) - 1;
    pkt[0] = 0xAB, pkt[1] = (uint8_t)((n + 3) >> 8), pkt[2] = (uint8_t)(n + 3);
    pkt[3] = 0xFE, pkt[4] = 0x92, pkt[5] = 0x80;
    memcpy(pkt + 6, info, n);
    cs_send(pkt, sizeof(pkt));
  }
}
