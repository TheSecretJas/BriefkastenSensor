// ============================================================
// Datei:   rtc_store.h
// Projekt: Briefkastensensor (C++ Portierung von MicroPython)
// Autor:   Jonas Thern
// Hinweis: Kommentare und Formatierung wurden mit Unterstuetzung
//          von kuenstlicher Intelligenz (Claude, Anthropic) erstellt.
// ============================================================
// Alle Daten, die einen Software-Neustart (Portal-Update, Konfigurations-
// aenderung, Watchdog) ueberstehen sollen, liegen in EINEM Block im
// RTC-RAM. Einzelne RTC_NOINIT-Variablen ordnet der Linker je nach
// Firmware unterschiedlich an; nach einem Update laege dann ein Puffer
// an einer anderen Adresse und waere verloren. Mit einem einzigen Block
// bleibt die Anordnung ueber Versionen hinweg gleich.
//
// Regeln fuer Aenderungen:
// - Neue Bereiche nur am Ende anhaengen.
// - Bestehende Bereiche nicht umordnen oder in der Groesse aendern.
//   Falls doch noetig: Magic des Bereichs erhoehen; alle nachfolgenden
//   Bereiche verschieben sich dann und beginnen ebenfalls leer.
// - Jeder Bereich traegt eine eigene Magic-Zahl und wird beim Start
//   geprueft (nach Stromausfall ist der Inhalt undefiniert).

#ifndef RTC_STORE_H
#define RTC_STORE_H

#include <Arduino.h>
#include "climate_log.h"
#include "battery_log.h"

// 24-h-Klimaverlauf
struct RtcClimateRing {
    uint32_t      magic;
    uint16_t      head;   // naechste Schreibposition
    uint16_t      count;  // Anzahl gueltiger Eintraege
    ClimateSample samples[CLIMATE_LOG_LEN];
};

// Summen des laufenden Tages fuer die Tagesstatistik
struct RtcDayAcc {
    uint32_t magic;
    uint16_t day;
    uint16_t n_in;
    int32_t  sum_in10;
    uint16_t n_out;
    int32_t  sum_out10;
    float    kh;      // Heizgradstunden in Kh
};

// Akkuverlauf des Senders
struct RtcBattRing {
    uint32_t magic;
    uint16_t head;
    uint16_t count;
    uint32_t ts[BATT_LOG_LEN];
    uint16_t mv[BATT_LOG_LEN];
};

// Noch nicht versendete Benachrichtigungen (z. B. waehrend eines
// WLAN- oder Internetausfalls). Uebersteht Neustarts, damit keine
// Meldung verloren geht. kind: siehe main_gateway.cpp
static const uint8_t RTC_MAIL_QUEUE_LEN = 8;
struct RtcMailQueue {
    uint32_t magic;
    uint8_t  count;
    uint8_t  kind[RTC_MAIL_QUEUE_LEN];
    uint8_t  reserved[3];
};

struct RtcStore {
    RtcClimateRing climate;
    RtcDayAcc      day;
    RtcBattRing    batt;
    RtcMailQueue   mails;
    // Neue Bereiche hier anhaengen
};

extern RtcStore rtc_store;

#endif
