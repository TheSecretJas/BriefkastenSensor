// ============================================================
// Datei:   climate_log.cpp
// Projekt: Briefkastensensor (C++ Portierung von MicroPython)
// Autor:   Jonas Thern
// Hinweis: Kommentare und Formatierung wurden mit Unterstuetzung
//          von kuenstlicher Intelligenz (Claude, Anthropic) erstellt.
// ============================================================

#include "climate_log.h"
#include <time.h>
#include "esp_attr.h"
#include "nvs.h"

// ------------------------------------------------------------
// 24-h-Ringpuffer im RTC-RAM. RTC_NOINIT_ATTR: Inhalt uebersteht
// Software-Neustarts, nach Stromausfall erkennen Magic-Zahl und
// Grenzpruefung den undefinierten Speicher.
// Magic nur bei Aenderung des Datenformats erhoehen.
// ------------------------------------------------------------
static const uint32_t RING_MAGIC = 0xC11A7E03;  // 03: Aussenwert ergaenzt
static const uint32_t ACC_MAGIC  = 0xDA7A0001;

struct Ring {
    uint32_t      magic;
    uint16_t      head;   // naechste Schreibposition
    uint16_t      count;  // Anzahl gueltiger Eintraege
    ClimateSample samples[CLIMATE_LOG_LEN];
};

// Summen des laufenden Tages
struct DayAcc {
    uint32_t magic;
    uint16_t day;
    uint16_t n_in;
    int32_t  sum_in10;
    uint16_t n_out;
    int32_t  sum_out10;
    float    kh;      // Heizgradstunden in Kh
};

RTC_NOINIT_ATTR static Ring   ring;
RTC_NOINIT_ATTR static DayAcc acc;

// Tagesstatistik als Ringpuffer, gespeichert als ein NVS-Blob
struct DayStore {
    uint16_t head;
    uint16_t count;
    DayStat  d[DAY_STATS_LEN];
};
static DayStore days;

static const char* NVS_NS  = "stats";
static const char* NVS_KEY = "days";

// ------------------------------------------------------------
// Datumshilfe: Tage seit 01.01.2020 fuer ein Kalenderdatum
// (Algorithmus nach H. Hinnant, proleptischer Gregorianischer Kalender)
// ------------------------------------------------------------
static int32_t daysFromCivil(int y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned mp  = m > 2 ? m - 3 : m + 9;
    const unsigned doy = (153 * mp + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int32_t)doe - 719468;
}

static uint16_t localDayIndex(uint32_t ts) {
    time_t t = (time_t)ts;
    struct tm lt;
    localtime_r(&t, &lt);
    return (uint16_t)(daysFromCivil(lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday) -
                      daysFromCivil(2020, 1, 1));
}

static void resetAcc(uint16_t day) {
    memset(&acc, 0, sizeof(acc));
    acc.magic = ACC_MAGIC;
    acc.day   = day;
}

static String valueOrNull(int16_t v) {
    return v == CLIMATE_NO_VALUE ? String("null") : String(v);
}

// ------------------------------------------------------------
void ClimateLog::begin() {
    if (ring.magic != RING_MAGIC || ring.head >= CLIMATE_LOG_LEN ||
        ring.count > CLIMATE_LOG_LEN) {
        memset(&ring, 0, sizeof(ring));
        ring.magic = RING_MAGIC;
        Serial.println("Klimaverlauf: neuer leerer Puffer angelegt");
    } else {
        Serial.print("Klimaverlauf: ");
        Serial.print(ring.count);
        Serial.println(" Werte aus dem RTC-RAM uebernommen");
    }

    if (acc.magic != ACC_MAGIC || acc.n_in > 400 || acc.n_out > 400) {
        resetAcc(0);
    }

    // Tagesstatistik laden
    memset(&days, 0, sizeof(days));
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(days);
        if (nvs_get_blob(h, NVS_KEY, &days, &len) != ESP_OK || len != sizeof(days) ||
            days.head >= DAY_STATS_LEN || days.count > DAY_STATS_LEN) {
            memset(&days, 0, sizeof(days));
        }
        nvs_close(h);
    }
    Serial.print("Tagesstatistik: ");
    Serial.print(days.count);
    Serial.println(" Tage geladen");
}

bool ClimateLog::due(uint32_t now) const {
    if (ring.count == 0) return true;
    uint16_t last = (ring.head + CLIMATE_LOG_LEN - 1) % CLIMATE_LOG_LEN;
    uint32_t last_ts = ring.samples[last].ts;
    // Uhr zurueckgesprungen: neu beginnen statt dauerhaft zu warten
    if (now < last_ts) {
        ring.head = 0;
        ring.count = 0;
        return true;
    }
    return now - last_ts >= CLIMATE_LOG_INTERVAL_S;
}

void ClimateLog::add(uint32_t now, float temp, float hum, bool out_ok, float out) {
    int16_t t10 = (int16_t)lroundf(temp * 10.0f);
    int16_t o10 = out_ok ? (int16_t)lroundf(out * 10.0f) : CLIMATE_NO_VALUE;

    // 1. 24-h-Verlauf
    ClimateSample& s = ring.samples[ring.head];
    s.ts       = now;
    s.temp10   = t10;
    s.hum10    = (uint16_t)lroundf(constrain(hum, 0.0f, 100.0f) * 10.0f);
    s.out10    = o10;
    s.reserved = 0;
    ring.head = (ring.head + 1) % CLIMATE_LOG_LEN;
    if (ring.count < CLIMATE_LOG_LEN) ring.count++;

    // 2. Tagesstatistik: bei Datumswechsel den Vortag abschliessen
    uint16_t today = localDayIndex(now);
    if (acc.day != today) {
        if (acc.n_in > 0 && acc.day != 0) finishDay();
        resetAcc(today);
    }
    acc.n_in++;
    acc.sum_in10 += t10;
    if (out_ok) {
        acc.n_out++;
        acc.sum_out10 += o10;
        // Heizgradstunden: nur wenn es draussen kaelter ist als drinnen
        float diff = temp - out;
        if (diff > 0) acc.kh += diff * (CLIMATE_LOG_INTERVAL_S / 3600.0f);
    }
}

// Laufenden Tag als DayStat ablegen und dauerhaft speichern
void ClimateLog::finishDay() {
    DayStat& d = days.d[days.head];
    d.day      = acc.day;
    d.in10     = (int16_t)(acc.sum_in10 / (int32_t)acc.n_in);
    d.out10    = acc.n_out ? (int16_t)(acc.sum_out10 / (int32_t)acc.n_out) : CLIMATE_NO_VALUE;
    d.kh10     = (uint16_t)constrain(lroundf(acc.kh * 10.0f), 0L, 65535L);
    d.cover    = (uint8_t)constrain((long)acc.n_in * 100L / CLIMATE_LOG_LEN, 0L, 100L);
    d.reserved = 0;
    days.head = (days.head + 1) % DAY_STATS_LEN;
    if (days.count < DAY_STATS_LEN) days.count++;
    saveDays();
}

void ClimateLog::saveDays() {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        Serial.println("Fehler: Tagesstatistik kann nicht gespeichert werden");
        return;
    }
    esp_err_t err = nvs_set_blob(h, NVS_KEY, &days, sizeof(days));
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    Serial.println(err == ESP_OK ? "Tagesstatistik gespeichert"
                                 : "Fehler: Tagesstatistik nicht gespeichert");
}

// ------------------------------------------------------------
String ClimateLog::historyJson(uint32_t now) const {
    String json;
    json.reserve(48 + ring.count * 30);
    json = "{\"now\":" + String(now) + ",\"s\":[";
    bool first = true;
    if (now > 0) {
        uint16_t start = (ring.head + CLIMATE_LOG_LEN - ring.count) % CLIMATE_LOG_LEN;
        for (uint16_t i = 0; i < ring.count; i++) {
            const ClimateSample& s = ring.samples[(start + i) % CLIMATE_LOG_LEN];
            if (now - s.ts > 86400UL) continue;
            if (!first) json += ',';
            first = false;
            json += '[';
            json += String(s.ts);
            json += ',';
            json += String(s.temp10);
            json += ',';
            json += String(s.hum10);
            json += ',';
            json += valueOrNull(s.out10);
            json += ']';
        }
    }
    json += "]}";
    return json;
}

String ClimateLog::daysJson() const {
    String json;
    json.reserve(64 + days.count * 28);
    json = "{\"d\":[";
    uint16_t start = (days.head + DAY_STATS_LEN - days.count) % DAY_STATS_LEN;
    for (uint16_t i = 0; i < days.count; i++) {
        const DayStat& d = days.d[(start + i) % DAY_STATS_LEN];
        if (i > 0) json += ',';
        json += String('[') + String(d.day) + ',' + String(d.in10) + ',' + valueOrNull(d.out10) +
                ',' + String(d.kh10) + ',' + String(d.cover) + ']';
    }
    json += "],\"today\":";
    if (acc.n_in > 0 && acc.day != 0) {
        int16_t out10 = acc.n_out ? (int16_t)(acc.sum_out10 / (int32_t)acc.n_out)
                                  : CLIMATE_NO_VALUE;
        json += String('[') + String(acc.day) + ',' + String(acc.sum_in10 / (int32_t)acc.n_in) +
                ',' + valueOrNull(out10) + ',' + String(lroundf(acc.kh * 10.0f)) + ',' +
                String(acc.n_in * 100 / CLIMATE_LOG_LEN) + ']';
    } else {
        json += "null";
    }
    json += '}';
    return json;
}
