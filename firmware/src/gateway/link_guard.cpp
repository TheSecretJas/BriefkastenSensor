// ============================================================
// Datei:   link_guard.cpp
// Projekt: Briefkastensensor (C++ Portierung von MicroPython)
// Autor:   Jonas Thern
// Hinweis: Kommentare und Formatierung wurden mit Unterstuetzung
//          von kuenstlicher Intelligenz (Claude, Anthropic) erstellt.
// ============================================================

#include "link_guard.h"
#include <Preferences.h>

static const char* NVS_NS = "gw_link";

void LinkGuard::begin() {
    Preferences p;
    if (p.begin(NVS_NS, true)) {
        legacy_ok_ = p.getBool("legacy", true);
        learn_     = p.getBool("learn", false);
        last_ctr_  = p.getUInt("ctr", 0);
        p.end();
    }
    Serial.print("Funkschutz: letzter Zaehler ");
    Serial.print(last_ctr_);
    Serial.println(legacy_ok_ ? ", Altformat noch erlaubt" : ", nur gesicherte Pakete");
}

bool LinkGuard::acceptCounter(uint32_t counter) {
    if (!learn_ && counter <= last_ctr_) {
        replay_cnt_++;
        return false;
    }
    if (learn_) Serial.println("Funkschutz: Zaehler neu angelernt");
    if (legacy_ok_) Serial.println("Funkschutz: erstes gesichertes Paket, Altformat ab jetzt gesperrt");
    last_ctr_  = counter;
    learn_     = false;
    legacy_ok_ = false;
    save();
    return true;
}

void LinkGuard::relearn() {
    learn_     = true;
    legacy_ok_ = true;
    save();
    Serial.println("Funkschutz: neu anlernen aktiviert");
}

void LinkGuard::save() {
    Preferences p;
    if (p.begin(NVS_NS, false)) {
        p.putBool("legacy", legacy_ok_);
        p.putBool("learn", learn_);
        p.putUInt("ctr", last_ctr_);
        p.end();
    } else {
        Serial.println("Fehler: Funkschutz-Stand nicht gespeichert");
    }
}

String LinkGuard::statusJson() const {
    String j;
    j += "\"link_legacy\":" + String(legacy_ok_ ? "true" : "false");
    j += ",\"link_learn\":" + String(learn_ ? "true" : "false");
    j += ",\"link_ctr\":" + String(last_ctr_);
    j += ",\"link_replay\":" + String(replay_cnt_);
    j += ",\"link_reject\":" + String(reject_cnt_);
    j += ",\"link_legacy_cnt\":" + String(legacy_cnt_);
    return j;
}
