// net.h — Wi-Fi on demand, the clock from the internet, HTTPS requests.
//
// Wi-Fi is on only while something needs it: the assistant's session, a weather update, a time sync — and for
// net_idle seconds after the last use (default 60), then the radio goes off. While it is on, the board does not really
// sleep (oriole_stay_awake: in light sleep the access point would drop us); Always On still dims the screen as usual.
// Users: net_acquire() (blocks until connected or failed; not from the frame task) and net_release(); net_poke()
// starts connecting without waiting (the frame task, when BOOT is pressed: the radio is warming up while you talk).
//
// The clock: SNTP (pool.ntp.org, time.google.com) whenever Wi-Fi is up, and the `time` command (the web controller
// sends the computer's time when it connects). Until one of them sets it, the face shows "--:--". The time zone:
// the `tz` setting (POSIX, e.g. "CET-1CEST,M3.5.0,M10.5.0/3"), or, when it is empty, "auto": the UTC offset of the
// first weather city (Open-Meteo reports it with the forecast), or the computer's offset from `time`.
// Included from Oriole.ino after config.h.
#include <WiFi.h>
#include <ESPmDNS.h>
#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#include <esp_sntp.h>
#include <mbedtls/platform.h>

// TLS buffers in PSRAM: the core allocates them from internal RAM only, and ~45 KB per connection is more than this
// sketch leaves free there (mbedtls_ssl_setup: -0x7F00, every HTTPS request failed). Internal RAM is the fallback.
static void *net_tls_calloc(size_t n, size_t size) {
  void *p = heap_caps_calloc(n, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  return p ? p : heap_caps_calloc(n, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

// ---------- JSON: just enough to read the replies of Gemini and Open-Meteo (keys found by name, whitespace allowed) ----------
static char *js_find(char *from, const char *key) {  // the value after "key":, or nullptr
  const size_t kl = strlen(key);
  for (char *p = from; (p = strchr(p, '"'));) {
    if (!strncmp(p + 1, key, kl) && p[kl + 1] == '"') {
      char *v = p + kl + 2;
      while (*v == ' ' || *v == '\n' || *v == '\r' || *v == '\t') v++;
      if (*v == ':') {
        v++;
        while (*v == ' ' || *v == '\n' || *v == '\r' || *v == '\t') v++;
        return v;
      }
    }
    p++;
  }
  return nullptr;
}

static bool js_true(char *from, const char *key) {
  const char *v = js_find(from, key);
  return v && !strncmp(v, "true", 4);
}

static size_t js_str(const char *v, char *out, size_t cap_) {  // a string value, unescaped, UTF-8
  size_t n = 0;
  if (!v || *v != '"') return out[0] = 0, 0;
  auto put = [&](uint32_t c) {
    char u[4];
    int k = 0;
    if (c < 0x80) u[k++] = c;
    else if (c < 0x800) u[k++] = 0xC0 | c >> 6, u[k++] = 0x80 | (c & 63);
    else u[k++] = 0xE0 | c >> 12, u[k++] = 0x80 | (c >> 6 & 63), u[k++] = 0x80 | (c & 63);
    if (n + k < cap_) memcpy(out + n, u, k), n += k;
  };
  for (v++; *v && *v != '"'; v++) {
    if (*v != '\\') {
      if (n + 1 < cap_) out[n++] = *v;
      continue;
    }
    v++;
    switch (*v) {
      case 'n': put('\n'); break;
      case 't': put('\t'); break;
      case 'u': {
        char hx[5] = {0};
        for (int i = 0; i < 4 && v[1]; i++) hx[i] = *++v;
        put(strtoul(hx, nullptr, 16));
        break;
      }
      case 0: v--; break;
      default: put(*v);
    }
  }
  out[n] = 0;
  return n;
}

enum : uint8_t { NET_OFF, NET_CONNECTING, NET_UP, NET_FAILED, NET_NO_SSID };
static const char *const NET_NAME[] = {"off", "connecting", "connected", "failed", "no_ssid"};
static volatile uint8_t net_state = NET_OFF;
static volatile int net_users;
static volatile bool net_poked, net_reconnect, net_low_latency;
static volatile uint32_t net_last_ms;  // the last use (millis)
static volatile bool net_time_ok;      // the clock has been set (SNTP or `time`)
static volatile int32_t net_auto_off = INT32_MIN;  // the "auto" time zone's UTC offset, s (INT32_MIN — not known)
static bool net_sntp_started, net_mdns_on;
static char net_mdns_host[64], net_mdns_ip[20];
static uint32_t net_mdns_at;
static TaskHandle_t net_task_h;
static SemaphoreHandle_t net_tls_mx;  // one TLS connection at a time (a binary semaphore: net_begin says why)

static void bt_radio(bool wifi);  // ancs.h: Bluetooth gets the radio (and its 72 KB) back whenever Wi-Fi is off

static bool oriole_clock_valid() {
  return net_time_ok;
}

static void net_apply_tz() {  // the `tz` setting, or the auto offset, or UTC
  char tz[64];
  {
    CfgLock l;
    strlcpy(tz, cfg.tz, sizeof(tz));
  }
  if (!*tz) {
    const int32_t off = net_auto_off == INT32_MIN ? 0 : net_auto_off;
    const int32_t a = abs(off) / 60;  // POSIX: the sign is the other way round ("UTC-2" is two hours east)
    snprintf(tz, sizeof(tz), "UTC%c%ld:%02ld", off > 0 ? '-' : '+', (long)(a / 60), (long)(a % 60));
  }
  setenv("TZ", tz, 1), tzset();
}

static volatile bool net_phone_tz;  // the iPhone told the offset (ancs.h, CTS): the weather's is ignored then

// The "auto" time zone's offset: from the weather (Open-Meteo's utc_offset_seconds, the first city), or from the
// iPhone (where it is, with DST) — the phone wins
static void net_set_auto_offset(int32_t off_s, bool phone = false) {
  if (phone) net_phone_tz = true;
  else if (net_phone_tz) return;
  if (off_s == net_auto_off) return;
  net_auto_off = off_s;
  if (!cfg.tz[0]) net_apply_tz(), LOG("time zone: auto, UTC%+.1f h\n", off_s / 3600.0f);
}

static void net_time_set(time_t t, const char *how) {
  const struct timeval tv = {t, 0};
  settimeofday(&tv, nullptr);
  if (!net_time_ok) LOG("clock set (%s)\n", how);
  net_time_ok = true;
}

static void net_set_low_latency(bool on) {  // Gemini audio streaming: disable Wi-Fi modem sleep only while streaming
  if (net_low_latency == on) return;
  net_low_latency = on;
  if (net_task_h) xTaskNotifyGive(net_task_h);
}

// ---------- On-device Wi-Fi scan (runs on net_task so BLE pauses cleanly and the frame task never blocks) ----------
#define NET_SCAN_MAX 12
struct NetScanAp {
  char ssid[33];
  int8_t rssi;
  bool open;
};
static portMUX_TYPE net_scan_mux = portMUX_INITIALIZER_UNLOCKED;
static NetScanAp net_scan_res[NET_SCAN_MAX];
static int net_scan_n;
static volatile bool net_scan_req, net_scan_busy;
static volatile uint32_t net_scan_ver;

static void net_scan_start() {  // safe from any task (frame task)
  net_scan_req = true;
  net_scan_busy = true;
  if (net_task_h) xTaskNotifyGive(net_task_h);
}

static int net_scan_copy(NetScanAp *out, int cap) {  // snapshot results for the UI
  portENTER_CRITICAL(&net_scan_mux);
  const int n = min(net_scan_n, cap);
  for (int i = 0; i < n; i++) out[i] = net_scan_res[i];
  portEXIT_CRITICAL(&net_scan_mux);
  return n;
}

static void net_sort_by_scan(WifiNet *arr, int from, int n) {
  if (n - from <= 1) return;
  int rssi[WIFI_MAX];
  for (int i = from; i < n; i++) rssi[i] = -1000;
  const int found = WiFi.scanNetworks(false, false, false, 100);
  for (int k = 0; k < found; k++)
    for (int i = from; i < n; i++)
      if (WiFi.SSID(k) == arr[i].ssid && WiFi.RSSI(k) > rssi[i]) rssi[i] = WiFi.RSSI(k);
  WiFi.scanDelete();
  for (int i = from; i < n; i++)
    for (int j = i + 1; j < n; j++)
      if (rssi[j] > rssi[i]) {
        int tr = rssi[i]; rssi[i] = rssi[j], rssi[j] = tr;
        WifiNet tn = arr[i]; arr[i] = arr[j], arr[j] = tn;
      }
}

static void net_task(void *) {
  uint32_t since = 0, retry_at = 0;
  bool held = false, wifi_no_sleep = false, cand_scanned = false;
  char ssid[33], pass[65];
  static WifiNet cands[WIFI_MAX];
  int cand_n = 0, cand_i = 0;
  for (;;) {
    if (net_scan_req) {
      net_scan_req = false;
      net_scan_busy = true;
      const bool was_up = net_state == NET_UP;
      if (net_state == NET_CONNECTING) {
        WiFi.disconnect(true), WiFi.mode(WIFI_OFF);
        net_state = NET_OFF;
      }
      if (!was_up) {
        if (!held) oriole_stay_awake(true), held = true;
        bt_radio(true);
        WiFi.mode(WIFI_STA);
      }
      LOG("wifi: scanning nearby networks\n");
      const int found = WiFi.scanNetworks(false, false, false, 150);
      NetScanAp tmp[NET_SCAN_MAX];
      int tn = 0;
      for (int k = 0; k < found; k++) {
        String s = WiFi.SSID(k);
        if (!s.length()) continue;
        const int8_t rssi = (int8_t)constrain((int)WiFi.RSSI(k), -127, 0);
        const bool open = WiFi.encryptionType(k) == WIFI_AUTH_OPEN;
        int dup = -1;
        for (int i = 0; i < tn; i++)
          if (!strcmp(tmp[i].ssid, s.c_str())) {
            dup = i;
            break;
          }
        if (dup >= 0) {
          if (rssi > tmp[dup].rssi) tmp[dup].rssi = rssi, tmp[dup].open = open;
        } else if (tn < NET_SCAN_MAX) {
          strlcpy(tmp[tn].ssid, s.c_str(), sizeof(tmp[tn].ssid));
          tmp[tn].rssi = rssi, tmp[tn].open = open, tn++;
        } else {
          int w = 0;
          for (int i = 1; i < tn; i++)
            if (tmp[i].rssi < tmp[w].rssi) w = i;
          if (rssi > tmp[w].rssi) {
            strlcpy(tmp[w].ssid, s.c_str(), sizeof(tmp[w].ssid));
            tmp[w].rssi = rssi, tmp[w].open = open;
          }
        }
      }
      WiFi.scanDelete();
      // Sort descending by signal strength
      for (int i = 0; i < tn; i++)
        for (int j = i + 1; j < tn; j++)
          if (tmp[j].rssi > tmp[i].rssi) {
            NetScanAp t = tmp[i];
            tmp[i] = tmp[j], tmp[j] = t;
          }
      portENTER_CRITICAL(&net_scan_mux);
      net_scan_n = tn;
      for (int i = 0; i < tn; i++) net_scan_res[i] = tmp[i];
      portEXIT_CRITICAL(&net_scan_mux);
      if (!was_up) WiFi.mode(WIFI_OFF);
      net_scan_busy = false;
      net_scan_ver++;
      LOG("wifi: scan done (%d networks)\n", tn);
    }
    const uint32_t now = millis();
    if (net_reconnect && (net_state == NET_UP || net_state == NET_CONNECTING)) {  // new Wi-Fi settings: start over
      LOG("wifi: reconnecting with the new settings\n");
      WiFi.disconnect(true), WiFi.mode(WIFI_OFF);
      net_state = NET_OFF;
    }
    net_reconnect = false;
    const uint32_t idle_ms = (uint32_t)cfg.net_idle * 1000;
    const bool want = net_users > 0 || net_poked || now - net_last_ms < idle_ms;
    const bool poked = net_poked;  // for the log: why Wi-Fi comes on
    switch (net_state) {
      case NET_OFF:
      case NET_FAILED:
      case NET_NO_SSID:
        if (!want) {
          if (net_state != NET_OFF) net_state = NET_OFF;
          break;
        }
        if (net_state == NET_FAILED && (int32_t)(now - retry_at) < 0 && !net_poked) break;
        {  // a scope of its own: the declarations below, inside a case
        cand_n = wifi_list_copy(cands, WIFI_MAX);
        cand_i = 0;
        cand_scanned = false;
        net_poked = false;
        if (!cand_n) {
          net_state = NET_NO_SSID;
          break;
        }
        if (!held) oriole_stay_awake(true), held = true;
        bt_radio(true);  // Bluetooth stops first: the two do not fit in internal RAM together
        WiFi.mode(WIFI_STA);
        // Try the last successfully connected network first (skips scan for fast reconnect);
        // if none saved or not in list, scan and order by strongest RSSI
        bool have_last = false;
        if (cand_n > 1) {
          char last[33];
          wifi_last_get(last, sizeof(last));
          if (last[0]) {
            for (int i = 0; i < cand_n; i++) {
              if (!strcmp(cands[i].ssid, last)) {
                if (i > 0) {
                  WifiNet t = cands[0]; cands[0] = cands[i], cands[i] = t;
                }
                have_last = true;
                break;
              }
            }
          }
          if (!have_last) net_sort_by_scan(cands, 0, cand_n), cand_scanned = true;
        }
        strlcpy(ssid, cands[0].ssid, sizeof(ssid)), strlcpy(pass, cands[0].pass, sizeof(pass));
        wifi_no_sleep = net_low_latency;
        WiFi.setSleep(!wifi_no_sleep);  // modem sleep on for HTTP & linger; off only during live Gemini streaming
        WiFi.begin(ssid, pass);
        LOG("wifi: connecting to %s%s (users %d, poked %d)\n", ssid, have_last ? " (last)" : "", net_users, (int)poked);
        net_state = NET_CONNECTING, since = millis();
        break;
        }
      case NET_CONNECTING: {
        const wl_status_t st = WiFi.status();
        const bool more = cand_i + 1 < cand_n;
        const bool fail_fast = (st == WL_CONNECT_FAILED || st == WL_NO_SSID_AVAIL) && (now - since > 2500);
        const uint32_t limit = more ? 9000u : 15000u;
        if (st == WL_CONNECTED) {
          net_state = NET_UP;
          wifi_last_set(ssid);
          LOG("wifi: connected, %s, %d dBm\n", WiFi.localIP().toString().c_str(), WiFi.RSSI());
          if (!net_mdns_on) net_mdns_on = MDNS.begin("oriole");
          if (!net_sntp_started) {
            net_sntp_started = true;
            sntp_set_time_sync_notification_cb([](struct timeval *) { net_time_ok = true, LOG("clock synced (SNTP)\n"); });
            configTime(0, 0, "pool.ntp.org", "time.google.com");
            net_apply_tz();  // configTime resets TZ
          }
        } else if (fail_fast || now - since > limit) {
          LOG("wifi: could not connect to %s (status %d)\n", ssid, (int)st);
          if (more) {
            cand_i++;
            WiFi.disconnect(true);
            vTaskDelay(pdMS_TO_TICKS(150));
            WiFi.mode(WIFI_STA);
            if (!cand_scanned && cand_n - cand_i > 1) {
              net_sort_by_scan(cands, cand_i, cand_n);
              cand_scanned = true;
            }
            strlcpy(ssid, cands[cand_i].ssid, sizeof(ssid)), strlcpy(pass, cands[cand_i].pass, sizeof(pass));
            WiFi.setSleep(!wifi_no_sleep);
            WiFi.begin(ssid, pass);
            LOG("wifi: trying fallback %s (%d/%d)\n", ssid, cand_i + 1, cand_n);
            since = millis();
          } else {
            WiFi.disconnect(true), WiFi.mode(WIFI_OFF);
            net_state = NET_FAILED, retry_at = now + 60000;
          }
        }
        break;
      }
      case NET_UP:
        net_poked = false;  // a poke while up keeps it up through net_last_ms; left set, Wi-Fi never went idle
        if (net_low_latency != wifi_no_sleep) wifi_no_sleep = net_low_latency, WiFi.setSleep(!wifi_no_sleep);
        if (WiFi.status() != WL_CONNECTED) {
          LOG("wifi: lost the connection\n");
          if (net_mdns_on) MDNS.end(), net_mdns_on = false;
          WiFi.disconnect(true), WiFi.mode(WIFI_OFF);
          net_state = NET_FAILED, retry_at = now + 5000;
        } else if (!want) {
          LOG("wifi: off (idle)\n");
          if (net_mdns_on) MDNS.end(), net_mdns_on = false;
          WiFi.disconnect(true), WiFi.mode(WIFI_OFF);
          net_state = NET_OFF;
        }
        break;
    }
    const bool radio_off = net_state == NET_OFF || net_state == NET_NO_SSID || net_state == NET_FAILED;
    if (held && radio_off) oriole_stay_awake(false), held = false;
    bt_radio(!radio_off);  // Wi-Fi off: Bluetooth back (if it is on in Settings)
    TickType_t wait_ticks = portMAX_DELAY;
    if (net_state == NET_CONNECTING) {
      wait_ticks = pdMS_TO_TICKS(250);
    } else if (net_state == NET_UP) {
      uint32_t ms = 1000;
      if (net_users <= 0) {
        const uint32_t el = millis() - net_last_ms;
        ms = el >= idle_ms ? 10 : min<uint32_t>(idle_ms - el + 20, 1000);
      }
      wait_ticks = pdMS_TO_TICKS(ms);
    } else if (net_state == NET_FAILED && want) {
      const int32_t rem = (int32_t)(retry_at - millis());
      wait_ticks = pdMS_TO_TICKS(rem > 0 ? min<int32_t>(rem + 20, 5000) : 50);
    }
    ulTaskNotifyTake(pdTRUE, wait_ticks);
  }
}

static void net_poke() {  // any task: start connecting now (no waiting)
  net_last_ms = millis(), net_poked = true;
  if (net_task_h) xTaskNotifyGive(net_task_h);
}

// Not from the frame task: wait until Wi-Fi is up (true) or it failed / timed out (false). Pair with net_release()
static bool net_acquire(uint32_t timeout_ms) {
  __atomic_add_fetch(&net_users, 1, __ATOMIC_RELAXED);
  net_poke();
  const uint32_t t0 = millis();
  while (net_state != NET_UP) {
    if (net_state == NET_NO_SSID || millis() - t0 > timeout_ms || (net_state == NET_FAILED && millis() - t0 > 500)) {
      __atomic_sub_fetch(&net_users, 1, __ATOMIC_RELAXED);
      return false;
    }
    vTaskDelay(pdMS_TO_TICKS(50));
  }
  return true;
}

static void net_release() {
  net_last_ms = millis();
  __atomic_sub_fetch(&net_users, 1, __ATOMIC_RELAXED);
  if (net_task_h) xTaskNotifyGive(net_task_h);
}

static void net_release_soon() {  // a quick job (the weather): the radio need not linger for it
  net_last_ms = millis() - (uint32_t)cfg.net_idle * 1000 + 3000;
  __atomic_sub_fetch(&net_users, 1, __ATOMIC_RELAXED);
  if (net_task_h) xTaskNotifyGive(net_task_h);
}

// HTTPS GET into buf (NUL-terminated): the body's length, or −1. With the network acquired; not from the frame task
static int net_get(const char *url, char *buf, int cap) {
  xSemaphoreTake(net_tls_mx, portMAX_DELAY);
  esp_http_client_config_t c = {};
  c.url = url, c.timeout_ms = 10000, c.crt_bundle_attach = esp_crt_bundle_attach, c.buffer_size = 2048;
  esp_http_client_handle_t h = esp_http_client_init(&c);
  int n = -1;
  if (h && esp_http_client_open(h, 0) == ESP_OK) {
    esp_http_client_fetch_headers(h);
    const int st = esp_http_client_get_status_code(h);
    int got = 0, r;
    while (got < cap - 1 && (r = esp_http_client_read(h, buf + got, cap - 1 - got)) > 0) got += r;
    buf[got] = 0;
    n = st == 200 ? got : -1;
    if (st != 200) LOG("http: %d from %.60s\n", st, url);
  } else {
    LOG("http: could not open %.60s\n", url);
  }
  if (h) esp_http_client_cleanup(h);
  xSemaphoreGive(net_tls_mx);
  return n;
}

// Resolve a .local host in a URL via mDNS (cached for 5 min); non-.local URLs pass straight through
static bool net_resolve_local(const char *url, char *out, size_t cap, char *host_hdr = nullptr, size_t hcap = 0) {
  if (host_hdr && hcap) host_hdr[0] = 0;
  const char *sep = strstr(url, "://");
  if (!sep) return strlcpy(out, url, cap), true;
  const char *h0 = sep + 3, *h1 = h0;
  while (*h1 && *h1 != ':' && *h1 != '/' && *h1 != '?') h1++;
  const size_t hl = (size_t)(h1 - h0);
  if (hl <= 6 || hl >= 64 || strncasecmp(h1 - 6, ".local", 6) != 0) return strlcpy(out, url, cap), true;
  char name[64];
  memcpy(name, h0, hl - 6), name[hl - 6] = 0;
  char ip_s[20] = "";
  if (!strcasecmp(name, net_mdns_host) && net_mdns_ip[0] && millis() - net_mdns_at < 300000) {
    strlcpy(ip_s, net_mdns_ip, sizeof(ip_s));
  } else {
    if (!net_mdns_on) net_mdns_on = MDNS.begin("oriole");
    const IPAddress ip = net_mdns_on ? MDNS.queryHost(name, 2000) : IPAddress(0, 0, 0, 0);
    if (ip[0] || ip[1] || ip[2] || ip[3]) {
      snprintf(ip_s, sizeof(ip_s), "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
      strlcpy(net_mdns_host, name, sizeof(net_mdns_host)), strlcpy(net_mdns_ip, ip_s, sizeof(net_mdns_ip));
      net_mdns_at = millis();
      LOG("mdns: %s.local -> %s\n", name, ip_s);
    } else {
      LOG("mdns: could not resolve %s.local\n", name);
      return strlcpy(out, url, cap), false;
    }
  }
  if (host_hdr && hcap) {
    const char *e = h1;
    if (*e == ':')
      while (*e && *e != '/' && *e != '?') e++;
    const size_t n = min<size_t>((size_t)(e - h0), hcap - 1);
    memcpy(host_hdr, h0, n), host_hdr[n] = 0;
  }
  const int pl = (int)(h0 - url);
  snprintf(out, cap, "%.*s%s%s", pl, url, ip_s, h1);
  return true;
}

// HTTP(S) with a bearer token and a JSON body (Home Assistant, apps): the status (−1 — no answer); the reply into buf
// (NUL-terminated) if buf. With the network acquired; not from the frame task
static int net_request(bool post, const char *url, const char *bearer, const char *body, char *buf, int cap) {
  xSemaphoreTake(net_tls_mx, portMAX_DELAY);
  char resolved[240], host_hdr[80];
  net_resolve_local(url, resolved, sizeof(resolved), host_hdr, sizeof(host_hdr));
  esp_http_client_config_t c = {};
  c.url = resolved, c.timeout_ms = 8000, c.crt_bundle_attach = esp_crt_bundle_attach, c.buffer_size = 2048;
  c.method = post ? HTTP_METHOD_POST : HTTP_METHOD_GET;
  esp_http_client_handle_t h = esp_http_client_init(&c);
  int st = -1;
  if (h) {
    static char auth[320];  // this task holds net_tls_mx: one at a time
    if (host_hdr[0]) esp_http_client_set_header(h, "Host", host_hdr);
    if (bearer && *bearer) snprintf(auth, sizeof(auth), "Bearer %s", bearer), esp_http_client_set_header(h, "Authorization", auth);
    const int bl = body ? strlen(body) : 0;
    if (body) esp_http_client_set_header(h, "Content-Type", "application/json");
    if (esp_http_client_open(h, bl) == ESP_OK && (!bl || esp_http_client_write(h, body, bl) == bl)) {
      esp_http_client_fetch_headers(h);
      st = esp_http_client_get_status_code(h);
      int got = 0, r;
      while (buf && got < cap - 1 && (r = esp_http_client_read(h, buf + got, cap - 1 - got)) > 0) got += r;
      if (buf) buf[got] = 0;
    } else {
      LOG("http: could not open %.60s\n", url);
    }
    esp_http_client_cleanup(h);
  }
  xSemaphoreGive(net_tls_mx);
  return st;
}

// A text file line by line (the calendar: it can be megabytes — never held whole): CRLF or LF, and folded lines (a
// line that starts with a space continues the one before) joined. Redirects followed. false — it could not be read
static bool net_lines(const char *url, void (*line)(char *)) {
  xSemaphoreTake(net_tls_mx, portMAX_DELAY);
  esp_http_client_config_t c = {};
  c.url = url, c.timeout_ms = 10000, c.crt_bundle_attach = esp_crt_bundle_attach, c.buffer_size = 2048;
  esp_http_client_handle_t h = esp_http_client_init(&c);
  bool ok = false;
  for (int hop = 0; h && hop < 4; hop++) {
    if (esp_http_client_open(h, 0) != ESP_OK) break;
    esp_http_client_fetch_headers(h);
    const int st = esp_http_client_get_status_code(h);
    if (st >= 300 && st < 400) {  // moved: again from the new address
      esp_http_client_set_redirection(h), esp_http_client_close(h);
      continue;
    }
    if (st != 200) {
      LOG("http: %d from %.60s\n", st, url);
      break;
    }
    struct Bufs {
      char chunk[1024], cur[1024], ln[1024];
    };
    static Bufs &b = psram_new<Bufs>();  // one download at a time (net_tls_mx); in PSRAM
    char *chunk = b.chunk, *cur = b.cur, *ln = b.ln;
    int cl = 0, n = 0;
    bool have = false;
    for (int r; (r = esp_http_client_read(h, chunk, 1024)) > 0;) {
      for (int i = 0; i < r; i++) {  // sizes: the three buffers are 1024
        const char ch = chunk[i];
        if (ch == '\r') continue;
        if (ch != '\n') {
          if (n < 1023) ln[n++] = ch;
          continue;
        }
        ln[n] = 0;
        if ((ln[0] == ' ' || ln[0] == '\t') && have) {  // folded: onto the line before
          strlcpy(cur + cl, ln + 1, 1024 - cl), cl = strlen(cur);
        } else {
          if (have) line(cur);
          strlcpy(cur, ln, 1024), cl = strlen(cur), have = true;
        }
        n = 0;
      }
    }
    if (have) line(cur);
    ok = true;
    break;
  }
  if (h) esp_http_client_cleanup(h);
  xSemaphoreGive(net_tls_mx);
  return ok;
}

static void net_scan_cmd() {  // SCAN [{"ssid":…,"rssi":…,"open":…}, …] — for the controller's list
  if (net_state == NET_OFF) WiFi.mode(WIFI_STA);
  const int n = WiFi.scanNetworks();
  JBuf j;
  j.put("[");
  for (int i = 0; i < n; i++) {
    if (i) j.put(",");
    j.put("{"), j.key("ssid"), j.str(WiFi.SSID(i).c_str()), j.key("rssi"), j.f("%d", (int)WiFi.RSSI(i));
    j.key("open"), j.put(WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? "true" : "false"), j.put("}");
  }
  j.put("]");
  WiFi.scanDelete();
  if (net_state == NET_OFF) WiFi.mode(WIFI_OFF);
  j.line("SCAN");
}

static void net_begin() {
  mbedtls_platform_set_calloc_free(net_tls_calloc, heap_caps_free);  // before any connection is opened
  // A binary semaphore, not a mutex: the assistant holds it for a whole session, and a FreeRTOS task gives back an
  // inherited priority only once it holds no mutex — it kept the Wi-Fi task's 23 for the session and starved the
  // speaker (oriole_audio, 5): the reply crackled
  net_tls_mx = xSemaphoreCreateBinary();
  xSemaphoreGive(net_tls_mx);
  net_apply_tz();
  xTaskCreatePinnedToCore(net_task, "net", 6144, nullptr, 3, &net_task_h, 0);  // 6 KB: it starts Bluetooth too
  oriole_command("time", [](const char *a) {  // time EPOCH [OFFSET_MIN] — from the web controller
    const long long t = atoll(a);
    if (t < 1700000000) return (void)Serial.println("ERR time bad epoch");
    const char *sp = strchr(a, ' ');
    if (sp && !cfg.tz[0] && net_auto_off == INT32_MIN) net_auto_off = atoi(sp + 1) * 60, net_apply_tz();
    net_time_set((time_t)t, "USB");
    Serial.println("OK time");
  });
  oriole_command("wifi", [](const char *a) {  // wifi scan | on | off | upsert | rename | remove | clear
    if (!strcmp(a, "scan")) net_scan_cmd();
    else if (!strcmp(a, "on")) net_poke(), Serial.println("OK wifi");
    else if (!strcmp(a, "off")) net_last_ms = millis() - 3600000u, net_poked = false, xTaskNotifyGive(net_task_h), Serial.println("OK wifi");
    else if (wifi_list_cmd(a)) return;
    else Serial.printf("wifi: %s %s\n", NET_NAME[net_state], net_state == NET_UP ? WiFi.localIP().toString().c_str() : "");
  });
}
