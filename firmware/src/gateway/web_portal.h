// ============================================================
// Datei:   web_portal.h
// Projekt: Briefkastensensor (C++ Portierung von MicroPython)
// Autor:   Jonas Thern
// Hinweis: Kommentare und Formatierung wurden mit Unterstuetzung
//          von kuenstlicher Intelligenz (Claude, Anthropic) erstellt.
// ============================================================
// LAN-Web-Portal des Gateways, erreichbar unter
// http://briefkastensensor.local/
// Zeigt den Zustand des Sendemoduls (Flags, Akkuspannung, Distanz,
// letzter Kontakt) sowie das Raumklima an, erlaubt das Anpassen der
// Konfiguration nach der initialen .env Provisionierung und stellt
// einen Button zum ferngesteuerten Zuruecksetzen der Sender-Flags
// bereit. Anzeige, Testmail und Flag-Reset sind ohne Anmeldung
// erreichbar; Konfiguration und Firmware-Update erfordern bei gesetztem
// Portal-Passwort (PORTAL_PASS oder im Portal gesetzt) eine Anmeldung.

#ifndef WEB_PORTAL_H
#define WEB_PORTAL_H

#include <Arduino.h>
#include <WebServer.h>
#include <functional>
#include "../common/nvs_config.h"
#include "smtp_client.h"

// Klimaverlauf: ein Messwert alle 5 Minuten, 288 Werte = 24 Stunden.
// Zeitstempel als Unix-Zeit (NTP), Werte als Zehntel (21.4 C -> 214).
static const uint16_t CLIMATE_LOG_LEN        = 288;
static const uint32_t CLIMATE_LOG_INTERVAL_S = 300;

struct ClimateSample {
    uint32_t ts;      // Unix-Zeit in Sekunden
    int16_t  temp10;  // Temperatur in 0.1 C
    uint16_t hum10;   // Luftfeuchte in 0.1 %
};

// Zuletzt bekannter Zustand des Sendemoduls
struct RemoteState {
    bool     valid        = false;
    uint8_t  mail_flag    = 0;
    uint8_t  batt_flag    = 0;
    float    voltage      = 0.0f;
    uint16_t distance     = 0;
    uint32_t last_seen_ms = 0;
};

class WebPortal {
public:
    // Liefert Temperatur und Luftfeuchte, Rueckgabe false wenn Sensor fehlt
    using ClimateProvider = std::function<bool(float& temp, float& hum)>;

    // Startet Webserver und mDNS, password leer = Portal ohne Login
    bool begin(NvsConfig* cfg, const String& password);

    // Muss zyklisch aus der Hauptschleife aufgerufen werden
    void handle();

    // Aktualisiert den angezeigten Zustand des Sendemoduls
    void updateRemote(uint8_t mail, uint8_t batt, float voltage, uint16_t distance);

    // Reset-Kommando: vom Portal gesetzt, vom LoRa-Handler abgeholt
    bool resetPending() const { return reset_pending_; }
    void clearResetPending() { reset_pending_ = false; }

    void setClimateProvider(ClimateProvider p) { climate_ = p; }

    // Zugriff auf das Versandprotokoll des SMTP-Clients
    void attachMailer(const SmtpClient* mailer) { mailer_ = mailer; }

    // Testmail an die Empfaengerliste: vom Portal angefordert, von der
    // Hauptschleife ausgefuehrt, damit der blockierende Versand nicht
    // im HTTP-Handler laeuft.
    bool testMailPending() const { return test_pending_; }
    void clearTestMail() { test_pending_ = false; }

    // Statuszeile des Gateways (gleicher Text wie auf dem OLED)
    void attachStatusText(const String* status) { status_text_ = status; }

private:
    bool requireAuth();
    void handleRoot();
    void handleApiStatus();
    void handleApiReset();
    void handleApiConfig();
    void handleApiHistory();
    void handleApiMailLog();
    void handleApiTestMail();
    void handleOtaUpload();
    void handleOtaFinish();
    void scanFirmwareId(const uint8_t* data, size_t len);
    void sampleClimate();

    WebServer       server_{80};
    NvsConfig*      cfg_ = nullptr;
    String          pass_;
    ClimateProvider climate_;
    const String*   status_text_ = nullptr;
    RemoteState     remote_;
    volatile bool   reset_pending_ = false;
    const SmtpClient* mailer_ = nullptr;
    bool            test_pending_ = false;

    // Zustand eines laufenden Firmware-Uploads
    bool            ota_active_   = false;
    bool            ota_ok_       = false;
    bool            ota_id_found_ = false;
    size_t          ota_bytes_    = 0;
    String          ota_err_;
    uint8_t         ota_tail_[32];
    size_t          ota_tail_len_ = 0;
    uint32_t        restart_at_ms_ = 0;
};

#endif
