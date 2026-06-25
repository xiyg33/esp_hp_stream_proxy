# ESP32-S3 Pure Streaming Wi-Fi to USB Print Proxy

Independent ESP-IDF 6.0.1 project for ESP32-S3-WROOM-1-N16R2.

The computer-side HP driver renders Word, PowerPoint, PDF, or other documents.
This firmware does not parse the print stream. It forwards bytes unchanged:

```text
RAW TCP 9100 -> fixed 1 MiB PSRAM buffer -> USB Printer Bulk OUT
```


Created by [github.com/MarsONTU](https://github.com/MarsONTU).

## Behavior

- SoftAP: `ESP-HP Printer`, password `303030303`, address `192.168.4.1`.
- RAW TCP printing: port `9100`.
- One active print connection at a time. Additional connections are closed.
- Sixteen fixed 64 KiB PSRAM blocks provide a bounded 1 MiB pipeline.
- Each block has an internal-RAM descriptor, sequence, stream offset, length,
  CRC32, ownership state, and 16-byte guards before and after its PSRAM payload.
  CRC and guards are checked again before USB output.
- The stream is not written to Flash and memory use does not grow with job size.
- Printing starts while TCP data is still arriving.
- Printer Bulk IN responses are discarded. Normal computer-generated print
  data is forwarded unchanged; UEL/PJL is emitted only during fault recovery.
- Before the first job byte is sent, an unavailable printer is waited for and
  TCP backpressure limits the PC. After any job byte has been sent, losing
  Printer Ready aborts the TCP job and it is never resumed.
- TCP FIN completes a job only after all earlier PSRAM blocks have been sent by
  USB Bulk OUT.
- TCP errors, user cancellation, five minutes without TCP data or FIN, and USB
  Bulk OUT failure abort the job and release every PSRAM block.
- The first USB failure halts and flushes Bulk OUT, clears the endpoint, and
  attempts one Printer Soft Reset before queued blocks are reclaimed.
- Any partial-job abort also sends HP UEL + PJL RESET + UEL to exit the
  printer's page-description-language parser, cycles the USB root port for
  500 ms, and waits for re-enumeration. Later jobs are held until the
  reconnected printer passes another language purge.
- Completion requires continuous block sequencing, a fully released block pool,
  and exact equality between TCP received bytes and confirmed USB sent bytes.
- If any bytes were already sent, abort performs a Printer Soft Reset. Partial
  pages may already have printed.
- No print job survives reboot. There is no Flash spool, retry, or multi-job
  queue.

## Hardware

Use an external protected USB-A Host adapter:

| ESP32-S3 | USB-A Host |
| -------- | ---------- |
| GPIO19   | D-         |
| GPIO20   | D+         |
| GND      | GND        |

Provide protected/current-limited 5 V VBUS and common ground. Do not use the
board's native `ESP USB` device connector to power the printer.

## Build

```powershell
cd D:\extracurricular\ESP32-code\esp_hp_stream_proxy
idf.py set-target esp32s3
idf.py build
```

Flash only when ready to replace the current firmware:

```powershell
idf.py -p COM10 flash monitor
```

Connect Windows to `ESP-HP Printer`, then configure a Standard TCP/IP printer:

- Address: `192.168.4.1`
- Protocol: RAW
- Port: `9100`
- SNMP: disabled
- Driver: HP LaserJet Pro MFP M226dw PCL6 or compatible HP Universal PCL6

Management page: `http://192.168.4.1/`

## HTTP API

- `GET /`
- `GET /api/status`
- `POST /api/jobs/cancel?id=<active_job_id>`

The status API reports TCP/USB rates, block ownership counts, CRC/guard/sequence
failures, minimum heap levels, the first latched fault, USB transfer status,
printer wait reason, and the last abort reason.

## Documentation

- `AI_HANDOFF.md`: architecture, invariants, code ownership, and handoff notes
  for future AI/code maintainers.
- `USER_MANUAL.md`: Chinese product usage manual for wiring, Windows setup,
  operation, and troubleshooting.
