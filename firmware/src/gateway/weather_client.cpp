// ============================================================
// Datei:   weather_client.cpp
// Projekt: Briefkastensensor (C++ Portierung von MicroPython)
// Autor:   Jonas Thern
// Hinweis: Kommentare und Formatierung wurden mit Unterstuetzung
//          von kuenstlicher Intelligenz (Claude, Anthropic) erstellt.
// ============================================================

#include "weather_client.h"
#include <WiFi.h>
#include <HTTPClient.h>

static const uint32_t FETCH_INTERVAL_MS = 15UL * 60UL * 1000UL;  // Open-Meteo aktualisiert alle 15 min
static const uint32_t RETRY_INTERVAL_MS = 2UL * 60UL * 1000UL;
static const uint32_t MAX_AGE_S         = 3600;

// Zwischen Task und Hauptschleife geteilte Werte, geschuetzt per Spinlock
static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
static float    s_temp     = 0.0f;
static uint32_t s_ok_ms    = 0;
static bool     s_valid    = false;
static char     s_err[64]  = "noch keine Abfrage";

static void setError(const char* msg) {
    portENTER_CRITICAL(&mux);
    strncpy(s_err, msg, sizeof(s_err) - 1);
    s_err[sizeof(s_err) - 1] = 0;
    portEXIT_CRITICAL(&mux);
}

bool WeatherClient::normalizeCoord(const String& in, float min_v, float max_v, String& out) {
    String t = in;
    t.trim();
    t.replace(',', '.');  // deutsches Dezimalkomma zulassen
    if (t.length() == 0) return false;
    char* end = nullptr;
    float v = strtof(t.c_str(), &end);
    if (end == t.c_str() || *end != 0 || isnan(v) || v < min_v || v > max_v) return false;
    out = String(v, 4);
    return true;
}

void WeatherClient::begin(const String& lat, const String& lon) {
    String la, lo;
    if (!normalizeCoord(lat, -90, 90, la) || !normalizeCoord(lon, -180, 180, lo)) {
        Serial.println("Wetter: kein Standort konfiguriert, Aussentemperatur deaktiviert");
        setError("kein Standort konfiguriert");
        return;
    }
    lat_ = la;
    lon_ = lo;
    configured_ = true;
    xTaskCreatePinnedToCore(taskMain, "weather", 6144, this, 1, nullptr, 0);
}

bool WeatherClient::get(float& temp, uint32_t& age_s) const {
    portENTER_CRITICAL(&mux);
    bool valid = s_valid;
    temp = s_temp;
    uint32_t ok_ms = s_ok_ms;
    portEXIT_CRITICAL(&mux);
    if (!valid) return false;
    age_s = (millis() - ok_ms) / 1000UL;
    return age_s <= MAX_AGE_S;
}

String WeatherClient::lastError() const {
    // Kopie im kritischen Abschnitt, String-Allokation erst danach
    char buf[sizeof(s_err)];
    portENTER_CRITICAL(&mux);
    memcpy(buf, s_err, sizeof(buf));
    portEXIT_CRITICAL(&mux);
    return String(buf);
}

void WeatherClient::taskMain(void* arg) {
    WeatherClient* self = static_cast<WeatherClient*>(arg);
    for (;;) {
        bool ok = false;
        if (WiFi.status() == WL_CONNECTED) {
            ok = self->fetch();
        } else {
            setError("kein WLAN");
        }
        vTaskDelay(pdMS_TO_TICKS(ok ? FETCH_INTERVAL_MS : RETRY_INTERVAL_MS));
    }
}

bool WeatherClient::fetch() {
    String url = "http://api.open-meteo.com/v1/forecast?latitude=" + lat_ +
                 "&longitude=" + lon_ + "&current=temperature_2m";

    WiFiClient client;
    HTTPClient http;
    http.setConnectTimeout(5000);
    http.setTimeout(8000);
    if (!http.begin(client, url)) {
        setError("Verbindungsaufbau fehlgeschlagen");
        return false;
    }
    int code = http.GET();
    if (code != HTTP_CODE_OK) {
        char msg[64];
        snprintf(msg, sizeof(msg), "HTTP-Fehler %d", code);
        setError(msg);
        http.end();
        return false;
    }
    String body = http.getString();
    http.end();

    // Antwort: ...,"current":{"time":"..","interval":900,"temperature_2m":3.4}}
    // "current_units" enthaelt ebenfalls "temperature_2m", daher erst
    // auf das Objekt "current" springen.
    int obj = body.indexOf("\"current\":{");
    int key = obj >= 0 ? body.indexOf("\"temperature_2m\":", obj) : -1;
    if (key < 0) {
        setError("Antwort nicht lesbar");
        return false;
    }
    const char* start = body.c_str() + key + strlen("\"temperature_2m\":");
    char* end = nullptr;
    float t = strtof(start, &end);
    if (end == start || isnan(t) || t < -60.0f || t > 60.0f) {
        setError("unplausibler Wert");
        return false;
    }

    portENTER_CRITICAL(&mux);
    s_temp  = t;
    s_ok_ms = millis();
    s_valid = true;
    s_err[0] = 0;
    portEXIT_CRITICAL(&mux);
    Serial.print("Wetter: Aussentemperatur ");
    Serial.print(t, 1);
    Serial.println(" C");
    return true;
}
