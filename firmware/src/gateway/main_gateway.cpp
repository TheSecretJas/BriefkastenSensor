// ============================================================
// Datei:   main_gateway.cpp
// Projekt: Briefkastensensor (C++ Portierung von MicroPython)
// Autor:   Jonas Thern
// Hinweis: Kommentare und Formatierung wurden mit Unterstuetzung
//          von kuenstlicher Intelligenz (Claude, Anthropic) erstellt.
// ============================================================
// Gateway (Heltec WiFi LoRa 32 V3, ESP32-S3). Empfaengt verschluesselte
// LoRa-Statusmeldungen des Briefkastensensors, entschluesselt sie und
// versendet E-Mail-Benachrichtigungen. Das OLED zeigt Raumklima
// (BME280) und Systemstatus an. Ein Watchdog ueberwacht die Hauptschleife.
//
// Funksicherheit: Pakete sind mit AES-128-GCM verschluesselt und
// authentisiert (aes_crypto.h). Pakete des Senders muessen einen
// steigenden Zaehler tragen (LinkGuard, Wiederholschutz). Kommandos an
// den Sender enthalten den Zaehler des SYNC, auf das sie antworten
// ("CMD #ZAEHLER ..."). Das Altformat (AES-CBC) eines alten Senders wird
// nur bis zum ersten gesicherten Paket angenommen und dann gesperrt.
// Antworten gehen stets im Format des empfangenen Pakets zurueck.
//
// Handshake: Ereignismeldungen des Senders tragen eine Nonce im Format
// "STATUS ... #NONCE" und werden unmittelbar mit "ACK #NONCE" quittiert.
// Trifft dieselbe Nonce erneut ein (Quittung ging verloren), wird nur
// die Quittung wiederholt, das Ereignis aber nicht doppelt verarbeitet.
// Meldungen ohne Nonce (Altformat) werden weiterhin akzeptiert.
//
// Zusaetzlich stellt das Gateway ein LAN-Web-Portal unter
// http://briefkastensensor.local/ bereit. Es zeigt den Zustand des
// Sendemoduls (SYNC-Pakete: Flags, Akkuspannung, Distanz), erlaubt
// Konfigurationsaenderungen und kann ein Flag-Reset-Kommando an den
// Sender zustellen.
//
// Benachrichtigungsstatus: Das Gateway merkt sich (im NVS), ob fuer
// den aktuellen Posteinwurf bzw. die aktuelle Akkuwarnung bereits eine
// E-Mail verschickt wurde. Meldet ein SYNC-Paket ein gesetztes Flag,
// zu dem keine E-Mail ging (Ereignispaket verloren, z. B. waehrend
// eines blockierenden Mailversands oder Neustarts, beim alten Sender
// ohne Handshake), wird die E-Mail nachgeholt. Ein geloeschtes Flag im
// SYNC setzt den Status zurueck. Das verhindert zugleich doppelte
// E-Mails, wenn ein Ereignis wegen verlorener Quittung erneut kommt.

#include <Arduino.h>
#include <Wire.h>
#include <SPI.h>
#include <WiFi.h>
#include <RadioLib.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <Adafruit_BME280.h>
#include "esp_task_wdt.h"
#include <time.h>
#include <Preferences.h>

#include "../common/nvs_config.h"
#include "../common/aes_crypto.h"
#include "smtp_client.h"
#include "web_portal.h"
#include "weather_client.h"
#include "link_guard.h"
#include "rtc_store.h"

// ------------------------------------------------------------
// Pinbelegung (identisch zur MicroPython-Version)
// ------------------------------------------------------------
static const int PIN_VEXT      = 36;  // aktiv LOW
static const int PIN_OLED_RST  = 21;
static const int PIN_OLED_SDA  = 17;
static const int PIN_OLED_SCL  = 18;

static const int PIN_EXT_SDA   = 41;  // BME280
static const int PIN_EXT_SCL   = 42;

static const int PIN_LORA_SCK  = 9;
static const int PIN_LORA_MOSI = 10;
static const int PIN_LORA_MISO = 11;
static const int PIN_LORA_CS   = 8;
static const int PIN_LORA_DIO1 = 14;
static const int PIN_LORA_RST  = 12;
static const int PIN_LORA_BUSY = 13;

// Watchdog: groesser als die laengste blockierende Netzwerkoperation
// (TCP-Verbindungsaufbau 15 s plus DNS bei ausgefallenem Internet)
static const uint32_t WDT_TIMEOUT_S = 30;

// WLAN-Neuverbindung: Versuch alle 30 s, nach 30 min ohne WLAN
// Neustart als letzte Massnahme (Warteschlange und Verlaeufe bleiben)
static const uint32_t WIFI_RETRY_MS  = 30UL * 1000UL;
static const uint32_t WIFI_REBOOT_MS = 30UL * 60UL * 1000UL;

// Abstand der Versandwiederholung nach einem Fehlschlag
static const uint32_t MAIL_RETRY_MS  = 10UL * 60UL * 1000UL;
static const uint32_t ALERT_HOLD_S  = 60;   // Anzeigedauer des Postalarms

// Temperaturkorrektur des BME280, ermittelt durch Vergleich mit einem
// externen Referenzsensor (Messwert lag 0.7 C zu hoch, vermutlich
// Eigenerwaermung durch die Gateway-Elektronik). Wirkt auf OLED,
// Portal und Klimaverlauf.
static const float TEMP_OFFSET_C = -0.7f;
// Wartezeit auf Folgepakete eines Bursts. Muss laenger sein als das
// Quittungsfenster des Senders (ACK_WAIT_MS = 2000 ms) plus Sendedauer
// eines Pakets, damit eine Wiederholung nach verlorener Quittung noch
// vor dem blockierenden E-Mail-Versand verarbeitet und quittiert wird.
static const uint32_t BURST_WAIT_MS = 3000;

// ------------------------------------------------------------
// Globale Objekte und Zustaende
// ------------------------------------------------------------
SPIClass         spi_lora(HSPI);
SX1262           radio = new Module(PIN_LORA_CS, PIN_LORA_DIO1, PIN_LORA_RST,
                                    PIN_LORA_BUSY, spi_lora);
Adafruit_SSD1306 display(128, 64, &Wire, PIN_OLED_RST);
Adafruit_BME280  bme;
AesCrypto        crypto;
NvsConfig        cfg;
WebPortal        portal;
WeatherClient    weather;
LinkGuard        link_guard;

// Format des zuletzt empfangenen Pakets, Antworten gehen im selben Format
bool     rx_legacy    = false;
uint32_t rx_counter   = 0;   // Zaehler des zuletzt angenommenen Pakets
uint32_t tx_counter   = 0;   // Zaehler fuer Gateway-Pakete (nur Nonce-Eindeutigkeit)

SmtpClient*         mailer = nullptr;
std::vector<String> recipients;

String   sys_status   = "RX Ready";
uint32_t status_until = 0;
bool     alert_active = false;
uint32_t alert_time   = 0;
bool     bme_ok       = false;

// Nonce des zuletzt verarbeiteten Ereignisses fuer die Duplikaterkennung
uint32_t last_evt_nonce = 0;

// Benachrichtigungsstatus (siehe Dateikopf), im NVS gesichert
bool mail_notified = false;
bool batt_notified = false;
// Im laufenden Burst eingetroffene Ereignisse. Ein SYNC mit
// geloeschtem Flag im selben Burst bedeutet beim neuen Sender nur,
// dass die Quittung nicht ankam, und setzt den Status nicht zurueck.
bool burst_mail_evt = false;
bool burst_batt_evt = false;

// WLAN-Ueberwachung: Zugangsdaten fuer die Neuverbindung, Zustand
String   wifi_ssid;
String   wifi_pass;
bool     wifi_up         = false;
uint32_t wifi_down_since = 0;  // millis() beim Verbindungsverlust
uint32_t wifi_last_try   = 0;  // millis() des letzten Neuverbindungsversuchs
uint16_t wifi_outages    = 0;  // Ausfaelle seit Neustart (Portal-Diagnose)

// Warteschlange der E-Mails im RTC-RAM (rtc_store.h). Der Versand
// laeuft erst nach einem Paket-Burst, damit Quittung und Kommandos die
// Empfangsfenster des Senders nicht verpassen, und wird bei WLAN- oder
// Internetausfall spaeter wiederholt. Ein Neustart verliert nichts.
static const uint8_t  MAIL_POST = 1;
static const uint8_t  MAIL_BATT = 2;
static const uint8_t  MAIL_LATE = 0x80;  // nachgemeldet per SYNC
static const uint32_t MAILQ_MAGIC = 0x4D51A001;
static RtcMailQueue&  mail_queue  = rtc_store.mails;
uint32_t mail_retry_at = 0;  // millis() des naechsten Versuchs, 0 = sofort
uint8_t  mail_failures = 0;

// RX-Flag wird in der Interruptroutine gesetzt
volatile bool msg_flag = false;

// ------------------------------------------------------------
// Interruptroutine, ausgeloest durch DIO1 bei empfangenem Paket
// ------------------------------------------------------------
void IRAM_ATTR onLoraReceive() {
    msg_flag = true;
}

// ------------------------------------------------------------
// Kalibrierte Temperatur des BME280
// ------------------------------------------------------------
static float readTemperatureCalibrated() {
    return bme.readTemperature() + TEMP_OFFSET_C;
}

// ------------------------------------------------------------
// OLED-Anzeige: Raumklima und Statuszeile
// ------------------------------------------------------------
static void updateScreen() {
    display.clearDisplay();
    display.setTextSize(1);
    display.setTextColor(SSD1306_WHITE);

    display.setCursor(0, 0);
    if (alert_active) {
        display.print("NEW MAIL ARRIVED");
    } else {
        display.print("ROOM CLIMATE");
    }

    if (bme_ok) {
        float temp_c = readTemperatureCalibrated();
        float hum_p  = bme.readHumidity();
        display.setCursor(0, 20);
        display.print("Temp ");
        display.print(temp_c, 1);
        display.print(" C");
        display.setCursor(0, 35);
        display.print("Hum  ");
        display.print(hum_p, 1);
        display.print(" %");
    } else {
        display.setCursor(0, 20);
        display.print("BME280 Fehler");
    }

    display.setCursor(0, 55);
    display.print(sys_status);
    display.display();
}

// ------------------------------------------------------------
// Logausgabe auf Konsole und OLED-Statuszeile
// ------------------------------------------------------------
static void logUi(const String& console_text, const String& oled_text = "",
                  uint32_t duration_s = 2) {
    Serial.println(console_text);
    sys_status = oled_text.length() ? oled_text : console_text.substring(0, 16);
    status_until = millis() / 1000 + duration_s;
    updateScreen();
}

// ------------------------------------------------------------
// Ruhetext der OLED-Statuszeile: zeigt liegende Post und Akkuwarnung
// statt "RX Ready" (max. 21 Zeichen)
// ------------------------------------------------------------
static String idleStatus() {
    if (!wifi_up) return mail_notified ? "Post da, kein WLAN" : "Kein WLAN";
    if (mail_notified && batt_notified) return "Post da, Akku laden";
    if (mail_notified) return "Post im Briefkasten";
    if (batt_notified) return "Akku laden";
    return "RX Ready";
}

// ------------------------------------------------------------
// Benachrichtigungsstatus laden und speichern (nur bei Aenderung)
// ------------------------------------------------------------
static void loadNotifyState() {
    Preferences p;
    if (p.begin("gw_state", true)) {
        mail_notified = p.getBool("mail", false);
        batt_notified = p.getBool("batt", false);
        p.end();
    }
}

static void saveNotifyState() {
    Preferences p;
    if (p.begin("gw_state", false)) {
        p.putBool("mail", mail_notified);
        p.putBool("batt", batt_notified);
        p.end();
    }
}

static void setMailNotified(bool v) {
    if (mail_notified == v) return;
    mail_notified = v;
    saveNotifyState();
    updateScreen();
}

static void setBattNotified(bool v) {
    if (batt_notified == v) return;
    batt_notified = v;
    saveNotifyState();
    updateScreen();
}

// ------------------------------------------------------------
// E-Mail-Warteschlange
// ------------------------------------------------------------
static void initMailQueue() {
    if (mail_queue.magic != MAILQ_MAGIC || mail_queue.count > RTC_MAIL_QUEUE_LEN) {
        memset(&mail_queue, 0, sizeof(mail_queue));
        mail_queue.magic = MAILQ_MAGIC;
    } else if (mail_queue.count > 0) {
        Serial.print("E-Mail-Warteschlange: ");
        Serial.print(mail_queue.count);
        Serial.println(" offene Meldung(en) aus dem RTC-RAM uebernommen");
    }
}

static void enqueueMail(uint8_t kind) {
    if (mail_queue.count >= RTC_MAIL_QUEUE_LEN) {
        Serial.println("Fehler: E-Mail-Warteschlange voll, Meldung verworfen");
        return;
    }
    mail_queue.kind[mail_queue.count++] = kind;
}

static void removeMailAt(uint8_t idx) {
    for (uint8_t i = idx; i + 1 < mail_queue.count; i++) {
        mail_queue.kind[i] = mail_queue.kind[i + 1];
    }
    mail_queue.count--;
}

// Ueberholte Meldungen entfernen (z. B. Kasten inzwischen geleert)
static void dropMails(uint8_t base) {
    for (uint8_t i = mail_queue.count; i > 0; i--) {
        if ((mail_queue.kind[i - 1] & 0x7F) == base) {
            removeMailAt(i - 1);
            Serial.println("Unversendete Meldung ist ueberholt und wurde verworfen");
        }
    }
}

static void mailText(uint8_t kind, String& subject, String& body) {
    if ((kind & 0x7F) == MAIL_BATT) {
        subject = "Akku kritisch";
        body = "Die Akkuspannung am Sendemodul ist unter die kritische Schwelle gefallen. Bitte aufladen!";
    } else {
        subject = "Posteinwurf";
        body = "Die Sensorik meldet einen Einwurf, neue Post liegt zur Abholung bereit.";
    }
    if (kind & MAIL_LATE) body += " (Nachgemeldet: das Ereignispaket kam nicht an.)";
}

static void queueMailAlert(bool late) {
    alert_active = true;
    alert_time = millis() / 1000;
    enqueueMail(MAIL_POST | (late ? MAIL_LATE : 0));
    setMailNotified(true);
}

static void queueBattAlert(bool late) {
    enqueueMail(MAIL_BATT | (late ? MAIL_LATE : 0));
    setBattNotified(true);
}

// ------------------------------------------------------------
// WLAN-Verbindung mit Wiederholversuchen aufbauen
// ------------------------------------------------------------
static void initWlan() {
    wifi_ssid = cfg.readString("wifi_ssid");
    wifi_pass = cfg.readString("wifi_pass");
    const String& ssid = wifi_ssid;
    const String& pwd  = wifi_pass;
    wifi_down_since = millis();
    wifi_last_try   = millis();
    if (ssid.length() == 0) {
        Serial.println("Fehler: WLAN Zugangsdaten fehlen");
        return;
    }
    // Zugangsdaten nicht zusaetzlich im WLAN-Treiber-NVS ablegen
    WiFi.persistent(false);

    for (int attempt = 1; attempt <= 3; attempt++) {
        Serial.print("WLAN Verbindungsversuch ");
        Serial.println(attempt);
        WiFi.disconnect(true);
        delay(500);
        WiFi.mode(WIFI_STA);
        // Modem-Sleep deaktivieren, damit das Portal fluessig reagiert
        WiFi.setSleep(false);
        WiFi.begin(ssid.c_str(), pwd.c_str());

        int timeout = 40;  // 40 x 500 ms = 20 Sekunden
        while (WiFi.status() != WL_CONNECTED && timeout > 0) {
            delay(500);
            timeout--;
        }
        if (WiFi.status() == WL_CONNECTED) {
            Serial.println("WLAN erfolgreich verbunden");
            wifi_up = true;
            return;
        }
        Serial.println("Verbindung fehlgeschlagen, neuer Versuch");
    }
    // Kein Abbruch: LoRa-Empfang laeuft weiter, superviseWifi() versucht
    // es im Betrieb alle 30 s erneut (z. B. Router startet noch)
    Serial.println("Fehler: WLAN nicht erreichbar, weitere Versuche im Betrieb");
    wifi_down_since = millis();
    wifi_last_try   = millis();
}

// ------------------------------------------------------------
// WLAN im Betrieb ueberwachen. Der Arduino-Core verbindet sich nur
// bei einigen Trennungsgruenden selbst neu; meldet sich der Router
// z. B. beim Neustart ordentlich ab, bleibt das Gateway sonst dauerhaft
// getrennt. Daher hier aktiv und ohne Blockieren neu verbinden.
// ------------------------------------------------------------
static void syncClockAsync();

static void superviseWifi() {
    uint32_t now = millis();
    if (WiFi.status() == WL_CONNECTED) {
        if (!wifi_up) {
            wifi_up = true;
            if (wifi_outages > 0) {
                portal.setWifiStats(wifi_outages, (now - wifi_down_since) / 1000UL);
            }
            logUi(String("WLAN wieder verbunden, IP ") + WiFi.localIP().toString(), "WLAN OK", 5);
            portal.onNetworkRestored();
            syncClockAsync();
            mail_retry_at = 0;  // offene E-Mails sofort versuchen
        }
        return;
    }
    if (wifi_up) {
        wifi_up = false;
        wifi_outages++;
        wifi_down_since = now;
        wifi_last_try   = now;
        logUi("WLAN getrennt, versuche Neuverbindung", "WLAN lost", 5);
    }
    if (wifi_ssid.length() == 0) return;
    if (now - wifi_last_try >= WIFI_RETRY_MS) {
        wifi_last_try = now;
        Serial.println("WLAN Neuverbindungsversuch");
        WiFi.disconnect();
        delay(100);
        WiFi.begin(wifi_ssid.c_str(), wifi_pass.c_str());
    }
    if (now - wifi_down_since >= WIFI_REBOOT_MS) {
        logUi("WLAN seit 30 min nicht erreichbar, Neustart", "WLAN Reboot");
        delay(500);
        ESP.restart();
    }
}

// ------------------------------------------------------------
// Systemzeit per NTP synchronisieren. Zwingend erforderlich fuer
// die TLS-Zertifikatspruefung des SMTP-Clients: ohne gueltige
// Systemzeit schlaegt die Gueltigkeitspruefung des Zertifikats fehl.
// ------------------------------------------------------------
// SNTP (neu) starten, ohne zu warten. SNTP synchronisiert danach
// selbststaendig im Hintergrund, auch wenn das Netz erst spaeter kommt.
static void syncClockAsync() {
    // Zeitzone Mitteleuropa mit Sommerzeit: Tagesgrenzen der
    // Klimastatistik und Zeitangaben im Log in Ortszeit
    configTzTime("CET-1CEST,M3.5.0,M10.5.0/3", "pool.ntp.org", "time.nist.gov");
}

static void syncClock() {
    syncClockAsync();
    if (WiFi.status() != WL_CONNECTED) return;

    Serial.println("Starte NTP Zeitsynchronisation");

    // Bis zu 15 Sekunden auf eine plausible Zeit warten
    time_t now = 0;
    for (int i = 0; i < 30; i++) {
        now = time(nullptr);
        if (now > 1700000000) {  // Plausibilitaet: nach Nov 2023
            Serial.print("Systemzeit gesetzt: ");
            Serial.println(ctime(&now));
            return;
        }
        delay(500);
    }
    Serial.println("Warnung: NTP fehlgeschlagen, E-Mail-Versand wird scheitern");
}


// ------------------------------------------------------------
// Verschluesselten Downlink an den Sender uebertragen.
// Wird nur aufgerufen, wenn der Sender gerade ein Empfangsfenster
// geoeffnet hat (nach Ereignis- oder SYNC-Paket).
// ------------------------------------------------------------
static void transmitDownlink(const char* text, const char* oled_label) {
    uint8_t packet[128];
    size_t len = rx_legacy
        ? crypto.encrypt(String(text), packet, sizeof(packet))
        : crypto.seal(AesCrypto::DIR_GATEWAY, ++tx_counter, String(text),
                      packet, sizeof(packet));
    if (len == 0) return;

    // Dem Sender kurz Zeit geben, von TX auf RX umzuschalten
    delay(100);
    int state = radio.transmit(packet, len);
    radio.startReceive();

    if (state == RADIOLIB_ERR_NONE) {
        logUi(String("Downlink gesendet: ") + text, oled_label);
    } else {
        Serial.print("Fehler: Downlink-Uebertragung, Code ");
        Serial.println(state);
    }
}

// ------------------------------------------------------------
// Quittung fuer ein Ereignis mit Nonce senden
// ------------------------------------------------------------
static void sendAck(uint32_t nonce) {
    char msg[16];
    snprintf(msg, sizeof(msg), "ACK #%08lX", (unsigned long)nonce);
    transmitDownlink(msg, "ACK Sent");
}

// ------------------------------------------------------------
// Ereigniszeile pruefen: akzeptiert "PREFIX" (Altformat) und
// "PREFIX #NONCE" (Handshake). Nonce 0 bedeutet Altformat.
// ------------------------------------------------------------
static bool matchEvent(const String& decoded, const char* prefix, uint32_t& nonce) {
    nonce = 0;
    if (!decoded.startsWith(prefix)) return false;
    int pos = decoded.indexOf('#', strlen(prefix));
    if (pos >= 0) {
        nonce = strtoul(decoded.c_str() + pos + 1, nullptr, 16);
    }
    return true;
}

// ------------------------------------------------------------
// Einzelnes empfangenes Paket entschluesseln und verarbeiten
// ------------------------------------------------------------
static void handlePacket() {
    uint8_t payload[128];
    size_t len = radio.getPacketLength();
    if (len > sizeof(payload)) len = sizeof(payload);
    int state = radio.readData(payload, len);

    // Empfang unmittelbar wieder aktivieren
    radio.startReceive();

    if (state != RADIOLIB_ERR_NONE || len == 0) {
        Serial.print("Fehler: LoRa Empfang, Code ");
        Serial.println(state);
        return;
    }

    // Gesichertes Format pruefen, Altformat nur waehrend des Uebergangs
    String decoded;
    uint8_t dir = 0;
    uint32_t ctr = 0;
    if (crypto.open(payload, len, dir, ctr, decoded)) {
        if (dir != AesCrypto::DIR_SENDER) {
            Serial.println("Paket mit falscher Richtung verworfen");
            link_guard.countRejected();
            return;
        }
        if (!link_guard.acceptCounter(ctr)) {
            Serial.print("Wiederholtes Paket verworfen (Zaehler ");
            Serial.print(ctr);
            Serial.println(")");
            return;
        }
        rx_legacy  = false;
        rx_counter = ctr;
    } else if (link_guard.legacyAllowed()) {
        decoded = crypto.decrypt(payload, len);
        if (decoded.length() == 0) {
            link_guard.countRejected();
            return;
        }
        link_guard.countLegacy();
        rx_legacy  = true;
        rx_counter = 0;
    } else {
        Serial.println("Paket verworfen: nicht authentisch");
        link_guard.countRejected();
        return;
    }

    uint32_t nonce = 0;

    if (decoded.startsWith("SYNC ")) {
        // Zustandsmeldung des Senders: Portal aktualisieren, keine E-Mail
        // Format: "SYNC mail,batt,volt,dist[,full,empty,low_mv,high_mv]",
        // die Schwellwerte fehlen bei alter Sender-Firmware
        unsigned mail = 0, batt = 0, dist = 0;
        unsigned tf = 0, te = 0, tl = 0, th = 0;
        float volt = 0;
        int n = sscanf(decoded.c_str() + 5, "%u,%u,%f,%u,%u,%u,%u,%u",
                       &mail, &batt, &volt, &dist, &tf, &te, &tl, &th);
        if (n >= 4) {
            SenderThresholds cur;
            bool has_thr = false;
            if (n == 8) {
                char buf[32];
                snprintf(buf, sizeof(buf), "%u,%u,%u,%u", tf, te, tl, th);
                has_thr = cur.parse(buf);
            }
            portal.updateRemote((uint8_t)mail, (uint8_t)batt, volt, (uint16_t)dist,
                                has_thr ? &cur : nullptr);
            Serial.print("Sync empfangen: ");
            Serial.println(decoded);

            // Abgleich mit dem Benachrichtigungsstatus
            if (mail && !mail_notified) {
                logUi("Post laut Sync ohne Meldung, E-Mail wird nachgeholt", "Valid Alert");
                queueMailAlert(true);
            } else if (!mail && mail_notified && !burst_mail_evt) {
                Serial.println("Briefkasten laut Sync leer, Status zurueckgesetzt");
                setMailNotified(false);
                dropMails(MAIL_POST);
            }
            if (batt && !batt_notified) {
                logUi("Akku laut Sync kritisch ohne Meldung, E-Mail wird nachgeholt", "Batt Alert");
                queueBattAlert(true);
            } else if (!batt && batt_notified && !burst_batt_evt) {
                Serial.println("Akku laut Sync in Ordnung, Status zurueckgesetzt");
                setBattNotified(false);
                dropMails(MAIL_BATT);
            }

            // Vorgemerkte Kommandos im Empfangsfenster zustellen, eines
            // pro SYNC. Der Sender bestaetigt jedes mit einem neuen SYNC
            // und lauscht dann erneut, so folgen Reset und Schwellwerte
            // im selben Zyklus aufeinander.
            SenderThresholds want;
            // Gesichertes Format: Challenge = Zaehler dieses SYNC
            char cmd_prefix[16];
            if (rx_legacy) {
                strcpy(cmd_prefix, "CMD ");
            } else {
                snprintf(cmd_prefix, sizeof(cmd_prefix), "CMD #%08lX ", (unsigned long)rx_counter);
            }
            if (portal.resetPending()) {
                String cmd = String(cmd_prefix) + "RESET FLAGS";
                transmitDownlink(cmd.c_str(), "CMD Sent");
                portal.clearResetPending();
            } else if (has_thr && !rx_legacy && portal.thresholdsPending(want)) {
                if (want == cur) {
                    // Bestaetigung: der Sender meldet die neuen Werte
                    portal.clearThresholdsPending();
                    logUi("Schwellwerte vom Sender uebernommen: " + cur.toString(), "Config OK");
                } else {
                    // Erst nach Bestaetigung loeschen, sonst naechster Zyklus erneut
                    String cmd = String(cmd_prefix) + "SET " + want.toString();
                    transmitDownlink(cmd.c_str(), "CMD Sent");
                }
            }
        } else {
            Serial.println("Fehler: Sync-Paket nicht lesbar");
        }

    } else if (matchEvent(decoded, "STATUS NEW MAIL", nonce)) {
        // Empfang sofort quittieren, der Sender wartet nur kurz
        if (nonce != 0) sendAck(nonce);
        burst_mail_evt = true;
        if (nonce != 0 && nonce == last_evt_nonce) {
            Serial.println("Duplikat erkannt, nur Quittung wiederholt");
        } else if (mail_notified) {
            last_evt_nonce = nonce;
            Serial.println("Post bereits gemeldet, keine weitere E-Mail");
        } else {
            last_evt_nonce = nonce;
            logUi("Neuer Postalarm", "Valid Alert");
            queueMailAlert(false);
        }

    } else if (matchEvent(decoded, "STATUS BATTERY LOW", nonce)) {
        if (nonce != 0) sendAck(nonce);
        burst_batt_evt = true;
        if (nonce != 0 && nonce == last_evt_nonce) {
            Serial.println("Duplikat erkannt, nur Quittung wiederholt");
        } else if (batt_notified) {
            last_evt_nonce = nonce;
            Serial.println("Akku bereits gemeldet, keine weitere E-Mail");
        } else {
            last_evt_nonce = nonce;
            logUi("Batteriewarnung", "Batt Alert");
            queueBattAlert(false);
        }

    } else {
        Serial.println("Unbekannte Nachricht empfangen");
    }
}

void setup() {
    Serial.begin(115200);
    delay(100);

    // Konfiguration aus dem NVS laden
    if (!cfg.begin()) {
        Serial.println("Fehler: NVS Konfiguration fehlt, Neustart in 10 s");
        delay(10000);
        ESP.restart();
    }
    loadNotifyState();
    initMailQueue();
    link_guard.begin();
    tx_counter = esp_random();
    uint8_t key[AesCrypto::KEY_LEN];
    if (cfg.readBlob("aes_main", key, sizeof(key)) != AesCrypto::KEY_LEN) {
        Serial.println("Fehler: AES Schluessel ungueltig, Neustart in 10 s");
        delay(10000);
        ESP.restart();
    }
    crypto.setKey(key);

    String smtp_user = cfg.readString("smtp_user");
    String smtp_pass = cfg.readString("smtp_pass");
    mailer = new SmtpClient(smtp_user, smtp_pass);

    recipients = NvsConfig::splitList(cfg.readString("recipients"));
    if (recipients.empty()) {
        Serial.println("Warnung: Keine Empfaenger im NVS gefunden");
    }

    // WLAN frueh aufbauen (Phase 1 der MicroPython-Version)
    initWlan();

    // Systemzeit fuer die TLS-Zertifikatspruefung setzen
    syncClock();

    // Web-Portal und mDNS starten
    portal.begin(&cfg, cfg.readString("portal_pass"));
    portal.attachStatusText(&sys_status);
    portal.attachMailer(mailer);
    portal.attachWeather(&weather);
    portal.attachLinkGuard(&link_guard);

    // Aussentemperatur per Open-Meteo, Standort aus der Konfiguration
    weather.begin(cfg.readString("geo_lat"), cfg.readString("geo_lon"));
    portal.setClimateProvider([](float& temp, float& hum) -> bool {
        if (!bme_ok) return false;
        temp = readTemperatureCalibrated();
        hum  = bme.readHumidity();
        return true;
    });

    // Peripheriespannung aktivieren
    pinMode(PIN_VEXT, OUTPUT);
    digitalWrite(PIN_VEXT, LOW);
    delay(100);

    // OLED-Reset und Initialisierung
    Wire.begin(PIN_OLED_SDA, PIN_OLED_SCL);
    if (!display.begin(SSD1306_SWITCHCAPVCC, 0x3C)) {
        Serial.println("Fehler: OLED nicht erreichbar");
    }

    // BME280 auf dem externen I2C-Bus
    Wire1.begin(PIN_EXT_SDA, PIN_EXT_SCL);
    bme_ok = bme.begin(0x77, &Wire1);
    if (!bme_ok) {
        Serial.println("Fehler: BME280 nicht erreichbar");
    }

    // LoRa-Hardware-Reset erzwingen, dann initialisieren
    Serial.println("Erzwinge LoRa Hardware-Reset");
    pinMode(PIN_LORA_RST, OUTPUT);
    digitalWrite(PIN_LORA_RST, LOW);
    delay(50);
    digitalWrite(PIN_LORA_RST, HIGH);
    delay(50);

    spi_lora.begin(PIN_LORA_SCK, PIN_LORA_MISO, PIN_LORA_MOSI, PIN_LORA_CS);
    int state = radio.begin(868.0, 125.0, 9, 8, 0x12, -5, 8, 1.7, false);
    if (state != RADIOLIB_ERR_NONE) {
        Serial.print("Fehler: LoRa Initialisierung, Code ");
        Serial.println(state);
        delay(5000);
        ESP.restart();
    }
    radio.setCurrentLimit(60.0);
    radio.setCRC(true);

    // Nicht blockierender Empfang mit Interrupt auf DIO1
    radio.setDio1Action(onLoraReceive);
    state = radio.startReceive();
    if (state != RADIOLIB_ERR_NONE) {
        Serial.print("Fehler: LoRa RX Start, Code ");
        Serial.println(state);
    }

    updateScreen();

    // Watchdog fuer die Hauptschleife aktivieren
    esp_task_wdt_init(WDT_TIMEOUT_S, true);
    esp_task_wdt_add(NULL);

    logUi("Gateway betriebsbereit", idleStatus());
}

// ------------------------------------------------------------
// Offene E-Mails der Reihe nach versenden. Schlaegt ein Versand fehl
// (WLAN da, aber Internet weg), wird es nach MAIL_RETRY_MS mit weniger
// Versuchen erneut probiert, damit der LoRa-Empfang nicht lange blockiert.
// ------------------------------------------------------------
static void processMailQueue() {
    if (mail_queue.count == 0 || !wifi_up) return;
    if (mail_retry_at != 0 && (int32_t)(millis() - mail_retry_at) < 0) return;

    while (mail_queue.count > 0) {
        esp_task_wdt_reset();
        String subject, body;
        mailText(mail_queue.kind[0], subject, body);
        bool ok = mailer->dispatch(recipients, subject, body,
            [](const String& c, const String& o) { logUi(c, o); },
            mail_failures ? "Wiederholung" : "Ereignis",
            mail_failures ? 2 : 5);
        if (!ok) {
            mail_failures++;
            mail_retry_at = millis() + MAIL_RETRY_MS;
            if (mail_retry_at == 0) mail_retry_at = 1;
            logUi("Versand fehlgeschlagen, neuer Versuch in 10 min", "Mail Retry 10m");
            return;
        }
        removeMailAt(0);
        mail_failures = 0;
        mail_retry_at = 0;
        // Waehrend des Versands eingetroffenes Paket zuerst verarbeiten
        if (msg_flag) return;
    }
    logUi("Sequenz abgeschlossen, zurueck in Bereitschaft", idleStatus());
}

void loop() {
    static uint32_t last_update = 0;
    uint32_t now = millis() / 1000;

    esp_task_wdt_reset();
    superviseWifi();
    portal.handle();

    // Statuszeile nach Ablauf der Anzeigedauer zuruecksetzen
    if (now > status_until && sys_status != idleStatus()) {
        sys_status = idleStatus();
        updateScreen();
    }

    // Anzeige alle 5 Sekunden auffrischen, Alarm nach 60 s loeschen
    if (now - last_update > 5) {
        if (alert_active && (now - alert_time > ALERT_HOLD_S)) {
            alert_active = false;
        }
        updateScreen();
        last_update = now;
    }

    // Empfangene Pakete verarbeiten. Der Sender schickt Ereignis- und
    // SYNC-Pakete als Burst, daher kurz auf Folgepakete warten, damit
    // Quittung und Reset-Kommando vor dem E-Mail-Versand zugestellt
    // werden koennen.
    if (msg_flag) {
        msg_flag = false;
        burst_mail_evt = false;
        burst_batt_evt = false;
        handlePacket();

        uint32_t burst_start = millis();
        while (millis() - burst_start < BURST_WAIT_MS) {
            esp_task_wdt_reset();
            if (msg_flag) {
                msg_flag = false;
                handlePacket();
                burst_start = millis();
            }
            delay(10);
        }
    }

    // Offene E-Mails versenden (nach dem Burst, nur mit WLAN)
    if (!msg_flag) processMailQueue();

    // Testmail aus dem Portal. Nur ausserhalb eines Paket-Bursts, damit
    // Quittungen und Kommandos fuer den Sender Vorrang haben.
    if (portal.testMailPending() && !msg_flag) {
        mailer->dispatch(recipients, "Testmail Briefkastensensor",
            "Dies ist eine Testnachricht aus dem Web-Portal des Gateways. "
            "Der E-Mail-Versand funktioniert.",
            [](const String& c, const String& o) { logUi(c, o); },
            "Test");
        portal.clearTestMail();
        logUi("Testmail abgeschlossen, zurueck in Bereitschaft", idleStatus());
    }

    delay(20);
}
