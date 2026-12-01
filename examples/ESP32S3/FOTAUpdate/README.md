# FOTAUpdate - ESP32-S3

## Purpose

Update the ESP32-S3 application through the CZ-N706B modem's FTP service.
The modem firmware is not updated. One firmware FTPGET streams the entire file;
1024-byte blocks are written into the inactive OTA app slot with incremental MD5.
The whole image is never stored in RAM, and PSRAM is not used.

## Hardware and Arduino IDE

- Board: ESP32S3 Dev Module; match the actual flash size and board configuration.
- ON_OFF: GPIO2; LDO_EN: GPIO1.
- MODEM_RX_PIN: GPIO37, connected to modem TX.
- MODEM_TX_PIN: GPIO38, connected to modem RX.
- Modem interface: UART2, 115200 baud; PC Serial: 115200 baud; common ground.
- PSRAM: Disabled.
- USB CDC On Boot: Disabled.
- Select an OTA-capable partition scheme with two app slots and otadata.
  The inactive slot must fit the new application. A No OTA scheme is unsuitable.
- Upload this updater by USB first. Keep FtpDownloadParser.h beside FOTAUpdate.ino.
- Provide stable modem and MCU power throughout download and flash operations.

## FTP settings and files

Replace YOUR_FTP_HOST, YOUR_FTP_USER and YOUR_FTP_PASSWORD in the sketch before use.
FTP_PORT defaults to 21. Set APN for the SIM; the public default is simplio.apn.
Unconfigured placeholders are rejected before modem startup. Credentials are not
printed. Keep private settings out of public repositories.

| Setting | Default path | Content |
| --- | --- | --- |
| FIRMWARE_PATH | /esp32s3/fw.bin | ESP32-S3 application binary |
| SIZE_PATH | /esp32s3/fw.bin.size | Decimal byte count of that binary |
| MD5_PATH | /esp32s3/fw.bin.md5 | MD5 of that binary, 32 hexadecimal digits |

Use an application .bin built for this MCU and board configuration. Do not upload
a bootloader, partition table, merged flash image, or a binary for another MCU.
The size and MD5 text files allow optional CR/LF only: no BOM, filename, spaces or
comments. Replace all three files together when publishing a new firmware image.
FTPSIZE is not used. The parser's file-size cap is 16 MiB; actual image size must
also fit the inactive OTA slot.

## Execution flow

1. Initialize GPIO power control and UART, confirm AT/SIM, set APN, wait for
   registration, and confirm or activate the XIIC data link.
2. Send ATE0. Before each login attempt, send FTPLOGOUT; its complete final OK or
   ERROR is accepted. Log in with PASV FTPLOGIN and require both command OK and
   the User logged in result.
3. Download and validate the size and MD5 files.
4. Select the inactive OTA partition and call esp_ota_begin with the known image
   size. This pre-erases the image area before firmware reception starts.
5. Send AT+FTPGET=/esp32s3/fw.bin,2,1 once per firmware transfer.
   Parse binary frames by declared length, write through esp_ota_write in
   1024-byte blocks, and accumulate MD5. Process the final partial block too.
   No offset/length requests or byte-offset resume are used.
6. Require the received byte count, modem completion total and size metadata to
   match, then compare the computed MD5 with the expected MD5.
7. FTPLOGOUT, release IP with XIIC=0, verify XIIC state 0 / 0.0.0.0, and restore
   echo with ATE1.
8. Use ModemPower_powerOff: verify AT, pulse ON_OFF HIGH for 3100 ms then LOW,
   and check AT silence. An unconfirmed shutdown blocks activation and restart.
9. Call esp_ota_end to validate the image and esp_ota_set_boot_partition to select
   the new application. Restart the MCU. No AT+CFUN modem reset is sent.

The new application's own initialization controls the modem after restart. It
must implement GPIO power-on and AT preparation if it uses the modem.

## Retry limits and disconnect recovery

All limits include the initial attempt; they are not additional retry counts.

| Scope | Total attempts | Retry behavior |
| --- | --- | --- |
| FTPLOGIN | 5 per session | Complete rejection permits retry after 2000 ms, starting with FTPLOGOUT. Each login wait is at most 60000 ms. |
| Size file | 5 per session | Complete ERROR with a settled boundary, or completed invalid content, permits retry after 2000 ms. |
| MD5 file | 5 per session | Same conditions and delay as the size file. |
| FTP session recovery | 3 total sessions | The disconnect condition below restarts login and the full verification/download sequence after 2000 ms. |

For any of the three downloads, a complete
`+FTP: Server Data Link Disconnect` line followed by RX idle timeout, without
transfer completion, permits session recovery only when no partial frame/control
line remains and the parser has not rejected the stream. Abort any partial OTA
write, then restart with FTPLOGOUT -> FTPLOGIN -> size -> MD5 -> pre-erase -> full
firmware download from the beginning. Login and metadata limits apply again
inside the new session.

A normal completed transfer followed by the same disconnect notification does
not trigger recovery. Partial/malformed frames, uncertain response boundaries,
or no response without that disconnect notification stop the run. Exhausting the
session limit leaves the unresolved response boundary blocked. The firmware is
downloaded again only through this bounded session-recovery path, not through
an independent per-file firmware retry loop.

## Buffers, progress and diagnostics

- UART RX buffer: 65536 bytes; firmware processing buffer: 1024 bytes.
- RX idle limit: 15000 ms; whole-file transfer limit: 1800000 ms.
- Progress format: `[FOTA] 100%`. Output is nonblocking, at most once per second
  when RX is drained and no partial control line is active. Percentages may be
  skipped; there is no Serial logging inside the flash-write callback.
- 100% means bytes written, not MD5/image validation or new-app boot success.
- Failure diagnostics report UART/control/payload byte counts, first-byte
  latency, parser state and a bounded control-only HEX trace. Declared binary
  payload is excluded from that trace.

## Results and limitations

Hardware update operation has been confirmed on ESP32-S3. The implementation has
also been compiled for the target board and exercised with host simulations.
These results do not establish reliability for every image, power supply or FTP
server. Confirm reception and reboot behavior on the actual deployment hardware.

`[OTA PASS]` confirms image validation and boot selection. Check the new firmware's
version/startup message and functions after reboot to confirm successful operation.
Failures before boot selection retain the current boot application. Automatic
rollback is not configured. An identical updater in the downloaded firmware can
download again on boot; production applications need version/trigger control.

AT silence is the GPIO shutdown criterion. Physical power OFF is not measured
without PWRMON, and LDO_EN remains HIGH as defined by the shared power API.
Pre-erasing avoids on-demand erase during reception, but flash-write stalls can
still affect UART integrity. A software RX buffer does not guarantee protection
against hardware FIFO overflow; UART hardware flow control is not configured.

Plain FTP and MD5 detect corruption but do not authenticate the publisher or
prevent deliberate tampering. Production updates need authenticated delivery and
firmware signature verification.
