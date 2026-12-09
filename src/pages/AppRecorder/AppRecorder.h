#ifndef __APPRECORDER_PRESENTER_H
#define __APPRECORDER_PRESENTER_H

#include "AppRecorderView.h"
#include "AppRecorderModel.h"
#include "M5Unified.h"

// Bench hook (#4961): paint the restart note on the idle recorder screen.
bool AppRecorder_BenchNote(const char* msg);

namespace Page {

class AppRecorder : public PageBase {
   public:
    AppRecorder();
    virtual ~AppRecorder();

    virtual void onCustomAttrConfig();
    virtual void onViewLoad();
    virtual void onViewDidLoad();
    virtual void onViewWillAppear();
    virtual void onViewDidAppear();
    virtual void onViewWillDisappear();
    virtual void onViewDidDisappear();
    virtual void onViewUnload();
    virtual void onViewDidUnload();

   private:
    friend bool ::AppRecorder_BenchNote(const char* msg);
    AppRecorderModel* Model() { return g_app_recorder_model; }
    void Update();
    void ShowIdle();
    bool StorageFull();
    void AttachEvent(lv_obj_t* obj) { AttachEvent(obj, LV_EVENT_ALL); }
    void AttachEvent(lv_obj_t* obj, lv_event_code_t code);
    static void onTimerUpdate(lv_timer_t* timer);
    static void onEvent(lv_event_t* event);
    static void onPulse(lv_timer_t* t);
    bool DoStart();   // shared by tap, serial, auto-resume
    void DoStop();    // hold-to-stop + serial

   private:
    AppRecorderView View;
    lv_timer_t* timer;
    uint32_t last_sec;
    bool last_storage_full;
    // Deadline (millis) for a remotely-requested fixed-duration capture; 0 = the
    // capture is user-driven and runs until the button is pressed.
    uint32_t auto_stop_at_ms;
    // Hold-to-stop (#4309): a tap can't end a meeting; Stop needs a deliberate
    // REC_STOP_HOLD_MS press on a screen that was already awake.
    lv_timer_t* pulse_timer = nullptr;
    uint32_t hold_start_ms  = 0;
    bool     holding        = false;
};

}  // namespace Page

#endif
