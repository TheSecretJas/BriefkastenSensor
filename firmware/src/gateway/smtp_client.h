// ============================================================
// Datei:   smtp_client.h
// Projekt: Briefkastensensor (C++ Portierung von MicroPython)
// Autor:   Jonas Thern
// Hinweis: Kommentare und Formatierung wurden mit Unterstuetzung
//          von kuenstlicher Intelligenz (Claude, Anthropic) erstellt.
// ============================================================
// Minimaler SMTP-Client fuer Gmail ueber TLS (Port 465) mit
// Wiederholversuchen und deterministischem Verbindungsabbau.

#ifndef SMTP_CLIENT_H
#define SMTP_CLIENT_H

#include <Arduino.h>
#include <vector>
#include <functional>

// Ein einzelner Versuch innerhalb eines Versandzyklus
struct MailAttempt {
    uint8_t  nr     = 0;
    uint32_t ts     = 0;     // Unix-Zeit des Versuchsbeginns (0 = keine NTP-Zeit)
    uint32_t dur_ms = 0;     // Dauer des Versuchs
    bool     ok     = false;
    String   err;            // Schritt und letzte Serverantwort bei Fehler
};

// Protokoll des letzten Versandzyklus (alle Versuche einer E-Mail)
struct MailLog {
    bool     valid      = false;
    bool     ok         = false;
    uint32_t ts         = 0;  // Unix-Zeit des Zyklusbeginns
    uint8_t  recipients = 0;
    String   subject;
    String   source;          // "Ereignis" oder "Test"
    std::vector<MailAttempt> attempts;
};

class SmtpClient {
public:
    // Callback fuer Statusmeldungen: (Konsolentext, OLED-Kurztext)
    using LogCallback = std::function<void(const String&, const String&)>;

    SmtpClient(const String& user, const String& password);

    // Sendet eine E-Mail an alle Empfaenger, bis zu max_attempts
    // Versuche. Jeder Aufruf ersetzt das Protokoll des letzten
    // Versandzyklus. Rueckgabe: true bei Erfolg.
    bool dispatch(const std::vector<String>& targets,
                  const String& subject,
                  const String& body,
                  LogCallback log_cb = nullptr,
                  const String& source = "Ereignis",
                  int max_attempts = 5);

    // Protokoll des zuletzt ausgefuehrten Versandzyklus
    const MailLog& lastLog() const { return log_; }

private:
    String host_ = "smtp.gmail.com";
    int    port_ = 465;
    String user_;
    String pass_;
    MailLog log_;
};

#endif
