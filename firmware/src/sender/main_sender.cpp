// ============================================================
// Datei:   main_sender.cpp
// Projekt: Briefkastensensor (C++ Portierung von MicroPython)
// Autor:   Jonas Thern
// Hinweis: Kommentare und Formatierung wurden mit Unterstuetzung
//          von kuenstlicher Intelligenz (Claude, Anthropic) erstellt.
// ============================================================
// Sendemodul im Briefkasten (Heltec Wireless Stick Lite V3, ESP32-S3).
// Ablauf pro Zyklus: Aufwachen, Akkuspannung und Distanz messen,
// bei Ereignis verschluesselte LoRa-Nachricht senden, Zustaende im
// RTC-RAM sichern und fuer zwei Stunden in den Deep Sleep wechseln.
//
// Funksicherheit: Alle Pakete sind mit AES-128-GCM verschluesselt und
// authentisiert (siehe aes_crypto.h). Jedes gesendete Paket traegt einen
// streng steigenden Zaehler, das Gateway verwirft Pakete mit bereits
// gesehenem Zaehler (Wiederholschutz). Der Zaehler laeuft im RTC-RAM und
// wird im NVS blockweise vorausreserviert, sodass er auch nach einem
// Stromausfall nie zurueckspringt. Kommandos des Gateways muessen den
// Zaehler des zuletzt gesendeten SYNC enthalten ("CMD #ZAEHLER ..."),
// ein mitgeschnittenes Kommando ist damit im naechsten Zyklus wertlos.
//
// Handshake: Ereignismeldungen (STATUS ...) tragen eine Ereignis-ID
// (Zaehler des ersten Sendeversuchs) und werden vom Gateway mit
// "ACK #ID" quittiert. Bleibt die
// Quittung aus, wird bis zu ACK_RETRIES mal wiederholt. Erst nach
// erfolgreicher Quittung wird das zugehoerige Flag im RTC-RAM gesetzt,
// andernfalls wiederholt der naechste Weckzyklus die Meldung. SYNC-
// Pakete bleiben bewusst unquittiert, da sie jeden Zyklus erneuert werden.
//
// Fernkonfiguration: Distanz- und Akkuschwellen liegen im NVS und
// koennen vom Gateway per "CMD #ZAEHLER SET full,empty,low_mv,high_mv" im
// Empfangsfenster nach dem SYNC geaendert werden. Der Sender meldet
// seine aktuellen Werte in jedem SYNC (Felder 5 bis 8), damit das
// Gateway die Uebernahme erkennt. Nach einem Kommando sendet der
// Sender erneut ein SYNC und lauscht nochmals, so passen Flag-Reset
// und neue Schwellen in denselben Zyklus.

#include <Arduino.h>
#include <Wire.h>
#include <SPI.h>
#include <RadioLib.h>
#include <VL53L0X.h>
#include "esp_sleep.h"
#include <Preferences.h>

#include "../common/nvs_config.h"
#include "../common/aes_crypto.h"
#include "../common/thresholds.h"

// ------------------------------------------------------------
// Pinbelegung (identisch zur MicroPython-Version)
// ------------------------------------------------------------
static const int PIN_VEXT      = 36;  // Spannungsversorgung Peripherie, aktiv LOW
static const int PIN_ADC_CTRL  = 37;  // Spannungsteiler-Steuerung, aktiv LOW
static const int PIN_ADC_BATT  = 1;   // Akkuspannung ueber Spannungsteiler

static const int PIN_I2C_SDA   = 41;
static const int PIN_I2C_SCL   = 42;

static const int PIN_LORA_SCK  = 9;
static const int PIN_LORA_MOSI = 10;
static const int PIN_LORA_MISO = 11;
static const int PIN_LORA_CS   = 8;
static const int PIN_LORA_DIO1 = 14;
static const int PIN_LORA_RST  = 12;
static const int PIN_LORA_BUSY = 13;

// ------------------------------------------------------------
// Zeiten. Die Schwellwerte (Standard 58/60 mm, 3.45/3.60 V) stehen
// in thresholds.h und sind per Funk aenderbar.
// ------------------------------------------------------------
static const uint64_t SLEEP_US          = 7200ULL * 1000000ULL; // 2 Stunden
static const uint32_t RX_WINDOW_MS      = 2000; // Empfangsfenster nach SYNC

// Handshake-Parameter fuer Ereignismeldungen
static const uint32_t ACK_WAIT_MS = 2000;  // Wartezeit auf Quittung je Versuch
static const int      ACK_RETRIES = 3;     // Sendeversuche je Ereignis
static const int      MAX_COMMANDS = 3;    // Kommandos je Weckzyklus

// Aktuelle Schwellwerte, beim Start aus dem NVS geladen
static SenderThresholds thr;

// Zustaende ueberleben den Deep Sleep im RTC-RAM.
// Ersetzt rtc.memory() aus MicroPython, ein Power-Cycle setzt beide
// Flags automatisch auf null (ersetzt resett_flags.py).
RTC_DATA_ATTR uint8_t mail_state = 0;
RTC_DATA_ATTR uint8_t batt_state = 0;

// Paketzaehler: laeuft im RTC-RAM durch den Deep Sleep. Nach einem
// Kaltstart (Magic fehlt) wird beim reservierten Grenzwert aus dem NVS
// fortgesetzt. Invariante: jeder je benutzte Zaehler < NVS-Grenzwert.
static const uint32_t CTR_MAGIC   = 0xC0DE0002;
static const uint32_t CTR_RESERVE = 256;  // ca. 25 Zyklen pro NVS-Schreibvorgang
RTC_DATA_ATTR uint32_t ctr_magic = 0;
RTC_DATA_ATTR uint32_t ctr_value = 0;
RTC_DATA_ATTR uint32_t ctr_limit = 0;

// Zaehler des zuletzt gesendeten SYNC, Kommandos muessen ihn enthalten
static uint32_t last_sync_ctr = 0;

// LoRa-Funkmodul an eigenem SPI-Bus
SPIClass  spi_lora(HSPI);
SX1262    radio = new Module(PIN_LORA_CS, PIN_LORA_DIO1, PIN_LORA_RST,
                             PIN_LORA_BUSY, spi_lora);

VL53L0X   tof_sensor;
AesCrypto crypto;

// RX-Flag fuer Empfangsfenster (Quittungen und Kommandos)
volatile bool rx_flag = false;

void IRAM_ATTR onLoraReceive() {
    rx_flag = true;
}

// ------------------------------------------------------------
// Schwellwerte aus dem NVS laden bzw. dort sichern (Namespace
// "snd_thr"). Fehlen sie oder sind sie ungueltig, gelten die Standards.
// ------------------------------------------------------------
static void loadThresholds() {
    Preferences p;
    if (p.begin("snd_thr", true)) {
        String raw = p.getString("thr", "");
        p.end();
        if (raw.length() > 0 && !thr.parse(raw.c_str())) {
            Serial.println("Warnung: gespeicherte Schwellwerte ungueltig, nutze Standard");
        }
    }
    Serial.print("Schwellwerte: ");
    Serial.println(thr.toString());
}

static bool saveThresholds() {
    Preferences p;
    if (!p.begin("snd_thr", false)) return false;
    bool ok = p.putString("thr", thr.toString()) > 0;
    p.end();
    return ok;
}

// ------------------------------------------------------------
// Naechsten Paketzaehler liefern, bei Bedarf neuen Block im NVS
// reservieren (vor der Verwendung, damit ein Stromausfall direkt danach
// keinen Zaehler doppelt vergibt).
// Rueckgabe 0: Reservierung fehlgeschlagen, nicht senden.
// ------------------------------------------------------------
static uint32_t nextCounter() {
    if (ctr_magic != CTR_MAGIC) {
        Preferences p;
        uint32_t stored = 0;
        if (p.begin("snd_ctr", true)) {
            stored = p.getUInt("limit", 0);
            p.end();
        }
        ctr_value = stored;
        ctr_limit = stored;
        ctr_magic = CTR_MAGIC;
        Serial.print("Paketzaehler nach Kaltstart: ");
        Serial.println(ctr_value);
    }
    uint32_t next = ctr_value + 1;
    if (next >= ctr_limit) {
        uint32_t new_limit = next + CTR_RESERVE;
        Preferences p;
        bool ok = p.begin("snd_ctr", false);
        if (ok) {
            ok = p.putUInt("limit", new_limit) == sizeof(uint32_t);
            p.end();
        }
        if (!ok) {
            Serial.println("Fehler: Zaehlerreservierung im NVS fehlgeschlagen");
            return 0;
        }
        ctr_limit = new_limit;
    }
    ctr_value = next;
    return next;
}

// ------------------------------------------------------------
// Akkuspannung messen: Spannungsteiler aktivieren, wandeln,
// wieder deaktivieren um Ruhestrom zu vermeiden
// ------------------------------------------------------------
static float readBatteryVoltage() {
    digitalWrite(PIN_ADC_CTRL, LOW);
    delay(50);
    int raw = analogRead(PIN_ADC_BATT);
    digitalWrite(PIN_ADC_CTRL, HIGH);
    // 12 Bit Aufloesung, 11 dB Daempfung, Hardware-Teilerfaktor 4.9
    return (raw / 4095.0f) * 3.3f * 4.9f;
}

// ------------------------------------------------------------
// Verschluesselte Statusnachricht senden
// ------------------------------------------------------------
static void sendSealed(uint32_t counter, const char* text) {
    uint8_t packet[128];
    size_t len = crypto.seal(AesCrypto::DIR_SENDER, counter, String(text),
                             packet, sizeof(packet));
    if (len == 0) return;

    int state = radio.transmit(packet, len);
    if (state == RADIOLIB_ERR_NONE) {
        Serial.println("Uebertragung erfolgreich");
    } else {
        Serial.print("Fehler: LoRa Uebertragung, Code ");
        Serial.println(state);
    }
}

// ------------------------------------------------------------
// Empfangsfenster: wartet bis zu timeout_ms auf das erste gueltig
// entschluesselbare Paket. Rueckgabe: true wenn eines empfangen wurde.
// ------------------------------------------------------------
static bool receiveDecrypted(uint32_t timeout_ms, String& decoded) {
    decoded = "";
    rx_flag = false;
    radio.setDio1Action(onLoraReceive);
    if (radio.startReceive() != RADIOLIB_ERR_NONE) {
        radio.clearDio1Action();
        return false;
    }

    uint32_t start = millis();
    bool got_packet = false;
    while (millis() - start < timeout_ms) {
        if (rx_flag) {
            rx_flag = false;
            uint8_t payload[128];
            size_t len = radio.getPacketLength();
            if (len > sizeof(payload)) len = sizeof(payload);
            uint8_t dir = 0;
            uint32_t ctr = 0;
            // Nur authentische Pakete des Gateways annehmen
            if (radio.readData(payload, len) == RADIOLIB_ERR_NONE && len > 0 &&
                crypto.open(payload, len, dir, ctr, decoded) &&
                dir == AesCrypto::DIR_GATEWAY) {
                got_packet = true;
                break;
            }
            decoded = "";
            // Unlesbares Paket verwerfen und weiter lauschen
            radio.startReceive();
        }
        delay(5);
    }

    radio.clearDio1Action();
    radio.standby();
    return got_packet;
}

// ------------------------------------------------------------
// Ereignismeldung mit Handshake senden: Nachricht traegt eine
// Ereignis-ID (Zaehler des ersten Versuchs, damit eindeutig), das
// Gateway antwortet mit "ACK #ID". Jeder Versuch ist ein eigenes Paket
// mit neuem Zaehler, die ID bleibt fuer die Duplikaterkennung gleich.
// Rueckgabe: true wenn das Gateway den Empfang quittiert hat.
// ------------------------------------------------------------
static bool sendWithAck(const char* event_text) {
    uint32_t event_id = 0;
    char msg[48];
    char expected[16];

    for (int attempt = 1; attempt <= ACK_RETRIES; attempt++) {
        uint32_t ctr = nextCounter();
        if (ctr == 0) return false;
        if (event_id == 0) {
            event_id = ctr;
            snprintf(msg, sizeof(msg), "%s #%08lX", event_text, (unsigned long)event_id);
            snprintf(expected, sizeof(expected), "ACK #%08lX", (unsigned long)event_id);
        }
        Serial.print("Sende Ereignis (Versuch ");
        Serial.print(attempt);
        Serial.print("): ");
        Serial.println(msg);
        sendSealed(ctr, msg);

        String reply;
        if (receiveDecrypted(ACK_WAIT_MS, reply) && reply == String(expected)) {
            Serial.println("Quittung vom Gateway empfangen");
            return true;
        }
        Serial.println("Keine Quittung erhalten");
    }
    Serial.println("Fehler: Ereignis blieb unbestaetigt, Wiederholung im naechsten Zyklus");
    return false;
}

// ------------------------------------------------------------
// SYNC-Paket: macht dem Gateway die Flags, die Akkuspannung und
// die Distanz bekannt (loest dort keine E-Mail aus)
// ------------------------------------------------------------
static void sendSync(float voltage, uint16_t distance) {
    // Felder 1 bis 4 wie bisher (alte Gateways lesen nur diese),
    // danach die aktuellen Schwellwerte
    char msg[64];
    snprintf(msg, sizeof(msg), "SYNC %u,%u,%.2f,%u,%s",
             (unsigned)mail_state, (unsigned)batt_state, voltage, (unsigned)distance,
             thr.toString().c_str());
    uint32_t ctr = nextCounter();
    if (ctr == 0) return;
    last_sync_ctr = ctr;
    Serial.print("Sende Sync: ");
    Serial.println(msg);
    sendSealed(ctr, msg);
}

// ------------------------------------------------------------
// Empfangsfenster nach dem SYNC: das Gateway kann jetzt ein
// vorgemerktes Kommando zustellen (Class-A-artiger Downlink).
// Rueckgabe: true wenn ein Kommando ausgefuehrt wurde.
// ------------------------------------------------------------
static bool listenForCommand() {
    String decoded;
    if (last_sync_ctr == 0 || !receiveDecrypted(RX_WINDOW_MS, decoded)) {
        return false;
    }

    // Kommandos gelten nur fuer das gerade gesendete SYNC
    char prefix[16];
    snprintf(prefix, sizeof(prefix), "CMD #%08lX ", (unsigned long)last_sync_ctr);
    if (!decoded.startsWith(prefix)) {
        Serial.println("Kommando ohne gueltige Challenge verworfen");
        return false;
    }
    decoded = String("CMD ") + decoded.substring(strlen(prefix));
    last_sync_ctr = 0;  // jede Challenge nur einmal

    if (decoded == "CMD RESET FLAGS") {
        Serial.println("Kommando empfangen: Flags werden zurueckgesetzt");
        mail_state = 0;
        batt_state = 0;
        return true;
    }
    if (decoded.startsWith("CMD SET ")) {
        SenderThresholds t;
        if (!t.parse(decoded.c_str() + 8)) {
            Serial.println("Fehler: ungueltige Schwellwerte verworfen");
            return false;
        }
        if (t != thr) {
            thr = t;
            Serial.print("Kommando empfangen: neue Schwellwerte ");
            Serial.println(thr.toString());
            if (!saveThresholds()) {
                Serial.println("Fehler: Schwellwerte nicht gespeichert, gelten bis Stromausfall");
            }
        }
        return true;  // auch bei gleichen Werten bestaetigen
    }
    Serial.println("Unbekanntes Kommando verworfen");
    return false;
}

// ------------------------------------------------------------
// Abschaltsequenz und Deep Sleep
// ------------------------------------------------------------
static void enterDeepSleep() {
    Serial.println("Zyklus abgeschlossen, bereite Deep Sleep vor");

    // I2C-Leitungen hochohmig schalten, damit der stromlose Sensor
    // nicht ueber die Pull-ups phantomgespeist wird
    Wire1.end();
    pinMode(PIN_I2C_SDA, INPUT);
    pinMode(PIN_I2C_SCL, INPUT);

    // Funkmodul explizit in den Schlafmodus versetzen
    radio.sleep();

    // Peripheriespannung abschalten
    digitalWrite(PIN_VEXT, HIGH);

    Serial.println("Wechsle in Deep Sleep");
    esp_sleep_enable_timer_wakeup(SLEEP_US);
    esp_deep_sleep_start();
}

void setup() {
    Serial.begin(115200);
    delay(100);

    // Peripheriespannung aktivieren
    Serial.println("Aktiviere Vext Spannungsversorgung");
    pinMode(PIN_VEXT, OUTPUT);
    digitalWrite(PIN_VEXT, LOW);
    delay(800);

    Serial.println("Initialisiere Subsysteme");

    // ADC vorbereiten
    pinMode(PIN_ADC_CTRL, OUTPUT);
    digitalWrite(PIN_ADC_CTRL, HIGH);
    analogReadResolution(12);
    analogSetPinAttenuation(PIN_ADC_BATT, ADC_11db);

    // AES-Schluessel aus dem NVS laden
    NvsConfig cfg;
    if (!cfg.begin()) {
        Serial.println("Fehler: Konfiguration fehlt, Abbruch in den Sleep");
        enterDeepSleep();
    }
    uint8_t key[AesCrypto::KEY_LEN];
    if (cfg.readBlob("aes_main", key, sizeof(key)) != AesCrypto::KEY_LEN) {
        Serial.println("Fehler: AES Schluessel ungueltig, Abbruch in den Sleep");
        enterDeepSleep();
    }
    crypto.setKey(key);
    loadThresholds();

    // I2C-Bus mit internen Pull-ups und ToF-Sensor initialisieren
    Wire1.begin(PIN_I2C_SDA, PIN_I2C_SCL);
    tof_sensor.setBus(&Wire1);
    tof_sensor.setTimeout(1000);
    bool tof_ok = tof_sensor.init();
    if (!tof_ok) {
        Serial.println("Fehler: VL53L0X nicht erreichbar");
    }

    // LoRa-Funkmodul fuer das 868 MHz Band konfigurieren
    spi_lora.begin(PIN_LORA_SCK, PIN_LORA_MISO, PIN_LORA_MOSI, PIN_LORA_CS);
    int state = radio.begin(868.0, 125.0, 9, 8, 0x12, -5, 8, 1.7, false);
    if (state != RADIOLIB_ERR_NONE) {
        Serial.print("Fehler: LoRa Initialisierung, Code ");
        Serial.println(state);
        enterDeepSleep();
    }
    radio.setCurrentLimit(60.0);
    radio.setCRC(true);

    // 1. Akkuzustand mit Hysterese auswerten.
    // Das Flag wird erst nach quittierter Zustellung gesetzt, ein
    // unbestaetigtes Ereignis wird im naechsten Zyklus wiederholt.
    float voltage = readBatteryVoltage();
    Serial.print("Gemessene Spannung ");
    Serial.print(voltage, 2);
    Serial.println(" V");

    float batt_low  = thr.low_mv / 1000.0f;
    float batt_high = thr.high_mv / 1000.0f;
    if (batt_state == 0 && voltage < batt_low) {
        Serial.println("Alarm: Spannung kritisch niedrig, starte Uebertragung");
        if (sendWithAck("STATUS BATTERY LOW")) {
            batt_state = 1;
        }
    } else if (batt_state == 1 && voltage > batt_high) {
        Serial.println("Info: Spannung erholt, setze Zustand zurueck");
        batt_state = 0;
    }

    // 2. Briefkastenzustand mit Hysterese auswerten (gleiche Logik)
    uint16_t distance = 0;
    if (tof_ok) {
        distance = tof_sensor.readRangeSingleMillimeters();
        if (tof_sensor.timeoutOccurred()) {
            Serial.println("Fehler: ToF Timeout, Messung wird uebersprungen");
            distance = 0;
        } else {
            Serial.print("Gemessene Distanz ");
            Serial.print(distance);
            Serial.println(" mm");

            if (mail_state == 0 && distance < thr.full_mm) {
                Serial.println("Alarm: Distanzschwelle unterschritten, starte Uebertragung");
                if (sendWithAck("STATUS NEW MAIL")) {
                    mail_state = 1;
                }
            } else if (mail_state == 1 && distance > thr.empty_mm) {
                Serial.println("Info: Distanz wiederhergestellt, setze Zustand zurueck");
                mail_state = 0;
            }
        }
    }

    // 3. SYNC-Paket mit aktuellem Zustand an das Gateway senden.
    // Es dient dem Portal (Flags, Akkuspannung, Distanz) und oeffnet
    // zugleich das Zeitfenster fuer ferngesteuerte Kommandos.
    // Bewusst ohne Handshake: SYNC wird jeden Zyklus erneuert.
    sendSync(voltage, distance);

    // 4. Kurzes Empfangsfenster fuer vorgemerkte Kommandos. Jedes
    // ausgefuehrte Kommando wird mit einem SYNC bestaetigt, das zugleich
    // ein weiteres Empfangsfenster oeffnet (z. B. Reset plus Schwellen).
    for (int i = 0; i < MAX_COMMANDS && listenForCommand(); i++) {
        sendSync(voltage, distance);
    }

    // 5. Abschalten und schlafen
    enterDeepSleep();
}

void loop() {
    // Wird nur erreicht, wenn der Deep Sleep nicht betreten wurde.
    // Sicherheitshalber erneut versuchen statt still zu haengen.
    Serial.println("Warnung: Deep Sleep nicht betreten, erneuter Versuch");
    delay(1000);
    enterDeepSleep();
}
