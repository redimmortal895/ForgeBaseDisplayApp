#pragma once
/**
 * Schlanker, nicht-blockierender PN532 HSU (High-Speed UART, 115200 Baud) Treiber
 * Fuer Waveshare ESP32-S3-Touch-LCD-7 (UART2 HY2.0 Buchse: GPIO 43 / GPIO 44 = UART0)
 *
 * - Nutzt offiziellen NXP HSU-Wakeup + SAMConfiguration ZUERST (weckt PN532 sicher aus LowVbat)
 * - Automatische RX/TX-Pin-Erkennung (RX=44/TX=43 und RX=43/TX=44)
 * - Roh-Byte-Diagnose fuer direktes Feedback auf dem Display bei Verkabelungs-/Schalterfehlern
 * - Liest beliebige ISO14443A Tags (UID, ATQA, SAK, Kartentyp + optional NTAG NDEF-Text/URI)
 */

#include <Arduino.h>
#include <HardwareSerial.h>

struct PN532TagInfo {
  bool valid = false;
  uint8_t uid[10] = {0};
  uint8_t uidLen = 0;
  uint16_t atqa = 0;
  uint8_t sak = 0;
  String uidHex;
  String cardType;
  String ndefText;
};

class PN532Uart {
public:
  explicit PN532Uart(HardwareSerial &serial) : _ser(serial) {}

  bool begin(int rxPin, int txPin) {
    _rxPin = rxPin;
    _txPin = txPin;
    _ready = false;
    _fwVersion = 0;
    _lastRawHex = "";
    _lastRxCount = 0;

    _ser.end();
    vTaskDelay(pdMS_TO_TICKS(25));
    _ser.begin(115200, SERIAL_8N1, rxPin, txPin);
    _ser.setTimeout(50);
    vTaskDelay(pdMS_TO_TICKS(50));
    flushInput();

    // 1. Offizieller NXP HSU-Wakeup + SAMConfiguration (weckt PN532 aus LowVbat-Modus!)
    bool samOk = false;
    for (int attempt = 0; attempt < 2; attempt++) {
      sendWakeupPreamble();
      // Direkt SAMConfiguration senden (Normal Mode, Timeout ~1s, IRQ an)
      uint8_t samCmd[] = {0x14, 0x01, 0x14, 0x01};
      uint8_t resp[16];
      int len = sendCommandAndRead(samCmd, sizeof(samCmd), resp, sizeof(resp), 250, true);
      if (len >= 0) {
        samOk = true;
        break;
      }
      vTaskDelay(pdMS_TO_TICKS(40));
      flushInput();
    }

    // 2. Firmware-Version abfragen (auch testen, falls SAM beim ersten Mal nicht geantwortet hat)
    uint32_t fw = getFirmwareVersion();
    if (fw == 0 && !samOk) {
      return false;
    }
    _fwVersion = fw;

    if (!samOk) {
      samOk = samConfig();
      if (!samOk) return false;
    }

    // MaxRetries begrenzen (~60-100ms pro Poll statt endlos blockieren)
    setPassiveActivationRetries(0x02);

    _ready = true;
    return true;
  }

  // Probiert automatisch Standard-Pinout (RX=44, TX=43) und getauschtes Pinout (RX=43, TX=44)
  bool beginAutoPins(int primaryRx = 44, int primaryTx = 43) {
    _lastDiag = "";
    if (begin(primaryRx, primaryTx)) {
      return true;
    }
    String d1 = "RX" + String(primaryRx) + "/TX" + String(primaryTx) + ":" + String(_lastRxCount) + "B";
    if (_lastRawHex.length() > 0) d1 += "(" + _lastRawHex + ")";

    if (begin(primaryTx, primaryRx)) {
      return true;
    }
    String d2 = "RX" + String(primaryTx) + "/TX" + String(primaryRx) + ":" + String(_lastRxCount) + "B";
    if (_lastRawHex.length() > 0) d2 += "(" + _lastRawHex + ")";

    _lastDiag = d1 + " | " + d2;
    return false;
  }

  bool isReady() const { return _ready; }
  int getRxPin() const { return _rxPin; }
  int getTxPin() const { return _txPin; }
  uint32_t getCachedFirmware() const { return _fwVersion; }
  String getLastDiag() const { return _lastDiag; }

  String getFirmwareString() const {
    if (_fwVersion == 0) return "PN532 (OK)";
    uint8_t ic  = (_fwVersion >> 24) & 0xFF;
    uint8_t ver = (_fwVersion >> 16) & 0xFF;
    uint8_t rev = (_fwVersion >> 8) & 0xFF;
    char buf[32];
    snprintf(buf, sizeof(buf), "PN5%02X FW v%u.%u", ic, ver, rev);
    return String(buf);
  }

  uint32_t getFirmwareVersion() {
    uint8_t cmd[] = {0x02}; // GetFirmwareVersion
    uint8_t resp[16];
    int len = sendCommandAndRead(cmd, sizeof(cmd), resp, sizeof(resp), 250, true);
    if (len < 4) return 0;
    uint32_t fw = ((uint32_t)resp[0] << 24) |
                  ((uint32_t)resp[1] << 16) |
                  ((uint32_t)resp[2] << 8)  |
                  ((uint32_t)resp[3]);
    return fw;
  }

  bool samConfig() {
    uint8_t cmd[] = {0x14, 0x01, 0x14, 0x01};
    uint8_t resp[8];
    int len = sendCommandAndRead(cmd, sizeof(cmd), resp, sizeof(resp), 250, false);
    return len >= 0;
  }

  bool setPassiveActivationRetries(uint8_t maxRetries) {
    uint8_t cmd[] = {0x32, 0x05, 0xFF, 0x01, maxRetries};
    uint8_t resp[8];
    int len = sendCommandAndRead(cmd, sizeof(cmd), resp, sizeof(resp), 200, false);
    return len >= 0;
  }

  // Liest einen beliebigen ISO14443A Tag (NTAG, Mifare, Smartcard, etc.)
  bool readPassiveTarget(PN532TagInfo &out, uint32_t timeoutMs = 180) {
    out = PN532TagInfo();
    if (!_ready) return false;

    uint8_t cmd[] = {0x4A, 0x01, 0x00}; // InListPassiveTarget: 1 Tag, 106kbps Type A
    uint8_t resp[32];
    int len = sendCommandAndRead(cmd, sizeof(cmd), resp, sizeof(resp), timeoutMs, false);
    if (len < 7) return false;

    uint8_t nbTg = resp[0];
    if (nbTg < 1) return false;

    uint16_t atqa = ((uint16_t)resp[2] << 8) | resp[3];
    uint8_t sak = resp[4];
    uint8_t uidLen = resp[5];
    if (uidLen == 0 || uidLen > 10 || (6 + uidLen) > len) {
      return false;
    }

    out.valid = true;
    out.atqa = atqa;
    out.sak = sak;
    out.uidLen = uidLen;
    memcpy(out.uid, &resp[6], uidLen);

    String hex;
    hex.reserve(uidLen * 3);
    for (uint8_t i = 0; i < uidLen; i++) {
      char b[4];
      snprintf(b, sizeof(b), i == 0 ? "%02X" : ":%02X", out.uid[i]);
      hex += b;
    }
    out.uidHex = hex;
    out.cardType = classifyCard(sak, atqa, uidLen);

    if (sak == 0x00 && uidLen == 7) {
      out.ndefText = tryReadNtagNdef();
    }

    return true;
  }

  bool readNtagPages(uint8_t startPage, uint8_t out16[16]) {
    uint8_t cmd[] = {0x40, 0x01, 0x30, startPage};
    uint8_t resp[32];
    int len = sendCommandAndRead(cmd, sizeof(cmd), resp, sizeof(resp), 150, false);
    if (len < 17 || resp[0] != 0x00) {
      return false;
    }
    memcpy(out16, &resp[1], 16);
    return true;
  }

private:
  HardwareSerial &_ser;
  int _rxPin = -1;
  int _txPin = -1;
  bool _ready = false;
  uint32_t _fwVersion = 0;
  uint16_t _lastRxCount = 0;
  String _lastRawHex;
  String _lastDiag;

  void flushInput() {
    while (_ser.available() > 0) {
      _ser.read();
    }
  }

  // Sendet die NXP HSU Wakeup-Sequenz direkt vor einem Frame (ohne Pause dazwischen)
  void sendWakeupPreamble() {
    static const uint8_t wake[] = {
      0x55, 0x55, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
    };
    _ser.write(wake, sizeof(wake));
  }

  bool readExactByte(uint8_t &b, uint32_t deadlineMs, bool recordDiag) {
    while (millis() < deadlineMs) {
      if (_ser.available() > 0) {
        int v = _ser.read();
        if (v >= 0) {
          b = (uint8_t)v;
          if (recordDiag) {
            _lastRxCount++;
            if (_lastRxCount <= 6) {
              char h[4];
              snprintf(h, sizeof(h), _lastRxCount == 1 ? "%02X" : " %02X", b);
              _lastRawHex += h;
            }
          }
          return true;
        }
      }
      vTaskDelay(pdMS_TO_TICKS(1));
    }
    return false;
  }

  bool waitForSync(uint32_t deadlineMs, bool recordDiag) {
    uint8_t prev = 0xFF;
    uint8_t cur = 0;
    while (readExactByte(cur, deadlineMs, recordDiag)) {
      if (prev == 0x00 && cur == 0xFF) {
        return true;
      }
      prev = cur;
    }
    return false;
  }

  bool waitAck(uint32_t timeoutMs, bool recordDiag) {
    uint32_t deadline = millis() + timeoutMs;
    if (!waitForSync(deadline, recordDiag)) return false;
    uint8_t b0 = 0, b1 = 0, b2 = 0;
    if (!readExactByte(b0, deadline, recordDiag)) return false;
    if (!readExactByte(b1, deadline, recordDiag)) return false;
    if (!readExactByte(b2, deadline, recordDiag)) return false;
    return (b0 == 0x00 && b1 == 0xFF && b2 == 0x00);
  }

  int sendCommandAndRead(const uint8_t *cmd, uint8_t cmdLen, uint8_t *outPayload, uint8_t maxOut,
                         uint32_t timeoutMs, bool recordDiag) {
    flushInput();

    uint8_t len = cmdLen + 1;
    uint8_t lcs = (uint8_t)(0x100 - len);
    uint8_t sum = 0xD4;
    for (uint8_t i = 0; i < cmdLen; i++) sum += cmd[i];
    uint8_t dcs = (uint8_t)(0x100 - sum);

    uint8_t header[] = {0x00, 0x00, 0xFF, len, lcs, 0xD4};
    _ser.write(header, sizeof(header));
    _ser.write(cmd, cmdLen);
    uint8_t tail[] = {dcs, 0x00};
    _ser.write(tail, sizeof(tail));
    _ser.flush();

    if (!waitAck(150, recordDiag)) {
      return -1;
    }

    uint32_t deadline = millis() + timeoutMs;
    if (!waitForSync(deadline, recordDiag)) {
      return -1;
    }

    uint8_t rLen = 0, rLcs = 0;
    if (!readExactByte(rLen, deadline, recordDiag)) return -1;
    if (!readExactByte(rLcs, deadline, recordDiag)) return -1;
    if (((uint8_t)(rLen + rLcs)) != 0x00 || rLen < 2) {
      return -1;
    }

    uint8_t tfi = 0, rCmd = 0;
    if (!readExactByte(tfi, deadline, recordDiag)) return -1;
    if (!readExactByte(rCmd, deadline, recordDiag)) return -1;

    uint8_t rSum = (uint8_t)(tfi + rCmd);
    uint8_t payloadLen = rLen - 2;
    uint8_t stored = 0;

    for (uint8_t i = 0; i < payloadLen; i++) {
      uint8_t b = 0;
      if (!readExactByte(b, deadline, recordDiag)) return -1;
      rSum = (uint8_t)(rSum + b);
      if (stored < maxOut) {
        outPayload[stored++] = b;
      }
    }

    uint8_t rDcs = 0, post = 0;
    if (!readExactByte(rDcs, deadline, recordDiag)) return -1;
    readExactByte(post, deadline, recordDiag);

    if (((uint8_t)(rSum + rDcs)) != 0x00) {
      return -1;
    }
    if (tfi != 0xD5 || rCmd != (uint8_t)(cmd[0] + 1)) {
      return -1;
    }

    return stored;
  }

  static String classifyCard(uint8_t sak, uint16_t atqa, uint8_t uidLen) {
    if (sak == 0x00) {
      return (uidLen == 7) ? "NTAG21x / Mifare Ultralight" : "Mifare Ultralight";
    }
    if (sak == 0x08) return "Mifare Classic 1K";
    if (sak == 0x18) return "Mifare Classic 4K";
    if (sak == 0x09) return "Mifare Mini";
    if (sak == 0x20) return "ISO14443-4 / DESFire / Smartphone";
    if (sak == 0x28 || sak == 0x38) return "Mifare Classic + ISO14443-4";
    char buf[40];
    snprintf(buf, sizeof(buf), "ISO14443A (ATQA %04X, SAK %02X)", atqa, sak);
    return String(buf);
  }

  String tryReadNtagNdef() {
    uint8_t mem[64] = {0};
    if (!readNtagPages(4, &mem[0])) return "";
    readNtagPages(8, &mem[16]);
    readNtagPages(12, &mem[32]);
    readNtagPages(16, &mem[48]);

    int idx = 0;
    while (idx < 60) {
      uint8_t tag = mem[idx++];
      if (tag == 0x00) continue;
      if (tag == 0xFE) break;
      if (idx >= 62) break;
      uint8_t tlvLen = mem[idx++];
      if (tlvLen == 0xFF) break;

      if (tag == 0x03 && tlvLen >= 4 && (idx + 3) < 64) {
        uint8_t hdr = mem[idx];
        bool sr = (hdr & 0x10) != 0;
        uint8_t tnf = hdr & 0x07;
        uint8_t typeLen = mem[idx + 1];
        if (!sr || typeLen == 0) break;
        uint8_t payLen = mem[idx + 2];
        int typePos = idx + 3;
        int payPos = typePos + typeLen;
        if (payPos >= 64) break;

        int avail = 64 - payPos;
        int copyLen = (payLen < avail) ? payLen : avail;

        if (tnf == 0x01 && typeLen == 1 && mem[typePos] == 'T' && copyLen > 1) {
          uint8_t langLen = mem[payPos] & 0x3F;
          int txtStart = payPos + 1 + langLen;
          int txtLen = copyLen - 1 - langLen;
          if (txtLen > 0 && txtStart < 64) {
            String s;
            for (int i = 0; i < txtLen && (txtStart + i) < 64; i++) {
              char c = (char)mem[txtStart + i];
              if (c >= 32 && c <= 126) s += c;
            }
            return s;
          }
        }
        if (tnf == 0x01 && typeLen == 1 && mem[typePos] == 'U' && copyLen > 1) {
          static const char *prefixes[] = {
            "", "http://www.", "https://www.", "http://", "https://"
          };
          uint8_t pCode = mem[payPos];
          String s = (pCode < 5) ? String(prefixes[pCode]) : "";
          for (int i = 1; i < copyLen && (payPos + i) < 64; i++) {
            char c = (char)mem[payPos + i];
            if (c >= 32 && c <= 126) s += c;
          }
          return s;
        }
        break;
      } else {
        idx += tlvLen;
      }
    }
    return "";
  }
};
