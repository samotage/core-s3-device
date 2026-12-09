#include "AppRecorder.h"
#include "../AppPower/AppPowerModel.h"
#include "../../net/RecorderServer.h"
#include "../../diag/CrashLog.h"
#include <SD.h>
#include "../AppSettings/AppSettings.h"
#include "config.h"

using namespace Page;

// "Restarted at 17:28 - crash logged" (#4961). Lives here, not in the View, so it
// survives page navigation for the rest of the resumed capture.
static char s_resume_note[48] = {0};
static AppRecorder* s_live = nullptr;   // the loaded recorder page, for the bench hook

// Bench (#4961): paint the restart note on the idle recorder screen so its
// layout can be captured with /api/screen (the radio is off while recording).
bool AppRecorder_BenchNote(const char* msg) {
    if (!s_live || !s_live->Model() || s_live->Model()->IsRecording()) return false;
    if (!msg || !msg[0]) { s_live->ShowIdle(); return true; }   // empty msg: back to idle
    s_live->View.SetRecording(1048);   // layout preview only; nothing is captured
    s_live->View.SetNote(msg);
    return true;
}

AppRecorder::AppRecorder()
    : timer(nullptr), last_sec(0), last_storage_full(false), auto_stop_at_ms(0) {}

AppRecorder::~AppRecorder() {}

void AppRecorder::onCustomAttrConfig() { LV_LOG_USER(__func__); }

void AppRecorder::onViewLoad() {
    LV_LOG_USER(__func__);
    View.Create(_root);
    s_live = this;

    AttachEvent(_root);
    AttachEvent(View.ui.btn_record,   LV_EVENT_ALL);  // press/hold/short-click
    AttachEvent(View.ui.btn_menu,     LV_EVENT_CLICKED);
    AttachEvent(View.ui.btn_to_files, LV_EVENT_CLICKED);

    // Model is owned by App_Init, not the page. We just attach the mic path if
    // it's not already active. MicBegin() is idempotent for our needs.
    if (Model()) Model()->MicBegin();
    ShowIdle();
}

void AppRecorder::onViewDidLoad() { LV_LOG_USER(__func__); }

void AppRecorder::onViewWillAppear() {
    LV_LOG_USER(__func__);
    timer = lv_timer_create(onTimerUpdate, 33, this);  // mic DMA cadence
    pulse_timer = lv_timer_create(onPulse, 250, this); // recording glow / alert flash
}

void AppRecorder::onViewDidAppear()    { LV_LOG_USER(__func__); }
void AppRecorder::onViewWillDisappear(){ LV_LOG_USER(__func__); }
void AppRecorder::onViewDidDisappear() {
    LV_LOG_USER(__func__);
    lv_timer_del(timer);
    if (pulse_timer) { lv_timer_del(pulse_timer); pulse_timer = nullptr; }
}

void AppRecorder::onViewUnload() {
    LV_LOG_USER(__func__);
    View.Delete();
    s_live = nullptr;
    // Do NOT call Model()->MicEnd() here. Recording must survive page nav.
}

void AppRecorder::onViewDidUnload() { LV_LOG_USER(__func__); }

bool AppRecorder::StorageFull() {
    if (!Model()) return false;
    // Only called while NOT recording (idle / pre-start) — so no SD-writer task
    // is touching the bus and this core-1 SD access is safe without the mutex.
    if (!Model()->IsSDCardPresent()) return false;
    if (!Model()->InitSD()) return false;
    uint64_t total = (uint64_t)SD.totalBytes();
    uint64_t used  = (uint64_t)SD.usedBytes();
    uint64_t free_bytes = (total > used) ? (total - used) : 0;  // guard underflow
    return free_bytes < STORAGE_FULL_THRESHOLD_BYTES;
}

void AppRecorder::ShowIdle() {
    if (!Model()) return;
    if (Model()->IsRecording()) {
        last_sec = Model()->RecordingSeconds();
        View.SetRecording(last_sec);
        if (s_resume_note[0]) View.SetNote(s_resume_note);
        return;
    }
    s_resume_note[0] = 0;
    bool present = Model()->IsSDCardPresent();
    if (!present) {
        View.SetError("Insert SD card");
        return;
    }
    if (!Model()->InitSD()) {
        View.SetError("SD card error");
        return;
    }
    if (StorageFull()) {
        last_storage_full = true;
        View.SetStorageFull();
        return;
    }
    last_storage_full = false;
    View.SetIdle();
}

void AppRecorder::AttachEvent(lv_obj_t* obj, lv_event_code_t code) {
    lv_obj_set_user_data(obj, this);
    lv_obj_add_event_cb(obj, onEvent, code, this);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
}

void AppRecorder::Update() {
    if (!Model()) return;

    // Serial-control bench triggers (used by the soak harness): r = start, s = stop.
    while (Serial.available()) {
        char c = Serial.read();
        if (c == 'r' && !Model()->IsRecording() && !StorageFull()) {
            last_sec = 0;
            if (Model()->StartRecording()) {
                Net::Server.setRecording(true);
                View.SetRecording(0);
            } else {
                View.SetError(Model()->HasFault() ? Model()->FaultMsg() : "SD card error");
            }
        } else if (c == 's' && Model()->IsRecording()) {
            Model()->StopRecording();
            Net::Server.setRecording(false);
            Net::Server.requestUpload();
            View.SetSaved(Model()->LastFilename(), last_sec);
        } else if (c == 'p') {
            // Bench diagnostic: dump the AXP2101 power-key timing register so the
            // FR-PWRON quick-tap config can be verified on demand (boot-time
            // capture is unreliable on the CoreS3 USB-Serial/JTAG re-enum).
            AppPowerModel pm;
            uint8_t v = pm.ReadPowerKeyReg();
            static const char* onl[] = {"128ms", "512ms", "1s", "2s"};
            Serial.printf("[PWR] power-key reg 0x27=0x%02X  ONLEVEL=%s\n",
                          v, onl[v & 0x03]);
            Serial.flush();
        } else if (c == 'b') {
            // Bench diagnostic: dump battery / power-source state (vbat, vbus,
            // charge, BATFET) to diagnose battery-only power-on.
            AppPowerModel pm;
            pm.DumpPowerState();
        }
    }

    // FR16: a writer/capture fault (overrun or hard SD fault) stops the recording
    // and shows a visible, sticky error — never a silent stop. Sticky until the
    // user taps Record again (StartRecording clears the fault).
    if (Model()->HasFault()) {
        auto_stop_at_ms = 0;   // a fault ends the capture; the deadline is moot
        if (Model()->IsRecording()) {
            Model()->StopRecording();   // runs the drain/finalise handshake
            Net::Server.setRecording(false);
        }
        View.SetError(Model()->FaultMsg());
        g_screen_alert = true;   // wake the screen: a stopped recording must be seen
        last_sec = 0;
        return;
    }

    if (!Model()->IsRecording()) {
        // Auto-resume (#4309, #4961): the device restarted while a recording was
        // live (black box says so). The operator never pressed Stop, so carry on
        // recording — appended to the SAME file, so one meeting stays one
        // recording in Headspace (#4961: a PANIC at 17 min split a 2 h meeting
        // into REC_089 + REC_090). New file only if the cut file can't be
        // re-opened safely. Once per boot, and only if the dead boot had been up
        // >= 60 s with >= 60 s captured, so a crash soon after boot (including
        // one inside a resumed capture) can't become a crash-reboot loop.
        static bool resume_checked = false;
        if (!resume_checked) {
            resume_checked = true;
            if (Diag::DiedWhileRecording() && Diag::DiedRecordingSecs() >= 60 &&
                Diag::DiedUptimeMs() >= 60000UL && !StorageFull()) {
                bool appended = Model()->ResumeRecording(Diag::DiedRecordingFile());
                if (appended || Model()->StartRecording()) {
                    Diag::ResumeResolved();
                    last_sec = Model()->RecordingSeconds();
                    Net::Server.setRecording(true);
                    View.SetRecording(last_sec);
                    uint32_t at = Diag::DiedRecordingSecs();
                    if (at >= 3600)
                        snprintf(s_resume_note, sizeof(s_resume_note), "Restarted at %lu:%02lu:%02lu - crash logged",
                                 (unsigned long)(at / 3600), (unsigned long)(at / 60 % 60), (unsigned long)(at % 60));
                    else
                        snprintf(s_resume_note, sizeof(s_resume_note), "Restarted at %lu:%02lu - crash logged",
                                 (unsigned long)(at / 60), (unsigned long)(at % 60));
                    View.SetNote(s_resume_note);   // dimmed screen still shows it
                    Serial.printf("[REC] AUTO-RESUME after restart (prior capture %us) -> %s%s\n",
                                  (unsigned)Diag::DiedRecordingSecs(), Model()->LastFilename(),
                                  appended ? " (appended)" : " (NEW FILE)");
                    return;
                }
            }
            Diag::ResumeResolved();   // declined: release the cut file to the uploader
        }

        // Test/ops: a remote POST /api/record?secs=N starts a fixed-duration
        // capture here. Consumed only while idle, and only after the request has
        // aged enough for its HTTP 200 to drain (the radio dies once we start).
        uint32_t req_secs = 0;
        if (Net::Server.consumeRecordRequest(req_secs)) {
            if (StorageFull()) {
                View.SetStorageFull();
            } else {
                last_sec = 0;
                if (Model()->StartRecording()) {
                    auto_stop_at_ms = millis() + req_secs * 1000UL;
                    Net::Server.setRecording(true);
                    View.SetRecording(0);
                    Serial.printf("[REC] remote capture started — auto-stop in %us\n",
                                  (unsigned)req_secs);
                } else {
                    View.SetError(Model()->HasFault() ? Model()->FaultMsg() : "SD card error");
                }
            }
            return;
        }

        // FR33: re-check storage-full when idle (covers files deleted via the
        // Files page). Throttled to ~1 Hz — SD.totalBytes/usedBytes walk the FAT.
        static uint32_t last_storage_check_ms = 0;
        uint32_t now_ms = millis();
        if (now_ms - last_storage_check_ms >= 1000) {
            last_storage_check_ms = now_ms;
            bool full = StorageFull();
            if (full && !last_storage_full) {
                last_storage_full = true;
                View.SetStorageFull();
            } else if (!full && last_storage_full) {
                last_storage_full = false;
                View.SetIdle();
            }
        }
        return;
    }

    // Recording: pull a mic chunk into the PSRAM ring (the core-0 writer task
    // drains it to SD). This never blocks on SD or the bus.
    Model()->CaptureChunk();

    // No duration cap (#4309): a recording runs until the operator presses Stop.
    // The old 2 h REC_MAX_SECONDS auto-stop cut meetings off mid-sentence. What
    // remains: the WAV size ceiling (writer, ~17 h — Deepgram's 2 GB limit), storage-full,
    // critical battery, and auto-resume after a crash (idle branch above).
    // Remote fixed-duration capture: stop ourselves at the deadline. The radio is
    // off, so nothing can tell us to stop — this is the only way out.
    if (auto_stop_at_ms && (int32_t)(millis() - auto_stop_at_ms) >= 0) {
        auto_stop_at_ms = 0;
        Model()->StopRecording();
        Net::Server.setRecording(false);
        Net::Server.requestUpload();
        View.SetSaved(Model()->LastFilename(), last_sec);
        Serial.println("[REC] remote capture hit its deadline — stopped");
        return;
    }

    // FR30-FR32: critical-battery auto-save during recording. StopRecording runs
    // the writer drain/finalise handshake before power-off (no corrupt file).
    static uint32_t last_batt_check = 0;
    uint32_t now = millis();
    if (now - last_batt_check >= 5000) {
        last_batt_check = now;
        AppPowerModel pm;
        // Record supply state into the black box on the poll we already do here,
        // so the capture path pays for no extra I2C. min_vbat across the capture
        // is what would expose a supply dip behind a restart.
        uint16_t mv  = pm.SampleBatteryMv();
        uint8_t  chg = pm.AxpBatIsCharging();
        Diag::TickPower(mv, chg);
        // Low-battery warning (#4309): full brightness + flashing banner while
        // there's still time to plug in. Not while charging (chg==1).
        uint8_t pct = mv ? AppPowerModel::BatteryPercentFromMv(mv) : 100;
        if (mv && chg != 1 && pct <= REC_LOW_BATT_WARN_PCT) {
            if (!View.AlertActive()) {
                char msg[48];
                snprintf(msg, sizeof(msg), "BATTERY LOW %u%% - plug in", (unsigned)pct);
                View.SetAlert(msg);
                g_screen_alert = true;
                Serial.printf("[REC] low battery warning %u%% (%umV)\n", (unsigned)pct, (unsigned)mv);
            }
        } else if (View.AlertActive()) {
            View.ClearAlert();
            g_screen_alert = false;
        }
        if (pm.IsCriticalBattery()) {
            Serial.println("[REC] CRITICAL BATTERY — auto-save + shutdown");
            Model()->StopRecording();
            Net::Server.setRecording(false);
            pm.PowerOff();
        }
    }

    // FR19: elapsed-time ticker, driven from audio actually persisted. Redraws
    // only when the whole second changes (≥1 Hz, minimal LCD bus-grabs). VU
    // meter is deferred (D5) — no per-frame level redraw during recording.
    uint32_t sec = Model()->RecordingSeconds();
    if (sec != last_sec) {
        last_sec = sec;
        View.SetTimer(sec);   // timer-label only — static visuals set once on start (#1679)
        // Mirror progress + heap into RTC no-init RAM (~1 Hz). Survives a panic /
        // watchdog / brownout reset, so the next boot can say exactly how far this
        // recording got and what the heap looked like on the way down.
        Diag::Tick(sec * (REC_SAMPLE_RATE * 2), sec);
    }
}

void AppRecorder::onTimerUpdate(lv_timer_t* timer) {
    AppRecorder* instance = (AppRecorder*)timer->user_data;
    instance->Update();
}

bool AppRecorder::DoStart() {
    if (!Model()) return false;
    if (StorageFull()) { View.SetStorageFull(); return false; }
    last_sec = 0;
    if (Model()->StartRecording()) {
        g_screen_alert = false;
        Net::Server.setRecording(true);
        View.SetRecording(0);
        return true;
    }
    View.SetError(Model()->HasFault() ? Model()->FaultMsg() : "SD card error");
    return false;
}

void AppRecorder::DoStop() {
    if (!Model() || !Model()->IsRecording()) return;
    s_resume_note[0] = 0;
    auto_stop_at_ms = 0;   // a manual stop cancels any remote deadline
    Model()->StopRecording();
    Net::Server.setRecording(false);
    Net::Server.requestUpload();
    View.ClearAlert();
    g_screen_alert = false;
    View.SetSaved(Model()->LastFilename(), last_sec);
}

void AppRecorder::onPulse(lv_timer_t* t) {
    AppRecorder* self = (AppRecorder*)t->user_data;
    if (self->Model() && (self->Model()->IsRecording() || self->View.AlertActive()))
        self->View.PulseStep();
}

void AppRecorder::onEvent(lv_event_t* event) {
    AppRecorder* instance = (AppRecorder*)lv_event_get_user_data(event);
    LV_ASSERT_NULL(instance);

    lv_obj_t* obj        = lv_event_get_current_target(event);
    lv_event_code_t code = lv_event_get_code(event);

    if (obj == instance->View.ui.btn_record) {
        if (!instance->Model()) return;
        if (instance->Model()->IsRecording()) {
            // Hold-to-stop. A press that lands on a dimmed screen (or within 1 s
            // of it waking) is a wake touch and never arms the stop.
            if (code == LV_EVENT_PRESSED) {
                instance->holding = Page::ScreenAwakeMs() >= 1000;
                instance->hold_start_ms = millis();
                if (instance->holding) instance->View.SetHoldHint(true);
            } else if (code == LV_EVENT_PRESSING && instance->holding &&
                       millis() - instance->hold_start_ms >= REC_STOP_HOLD_MS) {
                instance->holding = false;
                instance->DoStop();
            } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
                if (instance->holding) instance->View.SetHoldHint(false);
                instance->holding = false;
            }
            return;
        }
        // Idle: a plain tap starts. SHORT_CLICKED is never sent after a long
        // press, so the release of a hold-to-stop can't restart recording.
        if (code == LV_EVENT_SHORT_CLICKED) instance->DoStart();
        return;
    }

    if (code != LV_EVENT_CLICKED) return;
    if (obj == instance->View.ui.btn_menu) {
        instance->_Manager->Replace("Pages/HomeMenu");
        return;
    }
    if (obj == instance->View.ui.btn_to_files) {
        instance->_Manager->Replace("Pages/AppFiles");
        return;
    }
}
