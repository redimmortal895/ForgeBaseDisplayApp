# ForgeBase 7" Touch-Terminal

Eigenständige ESP32-S3-Firmware für das **ForgeBase Werkstatt-Touch-Terminal** auf Basis des **Waveshare ESP32-S3-Touch-LCD-7 (Rev 1.2)** mit optionalem **PN532 NFC-Reader**.

## Features

- **App-Kachel-Oberfläche** (Geräte, Material, NFC-Reader, Einstellungen) mit deutschen Umlauten
- **Geräte-Übersicht & Details**: Live-Status, Druckfortschritt, Restzeit, Temperaturen & geladene Filamente inkl. Farbvorschau
- **Material & Spulenverwaltung**: Bestandsliste (Alle / Knapp), Spulen-Details, Gewicht/Verbrauch buchen, Spule in Drucker laden, Status ändern & als leer markieren
- **Hintergrund-NFC-Scanner**: Tag anhalten springt direkt zur zugehörigen Spule – oder bietet bei unbekanntem Tag die 1-Klick-Zuweisung an freie Spulen
- **Display & Bedienung**: Hell-/Dunkel-Modus, Zero-Lag-Helligkeitsdimmer, **180°-Bildschirmdrehung** (über Kopf), Auto-Standby, Hidden-SSID-WLAN & Vollbild-QWERTZ-Tastatur
- **Drahtlose OTA-Updates**: Neue GitHub-Releases direkt über ForgeBase per WLAN mit Fortschrittsbalken und Rollback-Schutz installieren

---

## Unterstützte Hardware

| Komponente | Details |
|---|---|
| **Display-Board** | Waveshare **ESP32-S3-Touch-LCD-7 (Rev 1.2)** – 800×480 RGB LCD, GT911 Touch, CH422G, 16 MB Flash, 8 MB OPI PSRAM |
| **NFC-Reader (optional)** | **PN532** (13,56 MHz, NTAG213/215/216 & MIFARE) im **HSU / UART-Modus** |
| **Stromversorgung** | 5 V USB-C (empfohlen mind. 1,5 A Netzteil) |

---

## Anschlussplan (Waveshare 7" + PN532)

![Anschlussplan Waveshare 7 Zoll und PN532](docs/wiring-waveshare7-pn532.svg)

### Verkabelung (UART2 · HY2.0-4P)

| Waveshare `UART2` | PN532 Modul | Hinweis |
|---|---|---|
| **5V / VCC** | **VCC** | Stromversorgung (5 V / 3,3 V je nach Modul) |
| **GND** | **GND** | Gemeinsame Masse |
| **TX (GPIO 43)** | **RXD** | Datenleitung (Firmware erkennt TX/RX notfalls automatisch) |
| **RX (GPIO 44)** | **TXD** | Datenleitung |

**DIP-Schalter am PN532 unbedingt auf HSU (UART) stellen:**
- `SEL0 = 0` (OFF)
- `SEL1 = 0` (OFF)

> **Wichtig für die Erstinstallation:** Der `UART2`-Anschluss teilt sich `GPIO 43/44` mit dem `UART`-USB-Port des Boards. Beim **einmaligen Erst-Flashen per USB** das PN532 bitte kurz abziehen und danach wieder einstecken. Alle weiteren Updates laufen anschließend drahtlos über **WLAN (OTA)**.

---

## Erstinstallation (einmalig per USB-Kabel)

### Variante A – Fertiges Release-Image (empfohlen, ohne Programmierkenntnisse)

1. Lade unter **[Releases](https://github.com/redimmortal895/ForgeBaseDisplayApp/releases/latest)** die Datei **`forgebase-terminal-full.bin`** herunter (enthält Bootloader, 16-MB-OTA-Partitionstabelle und Firmware).
2. Verbinde das Waveshare-Board per USB-C (PN532 kurz abgesteckt).
3. Flashe die `forgebase-terminal-full.bin` an Offset **`0x0`** mit z. B.:
   - [ESP Web Flasher (Chrome/Edge)](https://esp.huhn.me/) oder
   - `esptool.py --chip esp32s3 write_flash 0x0 forgebase-terminal-full.bin`
4. Nach dem Flashen einmal kurz **RESET** drücken (oder USB kurz ab- und wieder anstecken) und danach das PN532 wieder an `UART2` anschließen.

### Variante B – Selbst bauen mit VS Code & PlatformIO

1. Projektordner `ForgeBaseDisplayApp` in VS Code mit der **PlatformIO IDE**-Erweiterung öffnen.
2. Board per USB verbinden und unten links auf **`→` (Upload)** klicken.
   *(Kein Git auf Windows erforderlich – alle Bibliotheken sind direkt als Release-ZIPs hinterlegt.)*

---

## Einrichtung & Kopplung mit ForgeBase

1. In **ForgeBase** als Administrator öffnen: **Einstellungen → Externe Geräte → „+ Externes Gerät anlernen“**.
2. Namen vergeben (z. B. *Werkstatt-Terminal*) und den angezeigten **6-stelligen Kopplungs-Code** ablesen.
3. Am **Touch-Terminal** öffnen: **Einstellungen**:
   - **Tab WLAN**: 2,4-GHz-WLAN auswählen (auch versteckte SSIDs werden unterstützt) & verbinden.
   - **Tab ForgeBase**: IP-Adresse & Backend-Port (Standard `8090`) eintragen, 6-stelligen Code eingeben → **Koppeln**.
   - **Tab Energie**: Optional Hell-/Dunkel-Modus, Helligkeit, Standby und **180°-Drehung** einstellen.

---

## Drahtlose Updates (OTA)

Ab **v0.5.0** verfügt die Firmware über zwei 4-MB-OTA-Partitionen (`partitions_16mb_ota.csv`) und automatischen Rollback-Schutz:

1. Am Touch-Terminal **Einstellungen → Update** öffnen.
2. Auf **„Nach Update suchen“** tippen – das Terminal prüft über dein lokales ForgeBase automatisch auf das neueste GitHub-Release.
3. Bei neuer Version auf **„Update installieren“** tippen → Fortschrittsbalken abwarten → automatischer Neustart.

### Neues Release auf GitHub veröffentlichen (für Entwickler)

1. `TERMINAL_FW_VERSION` in `src/main.cpp` erhöhen (z. B. `"0.5.1"`).
2. Einen Git-Tag `v0.5.1` pushen (oder den Workflow **„Build & Publish Firmware Release“** unter *Actions* manuell starten).
3. GitHub Actions baut automatisch `forgebase-terminal-ota.bin`, `forgebase-terminal-full.bin` und `manifest.json` und veröffentlicht das Release.
