#ifndef __APPRECORDER_VIEW_H
#define __APPRECORDER_VIEW_H

#include "../Page.h"
#include "../_widgets/StatusBar.h"

namespace Page {

class AppRecorderView {
   public:
    void Create(lv_obj_t* root);
    void Delete();

    void SetIdle();
    void SetRecording(uint32_t seconds);  // full state entry — call ONCE on start
    void SetTimer(uint32_t seconds);       // per-second hot path — timer label only
    void SetSaved(const char* filename, uint32_t seconds);
    void SetError(const char* msg);
    void SetStorageFull();
    void SetLevel(uint8_t level);  // 0..100
    // Recording glow (#4309): one step of the slow red "breathing" shadow on the
    // Stop button. Called from a 250 ms timer — 8 steps per 2 s breath, so the
    // shared LCD/SD bus sees ~4 small redraws/s, never a per-frame animation.
    void PulseStep();
    void SetHoldHint(bool holding);    // "Keep holding..." while the stop hold runs
    void SetAlert(const char* msg);    // flashing red banner (low battery etc.)
    void ClearAlert();
    bool AlertActive() const { return alert_on_; }
    // Steady copper note under the timer (#4961: "Restarted at 17:28 - crash
    // logged"). Own label, not flashing, independent of alerts. Cleared by SetIdle.
    void SetNote(const char* msg);

   public:
    struct {
        lv_obj_t* root;
        lv_obj_t* img_logo;
        lv_obj_t* btn_record;
        lv_obj_t* label_btn;
        lv_obj_t* label_timer;
        lv_obj_t* bar_level;
        lv_obj_t* label_status;
        lv_obj_t* btn_menu;
        lv_obj_t* btn_to_files;  // shown when storage full
        lv_obj_t* label_rec;     // red "REC" over the timer while recording
        lv_obj_t* label_note;    // restart note under the timer (#4961)
    } ui;

   private:
    uint8_t pulse_step_ = 0;
    bool    alert_on_   = false;
    char    note_[48]   = {0};
   public:

    StatusBar status_bar;
};

}  // namespace Page

#endif
