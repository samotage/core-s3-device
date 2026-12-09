#ifndef __DIAG_CRASH_REPORT_H
#define __DIAG_CRASH_REPORT_H

#include <Arduino.h>

// Crash reports to Headspace (#4961). Contract:
// docs/api/crash-report-api-4961.md
//
// On a boot that follows a crash-class reset, or a death mid-recording, Capture()
// writes /CRASH_<id>.json to the SD card and, when the flash holds a core dump,
// copies it to /CRASH_<id>.core and erases the flash copy (so a later brownout
// can't re-attach a stale dump). The upload loop sends the oldest pending report
// (R1 JSON, then R2 raw dump) and deletes both files only after Headspace confirms.

namespace CrashReport {

// Call once per boot after the SD card is mounted and before recording resumes.
// Safe to call repeatedly: it acts at most once per boot.
void Capture();

// Oldest pending report on the card. Returns false when there is none.
// id = "core-s3-000012"; json = the R1 body; core_path = "/CRASH_<n>.core" or ""
// when there is no dump. Caller holds no bus lock; this takes it.
bool NextPending(String& id, String& json, String& core_path);

// Delete a report's files once Headspace has both parts.
void Done(const String& id);

// Count of reports waiting on the card (for /api/diag).
int PendingCount();

}  // namespace CrashReport

#endif
