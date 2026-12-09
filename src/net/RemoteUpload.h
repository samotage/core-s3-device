#ifndef __REMOTE_UPLOAD_H
#define __REMOTE_UPLOAD_H

#include <Arduino.h>

namespace fs { class File; }

namespace Net {

// Remote (off-home) upload to Headspace over HTTPS through the Tailscale Funnel
// (#4309). Contract: docs/api/remote-upload-api-4309.md.
//
//  * Token: vended by Headspace on the home LAN only (R0, pairing window), kept
//    in NVS. Never compiled in — this repo is public.
//  * Upload: R1 start/resume -> R2 1 MB parts at the server's confirmed offset ->
//    R3 complete. Resumes after a dropout or reboot from the server's offset.
//
// Everything here runs on the single Arduino loop task (RecorderServer::loop),
// pumping LVGL between socket blocks so the UI stays live.

enum PairResult : int8_t {
    PAIR_OK = 0,
    PAIR_CLOSED,     // Headspace pairing window not open
    PAIR_LAN_ONLY,   // reached Headspace via the public listener (shouldn't happen)
    PAIR_NO_HOST,    // no LAN Headspace found
    PAIR_FAILED,     // transport / unexpected response
};

enum RemoteResult : int8_t {
    RU_OK = 0,        // complete + verified (caller acks)
    RU_ABORTED,       // recording started mid-transfer; resumes later
    RU_NO_TOKEN,
    RU_TOKEN_REJECTED,// 401 — re-pair at home
    RU_NO_TIME,       // clock not NTP-synced yet (TLS validity check needs it)
    RU_RATE_LIMITED,
    RU_FAILED,        // transport / 5xx — retry later from the server's offset
};

// Snapshot for the Settings page (no I/O).
struct RemoteStatus {
    bool     has_token;
    bool     token_rejected;
    bool     pair_pending;
    String   token_last4;
    String   issued_at;     // ISO time from Headspace
    String   last_result;   // human-readable, last pair/upload outcome
    uint32_t last_at_ms;    // millis() of last_result (0 = never)
};

class RemoteUploader {
   public:
    void begin();  // load token from NVS

    bool hasToken() const { return token_.length() > 0 && !rejected_; }

    // Settings "Pair" button / POST /api/pair. Serviced by RecorderServer on the
    // home LAN once Headspace's LAN address is known.
    void requestPair() { pair_pending_ = true; setResult("Pairing: waiting for home WiFi"); }
    bool pairPending() const { return pair_pending_; }
    PairResult pair(const String& lan_host, uint16_t lan_port, const char* device_id);

    // Push one file. `abort_flag` is polled between blocks (set when a recording
    // starts) so the radio is freed at once.
    RemoteResult upload(const String& name, fs::File& file, size_t size,
                        const volatile bool* abort_flag);

    // Crash report (#4961, docs/api/crash-report-api-4961.md): R1 JSON, then R2
    // raw core dump when core is non-null. lan_host empty -> HTTPS via the Funnel;
    // otherwise plain HTTP to Headspace on the LAN. Same paths + token either way.
    // RU_OK only when R1 is 2xx and R2 (if sent) confirms every byte. Never marks
    // the token rejected: a new endpoint's 401/404 must not stop WAV uploads.
    RemoteResult sendCrash(const String& lan_host, uint16_t lan_port, const String& report_id,
                           const String& json, fs::File* core, size_t core_size,
                           const volatile bool* abort_flag);
    RemoteStatus status() const;
    void setResult(const String& s) { last_result_ = s; last_at_ms_ = millis(); }

   private:
    String token_;
    String base_url_;    // https://host:port (from R0)
    String issued_at_;
    bool   rejected_     = false;
    bool   pair_pending_ = false;
    String last_result_;
    uint32_t last_at_ms_ = 0;

    void save();
    void clearToken();
};

}  // namespace Net

#endif
