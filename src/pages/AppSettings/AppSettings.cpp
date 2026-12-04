#include "AppSettings.h"
#include "../../net/RecorderServer.h"
#include <WiFi.h>

using namespace Page;

// App-level brightness. Initialised to firmware default; updated by the
// slider. main.cpp queries this at boot to set the initial brightness.
uint8_t Page::g_app_brightness = DEFAULT_BRIGHTNESS;
uint8_t Page::GetCurrentBrightness() { return g_app_brightness; }

#define COL_BG       lv_color_hex(0x1A1A1A)
#define COL_COPPER   lv_color_hex(0xC78C5C)
#define COL_OFFWHITE lv_color_hex(0xEDE8E2)
#define COL_GREY     lv_color_hex(0xA8A39D)
#define COL_SURFACE  lv_color_hex(0x2A2A2A)
#define COL_RED      lv_color_hex(0xD9534F)

AppSettings::AppSettings() {}
AppSettings::~AppSettings() {}

void AppSettings::onCustomAttrConfig() { LV_LOG_USER(__func__); }

void AppSettings::onViewLoad() {
    LV_LOG_USER(__func__);
    ui.root = _root;
    lv_obj_set_style_bg_color(_root, COL_BG, 0);
    lv_obj_set_style_bg_opa(_root, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(_root, 0, 0);
    lv_obj_set_style_pad_all(_root, 0, 0);
    lv_obj_clear_flag(_root, LV_OBJ_FLAG_SCROLLABLE);
    status_bar.Attach(_root);
    Build();
}

void AppSettings::onViewDidLoad()        { LV_LOG_USER(__func__); }
void AppSettings::onViewWillAppear()     { LV_LOG_USER(__func__); }
void AppSettings::onViewDidAppear()      { LV_LOG_USER(__func__); }
void AppSettings::onViewWillDisappear()  { LV_LOG_USER(__func__); }
void AppSettings::onViewDidDisappear()   { LV_LOG_USER(__func__); }
void AppSettings::onViewUnload() {
    LV_LOG_USER(__func__);
    if (remote_timer) { lv_timer_del(remote_timer); remote_timer = nullptr; }
    status_bar.Detach();
}
void AppSettings::onViewDidUnload()      { LV_LOG_USER(__func__); }

// ---------------------------------------------------------------------------
// Layout (320x240, #4309 redesign). Three blocks under the status bar:
//   y  28..52   Brightness row (label + slider)
//   y  58..112  NETWORK card   — SSID big, signal right, upload route chip
//   y 118..200  PAIRING card   — status chip, token/issued, last result, Pair
//   y 206..234  Menu button
// Montserrat 14 is the smallest font compiled in (lv_conf.h), so the cards
// carry at most three text lines each.
// ---------------------------------------------------------------------------
#define COL_GREEN    lv_color_hex(0x6FBF73)

static lv_obj_t* make_card(lv_obj_t* parent, lv_coord_t y, lv_coord_t h) {
    lv_obj_t* c = lv_obj_create(parent);
    lv_obj_set_size(c, 304, h);
    lv_obj_align(c, LV_ALIGN_TOP_MID, 0, y);
    lv_obj_set_style_bg_color(c, COL_SURFACE, 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(c, 8, 0);
    lv_obj_set_style_border_width(c, 0, 0);
    lv_obj_set_style_pad_all(c, 8, 0);
    lv_obj_clear_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    return c;
}

static lv_obj_t* make_text(lv_obj_t* parent, const lv_font_t* font, lv_color_t col,
                           lv_align_t align, lv_coord_t x, lv_coord_t y) {
    lv_obj_t* l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, col, 0);
    lv_obj_align(l, align, x, y);
    lv_label_set_text(l, "");
    return l;
}

// Status "chip": small rounded pill, colour carries the meaning.
static lv_obj_t* make_chip(lv_obj_t* parent, lv_align_t align, lv_coord_t x, lv_coord_t y) {
    lv_obj_t* l = make_text(parent, &lv_font_montserrat_14, COL_BG, align, x, y);
    lv_obj_set_style_bg_opa(l, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(l, 9, 0);
    lv_obj_set_style_pad_hor(l, 8, 0);
    lv_obj_set_style_pad_ver(l, 1, 0);
    return l;
}

static void set_text(lv_obj_t* l, const String& s) {
    if (strcmp(lv_label_get_text(l), s.c_str()) != 0) lv_label_set_text(l, s.c_str());
}

static void set_chip(lv_obj_t* l, const char* text, lv_color_t bg) {
    set_text(l, String(text));
    lv_obj_set_style_bg_color(l, bg, 0);
}

// "2026-12-03T10:46:24+11:00" -> "3 Dec 10:46"
static String fmt_issued(const String& iso) {
    static const char* kMon[] = {"Jan","Feb","Mar","Apr","May","Jun",
                                 "Jul","Aug","Sep","Oct","Nov","Dec"};
    if (iso.length() < 16) return iso;
    int mon = iso.substring(5, 7).toInt();
    int day = iso.substring(8, 10).toInt();
    if (mon < 1 || mon > 12) return iso.substring(0, 16);
    return String(day) + " " + kMon[mon - 1] + " " + iso.substring(11, 16);
}

void AppSettings::Build() {
    // --- Brightness row ----------------------------------------------------
    ui.label_brightness = make_text(_root, &lv_font_montserrat_14, COL_GREY,
                                    LV_ALIGN_TOP_LEFT, 14, 31);
    lv_label_set_text(ui.label_brightness, "Brightness");

    ui.slider_brightness = lv_slider_create(_root);
    lv_obj_set_size(ui.slider_brightness, 190, 10);
    lv_obj_align(ui.slider_brightness, LV_ALIGN_TOP_RIGHT, -18, 35);
    lv_slider_set_range(ui.slider_brightness, 10, 255);
    lv_slider_set_value(ui.slider_brightness, g_app_brightness, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(ui.slider_brightness, COL_SURFACE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(ui.slider_brightness, COL_COPPER, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(ui.slider_brightness, COL_COPPER, LV_PART_KNOB);
    lv_obj_set_style_pad_all(ui.slider_brightness, 5, LV_PART_KNOB);
    lv_obj_set_ext_click_area(ui.slider_brightness, 12);
    lv_obj_add_event_cb(ui.slider_brightness, onSlider, LV_EVENT_VALUE_CHANGED, this);

    // --- Network card ------------------------------------------------------
    lv_obj_t* net = make_card(_root, 58, 54);
    lv_obj_t* cap = make_text(net, &lv_font_montserrat_14, COL_GREY, LV_ALIGN_TOP_LEFT, 0, -2);
    lv_label_set_text(cap, "NETWORK");
    ui.label_rssi = make_text(net, &lv_font_montserrat_14, COL_GREY, LV_ALIGN_TOP_RIGHT, 0, -2);
    ui.label_ssid = make_text(net, &lv_font_montserrat_16, COL_OFFWHITE, LV_ALIGN_BOTTOM_LEFT, 0, 2);
    lv_label_set_long_mode(ui.label_ssid, LV_LABEL_LONG_DOT);
    lv_obj_set_width(ui.label_ssid, 170);
    ui.chip_route = make_chip(net, LV_ALIGN_BOTTOM_RIGHT, 0, 2);

    // --- Pairing card (remote upload token, #4309) -------------------------
    lv_obj_t* pr = make_card(_root, 118, 82);
    cap = make_text(pr, &lv_font_montserrat_14, COL_GREY, LV_ALIGN_TOP_LEFT, 0, -2);
    lv_label_set_text(cap, "HEADSPACE PAIRING");
    ui.chip_pair = make_chip(pr, LV_ALIGN_TOP_RIGHT, 0, -2);
    ui.label_token = make_text(pr, &lv_font_montserrat_16, COL_OFFWHITE, LV_ALIGN_TOP_LEFT, 0, 20);
    lv_label_set_long_mode(ui.label_token, LV_LABEL_LONG_DOT);
    lv_obj_set_width(ui.label_token, 288);
    ui.label_last = make_text(pr, &lv_font_montserrat_14, COL_GREY, LV_ALIGN_BOTTOM_LEFT, 0, 2);
    lv_label_set_long_mode(ui.label_last, LV_LABEL_LONG_DOT);
    lv_obj_set_width(ui.label_last, 200);

    ui.btn_pair = lv_btn_create(pr);
    lv_obj_set_size(ui.btn_pair, 76, 28);
    lv_obj_align(ui.btn_pair, LV_ALIGN_BOTTOM_RIGHT, 0, 4);
    lv_obj_set_style_radius(ui.btn_pair, 6, 0);
    lv_obj_set_style_bg_color(ui.btn_pair, COL_COPPER, 0);
    lv_obj_set_style_border_width(ui.btn_pair, 0, 0);
    lv_obj_set_style_shadow_width(ui.btn_pair, 0, 0);
    {
        lv_obj_t* l = lv_label_create(ui.btn_pair);
        lv_label_set_text(l, "Pair");
        lv_obj_set_style_text_color(l, COL_BG, 0);
        lv_obj_set_style_text_font(l, &lv_font_montserrat_14, 0);
        lv_obj_center(l);
    }
    lv_obj_add_event_cb(ui.btn_pair, onPair, LV_EVENT_CLICKED, this);

    // --- Menu --------------------------------------------------------------
    ui.btn_menu = lv_btn_create(_root);
    lv_obj_set_size(ui.btn_menu, 84, 28);
    lv_obj_align(ui.btn_menu, LV_ALIGN_BOTTOM_LEFT, 8, -6);
    lv_obj_set_style_radius(ui.btn_menu, 6, 0);
    lv_obj_set_style_bg_color(ui.btn_menu, COL_SURFACE, 0);
    lv_obj_set_style_border_width(ui.btn_menu, 0, 0);
    lv_obj_set_style_shadow_width(ui.btn_menu, 0, 0);
    {
        lv_obj_t* l = lv_label_create(ui.btn_menu);
        lv_label_set_text(l, LV_SYMBOL_LEFT " Menu");
        lv_obj_set_style_text_color(l, COL_OFFWHITE, 0);
        lv_obj_set_style_text_font(l, &lv_font_montserrat_14, 0);
        lv_obj_center(l);
    }
    lv_obj_add_event_cb(ui.btn_menu, onMenu, LV_EVENT_CLICKED, this);

    RefreshRemote();
    remote_timer = lv_timer_create(onRemoteTick, 1000, this);
}

void AppSettings::onSlider(lv_event_t* e) {
    AppSettings* self = (AppSettings*)lv_event_get_user_data(e);
    int v = lv_slider_get_value(self->ui.slider_brightness);
    if (v < 0) v = 0; if (v > 255) v = 255;
    g_app_brightness = (uint8_t)v;
    M5.Display.setBrightness(g_app_brightness);
}

void AppSettings::onMenu(lv_event_t* e) {
    AppSettings* self = (AppSettings*)lv_event_get_user_data(e);
    self->_Manager->Replace("Pages/HomeMenu");
}

// Settings is never open during a recording, so a 1 s refresh here costs the
// capture nothing; labels are only re-set when their text changes.
void AppSettings::RefreshRemote() {
    // Network: WHICH network (home vs phone hotspot) and how uploads will go.
    String ssid = Net::Server.netName();
    if (ssid.length()) {
        set_text(ui.label_ssid, ssid);
        lv_obj_set_style_text_color(ui.label_ssid, COL_OFFWHITE, 0);
        set_text(ui.label_rssi, String(WiFi.RSSI()) + " dBm");
        if (Net::Server.headspaceOnLan()) set_chip(ui.chip_route, "Home LAN", COL_GREEN);
        else                              set_chip(ui.chip_route, "Internet", COL_COPPER);
    } else {
        set_text(ui.label_ssid, "Not connected");
        lv_obj_set_style_text_color(ui.label_ssid, COL_RED, 0);
        set_text(ui.label_rssi, "searching");
        set_chip(ui.chip_route, "Offline", COL_GREY);
    }

    // Pairing: token state for the remote (Funnel) upload path.
    Net::RemoteStatus rs = Net::Server.remote().status();
    if (rs.pair_pending)         set_chip(ui.chip_pair, "PAIRING...", COL_COPPER);
    else if (!rs.has_token)      set_chip(ui.chip_pair, "NOT PAIRED", COL_RED);
    else if (rs.token_rejected)  set_chip(ui.chip_pair, "REVOKED", COL_RED);
    else                         set_chip(ui.chip_pair, "PAIRED", COL_GREEN);

    if (!rs.has_token)
        set_text(ui.label_token, "Open pairing in Headspace");
    else
        set_text(ui.label_token, "Token ..." + rs.token_last4 + "   " + fmt_issued(rs.issued_at));

    if (!rs.has_token || rs.token_rejected)
        set_text(ui.label_last, "then tap Pair");
    else
        set_text(ui.label_last, "Last: " + (rs.last_result.length() ? rs.last_result : String("-")));
}

void AppSettings::onRemoteTick(lv_timer_t* t) {
    ((AppSettings*)t->user_data)->RefreshRemote();
}

void AppSettings::onPair(lv_event_t* e) {
    AppSettings* self = (AppSettings*)lv_event_get_user_data(e);
    Net::Server.remote().requestPair();
    self->RefreshRemote();
}
