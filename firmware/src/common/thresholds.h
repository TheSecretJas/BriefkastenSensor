// ============================================================
// Datei:   thresholds.h
// Projekt: Briefkastensensor (C++ Portierung von MicroPython)
// Autor:   Jonas Thern
// Hinweis: Kommentare und Formatierung wurden mit Unterstuetzung
//          von kuenstlicher Intelligenz (Claude, Anthropic) erstellt.
// ============================================================
// Schwellwerte des Sendemoduls, per Funk vom Gateway aenderbar.
// Sender und Gateway nutzen dieselbe Pruefung und dasselbe Textformat
// "full,empty,low_mv,high_mv", z. B. "58,60,3450,3600":
//   - im SYNC-Paket als Felder 5 bis 8 (aktuelle Werte des Senders)
//   - im Downlink "CMD SET full,empty,low_mv,high_mv"

#ifndef THRESHOLDS_H
#define THRESHOLDS_H

#include <Arduino.h>

struct SenderThresholds {
    uint16_t full_mm  = 58;    // Brief erkannt, wenn Distanz darunter
    uint16_t empty_mm = 60;    // Kasten geleert, wenn Distanz darueber
    uint16_t low_mv   = 3450;  // Akkuwarnung, wenn Spannung darunter
    uint16_t high_mv  = 3600;  // Warnung zurueck, wenn Spannung darueber

    // Plausibilitaet: Grenzen des VL53L0X bzw. einer LiPo-Zelle,
    // Hysterese muss in der richtigen Richtung liegen
    bool valid() const {
        return full_mm >= 10 && empty_mm > full_mm && empty_mm <= 2000 &&
               low_mv >= 3000 && high_mv > low_mv && high_mv <= 4200;
    }

    bool operator==(const SenderThresholds& o) const {
        return full_mm == o.full_mm && empty_mm == o.empty_mm &&
               low_mv == o.low_mv && high_mv == o.high_mv;
    }
    bool operator!=(const SenderThresholds& o) const { return !(*this == o); }

    String toString() const {
        char buf[32];
        snprintf(buf, sizeof(buf), "%u,%u,%u,%u", (unsigned)full_mm,
                 (unsigned)empty_mm, (unsigned)low_mv, (unsigned)high_mv);
        return String(buf);
    }

    // Liest "full,empty,low_mv,high_mv", true nur bei gueltigen Werten
    bool parse(const char* text) {
        unsigned f, e, l, h;
        if (sscanf(text, "%u,%u,%u,%u", &f, &e, &l, &h) != 4) return false;
        if (f > 65535 || e > 65535 || l > 65535 || h > 65535) return false;
        SenderThresholds t;
        t.full_mm = f; t.empty_mm = e; t.low_mv = l; t.high_mv = h;
        if (!t.valid()) return false;
        *this = t;
        return true;
    }
};

#endif
