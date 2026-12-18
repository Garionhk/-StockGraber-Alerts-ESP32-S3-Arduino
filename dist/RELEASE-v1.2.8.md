# StockGraber Alerts v1.2.8 — ESP32-S3 N16R8

Joins the strongest Wi-Fi access point that accepts it, and resends a report
until ntfy takes it.

## Fixes

- **Networks with several access points.** Where access points share one name
  (mesh, or a controller such as Omada), the node joined the first one it
  heard, not the strongest, and kept going back to it even if the router
  refused it there. It then stayed offline and missed its reports. It now
  scans, tries each access point from strongest to weakest, and moves on when
  one refuses or takes longer than 12 seconds.
- **Reports that fail to send are resent.** A report was marked as sent even if
  ntfy never took it. It is now kept and resent after 1 minute, then at growing
  gaps of up to 15 minutes, until it gets through. Parts that did arrive are
  not repeated. After a restart the report is built again, until that market's
  next session opens. One cut off by five restarts is given up.

## New

- **Signal strength in the Wi-Fi list.** The settings page lists networks
  strongest first, with the signal of each access point; tap one to pick it.
  It also shows the network, signal and access point in use.
- **Wi-Fi failures are explained in the log**: each access point tried, and why
  it failed.

## Download

| File | For |
| --- | --- |
| `stockgraber-v1.2.8-esp32s3-n16r8-app.bin` | **Upgrading** a StockGraber node — app only, write at `0x10000`; keeps settings |
| `stockgraber-v1.2.8-esp32s3-n16r8.bin` | **New board** — ESP32-S3 N16R8 (16 MB flash, 8 MB octal PSRAM), merged image, write at `0x0` |

SHA-256:
- app: `40a34e01a64db915736509ac1c9c530c5c74170415c9b74d3f63fa9cae14ffbf`
- merged: `f54910367cd1e0c31dbcdc81c75088bde938e8966797c3b36c95460317b77fa2`

Full instructions: `flash.md`.

## Upgrading from v1.0.0 – v1.2.7

Write the **app file only**. Settings, watchlist and price alerts are kept:

```bash
esptool --port <PORT> --baud 460800 write-flash 0x10000 stockgraber-v1.2.8-esp32s3-n16r8-app.bin
```

Do **not** write the merged image to upgrade. It covers the whole 16 MB,
including the blank settings area, so it wipes Wi-Fi, ntfy settings and the
watchlist.

## New board

```bash
esptool --port <PORT> --baud 460800 write-flash 0x0 stockgraber-v1.2.8-esp32s3-n16r8.bin
```

Then join the `StockGraber-Setup-XXXX` Wi-Fi to set it up.

## Build

ESP32 Arduino core 3.3.10, ArduinoJson 7.4.3,
`esp32:esp32:esp32s3:PSRAM=opi,FlashSize=16M,PartitionScheme=app3M_fat9M_16MB,CDCOnBoot=cdc` —
1,180,919 bytes (37% of the 3 MB app partition).

## Tested

On an N16R8, on a network with three access points where the strongest refused
the node: it moved to the next one and connected, both at startup and from its
fallback hotspot. The report it had missed while offline then arrived.

Resending: with three failures forced in a test build, the board retried at
growing gaps and then delivered the report. The same code also passed a
simulation on the Mac covering being offline, one failed part of several,
restarts, and two days' reports waiting at once.

Not yet tested on the board: resending one part of a multi-part report.

## Known limitations

- The node chooses an access point only when it joins. It does not move to a
  stronger one while connected; a restart makes it choose again.
- If ntfy took a report but its answer was lost, the report arrives twice.
- ^HSI and 000001.SS sometimes have no bar at all for a day on Yahoo; their
  change is then measured against the last day that has one.
- A failed ntfy poll just waits for the next one (12 s by default), so a
  command can be delayed on a poor network. A command sent while the node is
  restarting can be missed.
- Alerts can lag: up to 5 minutes from the check interval, plus Yahoo's own
  delay (~15 minutes for Hong Kong).
- Settings page is plain HTTP; ntfy and Yahoo TLS certificates are not verified.
