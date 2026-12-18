# StockGraber Alerts v1.2.7 — ESP32-S3 N16R8

A daily report that misses its day is sent late instead of skipped.

## Fixes

- **Late reports catch up.** A report was due from ~20 minutes after the
  close until the market's local midnight. If the node was busy (a long
  `status`), restarting or offline until after midnight, that day's report
  was never sent, and a missed Friday was lost for good because weekends are
  skipped. A missed report now still goes out, titled with the day it belongs
  to, until the market's next session opens:

  | Missed | Still sent until |
  | --- | --- |
  | Thursday's US report | 9:30 ET Friday |
  | Friday's US report | over the weekend, and Monday before 9:30 ET |
  | Thursday's Hong Kong report | 9:30 HKT Friday |
  | Currencies, futures, crypto | the next day's report time (these trade around the clock, so a late one shows the price when it is sent) |

  Only the latest trading day is caught up: a node that was off for several
  days sends one report per market, not a backlog.
- **Reports wait for the clock.** Until NTP sets the time the node believes
  it is 1970; reports are no longer considered then.

## Download

| File | For |
| --- | --- |
| `stockgraber-v1.2.7-esp32s3-n16r8-app.bin` | **Upgrading** a StockGraber node — app only, write at `0x10000`; keeps settings |
| `stockgraber-v1.2.7-esp32s3-n16r8.bin` | **New board** — ESP32-S3 N16R8 (16 MB flash, 8 MB octal PSRAM), merged image, write at `0x0` |

SHA-256:
- app: `440e8178d5ca6c288613e3c0798a7fa5e984984c9e161cc486d10d6de17cf61a`
- merged: `68d84317cc59243a08d7c3bd7c0dfcb09a8cb6f566976eca3143ea1c90bffa1b`

Full instructions: `flash.md`.

## Upgrading from v1.0.0 – v1.2.6

Write the **app file only**. Settings, watchlist and price alerts are kept:

```bash
esptool --port <PORT> --baud 460800 write-flash 0x10000 stockgraber-v1.2.7-esp32s3-n16r8-app.bin
```

Do **not** write the merged image to upgrade. It covers the whole 16 MB,
including the blank settings area, so it wipes Wi-Fi, ntfy settings and the
watchlist.

## New board

```bash
esptool --port <PORT> --baud 460800 write-flash 0x0 stockgraber-v1.2.7-esp32s3-n16r8.bin
```

Then join the `StockGraber-Setup-XXXX` Wi-Fi to set it up.

## Build

ESP32 Arduino core 3.3.10, ArduinoJson 7.4.3,
`esp32:esp32:esp32s3:PSRAM=opi,FlashSize=16M,PartitionScheme=app3M_fat9M_16MB,CDCOnBoot=cdc` —
1,169,163 bytes (37% of the 3 MB app partition).

## Tested

The rule for which day is owed was checked against twelve times in a Python
copy of the logic: after the close, just before and after local midnight,
before and after the next open, a weekend, Monday morning, a DST change, and
Hong Kong and crypto. On an N16R8 the same source, built with serial on UART,
started up after the day's reports had gone out and did not repeat them.

Not yet seen on the board: a report actually catching up a missed day.

## Known limitations

- ^HSI and 000001.SS sometimes have no bar at all for a day on Yahoo; their
  change is then measured against the last day that has one.
- A failed ntfy poll just waits for the next one (12 s by default), so a
  command can be delayed on a poor network. A command sent while the node is
  restarting can be missed.
- Alerts can lag: up to 5 minutes from the check interval, plus Yahoo's own
  delay (~15 minutes for Hong Kong).
- Settings page is plain HTTP; ntfy and Yahoo TLS certificates are not verified.
