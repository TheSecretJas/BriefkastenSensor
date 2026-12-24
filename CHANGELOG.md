# Changelog
All notable changes to this project will be documented in this file.

## [Unreleased]
### Fixed
* **WiFi Reconnect:** The gateway did not reconnect after a WiFi outage. The Arduino core only reconnects automatically for some disconnect reasons; when the router deauthenticated clients (e.g. on a reboot), or when WiFi was not available at boot, the gateway stayed offline until a manual restart. It now checks the connection in the main loop, retries every 30 s without blocking LoRa reception, restarts mDNS and SNTP after reconnecting, and only reboots as a last resort after 30 minutes without WiFi.
* **Mails Lost During Outages:** A pending mail used to trigger a restart when WiFi was down, which discarded it. Mails are now kept in a queue in RTC memory (survives restarts) and sent once WiFi is back; failed sends (internet down) are retried every 10 minutes. Obsolete queued mails are dropped when the sender reports the flag as cleared.
* **Watchdog During Internet Outage:** A hanging TLS handshake (default timeout 120 s) or slow DNS could exceed the 15 s watchdog and reboot the gateway. Handshake timeout is now 15 s, the watchdog 30 s.
* **Clock After Boot Without WiFi:** SNTP is now configured even if WiFi is not available at boot, so the time is set as soon as the network returns.

### Added
* **WiFi Diagnostics:** The portal shows signal strength, WiFi outages since restart with the duration of the last one, and the reason of the last restart (power on, software, watchdog, crash, brownout). The OLED shows "Kein WLAN" while disconnected.

## [3.0.0] - 2026-12-06
### Upgrade Notes
* **Breaking: new radio format.** Sender and gateway must both be updated. Update the gateway first (portal update or USB), then flash the sender via USB (plain upload, no flash erase, no re-provisioning; the AES key stays). The new gateway still accepts an old sender until the first authenticated packet arrives and locks the old format afterwards. A new sender does not work with an old gateway.
* The 24 h climate history and the battery history start empty once after updating to this version (RTC memory layout consolidated). Daily statistics in NVS are kept.

### Added
* **Sender Battery History:** The gateway records the sender's battery voltage from every SYNC (one value per 2 h, up to 360 values / 30 days) in an RTC RAM ring buffer that survives software restarts and portal updates but not a power loss. The History tab shows the last 7 days with the warning threshold, a 7-day trend (mV/day, linear regression) and daily mean/min/max for up to 30 days. New endpoint `/api/battery`.
* **Authenticated Radio Link with Replay Protection:** LoRa packets now use AES-128-GCM (`[0x02][nonce 12][ciphertext][tag 16]`) with a key derived from the provisioned AES key via HMAC-SHA256. Any modified packet is rejected; the old AES-CBC format had no integrity protection and its first block could be altered by flipping IV bits. Every sender packet carries a strictly increasing counter in the nonce (reserved in NVS in blocks of 256, survives power loss); the gateway stores the last accepted counter in NVS and drops replays. Commands carry the counter of the SYNC they answer (`CMD #CTR RESET FLAGS`, `CMD #CTR SET ...`) and are accepted only once; event IDs for the ACK handshake are counter-based instead of random. The gateway accepts the old format only until the first authenticated packet arrives, then locks it permanently and always replies in the format of the received packet. The portal shows the link state and dropped packets and offers "Sender neu anlernen" (login required) after re-provisioning the sender.
* **Remote Sender Thresholds:** Distance (mail detected / mailbox empty) and battery (warning / reset) thresholds can be changed in the portal (System tab, login required). The gateway delivers them as `CMD SET full,empty,low_mv,high_mv` in the RX window after a SYNC; the sender validates them, stores them in NVS (namespace `snd_thr`) and reports its active values as fields 5 to 8 of every SYNC, which confirms the change. Pending values survive a gateway restart. After each executed command the sender sends another SYNC and listens again (max. 3 commands per cycle), so a flag reset and new thresholds fit into one cycle. Old gateways ignore the extra SYNC fields; with old sender firmware the portal shows that remote configuration is not supported.
* **Event Handshake:** Event messages (`STATUS NEW MAIL`, `STATUS BATTERY LOW`) now carry a random nonce and are acknowledged by the gateway with `ACK #NONCE`. The sender retries up to three times and only sets its RTC flag after a confirmed delivery; the gateway answers duplicates with a repeated ACK but processes them only once. Messages without a nonce (old sender firmware) are still accepted, so the gateway can be updated first.
* **Mail Log:** The SMTP client records the last dispatch cycle (subject, trigger, recipient count and every attempt with time, duration and the failing protocol step plus server reply). Shown in the portal via the new endpoint `/api/maillog`.
* **Test Mail:** New portal button (`POST /api/testmail`) to send a test email to the configured recipients. The dispatch runs in the main loop, outside of LoRa packet bursts.
* **Firmware Update via Portal (OTA):** New portal card to upload a gateway `firmware.bin` (`POST /api/ota`). Requires a login when a portal password is set. The upload must contain the gateway firmware ID (`BKS-FW-ID:gateway`), so sender or provisioning images are rejected; the image is validated before the new partition is activated. The portal shows the installed build. The CI checks that the ID is present only in the gateway image.
* **Portal Access Levels:** Viewing the portal, the test mail and the flag reset no longer require a login. Saving the configuration and uploading firmware require HTTP Basic Auth when a portal password is set. The password can now also be set in the portal (stored in NVS as `portal_pass`), no provisioning needed; the portal shows a hint while none is set. New endpoint `/api/auth` triggers the browser login before a protected action.
* **TLS Hint:** The mail log shows a hint to update `google_roots.h` via firmware update when certificate verification fails.
* **Outdoor Temperature and Heating Degree Hours:** The gateway fetches the outdoor temperature from Open-Meteo (free, no API key, CC BY 4.0) every 15 minutes in a separate FreeRTOS task, so LoRa reception is never blocked. Plain HTTP by choice (public data, no extra root certificate to maintain). Location (latitude/longitude) is configured in the portal and validated. The 24 h history now records indoor, humidity and outdoor values; a new daily statistic (mean indoor/outdoor, heating degree hours = indoor minus outdoor over time, coverage) is kept for up to 366 days in NVS, written once per day at local midnight. New endpoint `/api/days`.
* **Portal Redesign:** Three tabs: Overview (mailbox, indoor climate with 24 h charts), History (indoor vs. outdoor, difference, daily values, monthly heating degree hours with table) and System (mail log, test mail, gateway status incl. weather fetch, firmware update, configuration).
* **Timezone:** The gateway now uses CET/CEST, so day boundaries and log timestamps are local time.
* **Climate History:** The web portal now shows 24-hour temperature and humidity charts (SVG, no external libraries) with daily min/max. The gateway samples the BME280 every 5 minutes into a 288-entry ring buffer in RTC memory, which survives software restarts (WiFi loss, config change, watchdog) but not a power loss. New endpoint `/api/history`. Recording requires a valid NTP time.
### Changed
* **RTC Memory Layout:** All data that survives software restarts (24 h climate history, running day sums, battery history) now lives in one `RtcStore` block (`rtc_store.h`) instead of separate `RTC_NOINIT` variables. Previously the linker could place them differently in a new build, so a firmware update silently discarded the history. New blocks are only appended at the end.
* **Temperature Calibration:** Applied a −0.7 °C offset to the gateway BME280 temperature (OLED, portal, history), determined against an external reference sensor.
* **Power Management:** Increased the deep-sleep interval from 1 h to 2 h.
* **Gateway Burst Window:** Raised the wait for follow-up packets from 800 ms to 3 s, so a sender retry after a lost ACK is still acknowledged before the blocking email dispatch starts.
### Fixed
* **Lost Event Packets:** An event packet arriving while the gateway was busy (blocking SMTP dispatch, e.g. a test mail, or a restart) was lost, and the old sender firmware never repeats it, so no email was sent although the portal showed the mail flag. The gateway now stores in NVS whether the current mail/battery flag was already notified. A SYNC reporting a set flag without a prior email triggers the email ("Nachgemeldet"); a cleared flag resets the state. Repeated events of an already notified flag (lost ACK) no longer cause a second email.
* **OLED Status Line:** Shows "Post im Briefkasten" / "Akku laden" instead of "RX Ready" while the respective flag is set.
* **TLS Verification Failure:** SMTP connections failed with mbedtls error -9984 (certificate verification failed) although the clock was set. The single embedded GTS Root R1 was replaced by a bundle of Google roots (GTS Root R1, R3, R4, GlobalSign ECC Root CA R4) in `google_roots.h`, covering both RSA and ECDSA chains. The mbedtls error code and text are now included in the mail log.
* **Multiple Events per Wake Cycle:** Battery and mail alerts arriving in the same burst now each trigger their own email; previously the second event overwrote the first.

## [2.1.1] - 2026-07-08
### Changed
* **Changed:** Changed thresholds for mail detection


## [2.1.0] - 2026-07-08
### Added
* **TLS Security:** Embedded the Google Trust Services GTS Root R1 certificate and switched the SMTP client from `setInsecure()` to `setCACert()`, so the Gmail server certificate is now properly validated instead of trusted blindly.
* **Time Sync:** Added an NTP sync step on the gateway after WiFi connect, required for correct certificate validity checking.

## [2.0.0] - 2026-07-06
### Added
* **Full C++ Port:** Rewrote the entire project from MicroPython to C++ (PlatformIO, Arduino framework) to significantly reduce RAM usage. Three build environments (`sender`, `gateway`, `provision`) replace the previous single-script MicroPython layout.
* **LAN Web Portal:** New gateway web portal served via mDNS at `http://briefkastensensor.local/`, protected by HTTP Basic Auth (`PORTAL_PASS`). Displays live sender status (mail/battery flags, voltage, distance, last contact) and gateway room climate, and provides a JSON status API polled every 5 seconds.
* **Runtime Configuration:** Web portal now allows changing WLAN, SMTP, and recipient settings after initial provisioning, without reflashing. Password fields are write-only (blank = unchanged); the AES key remains provisioning-only for security.
* **Remote Flag Reset:** Added a Class-A-style downlink mechanism. The sender now transmits a `SYNC` packet (flags, battery voltage, distance) on every hourly wake cycle and opens a 2-second RX window; the gateway queues a `CMD RESET FLAGS` command from the portal and delivers it in that window, with the sender confirming via a second SYNC.
* **Provisioning via .env:** Replaced `setup_NVS.py` with a PlatformIO pre-build script (`scripts/load_env.py`) that injects `.env` values as compile-time defines for a one-time provisioning firmware, so credentials never live in a flashed file system.
### Changed
* **Crypto:** Ported the AES-CBC encryption/decryption to C++ using mbedtls, keeping the existing packet format (16-byte random IV + PKCS7-padded ciphertext) and NVS layout (`sys_sec` namespace, same blob keys) for full compatibility with already-provisioned chips.
* **State Persistence:** Replaced `rtc.memory()` string parsing with native `RTC_DATA_ATTR` variables; a power cycle now resets both flags automatically, making a separate reset script unnecessary.
* **Email Dispatch:** Rebuilt the SMTP client with watchdog-safe retry logic (up to five attempts) and deferred dispatch (~800 ms) so a long-running email send cannot block the sender's short LoRa receive window.
* **Reliability:** Added a task watchdog on the gateway main loop, fed both during normal operation and during SMTP transmission.
### Fixed
* **Portal Security:** Ensured stored secrets (WLAN/SMTP passwords) are never echoed back by the config API, and that the AES key cannot be modified via the web interface under any circumstances.

## [1.0.2] - 2026-06-08
### Added
* **Documentation:** Added clear logging and info regarding the automatic hysteresis logic (clarifying that a manual reset of the mail flag is not required).
### Changed
* **Power Management:** Optimized the deep sleep sequence to prevent leakage currents. I2C pins are now set to floating, the LoRa module is explicitly put into sleep mode, and the Vext power rail is disabled before entering deep sleep.
### Fixed
* **I2C Communication:** Enabled internal pull-up resistors (`machine.Pin.PULL_UP`) for SDA (Pin 41) and SCL (Pin 42) during initialization to prevent the VL53L0X sensor from freezing and locking the system state.

## [1.0.1] - 2026-06-06
### Added
* **CryptoEngine:** Implemented AES-CBC encryption with PKCS7 padding and a randomized IV. The AES key is now securely retrieved from Non-Volatile Storage (NVS).
* **State Persistence:** Added mailbox and battery state persistence utilizing the RTC memory to retain data across deep sleep cycles.
### Changed
* **TransmitterNode:** Refactored the main node logic to significantly improve overall power management, battery monitoring, and sensor checks.
* **Battery Monitoring:** ADC control is now specifically toggled during voltage reads to conserve power. Raw ADC values are properly converted to actual physical voltage.
* **Hysteresis Logic:** Introduced battery hysteresis thresholds (low/high) to reduce false state flips. 
* **Power Management:** Increased deep-sleep duration to 1 hour to reduce wakeups and extend battery life.
* **Code Quality:** Renamed and documented distance thresholds, applied structural cleanups, and enhanced logging to strengthen system reliability and message confidentiality.

## [1.0.0] - 2026-03-15
### Added
* **Initial Release:** Initial commit of the project.
* **Documentation:** Created project structure and added the initial README file.
