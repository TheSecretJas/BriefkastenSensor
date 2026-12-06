// ============================================================
// Datei:   weather_client.h
// Projekt: Briefkastensensor (C++ Portierung von MicroPython)
// Autor:   Jonas Thern
// Hinweis: Kommentare und Formatierung wurden mit Unterstuetzung
//          von kuenstlicher Intelligenz (Claude, Anthropic) erstellt.
// ============================================================
// Aussentemperatur von Open-Meteo (https://open-meteo.com/, Daten
// CC BY 4.0, kostenlos fuer nicht-kommerzielle Nutzung, kein API-Key).
// Abfrage alle 15 Minuten in einem eigenen FreeRTOS-Task, damit der
// LoRa-Empfang in der Hauptschleife nicht blockiert wird.
// Bewusst per HTTP: die Daten sind oeffentlich, so entfaellt die
// Pflege eines weiteren Root-Zertifikats. Risiko ist hoechstens eine
// gefaelschte Aussentemperatur durch jemanden im Netzpfad.

#ifndef WEATHER_CLIENT_H
#define WEATHER_CLIENT_H

#include <Arduino.h>

class WeatherClient {
public:
    // Startet den Abruf-Task. Ohne gueltige Koordinaten passiert nichts.
    void begin(const String& lat, const String& lon);

    // Letzter gueltiger Wert, false wenn keiner vorliegt oder er
    // aelter als eine Stunde ist. age_s = Alter in Sekunden.
    bool get(float& temp, uint32_t& age_s) const;

    bool configured() const { return configured_; }

    // Kurzbeschreibung des letzten Fehlers fuer das Portal (leer = ok)
    String lastError() const;

    // Prueft und normalisiert eine Koordinate (4 Nachkommastellen).
    // Rueckgabe false bei ungueltiger Eingabe.
    static bool normalizeCoord(const String& in, float min_v, float max_v, String& out);

private:
    static void taskMain(void* arg);
    bool fetch();

    String lat_;
    String lon_;
    bool   configured_ = false;
};

#endif
