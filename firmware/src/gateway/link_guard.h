// ============================================================
// Datei:   link_guard.h
// Projekt: Briefkastensensor (C++ Portierung von MicroPython)
// Autor:   Jonas Thern
// Hinweis: Kommentare und Formatierung wurden mit Unterstuetzung
//          von kuenstlicher Intelligenz (Claude, Anthropic) erstellt.
// ============================================================
// Wiederholschutz und Formatwahl der Funkstrecke auf dem Gateway.
//
// - Gesicherte Pakete (AES-GCM) werden nur angenommen, wenn ihr Zaehler
//   groesser ist als der zuletzt angenommene. Der Stand liegt im NVS.
// - Das Altformat (AES-CBC ohne Integritaetsschutz) wird nur so lange
//   angenommen, bis das erste gesicherte Paket eingetroffen ist. Danach
//   ist es dauerhaft gesperrt.
// - "Neu anlernen" (Portal, mit Anmeldung): naechster Zaehler wird
//   unabhaengig vom Stand angenommen und das Altformat bis zum naechsten
//   gesicherten Paket wieder zugelassen. Noetig, wenn der Sender neu
//   provisioniert wurde (NVS geloescht, Zaehler beginnt wieder bei 1)
//   oder voruebergehend eine alte Sender-Firmware laufen soll.

#ifndef LINK_GUARD_H
#define LINK_GUARD_H

#include <Arduino.h>

class LinkGuard {
public:
    // Stand aus dem NVS laden
    void begin();

    // Prueft den Zaehler eines authentischen Pakets und merkt ihn sich.
    // false = Wiederholung, Paket verwerfen.
    bool acceptCounter(uint32_t counter);

    bool legacyAllowed() const { return legacy_ok_; }
    void countLegacy() { legacy_cnt_++; }
    void countReplay() { replay_cnt_++; }
    void countRejected() { reject_cnt_++; }

    void relearn();

    // JSON-Fragment fuer /api/status (ohne geschweifte Klammern)
    String statusJson() const;

private:
    void save();

    bool     legacy_ok_  = true;
    bool     learn_      = false;
    uint32_t last_ctr_   = 0;
    uint32_t replay_cnt_ = 0;  // seit Neustart, wegen Zaehler verworfen
    uint32_t reject_cnt_ = 0;  // seit Neustart, nicht authentisch
    uint32_t legacy_cnt_ = 0;  // seit Neustart, im Altformat angenommen
};

#endif
