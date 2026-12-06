// ============================================================
// Datei:   battery_log.cpp
// Projekt: Briefkastensensor (C++ Portierung von MicroPython)
// Autor:   Jonas Thern
// Hinweis: Kommentare und Formatierung wurden mit Unterstuetzung
//          von kuenstlicher Intelligenz (Claude, Anthropic) erstellt.
// ============================================================

#include "battery_log.h"
#include "esp_attr.h"

static const uint32_t BATT_MAGIC = 0xBA77E001;

struct BattRing {
    uint32_t magic;
    uint16_t head;
    uint16_t count;
    uint32_t ts[BATT_LOG_LEN];
    uint16_t mv[BATT_LOG_LEN];
};

RTC_NOINIT_ATTR static BattRing bring;

void BatteryLog::begin() {
    if (bring.magic != BATT_MAGIC || bring.head >= BATT_LOG_LEN ||
        bring.count > BATT_LOG_LEN) {
        memset(&bring, 0, sizeof(bring));
        bring.magic = BATT_MAGIC;
        Serial.println("Akkuverlauf: neuer leerer Puffer angelegt");
    } else {
        Serial.print("Akkuverlauf: ");
        Serial.print(bring.count);
        Serial.println(" Werte aus dem RTC-RAM uebernommen");
    }
}

void BatteryLog::add(uint32_t now, float voltage) {
    if (voltage <= 0.5f || voltage > 6.0f) return;  // Messfehler
    if (bring.count > 0) {
        uint16_t last = (bring.head + BATT_LOG_LEN - 1) % BATT_LOG_LEN;
        uint32_t last_ts = bring.ts[last];
        if (now < last_ts) {
            bring.head = 0;   // Uhr zurueckgesprungen: neu beginnen
            bring.count = 0;
        } else if (now - last_ts < BATT_LOG_MIN_S) {
            return;
        }
    }
    bring.ts[bring.head] = now;
    bring.mv[bring.head] = (uint16_t)lroundf(voltage * 1000.0f);
    bring.head = (bring.head + 1) % BATT_LOG_LEN;
    if (bring.count < BATT_LOG_LEN) bring.count++;
}

String BatteryLog::json(uint32_t now) const {
    String j;
    j.reserve(32 + bring.count * 18);
    j = "{\"now\":" + String(now) + ",\"s\":[";
    uint16_t start = (bring.head + BATT_LOG_LEN - bring.count) % BATT_LOG_LEN;
    for (uint16_t i = 0; i < bring.count; i++) {
        uint16_t k = (start + i) % BATT_LOG_LEN;
        if (i > 0) j += ',';
        j += '[';
        j += String(bring.ts[k]);
        j += ',';
        j += String(bring.mv[k]);
        j += ']';
    }
    j += "]}";
    return j;
}
