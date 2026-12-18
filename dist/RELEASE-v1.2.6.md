# StockGraber Alerts v1.2.6 — ESP32-S3 N16R8

Fixes watchdog reboots from a stalled connection, and daily reports lost to a
reboot.

## Fixes

- **No more hang on a stalled response.** Yahoo's replies carry no length
  header, and the ESP32 core reads such a reply for as long as the connection
  looks open, with no time limit. A connection that stalled without closing
  hung the node until the watchdog rebooted it ("Reset: task watchdog"), seen
  in the middle of a `status`. A Yahoo response now gives up after 15 s
  without data or 45 s in all, and is retried like any failed fetch. An ntfy
  poll gives up after 30 s.
- **A report cut off by a restart is sent again.** A market's daily report was
  marked as sent before it went out, so a reboot partway through lost that
  report for the day. It is now marked "under way" first and "sent" when it
  finishes. After a reboot, a report still under way gets one more try, then
  the day is given up so a crash can't repeat it forever.

## Download

| File | For |
| --- | --- |
| `stockgraber-v1.2.6-esp32s3-n16r8-app.bin` | **Upgrading** a StockGraber node — app only, write at `0x10000`; keeps settings |
| `stockgraber-v1.2.6-esp32s3-n16r8.bin` | **New board** — ESP32-S3 N16R8 (16 MB flash, 8 MB octal PSRAM), merged image, write at `0x0` |

SHA-256:
- app: `fc8646b5dd33fa74d1586e16abc0ef100b7aead2d2be24eccc972d81198f0a16`
- merged: `dfc3d116fa2aa3fbd0ad11b7279c9900bb339b4a5a2598cba49840e2d798058b`

Full instructions: `flash.md`.

## Upgrading from v1.0.0 – v1.2.5

Write the **app file only**. Settings, watchlist and price alerts are kept:

```bash
esptool --port <PORT> --baud 460800 write-flash 0x10000 stockgraber-v1.2.6-esp32s3-n16r8-app.bin
```

Do **not** write the merged image to upgrade. It covers the whole 16 MB,
including the blank settings area, so it wipes Wi-Fi, ntfy settings and the
watchlist.

## New board

```bash
esptool --port <PORT> --baud 460800 write-flash 0x0 stockgraber-v1.2.6-esp32s3-n16r8.bin
```

Then join the `StockGraber-Setup-XXXX` Wi-Fi to set it up.

## Build

ESP32 Arduino core 3.3.10, ArduinoJson 7.4.3,
`esp32:esp32:esp32s3:PSRAM=opi,FlashSize=16M,PartitionScheme=app3M_fat9M_16MB,CDCOnBoot=cdc` —
1,169,135 bytes (37% of the 3 MB app partition).

## Tested on the board

The same source, built with serial on UART, ran on an N16R8 with 28 symbols.
It sent the day's US, Currencies, Commodities and Crypto reports once each, and
did not repeat them after a later restart. A `status` came back with all 28
symbols in under two minutes, with no restart.

Not yet seen on the board: a connection that actually stalls. That path is
checked in the code and the build only.

## Known limitations

- ^HSI and 000001.SS sometimes have no bar at all for a day on Yahoo; their
  change is then measured against the last day that has one.
- A failed ntfy poll just waits for the next one (12 s by default), so a
  command can be delayed on a poor network. A command sent while the node is
  restarting can be missed.
- Alerts can lag: up to 5 minutes from the check interval, plus Yahoo's own
  delay (~15 minutes for Hong Kong).
- Settings page is plain HTTP; ntfy and Yahoo TLS certificates are not verified.
