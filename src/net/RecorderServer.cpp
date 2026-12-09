#include "RecorderServer.h"

#include <WiFi.h>
#include <HTTPClient.h>
#include <ESPmDNS.h>
#include <SD.h>
#include <WiFiClient.h>
#include "freertos/semphr.h"
#include "lvgl.h"
#include "../pages/_widgets/StatusBar.h"
#include "../diag/CrashLog.h"
#include "../diag/CrashReport.h"
#include "../pages/AppRecorder/AppRecorder.h"
#include "../App.h"
#include "../pages/AppPower/AppPowerModel.h"
#include <esp_core_dump.h>
#include <Preferences.h>
#include <esp_partition.h>

// Shared SPI-bus mutex (created in m5gfx_lvgl_init). The CoreS3 LCD and SD card
// share the SPI bus, so every SD op (writer task, upload reads here) and every
// LCD flush must be serialised through this one mutex.
extern SemaphoreHandle_t g_spi_bus_mutex;

// WiFi credentials + Headspace upload URL are optional at build time: the public
// repo compiles without include/secrets.h (recorder just runs offline). Provide
// it to enable WiFi serving and Headspace uploads.
#if defined(__has_include)
#  if __has_include("secrets.h")
#    include "secrets.h"
#  endif
#endif
#ifndef WIFI_SSID
#  define WIFI_SSID ""
#endif
#ifndef WIFI_PASS
#  define WIFI_PASS ""
#endif
#ifndef REC_HOSTNAME
#  define REC_HOSTNAME "core-s3"
#endif
#ifndef HEADSPACE_UPLOAD_URL
#  define HEADSPACE_UPLOAD_URL ""  // empty -> compile-time fallback disabled
#endif
// Second network — the iPhone Personal Hotspot (#4309). Optional: when absent the
// device behaves exactly as before (home WiFi only).
#ifndef WIFI2_SSID
#  define WIFI2_SSID ""
#endif
#ifndef WIFI2_PASS
#  define WIFI2_PASS ""
#endif
// Headspace host's Bonjour name (macOS LocalHostName, no ".local"). Resolved by
// mDNS host query, answered live by macOS mDNSResponder on whatever network the
// laptop is on — unlike Headspace's _otl-recordings advert, which carries the IP
// detected once at server start and goes stale when the laptop moves home ->
// hotspot without a restart. Empty -> host query skipped.
#ifndef HEADSPACE_MDNS_HOST
#  define HEADSPACE_MDNS_HOST ""
#endif
#ifndef HEADSPACE_PORT
#  define HEADSPACE_PORT 15055  // used when the host resolves but the service browse doesn't
#endif

// Network rotation. A join that hasn't reached WL_CONNECTED in this long moves on
// to the next configured network. 20 s covers a WPA2 4-way handshake + DHCP on an
// iPhone hotspot with margin (typically 3-6 s).
#define NET_JOIN_TIMEOUT_MS 20000UL
// Connected, backlog waiting, but this many consecutive cycles failed to find or
// reach Headspace -> this network can't see the laptop; try the next one. Stops
// the device sitting on the hotspot at home (laptop on home WiFi) forever.
#define NET_ROTATE_FAILS 3

// Filenames already persisted by Headspace, one per line. Lets the device avoid
// re-uploading the same recording across reboots.
#define UPLOADED_MARKER "/UPLOADED.txt"
#define UPLOAD_RETRY_MS 30000UL  // back-off between upload cycles while anything's un-acked

namespace Net {

RecorderServer Server;

// Priority-ordered network list: home first, hotspot second. Entries with an
// empty SSID are skipped, so a single-network secrets.h still works.
struct NetCred {
    const char* ssid;
    const char* pass;
};
static const NetCred kNetsAll[] = {
    {WIFI_SSID, WIFI_PASS},
    {WIFI2_SSID, WIFI2_PASS},
};
static NetCred kNets[sizeof(kNetsAll) / sizeof(kNetsAll[0])];
static int kNetCount = -1;

static int net_count() {
    if (kNetCount < 0) {
        kNetCount = 0;
        for (const NetCred& c : kNetsAll)
            if (strlen(c.ssid) > 0) kNets[kNetCount++] = c;
    }
    return kNetCount;
}

static bool creds_present() { return net_count() > 0; }

static bool is_recording_file(const String& base);  // defined below routes()
static void bus_take() { if (g_spi_bus_mutex) xSemaphoreTake(g_spi_bus_mutex, portMAX_DELAY); }
static void bus_give() { if (g_spi_bus_mutex) xSemaphoreGive(g_spi_bus_mutex); }

// Start (non-blocking) association with network i. WiFi.begin() returns at once;
// loop() polls WL_CONNECTED and rotates on NET_JOIN_TIMEOUT_MS. No scan — a
// blocking scanNetworks() would stall the UI ~2 s per call.
void RecorderServer::joinNet(int i) {
    int n = net_count();
    if (n == 0) return;
    net_idx_     = ((i % n) + n) % n;
    net_join_at_ = millis();
    WiFi.begin(kNets[net_idx_].ssid, kNets[net_idx_].pass);
    Serial.printf("[NET] Connecting to \"%s\" (%d/%d)...\n", kNets[net_idx_].ssid,
                  net_idx_ + 1, n);
}

// Drop the per-network services so they re-init against the next network's IP.
void RecorderServer::netDown() {
    if (started) MDNS.end();
    started    = false;
    upload_url = "";  // resolved on the old subnet — never valid on the next one
}

void RecorderServer::begin() {
    if (!creds_present()) {
        Serial.println("[NET] No WiFi creds (include/secrets.h) — server disabled");
        return;
    }
    remote_.begin();  // token from NVS (vended at home; never compiled in)
    {
        Preferences p;
        if (p.begin("recorder", true)) { upload_hold_ = p.getBool("up_hold", false); p.end(); }
        if (upload_hold_) Serial.println("[NET] upload hold ON (bench) — nothing will upload");
        url_override_ = p.begin("recorder", true) ? p.getString("url_ovr", "") : String("");
        p.end();
    }
    WiFi.mode(WIFI_STA);
    WiFi.setHostname(REC_HOSTNAME);
    joinNet(0);
}

String RecorderServer::netName() {
    if (!creds_present() || WiFi.status() != WL_CONNECTED) return String("");
    return String(kNets[net_idx_].ssid);
}

void RecorderServer::loop() {
    if (!creds_present()) return;

    // Suspend all WiFi/HTTP work while recording so it can't compete with the
    // I2S real-time capture loop. WiFi.reconnect() in particular blocks the
    // single Arduino task for seconds at a time — during which M5.Mic.record()
    // isn't drained and the I2S DMA overflows. That was the most likely cause
    // of the ~6-min silent-mic failure at off-home meetings (constant reconnect
    // attempts -> DMA starvation -> codec fault). On-home/bench WiFi stays
    // connected the whole time so there are no reconnects, hence the bench
    // test stayed clean for 9 min. Server resumes the instant recording stops
    // (state set by AppRecorder via setRecording()).
    if (recording) {
        if (!was_paused) {
            Serial.println("[NET] paused — WIFI_OFF (yielding radio to I2S capture)");
            // Pausing only our loop wasn't enough: the underlying IDF WiFi task
            // keeps retrying association in the background when the SSID isn't
            // reachable (at meetings, off-home WiFi). That competes with the
            // I2S DMA and crashes the device after ~13 min. Fully OFF the radio
            // so no background WiFi work can run at all.
            netDown();            // mDNS ended + URL dropped; re-init when WiFi comes back
            WiFi.mode(WIFI_OFF);
            was_connected_ = false;
            was_paused     = true;
        }
        return;
    }
    if (was_paused) {
        Serial.println("[NET] resumed — re-enabling WiFi");
        WiFi.mode(WIFI_STA);
        WiFi.setHostname(REC_HOSTNAME);
        // Always start at the top of the priority list: home first, then the
        // hotspot after one join timeout. Costs ~20 s on the road, but means a
        // device back home never stays parked on the phone's hotspot.
        joinNet(0);
        was_paused = false;
        // started is false; the connected-and-not-started branch below will
        // re-init mDNS + HTTP once association completes.
    }

    // Maintain the un-acked recording count for the status-bar counter. Recompute
    // only when flagged dirty (boot, and after each recording stops) — never on a
    // timer — so the UI thread never scans the card. We're idle here (recording
    // returns early above), so the SD bus is free; this also keeps the offline
    // backlog count fresh even before WiFi is up.
    if (pending_dirty_) {
        recomputePending();
        pending_dirty_ = false;
    }

    bool connected = (WiFi.status() == WL_CONNECTED);

    // Network lost (out of hotspot range, AP rebooted): tear down the services
    // bound to the old subnet and retry the same network first — the IDF
    // auto-reconnect is already on it; the timeout below rotates if it's gone.
    if (!connected && was_connected_) {
        Serial.printf("[NET] lost \"%s\"\n", kNets[net_idx_].ssid);
        was_connected_ = false;
        netDown();
        net_join_at_ = millis();
    }
    if (connected) was_connected_ = true;

    // Bring up mDNS + HTTP on each new association. mDNS is torn down whenever
    // WiFi drops or goes OFF for recording (netDown), so this re-runs the service
    // browse on every join — the network, and Headspace's IP, may have changed.
    if (connected && !started) {
        if (MDNS.begin(REC_HOSTNAME)) {
            MDNS.addService("http", "tcp", 80);
            MDNS.addServiceTxt("http", "tcp", "path", "/api/recordings");
        }
        resolveUploadUrl();      // browse for _otl-recordings._tcp (or fallback)
        if (!routes_registered_) {
            // Once only: WebServer appends handlers to a list, so re-registering
            // on every join leaked a handler set per recording.
            routes();
            routes_registered_ = true;
        }
        server.begin();          // no-op if already listening
        started        = true;
        upload_pending = true;   // push anything un-acked as soon as we're up
        // Real clock for TLS certificate validity (remote path). Non-blocking:
        // SNTP syncs in the background within a few seconds of association.
        configTime(0, 0, "pool.ntp.org", "time.google.com");
        Serial.printf("[NET] Up on \"%s\": http://%s.local  (%s)\n", kNets[net_idx_].ssid,
                      REC_HOSTNAME, WiFi.localIP().toString().c_str());
    }

    if (started) server.handleClient();

    // Pairing (Settings "Pair" / POST /api/pair): R0 goes to Headspace's LAN
    // address only — the token endpoint is refused on the public listener.
    if (started && !recording && remote_.pairPending()) {
        if (upload_url.length() == 0) resolveUploadUrl();
        String host;
        uint16_t port = 0;
        lanHostPort(host, port);
        if (remote_.pair(host, port, REC_HOSTNAME) == PAIR_OK) upload_pending = true;
    }

    // Push recordings to Headspace when idle — never mid-recording (WiFi is OFF
    // then anyway). One file per loop pass keeps handleClient() responsive.
    // upload_pending forces an immediate cycle (post-record, resync); otherwise
    // the periodic retry only fires when there's actually a backlog to clear, so
    // an all-sent device never re-scans the card on the 30s tick. After repeated
    // failures (unreachable/stalled endpoint) back the retry off so a dead
    // endpoint can't keep re-attempting — each attempt costs a short connect.
    uint32_t retry_ms = UPLOAD_RETRY_MS;            // 30s default
    // On failure, keep retrying every 60s indefinitely (each retry re-browses
    // mDNS above) so a device that arrives home recovers within a minute. No
    // 5-min give-up: a pending file must land eventually, not sit for hours.
    if (fail_streak_ >= 1) retry_ms = 60000UL;      // 1 min after any failure
    // Diag::ResumePending(): after a mid-recording restart, hold uploads until the
    // recorder has re-opened (or declined) the cut file (#4961) — pushing it now
    // would ack a fragment and split the meeting in Headspace.
    if (started && !recording && !Diag::ResumePending() && !upload_hold_ &&
        (upload_pending ||
         (pending_count_ > 0 && millis() - last_upload > retry_ms) ||
         (crash_pending_ && (int32_t)(millis() - crash_retry_at_) >= 0))) {
        uploadCycle();
    }

    // Connected but this network can't reach Headspace (e.g. on the hotspot at
    // home while the laptop is on home WiFi) — rotate so the backlog can land.
    if (connected && net_count() > 1 && pending_count_ > 0 &&
        fail_streak_ >= NET_ROTATE_FAILS) {
        Serial.printf("[NET] Headspace unreachable on \"%s\" after %d tries — next network\n",
                      kNets[net_idx_].ssid, fail_streak_);
        fail_streak_   = 0;
        was_connected_ = false;
        netDown();
        WiFi.disconnect();
        joinNet(net_idx_ + 1);
        return;
    }

    // Not associated: give the current network NET_JOIN_TIMEOUT_MS, then move on
    // down the list (wrapping). With one network this just re-begins it, which
    // replaces the old 15 s WiFi.reconnect() poke.
    if (!connected && millis() - net_join_at_ > NET_JOIN_TIMEOUT_MS) {
        joinNet(net_idx_ + 1);
    }
}

bool RecorderServer::consumeRecordRequest(uint32_t& secs) {
    if (record_req_secs_ == 0) return false;
    // Hold ~500 ms so the HTTP 200 actually drains: starting the capture powers
    // the radio down, and an un-flushed response would never reach the client.
    if (millis() - record_req_at_ms_ < 500) return false;
    secs             = record_req_secs_;
    record_req_secs_ = 0;
    return true;
}

bool RecorderServer::wifiConnected() { return WiFi.status() == WL_CONNECTED; }

String RecorderServer::hostUrl() { return String("http://") + REC_HOSTNAME + ".local"; }

void RecorderServer::routes() {
    server.on("/", HTTP_GET, [this]() { handleRoot(); });
    server.on("/api/recordings", HTTP_GET, [this]() { handleList(); });
    // Black box: this boot's summary + the persisted /DIAG.log. Readable over the
    // LAN so a mid-meeting restart can be diagnosed without a serial cable — the
    // exact gap that left the 2026-07-17 REC_032/033 cut-offs unexplained.
    server.on("/api/diag", HTTP_GET, [this]() { handleDiag(); });
    // Raw ELF core dump from the coredump partition (#4961); ?erase=1 clears it.
    server.on("/api/coredump", HTTP_GET, [this]() {
        if (recording) { server.send(503, "application/json", "{\"error\":\"recording\"}"); return; }
        size_t addr = 0, size = 0;
        if (server.hasArg("erase")) {
            esp_err_t e = esp_core_dump_image_erase();
            server.send(200, "text/plain", e == ESP_OK ? "erased\n" : "erase failed\n");
            return;
        }
        if (esp_core_dump_image_get(&addr, &size) != ESP_OK || size == 0) {
            server.send(404, "text/plain", "no core dump\n");
            return;
        }
        const esp_partition_t* part = esp_partition_find_first(
            ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_COREDUMP, nullptr);
        if (!part) { server.send(500, "text/plain", "no coredump partition\n"); return; }
        server.setContentLength(size);
        server.send(200, "application/octet-stream", "");
        static uint8_t buf[2048];
        size_t off = addr - part->address;   // image offset inside the partition
        for (size_t done = 0; done < size;) {
            size_t n = (size - done < sizeof(buf)) ? size - done : sizeof(buf);
            if (esp_partition_read(part, off + done, buf, n) != ESP_OK) break;
            server.sendContent((const char*)buf, n);
            done += n;
        }
    });
    // Bench: GET /api/screen -> raw RGB565 (big-endian, LV_COLOR_16_SWAP) of the
    // active screen, 320x240. Lets the UI be checked without eyes on the device.
    // Runs on the LVGL task (loop() shares it), buffer in PSRAM, freed after.
    server.on("/api/page", HTTP_POST, [this]() {
        bool ok = App_BenchGoto(server.arg("name").c_str());
        server.send(ok ? 200 : 409, "text/plain", ok ? "ok" : "refused");
    });
    server.on("/api/screen", HTTP_GET, [this]() {
        lv_obj_t* scr = lv_scr_act();
        uint32_t need = lv_snapshot_buf_size_needed(scr, LV_IMG_CF_TRUE_COLOR);
        uint8_t* buf = (uint8_t*)heap_caps_malloc(need, MALLOC_CAP_SPIRAM);
        if (!buf) { server.send(503, "text/plain", "no psram"); return; }
        lv_img_dsc_t dsc;
        if (lv_snapshot_take_to_buf(scr, LV_IMG_CF_TRUE_COLOR, &dsc, buf, need) != LV_RES_OK) {
            heap_caps_free(buf); server.send(500, "text/plain", "snapshot failed"); return;
        }
        server.sendHeader("X-Width", String(dsc.header.w));
        server.sendHeader("X-Height", String(dsc.header.h));
        server.setContentLength(dsc.data_size);
        server.send(200, "application/octet-stream", "");
        for (uint32_t o = 0; o < dsc.data_size; o += 4096) {
            uint32_t n = dsc.data_size - o; if (n > 4096) n = 4096;
            server.client().write(buf + o, n);
        }
        heap_caps_free(buf);
    });
    // Test/ops: POST /api/record?secs=N — start a fixed-duration capture that
    // auto-stops. The radio dies for the duration, so N is committed up front.
    server.on("/api/record", HTTP_POST, [this]() {
        if (recording) {
            server.send(503, "application/json", "{\"error\":\"recording\"}");
            return;
        }
        long secs = server.hasArg("secs") ? server.arg("secs").toInt() : 60;
        if (secs < 5)    secs = 5;
        if (secs > 7200) secs = 7200;   // 2 h ceiling — a runaway soak is not a feature
        record_req_secs_  = (uint32_t)secs;
        record_req_at_ms_ = millis();
        Serial.printf("[NET] remote record request: %lds\n", secs);
        server.send(200, "application/json",
                    String("{\"status\":\"starting\",\"secs\":") + String(secs) +
                        ",\"note\":\"wifi off until it stops\"}");
    });
    // Operational: clear the sent-tracking marker and force a re-push of every
    // recording on the next idle pass. Lets the upload path be re-driven without
    // a physical re-record (USB serial control is unavailable — Serial is on UART0
    // since ARDUINO_USB_CDC_ON_BOOT was dropped). Refused while recording.
    server.on("/api/resync", HTTP_POST, [this]() {
        if (recording) {
            server.send(503, "application/json", "{\"error\":\"recording\"}");
            return;
        }
        bool removed   = SD.remove(UPLOADED_MARKER);
        upload_pending = true;
        pending_dirty_ = true;  // every recording is un-acked again — recount
        burst_total_   = 0;     // start a fresh burst on the next cycle
        burst_sent_    = 0;
        Serial.printf("[NET] resync: ack marker %s — re-pushing all recordings\n",
                      removed ? "cleared" : "absent");
        server.send(200, "application/json",
                    String("{\"status\":\"resync\",\"ack_cleared\":") +
                        (removed ? "true" : "false") + "}");
    });
    // Ops: ask the device to pair (same as the Settings "Pair" button). Headspace
    // must have a pairing window open for this device, or R0 says pairing_closed.
    server.on("/api/pair", HTTP_POST, [this]() {
        remote_.requestPair();
        server.send(202, "application/json", "{\"status\":\"pairing requested\"}");
    });
    // Test: force the remote (Funnel) path even with Headspace on the LAN, so the
    // off-home route can be exercised from the bench. RAM only — reboot clears it.
    server.on("/api/upload-mode", HTTP_POST, [this]() {
        force_remote_ = server.hasArg("remote") && server.arg("remote") == "1";
        Serial.printf("[NET] upload mode: %s\n", force_remote_ ? "REMOTE (forced)" : "auto");
        server.send(200, "application/json",
                    String("{\"force_remote\":") + (force_remote_ ? "true" : "false") + "}");
    });
    // Bench: hold ALL uploads across reboots (NVS), so a crash/resume test never
    // lands a test WAV in Headspace (#4961). ?on=1 / ?on=0. Shown in /api/diag.
    server.on("/api/upload-hold", HTTP_POST, [this]() {
        upload_hold_ = server.hasArg("on") && server.arg("on") == "1";
        Preferences p;
        if (p.begin("recorder", false)) { p.putBool("up_hold", upload_hold_); p.end(); }
        Serial.printf("[NET] upload hold: %s\n", upload_hold_ ? "ON" : "off");
        server.send(200, "application/json",
                    String("{\"upload_hold\":") + (upload_hold_ ? "true" : "false") + "}");
    });
    // Bench: mark one recording as already sent so it never uploads (?name=REC_091.wav).
    server.on("/api/mark-sent", HTTP_POST, [this]() {
        if (recording) { server.send(503, "application/json", "{\"error\":\"recording\"}"); return; }
        String name = server.arg("name");
        if (!is_recording_file(name)) { server.send(400, "text/plain", "bad name\n"); return; }
        bus_take();
        bool exists = SD.exists("/" + name);
        bool acked  = exists && fileAcked(name);
        if (exists && !acked) ackFile(name);
        bus_give();
        pending_dirty_ = true;
        server.send(exists ? 200 : 404, "text/plain", exists ? "marked sent\n" : "no such file\n");
    });
    // Bench (#4961): point uploads at a _test-bound Headspace (NVS, survives the
    // reboot a crash test needs). While set, ONLY crash reports are sent — WAVs
    // wait, so no real recording is ever acked by a test instance. Empty clears.
    server.on("/api/bench/upload-url", HTTP_POST, [this]() {
        String u = server.arg("url");
        if (u.length() && !u.startsWith("http://")) { server.send(400, "text/plain", "http:// only\n"); return; }
        url_override_ = u;
        Preferences p;
        if (p.begin("recorder", false)) {
            if (u.length()) p.putString("url_ovr", u); else p.remove("url_ovr");
            p.end();
        }
        resolveUploadUrl();
        fail_streak_ = 0;
        server.send(200, "text/plain", "upload_url=" + upload_url + "\n");
    });
    // Bench (#4961): paint the restart note on the idle recorder screen.
    server.on("/api/bench/note", HTTP_POST, [this]() {
        bool ok = AppRecorder_BenchNote(server.arg("msg").c_str());
        server.send(ok ? 200 : 409, "text/plain", ok ? "note set\n" : "recorder page not idle\n");
    });
    // Bench (#4961): deliberate PANIC while idle, to prove the core dump and the
    // crash report end to end. Refused while recording. Use with upload-hold on.
    server.on("/api/bench/panic", HTTP_POST, [this]() {
        if (recording) { server.send(503, "application/json", "{\"error\":\"recording\"}"); return; }
        server.send(200, "text/plain", "panicking in 500 ms\n");
        delay(500);
        Serial.println("[BENCH] deliberate panic");
        abort();
    });
    // Bench: drop every queued crash report (test reports must never reach Headspace).
    server.on("/api/crash-reports/clear", HTTP_POST, [this]() {
        if (recording) { server.send(503, "application/json", "{\"error\":\"recording\"}"); return; }
        int n = 0;
        String id, json, core;
        while (CrashReport::NextPending(id, json, core) && n < 50) { CrashReport::Done(id); n++; }
        server.send(200, "text/plain", String("cleared ") + n + "\n");
    });
    server.onNotFound([this]() { handleDownload(); });  // /rec/<name>
}

// Return just the basename of an SD path ("/REC_001.wav" -> "REC_001.wav").
static String basename_of(const String& path) {
    int slash = path.lastIndexOf('/');
    return slash >= 0 ? path.substring(slash + 1) : path;
}

static bool is_recording_file(const String& base) {
    return base.startsWith("REC_") && base.endsWith(".wav");
}

void RecorderServer::handleList() {
    if (recording) {
        server.send(503, "application/json", "{\"error\":\"recording\"}");
        return;
    }
    String json = "[";
    File dir = SD.open("/");
    if (dir) {
        bool first = true;
        for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
            String base = basename_of(String(f.name()));
            if (!f.isDirectory() && is_recording_file(base)) {
                if (!first) json += ",";
                first = false;
                json += "{\"name\":\"" + base + "\",\"size\":" +
                        String((uint32_t)f.size()) + "}";
            }
            f.close();
        }
        dir.close();
    }
    json += "]";
    server.send(200, "application/json", json);
}

void RecorderServer::handleDownload() {
    if (recording) {
        server.send(503, "text/plain", "recording");
        return;
    }
    String uri = server.uri();  // expect /rec/REC_NNN.wav
    if (!uri.startsWith("/rec/")) {
        server.send(404, "text/plain", "not found");
        return;
    }
    String name = uri.substring(5);
    // Also queued crash reports (#4961): /rec/CRASH_000003.core | .json
    bool crash_file = name.startsWith("CRASH_") && (name.endsWith(".core") || name.endsWith(".json"));
    if (name.indexOf('/') >= 0 || (!is_recording_file(name) && !crash_file)) {
        server.send(400, "text/plain", "bad name");
        return;
    }
    String path = "/" + name;
    if (!SD.exists(path)) {
        server.send(404, "text/plain", "not found");
        return;
    }
    File f = SD.open(path, FILE_READ);
    if (!f) {
        server.send(500, "text/plain", "open failed");
        return;
    }
    server.sendHeader("Content-Disposition", "attachment; filename=\"" + name + "\"");
    size_t sent = server.streamFile(f, "audio/wav");
    f.close();
    // Diagnostics-only pull now: ack happens in the upload response handler
    // (push model), never on a served pull.
    Serial.printf("[NET] served %s (%u bytes)\n", name.c_str(), (uint32_t)sent);
}

void RecorderServer::handleRoot() {
    server.send(200, "text/plain",
                "otageLabs CoreS3 meeting recorder\n"
                "GET /api/recordings   list recordings (JSON)\n"
                "GET /rec/<name>       download a WAV\n"
                "GET /api/diag         boot/crash log (why the last recording stopped)\n"
                "GET /api/coredump     raw ELF core dump of the last PANIC (?erase=1 clears)\n");
}

// Black box readout. Returns this boot's summary followed by the full persisted
// /DIAG.log, newest boot last. Refused while recording (the card is the writer's).
void RecorderServer::handleDiag() {
    if (recording) {
        server.send(503, "application/json", "{\"error\":\"recording\"}");
        return;
    }
    String out = "== this boot ==\n";
    out += Diag::BootSummary();

    // Live supply state, measured now. Settles "was it on USB or battery?" without
    // anyone having to remember: charging=1 means VBUS is feeding it.
    {
        Page::AppPowerModel pm;
        uint16_t mv  = pm.SampleBatteryMv();
        uint8_t  chg = pm.AxpBatIsCharging();
        out += "\n\n== live power ==\n";
        out += "vbat=" + String(mv) + "mV pct=" +
               String(mv ? Page::AppPowerModel::BatteryPercentFromMv(mv) : 0) +
               "% charging=" + String(chg) + "  (0=none 1=charging 2=discharging)\n";
    }
    out += "\n== network ==\n";
    out += "ssid=\"" + netName() + "\" ip=" + WiFi.localIP().toString() +
           " rssi=" + String(WiFi.RSSI()) + " upload_url=" +
           (upload_url.length() ? upload_url : String("(none)")) + "\n";

    {
        RemoteStatus rs = remote_.status();
        time_t now      = time(nullptr);
        out += "\n== remote ==\n";
        out += String("token=") + (rs.has_token ? ("..." + rs.token_last4) : String("absent")) +
               (rs.token_rejected ? " REJECTED" : "") + " issued=" +
               (rs.issued_at.length() ? rs.issued_at : String("-")) + " force_remote=" +
               (force_remote_ ? "1" : "0") + " upload_hold=" + (upload_hold_ ? "1" : "0") +
               (url_override_.length() ? " BENCH_URL=" + url_override_ : String("")) + " clock=" + (now > 1735689600L ? "synced" : "unsynced") +
               "\nlast=" + (rs.last_result.length() ? rs.last_result : String("-")) + "\n";
    }

    // Core dump (#4961): a PANIC now leaves an ELF dump in flash. The summary
    // names the crashing task + PC + backtrace; resolve it with
    // xtensa-esp32s3-elf-addr2line against the matching firmware.elf. Full dump:
    // GET /api/coredump (decode with esp-coredump).
    {
        out += "\n== coredump ==\n";
        size_t addr = 0, size = 0;
        if (esp_core_dump_image_get(&addr, &size) != ESP_OK) {
            out += "none\n";
        } else {
            out += "present size=" + String((uint32_t)size);
            esp_core_dump_summary_t* sm =
                (esp_core_dump_summary_t*)heap_caps_malloc(sizeof(esp_core_dump_summary_t), MALLOC_CAP_DEFAULT);
            if (sm && esp_core_dump_get_summary(sm) == ESP_OK) {
                char line[160];
                char sha[17] = {0};
                memcpy(sha, sm->app_elf_sha256, 16);
                snprintf(line, sizeof(line), " task=%.16s pc=0x%08lx cause=%lu vaddr=0x%08lx elf=%s\nbt:",
                         sm->exc_task, (unsigned long)sm->exc_pc,
                         (unsigned long)sm->ex_info.exc_cause, (unsigned long)sm->ex_info.exc_vaddr, sha);
                out += line;
                for (uint32_t i = 0; i < sm->exc_bt_info.depth && i < 16; i++) {
                    snprintf(line, sizeof(line), " 0x%08lx", (unsigned long)sm->exc_bt_info.bt[i]);
                    out += line;
                }
                if (sm->exc_bt_info.corrupted) out += " (corrupted)";
            }
            if (sm) heap_caps_free(sm);
            out += "\n";
        }
    }

    out += "\n== crash reports ==\npending=" + String(CrashReport::PendingCount()) + "\n";
    {
        String id, json, core;
        if (CrashReport::NextPending(id, json, core))
            out += "oldest: " + json + (core.length() ? "\ncore: " + core : String("")) + "\n";
    }

    out += "\n== " DIAG_LOG_PATH " ==\n";

    bus_take();
    File f = SD.open(DIAG_LOG_PATH, FILE_READ);
    if (f) {
        while (f.available()) out += (char)f.read();
        f.close();
    } else {
        out += "(no log on card yet)\n";
    }
    bus_give();

    server.send(200, "text/plain", out);
}

bool RecorderServer::fileAcked(const String& name) {
    File f = SD.open(UPLOADED_MARKER, FILE_READ);
    if (!f) return false;
    bool found = false;
    while (f.available()) {
        String line = f.readStringUntil('\n');
        line.trim();
        if (line == name) {
            found = true;
            break;
        }
    }
    f.close();
    return found;
}

void RecorderServer::ackFile(const String& name) {
    File f = SD.open(UPLOADED_MARKER, FILE_APPEND);
    if (!f) return;
    f.println(name);
    f.close();
}

// Discover the Headspace upload endpoint. mDNS service browse takes priority;
// the compile-time HEADSPACE_UPLOAD_URL is the fallback when the browse finds
// nothing. If neither resolves, upload_url stays empty and uploads are disabled.
// NOTE: queryService takes the bare service/proto — the lib prepends the '_'.
// Passing "_otl-recordings"/"_tcp" makes the browse silently return 0 results.
static bool same_subnet(IPAddress a, IPAddress b, IPAddress mask) {
    return ((uint32_t)a & (uint32_t)mask) == ((uint32_t)b & (uint32_t)mask);
}

void RecorderServer::resolveUploadUrl() {
    upload_url = "";
    if (url_override_.length()) {   // bench target (#4961) — see /api/bench/upload-url
        upload_url = url_override_;
        Serial.printf("[NET] upload endpoint via BENCH override: %s\n", upload_url.c_str());
        return;
    }
    IPAddress local = WiFi.localIP();
    IPAddress mask  = WiFi.subnetMask();

    // 1. Service browse: gives the port, and an IP that may be stale (see
    //    HEADSPACE_MDNS_HOST).
    IPAddress svc_ip;
    uint16_t  port = 0;
    int n = MDNS.queryService("otl-recordings", "tcp");
    if (n > 0) {
        svc_ip = MDNS.IP(0);
        port   = MDNS.port(0);
        Serial.printf("[NET] mDNS service: %s:%u (host %s)%s\n", svc_ip.toString().c_str(),
                      port, MDNS.hostname(0).c_str(),
                      same_subnet(svc_ip, local, mask) ? "" : "  [off-subnet — stale advert?]");
    }

    // 2. Host query: live IP for the laptop on THIS network. Preferred whenever it
    //    answers, because the advert's IP is fixed at Headspace start.
    IPAddress host_ip;
    if (strlen(HEADSPACE_MDNS_HOST) > 0) {
        host_ip = MDNS.queryHost(HEADSPACE_MDNS_HOST, 2000);
        if ((uint32_t)host_ip != 0)
            Serial.printf("[NET] mDNS host %s.local -> %s\n", HEADSPACE_MDNS_HOST,
                          host_ip.toString().c_str());
    }

    IPAddress use_ip;
    if ((uint32_t)host_ip != 0)     use_ip = host_ip;
    else if (n > 0)                 use_ip = svc_ip;
    if ((uint32_t)use_ip != 0) {
        if (port == 0) port = HEADSPACE_PORT;
        upload_url = String("http://") + use_ip.toString() + ":" + String(port) +
                     "/api/uploads/recordings";
        Serial.printf("[NET] upload endpoint: %s\n", upload_url.c_str());
        return;
    }
    if (strlen(HEADSPACE_UPLOAD_URL) > 0) {
        upload_url = HEADSPACE_UPLOAD_URL;
        Serial.printf("[NET] upload endpoint via fallback URL: %s\n", upload_url.c_str());
        return;
    }
    Serial.println("[NET] no upload endpoint (mDNS browse empty, no fallback URL) — uploads disabled");
}

// Headspace's LAN host/port from the resolved upload_url ("http://IP:PORT/...").
// Empty host when no LAN Headspace was found.
void RecorderServer::lanHostPort(String& host, uint16_t& port) {
    host = "";
    port = 0;
    if (!upload_url.startsWith("http://")) return;
    String u  = upload_url.substring(7);
    int slash = u.indexOf('/');
    if (slash >= 0) u = u.substring(0, slash);
    int colon = u.indexOf(':');
    port = colon >= 0 ? (uint16_t)u.substring(colon + 1).toInt() : 80;
    host = colon >= 0 ? u.substring(0, colon) : u;
}

// Extract an integer "bytes_written" value from a small JSON body like
// {"filename":"REC_001.wav","bytes_written":12345}. Returns -1 if absent.
// The response is a tiny fixed-shape object, so a string scan avoids pulling in
// a JSON library on the constrained device.
static long parse_bytes_written(const String& body) {
    int key = body.indexOf("\"bytes_written\"");
    if (key < 0) return -1;
    int colon = body.indexOf(':', key);
    if (colon < 0) return -1;
    int i = colon + 1;
    while (i < (int)body.length() && (body[i] == ' ' || body[i] == '\t')) i++;
    long val = 0;
    bool any = false;
    while (i < (int)body.length() && body[i] >= '0' && body[i] <= '9') {
        val = val * 10 + (body[i] - '0');
        any = true;
        i++;
    }
    return any ? val : -1;
}

// Push the oldest un-acked recording to Headspace. One file per call so the web
// server stays responsive between uploads. Streams the WAV body straight off SD
// (never buffered in RAM) and acks only on a 201 whose bytes_written matches the
// bytes sent — a confirmed disk write, not "bytes received".
// Count un-acked, non-empty recordings on the SD card. Called only when
// pending_dirty_ is set (boot, recording stop, resync) — never on a timer — so
// the cost stays off the UI refresh path.
void RecorderServer::recomputePending() {
    int n = 0;
    File dir = SD.open("/");
    if (dir) {
        for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
            String base = basename_of(String(f.name()));
            if (!f.isDirectory() && is_recording_file(base) && f.size() > 44 &&
                !fileAcked(base)) {
                n++;
            }
            f.close();
        }
        dir.close();
    }
    pending_count_ = n;
}

// In-memory snapshot for the status-bar counter (no SD access — safe to call
// from the UI thread on every refresh).
UploadStatus RecorderServer::uploadStatus() {
    UploadStatus s;
    s.pending = (pending_count_ < 0) ? 0 : pending_count_;
    s.index   = burst_sent_ + 1;
    s.total   = burst_total_;
    uint32_t now = millis();
    if (sending_now_)             s.state = 1;  // POST in flight
    else if (now < done_until_)   s.state = 2;  // transient ✓ (all sent)
    else if (now < failed_until_) s.state = 3;  // transient ⚠ (cycle failed)
    else                          s.state = 0;  // idle (show backlog or nothing)
    return s;
}

// Stream one WAV to the upload endpoint over a raw WiFiClient. The card is read
// in small blocks (SPI bus held only per block) and LVGL is serviced between
// blocks, so neither the bus nor the main loop is held for the whole transfer —
// the screen and touch stay alive throughout. A short connect timeout and
// bounded read/write waits mean an unreachable or stalled endpoint fast-fails
// instead of freezing the UI (the bug the blocking HTTPClient.sendRequest had).
int RecorderServer::postFileChunked(const String& name, fs::File& file, size_t fileSize,
                                    long& out_written) {
    out_written = -1;

    // Parse upload_url ("http://HOST:PORT/PATH") into host / port / path.
    String u = upload_url;
    if (!u.startsWith("http://")) return -1;
    u = u.substring(7);
    int slash = u.indexOf('/');
    String hostport = (slash >= 0) ? u.substring(0, slash) : u;
    String path     = (slash >= 0) ? u.substring(slash)    : String("/");
    uint16_t port = 80;
    String host = hostport;
    int colon = hostport.indexOf(':');
    if (colon >= 0) {
        host = hostport.substring(0, colon);
        port = (uint16_t)hostport.substring(colon + 1).toInt();
    }

    WiFiClient client;
    // Short connect timeout: an unreachable endpoint must not hang the UI.
    if (!client.connect(host.c_str(), port, 2500)) return -1;

    // Request line + headers with an explicit Content-Length (we stream the body
    // ourselves below).
    String hdr;
    hdr  = "POST " + path + " HTTP/1.1\r\n";
    hdr += "Host: " + host + ":" + String(port) + "\r\n";
    hdr += "Content-Type: audio/wav\r\n";
    hdr += "X-Device-Id: " + String(REC_HOSTNAME) + "\r\n";
    hdr += "X-Filename: " + name + "\r\n";
    hdr += "X-File-Size: " + String((uint32_t)fileSize) + "\r\n";
    hdr += "Content-Length: " + String((uint32_t)fileSize) + "\r\n";
    hdr += "Connection: close\r\n\r\n";
    client.print(hdr);

    // Body: SD-read -> socket-write, block by block, pumping LVGL each block so
    // the UI never freezes mid-transfer.
    static uint8_t buf[4096];
    size_t remaining = fileSize;
    while (remaining > 0) {
        if (!client.connected()) { client.stop(); return -1; }
        size_t want = (remaining < sizeof(buf)) ? remaining : sizeof(buf);
        bus_take();
        int r = file.read(buf, want);
        bus_give();
        if (r <= 0) { client.stop(); return -1; }

        size_t sent = 0;
        uint32_t wstart = millis();
        while (sent < (size_t)r) {
            size_t w = client.write(buf + sent, (size_t)r - sent);
            if (w > 0) {
                sent += w;
                wstart = millis();
            } else {
                if (millis() - wstart > 8000) { client.stop(); return -1; }  // stalled
                lv_timer_handler();  // keep the UI alive while the socket drains
                if (recording) { client.stop(); return -2; }  // capture needs the radio off
                delay(2);
            }
        }
        remaining -= (size_t)r;
        lv_timer_handler();          // service screen + touch between blocks
        // Record pressed mid-upload: drop the transfer now so loop() can power the
        // radio down. The file stays un-acked and goes again after the recording.
        if (recording) { client.stop(); return -2; }
    }

    // Response: status line + small JSON body, bounded wait, UI pumped.
    String resp;
    uint32_t rstart = millis();
    while (millis() - rstart < 8000) {
        while (client.available()) {
            resp += (char)client.read();
            rstart = millis();
        }
        if (!client.connected() && !client.available()) break;
        if (resp.length() > 3072) break;  // response is tiny; cap defensively
        lv_timer_handler();
        delay(2);
    }
    client.stop();

    int status = -1;
    int sp = resp.indexOf(' ');
    if (sp >= 0 && (int)resp.length() >= sp + 4) status = resp.substring(sp + 1, sp + 4).toInt();
    out_written = parse_bytes_written(resp);
    return status;
}

void RecorderServer::uploadCycle() {
    last_upload    = millis();
    upload_pending = false;

    // Re-browse for the Headspace endpoint whenever we have work and either don't
    // know it yet or the last push failed. The laptop's IP changes as it moves
    // between the phone hotspot (on the road) and the home network, but the device
    // stays associated to home WiFi the whole time — so the one-shot resolve at
    // WiFi-up (loop()) never re-runs and upload_url goes stale, pushing to a dead
    // address forever (the 120-min Friday file that never landed). A fresh mDNS
    // browse here means a device that arrives home re-finds the laptop on the next
    // retry. Only re-resolve on failure/empty so a healthy URL (fail_streak_==0) is
    // never disturbed by a transient mDNS miss. Cheap: runs only with a backlog.
    if (upload_url.length() == 0 || fail_streak_ > 0) {
        resolveUploadUrl();
    }
    // Route: Headspace on this LAN -> plain HTTP (unchanged home path). Not on
    // the LAN (hotspot, laptop at home) -> HTTPS via the Funnel with the token.
    const bool use_remote = force_remote_ || upload_url.length() == 0;
    if (use_remote && !remote_.hasToken()) {  // no route at all — retry next cycle
        fail_streak_++;                       // counts toward the network-rotate threshold
        return;
    }

    // Crash reports first (#4961): one per cycle, ahead of any WAV. A failure
    // backs off 5 min and falls through to the WAVs — a missing or broken
    // Headspace endpoint must never hold the recordings back.
    if (crash_pending_ && (int32_t)(millis() - crash_retry_at_) >= 0) {
        String id, json, core_path;
        if (!CrashReport::NextPending(id, json, core_path)) {
            crash_pending_ = false;
        } else {
            String lh;
            uint16_t lp = 0;
            if (!use_remote) lanHostPort(lh, lp);
            File core;
            size_t csz = 0;
            if (core_path.length()) {
                bus_take();
                core = SD.open(core_path, FILE_READ);
                bus_give();
                csz = core ? core.size() : 0;
            }
            RemoteResult r = remote_.sendCrash(lh, lp, id, json, core ? &core : nullptr, csz, &recording);
            if (core) core.close();
            if (r == RU_OK) {
                CrashReport::Done(id);
                upload_pending = true;   // next report or WAV on the next pass
                return;
            }
            Serial.printf("[CRASH] send %s failed (%d) — retry in 5 min, WAVs continue\n", id.c_str(), (int)r);
            crash_retry_at_ = millis() + 300000UL;
        }
    }

    // Bench target set: crash reports only. Real recordings never go to (or get
    // acked by) a test instance.
    if (url_override_.length()) return;

    // Find the first un-acked, non-empty recording (oldest-first by directory
    // order). One per cycle; the rest follow on subsequent ticks.
    String name;
    File dir = SD.open("/");
    if (dir) {
        for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
            String base = basename_of(String(f.name()));
            if (!f.isDirectory() && is_recording_file(base) && f.size() > 44 &&
                !fileAcked(base)) {
                name = base;
                f.close();
                break;
            }
            f.close();
        }
        dir.close();
    }
    if (name.length() == 0) {  // nothing un-acked — burst complete/empty
        burst_total_ = 0;
        burst_sent_  = 0;
        return;
    }

    // First file of a fresh burst: snapshot how many are queued so the counter
    // can render "i/N" steadily across the whole burst.
    if (burst_total_ == 0) {
        burst_total_ = (pending_count_ > 0) ? pending_count_ : 1;
        burst_sent_  = 0;
    }

    String path = "/" + name;
    File file = SD.open(path, FILE_READ);
    if (!file) {
        Serial.printf("[NET] upload: open failed %s\n", name.c_str());
        return;
    }
    size_t fileSize = file.size();

    // Surface "⬆ i/N" up front. The chunked sender below keeps the UI live the
    // whole transfer, but paint progress immediately so it shows at once.
    sending_now_ = true;
    Page::StatusBar::PokeUpload();

    long written = -1;
    int  code    = -1;
    bool ok      = false;
    bool aborted = false;
    if (use_remote) {
        RemoteResult r = remote_.upload(name, file, fileSize, &recording);
        ok      = (r == RU_OK);
        aborted = (r == RU_ABORTED);
        code    = -100 - (int)r;  // log only
        written = ok ? (long)fileSize : -1;
    } else {
        code    = postFileChunked(name, file, fileSize, written);
        ok      = (code == 201 && written == (long)fileSize);
        aborted = (code == -2);
    }
    file.close();
    sending_now_ = false;

    if (aborted) {
        // Recording started mid-transfer — not a failure. Remote resumes from the
        // server's offset; LAN re-sends. Both after the recording stops.
        Serial.printf("[NET] upload %s paused for recording\n", name.c_str());
        Page::StatusBar::PokeUpload(true);
        return;
    }

    if (ok) {
        ackFile(name);
        if (pending_count_ > 0) pending_count_--;
        burst_sent_++;
        fail_streak_ = 0;
        Serial.printf("[NET] uploaded + acked %s (%u bytes, %s) [%d/%d]\n", name.c_str(),
                      (uint32_t)fileSize, use_remote ? "remote" : "LAN", burst_sent_, burst_total_);
        if (pending_count_ <= 0) {
            // Whole backlog cleared — transient ✓, then the counter hides.
            burst_total_ = 0;
            burst_sent_  = 0;
            done_until_  = millis() + 2000;
            Page::StatusBar::PokeUpload(true);
        } else {
            upload_pending = true;  // immediately try the next un-acked file
            Page::StatusBar::PokeUpload();
        }
    } else {
        // Transport error, non-201, or a short write — leave un-acked, bump the
        // failure streak (drives retry backoff in loop()), show the ⚠ transient.
        fail_streak_++;
        Serial.printf("[NET] upload %s failed (http=%d written=%ld) — backoff, retry later\n",
                      name.c_str(), code, written);
        failed_until_ = millis() + 2000;
        Page::StatusBar::PokeUpload(true);
    }
}

}  // namespace Net
