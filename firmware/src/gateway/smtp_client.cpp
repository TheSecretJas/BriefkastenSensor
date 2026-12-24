// ============================================================
// Datei:   smtp_client.cpp
// Projekt: Briefkastensensor (C++ Portierung von MicroPython)
// Autor:   Jonas Thern
// Hinweis: Kommentare und Formatierung wurden mit Unterstuetzung
//          von kuenstlicher Intelligenz (Claude, Anthropic) erstellt.
// ============================================================

#include "smtp_client.h"
#include "google_roots.h"
#include <WiFiClientSecure.h>
#include <base64.h>
#include "esp_task_wdt.h"
#include <time.h>

// Aktuelle Unix-Zeit, 0 wenn noch keine NTP-Zeit vorliegt
static uint32_t unixNow() {
    time_t now = time(nullptr);
    return now > 1700000000 ? (uint32_t)now : 0;
}

static const uint32_t SMTP_TIMEOUT_MS = 15000;

SmtpClient::SmtpClient(const String& user, const String& password)
    : user_(user), pass_(password) {}

// Liest eine vollstaendige SMTP-Antwort (auch mehrzeilig) und wirft
// bei Statuscodes 4xx oder 5xx einen Fehler ueber den Rueckgabewert
static bool readResponse(WiFiClientSecure& tls, String& last_line) {
    uint32_t start = millis();
    while (true) {
        // Watchdog fuettern, da der Versand laenger als das
        // WDT-Timeout der Hauptschleife dauern kann
        esp_task_wdt_reset();
        if (millis() - start > SMTP_TIMEOUT_MS) {
            last_line = "Timeout beim Lesen";
            return false;
        }
        if (!tls.available()) {
            delay(10);
            continue;
        }
        String line = tls.readStringUntil('\n');
        line.trim();
        if (line.length() == 0) continue;
        last_line = line;
        // Letzte Zeile einer Antwort traegt ein Leerzeichen nach dem Code
        if (line.length() >= 4 && line.charAt(3) == ' ') break;
        start = millis();
    }
    if (last_line.length() >= 3 &&
        (last_line.charAt(0) == '4' || last_line.charAt(0) == '5')) {
        return false;
    }
    return true;
}

// Sendet ein Kommando und wartet auf die Bestaetigung des Servers
static bool sendCommand(WiFiClientSecure& tls, const String& cmd, String& err) {
    tls.print(cmd + "\r\n");
    return readResponse(tls, err);
}

bool SmtpClient::dispatch(const std::vector<String>& targets,
                          const String& subject,
                          const String& body,
                          LogCallback log_cb,
                          const String& source,
                          int max_attempts) {
    auto logEvent = [&](const String& console_text, const String& oled_text) {
        if (log_cb) {
            log_cb(console_text, oled_text);
        } else {
            Serial.println(console_text);
        }
    };

    // Neues Protokoll fuer diesen Versandzyklus anlegen
    log_ = MailLog();
    log_.valid      = true;
    log_.ts         = unixNow();
    log_.subject    = subject;
    log_.source     = source;
    log_.recipients = (uint8_t)targets.size();

    if (targets.empty()) {
        logEvent("Abbruch: Keine gueltigen Empfaenger", "Err No Target");
        MailAttempt a;
        a.ts  = log_.ts;
        a.err = "Keine Empfaenger konfiguriert";
        log_.attempts.push_back(a);
        return false;
    }

    for (int attempt = 1; attempt <= max_attempts; attempt++) {
        logEvent("SMTP Versuch " + String(attempt), "SMTP Try " + String(attempt));

        WiFiClientSecure tls;
        // Server-Zertifikat wird gegen die Google-Roots (GTS R1/R3/R4,
        // GlobalSign ECC R4) geprueft. Voraussetzung: korrekte Systemzeit
        // per NTP, sonst schlaegt die Gueltigkeitspruefung fehl.
        tls.setCACert(GOOGLE_ROOT_CAS);
        tls.setTimeout(SMTP_TIMEOUT_MS / 1000);
        // TLS-Handshake begrenzen (Standard 120 s): haengt die Verbindung
        // bei halb ausgefallenem Internet, wuerde sonst der Watchdog
        // das Gateway neu starten
        tls.setHandshakeTimeout(15);

        MailAttempt rec;
        rec.nr = (uint8_t)attempt;
        rec.ts = unixNow();
        uint32_t attempt_start = millis();

        String err;
        String step;  // aktueller Protokollschritt fuer das Fehlerprotokoll
        bool ok = false;

        do {
            esp_task_wdt_reset();
            step = "Verbindung";
            if (!tls.connect(host_.c_str(), port_)) {
                // Genaue Ursache von mbedtls mitprotokollieren,
                // z. B. Zertifikatspruefung, DNS oder Timeout
                char tls_err[96] = {0};
                int code = tls.lastError(tls_err, sizeof(tls_err));
                err = "TLS-Verbindungsaufbau fehlgeschlagen";
                if (code != 0) {
                    err += " (" + String(code) + ": " + String(tls_err) + ")";
                }
                break;
            }
            step = "Begruessung";
            if (!readResponse(tls, err)) break;
            step = "EHLO";
            if (!sendCommand(tls, "EHLO esp32", err)) break;
            step = "Anmeldung";
            if (!sendCommand(tls, "AUTH LOGIN", err)) break;
            if (!sendCommand(tls, base64::encode(user_), err)) break;
            if (!sendCommand(tls, base64::encode(pass_), err)) break;
            step = "Absender";
            if (!sendCommand(tls, "MAIL FROM:<" + user_ + ">", err)) break;
            step = "Empfaenger";

            bool rcpt_ok = true;
            for (const String& r : targets) {
                if (!sendCommand(tls, "RCPT TO:<" + r + ">", err)) {
                    rcpt_ok = false;
                    break;
                }
            }
            if (!rcpt_ok) break;

            step = "Daten";
            if (!sendCommand(tls, "DATA", err)) break;

            // Empfaengerliste fuer den To-Header zusammenfuegen
            String to_field;
            for (size_t i = 0; i < targets.size(); i++) {
                if (i > 0) to_field += ", ";
                to_field += targets[i];
            }

            String msg;
            msg.reserve(256 + body.length());
            msg += "From: " + user_ + "\r\n";
            msg += "To: " + to_field + "\r\n";
            msg += "Subject: " + subject + "\r\n\r\n";
            msg += "Moin zusammen,\r\n\r\n";
            msg += body + "\r\n";
            msg += "Liebe Gruesse,\r\nJonas\r\n.\r\n";
            step = "Nachricht";
            tls.print(msg);

            if (!readResponse(tls, err)) break;
            sendCommand(tls, "QUIT", err);
            ok = true;
        } while (false);

        tls.stop();

        rec.dur_ms = millis() - attempt_start;
        rec.ok     = ok;
        if (!ok) rec.err = step + ": " + err;
        log_.attempts.push_back(rec);

        if (ok) {
            log_.ok = true;
            logEvent("Versand erfolgreich", "Mail Sent OK");
            return true;
        }

        logEvent("SMTP Fehler: " + rec.err, "SMTP Err " + String(attempt));
        if (attempt < max_attempts) {
            for (int i = 0; i < 10; i++) {
                esp_task_wdt_reset();
                delay(500);
            }
        }
    }

    logEvent("Kritischer Fehler: SMTP Versand fehlgeschlagen", "Mail Failed");
    return false;
}
