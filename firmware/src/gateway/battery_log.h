// ============================================================
// Datei:   battery_log.h
// Projekt: Briefkastensensor (C++ Portierung von MicroPython)
// Autor:   Jonas Thern
// Hinweis: Kommentare und Formatierung wurden mit Unterstuetzung
//          von kuenstlicher Intelligenz (Claude, Anthropic) erstellt.
// ============================================================
// Verlauf der Akkuspannung des Senders. Jedes SYNC (alle 2 h) liefert
// einen Messwert; gespeichert werden die letzten 360 Werte (ca. 30 Tage)
// als Ringpuffer im gemeinsamen RTC-Block (rtc_store.h). Uebersteht Software-Neustarts (Portal-
// Update, Konfigurationsaenderung, Watchdog), nicht aber einen
// Stromausfall. Tageswerte berechnet das Portal aus diesen Rohwerten.

#ifndef BATTERY_LOG_H
#define BATTERY_LOG_H

#include <Arduino.h>

static const uint16_t BATT_LOG_LEN    = 360;  // 30 Tage bei 12 SYNC pro Tag
static const uint32_t BATT_LOG_MIN_S  = 600;  // Bestaetigungs-SYNC kurz danach nicht doppelt

class BatteryLog {
public:
    // Puffer pruefen (nach Stromausfall undefinierter Inhalt)
    void begin();

    // Messwert aufnehmen, now = Unix-Zeit (nur mit gueltiger Uhr)
    void add(uint32_t now, float voltage);

    // {"now":..,"s":[[ts,mv],..]}
    String json(uint32_t now) const;
};

#endif
