# Crash Report API: CoreS3 recorder to Headspace (#4961)

**Status:** contract. Firmware side built by Chip. Headspace side owned by Con.

## Why

On 2026-12-09 the recorder PANICked 17 min 28 s into a 2 h meeting (REC_089). The
crash was found only because someone read `/api/diag` by hand. Firmware now keeps an
ELF core dump in flash and resumes the same WAV after a restart. Headspace needs to
be told when a crash happens, so the crash is analysed rather than missed.

## Flow

1. The device restarts with a crash reason (PANIC, TASK_WDT, INT_WDT, WDT,
   BROWNOUT), or dies mid-recording. On boot it writes a pending report to the SD
   card (`/CRASH_PENDING.json`, with the raw dump at `/CRASH_PENDING.core`).
2. Once idle with a route to Headspace, the device sends the report (R1), then the
   raw core dump (R2). Both go before any WAV upload in that cycle.
3. The pending files are deleted only after a 2xx. Until then they go again on every
   cycle, which makes `report_id` idempotency mandatory.

## Auth and routing

The paths are the same on both routes, and both use the per-device recorder token
(`Authorization: Bearer <token>`, as in `remote-upload-api-4309.md`).

- LAN: the host and port of the discovered `upload_url`, over plain HTTP.
- Remote: `public_base_url` through the Funnel, over HTTPS. **nginx must allow
  `/api/recorder/crash-reports*`**. Every other path is a 404 there today.

## R1: submit a crash report

`POST /api/recorder/crash-reports`, `Content-Type: application/json`

```json
{
  "report_id": "core-s3-000012",
  "device_id": "core-s3",
  "reason": "PANIC",
  "boot_summary": "BOOT #2 reason=PANIC | DIED MID-RECORDING /REC_089.wav bytes=33536000 secs=1048 uptime=1090491ms heap_int=168576 largest=131060 psram=7199459 min_free=168504 vbat=4048mV min_vbat=4040mV chg=2",
  "recording": {
    "filename": "REC_089.wav",
    "died_at_secs": 1048,
    "resumed": true
  },
  "coredump": {
    "present": true,
    "size": 41212,
    "task": "loopTask",
    "pc": "0x420a1b2c",
    "exc_cause": 28,
    "exc_vaddr": "0x00000000",
    "backtrace": ["0x420a1b2c", "0x420a0f10", "0x4037a2d4"],
    "backtrace_corrupted": false,
    "elf_sha256": "3fa1c09b2e7d4410"
  },
  "detected_at": "2026-12-09T14:47:12+11:00"
}
```

- `report_id` is unique per device and never reused (an NVS counter). It is the
  idempotency key.
- `recording` is `null` when no capture was live at the crash.
  - `filename` is the WAV the crash cut. After a resume that file holds the whole
    meeting. Headspace links the report to that upload by filename.
  - `resumed` is true when the device carried on recording into that same file.
- `coredump` is `{"present": false}` when there is no dump. This happens with a
  brownout or watchdog that left none.
- `detected_at` is `null` if the clock was not yet synced.

Responses:
- `201 {"report_id": "...", "task_id": 1234}`: stored, and an analysis task created.
- `200 {"report_id": "...", "task_id": 1234, "duplicate": true}`: already have it.
  Send the same body again and change nothing.
- `401`: bad token. The device keeps the report and retries.
- `4xx/5xx`: the device keeps the report and retries.

### Headspace side for R1 (Con)

1. Persist the report.
2. Create **one task per `report_id`**:
   - project `CoreS3`
   - assignee persona `firmware-engineer-chip-49`
   - title `CoreS3 crash: <reason> in <filename> at <mm:ss>` (or `... while idle`)
   - priority `high`
3. Attach the report JSON to that task as an artifact or attachment.
4. If a recording upload with that `filename` exists or arrives later, cross-reference
   it on the task.
5. Raise an operator notification, so Sam knows without reading `/api/diag`.
6. Do not auto-start the task. Starting an agent stays Sam's call.

## R2: upload the raw core dump

`PUT /api/recorder/crash-reports/<report_id>/coredump`,
`Content-Type: application/octet-stream`, `Content-Length` up to 262144 (256 KB).

The body is the raw core dump image exactly as read from the flash `coredump`
partition. It starts with the partition header, not ELF magic: the first 4 bytes
are the little-endian image length (`64 52 00 00` = 21092). Decode it with
`esp-coredump --chip esp32s3 info_corefile -t raw -c <id>.core --gdb
xtensa-esp32s3-elf-gdb <elf>`, using the ELF archived as
`~/dev/otagelabs/core-s3-elf/<elf_sha256>.elf`. Verified on a bench PANIC, it
resolves to file and line.

Responses:
- `201 {"bytes_written": <n>}`: attach it to the same task as `<report_id>.core`.
  The device treats it as done only when `bytes_written` equals the length it sent.
- `200 {"bytes_written": <n>, "duplicate": true}`: already stored.
- `404`: unknown `report_id`. The device sends R1 again and then R2.

R2 is only sent after R1 has succeeded. If `coredump.present` is false, there is
no R2.

## Device UI

The recorder screen also shows a banner when a capture resumed after a restart:
`Restarted at 17:28 - crash logged`. It stays up until Stop, so the operator sees
it during the meeting, not just in the log afterwards.
