// ============================================================
// Datei:   climate_log.h
// Projekt: Briefkastensensor (C++ Portierung von MicroPython)
// Autor:   Jonas Thern
// Hinweis: Kommentare und Formatierung wurden mit Unterstuetzung
//          von kuenstlicher Intelligenz (Claude, Anthropic) erstellt.
// ============================================================
// Aufzeichnung des Raumklimas und der Aussentemperatur.
//
// 1. 24-h-Verlauf: alle 5 Minuten ein Messwert (Innen, Feuchte, Aussen)
//    als Ringpuffer im RTC-RAM (rtc_store.h). Uebersteht Software-Neustarts, nicht
//    aber einen Stromausfall.
// 2. Tagesstatistik: pro Kalendertag (Ortszeit) Mittelwerte innen und
//    aussen sowie die Heizgradstunden (Summe der Differenz innen minus
//    aussen ueber die Zeit, in Kelvinstunden). Bis zu 366 Tage im NVS,
//    einmal pro Tag geschrieben, uebersteht auch Stromausfaelle. Der
//    laufende Tag wird im RTC-RAM aufsummiert.

#ifndef CLIMATE_LOG_H
#define CLIMATE_LOG_H

#include <Arduino.h>

static const uint16_t CLIMATE_LOG_LEN        = 288;  // 24 h
static const uint32_t CLIMATE_LOG_INTERVAL_S = 300;  // 5 min
static const uint16_t DAY_STATS_LEN          = 366;  // 1 Jahr
static const int16_t  CLIMATE_NO_VALUE       = INT16_MIN;

// Ein Eintrag im 24-h-Verlauf
struct ClimateSample {
    uint32_t ts;      // Unix-Zeit in Sekunden
    int16_t  temp10;  // Innentemperatur in 0.1 C
    uint16_t hum10;   // Luftfeuchte in 0.1 %
    int16_t  out10;   // Aussentemperatur in 0.1 C, CLIMATE_NO_VALUE = fehlt
    int16_t  reserved;
};

// Ein Tag der Langzeitstatistik
struct DayStat {
    uint16_t day;     // Tage seit 01.01.2020 (Ortszeit)
    int16_t  in10;    // Mittel innen in 0.1 C
    int16_t  out10;   // Mittel aussen in 0.1 C, CLIMATE_NO_VALUE = fehlt
    uint16_t kh10;    // Heizgradstunden in 0.1 Kh
    uint8_t  cover;   // Abdeckung des Tages in Prozent (Messwerte / 288)
    uint8_t  reserved;
};

class ClimateLog {
public:
    // Puffer pruefen und Tagesstatistik aus dem NVS laden.
    // Muss nach nvs_flash_init() aufgerufen werden.
    void begin();

    // true, wenn seit dem letzten Eintrag das Messintervall vergangen ist
    bool due(uint32_t now) const;

    // Neuen Messwert aufnehmen (Aufruf alle 5 Minuten)
    void add(uint32_t now, float temp, float hum, bool out_ok, float out);

    // JSON fuer das Portal
    String historyJson(uint32_t now) const;  // {"now":..,"s":[[ts,t,h,o],..]}
    String daysJson() const;                 // {"d":[[day,in,out,kh,cov],..],"today":[..]}

private:
    void finishDay();
    void saveDays();
};

#endif
