#include "RemoteUpload.h"

#include <FS.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiClient.h>
#include <WiFiClientSecure.h>
#include <time.h>
#include "freertos/semphr.h"
#include "lvgl.h"
#include "isrg_roots.h"

extern SemaphoreHandle_t g_spi_bus_mutex;  // LCD + SD share the SPI bus

namespace Net {

static void bus_take() { if (g_spi_bus_mutex) xSemaphoreTake(g_spi_bus_mutex, portMAX_DELAY); }
static void bus_give() { if (g_spi_bus_mutex) xSemaphoreGive(g_spi_bus_mutex); }

#define NVS_NS        "remote"
#define IO_TIMEOUT_MS 15000UL   // per read/write stall; hotspot uplink can pause
#define BODY_CAP      4096      // every R0-R3 response is a small JSON object
// TLS validity checks need a real clock. Anything before this is "not synced".
#define TIME_SANE_EPOCH 1735689600L  // 2025-01-01T00:00:00Z

// ── tiny JSON field readers (fixed-shape responses; no JSON lib on device) ──

static int key_pos(const String& b, const char* key) {
    String k = String("\"") + key + "\"";
    int p = b.indexOf(k);
    if (p < 0) return -1;
    int c = b.indexOf(':', p + k.length());
    if (c < 0) return -1;
    c++;
    while (c < (int)b.length() && (b[c] == ' ' || b[c] == '\t')) c++;
    return c;
}

static long json_int(const String& b, const char* key) {
    int i = key_pos(b, key);
    if (i < 0) return -1;
    long v = 0;
    bool any = false;
    while (i < (int)b.length() && b[i] >= '0' && b[i] <= '9') {
        v = v * 10 + (b[i] - '0');
        any = true;
        i++;
    }
    return any ? v : -1;
}

static String json_str(const String& b, const char* key) {
    int i = key_pos(b, key);
    if (i < 0 || b[i] != '"') return String("");
    int e = b.indexOf('"', i + 1);
    return e < 0 ? String("") : b.substring(i + 1, e);
}

static bool json_true(const String& b, const char* key) {
    int i = key_pos(b, key);
    return i >= 0 && b.startsWith("true", i);
}

// Headspace errors: {"error": {"code": "...", ...}, ...}. Match on code, not status.
static String err_code(const String& b) { return json_str(b, "code"); }

// ── HTTP/1.1 over any Client (plain on the LAN, TLS through the Funnel) ──

static void pump() { lv_timer_handler(); }

static bool aborted(const volatile bool* f) { return f && *f; }

// Read one response. Handles Content-Length and chunked bodies; sets keep=false
// when the server will close. Returns HTTP status, or -1 on transport error.
static int read_response(Client& c, String& body, bool& keep, const volatile bool* abort_flag) {
    body = "";
    keep = true;
    String line;
    int status = -1;
    long content_len = -1;
    bool chunked = false;
    bool in_headers = true;
    uint32_t t = millis();

    // Headers, line by line.
    while (in_headers) {
        while (c.available()) {
            char ch = (char)c.read();
            t = millis();
            if (ch == '\r') continue;
            if (ch != '\n') {
                if (line.length() < 512) line += ch;
                continue;
            }
            if (line.length() == 0) { in_headers = false; break; }
            if (status < 0) {
                int sp = line.indexOf(' ');
                if (sp > 0) status = line.substring(sp + 1, sp + 4).toInt();
            } else {
                String l = line;
                l.toLowerCase();
                if (l.startsWith("content-length:")) content_len = l.substring(15).toInt();
                else if (l.startsWith("transfer-encoding:") && l.indexOf("chunked") > 0) chunked = true;
                else if (l.startsWith("connection:") && l.indexOf("close") > 0) keep = false;
            }
            line = "";
        }
        if (!in_headers) break;
        if (!c.connected() && !c.available()) { keep = false; return status > 0 ? status : -1; }
        if (millis() - t > IO_TIMEOUT_MS || aborted(abort_flag)) { keep = false; return -1; }
        pump();
        delay(2);
    }

    // Body.
    auto read_n = [&](long n) -> bool {
        uint32_t tt = millis();
        while (n > 0) {
            if (c.available()) {
                char ch = (char)c.read();
                if ((int)body.length() < BODY_CAP) body += ch;
                n--;
                tt = millis();
                continue;
            }
            if (!c.connected()) return false;
            if (millis() - tt > IO_TIMEOUT_MS || aborted(abort_flag)) return false;
            pump();
            delay(2);
        }
        return true;
    };
    auto read_line = [&](String& out) -> bool {
        out = "";
        uint32_t tt = millis();
        while (true) {
            if (c.available()) {
                char ch = (char)c.read();
                tt = millis();
                if (ch == '\r') continue;
                if (ch == '\n') return true;
                if (out.length() < 64) out += ch;
                continue;
            }
            if (!c.connected()) return false;
            if (millis() - tt > IO_TIMEOUT_MS || aborted(abort_flag)) return false;
            pump();
            delay(2);
        }
    };

    if (chunked) {
        String sz;
        while (true) {
            if (!read_line(sz)) { keep = false; return -1; }
            long n = strtol(sz.c_str(), nullptr, 16);
            if (n <= 0) { read_line(sz); break; }  // trailing CRLF after the 0 chunk
            if (!read_n(n)) { keep = false; return -1; }
            read_line(sz);                           // CRLF after each chunk
        }
    } else if (content_len >= 0) {
        if (!read_n(content_len)) { keep = false; return -1; }
    } else {
        // No length: body runs to close.
        uint32_t tt = millis();
        while (c.connected() || c.available()) {
            while (c.available()) {
                char ch = (char)c.read();
                if ((int)body.length() < BODY_CAP) body += ch;
                tt = millis();
            }
            if (millis() - tt > IO_TIMEOUT_MS) break;
            pump();
            delay(2);
        }
        keep = false;
    }
    return status;
}

static void send_head(Client& c, const char* method, const String& host, const String& path,
                      const String& extra, size_t content_len, const char* content_type) {
    String h;
    h.reserve(256 + extra.length());
    h  = String(method) + " " + path + " HTTP/1.1\r\n";
    h += "Host: " + host + "\r\n";
    h += extra;
    if (content_type) h += String("Content-Type: ") + content_type + "\r\n";
    h += "Content-Length: " + String((uint32_t)content_len) + "\r\n";
    h += "Connection: keep-alive\r\n\r\n";
    c.print(h);
}

// Write all of buf, pumping the UI while the socket drains.
static bool write_all(Client& c, const uint8_t* buf, size_t n, const volatile bool* abort_flag) {
    size_t sent = 0;
    uint32_t t = millis();
    while (sent < n) {
        size_t w = c.write(buf + sent, n - sent);
        if (w > 0) { sent += w; t = millis(); continue; }
        if (!c.connected() || millis() - t > IO_TIMEOUT_MS || aborted(abort_flag)) return false;
        pump();
        delay(2);
    }
    return true;
}

static bool parse_https(const String& url, String& host, uint16_t& port) {
    if (!url.startsWith("https://")) return false;
    String u = url.substring(8);
    int slash = u.indexOf('/');
    if (slash >= 0) u = u.substring(0, slash);
    port = 443;
    int colon = u.indexOf(':');
    if (colon >= 0) {
        port = (uint16_t)u.substring(colon + 1).toInt();
        u    = u.substring(0, colon);
    }
    host = u;
    return host.length() > 0 && port > 0;
}

// ── persistence ──

void RemoteUploader::begin() {
    Preferences p;
    if (!p.begin(NVS_NS, true)) return;  // read-only; absent namespace = no token
    token_     = p.getString("token", "");
    base_url_  = p.getString("base", "");
    issued_at_ = p.getString("issued", "");
    rejected_  = p.getBool("rej", false);
    p.end();
    Serial.printf("[REMOTE] token %s%s, base %s\n",
                  token_.length() ? "present" : "absent", rejected_ ? " (REJECTED)" : "",
                  base_url_.length() ? base_url_.c_str() : "(none)");
}

void RemoteUploader::save() {
    Preferences p;
    if (!p.begin(NVS_NS, false)) return;
    p.putString("token", token_);
    p.putString("base", base_url_);
    p.putString("issued", issued_at_);
    p.putBool("rej", rejected_);
    p.end();
}

RemoteStatus RemoteUploader::status() const {
    RemoteStatus s;
    s.has_token      = token_.length() > 0;
    s.token_rejected = rejected_;
    s.pair_pending   = pair_pending_;
    s.token_last4    = token_.length() >= 4 ? token_.substring(token_.length() - 4) : String("");
    s.issued_at      = issued_at_;
    s.last_result    = last_result_;
    s.last_at_ms     = last_at_ms_;
    return s;
}

// ── R0: pair on the home LAN ──

PairResult RemoteUploader::pair(const String& lan_host, uint16_t lan_port, const char* device_id) {
    pair_pending_ = false;
    if (lan_host.length() == 0) {
        setResult("Pair failed: Headspace not found on WiFi");
        return PAIR_NO_HOST;
    }
    WiFiClient c;
    if (!c.connect(lan_host.c_str(), lan_port, 2500)) {
        setResult("Pair failed: can't reach Headspace");
        return PAIR_FAILED;
    }
    send_head(c, "POST", lan_host + ":" + String(lan_port), "/api/recorder/device/token",
              String("X-Device-Id: ") + device_id + "\r\n", 0, nullptr);
    String body;
    bool keep;
    int st = read_response(c, body, keep, nullptr);
    c.stop();

    if (st == 201) {
        String tok  = json_str(body, "token");
        String base = json_str(body, "public_base_url");
        String host;
        uint16_t port;
        if (tok.length() == 0 || !parse_https(base, host, port)) {
            setResult("Pair failed: bad response");
            return PAIR_FAILED;
        }
        token_     = tok;
        base_url_  = base;
        issued_at_ = json_str(body, "issued_at");
        rejected_  = false;
        save();
        Serial.printf("[REMOTE] paired — token ...%s, base %s\n",
                      token_.substring(token_.length() - 4).c_str(), base_url_.c_str());
        setResult("Paired");
        return PAIR_OK;
    }
    String code = err_code(body);
    Serial.printf("[REMOTE] pair refused http=%d code=%s\n", st, code.c_str());
    if (code == "pairing_closed") { setResult("Open pairing in Headspace, then Pair"); return PAIR_CLOSED; }
    if (code == "lan_only")       { setResult("Pair failed: not on home network");   return PAIR_LAN_ONLY; }
    setResult(String("Pair failed (") + (code.length() ? code : String(st)) + ")");
    return PAIR_FAILED;
}

// ── R1-R3: resumable upload ──

RemoteResult RemoteUploader::upload(const String& name, fs::File& file, size_t size,
                                    const volatile bool* abort_flag) {
    if (token_.length() == 0) return RU_NO_TOKEN;
    if (rejected_)            return RU_TOKEN_REJECTED;
    if (time(nullptr) < TIME_SANE_EPOCH) {
        setResult("Remote: waiting for clock (NTP)");
        return RU_NO_TIME;
    }
    String host;
    uint16_t port;
    if (!parse_https(base_url_, host, port)) return RU_NO_TOKEN;
    const String host_hdr = host + ":" + String(port);
    const String auth     = "Authorization: Bearer " + token_ + "\r\n";

    WiFiClientSecure c;
    c.setCACert(kIsrgRoots);
    c.setHandshakeTimeout(20);
    c.setTimeout(IO_TIMEOUT_MS / 1000);

    auto ensure = [&]() -> bool {
        if (c.connected()) return true;
        c.stop();
        uint32_t t0 = millis();
        bool ok = c.connect(host.c_str(), port);  // blocks for the TLS handshake
        Serial.printf("[REMOTE] TLS %s %s:%u (%lu ms)\n", ok ? "up" : "FAILED", host.c_str(),
                      port, (unsigned long)(millis() - t0));
        return ok;
    };

    auto on_bad = [&](int st, const String& body) -> RemoteResult {
        String code = err_code(body);
        Serial.printf("[REMOTE] %s: http=%d code=%s\n", name.c_str(), st, code.c_str());
        if (st == 401) {
            rejected_ = true;
            save();
            setResult("Token rejected — re-pair at home");
            return RU_TOKEN_REJECTED;
        }
        if (st == 429) { setResult("Remote: rate limited"); return RU_RATE_LIMITED; }
        setResult(String("Remote failed (") + (code.length() ? code : String(st)) + ")");
        return RU_FAILED;
    };

    String body;
    bool keep = true;

    // R1 — start or resume.
    if (!ensure()) { setResult("Remote: can't reach Headspace"); return RU_FAILED; }
    String j = String("{\"filename\":\"") + name + "\",\"total_size\":" + String((uint32_t)size) + "}";
    send_head(c, "POST", host_hdr, "/api/recorder/uploads", auth, j.length(), "application/json");
    c.print(j);
    int st = read_response(c, body, keep, abort_flag);
    if (aborted(abort_flag)) { c.stop(); return RU_ABORTED; }
    if (st != 200 && st != 201) { c.stop(); return st < 0 ? RU_FAILED : on_bad(st, body); }
    if (json_true(body, "complete")) {
        c.stop();
        Serial.printf("[REMOTE] %s already complete on Headspace\n", name.c_str());
        setResult(String("Sent ") + name);
        return RU_OK;
    }
    String upload_id = json_str(body, "upload_id");
    long offset      = json_int(body, "offset");
    long part_size   = json_int(body, "part_size");
    if (upload_id.length() == 0 || offset < 0 || part_size <= 0) { c.stop(); return on_bad(st, body); }
    Serial.printf("[REMOTE] %s: upload %s from %ld/%u\n", name.c_str(), upload_id.c_str(), offset,
                  (uint32_t)size);
    if (!keep) c.stop();

    // R2 — parts.
    static uint8_t buf[4096];
    const String parts_path = "/api/recorder/uploads/" + upload_id + "/parts?offset=";
    while (offset < (long)size) {
        long part = (long)size - offset;
        if (part > part_size) part = part_size;
        if (!ensure()) { setResult("Remote: connection lost"); return RU_FAILED; }

        bus_take();
        bool seek_ok = file.seek((uint32_t)offset);
        bus_give();
        if (!seek_ok) { c.stop(); setResult("Remote: SD seek failed"); return RU_FAILED; }

        send_head(c, "PUT", host_hdr, parts_path + String(offset), auth, (size_t)part,
                  "application/octet-stream");
        long left = part;
        while (left > 0) {
            size_t want = left < (long)sizeof(buf) ? (size_t)left : sizeof(buf);
            bus_take();
            int r = file.read(buf, want);
            bus_give();
            if (r <= 0) { c.stop(); setResult("Remote: SD read failed"); return RU_FAILED; }
            if (!write_all(c, buf, (size_t)r, abort_flag)) {
                c.stop();
                if (aborted(abort_flag)) return RU_ABORTED;
                setResult("Remote: connection lost");
                return RU_FAILED;
            }
            left -= r;
            pump();
        }

        st = read_response(c, body, keep, abort_flag);
        if (aborted(abort_flag)) { c.stop(); return RU_ABORTED; }
        if (st == 200) {
            long now = json_int(body, "offset");
            if (now < 0) { c.stop(); return on_bad(st, body); }
            offset = now;
        } else if (st == 409) {
            long srv = json_int(body, "offset");  // top-level offset on mismatch/complete
            if (srv < 0) { c.stop(); return on_bad(st, body); }
            Serial.printf("[REMOTE] %s: server offset %ld (was %ld)\n", name.c_str(), srv, offset);
            offset = srv;
        } else {
            c.stop();
            return st < 0 ? (setResult("Remote: connection lost"), RU_FAILED) : on_bad(st, body);
        }
        if (!keep) c.stop();
    }

    // R3 — complete. Ack only on bytes_written == size (same rule as the LAN path).
    if (!ensure()) { setResult("Remote: connection lost"); return RU_FAILED; }
    send_head(c, "POST", host_hdr, "/api/recorder/uploads/" + upload_id + "/complete", auth, 0,
              nullptr);
    st = read_response(c, body, keep, abort_flag);
    c.stop();
    if (st == 201 && json_int(body, "bytes_written") == (long)size) {
        Serial.printf("[REMOTE] %s complete (%u bytes)\n", name.c_str(), (uint32_t)size);
        setResult(String("Sent ") + name);
        return RU_OK;
    }
    return st < 0 ? RU_FAILED : on_bad(st, body);
}

// ── crash report (#4961) ──

RemoteResult RemoteUploader::sendCrash(const String& lan_host, uint16_t lan_port,
                                       const String& report_id, const String& json,
                                       fs::File* core, size_t core_size,
                                       const volatile bool* abort_flag) {
    if (token_.length() == 0) return RU_NO_TOKEN;
    const bool lan = lan_host.length() > 0;
    String host = lan_host;
    uint16_t port = lan_port;
    if (!lan) {
        if (rejected_) return RU_TOKEN_REJECTED;
        if (time(nullptr) < TIME_SANE_EPOCH) return RU_NO_TIME;
        if (!parse_https(base_url_, host, port)) return RU_NO_TOKEN;
    }
    const String host_hdr = host + ":" + String(port);
    const String auth     = "Authorization: Bearer " + token_ + "\r\n";

    WiFiClient plain;
    WiFiClientSecure tls;
    Client* c = &plain;
    if (!lan) {
        tls.setCACert(kIsrgRoots);
        tls.setHandshakeTimeout(20);
        tls.setTimeout(IO_TIMEOUT_MS / 1000);
        c = &tls;
    }
    auto ensure = [&]() -> bool {
        if (c->connected()) return true;
        c->stop();
        return lan ? plain.connect(host.c_str(), port, 2500) : tls.connect(host.c_str(), port);
    };

    String body;
    bool keep = true;

    // R1 — the report. 201 new, 200 duplicate: both mean Headspace has it.
    if (!ensure()) return RU_FAILED;
    send_head(*c, "POST", host_hdr, "/api/recorder/crash-reports", auth, json.length(),
              "application/json");
    if (!write_all(*c, (const uint8_t*)json.c_str(), json.length(), abort_flag)) {
        c->stop();
        return aborted(abort_flag) ? RU_ABORTED : RU_FAILED;
    }
    int st = read_response(*c, body, keep, abort_flag);
    Serial.printf("[CRASH] R1 %s http=%d %s\n", report_id.c_str(), st, lan ? "LAN" : "remote");
    if (st != 200 && st != 201) { c->stop(); return RU_FAILED; }

    // R2 — the raw dump, streamed off the card.
    if (core && core_size > 0) {
        if (!keep) c->stop();
        if (!ensure()) return RU_FAILED;
        send_head(*c, "PUT", host_hdr, "/api/recorder/crash-reports/" + report_id + "/coredump",
                  auth, core_size, "application/octet-stream");
        static uint8_t buf[2048];
        size_t left = core_size;
        core->seek(0);
        while (left > 0) {
            size_t want = left < sizeof(buf) ? left : sizeof(buf);
            bus_take();
            int r = core->read(buf, want);
            bus_give();
            if (r <= 0 || !write_all(*c, buf, (size_t)r, abort_flag)) {
                c->stop();
                return aborted(abort_flag) ? RU_ABORTED : RU_FAILED;
            }
            left -= (size_t)r;
            pump();
        }
        st = read_response(*c, body, keep, abort_flag);
        Serial.printf("[CRASH] R2 %s http=%d written=%ld/%u\n", report_id.c_str(), st,
                      json_int(body, "bytes_written"), (unsigned)core_size);
        if ((st != 200 && st != 201) || json_int(body, "bytes_written") != (long)core_size) {
            c->stop();
            return RU_FAILED;
        }
    }
    c->stop();
    setResult(String("Crash report sent ") + report_id);
    return RU_OK;
}

}  // namespace Net
