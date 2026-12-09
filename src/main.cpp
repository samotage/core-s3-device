#include <Arduino.h>
#include <FFat.h>
#include <Wire.h>
#include <BLEDevice.h>
#include <nvs_flash.h>

#include "config.h"
#include "M5GFX.h"
#include "M5Unified.h"
#include "lvgl.h"
#include "m5gfx_lvgl.h"
#include "esp_camera.h"

#include "App.h"
#include "net/RecorderServer.h"
#include "diag/CrashReport.h"
#include "diag/CrashLog.h"
#include "pages/AppSettings/AppSettings.h"
#include "pages/AppPower/AppPowerModel.h"

void setup() {
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
        ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }

    Serial.begin(115200);   // was 15200 (typo); USB-CDC ignores it but it matters for non-CDC builds
    delay(1500);            // let USB-CDC enumerate so the next few prints actually emit
    Serial.println("[BOOT] setup() entered"); Serial.flush();

    // Black box FIRST: capture esp_reset_reason() and the previous boot's RTC
    // block before any other init can disturb them. This is what tells us whether
    // a severed recording was a crash, a watchdog, a brownout, or a power-off.
    Diag::Begin();

    M5.begin();
    Serial.println("[BOOT] M5.begin() ok"); Serial.flush();

#if defined(M5CORES3)
    Serial.printf("M5CoreS3 User Demo, Version: %s\r\n", DEMO_VERSION);
#elif defined(M5CORES3SE)
    Serial.printf("M5CoreS3SE User Demo, Version: %s\r\n", DEMO_VERSION);
#endif

    // BM8563 Init (clear INT)
    M5.In_I2C.writeRegister8(0x51, 0x00, 0x00, 100000L);
    M5.In_I2C.writeRegister8(0x51, 0x01, 0x00, 100000L);
    M5.In_I2C.writeRegister8(0x51, 0x0D, 0x00, 100000L);

    // AW9523 Control BOOST
    M5.In_I2C.bitOn(AW9523_ADDR, 0x03, 0b10000000, 100000L);  // BOOST_EN
    Serial.println("[BOOT] BM8563/AW9523 init ok"); Serial.flush();

#if MONKEY_TEST_ENABLE
    M5.Speaker.setAllChannelVolume(0);
#endif
    // Brightness honours the persisted Settings value (Page::g_app_brightness)
    // — defaults to DEFAULT_BRIGHTNESS until the user touches the slider.
    M5.Display.setBrightness(Page::GetCurrentBrightness());

    // FR-SPLASH: draw a branded "Starting..." frame immediately, directly via
    // M5GFX, before the multi-second LVGL/SD-mount/WiFi-join init below. A
    // healthy boot takes several seconds; without this the lit-but-blank panel
    // looks dead (the "should I bin it?" scare). LVGL overwrites this with the
    // recorder screen once the app loop starts. Brand palette: BG 0x1A1A1A,
    // copper 0xC78C5C, grey 0xA8A39D.
    M5.Display.fillScreen(M5.Display.color888(0x1A, 0x1A, 0x1A));
    M5.Display.setTextSize(3);
    M5.Display.setTextColor(M5.Display.color888(0xC7, 0x8C, 0x5C));
    M5.Display.drawCenterString("otageLabs", M5.Display.width() / 2,
                                M5.Display.height() / 2 - 30);
    M5.Display.setTextSize(2);
    M5.Display.setTextColor(M5.Display.color888(0xA8, 0xA3, 0x9D));
    M5.Display.drawCenterString("Starting...", M5.Display.width() / 2,
                                M5.Display.height() / 2 + 12);
    Serial.println("[BOOT] splash drawn"); Serial.flush();

    // Make sure the AXP2101 ADC is sampling so the status bar gets real
    // battery readings from boot (otherwise vbat stays at last-cached 0).
    {
        Page::AppPowerModel pm;
        pm.AxpAdcEnable();
        // FR-PWRON: quick-tap power-on from hardware-off (AXP2101 reg 0x27
        // ONLEVEL). Re-asserts the short power-on press so a normal tap boots
        // the device in the field. Logs the before/after register over serial.
        pm.ConfigurePowerKey();
    }

    lv_init();
    m5gfx_lvgl_init();
    Serial.println("[BOOT] LVGL init ok"); Serial.flush();

    App_Init();
    Serial.println("[BOOT] App_Init() done"); Serial.flush();

    // App_Init loads the recorder page, which mounts the card, so the boot record
    // can land now. No-ops (and is retried from the loop) if the card isn't up.
    Diag::FlushToSD();
    CrashReport::Capture();   // queue a crash report for Headspace (#4961)

    // WiFi file server so a Headspace agent can pull recordings (no-op offline).
    Net::Server.begin();
    Serial.println("[BOOT] Net::Server.begin() done"); Serial.flush();
}

void loop() {

    lv_timer_handler();
    Net::Server.loop();

    // Retry the boot record until the card is mounted (writes at most once per
    // boot). Cheap: returns immediately once written. Never runs during a capture
    // because a capture can only start after the card mounts.
    Diag::FlushToSD();
    CrashReport::Capture();   // no-op once done; retries until the card mounts

    delay(10);
}
