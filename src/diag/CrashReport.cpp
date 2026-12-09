#include "CrashReport.h"
#include "CrashLog.h"

#include <SD.h>
#include <Preferences.h>
#include <esp_core_dump.h>
#include <esp_partition.h>
#include <esp_heap_caps.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "config.h"
#if defined(__has_include)
#  if __has_include("secrets.h")
#    include "secrets.h"
#  endif
#endif
#ifndef REC_HOSTNAME
#  define REC_HOSTNAME "core-s3"
#endif

extern SemaphoreHandle_t g_spi_bus_mutex;

namespace CrashReport {

static inline void bus_take() { if (g_spi_bus_mutex) xSemaphoreTake(g_spi_bus_mutex, portMAX_DELAY); }
static inline void bus_give() { if (g_spi_bus_mutex) xSemaphoreGive(g_spi_bus_mutex); }

#define CR_PREFIX "CRASH_"
#define TIME_SANE_EPOCH 1735689600L  // 2025-01-01: the clock has been NTP-synced

static String id_for(uint32_t n) {
    char b[24];
    snprintf(b, sizeof(b), "%s-%06lu", REC_HOSTNAME, (unsigned long)n);
    return String(b);
}
static String path_for(uint32_t n, const char* ext) {
    char b[32];
    snprintf(b, sizeof(b), "/" CR_PREFIX "%06lu.%s", (unsigned long)n, ext);
    return String(b);
}

// Never reuse a report number: it is Headspace's idempotency key.
static uint32_t next_seq() {
    Preferences p;
    uint32_t n = 0;
    if (p.begin("recorder", false)) {
        n = p.getUInt("crash_seq", 0) + 1;
        p.putUInt("crash_seq", n);
        p.end();
    }
    return n;
}

static String hex32(uint32_t v) {
    char b[12];
    snprintf(b, sizeof(b), "0x%08lx", (unsigned long)v);
    return String(b);
}

// Copy the flash core dump to the card. Returns its size, or 0 on failure.
static size_t copy_dump(const String& path) {
    size_t addr = 0, size = 0;
    if (esp_core_dump_image_get(&addr, &size) != ESP_OK || size == 0) return 0;
    const esp_partition_t* part =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_COREDUMP, nullptr);
    if (!part) return 0;
    uint8_t* buf = (uint8_t*)heap_caps_malloc(4096, MALLOC_CAP_DEFAULT);
    if (!buf) return 0;
    size_t off = addr - part->address, done = 0;
    bus_take();
    File f = SD.open(path, FILE_WRITE);
    if (f) {
        while (done < size) {
            size_t n = (size - done < 4096) ? size - done : 4096;
            if (esp_partition_read(part, off + done, buf, n) != ESP_OK) break;
            if (f.write(buf, n) != n) break;
            done += n;
        }
        f.close();
    }
    if (done != size) SD.remove(path);
    bus_give();
    heap_caps_free(buf);
    return done == size ? size : 0;
}

void Capture() {
    static bool done = false;
    if (done) return;
    if (!Diag::CrashReset() && !Diag::DiedWhileRecording()) { done = true; return; }
    if (SD.cardType() == CARD_NONE) return;   // card not mounted yet; caller retries
    done = true;

    uint32_t n = next_seq();
    String id  = id_for(n);

    // Core dump: only a panic-path reset writes one. A dump present on any other
    // boot is from an older crash, already reported or never ours to claim.
    String cd = "{\"present\":false}";
    const char* r = Diag::ResetReason();
    bool panic_path = !strcmp(r, "PANIC") || !strcmp(r, "INT_WDT") || !strcmp(r, "TASK_WDT");
    size_t addr = 0, size = 0;
    if (panic_path && esp_core_dump_image_get(&addr, &size) == ESP_OK && size > 0) {
        esp_core_dump_summary_t* sm =
            (esp_core_dump_summary_t*)heap_caps_malloc(sizeof(esp_core_dump_summary_t), MALLOC_CAP_DEFAULT);
        bool have_sm = sm && esp_core_dump_get_summary(sm) == ESP_OK;
        size_t copied = copy_dump(path_for(n, "core"));
        cd = String("{\"present\":") + (copied ? "true" : "false") + ",\"size\":" + String((uint32_t)copied);
        if (have_sm) {
            char task[17] = {0}, sha[17] = {0};
            memcpy(task, sm->exc_task, 16);
            memcpy(sha, sm->app_elf_sha256, 16);
            cd += String(",\"task\":\"") + task + "\",\"pc\":\"" + hex32(sm->exc_pc) +
                  "\",\"exc_cause\":" + String((uint32_t)sm->ex_info.exc_cause) +
                  ",\"exc_vaddr\":\"" + hex32(sm->ex_info.exc_vaddr) + "\",\"backtrace\":[";
            for (uint32_t i = 0; i < sm->exc_bt_info.depth && i < 16; i++) {
                if (i) cd += ",";
                cd += "\"" + hex32(sm->exc_bt_info.bt[i]) + "\"";
            }
            cd += String("],\"backtrace_corrupted\":") + (sm->exc_bt_info.corrupted ? "true" : "false") +
                  ",\"elf_sha256\":\"" + sha + "\"";
        }
        cd += "}";
        if (sm) heap_caps_free(sm);
        // On the card now: erase flash so a later non-panic reset can't re-attach it.
        if (copied) esp_core_dump_image_erase();
    }

    String rec = "null";
    if (Diag::DiedWhileRecording()) {
        const char* fn = Diag::DiedRecordingFile();
        if (fn[0] == '/') fn++;
        // Same predicate AppRecorder uses to attempt the resume (append to this file).
        bool resumed = Diag::DiedRecordingSecs() >= 60 && Diag::DiedUptimeMs() >= 60000UL;
        rec = String("{\"filename\":\"") + fn + "\",\"died_at_secs\":" +
              String(Diag::DiedRecordingSecs()) + ",\"resumed\":" + (resumed ? "true" : "false") + "}";
    }

    String when = "null";
    time_t now = time(nullptr);
    if (now > TIME_SANE_EPOCH) {
        char b[32];
        struct tm tmv;
        localtime_r(&now, &tmv);
        strftime(b, sizeof(b), "\"%Y-%m-%dT%H:%M:%S%z\"", &tmv);
        when = b;
    }

    String summary = Diag::BootSummary();
    summary.replace("\\", "\\\\");
    summary.replace("\"", "\\\"");
    String json = String("{\"report_id\":\"") + id + "\",\"device_id\":\"" REC_HOSTNAME "\",\"reason\":\"" +
                  r + "\",\"boot_summary\":\"" + summary + "\",\"recording\":" + rec +
                  ",\"coredump\":" + cd + ",\"detected_at\":" + when + "}";

    bus_take();
    File f = SD.open(path_for(n, "json"), FILE_WRITE);
    bool ok = (bool)f && f.print(json) == json.length();
    if (f) f.close();
    bus_give();
    Serial.printf("[CRASH] report %s %s (%u bytes)\n", id.c_str(), ok ? "queued" : "WRITE FAILED",
                  (unsigned)json.length());
}

// Oldest = lowest number. Directory order is not creation order on FAT, so scan.
static bool lowest(uint32_t& out) {
    bool any = false;
    bus_take();
    File dir = SD.open("/");
    if (dir) {
        for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
            const char* nm = f.name();
            const char* b  = strrchr(nm, '/');
            b = b ? b + 1 : nm;
            size_t L = strlen(b);
            if (!strncmp(b, CR_PREFIX, 6) && L > 5 && !strcmp(b + L - 5, ".json")) {
                uint32_t v = (uint32_t)strtoul(b + 6, nullptr, 10);
                if (!any || v < out) { out = v; any = true; }
            }
            f.close();
        }
        dir.close();
    }
    bus_give();
    return any;
}

bool NextPending(String& id, String& json, String& core_path) {
    uint32_t n = 0;
    if (!lowest(n)) return false;
    id = id_for(n);
    json = "";
    core_path = "";
    bus_take();
    File f = SD.open(path_for(n, "json"), FILE_READ);
    if (f) {
        json = f.readString();
        f.close();
    }
    if (SD.exists(path_for(n, "core"))) core_path = path_for(n, "core");
    bus_give();
    if (json.length() == 0) {   // unreadable: drop it rather than wedge the queue
        Done(id);
        return false;
    }
    return true;
}

void Done(const String& id) {
    int dash = id.lastIndexOf('-');
    uint32_t n = (uint32_t)strtoul(id.c_str() + dash + 1, nullptr, 10);
    bus_take();
    SD.remove(path_for(n, "json"));
    SD.remove(path_for(n, "core"));
    bus_give();
    Serial.printf("[CRASH] report %s delivered — removed from card\n", id.c_str());
}

int PendingCount() {
    int c = 0;
    bus_take();
    File dir = SD.open("/");
    if (dir) {
        for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
            const char* nm = f.name();
            const char* b  = strrchr(nm, '/');
            b = b ? b + 1 : nm;
            size_t L = strlen(b);
            if (!strncmp(b, CR_PREFIX, 6) && L > 5 && !strcmp(b + L - 5, ".json")) c++;
            f.close();
        }
        dir.close();
    }
    bus_give();
    return c;
}

}  // namespace CrashReport
