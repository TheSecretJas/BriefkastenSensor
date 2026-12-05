// ============================================================
// Datei:   aes_crypto.h
// Projekt: Briefkastensensor (C++ Portierung von MicroPython)
// Autor:   Jonas Thern
// Hinweis: Kommentare und Formatierung wurden mit Unterstuetzung
//          von kuenstlicher Intelligenz (Claude, Anthropic) erstellt.
// ============================================================
// Zwei Paketformate auf der Funkstrecke:
//
// 1. Gesichertes Format (seal/open, aktuell):
//    [0x02][Nonce 12][Ciphertext][Tag 16], AES-128-GCM.
//    Nonce = [Richtung 1]['S' Sender / 'G' Gateway][Zufall 7][Zaehler 4]
//    (Zaehler big endian). Das Tag schuetzt Inhalt, Nonce und
//    Versionsbyte: jede Veraenderung fuehrt zum Verwerfen des Pakets.
//    Der Zaehler im Nonce ist die Grundlage fuer den Wiederholschutz
//    (siehe Sender und Gateway). Der GCM-Schluessel wird per
//    HMAC-SHA256 aus dem provisionierten AES-Schluessel abgeleitet,
//    damit nicht derselbe Schluessel in zwei Modi verwendet wird.
//
// 2. Altformat (encrypt/decrypt): AES-128-CBC mit zufaelligem IV und
//    PKCS7-Padding, [16 Byte IV][Ciphertext]. Ohne Integritaetsschutz,
//    nur noch fuer den Uebergang vom alten Sender (MicroPython-kompatibel).

#ifndef AES_CRYPTO_H
#define AES_CRYPTO_H

#include <Arduino.h>

class AesCrypto {
public:
    static const size_t KEY_LEN   = 16;
    static const size_t BLOCK_LEN = 16;

    // Setzt den 16 Byte langen AES-Schluessel
    void setKey(const uint8_t* key);

    // Verschluesselt einen Text, schreibt IV plus Ciphertext nach out.
    // out muss mindestens BLOCK_LEN + aufgerundete Textlaenge fassen.
    // Rueckgabe: Gesamtlaenge des Pakets, 0 bei Fehler.
    size_t encrypt(const String& text, uint8_t* out, size_t out_len);

    // Entschluesselt ein Paket (IV plus Ciphertext) und prueft das Padding.
    // Rueckgabe: Klartext, leerer String bei Fehler.
    String decrypt(const uint8_t* data, size_t len);

    // ---- Gesichertes Format ----
    static const uint8_t PKT_V2      = 0x02;
    static const uint8_t DIR_SENDER  = 'S';
    static const uint8_t DIR_GATEWAY = 'G';
    static const size_t  NONCE_LEN   = 12;
    static const size_t  TAG_LEN     = 16;
    static const size_t  V2_OVERHEAD = 1 + NONCE_LEN + TAG_LEN;

    // Verschluesselt und authentisiert text. Rueckgabe: Paketlaenge,
    // 0 bei Fehler.
    size_t seal(uint8_t dir, uint32_t counter, const String& text,
                uint8_t* out, size_t out_len);

    // Prueft und entschluesselt ein gesichertes Paket. Rueckgabe false,
    // wenn es kein gesichertes Paket ist oder das Tag nicht stimmt.
    bool open(const uint8_t* data, size_t len, uint8_t& dir, uint32_t& counter,
              String& text);

private:
    uint8_t key_[KEY_LEN] = {0};
    uint8_t gcm_key_[KEY_LEN] = {0};
};

#endif
