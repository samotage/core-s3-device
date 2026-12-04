#ifndef __APPSETTINGS_H
#define __APPSETTINGS_H

#include "../Page.h"
#include "../_widgets/StatusBar.h"

namespace Page {

// App-level brightness setting. Persists for the session — survives page nav.
// Used by main.cpp on boot via GetCurrentBrightness().
extern uint8_t g_app_brightness;
uint8_t GetCurrentBrightness();
// Screen state shared with App.cpp's idle-dim tick (#4309).
extern bool g_screen_alert;   // true -> keep full brightness (low battery, fault)
uint32_t ScreenAwakeMs();     // ms since the backlight came back to full; 0 while dimmed

class AppSettings : public PageBase {
   public:
    AppSettings();
    virtual ~AppSettings();

    virtual void onCustomAttrConfig();
    virtual void onViewLoad();
    virtual void onViewDidLoad();
    virtual void onViewWillAppear();
    virtual void onViewDidAppear();
    virtual void onViewWillDisappear();
    virtual void onViewDidDisappear();
    virtual void onViewUnload();
    virtual void onViewDidUnload();

   public:
    struct {
        lv_obj_t* root;
        lv_obj_t* label_brightness;
        lv_obj_t* slider_brightness;
        lv_obj_t* btn_menu;
        // #4309: network + pairing cards
        lv_obj_t* label_ssid;
        lv_obj_t* label_rssi;
        lv_obj_t* chip_route;     // Home LAN / Internet / Offline
        lv_obj_t* chip_pair;      // PAIRED / NOT PAIRED / REVOKED / PAIRING...
        lv_obj_t* label_token;
        lv_obj_t* label_last;
        lv_obj_t* btn_pair;
    } ui;
    lv_timer_t* remote_timer = nullptr;  // 1 s status refresh while the page is up
    StatusBar status_bar;

   private:
    static void onSlider(lv_event_t* e);
    static void onMenu(lv_event_t* e);
    static void onPair(lv_event_t* e);
    static void onRemoteTick(lv_timer_t* t);
    void RefreshRemote();
    void Build();
};

}  // namespace Page

#endif
