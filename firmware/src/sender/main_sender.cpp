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
// Handshake: Ereignismeldungen (STATUS ...) tragen eine zufaellige
// Nonce und werden vom Gateway mit "ACK #NONCE" quittiert. Bleibt die
// Quittung aus, wird bis zu ACK_RETRIES mal wiederholt. Erst nach
// erfolgreicher Quittung wird das zugehoerige Flag im RTC-RAM gesetzt,
// andernfalls wiederholt der naechste Weckzyklus die Meldung. SYNC-
// Pakete bleiben bewusst unquittiert, da sie jeden Zyklus erneuert werden.
//
// Fernkonfiguration: Distanz- und Akkuschwellen liegen im NVS und
// koennen vom Gateway per "CMD SET full,empty,low_mv,high_mv" im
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
#include "esp_random.h"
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
static void sendEncrypted(const char* text) {
    uint8_t packet[80];
    size_t len = crypto.encrypt(String(text), packet, sizeof(packet));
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
            uint8_t payload[80];
            size_t len = radio.getPacketLength();
            if (len > sizeof(payload)) len = sizeof(payload);
            if (radio.readData(payload, len) == RADIOLIB_ERR_NONE && len > 0) {
                decoded = crypto.decrypt(payload, len);
                if (decoded.length() > 0) {
                    got_packet = true;
                    break;
                }
            }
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
// zufaellige Nonce, das Gateway antwortet mit "ACK #NONCE".
// Rueckgabe: true wenn das Gateway den Empfang quittiert hat.
// ------------------------------------------------------------
static bool sendWithAck(const char* event_text) {
    uint32_t nonce = esp_random();
    if (nonce == 0) nonce = 1;  // 0 ist fuer Altformat reserviert

    char msg[48];
    snprintf(msg, sizeof(msg), "%s #%08lX", event_text, (unsigned long)nonce);
    char expected[16];
    snprintf(expected, sizeof(expected), "ACK #%08lX", (unsigned long)nonce);

    for (int attempt = 1; attempt <= ACK_RETRIES; attempt++) {
        Serial.print("Sende Ereignis (Versuch ");
        Serial.print(attempt);
        Serial.print("): ");
        Serial.println(msg);
        sendEncrypted(msg);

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
    Serial.print("Sende Sync: ");
    Serial.println(msg);
    sendEncrypted(msg);
}

// ------------------------------------------------------------
// Empfangsfenster nach dem SYNC: das Gateway kann jetzt ein
// vorgemerktes Kommando zustellen (Class-A-artiger Downlink).
// Rueckgabe: true wenn ein Kommando ausgefuehrt wurde.
// ------------------------------------------------------------
static bool listenForCommand() {
    String decoded;
    if (!receiveDecrypted(RX_WINDOW_MS, decoded)) {
        return false;
    }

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
