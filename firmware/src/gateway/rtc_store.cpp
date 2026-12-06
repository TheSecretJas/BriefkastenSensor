// ============================================================
// Datei:   rtc_store.cpp
// Projekt: Briefkastensensor (C++ Portierung von MicroPython)
// Autor:   Jonas Thern
// Hinweis: Kommentare und Formatierung wurden mit Unterstuetzung
//          von kuenstlicher Intelligenz (Claude, Anthropic) erstellt.
// ============================================================

#include "rtc_store.h"
#include "esp_attr.h"

// Einzige RTC_NOINIT-Variable der Gateway-Firmware (siehe rtc_store.h)
RTC_NOINIT_ATTR RtcStore rtc_store;
