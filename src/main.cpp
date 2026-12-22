/**
 * ForgeBase 7" Touch-Terminal (v0.3.0 - App-Kachel-Launcher, Terminal-Kopplung & Geräteliste)
 * ============================================================================================
 * Hardware: Waveshare ESP32-S3-Touch-LCD-7 (800x480 RGB LCD, GT911 Touch, CH422G, PN532 an UART2)
 * Framework: PlatformIO (pioarduino Arduino-ESP32 3.0.7 / IDF 5.1) + ESP32_Display_Panel + LVGL 8.3.11
 *
 * Features:
 *  - App-Kachel-Startbildschirm (Geräte, NFC-Reader, Material-Vorschau, Einstellungen)
 *  - Zahnrad-Menü oben rechts mit 3 Tabs: WLAN (inkl. Hidden SSID & Scan), ForgeBase (6-stelliger Kopplungs-Code), Energie (Display-Standby, WLAN-Sparmodus, Auto-Refresh)
 *  - Geräteliste mit Live-Status, Kategorie, Fortschrittsbalken & Zeiten + Klick -> Detailansicht mit Filamentladung (Farbfeld, Material, Restmenge)
 *  - PN532 NFC-Reader an UART2 (Serial0, GPIO 43/44) im eigenen Core-0-Task
 */

#include <Arduino.h>
#include <ArduinoJson.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <Update.h>
#include <esp_heap_caps.h>
#include <esp_ota_ops.h>
#include <esp_lcd_panel_rgb.h>
#include <esp_wifi.h>
#include <mbedtls/sha256.h>
#include <ESP_Panel_Library.h>
#include <lvgl.h>
#include <vector>
#include <algorithm>
#include "fb_fonts_de.h"
#include "pn532_uart.h"

#ifndef TERMINAL_FW_VERSION
#define TERMINAL_FW_VERSION "0.6.5"
#endif

// ============================================================
// PERSISTENTE EINSTELLUNGEN (NVS / Preferences)
// ============================================================
struct TerminalConfig {
  String wifiSsid       = "";
  String wifiPass       = "";
  bool wifiHidden       = false;
  String fbHost         = "192.168.178.10";
  uint16_t fbPort       = 8090;
  String fbToken        = "";      // Dauerhafter Terminal-Token (fbt_...) aus Pairing
  String fbTerminalName = "";      // Name des gekoppelten Terminals in ForgeBase
  uint16_t screenOffSec = 120;     // 0 = Nie, 30, 60, 120, 300
  uint8_t wifiPowerMode = 0;       // 0 = USB (Modem-Sleep), 1 = Akku (WLAN im Standby aus)
  uint16_t autoRefreshSec = 30;    // 0 = Manuell, 10, 30, 60, 120
  bool lightMode        = false;   // false = Dark Mode, true = Hell-Modus (Light Mode)
  uint8_t brightnessPct = 100;     // 25..100 % Software-Helligkeits-Dimmer
  bool rotate180        = false;   // false = Normal (0 Grad), true = Gedreht (180 Grad)
  uint8_t deviceSortMode = 0;      // 0=ID, 1=Name A-Z, 2=Name Z-A, 3=Status, 4=Kategorie
  bool setupDone        = false;   // true nach Erst-Einrichtung oder bestehender Konfig
};

Preferences prefs;
TerminalConfig cfg;

// ============================================================
// KONFIGURATION & DYNAMISCHE FARBPALETTE (Dark & Hell-Modus)
// ============================================================
#define SCREEN_W 800
#define SCREEN_H 480

static inline lv_color_t colBg()          { return cfg.lightMode ? lv_color_hex(0xF1F5F9) : lv_color_hex(0x0B1120); }
static inline lv_color_t colCard()        { return cfg.lightMode ? lv_color_hex(0xFFFFFF) : lv_color_hex(0x111827); }
static inline lv_color_t colCardDark()    { return cfg.lightMode ? lv_color_hex(0xE2E8F0) : lv_color_hex(0x0F172A); }
static inline lv_color_t colBorder()      { return cfg.lightMode ? lv_color_hex(0xCBD5E1) : lv_color_hex(0x1E293B); }
static inline lv_color_t colPressed()     { return cfg.lightMode ? lv_color_hex(0xDBEAFE) : lv_color_hex(0x1E293B); }
static inline lv_color_t colText()        { return cfg.lightMode ? lv_color_hex(0x0F172A) : lv_color_hex(0xF8FAFC); }
static inline lv_color_t colMuted()       { return cfg.lightMode ? lv_color_hex(0x475569) : lv_color_hex(0x94A3B8); }
static inline lv_color_t colGreenText()   { return cfg.lightMode ? lv_color_hex(0x047857) : lv_color_hex(0x10B981); }
static inline lv_color_t colAmberText()   { return cfg.lightMode ? lv_color_hex(0xB45309) : lv_color_hex(0xF59E0B); }
static inline lv_color_t colRedText()     { return cfg.lightMode ? lv_color_hex(0xB91C1C) : lv_color_hex(0xEF4444); }
static inline lv_color_t colPillGreenBg() { return cfg.lightMode ? lv_color_hex(0xD1FAE5) : lv_color_hex(0x064E3B); }
static inline lv_color_t colPillRedBg()   { return cfg.lightMode ? lv_color_hex(0xFEE2E2) : lv_color_hex(0x450A0A); }
static inline lv_color_t colPillBlueBg()  { return cfg.lightMode ? lv_color_hex(0xDBEAFE) : lv_color_hex(0x1E3A5F); }
static inline lv_color_t colPillNeutBg()  { return cfg.lightMode ? lv_color_hex(0xE2E8F0) : lv_color_hex(0x1E293B); }

#define COL_BG         colBg()
#define COL_CARD       colCard()
#define COL_CARD_DARK  colCardDark()
#define COL_BORDER     colBorder()
#define COL_PRESSED    colPressed()
#define COL_TEXT       colText()
#define COL_MUTED      colMuted()
#define COL_WHITE      lv_color_hex(0xFFFFFF)
#define COL_BLUE       lv_color_hex(0x2563EB)
#define COL_GREEN      colGreenText()
#define COL_AMBER      colAmberText()
#define COL_RED        colRedText()
#define COL_PURPLE     lv_color_hex(0x7C3AED)
#define COL_SLATE      lv_color_hex(0x475569)

// ============================================================
// DATENMODELLE FUER GERAETELISTE & DETAILANSICHT
// ============================================================
struct TerminalDeviceSlotBrief {
  int headIndex = 0;
  bool loaded = false;
  int unitId = 0;
  String materialName;
  String colorName;
  float remainingAmount = -1.0f;
  String unitLabel = "g";
};

struct TerminalDeviceSummary {
  int id = 0;
  String name;
  String category;
  String status;           // active | maintenance | broken | inactive
  bool isOnline = false;
  String liveStatus;       // printing | idle | paused | finished | aborted | offline | maintenance | broken | inactive
  String liveStatusLabel;
  String jobName;
  int progressPercent = -1; // -1 = kein Fortschritt
  String timeElapsed;
  String timeRemaining;
  String timeTotal;
  int toolheadsCount = 1;
  int loadedHeadsCount = 0;
  std::vector<TerminalDeviceSlotBrief> slots;
};

struct TerminalFilamentSlot {
  int headIndex = 0;
  String code;
  String label;
  bool loaded = false;
  String materialName;
  String brand;
  String categoryName;
  String colorName;
  String colorHex;
  String unitLabel;
  String unitNumber;
  float remainingAmount = -1.0f;
  float initialAmount = -1.0f;
  int remainingPercent = -1;
};

struct TerminalDeviceDetail {
  bool valid = false;
  int id = 0;
  String name;
  String category;
  String manufacturer;
  String model;
  String location;
  String status;
  bool isOnline = false;
  bool hasCamera = false;
  String liveStatus;
  String liveStatusLabel;
  String jobName;
  int progressPercent = -1;
  String timeElapsed;
  String timeRemaining;
  String timeTotal;
  float nozzleTemp = -999.0f;
  float bedTemp = -999.0f;
  int toolheadsCount = 1;
  std::vector<TerminalFilamentSlot> slots;
};

struct TerminalMaterialSummary {
  int id = 0;
  String name;
  String brand;
  String categoryName;
  String colorName;
  String colorHex;
  String unitLabel;
  float stock = 0.0f;
  float minStock = 0.0f;
  int stockPercent = 0;
  bool isLow = false;
  bool isBelowMin = false;
  int unitsCount = 0;
  int firstUnitId = 0;
};

struct TerminalMaterialUnitRow {
  int unitId = 0;
  String unitNumber;
  String label;
  float remainingAmount = 0.0f;
  float initialAmount = 0.0f;
  int remainingPercent = 0;
  String status;
  String statusLabel;
  String storageLocation;
  bool hasNfc = false;
  String assignedDeviceName;
  String assignedHeadCode;
};

struct TerminalMaterialUnitsView {
  bool valid = false;
  int id = 0;
  String name;
  String brand;
  String categoryName;
  String colorName;
  String colorHex;
  String unitLabel;
  float stock = 0.0f;
  std::vector<TerminalMaterialUnitRow> units;
};

struct TerminalUnitDetail {
  bool valid = false;
  int unitId = 0;
  int materialId = 0;
  String unitNumber;
  String label;
  String materialName;
  String brand;
  String categoryName;
  String colorName;
  String colorHex;
  String unitLabel;
  float remainingAmount = 0.0f;
  float initialAmount = 0.0f;
  int remainingPercent = 0;
  String status;
  String statusLabel;
  String storageLocation;
  String nfcCode;
  bool hasNfc = false;
  int assignedDeviceId = 0;
  String assignedDeviceName;
  String assignedHeadCode;
  int nozzleMin = 0;
  int nozzleMax = 0;
  int bedTemp = 0;
  bool canWrite = false;
  int dryTemp = 0;
  float dryTimeHours = 0.0f;
  String dryRecSource;
  String lastDriedLabel;
  bool isDrying = false;
  int dryingTempC = 0;
  int dryingDurationMin = 0;
  int dryingElapsedSec = 0;
  int dryingRemainingSec = 0;
  int dryingProgressPct = 0;
  bool dryingOverdue = false;
  String dryingStartedLabel;
  String dryingEndsLabel;
  String dryingRemainingLabel;
  uint32_t dryingFetchedAtMs = 0;
};

struct TerminalDryingRow {
  int unitId = 0;
  int materialId = 0;
  String unitNumber;
  String label;
  String materialName;
  String brand;
  String categoryName;
  String colorHex;
  String storageLocation;
  int dryTemp = 0;
  float dryTimeHours = 0.0f;
  int dryingTempC = 0;
  int dryingDurationMin = 0;
  int dryingElapsedSec = 0;
  int dryingRemainingSec = 0;
  int dryingProgressPct = 0;
  bool dryingOverdue = false;
  String dryingStartedLabel;
  String dryingEndsLabel;
  String dryingRemainingLabel;
  uint32_t fetchedAtMs = 0;
};

struct TerminalFreeUnitRow {
  int unitId = 0;
  String unitNumber;
  String materialName;
  String brand;
  String categoryName;
  String colorHex;
  float remainingAmount = 0.0f;
  String unitLabel;
};

struct TerminalOrderSummary {
  int id = 0;
  String orderNumber;
  String title;
  String customerName;
  String status;
  String statusLabel;
  bool isArchived = false;
  String priority;
  String priorityLabel;
  String dueDate;
  String dueIso;
  String dueBucket;
  bool isOverdue = false;
  float grossPrice = 0.0f;
  int positionsCount = 0;
  int donePositionsCount = 0;
  int printingPositionsCount = 0;
  String printHoursText;
  String weightText;
  String deviceName;
  String materialName;
  std::vector<String> deviceNames;
  std::vector<String> materialNames;
};

struct TerminalOrderCounts {
  int all = 0;
  int archived = 0;
  int inquiry = 0;
  int awaitingConfirmation = 0;
  int production = 0;
  int shipping = 0;
  int completed = 0;
  int rejected = 0;
  int cancelled = 0;
};

struct TerminalOrderPosition {
  int positionNumber = 1;
  String title;
  String categoryLabel;
  String status;
  String statusLabel;
  int quantity = 1;
  String deviceName;
  String materialSummary;
  String colorHex;
  std::vector<String> colorHexes;
  String printHoursText;
  String notes;
  String filesSummary;
};

struct TerminalOrderDetail {
  bool valid = false;
  int id = 0;
  String orderNumber;
  String title;
  String customerName;
  String customerContact;
  String sourceLabel;
  String status;
  String statusLabel;
  String priority;
  String priorityLabel;
  String dueDate;
  String createdAtText;
  bool isOverdue = false;
  String printHoursText;
  String weightText;
  String deviceSummary;
  String netTotalText;
  String grossTotalText;
  bool hasThumbnail = false;
  String notes;
  int positionsCount = 0;
  int donePositionsCount = 0;
  std::vector<TerminalOrderPosition> positions;
};

// PSRAM-gepufferter RGB565-Bildcontainer fuer LVGL (Kamera-Snapshot & Auftrags-Thumbnail)
struct TerminalRgb565Image {
  uint8_t *pixels = nullptr;
  uint16_t w = 0;
  uint16_t h = 0;
  int ownerId = 0;
  lv_img_dsc_t dsc;

  TerminalRgb565Image() {
    memset(&dsc, 0, sizeof(dsc));
  }
  void clear() {
    if (pixels) {
      free(pixels);
      pixels = nullptr;
    }
    w = 0;
    h = 0;
    ownerId = 0;
    memset(&dsc, 0, sizeof(dsc));
  }
  void adopt(uint8_t *newBuf, uint16_t nw, uint16_t nh, int id) {
    clear();
    if (!newBuf || nw == 0 || nh == 0) return;
    pixels = newBuf;
    w = nw;
    h = nh;
    ownerId = id;
    dsc.header.always_zero = 0;
    dsc.header.w = nw;
    dsc.header.h = nh;
    dsc.header.cf = LV_IMG_CF_TRUE_COLOR;
    dsc.data_size = (uint32_t)nw * (uint32_t)nh * 2U;
    dsc.data = pixels;
  }
  bool validFor(int id) const {
    return pixels != nullptr && w > 0 && h > 0 && ownerId == id;
  }
};

static TerminalRgb565Image uiDeviceCamImg;
static TerminalRgb565Image uiOrderThumbImg;
static lv_obj_t *imgDeviceCam = nullptr;
static lv_obj_t *lblDeviceCamState = nullptr;
static lv_obj_t *imgOrderThumb = nullptr;
static lv_obj_t *lblOrderThumbState = nullptr;

// ============================================================
// HARDWARE & DISPLAY-ZUSTAND
// ============================================================
ESP_Panel *panel = nullptr;
static lv_disp_draw_buf_t draw_buf;
static lv_color_t *buf1 = nullptr;
static lv_color_t *buf2 = nullptr;

static uint32_t lastActivityMs = 0;
static bool screenIsSleeping = false;
static bool swallowTouchUntilRelease = false;

enum ActiveScreenId : uint8_t {
  SCR_BOOT = 0,
  SCR_WIZARD,
  SCR_HOME,
  SCR_DEVICES,
  SCR_DEVICE_DETAIL,
  SCR_MATERIALS,
  SCR_MATERIAL_UNITS,
  SCR_UNIT_DETAIL,
  SCR_ORDERS,
  SCR_ORDER_DETAIL,
  SCR_TIMELINE,
  SCR_PRODUCTION_LIST,
  SCR_TODOS,
  SCR_NFC_ASSIGN,
  SCR_NFC,
  SCR_SETTINGS
};
static ActiveScreenId activeScreen = SCR_BOOT;

// ============================================================
// ASYNCHRONER NETZWERK-WORKER (Core 0 -> UI Core 1)
// ============================================================
enum NetJobType : uint8_t {
  NET_JOB_NONE = 0,
  NET_JOB_BOOT_CHECK,
  NET_JOB_WIFI_CONNECT,
  NET_JOB_BACKEND_TEST,
  NET_JOB_PAIR_TERMINAL,
  NET_JOB_WIFI_SCAN,
  NET_JOB_SILENT_RECONNECT,
  NET_JOB_FETCH_DEVICES,
  NET_JOB_FETCH_DEVICE_DETAIL,
  NET_JOB_FETCH_DEVICE_CAMERA,
  NET_JOB_FETCH_MATERIALS,
  NET_JOB_FETCH_DRYING,
  NET_JOB_FETCH_MATERIAL_UNITS,
  NET_JOB_FETCH_UNIT_DETAIL,
  NET_JOB_FETCH_ORDERS,
  NET_JOB_FETCH_ORDER_DETAIL,
  NET_JOB_FETCH_ORDER_THUMBNAIL,
  NET_JOB_FETCH_PRODUCTION,
  NET_JOB_DISPLAY_START_JOB,
  NET_JOB_DISPLAY_SETUP_JOB,
  NET_JOB_FETCH_TODOS,
  NET_JOB_NFC_LOOKUP,
  NET_JOB_UNIT_ACTION,
  NET_JOB_OTA_CHECK,
  NET_JOB_OTA_INSTALL
};

enum StatusTone : uint8_t {
  TONE_MUTED = 0,
  TONE_GREEN,
  TONE_AMBER,
  TONE_RED
};

struct DisplayRestBlock {
  int64_t startMs = 0;
  int64_t endMs = 0;
};

struct DisplayDeviceRow {
  int id = 0;
  String name = "";
  String category = "";
  String status = "offline";
  String statusLabel = "Offline";
  String activeJobId = "";
  bool hasCamera = false;
  bool capLeveling = false;
  bool capFlowCal = false;
  bool capTimelapse = false;
};

struct DisplayJobRow {
  String id = "";
  int orderId = 0;
  String fileId = "";
  String orderNumber = "";
  String title = "";
  int deviceId = 0;
  String deviceName = "";
  bool isExternal = false;
  int64_t startMs = 0;
  int64_t endMs = 0;
  String etaLabel = "";
  int progressPercent = 0;
  String visualState = "planned";
  bool autoShifted = false;
  int shiftedByMinutes = 0;
  bool isStartDelayed = false;
  int startDelayMinutes = 0;
  int setupMinutes = 0;
  int durationMinutes = 0;
  float weightGrams = 0.0f;
  std::vector<String> warnings;
  String availableAction = "none";
  String filterBucket = "ready";
  bool hasCamera = false;
  bool capLeveling = false;
  bool capFlowCal = false;
  bool capTimelapse = false;
};

struct DisplayAlertRow {
  String jobId = "";
  String orderNumber = "";
  String deviceName = "";
  String severity = "warning";
  String type = "";
  String message = "";
};

struct DisplayProductionState {
  bool valid = false;
  int64_t serverTimeMs = 0;
  int64_t windowStartMs = 0;
  int64_t windowEndMs = 0;
  std::vector<DisplayRestBlock> restBlocks;
  std::vector<DisplayDeviceRow> devices;
  std::vector<DisplayJobRow> timelineJobs;
  std::vector<DisplayJobRow> productionList;
  std::vector<DisplayAlertRow> alerts;
  uint32_t updatedMs = 0;
  String error = "";
  bool hasActiveJob = false;
};

struct DisplayTodoItem {
  String id = "";
  String kind = "";       // "setup", "maintenance", "repair"
  String severity = "info"; // "critical", "warning", "info"
  String statusLabel = "";
  String title = "";
  String subtitle = "";
  int deviceId = 0;
  String deviceName = "";
  int orderId = 0;
  String orderNumber = "";
  String dueLabel = "";
  String details = "";
  bool isActive = true;
};

struct DisplayTodosState {
  bool valid = false;
  bool ordersPluginEnabled = true;
  bool maintenancePluginEnabled = true;
  int setupCount = 0;
  int maintenanceCount = 0;
  int repairActiveCount = 0;
  int repairHistoryCount = 0;
  int totalActiveCount = 0;
  bool hasActive = false;
  bool hasCritical = false;
  std::vector<DisplayTodoItem> setup;
  std::vector<DisplayTodoItem> maintenance;
  std::vector<DisplayTodoItem> repairs;
  uint32_t updatedMs = 0;
  String error = "";
};

struct NetSharedState {
  SemaphoreHandle_t mtx = nullptr;
  bool busy = false;
  bool dirty = false;
  bool scanReady = false;
  bool pairCompleted = false;
  bool devicesReady = false;
  bool deviceDetailReady = false;
  bool deviceCamReady = false;
  bool materialsReady = false;
  bool dryingReady = false;
  bool materialUnitsReady = false;
  bool unitDetailReady = false;
  bool ordersReady = false;
  bool orderDetailReady = false;
  bool orderThumbReady = false;
  bool displayProdReady = false;
  bool displayActionReady = false;
  bool displayActionOk = false;
  String displayActionMsg = "";
  bool todosReady = false;
  bool nfcLookupReady = false;
  bool unitActionReady = false;

  // Aktiver + nachgelagerter Job (verhindert, dass Klicks waehrend eines laufenden Requests verschluckt werden!)
  TerminalConfig jobCfg;
  NetJobType pendingJob = NET_JOB_NONE;
  String jobPairingCode = "";
  int jobDeviceId = 0;

  bool hasQueuedJob = false;
  TerminalConfig queuedCfg;
  NetJobType queuedJob = NET_JOB_NONE;
  String queuedPairingCode = "";
  int queuedDeviceId = 0;
  bool queuedUpdateSettingsLabel = false;

  // Rueckmeldungen an die UI
  String settingsStatus = "";
  StatusTone settingsTone = TONE_MUTED;
  bool updateSettingsLabel = false;

  bool lastBackendOk = false;
  String pairedTokenResult = "";
  String pairedNameResult = "";

  // Geräteliste & Detail-Ergebnisse
  String devicesError = "";
  std::vector<TerminalDeviceSummary> devices;
  uint32_t devicesUpdatedMs = 0;

  String detailError = "";
  TerminalDeviceDetail detail;

  // Kamera-Snapshot & Auftrags-Thumbnail (PSRAM-Transfer Worker -> UI)
  int deviceCamId = 0;
  uint8_t *deviceCamBuf = nullptr;
  uint16_t deviceCamW = 0;
  uint16_t deviceCamH = 0;
  String deviceCamError = "";

  int orderThumbId = 0;
  uint8_t *orderThumbBuf = nullptr;
  uint16_t orderThumbW = 0;
  uint16_t orderThumbH = 0;
  String orderThumbError = "";

  // Material-, Spulen- & NFC-Ergebnisse
  String materialsError = "";
  std::vector<TerminalMaterialSummary> materials;
  int materialsTotalCount = 0;
  int materialsLowCount = 0;
  int materialsDryingCount = 0;
  uint32_t materialsUpdatedMs = 0;

  String dryingError = "";
  std::vector<TerminalDryingRow> dryingItems;
  int dryingOverdueCount = 0;
  uint32_t dryingUpdatedMs = 0;

  String materialUnitsError = "";
  TerminalMaterialUnitsView materialUnits;

  String unitDetailError = "";
  TerminalUnitDetail unitDetail;

  // Aufträge & Detail-Ergebnisse
  String ordersError = "";
  std::vector<TerminalOrderSummary> orders;
  TerminalOrderCounts ordersCounts;
  bool ordersArchivedLoaded = false;
  uint32_t ordersUpdatedMs = 0;

  String orderDetailError = "";
  TerminalOrderDetail orderDetail;

  // Thin-Client Fertigungs-Timeline, Fertigungsliste & ToDos
  DisplayProductionState displayProd;
  DisplayTodosState displayTodos;

  bool nfcLookupFound = false;
  String nfcLookupUid = "";
  String nfcLookupError = "";
  bool nfcLookupCanWrite = false;
  std::vector<TerminalFreeUnitRow> nfcFreeUnits;

  bool unitActionOk = false;
  bool unitActionDeleted = false;
  String unitActionMessage = "";

  // WLAN-Scan
  std::vector<String> scannedSsids;
  std::vector<String> scannedLabels;

  // OTA-Update-Status
  bool otaDirty = false;
  bool otaBusy = false;
  bool otaOverlayVisible = false;
  bool otaUpdateAvailable = false;
  int otaProgressPct = 0;
  String otaLatestVersion = "";
  String otaReleaseNotes = "";
  uint32_t otaSizeBytes = 0;
  String otaStatusText = "Noch nicht geprüft.";
  StatusTone otaTone = TONE_MUTED;

  // Boot-Systemcheck-Status
  bool bootCheckDone = false;
  uint8_t bootWifiState = 0;    // 0=pruefe, 1=ok, 2=warn, 3=fehler
  String bootWifiText = "Prüfe WLAN-Konfiguration...";
  uint8_t bootBackendState = 0; // 0=wartet/pruefe, 1=ok, 2=warn, 3=fehler
  String bootBackendText = "Warte auf WLAN...";
  uint8_t bootDataState = 0;    // 0=wartet/pruefe, 1=ok, 2=warn, 3=fehler
  String bootDataText = "Warte auf ForgeBase...";
};

static NetSharedState netState;

// ============================================================
// ASYNCHRONER NFC-WORKER (PN532 auf UART2 / Serial0, Core 0)
// ============================================================
struct NfcSharedState {
  SemaphoreHandle_t mtx = nullptr;
  bool dirty = false;
  bool reinitRequested = false;

  bool readerReady = false;
  String readerInfo = "Initialisiere PN532 auf UART2 (GPIO 43/44)...";

  bool hasTag = false;
  bool cardOnReader = false;
  uint32_t scanCount = 0;
  uint32_t lastScanMs = 0;
  PN532TagInfo lastTag;
};

static NfcSharedState nfcState;
static PN532Uart pn532(Serial0);

// ============================================================
// UI-ELEMENTE (Referenzen)
// ============================================================
static lv_obj_t *scrBoot = nullptr;
static lv_obj_t *scrWizard = nullptr;
static lv_obj_t *scrHome = nullptr;
static lv_obj_t *scrDevices = nullptr;
static lv_obj_t *scrDeviceDetail = nullptr;
static lv_obj_t *scrMaterials = nullptr;
static lv_obj_t *scrMaterialUnits = nullptr;
static lv_obj_t *scrUnitDetail = nullptr;
static lv_obj_t *scrOrders = nullptr;
static lv_obj_t *scrOrderDetail = nullptr;
static lv_obj_t *scrTimeline = nullptr;
static lv_obj_t *scrProdList = nullptr;
static lv_obj_t *scrTodos = nullptr;
static lv_obj_t *scrNfcAssign = nullptr;
static lv_obj_t *scrNfc = nullptr;
static lv_obj_t *scrSettings = nullptr;

// Home Header-Pills, Power-Button & Kachel-Untertitel
static lv_obj_t *btnHomePower = nullptr;
static lv_obj_t *powerModal = nullptr;
static uint32_t pendingRestartAtMs = 0;
static lv_obj_t *pillNfc = nullptr;
static lv_obj_t *lblNfcBadge = nullptr;
static lv_obj_t *pillWifi = nullptr;
static lv_obj_t *lblWifiBadge = nullptr;
static lv_obj_t *pillBackend = nullptr;
static lv_obj_t *lblBackendBadge = nullptr;
static lv_obj_t *lblTileDevicesSub = nullptr;
static lv_obj_t *lblTileMaterialSub = nullptr;
static lv_obj_t *lblTileOrdersSub = nullptr;
static lv_obj_t *lblTileTimelineSub = nullptr;
static lv_obj_t *dotTileTimelineAlert = nullptr;
static lv_obj_t *lblTileTodosSub = nullptr;
static lv_obj_t *badgeTileTodosAlert = nullptr;
static lv_obj_t *lblTileTodosAlert = nullptr;
static lv_obj_t *lblTileNfcSub = nullptr;
static lv_obj_t *lblHomeFooter = nullptr;

enum MaterialFilterMode : uint8_t {
  MAT_FILTER_ALL = 0,
  MAT_FILTER_LOW = 1,
  MAT_FILTER_DRYING = 2
};

// Material-, Spulen- & NFC-Zuweisung UI
static lv_obj_t *lblMaterialsStatus = nullptr;
static lv_obj_t *contMaterialsList = nullptr;
static lv_obj_t *btnMatFilterAll = nullptr;
static lv_obj_t *btnMatFilterLow = nullptr;
static lv_obj_t *btnMatFilterDrying = nullptr;
static MaterialFilterMode materialFilterMode = MAT_FILTER_ALL;
static std::vector<TerminalMaterialSummary> uiMaterials;
static std::vector<TerminalDryingRow> uiDryingItems;
static std::vector<lv_obj_t *> dryingCardRemainLbls;
static std::vector<lv_obj_t *> dryingCardBars;

// Live-Trocknungs-Elemente auf Spulen-Detail & Modal
static lv_obj_t *unitDryingCountdownLbl = nullptr;
static lv_obj_t *unitDryingBar = nullptr;
static int dryingModalDurMin = 240;
static int dryingModalTempC = 55;
static lv_obj_t *dryingModalDurLbl = nullptr;
static lv_obj_t *dryingModalTempLbl = nullptr;
static lv_obj_t *dryingModalStartBtnLbl = nullptr;

static lv_obj_t *lblMatUnitsTitle = nullptr;
static lv_obj_t *contMatUnitsList = nullptr;
static std::vector<TerminalMaterialUnitRow> uiMatUnits;
static int selectedMaterialId = 0;

static lv_obj_t *lblUnitDetailTitle = nullptr;
static lv_obj_t *lblUnitActionFeedback = nullptr;
static lv_obj_t *contUnitDetailBody = nullptr;
static lv_obj_t *unitModalOverlay = nullptr;
static lv_obj_t *unitWeightTa = nullptr;
static lv_obj_t *unitWeightKb = nullptr;
static int selectedUnitId = 0;
static ActiveScreenId unitDetailBackTarget = SCR_MATERIALS;
static TerminalUnitDetail uiUnitDetail;

static lv_obj_t *lblNfcAssignTitle = nullptr;
static lv_obj_t *contNfcAssignBody = nullptr;
static String pendingAssignNfcUid = "";
static std::vector<TerminalFreeUnitRow> uiFreeUnits;

// Hintergrund-NFC-Toast auf lv_layer_top()
static lv_obj_t *nfcToastBox = nullptr;
static lv_obj_t *nfcToastLbl = nullptr;
static uint32_t nfcToastHideAtMs = 0;
static uint32_t lastHandledNfcScanCount = 0;

// Geräteliste UI
static lv_obj_t *lblDevicesStatus = nullptr;
static lv_obj_t *ddDeviceSort = nullptr;
static lv_obj_t *contDevicesList = nullptr;
static uint32_t lastDevicesAutoRefreshMs = 0;
static int selectedDeviceId = 0;
static std::vector<TerminalDeviceSummary> uiDevices;

// Boot-Systemcheck UI
static lv_obj_t *bootBar = nullptr;
static lv_obj_t *bootFooterLbl = nullptr;
static lv_obj_t *bootBtnSkip = nullptr;
static lv_obj_t *bootRowIcon[4] = {nullptr, nullptr, nullptr, nullptr};
static lv_obj_t *bootRowText[4] = {nullptr, nullptr, nullptr, nullptr};
static lv_obj_t *bootDataSummaryLbl = nullptr;
static uint32_t bootStartedMs = 0;
static uint32_t bootFinishedAtMs = 0;

// Ersteinrichtungs-Assistent (Wizard) UI
static uint8_t wizStep = 0;
static lv_obj_t *wizStepBadge[4] = {nullptr, nullptr, nullptr, nullptr};
static lv_obj_t *wizStepPanel[4] = {nullptr, nullptr, nullptr, nullptr};
static lv_obj_t *wizBtnBack = nullptr;
static lv_obj_t *wizLblBack = nullptr;
static lv_obj_t *wizBtnNext = nullptr;
static lv_obj_t *wizLblNext = nullptr;
static lv_obj_t *wizDdTheme = nullptr;
static lv_obj_t *wizDdRotation = nullptr;
static lv_obj_t *wizTaSsid = nullptr;
static lv_obj_t *wizTaPass = nullptr;
static lv_obj_t *wizCbHiddenWifi = nullptr;
static lv_obj_t *wizLblWifiStatus = nullptr;
static lv_obj_t *wizTaHost = nullptr;
static lv_obj_t *wizTaPort = nullptr;
static lv_obj_t *wizTaPairCode = nullptr;
static lv_obj_t *wizLblPairStatus = nullptr;
static lv_obj_t *wizLblSummary = nullptr;

// Gerätedetail UI
static lv_obj_t *lblDetailTitle = nullptr;
static lv_obj_t *lblDetailStatus = nullptr;
static lv_obj_t *contDetailBody = nullptr;

// Aufträge UI
static lv_obj_t *lblOrdersStatus = nullptr;
static lv_obj_t *contOrdersList = nullptr;
static uint32_t lastOrdersAutoRefreshMs = 0;
static int selectedOrderId = 0;
static std::vector<TerminalOrderSummary> uiOrders;

// Auftragsdetail UI
static lv_obj_t *lblOrderDetailTitle = nullptr;
static lv_obj_t *lblOrderDetailStatus = nullptr;
static lv_obj_t *contOrderDetailBody = nullptr;

// NFC-Screen UI
static lv_obj_t *lblNfcReaderInfo = nullptr;
static lv_obj_t *boxNfcTag = nullptr;
static lv_obj_t *lblNfcUid = nullptr;
static lv_obj_t *lblNfcMeta = nullptr;
static lv_obj_t *lblNfcExtra = nullptr;

// Settings UI
static lv_obj_t *taSsid = nullptr;
static lv_obj_t *taPass = nullptr;
static lv_obj_t *cbHiddenWifi = nullptr;
static lv_obj_t *taHost = nullptr;
static lv_obj_t *taPort = nullptr;
static lv_obj_t *taPairCode = nullptr;
static lv_obj_t *lblPairInfo = nullptr;
static lv_obj_t *ddSleepDelay = nullptr;
static lv_obj_t *ddWifiPower = nullptr;
static lv_obj_t *ddAutoRefresh = nullptr;
static lv_obj_t *ddThemeMode = nullptr;
static lv_obj_t *ddRotation = nullptr;
static lv_obj_t *sliderBrightness = nullptr;
static lv_obj_t *lblBrightnessVal = nullptr;
static lv_obj_t *lblSettingsStatus = nullptr;
static lv_obj_t *lblOtaCurrent = nullptr;
static lv_obj_t *lblOtaLatest = nullptr;
static lv_obj_t *lblOtaStatus = nullptr;
static lv_obj_t *lblOtaNotes = nullptr;
static lv_obj_t *barOtaProgress = nullptr;
static lv_obj_t *btnOtaCheck = nullptr;
static lv_obj_t *btnOtaInstall = nullptr;
static lv_obj_t *otaOverlay = nullptr;
static lv_obj_t *otaOverlayTitle = nullptr;
static lv_obj_t *otaOverlayBar = nullptr;
static lv_obj_t *otaOverlayPct = nullptr;
static lv_obj_t *otaOverlayMsg = nullptr;
static uint8_t g_dimLevel = 12; // 0..12 (12 = 100%, Zero-Lag IRAM RGB565 Dimmer)
static bool g_rotate180 = false;
static volatile bool g_otaFlashing = false;
static bool pendingThemeRebuild = false;

// Vollbild-Eingabe-Editor (QWERTZ)
static lv_obj_t *editorOverlay = nullptr;
static lv_obj_t *editorTitleLbl = nullptr;
static lv_obj_t *editorTa = nullptr;
static lv_obj_t *editorKb = nullptr;
static lv_obj_t *editorBtnTogglePass = nullptr;
static lv_obj_t *editorLblTogglePass = nullptr;
static lv_obj_t *editorTargetTa = nullptr;

// WLAN-Scan-Auswahl-Overlay
static lv_obj_t *wifiScanModal = nullptr;
static std::vector<String> uiScannedSsids;

// Deutsches QWERTZ-Tastaturlayout
#define FB_KB_BTN(w) (LV_BTNMATRIX_CTRL_POPOVER | (w))

static const char *qwertz_kb_map_lc[] = {
  "1#", "q", "w", "e", "r", "t", "z", "u", "i", "o", "p", LV_SYMBOL_BACKSPACE, "\n",
  "ABC", "a", "s", "d", "f", "g", "h", "j", "k", "l", LV_SYMBOL_NEW_LINE, "\n",
  "_", "-", "y", "x", "c", "v", "b", "n", "m", ".", ",", ":", "\n",
  LV_SYMBOL_KEYBOARD, LV_SYMBOL_LEFT, " ", LV_SYMBOL_RIGHT, LV_SYMBOL_OK, ""
};

static const char *qwertz_kb_map_uc[] = {
  "1#", "Q", "W", "E", "R", "T", "Z", "U", "I", "O", "P", LV_SYMBOL_BACKSPACE, "\n",
  "abc", "A", "S", "D", "F", "G", "H", "J", "K", "L", LV_SYMBOL_NEW_LINE, "\n",
  "_", "-", "Y", "X", "C", "V", "B", "N", "M", ".", ",", ":", "\n",
  LV_SYMBOL_KEYBOARD, LV_SYMBOL_LEFT, " ", LV_SYMBOL_RIGHT, LV_SYMBOL_OK, ""
};

static const lv_btnmatrix_ctrl_t qwertz_kb_ctrl_map[] = {
  LV_KEYBOARD_CTRL_BTN_FLAGS | 5, FB_KB_BTN(4), FB_KB_BTN(4), FB_KB_BTN(4), FB_KB_BTN(4), FB_KB_BTN(4), FB_KB_BTN(4), FB_KB_BTN(4), FB_KB_BTN(4), FB_KB_BTN(4), FB_KB_BTN(4), LV_BTNMATRIX_CTRL_CHECKED | 7,
  LV_KEYBOARD_CTRL_BTN_FLAGS | 6, FB_KB_BTN(3), FB_KB_BTN(3), FB_KB_BTN(3), FB_KB_BTN(3), FB_KB_BTN(3), FB_KB_BTN(3), FB_KB_BTN(3), FB_KB_BTN(3), FB_KB_BTN(3), LV_BTNMATRIX_CTRL_CHECKED | 7,
  LV_BTNMATRIX_CTRL_CHECKED | FB_KB_BTN(1), LV_BTNMATRIX_CTRL_CHECKED | FB_KB_BTN(1), FB_KB_BTN(1), FB_KB_BTN(1), FB_KB_BTN(1), FB_KB_BTN(1), FB_KB_BTN(1), FB_KB_BTN(1), FB_KB_BTN(1), LV_BTNMATRIX_CTRL_CHECKED | FB_KB_BTN(1), LV_BTNMATRIX_CTRL_CHECKED | FB_KB_BTN(1), LV_BTNMATRIX_CTRL_CHECKED | FB_KB_BTN(1),
  LV_KEYBOARD_CTRL_BTN_FLAGS | 2, LV_BTNMATRIX_CTRL_CHECKED | 2, 6, LV_BTNMATRIX_CTRL_CHECKED | 2, LV_KEYBOARD_CTRL_BTN_FLAGS | 2
};

// ============================================================
// HILFSFUNKTIONEN (FARBEN, UMLAUTE FUER LVGL-ASCII-FONT)
// ============================================================
static lv_color_t toneToColor(StatusTone t) {
  switch (t) {
    case TONE_GREEN: return COL_GREEN;
    case TONE_AMBER: return COL_AMBER;
    case TONE_RED:   return COL_RED;
    default:         return COL_MUTED;
  }
}

// Behaelt echte deutsche Umlaute & Sonderzeichen (ueber fb_font_de_* gerendert!)
static String toLvglText(const String &src) {
  return src;
}

static lv_color_t parseHexColor(const String &hexStr, lv_color_t fallback) {
  String s = hexStr;
  s.trim();
  if (s.startsWith("#")) s = s.substring(1);
  if (s.length() != 6) return fallback;
  uint32_t val = (uint32_t)strtoul(s.c_str(), nullptr, 16);
  return lv_color_hex(val);
}

static lv_color_t contrastTextForHex(const String &hexStr) {
  String s = hexStr;
  s.trim();
  if (s.startsWith("#")) s = s.substring(1);
  if (s.length() != 6) return lv_color_hex(0xFFFFFF);
  uint32_t val = (uint32_t)strtoul(s.c_str(), nullptr, 16);
  uint8_t r = (val >> 16) & 0xFF;
  uint8_t g = (val >> 8) & 0xFF;
  uint8_t b = val & 0xFF;
  uint32_t lum = ((uint32_t)r * 299U + (uint32_t)g * 587U + (uint32_t)b * 114U) / 1000U;
  return (lum > 145U) ? lv_color_hex(0x0F172A) : lv_color_hex(0xFFFFFF);
}

static lv_color_t liveStatusColor(const String &mode) {
  if (mode == "printing")    return COL_BLUE;
  if (mode == "idle" || mode == "finished") return COL_GREEN;
  if (mode == "paused" || mode == "maintenance") return COL_AMBER;
  if (mode == "aborted" || mode == "broken") return COL_RED;
  return COL_MUTED;
}

static String masterStatusLabel(const String &st) {
  if (st == "active")      return "Aktiv";
  if (st == "maintenance") return "Wartung";
  if (st == "broken")      return "Defekt";
  if (st == "inactive")    return "Inaktiv";
  return st;
}

static String formatAutoRefreshLabel(uint16_t sec) {
  if (sec == 0) return "Manuell";
  if (sec < 60) return String(sec) + "s";
  return String(sec / 60) + "m";
}

// ============================================================
// EINSTELLUNGEN LADEN / SPEICHERN (NVS / Preferences)
// ============================================================
void loadConfig() {
  prefs.begin("forgebase", true);
  cfg.wifiSsid       = prefs.getString("wifi_ssid", "");
  cfg.wifiPass       = prefs.getString("wifi_pass", "");
  cfg.wifiHidden     = prefs.getBool("wifi_hidden", false);
  cfg.fbHost         = prefs.getString("fb_host", "192.168.178.10");
  cfg.fbPort         = prefs.getUShort("fb_port", 8090);
  cfg.fbToken        = prefs.getString("fb_token", "");
  cfg.fbTerminalName = prefs.getString("fb_tname", "");
  cfg.screenOffSec   = prefs.getUShort("sleep_sec", 120);
  cfg.wifiPowerMode  = prefs.getUChar("wifi_pm", 0);
  cfg.autoRefreshSec = prefs.getUShort("auto_ref", 30);
  cfg.lightMode      = prefs.getBool("light_mode", false);
  cfg.brightnessPct  = prefs.getUChar("bright_pct", 100);
  if (cfg.brightnessPct < 25 || cfg.brightnessPct > 100) cfg.brightnessPct = 100;
  cfg.rotate180      = prefs.getBool("rot_180", false);
  cfg.deviceSortMode = prefs.getUChar("dev_sort", 0);
  if (cfg.deviceSortMode > 4) cfg.deviceSortMode = 0;
  cfg.setupDone      = prefs.getBool("setup_done", false);
  // Bestehende gekoppelte Geraete nach OTA nicht ungewollt in den Erst-Assistenten schicken
  if (!cfg.setupDone && cfg.wifiSsid.length() > 0 && cfg.fbToken.length() > 0) {
    cfg.setupDone = true;
  }
  prefs.end();
}

static void resyncRgbDisplay() {
  if (panel && panel->getLcd() && panel->getLcd()->getHandle()) {
    esp_lcd_rgb_panel_restart(panel->getLcd()->getHandle());
  }
}

void saveConfig() {
  bool changed = false;
  prefs.begin("forgebase", false);
  if (prefs.getString("wifi_ssid", "") != cfg.wifiSsid)           { prefs.putString("wifi_ssid", cfg.wifiSsid); changed = true; }
  if (prefs.getString("wifi_pass", "") != cfg.wifiPass)           { prefs.putString("wifi_pass", cfg.wifiPass); changed = true; }
  if (prefs.getBool("wifi_hidden", false) != cfg.wifiHidden)      { prefs.putBool("wifi_hidden", cfg.wifiHidden); changed = true; }
  if (prefs.getString("fb_host", "") != cfg.fbHost)               { prefs.putString("fb_host", cfg.fbHost); changed = true; }
  if (prefs.getUShort("fb_port", 0) != cfg.fbPort)                { prefs.putUShort("fb_port", cfg.fbPort); changed = true; }
  if (prefs.getString("fb_token", "") != cfg.fbToken)             { prefs.putString("fb_token", cfg.fbToken); changed = true; }
  if (prefs.getString("fb_tname", "") != cfg.fbTerminalName)      { prefs.putString("fb_tname", cfg.fbTerminalName); changed = true; }
  if (prefs.getUShort("sleep_sec", 999) != cfg.screenOffSec)      { prefs.putUShort("sleep_sec", cfg.screenOffSec); changed = true; }
  if (prefs.getUChar("wifi_pm", 99) != cfg.wifiPowerMode)         { prefs.putUChar("wifi_pm", cfg.wifiPowerMode); changed = true; }
  if (prefs.getUShort("auto_ref", 999) != cfg.autoRefreshSec)     { prefs.putUShort("auto_ref", cfg.autoRefreshSec); changed = true; }
  if (prefs.getBool("light_mode", false) != cfg.lightMode)        { prefs.putBool("light_mode", cfg.lightMode); changed = true; }
  if (prefs.getUChar("bright_pct", 255) != cfg.brightnessPct)     { prefs.putUChar("bright_pct", cfg.brightnessPct); changed = true; }
  if (prefs.getBool("rot_180", false) != cfg.rotate180)           { prefs.putBool("rot_180", cfg.rotate180); changed = true; }
  if (prefs.getUChar("dev_sort", 99) != cfg.deviceSortMode)       { prefs.putUChar("dev_sort", cfg.deviceSortMode); changed = true; }
  if (prefs.getBool("setup_done", false) != cfg.setupDone)        { prefs.putBool("setup_done", cfg.setupDone); changed = true; }
  prefs.end();
  if (changed) {
    resyncRgbDisplay();
  }
}

static void applyRotation180(bool rot) {
  if (rot != g_rotate180) {
    g_rotate180 = rot;
    if (lv_scr_act()) lv_obj_invalidate(lv_scr_act());
    if (lv_layer_top()) lv_obj_invalidate(lv_layer_top());
  }
}

static uint8_t pctToDimLevel(uint8_t pct) {
  if (pct < 25) pct = 25;
  if (pct >= 100) return 12;
  uint8_t lvl = (uint8_t)(((uint16_t)(pct - 25) * 12 + 37) / 75);
  if (lvl > 11) lvl = 11;
  return lvl;
}

static void applyBrightnessOverlay(uint8_t pct) {
  uint8_t newLevel = pctToDimLevel(pct);
  if (newLevel != g_dimLevel) {
    g_dimLevel = newLevel;
    if (lv_scr_act()) lv_obj_invalidate(lv_scr_act());
    if (lv_layer_top()) lv_obj_invalidate(lv_layer_top());
  }
}

// ============================================================
// VORWAERTSDEKLARATIONEN
// ============================================================
bool enqueueNetJob(NetJobType job, bool updateSettingsUi, const String &pairCode = "", int deviceId = 0);
void updateHomeStatusUI();
void updateNfcUI();
static void updateOtaUI();
void renderDevicesListUI();
void renderDeviceDetailUI();
void renderMaterialsListUI();
void renderMaterialUnitsUI();
void renderUnitDetailUI();
void renderOrdersListUI();
void renderOrderDetailUI();
void renderNfcAssignUI();
void openSettingsScreen(uint16_t tabIndex = 0);
void openDevicesScreen();
void openDeviceDetailScreen(int deviceId, const String &initialTitle);
void openMaterialsScreen();
void openMaterialUnitsScreen(int materialId, const String &initialTitle);
void openUnitDetailScreen(int unitId, const String &initialTitle, ActiveScreenId backTarget);
void openOrdersScreen();
void openOrderDetailScreen(int orderId, const String &initialTitle);
void openTimelineScreen();
void openProdListScreen();
static void buildTimelineScreen();
static void buildProdListScreen();
static void renderTimelineUI(bool forceScrollNow = false);
static void renderProdListUI();
static void updateDisplayAlertBadges();
static void openDisplayJobModal(const DisplayJobRow &job);
static void closeDisplayJobModal();
static void workerFetchDisplayProduction(const TerminalConfig &c);
static void workerDisplayJobAction(const TerminalConfig &c, bool isStart, const String &payload);
static void workerFetchDisplayTodos(const TerminalConfig &c);
void openTodosScreen();
static void buildTodosScreen();
static void renderTodosUI();
static void closeOrderFilterModal();
void openNfcAssignScreen();
void openNfcScreen();
void openHomeScreen();
void openBootScreen();
void openWizardScreen(uint8_t step = 0);
static void updateBootScreenUI();
static void refreshWizardSummary();
void showNfcToast(const String &msg, lv_color_t accentCol, uint32_t durationMs = 2500);

// ============================================================
// DISPLAY-BACKLIGHT & STANDBY (ENERGIESPAREN)
// ============================================================
void setBacklight(bool on) {
  if (!panel) return;
  auto *bl = panel->getBacklight();
  if (bl) {
    if (on) bl->on();
    else bl->off();
    return;
  }
  auto *exp = panel->getExpander();
  if (exp) {
    exp->digitalWrite(2, on ? HIGH : LOW);
  }
}

void wakeScreen() {
  lastActivityMs = millis();
  if (screenIsSleeping) {
    screenIsSleeping = false;
    resyncRgbDisplay();
    setBacklight(true);
    if (WiFi.getMode() != WIFI_OFF) {
      WiFi.setSleep(false);
      esp_wifi_set_ps(WIFI_PS_NONE);
    }
    if (cfg.wifiPowerMode == 1 && cfg.wifiSsid.length() > 0 && WiFi.status() != WL_CONNECTED) {
      enqueueNetJob(NET_JOB_SILENT_RECONNECT, false);
    }
  }
}

void enterScreenSleep() {
  if (screenIsSleeping) return;
  screenIsSleeping = true;
  setBacklight(false);
  if (cfg.wifiPowerMode == 1) {
    WiFi.disconnect(true, false);
    WiFi.mode(WIFI_OFF);
  } else {
    if (WiFi.getMode() != WIFI_OFF) {
      esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    }
  }
}

// ============================================================
// LVGL DISPLAY & TOUCH CALLBACKS
// ============================================================
// Ultrafaster 2-Pixel-SWAR RGB565-Dimmer direkt im IRAM (kein LVGL-Alpha-Overlay-Lag!)
static void IRAM_ATTR dimRgb565Buffer(uint16_t *px, uint32_t count, uint8_t level) {
  if (level >= 12 || count == 0) return;
  uint32_t *p32 = (uint32_t *)px;
  uint32_t pairs = count >> 1;

  #define FB_DIM_LOOP32(EXPR)                                    \
    do {                                                         \
      for (uint32_t i = 0; i < pairs; i++) {                     \
        uint32_t p = p32[i];                                     \
        p32[i] = (EXPR);                                         \
      }                                                          \
      if (count & 1U) {                                          \
        uint32_t p = px[count - 1];                              \
        px[count - 1] = (uint16_t)(EXPR);                        \
      }                                                          \
    } while (0)

  switch (level) {
    case 0:  FB_DIM_LOOP32(((p >> 2) & 0x39E739E7U)); break;                                          // ~25%
    case 1:  FB_DIM_LOOP32((((p >> 2) & 0x39E739E7U) + ((p >> 4) & 0x08610861U))); break;             // ~31%
    case 2:  FB_DIM_LOOP32((((p >> 1) & 0x7BEF7BEFU) - ((p >> 3) & 0x18E318E3U))); break;             // ~38%
    case 3:  FB_DIM_LOOP32((((p >> 1) & 0x7BEF7BEFU) - ((p >> 4) & 0x08610861U))); break;             // ~44%
    case 4:  FB_DIM_LOOP32(((p >> 1) & 0x7BEF7BEFU)); break;                                          // ~50%
    case 5:  FB_DIM_LOOP32((((p >> 1) & 0x7BEF7BEFU) + ((p >> 4) & 0x08610861U))); break;             // ~56%
    case 6:  FB_DIM_LOOP32((((p >> 1) & 0x7BEF7BEFU) + ((p >> 3) & 0x18E318E3U))); break;             // ~63%
    case 7:  FB_DIM_LOOP32((p - ((p >> 2) & 0x39E739E7U) - ((p >> 4) & 0x08610861U))); break;         // ~69%
    case 8:  FB_DIM_LOOP32((p - ((p >> 2) & 0x39E739E7U))); break;                                    // ~75%
    case 9:  FB_DIM_LOOP32((p - ((p >> 3) & 0x18E318E3U) - ((p >> 4) & 0x08610861U))); break;         // ~81%
    case 10: FB_DIM_LOOP32((p - ((p >> 3) & 0x18E318E3U))); break;                                    // ~88%
    case 11: FB_DIM_LOOP32((p - ((p >> 4) & 0x08610861U))); break;                                    // ~94%
    default: break;
  }

  #undef FB_DIM_LOOP32
}

// Ultrafaste 180-Grad-Drehung in-place im internen SRAM (32-Bit 2-Pixel-Swap, ~1,5 ms fuer Vollbild!)
static void IRAM_ATTR reverseRgb565Buffer180(uint16_t *px, uint32_t count) {
  if (count <= 1) return;
  if ((count & 1U) == 0U && (((uintptr_t)px & 3U) == 0U)) {
    uint32_t *lo = (uint32_t *)px;
    uint32_t *hi = lo + (count >> 1) - 1;
    while (lo < hi) {
      uint32_t a = *lo;
      uint32_t b = *hi;
      *lo++ = (b << 16) | (b >> 16);
      *hi-- = (a << 16) | (a >> 16);
    }
    if (lo == hi) {
      uint32_t m = *lo;
      *lo = (m << 16) | (m >> 16);
    }
    return;
  }
  uint16_t *lo = px;
  uint16_t *hi = px + count - 1;
  while (lo < hi) {
    uint16_t tmp = *lo;
    *lo++ = *hi;
    *hi-- = tmp;
  }
}

void my_disp_flush(lv_disp_drv_t *disp, const lv_area_t *area, lv_color_t *color_p) {
  if (panel && panel->getLcd()) {
    uint16_t w = (uint16_t)(area->x2 - area->x1 + 1);
    uint16_t h = (uint16_t)(area->y2 - area->y1 + 1);
    uint32_t count = (uint32_t)w * (uint32_t)h;
    if (g_dimLevel < 12) {
      dimRgb565Buffer((uint16_t *)color_p, count, g_dimLevel);
    }
    if (g_rotate180) {
      reverseRgb565Buffer180((uint16_t *)color_p, count);
      int dstX = SCREEN_W - 1 - (int)area->x2;
      int dstY = SCREEN_H - 1 - (int)area->y2;
      panel->getLcd()->drawBitmap(dstX, dstY, w, h, (const uint8_t *)color_p);
    } else {
      panel->getLcd()->drawBitmap(area->x1, area->y1, w, h, (const uint8_t *)color_p);
    }
  }
  lv_disp_flush_ready(disp);
}

void my_touchpad_read(lv_indev_drv_t *indev_drv, lv_indev_data_t *data) {
  if (!panel || !panel->getTouch()) {
    data->state = LV_INDEV_STATE_REL;
    return;
  }
  ESP_PanelTouchPoint point;
  int read_touch_result = panel->getTouch()->readPoints(&point, 1);
  bool pressed = (read_touch_result > 0);

  if (pressed) {
    if (screenIsSleeping) {
      wakeScreen();
      swallowTouchUntilRelease = true;
      data->state = LV_INDEV_STATE_REL;
      return;
    }
    if (swallowTouchUntilRelease) {
      data->state = LV_INDEV_STATE_REL;
      return;
    }
    lastActivityMs = millis();
    data->state = LV_INDEV_STATE_PR;
    int px = (int)point.x;
    int py = (int)point.y;
    if (px < 0) px = 0; else if (px >= SCREEN_W) px = SCREEN_W - 1;
    if (py < 0) py = 0; else if (py >= SCREEN_H) py = SCREEN_H - 1;
    if (g_rotate180) {
      data->point.x = (lv_coord_t)(SCREEN_W - 1 - px);
      data->point.y = (lv_coord_t)(SCREEN_H - 1 - py);
    } else {
      data->point.x = (lv_coord_t)px;
      data->point.y = (lv_coord_t)py;
    }
  } else {
    swallowTouchUntilRelease = false;
    data->state = LV_INDEV_STATE_REL;
  }
}

// ============================================================
// NETZWERK-WORKER (CORE 0 - BLOCKIERT NIEMALS DIE UI)
// ============================================================
static void workerSetSettingsStatus(const String &msg, StatusTone tone) {
  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
    if (netState.updateSettingsLabel) {
      netState.settingsStatus = msg;
      netState.settingsTone = tone;
    }
    netState.dirty = true;
    xSemaphoreGive(netState.mtx);
  }
}

static String buildForgeBaseUrl(const TerminalConfig &c) {
  String host = c.fbHost;
  host.trim();
  if (host.startsWith("http://") || host.startsWith("https://")) {
    return host;
  }
  if (c.fbPort == 80 || c.fbPort == 0) {
    return "http://" + host;
  }
  return "http://" + host + ":" + String(c.fbPort);
}

static void workerConfigureWifiRadio(const TerminalConfig &c) {
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);

  wifi_country_t country = {};
  memcpy(country.cc, "DE", 3);
  country.schan = 1;
  country.nchan = 13;
  country.policy = WIFI_COUNTRY_POLICY_MANUAL;
  esp_wifi_set_country(&country);

  WiFi.setAutoReconnect(true);
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
  WiFi.setMinSecurity(c.wifiPass.length() > 0 ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN);
  WiFi.setSleep(false);
  esp_wifi_set_ps(WIFI_PS_NONE);
}

static bool workerFindHiddenAp(const String &targetSsid, int32_t &outChannel, uint8_t outBssid[6]) {
  wifi_scan_config_t scanCfg = {};
  scanCfg.ssid = (uint8_t *)targetSsid.c_str();
  scanCfg.bssid = nullptr;
  scanCfg.channel = 0;
  scanCfg.show_hidden = true;
  scanCfg.scan_type = WIFI_SCAN_TYPE_ACTIVE;
  scanCfg.scan_time.active.min = 120;
  scanCfg.scan_time.active.max = 260;

  if (esp_wifi_scan_start(&scanCfg, true) != ESP_OK) return false;

  uint16_t apCount = 0;
  esp_wifi_scan_get_ap_num(&apCount);
  if (apCount == 0) return false;

  uint16_t maxRec = apCount > 16 ? 16 : apCount;
  wifi_ap_record_t *recs = (wifi_ap_record_t *)malloc(maxRec * sizeof(wifi_ap_record_t));
  if (!recs) return false;

  bool found = false;
  int8_t bestRssi = -127;
  if (esp_wifi_scan_get_ap_records(&maxRec, recs) == ESP_OK) {
    for (uint16_t i = 0; i < maxRec; i++) {
      String recSsid = String((const char *)recs[i].ssid);
      if (recSsid == targetSsid || (recSsid.length() == 0 && maxRec == 1)) {
        if (recs[i].rssi > bestRssi) {
          bestRssi = recs[i].rssi;
          outChannel = recs[i].primary;
          memcpy(outBssid, recs[i].bssid, 6);
          found = true;
        }
      }
    }
  }
  free(recs);
  return found;
}

static String workerDescribeWifiError() {
  wl_status_t st = WiFi.status();
  if (st == WL_NO_SSID_AVAIL) return "SSID nicht gefunden (2,4 GHz / Hidden-Haken?)";
  if (st == WL_CONNECT_FAILED) return "Passwort / Verschlüsselung abgelehnt";
  return "WLAN fehlgeschlagen (SSID/Passwort prüfen)";
}

static bool workerWaitForWifi(uint32_t timeoutMs, const String &prefix) {
  uint32_t start = millis();
  uint32_t lastSec = 999;
  while (WiFi.status() != WL_CONNECTED && (millis() - start) < timeoutMs) {
    uint32_t sec = (millis() - start) / 1000;
    if (sec != lastSec && prefix.length() > 0) {
      lastSec = sec;
      workerSetSettingsStatus(prefix + " (" + String(sec + 1) + "s)", TONE_MUTED);
    }
    vTaskDelay(pdMS_TO_TICKS(120));
  }
  return WiFi.status() == WL_CONNECTED;
}

static bool workerConnectWifi(const TerminalConfig &c, bool forceReconnect, bool verbose) {
  if (c.wifiSsid.length() == 0) {
    if (verbose) workerSetSettingsStatus("Bitte zuerst WLAN-Daten eintragen.", TONE_AMBER);
    return false;
  }
  if (!forceReconnect && WiFi.status() == WL_CONNECTED && WiFi.SSID() == c.wifiSsid) {
    return true;
  }

  workerConfigureWifiRadio(c);
  if (forceReconnect) {
    WiFi.disconnect(false, false);
    vTaskDelay(pdMS_TO_TICKS(150));
  }

  const char *passArg = c.wifiPass.length() > 0 ? c.wifiPass.c_str() : nullptr;

  if (c.wifiHidden) {
    if (verbose) workerSetSettingsStatus("Suche unsichtbares WLAN...", TONE_MUTED);
    int32_t ch = 0;
    uint8_t bssid[6] = {0};
    if (workerFindHiddenAp(c.wifiSsid, ch, bssid)) {
      WiFi.begin(c.wifiSsid.c_str(), passArg, ch, bssid, true);
      if (workerWaitForWifi(10000, verbose ? ("Verbinde (Kanal " + String(ch) + ")...") : "")) return true;
      WiFi.disconnect(false, false);
      vTaskDelay(pdMS_TO_TICKS(150));
      WiFi.begin(c.wifiSsid.c_str(), passArg, ch);
      return workerWaitForWifi(8000, verbose ? "Verbinde mit WLAN..." : "");
    }
    WiFi.begin(c.wifiSsid.c_str(), passArg);
    return workerWaitForWifi(9000, verbose ? "Verbinde mit WLAN..." : "");
  }

  WiFi.begin(c.wifiSsid.c_str(), passArg);
  if (workerWaitForWifi(9000, verbose ? "Verbinde mit WLAN..." : "")) return true;

  if (verbose) workerSetSettingsStatus("Suche verstecktes WLAN...", TONE_MUTED);
  WiFi.disconnect(false, false);
  vTaskDelay(pdMS_TO_TICKS(150));
  int32_t ch = 0;
  uint8_t bssid[6] = {0};
  if (workerFindHiddenAp(c.wifiSsid, ch, bssid)) {
    WiFi.begin(c.wifiSsid.c_str(), passArg, ch, bssid, true);
    if (workerWaitForWifi(9000, verbose ? ("Verbinde (Kanal " + String(ch) + ")...") : "")) return true;
  }
  return WiFi.status() == WL_CONNECTED;
}

static String workerDescribeHttpError(int code) {
  int rssi = (WiFi.status() == WL_CONNECTED) ? WiFi.RSSI() : 0;
  String sig = (rssi < 0) ? (" (" + String(rssi) + " dBm)") : "";
  switch (code) {
    case HTTPC_ERROR_CONNECTION_REFUSED:
      return "ForgeBase nicht erreichbar: Verb. abgelehnt" + sig;
    case HTTPC_ERROR_READ_TIMEOUT:
      return "ForgeBase Zeitüberschreitung (Timeout)" + sig;
    case HTTPC_ERROR_CONNECTION_LOST:
      return "Verbindung zu ForgeBase getrennt" + sig;
    case HTTPC_ERROR_NOT_CONNECTED:
      return "Keine Verbindung zu ForgeBase" + sig;
    default:
      return "ForgeBase nicht erreichbar (Code " + String(code) + ")" + sig;
  }
}

// Stabiler HTTP-Helper: HTTP/1.0 (kein Chunked-Hang), TCP_NODELAY, WIFI_PS_NONE & Auto-Retry inkl. Zombie-WLAN-Heal
static bool workerHttpRequest(
    const TerminalConfig &c,
    bool isPost,
    const String &url,
    const String &token,
    const String &reqBody,
    int &outCode,
    String &outBody,
    uint16_t timeoutMs = 10000) {
  outCode = -1;
  outBody = "";

  const int maxAttempts = 3;
  for (int attempt = 1; attempt <= maxAttempts; attempt++) {
    if (WiFi.status() != WL_CONNECTED) {
      if (!workerConnectWifi(c, false, false)) {
        outCode = HTTPC_ERROR_NOT_CONNECTED;
        return false;
      }
    }
    WiFi.setSleep(false);
    esp_wifi_set_ps(WIFI_PS_NONE);

    WiFiClient client;
    client.setNoDelay(true);

    HTTPClient http;
    http.useHTTP10(true);
    http.setReuse(false);
    http.setConnectTimeout(5000);
    http.setTimeout(timeoutMs);

    if (!http.begin(client, url)) {
      outCode = -99;
      return false;
    }
    if (isPost) {
      http.addHeader("Content-Type", "application/json");
    }
    if (token.length() > 0) {
      http.addHeader("X-Terminal-Token", token);
    }
    http.addHeader("X-Terminal-Firmware", TERMINAL_FW_VERSION);

    int code = isPost ? http.POST(reqBody) : http.GET();
    String body = (code > 0) ? http.getString() : "";
    http.end();
    client.stop();

    outCode = code;
    outBody = body;

    if (code > 0) {
      return true;
    }

    Serial.printf("[HTTP] Versuch %d/%d fehlgeschlagen (%s): code=%d rssi=%d\n",
                  attempt, maxAttempts, url.c_str(), code, WiFi.RSSI());

    // Bei POST nur wiederholen, wenn der Request den Server sicher noch nicht erreicht hat!
    bool safeToRetry = !isPost ||
                       code == HTTPC_ERROR_CONNECTION_REFUSED ||
                       code == HTTPC_ERROR_SEND_HEADER_FAILED ||
                       code == HTTPC_ERROR_NOT_CONNECTED;
    if (!safeToRetry || attempt >= maxAttempts) {
      return true;
    }

    vTaskDelay(pdMS_TO_TICKS(250));
    // Nach dem 2. Fehlversuch: moegliche Zombie-WLAN-Verbindung frisch aufbauen
    if (attempt == 2) {
      Serial.println("[HTTP] Erzwinge WLAN-Reconnect vor letztem Versuch...");
      workerConnectWifi(c, true, false);
      vTaskDelay(pdMS_TO_TICKS(200));
    }
  }
  return true;
}

// Binaerer HTTP-GET fuer ForgeBase-RGB565-Bilder ('FB56' + uint16 w + uint16 h + w*h*2 Pixel) direkt in PSRAM
static bool workerHttpGetFb565(
    const TerminalConfig &c,
    const String &url,
    const String &token,
    uint8_t *&outBuf,
    uint16_t &outW,
    uint16_t &outH,
    int &outCode,
    String &outErr,
    uint16_t timeoutMs = 10000) {
  outBuf = nullptr;
  outW = 0;
  outH = 0;
  outCode = -1;
  outErr = "";

  if (WiFi.status() != WL_CONNECTED) {
    if (!workerConnectWifi(c, false, false)) {
      outCode = HTTPC_ERROR_NOT_CONNECTED;
      outErr = "Kein WLAN.";
      return false;
    }
  }
  WiFi.setSleep(false);
  esp_wifi_set_ps(WIFI_PS_NONE);

  WiFiClient client;
  client.setNoDelay(true);

  HTTPClient http;
  http.useHTTP10(true);
  http.setReuse(false);
  http.setConnectTimeout(5000);
  http.setTimeout(timeoutMs);

  if (!http.begin(client, url)) {
    outErr = "Ungültige Bild-URL.";
    return false;
  }
  if (token.length() > 0) {
    http.addHeader("X-Terminal-Token", token);
  }
  http.addHeader("X-Terminal-Firmware", TERMINAL_FW_VERSION);

  int code = http.GET();
  outCode = code;
  if (code != 200) {
    if (code == 404) outErr = "Kein Bild verfügbar.";
    else if (code == 503) outErr = "Bild/Kamera derzeit nicht erreichbar.";
    else outErr = (code < 0) ? workerDescribeHttpError(code) : ("HTTP " + String(code));
    http.end();
    client.stop();
    return false;
  }

  WiFiClient *stream = http.getStreamPtr();
  auto readExact = [&](uint8_t *dst, size_t need) -> bool {
    size_t got = 0;
    uint32_t startMs = millis();
    while (got < need) {
      int avail = stream->available();
      if (avail > 0) {
        size_t chunk = (size_t)avail;
        if (chunk > need - got) chunk = need - got;
        int n = stream->readBytes(dst + got, chunk);
        if (n > 0) {
          got += (size_t)n;
          startMs = millis();
          continue;
        }
      }
      if (!http.connected() && stream->available() <= 0) break;
      if (millis() - startMs > timeoutMs) break;
      vTaskDelay(pdMS_TO_TICKS(2));
    }
    return got == need;
  };

  uint8_t hdr[8];
  if (!readExact(hdr, 8) || hdr[0] != 'F' || hdr[1] != 'B' || hdr[2] != '5' || hdr[3] != '6') {
    outErr = "Ungültiges Bildformat.";
    http.end();
    client.stop();
    return false;
  }

  uint16_t w = (uint16_t)hdr[4] | ((uint16_t)hdr[5] << 8);
  uint16_t h = (uint16_t)hdr[6] | ((uint16_t)hdr[7] << 8);
  if (w == 0 || h == 0 || w > 480 || h > 320) {
    outErr = "Ungültige Bildgröße.";
    http.end();
    client.stop();
    return false;
  }

  size_t pixelBytes = (size_t)w * (size_t)h * 2U;
  uint8_t *buf = (uint8_t *)heap_caps_malloc(pixelBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!buf) buf = (uint8_t *)malloc(pixelBytes);
  if (!buf) {
    outErr = "Zu wenig Bildspeicher (PSRAM).";
    http.end();
    client.stop();
    return false;
  }

  if (!readExact(buf, pixelBytes)) {
    free(buf);
    outErr = "Bildübertragung unvollständig.";
    http.end();
    client.stop();
    return false;
  }

  http.end();
  client.stop();
  outBuf = buf;
  outW = w;
  outH = h;
  return true;
}

static void workerPairTerminal(const TerminalConfig &c, const String &pairCode) {
  String cleanCode = pairCode;
  cleanCode.trim();
  cleanCode.replace(" ", "");
  cleanCode.replace("-", "");
  if (cleanCode.length() < 4) {
    workerSetSettingsStatus("Bitte 6-stelligen Kopplungs-Code eingeben.", TONE_AMBER);
    return;
  }
  if (!workerConnectWifi(c, false, true)) {
    workerSetSettingsStatus(workerDescribeWifiError(), TONE_RED);
    return;
  }

  String url = buildForgeBaseUrl(c) + "/api/terminal/pair";
  workerSetSettingsStatus("Kopple mit ForgeBase...", TONE_MUTED);

  JsonDocument reqDoc;
  reqDoc["pairing_code"] = cleanCode;
  reqDoc["firmware_version"] = TERMINAL_FW_VERSION;
  String reqBody;
  serializeJson(reqDoc, reqBody);

  int code = -1;
  String body;
  if (!workerHttpRequest(c, true, url, "", reqBody, code, body, 8000)) {
    workerSetSettingsStatus("Ungültige Server-Adresse.", TONE_RED);
    return;
  }

  if (code != 200) {
    JsonDocument errDoc;
    String detail;
    if (body.length() > 0 && deserializeJson(errDoc, body) == DeserializationError::Ok) {
      detail = toLvglText(errDoc["detail"] | "");
    }
    if (detail.length() > 0) {
      workerSetSettingsStatus(detail, TONE_RED);
    } else if (code < 0) {
      workerSetSettingsStatus(workerDescribeHttpError(code), TONE_RED);
    } else {
      workerSetSettingsStatus("Kopplung fehlgeschlagen (HTTP " + String(code) + ")", TONE_RED);
    }
    return;
  }

  JsonDocument resDoc;
  if (deserializeJson(resDoc, body) != DeserializationError::Ok) {
    workerSetSettingsStatus("Antwort vom Server ungültig.", TONE_RED);
    return;
  }

  String newToken = resDoc["token"] | "";
  String termName = toLvglText(resDoc["terminal_name"] | "Terminal");
  if (newToken.length() == 0) {
    workerSetSettingsStatus("Kein Token vom Server erhalten.", TONE_RED);
    return;
  }

  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
    netState.pairedTokenResult = newToken;
    netState.pairedNameResult = termName;
    netState.pairCompleted = true;
    netState.lastBackendOk = true;
    netState.settingsStatus = "Gekoppelt: " + termName;
    netState.settingsTone = TONE_GREEN;
    netState.dirty = true;
    xSemaphoreGive(netState.mtx);
  }
}

static void workerTestBackend(const TerminalConfig &c) {
  if (!workerConnectWifi(c, false, true)) {
    if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
      netState.lastBackendOk = false;
      xSemaphoreGive(netState.mtx);
    }
    workerSetSettingsStatus(workerDescribeWifiError(), TONE_RED);
    return;
  }

  String baseUrl = buildForgeBaseUrl(c);
  workerSetSettingsStatus("Prüfe ForgeBase...", TONE_MUTED);

  int code = -1;
  String healthBody;
  uint32_t t0 = millis();
  if (!workerHttpRequest(c, false, baseUrl + "/health", "", "", code, healthBody, 6000)) {
    workerSetSettingsStatus("Ungültige Server-URL.", TONE_RED);
    return;
  }
  uint32_t ms = millis() - t0;

  if (code != 200) {
    if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
      netState.lastBackendOk = false;
      xSemaphoreGive(netState.mtx);
    }
    workerSetSettingsStatus(code < 0 ? workerDescribeHttpError(code) : ("HTTP " + String(code)), TONE_RED);
    return;
  }

  if (c.fbToken.length() == 0) {
    if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
      netState.lastBackendOk = true;
      xSemaphoreGive(netState.mtx);
    }
    workerSetSettingsStatus("Server OK (" + String(ms) + " ms) - noch nicht gekoppelt", TONE_AMBER);
    return;
  }

  int sc = -1;
  String sBody;
  if (workerHttpRequest(c, false, baseUrl + "/api/terminal/status", c.fbToken, "", sc, sBody, 6000)) {
    if (sc == 200) {
      JsonDocument doc;
      String tName = c.fbTerminalName;
      if (deserializeJson(doc, sBody) == DeserializationError::Ok) {
        tName = toLvglText(doc["terminal_name"] | tName.c_str());
      }
      if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
        netState.lastBackendOk = true;
        if (tName.length() > 0 && tName != c.fbTerminalName) {
          netState.pairedNameResult = tName;
          netState.pairedTokenResult = c.fbToken;
          netState.pairCompleted = true;
        }
        xSemaphoreGive(netState.mtx);
      }
      workerSetSettingsStatus("Verbunden (" + String(ms) + " ms) | " + tName, TONE_GREEN);
      return;
    } else {
      if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
        netState.lastBackendOk = false;
        xSemaphoreGive(netState.mtx);
      }
      if (sc < 0) workerSetSettingsStatus(workerDescribeHttpError(sc), TONE_RED);
      else workerSetSettingsStatus(sc == 403 ? "Gerät in ForgeBase gesperrt!" : "Token ungültig - neu koppeln!", TONE_RED);
      return;
    }
  }
}

static void workerFetchDevices(const TerminalConfig &c) {
  auto fail = [&](const String &errMsg) {
    if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
      netState.devicesError = errMsg;
      netState.devicesReady = true;
      netState.dirty = true;
      xSemaphoreGive(netState.mtx);
    }
  };

  if (c.fbToken.length() == 0) {
    fail("NOT_PAIRED");
    return;
  }
  if (!workerConnectWifi(c, false, false)) {
    fail("Kein WLAN - bitte Einstellungen prüfen.");
    return;
  }

  int code = -1;
  String body;
  if (!workerHttpRequest(c, false, buildForgeBaseUrl(c) + "/api/terminal/devices", c.fbToken, "", code, body, 10000)) {
    fail("Ungültige ForgeBase-Adresse.");
    return;
  }

  if (code != 200) {
    if (code == 401) { fail("Token ungültig - bitte neu koppeln."); return; }
    if (code == 403) { fail("Zugriff in ForgeBase gesperrt / fehlende Freigabe."); return; }
    fail(code < 0 ? workerDescribeHttpError(code) : ("Server-Fehler HTTP " + String(code)));
    return;
  }

  JsonDocument doc;
  DeserializationError jErr = deserializeJson(doc, body);
  if (jErr) {
    fail("JSON-Fehler beim Lesen der Geräte.");
    return;
  }

  std::vector<TerminalDeviceSummary> list;
  JsonArray arr = doc["devices"].as<JsonArray>();
  for (JsonObject obj : arr) {
    TerminalDeviceSummary d;
    d.id               = obj["id"] | 0;
    d.name             = toLvglText(obj["name"] | "Unbenannt");
    d.category         = toLvglText(obj["category"] | "");
    d.status           = obj["status"] | "active";
    d.isOnline         = obj["is_online"] | false;
    d.liveStatus       = obj["live_status"] | "offline";
    d.liveStatusLabel  = toLvglText(obj["live_status_label"] | "Offline");
    d.jobName          = toLvglText(obj["job_name"] | "");
    d.progressPercent  = obj["progress_percent"].isNull() ? -1 : (obj["progress_percent"] | -1);
    d.timeElapsed      = toLvglText(obj["time_elapsed_text"] | "");
    d.timeRemaining    = toLvglText(obj["time_remaining_text"] | "");
    d.timeTotal        = toLvglText(obj["time_total_text"] | "");
    d.toolheadsCount   = obj["toolheads_count"] | 1;
    d.loadedHeadsCount = obj["loaded_heads_count"] | 0;
    JsonArray slotArr = obj["slots"].as<JsonArray>();
    if (!slotArr.isNull()) {
      for (JsonObject sObj : slotArr) {
        TerminalDeviceSlotBrief sb;
        sb.headIndex       = sObj["head_index"] | 0;
        sb.loaded          = sObj["loaded"] | false;
        sb.unitId          = sObj["unit_id"].isNull() ? 0 : (sObj["unit_id"] | 0);
        sb.materialName    = toLvglText(sObj["material_name"] | "");
        sb.colorName       = toLvglText(sObj["color"] | "");
        sb.remainingAmount = sObj["remaining_amount"].isNull() ? -1.0f : (sObj["remaining_amount"] | -1.0f);
        sb.unitLabel       = toLvglText(sObj["unit_label"] | "g");
        d.slots.push_back(sb);
      }
    }
    list.push_back(d);
  }

  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
    netState.devices = list;
    netState.devicesError = "";
    netState.devicesUpdatedMs = millis();
    netState.lastBackendOk = true;
    netState.devicesReady = true;
    netState.dirty = true;
    xSemaphoreGive(netState.mtx);
  }
}

static void workerFetchDeviceDetail(const TerminalConfig &c, int deviceId) {
  auto fail = [&](const String &errMsg) {
    if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
      netState.detail = TerminalDeviceDetail();
      netState.detailError = errMsg;
      netState.deviceDetailReady = true;
      netState.dirty = true;
      xSemaphoreGive(netState.mtx);
    }
  };

  if (c.fbToken.length() == 0) {
    fail("Gerät ist nicht gekoppelt.");
    return;
  }
  if (!workerConnectWifi(c, false, false)) {
    fail("Kein WLAN.");
    return;
  }

  int code = -1;
  String body;
  String url = buildForgeBaseUrl(c) + "/api/terminal/devices/" + String(deviceId);
  if (!workerHttpRequest(c, false, url, c.fbToken, "", code, body, 10000)) {
    fail("Ungültige URL.");
    return;
  }

  if (code != 200) {
    fail(code < 0 ? workerDescribeHttpError(code) : ("Fehler HTTP " + String(code)));
    return;
  }

  JsonDocument doc;
  if (deserializeJson(doc, body) != DeserializationError::Ok) {
    fail("JSON-Fehler bei Gerätedetails.");
    return;
  }

  TerminalDeviceDetail det;
  det.valid           = true;
  det.id              = doc["id"] | deviceId;
  det.name            = toLvglText(doc["name"] | "");
  det.category        = toLvglText(doc["category"] | "");
  det.manufacturer    = toLvglText(doc["manufacturer"] | "");
  det.model           = toLvglText(doc["model"] | "");
  det.location        = toLvglText(doc["location"] | "");
  det.status          = doc["status"] | "active";
  det.isOnline        = doc["is_online"] | false;
  det.hasCamera       = doc["has_camera"] | false;
  det.liveStatus      = doc["live_status"] | "offline";
  det.liveStatusLabel = toLvglText(doc["live_status_label"] | "Offline");
  det.jobName         = toLvglText(doc["job_name"] | "");
  det.progressPercent = doc["progress_percent"].isNull() ? -1 : (doc["progress_percent"] | -1);
  det.timeElapsed     = toLvglText(doc["time_elapsed_text"] | "");
  det.timeRemaining   = toLvglText(doc["time_remaining_text"] | "");
  det.timeTotal       = toLvglText(doc["time_total_text"] | "");
  if (!doc["nozzle_temp"].isNull()) det.nozzleTemp = doc["nozzle_temp"] | -999.0f;
  if (!doc["bed_temp"].isNull())    det.bedTemp    = doc["bed_temp"] | -999.0f;
  det.toolheadsCount  = doc["toolheads_count"] | 1;

  JsonArray slotsArr = doc["slots"].as<JsonArray>();
  for (JsonObject sObj : slotsArr) {
    TerminalFilamentSlot sl;
    sl.headIndex        = sObj["head_index"] | 0;
    sl.code             = toLvglText(sObj["code"] | "T0");
    sl.label            = toLvglText(sObj["label"] | "Kopf 1");
    sl.loaded           = sObj["loaded"] | false;
    sl.materialName     = toLvglText(sObj["material_name"] | "");
    sl.brand            = toLvglText(sObj["brand"] | "");
    sl.categoryName     = toLvglText(sObj["category_name"] | "");
    sl.colorName        = toLvglText(sObj["color"] | "");
    sl.colorHex         = sObj["color_hex"] | "";
    sl.unitLabel        = toLvglText(sObj["unit_label"] | "g");
    sl.unitNumber       = toLvglText(sObj["unit_number"] | "");
    if (!sObj["remaining_amount"].isNull()) sl.remainingAmount = sObj["remaining_amount"] | -1.0f;
    if (!sObj["initial_amount"].isNull())   sl.initialAmount   = sObj["initial_amount"] | -1.0f;
    if (!sObj["remaining_percent"].isNull()) sl.remainingPercent = sObj["remaining_percent"] | -1;
    det.slots.push_back(sl);
  }

  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
    netState.detail = det;
    netState.detailError = "";
    netState.lastBackendOk = true;
    netState.deviceDetailReady = true;
    netState.dirty = true;
    xSemaphoreGive(netState.mtx);
  }
}

static void workerFetchDeviceCamera(const TerminalConfig &c, int deviceId) {
  auto finish = [&](uint8_t *buf, uint16_t w, uint16_t h, const String &errMsg) {
    if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
      if (netState.deviceCamBuf) {
        free(netState.deviceCamBuf);
        netState.deviceCamBuf = nullptr;
      }
      netState.deviceCamId = deviceId;
      netState.deviceCamBuf = buf;
      netState.deviceCamW = w;
      netState.deviceCamH = h;
      netState.deviceCamError = errMsg;
      netState.deviceCamReady = true;
      netState.dirty = true;
      xSemaphoreGive(netState.mtx);
    } else if (buf) {
      free(buf);
    }
  };

  if (c.fbToken.length() == 0) {
    finish(nullptr, 0, 0, "Nicht gekoppelt.");
    return;
  }
  uint8_t *buf = nullptr;
  uint16_t w = 0, h = 0;
  int code = -1;
  String err;
  String url = buildForgeBaseUrl(c) + "/api/terminal/devices/" + String(deviceId) + "/camera.rgb565?w=360&h=202";
  if (!workerHttpGetFb565(c, url, c.fbToken, buf, w, h, code, err, 10000)) {
    finish(nullptr, 0, 0, err.length() > 0 ? err : "Kamera nicht erreichbar.");
    return;
  }
  finish(buf, w, h, "");
}

static void workerRunWifiScan(const TerminalConfig &c) {
  workerSetSettingsStatus("Suche 2,4-GHz-WLANs...", TONE_MUTED);
  workerConfigureWifiRadio(c);

  int n = WiFi.scanNetworks(false, false);
  std::vector<String> ssids;
  std::vector<String> labels;
  for (int i = 0; i < n; i++) {
    String s = WiFi.SSID(i);
    if (s.length() == 0) continue;
    bool dup = false;
    for (const auto &e : ssids) { if (e == s) { dup = true; break; } }
    if (dup) continue;
    ssids.push_back(s);
    labels.push_back(s + "   (" + String(WiFi.RSSI(i)) + " dBm, K" + String(WiFi.channel(i)) + ")");
  }
  WiFi.scanDelete();

  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
    netState.scannedSsids = ssids;
    netState.scannedLabels = labels;
    netState.settingsStatus = "";
    netState.scanReady = true;
    netState.dirty = true;
    xSemaphoreGive(netState.mtx);
  }
}

static TerminalUnitDetail parseUnitDetailFromJson(JsonObject obj) {
  TerminalUnitDetail u;
  u.valid              = true;
  u.unitId             = obj["unit_id"] | 0;
  u.materialId         = obj["material_id"] | 0;
  u.unitNumber         = obj["unit_number"] | "#1";
  u.label              = obj["label"] | "";
  u.materialName       = obj["material_name"] | "";
  u.brand              = obj["brand"] | "";
  u.categoryName       = obj["category_name"] | "";
  u.colorName          = obj["color"] | "";
  u.colorHex           = obj["color_hex"] | "";
  u.unitLabel          = obj["unit_label"] | "g";
  u.remainingAmount    = obj["remaining_amount"] | 0.0f;
  u.initialAmount      = obj["initial_amount"] | 0.0f;
  u.remainingPercent   = obj["remaining_percent"] | 0;
  u.status             = obj["status"] | "sealed";
  u.statusLabel        = obj["status_label"] | "OVP";
  u.storageLocation    = obj["storage_location"] | "";
  u.nfcCode            = obj["nfc_code"] | "";
  u.hasNfc             = obj["has_nfc"] | false;
  u.assignedDeviceId   = obj["assigned_device_id"] | 0;
  u.assignedDeviceName = obj["assigned_device_name"] | "";
  u.assignedHeadCode   = obj["assigned_head_code"] | "";
  u.nozzleMin            = obj["nozzle_temp_min"] | 0;
  u.nozzleMax            = obj["nozzle_temp_max"] | 0;
  u.bedTemp              = obj["bed_temp"] | 0;
  u.canWrite             = obj["can_write"] | false;
  u.dryTemp              = obj["dry_temp"] | 0;
  u.dryTimeHours         = obj["dry_time_hours"] | 0.0f;
  u.dryRecSource         = obj["dry_rec_source"] | "";
  u.lastDriedLabel       = obj["last_dried_label"] | "";
  u.isDrying             = obj["is_drying"] | false;
  u.dryingTempC          = obj["drying_temp_c"] | 0;
  u.dryingDurationMin    = obj["drying_duration_min"] | 0;
  u.dryingElapsedSec     = obj["drying_elapsed_sec"] | 0;
  u.dryingRemainingSec   = obj["drying_remaining_sec"] | 0;
  u.dryingProgressPct    = obj["drying_progress_pct"] | 0;
  u.dryingOverdue        = obj["drying_overdue"] | false;
  u.dryingStartedLabel   = obj["drying_started_label"] | "";
  u.dryingEndsLabel      = obj["drying_ends_label"] | "";
  u.dryingRemainingLabel = obj["drying_remaining_label"] | "";
  u.dryingFetchedAtMs    = millis();
  return u;
}

static void workerFetchMaterials(const TerminalConfig &c, bool lowOnly) {
  auto fail = [&](const String &errMsg) {
    if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
      netState.materialsError = errMsg;
      netState.materialsReady = true;
      netState.dirty = true;
      xSemaphoreGive(netState.mtx);
    }
  };

  if (c.fbToken.length() == 0) { fail("NOT_PAIRED"); return; }
  if (!workerConnectWifi(c, false, false)) { fail("Kein WLAN - bitte Einstellungen prüfen."); return; }

  int code = -1;
  String body;
  String url = buildForgeBaseUrl(c) + "/api/terminal/materials" + (lowOnly ? "?low_only=true" : "");
  if (!workerHttpRequest(c, false, url, c.fbToken, "", code, body, 10000)) {
    fail("Ungültige Server-URL."); return;
  }

  if (code != 200) {
    if (code == 403) { fail("Freigabe 'Materialbestand lesen' nicht aktiviert."); return; }
    fail(code < 0 ? workerDescribeHttpError(code) : ("Fehler HTTP " + String(code)));
    return;
  }

  JsonDocument doc;
  if (deserializeJson(doc, body) != DeserializationError::Ok) {
    fail("JSON-Fehler bei Materialliste.");
    return;
  }

  std::vector<TerminalMaterialSummary> list;
  JsonArray arr = doc["materials"].as<JsonArray>();
  for (JsonObject o : arr) {
    TerminalMaterialSummary m;
    m.id           = o["id"] | 0;
    m.name         = o["name"] | "";
    m.brand        = o["brand"] | "";
    m.categoryName = o["category_name"] | "";
    m.colorName    = o["color"] | "";
    m.colorHex     = o["color_hex"] | "";
    m.unitLabel    = o["unit_label"] | "g";
    m.stock        = o["stock"] | 0.0f;
    m.minStock     = o["min_stock"] | 0.0f;
    m.stockPercent = o["stock_percent"] | 0;
    m.isLow        = o["is_low"] | false;
    m.isBelowMin   = o["is_below_min"] | false;
    m.unitsCount   = o["units_count"] | 0;
    m.firstUnitId  = o["first_unit_id"] | 0;
    list.push_back(m);
  }

  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
    netState.materials = list;
    netState.materialsTotalCount  = doc["total_count"] | (int)list.size();
    netState.materialsLowCount    = doc["low_count"] | 0;
    netState.materialsDryingCount = doc["drying_count"] | 0;
    netState.materialsError = "";
    netState.materialsUpdatedMs = millis();
    netState.lastBackendOk = true;
    netState.materialsReady = true;
    netState.dirty = true;
    xSemaphoreGive(netState.mtx);
  }
}

static void workerFetchDrying(const TerminalConfig &c) {
  auto fail = [&](const String &errMsg) {
    if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
      netState.dryingError = errMsg;
      netState.dryingReady = true;
      netState.dirty = true;
      xSemaphoreGive(netState.mtx);
    }
  };

  if (c.fbToken.length() == 0) { fail("NOT_PAIRED"); return; }
  if (!workerConnectWifi(c, false, false)) { fail("Kein WLAN - bitte Einstellungen prüfen."); return; }

  int code = -1;
  String body;
  if (!workerHttpRequest(c, false, buildForgeBaseUrl(c) + "/api/terminal/drying", c.fbToken, "", code, body, 10000)) {
    fail("Ungültige Server-URL."); return;
  }

  if (code != 200) {
    if (code == 403) { fail("Freigabe 'Materialbestand lesen' nicht aktiviert."); return; }
    fail(code < 0 ? workerDescribeHttpError(code) : ("Fehler HTTP " + String(code)));
    return;
  }

  JsonDocument doc;
  if (deserializeJson(doc, body) != DeserializationError::Ok) {
    fail("JSON-Fehler bei Trocknungsliste."); return;
  }

  uint32_t nowMs = millis();
  std::vector<TerminalDryingRow> list;
  JsonArray arr = doc["items"].as<JsonArray>();
  for (JsonObject o : arr) {
    TerminalDryingRow r;
    r.unitId               = o["unit_id"] | 0;
    r.materialId           = o["material_id"] | 0;
    r.unitNumber           = o["unit_number"] | "#1";
    r.label                = o["label"] | "";
    r.materialName         = o["material_name"] | "";
    r.brand                = o["brand"] | "";
    r.categoryName         = o["category_name"] | "";
    r.colorHex             = o["color_hex"] | "";
    r.storageLocation      = o["storage_location"] | "";
    r.dryTemp              = o["dry_temp"] | 0;
    r.dryTimeHours         = o["dry_time_hours"] | 0.0f;
    r.dryingTempC          = o["drying_temp_c"] | 0;
    r.dryingDurationMin    = o["drying_duration_min"] | 0;
    r.dryingElapsedSec     = o["drying_elapsed_sec"] | 0;
    r.dryingRemainingSec   = o["drying_remaining_sec"] | 0;
    r.dryingProgressPct    = o["drying_progress_pct"] | 0;
    r.dryingOverdue        = o["drying_overdue"] | false;
    r.dryingStartedLabel   = o["drying_started_label"] | "";
    r.dryingEndsLabel      = o["drying_ends_label"] | "";
    r.dryingRemainingLabel = o["drying_remaining_label"] | "";
    r.fetchedAtMs          = nowMs;
    list.push_back(r);
  }

  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
    netState.dryingItems = list;
    netState.materialsDryingCount = doc["count"] | (int)list.size();
    netState.dryingOverdueCount = doc["overdue_count"] | 0;
    netState.dryingError = "";
    netState.dryingUpdatedMs = nowMs;
    netState.lastBackendOk = true;
    netState.dryingReady = true;
    netState.dirty = true;
    xSemaphoreGive(netState.mtx);
  }
}

static void workerFetchMaterialUnits(const TerminalConfig &c, int materialId) {
  auto fail = [&](const String &errMsg) {
    if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
      netState.materialUnits = TerminalMaterialUnitsView();
      netState.materialUnitsError = errMsg;
      netState.materialUnitsReady = true;
      netState.dirty = true;
      xSemaphoreGive(netState.mtx);
    }
  };

  if (c.fbToken.length() == 0) { fail("Nicht gekoppelt."); return; }
  if (!workerConnectWifi(c, false, false)) { fail("Kein WLAN."); return; }

  int code = -1;
  String body;
  if (!workerHttpRequest(c, false, buildForgeBaseUrl(c) + "/api/terminal/materials/" + String(materialId), c.fbToken, "", code, body, 10000)) {
    fail("Ungültige URL."); return;
  }

  if (code != 200) {
    fail(code < 0 ? workerDescribeHttpError(code) : ("Fehler HTTP " + String(code)));
    return;
  }

  JsonDocument doc;
  if (deserializeJson(doc, body) != DeserializationError::Ok) {
    fail("JSON-Fehler bei Spulenliste."); return;
  }

  TerminalMaterialUnitsView v;
  v.valid        = true;
  v.id           = doc["id"] | materialId;
  v.name         = doc["name"] | "";
  v.brand        = doc["brand"] | "";
  v.categoryName = doc["category_name"] | "";
  v.colorName    = doc["color"] | "";
  v.colorHex     = doc["color_hex"] | "";
  v.unitLabel    = doc["unit_label"] | "g";
  v.stock        = doc["stock"] | 0.0f;

  JsonArray arr = doc["units"].as<JsonArray>();
  for (JsonObject o : arr) {
    TerminalMaterialUnitRow r;
    r.unitId             = o["unit_id"] | 0;
    r.unitNumber         = o["unit_number"] | "#1";
    r.label              = o["label"] | "";
    r.remainingAmount    = o["remaining_amount"] | 0.0f;
    r.initialAmount      = o["initial_amount"] | 0.0f;
    r.remainingPercent   = o["remaining_percent"] | 0;
    r.status             = o["status"] | "sealed";
    r.statusLabel        = o["status_label"] | "OVP";
    r.storageLocation    = o["storage_location"] | "";
    r.hasNfc             = o["has_nfc"] | false;
    r.assignedDeviceName = o["assigned_device_name"] | "";
    r.assignedHeadCode   = o["assigned_head_code"] | "";
    v.units.push_back(r);
  }

  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
    netState.materialUnits = v;
    netState.materialUnitsError = "";
    netState.materialUnitsReady = true;
    netState.dirty = true;
    xSemaphoreGive(netState.mtx);
  }
}

static void workerFetchUnitDetail(const TerminalConfig &c, int unitId) {
  auto fail = [&](const String &errMsg) {
    if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
      netState.unitDetail = TerminalUnitDetail();
      netState.unitDetailError = errMsg;
      netState.unitDetailReady = true;
      netState.dirty = true;
      xSemaphoreGive(netState.mtx);
    }
  };

  if (c.fbToken.length() == 0) { fail("Nicht gekoppelt."); return; }
  if (!workerConnectWifi(c, false, false)) { fail("Kein WLAN."); return; }

  int code = -1;
  String body;
  if (!workerHttpRequest(c, false, buildForgeBaseUrl(c) + "/api/terminal/units/" + String(unitId), c.fbToken, "", code, body, 10000)) {
    fail("Ungültige URL."); return;
  }

  if (code != 200) {
    fail(code < 0 ? workerDescribeHttpError(code) : ("Fehler HTTP " + String(code)));
    return;
  }

  JsonDocument doc;
  if (deserializeJson(doc, body) != DeserializationError::Ok) {
    fail("JSON-Fehler bei Spulendetails."); return;
  }

  TerminalUnitDetail u = parseUnitDetailFromJson(doc.as<JsonObject>());
  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
    netState.unitDetail = u;
    netState.unitDetailError = "";
    netState.unitDetailReady = true;
    netState.dirty = true;
    xSemaphoreGive(netState.mtx);
  }
}

static void workerNfcLookup(const TerminalConfig &c, const String &uid) {
  auto fail = [&](const String &errMsg) {
    if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
      netState.nfcLookupFound = false;
      netState.nfcLookupUid = uid;
      netState.nfcLookupError = errMsg;
      netState.nfcFreeUnits.clear();
      netState.nfcLookupReady = true;
      netState.dirty = true;
      xSemaphoreGive(netState.mtx);
    }
  };

  if (c.fbToken.length() == 0) { fail("Terminal nicht gekoppelt."); return; }
  if (!workerConnectWifi(c, false, false)) { fail("Kein WLAN."); return; }

  String encodedUid = uid;
  encodedUid.replace(":", "%3A");
  int code = -1;
  String body;
  if (!workerHttpRequest(c, false, buildForgeBaseUrl(c) + "/api/terminal/nfc/lookup?uid=" + encodedUid, c.fbToken, "", code, body, 8000)) {
    fail("Ungültige URL."); return;
  }

  if (code != 200) {
    fail(code < 0 ? workerDescribeHttpError(code) : ("NFC-Abfrage HTTP " + String(code)));
    return;
  }

  JsonDocument doc;
  if (deserializeJson(doc, body) != DeserializationError::Ok) {
    fail("JSON-Fehler bei NFC-Abfrage."); return;
  }

  bool found = doc["found"] | false;
  if (found && !doc["unit"].isNull()) {
    TerminalUnitDetail u = parseUnitDetailFromJson(doc["unit"].as<JsonObject>());
    if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
      netState.nfcLookupFound = true;
      netState.nfcLookupUid = uid;
      netState.nfcLookupError = "";
      netState.unitDetail = u;
      netState.unitDetailError = "";
      netState.nfcLookupReady = true;
      netState.dirty = true;
      xSemaphoreGive(netState.mtx);
    }
    return;
  }

  std::vector<TerminalFreeUnitRow> freeList;
  JsonArray arr = doc["unassigned_units"].as<JsonArray>();
  for (JsonObject o : arr) {
    TerminalFreeUnitRow r;
    r.unitId          = o["unit_id"] | 0;
    r.unitNumber      = o["unit_number"] | "#1";
    r.materialName    = o["material_name"] | "";
    r.brand           = o["brand"] | "";
    r.categoryName    = o["category_name"] | "";
    r.colorHex        = o["color_hex"] | "";
    r.remainingAmount = o["remaining_amount"] | 0.0f;
    r.unitLabel       = o["unit_label"] | "g";
    freeList.push_back(r);
  }

  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
    netState.nfcLookupFound = false;
    netState.nfcLookupUid = doc["uid"] | uid.c_str();
    netState.nfcLookupError = "";
    netState.nfcLookupCanWrite = doc["can_write"] | false;
    netState.nfcFreeUnits = freeList;
    netState.nfcLookupReady = true;
    netState.dirty = true;
    xSemaphoreGive(netState.mtx);
  }
}

static void workerUnitAction(const TerminalConfig &c, int unitId, const String &actionJson) {
  auto fail = [&](const String &errMsg) {
    if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
      netState.unitActionOk = false;
      netState.unitActionDeleted = false;
      netState.unitActionMessage = errMsg;
      netState.unitActionReady = true;
      netState.dirty = true;
      xSemaphoreGive(netState.mtx);
    }
  };

  if (c.fbToken.length() == 0) { fail("Nicht gekoppelt."); return; }
  if (!workerConnectWifi(c, false, false)) { fail("Kein WLAN."); return; }

  int code = -1;
  String body;
  if (!workerHttpRequest(c, true, buildForgeBaseUrl(c) + "/api/terminal/units/" + String(unitId) + "/action", c.fbToken, actionJson, code, body, 10000)) {
    fail("Ungültige URL."); return;
  }

  if (code != 200) {
    JsonDocument errDoc;
    String detail;
    if (body.length() > 0 && deserializeJson(errDoc, body) == DeserializationError::Ok) {
      detail = errDoc["detail"] | "";
    }
    if (detail.length() > 0) fail(detail);
    else if (code < 0) fail(workerDescribeHttpError(code));
    else fail("Aktion fehlgeschlagen (HTTP " + String(code) + ")");
    return;
  }

  JsonDocument doc;
  if (deserializeJson(doc, body) != DeserializationError::Ok) {
    fail("Antwort ungültig."); return;
  }

  bool deleted = doc["unit_deleted"] | false;
  String msg = doc["message"] | "Gespeichert";

  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
    netState.unitActionOk = true;
    netState.unitActionDeleted = deleted;
    netState.unitActionMessage = msg;
    if (!deleted && !doc["unit"].isNull()) {
      netState.unitDetail = parseUnitDetailFromJson(doc["unit"].as<JsonObject>());
      netState.unitDetailError = "";
    }
    netState.unitActionReady = true;
    netState.dirty = true;
    xSemaphoreGive(netState.mtx);
  }
}

static void workerFetchOrders(const TerminalConfig &c, bool archived = false) {
  auto fail = [&](const String &errMsg) {
    if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
      netState.ordersError = errMsg;
      netState.ordersReady = true;
      netState.dirty = true;
      xSemaphoreGive(netState.mtx);
    }
  };

  if (c.fbToken.length() == 0) {
    fail("NOT_PAIRED");
    return;
  }
  if (!workerConnectWifi(c, false, false)) {
    fail("Kein WLAN - bitte Einstellungen prüfen.");
    return;
  }

  int code = -1;
  String body;
  String url = buildForgeBaseUrl(c) + "/api/terminal/orders?status=all&archived=" + (archived ? "true" : "false");
  if (!workerHttpRequest(c, false, url, c.fbToken, "", code, body, 12000)) {
    fail("Ungültige ForgeBase-Adresse.");
    return;
  }

  if (code != 200) {
    if (code == 401) { fail("Token ungültig - bitte neu koppeln."); return; }
    if (code == 403) { fail("Aufträge in ForgeBase nicht freigegeben."); return; }
    if (code == 404) { fail("ForgeBase-Server unterstützt Aufträge noch nicht (Update nötig)."); return; }
    fail(code < 0 ? workerDescribeHttpError(code) : ("Server-Fehler HTTP " + String(code)));
    return;
  }

  JsonDocument doc;
  if (deserializeJson(doc, body) != DeserializationError::Ok) {
    fail("JSON-Fehler beim Lesen der Aufträge.");
    return;
  }

  TerminalOrderCounts cnt;
  JsonObject cObj = doc["counts"].as<JsonObject>();
  if (!cObj.isNull()) {
    cnt.all                  = cObj["all"] | 0;
    cnt.archived             = cObj["archived"] | 0;
    cnt.inquiry              = cObj["inquiry"] | 0;
    cnt.awaitingConfirmation = cObj["awaiting_confirmation"] | 0;
    cnt.production           = cObj["production"] | 0;
    cnt.shipping             = cObj["shipping"] | 0;
    cnt.completed            = cObj["completed"] | 0;
    cnt.rejected             = cObj["rejected"] | 0;
    cnt.cancelled            = cObj["cancelled"] | 0;
  }

  std::vector<TerminalOrderSummary> list;
  JsonArray arr = doc["orders"].as<JsonArray>();
  for (JsonObject obj : arr) {
    TerminalOrderSummary o;
    o.id                     = obj["id"] | 0;
    o.orderNumber            = toLvglText(obj["order_number"] | "");
    o.title                  = toLvglText(obj["title"] | "Auftrag");
    o.customerName           = toLvglText(obj["customer_name"] | "");
    o.status                 = String(obj["status"] | "production");
    o.statusLabel            = toLvglText(obj["status_label"] | "Fertigung");
    o.isArchived             = obj["is_archived"] | false;
    o.priority               = obj["priority"] | "normal";
    o.priorityLabel          = toLvglText(obj["priority_label"] | "Normal");
    o.dueDate                = toLvglText(obj["due_date"] | "");
    o.dueIso                 = String(obj["due_iso"] | "");
    o.dueBucket              = String(obj["due_bucket"] | "none");
    o.isOverdue              = obj["is_overdue"] | false;
    o.grossPrice             = obj["gross_price"] | 0.0f;
    o.positionsCount         = obj["positions_count"] | 0;
    o.donePositionsCount     = obj["done_positions_count"] | 0;
    o.printingPositionsCount = obj["printing_positions_count"] | 0;
    o.printHoursText         = toLvglText(obj["print_hours_text"] | "");
    o.weightText             = toLvglText(obj["weight_text"] | "");
    o.deviceName             = toLvglText(obj["device_name"] | "");
    o.materialName           = toLvglText(obj["material_name"] | "");
    for (JsonVariant dv : obj["device_names"].as<JsonArray>()) {
      String s = toLvglText(dv.as<const char *>() ? dv.as<const char *>() : "");
      if (s.length() > 0) o.deviceNames.push_back(s);
    }
    if (o.deviceNames.empty() && o.deviceName.length() > 0) o.deviceNames.push_back(o.deviceName);
    for (JsonVariant mv : obj["material_names"].as<JsonArray>()) {
      String s = toLvglText(mv.as<const char *>() ? mv.as<const char *>() : "");
      if (s.length() > 0) o.materialNames.push_back(s);
    }
    if (o.materialNames.empty() && o.materialName.length() > 0) o.materialNames.push_back(o.materialName);
    list.push_back(o);
  }

  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
    netState.orders = list;
    netState.ordersCounts = cnt;
    netState.ordersArchivedLoaded = archived;
    netState.ordersError = "";
    netState.ordersUpdatedMs = millis();
    netState.lastBackendOk = true;
    netState.ordersReady = true;
    netState.dirty = true;
    xSemaphoreGive(netState.mtx);
  }
}

static void workerFetchOrderDetail(const TerminalConfig &c, int orderId) {
  auto fail = [&](const String &errMsg) {
    if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
      netState.orderDetail = TerminalOrderDetail();
      netState.orderDetailError = errMsg;
      netState.orderDetailReady = true;
      netState.dirty = true;
      xSemaphoreGive(netState.mtx);
    }
  };

  if (c.fbToken.length() == 0) {
    fail("Gerät ist nicht gekoppelt.");
    return;
  }
  if (!workerConnectWifi(c, false, false)) {
    fail("Kein WLAN.");
    return;
  }

  int code = -1;
  String body;
  String url = buildForgeBaseUrl(c) + "/api/terminal/orders/" + String(orderId);
  if (!workerHttpRequest(c, false, url, c.fbToken, "", code, body, 10000)) {
    fail("Ungültige URL.");
    return;
  }

  if (code != 200) {
    if (code == 403) { fail("Aufträge in ForgeBase nicht freigegeben."); return; }
    if (code == 404) { fail("Auftrag nicht gefunden."); return; }
    fail(code < 0 ? workerDescribeHttpError(code) : ("Fehler HTTP " + String(code)));
    return;
  }

  JsonDocument doc;
  if (deserializeJson(doc, body) != DeserializationError::Ok) {
    fail("JSON-Fehler bei Auftragsdetails.");
    return;
  }

  TerminalOrderDetail det;
  det.valid              = true;
  det.id                 = doc["id"] | orderId;
  det.orderNumber        = toLvglText(doc["order_number"] | "");
  det.title              = toLvglText(doc["title"] | "Auftrag");
  det.customerName       = toLvglText(doc["customer_name"] | "");
  det.customerContact    = toLvglText(doc["customer_contact"] | "");
  det.sourceLabel        = toLvglText(doc["source_label"] | "");
  det.status             = doc["status"] | "active";
  det.statusLabel        = toLvglText(doc["status_label"] | "Aktiv");
  det.priority           = doc["priority"] | "normal";
  det.priorityLabel      = toLvglText(doc["priority_label"] | "Normal");
  det.dueDate            = toLvglText(doc["due_date"] | "");
  det.createdAtText      = toLvglText(doc["created_at_text"] | "");
  det.isOverdue          = doc["is_overdue"] | false;
  det.printHoursText     = toLvglText(doc["print_hours_text"] | "");
  det.weightText         = toLvglText(doc["weight_text"] | "");
  det.deviceSummary      = toLvglText(doc["device_summary"] | "");
  det.netTotalText       = toLvglText(doc["net_total_text"] | "");
  det.grossTotalText     = toLvglText(doc["gross_total_text"] | "");
  det.hasThumbnail       = doc["has_thumbnail"] | false;
  det.notes              = toLvglText(doc["notes"] | "");
  det.positionsCount     = doc["positions_count"] | 0;
  det.donePositionsCount = doc["done_positions_count"] | 0;

  JsonArray posArr = doc["positions"].as<JsonArray>();
  for (JsonObject pObj : posArr) {
    TerminalOrderPosition p;
    p.positionNumber  = pObj["position_number"] | 1;
    p.title           = toLvglText(pObj["title"] | "Position");
    p.categoryLabel   = toLvglText(pObj["category_label"] | "3D Druck");
    p.status          = pObj["status"] | "open";
    p.statusLabel     = toLvglText(pObj["status_label"] | "Offen");
    p.quantity        = pObj["quantity"] | 1;
    p.deviceName      = toLvglText(pObj["device_name"] | "");
    p.materialSummary = toLvglText(pObj["material_summary"] | "");
    p.colorHex        = pObj["color_hex"] | "";
    JsonArray hexArr  = pObj["color_hexes"].as<JsonArray>();
    for (JsonVariant hv : hexArr) {
      String hs = hv | "";
      if (hs.length() >= 4) p.colorHexes.push_back(hs);
    }
    if (p.colorHexes.empty() && p.colorHex.length() >= 4) {
      p.colorHexes.push_back(p.colorHex);
    }
    p.printHoursText  = toLvglText(pObj["print_hours_text"] | "");
    p.notes           = toLvglText(pObj["notes"] | "");
    p.filesSummary    = toLvglText(pObj["files_summary"] | "");
    det.positions.push_back(p);
  }

  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
    netState.orderDetail = det;
    netState.orderDetailError = "";
    netState.lastBackendOk = true;
    netState.orderDetailReady = true;
    netState.dirty = true;
    xSemaphoreGive(netState.mtx);
  }
}

static void workerFetchOrderThumbnail(const TerminalConfig &c, int orderId) {
  auto finish = [&](uint8_t *buf, uint16_t w, uint16_t h, const String &errMsg) {
    if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
      if (netState.orderThumbBuf) {
        free(netState.orderThumbBuf);
        netState.orderThumbBuf = nullptr;
      }
      netState.orderThumbId = orderId;
      netState.orderThumbBuf = buf;
      netState.orderThumbW = w;
      netState.orderThumbH = h;
      netState.orderThumbError = errMsg;
      netState.orderThumbReady = true;
      netState.dirty = true;
      xSemaphoreGive(netState.mtx);
    } else if (buf) {
      free(buf);
    }
  };

  if (c.fbToken.length() == 0) {
    finish(nullptr, 0, 0, "Nicht gekoppelt.");
    return;
  }
  uint8_t *buf = nullptr;
  uint16_t w = 0, h = 0;
  int code = -1;
  String err;
  String url = buildForgeBaseUrl(c) + "/api/terminal/orders/" + String(orderId) + "/thumbnail.rgb565?w=160&h=160";
  if (!workerHttpGetFb565(c, url, c.fbToken, buf, w, h, code, err, 10000)) {
    finish(nullptr, 0, 0, err.length() > 0 ? err : "Kein Vorschaubild.");
    return;
  }
  finish(buf, w, h, "");
}

static void workerSetOtaStatus(const String &msg, StatusTone tone, int pct = -1, bool busy = false, int overlayMode = -1) {
  // overlayMode: -1 = unveraendert, 0 = ausblenden, 1 = dunkles Vollbild-Overlay anzeigen
  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
    netState.otaStatusText = msg;
    netState.otaTone = tone;
    if (pct >= 0) netState.otaProgressPct = pct;
    netState.otaBusy = busy;
    if (overlayMode == 0) netState.otaOverlayVisible = false;
    else if (overlayMode == 1) netState.otaOverlayVisible = true;
    netState.otaDirty = true;
    netState.dirty = true;
    xSemaphoreGive(netState.mtx);
  }
}

static void workerOtaCheck(const TerminalConfig &c, bool silent = false) {
  if (c.fbToken.length() == 0) {
    if (!silent) workerSetOtaStatus("Bitte Terminal zuerst mit ForgeBase koppeln.", TONE_AMBER, 0, false);
    return;
  }
  if (!workerConnectWifi(c, false, false)) {
    if (!silent) workerSetOtaStatus("Kein WLAN verfügbar.", TONE_RED, 0, false);
    return;
  }
  if (!silent) workerSetOtaStatus("Suche nach neuem GitHub-Release über ForgeBase...", TONE_MUTED, 0, true);

  int code = -1;
  String body;
  String checkUrl = buildForgeBaseUrl(c) + "/api/terminal/ota/check" + (silent ? "" : "?refresh=true");
  if (!workerHttpRequest(c, false, checkUrl, c.fbToken, "", code, body, 15000)) {
    if (!silent) workerSetOtaStatus("Ungültige ForgeBase-Adresse.", TONE_RED, 0, false);
    return;
  }
  if (code != 200) {
    if (!silent) {
      workerSetOtaStatus(
        code < 0 ? workerDescribeHttpError(code) : ("Update-Prüfung fehlgeschlagen (HTTP " + String(code) + ")"),
        TONE_RED, 0, false
      );
    }
    return;
  }

  JsonDocument doc;
  if (deserializeJson(doc, body) != DeserializationError::Ok) {
    if (!silent) workerSetOtaStatus("Ungültige Update-Antwort vom Server.", TONE_RED, 0, false);
    return;
  }

  String latest = doc["latest_version"] | "";
  bool avail = doc["update_available"] | false;
  bool hasAsset = doc["has_ota_asset"] | false;
  uint32_t sz = doc["size_bytes"] | 0;
  String notes = doc["release_notes"] | "";
  String errDetail = doc["error"] | "";

  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
    netState.otaLatestVersion = latest;
    netState.otaUpdateAvailable = (avail && hasAsset);
    netState.otaSizeBytes = sz;
    netState.otaReleaseNotes = notes;
    netState.otaBusy = false;
    netState.otaProgressPct = 0;
    if (errDetail.length() > 0 && latest.length() == 0) {
      netState.otaStatusText = errDetail;
      netState.otaTone = TONE_AMBER;
    } else if (avail && hasAsset) {
      netState.otaStatusText = "Neues Update v" + latest + " verfügbar (" + String((sz + 512) / 1024) + " KB).";
      netState.otaTone = TONE_GREEN;
    } else if (avail && !hasAsset) {
      netState.otaStatusText = "Release v" + latest + " gefunden, aber noch ohne OTA-Binary.";
      netState.otaTone = TONE_AMBER;
    } else if (latest.length() > 0) {
      netState.otaStatusText = "Firmware ist aktuell (v" TERMINAL_FW_VERSION ").";
      netState.otaTone = TONE_GREEN;
    } else {
      netState.otaStatusText = "Noch kein GitHub-Release veröffentlicht.";
      netState.otaTone = TONE_MUTED;
    }
    netState.otaDirty = true;
    netState.dirty = true;
    xSemaphoreGive(netState.mtx);
  }
}

static void workerOtaInstall(const TerminalConfig &c) {
  if (c.fbToken.length() == 0) {
    workerSetOtaStatus("Terminal ist nicht gekoppelt.", TONE_RED, 0, false, 0);
    return;
  }

  // Dunklen Vollbild-Update-Bildschirm sofort einblenden (kein Flackern waehrend Download!)
  workerSetOtaStatus("Verbinde mit WLAN & ForgeBase...", TONE_MUTED, 2, true, 1);

  if (!workerConnectWifi(c, false, false)) {
    workerSetOtaStatus("Kein WLAN für Update verfügbar.", TONE_RED, 0, false, 0);
    return;
  }

  WiFi.setSleep(false);
  esp_wifi_set_ps(WIFI_PS_NONE);

  // =========================================================================
  // PHASE 1 (5% -> 75%): Komplette Firmware mit automatischem Range-Resume
  // und bis zu 8 Versuchen in den 8 MB OPI-PSRAM laden!
  // Keine Flash-Schreibvorgaenge waehrend des Downloads -> 0 % Display-Flackern,
  // immun gegen kurze WLAN-Aussetzer & anschliessende SHA-256-Pruefung.
  // =========================================================================
  String url = buildForgeBaseUrl(c) + "/api/terminal/ota/download";
  uint8_t *psramBuf = nullptr;
  size_t totalLen = 0;
  size_t got = 0;
  String expectedSha256 = "";
  String lastErrMsg = "Download fehlgeschlagen.";
  int lastReportedPct = 4;
  size_t lastAttemptGot = 0;

  const int MAX_ATTEMPTS = 8;
  const char *collectHdrs[] = {"X-Firmware-SHA256", "X-Firmware-Total-Size", "Content-Range"};

  for (int attempt = 1; attempt <= MAX_ATTEMPTS; attempt++) {
    if (attempt > 1) {
      bool noProgress = (got == lastAttemptGot);
      workerSetOtaStatus(
        "Setze Download fort (" + String(got / 1024) + (totalLen > 0 ? (" / " + String(totalLen / 1024) + " KB") : " KB") +
          ", Versuch " + String(attempt) + "/" + String(MAX_ATTEMPTS) + ")...",
        TONE_AMBER, lastReportedPct > 5 ? lastReportedPct : 5, true, 1
      );
      vTaskDelay(pdMS_TO_TICKS(450));
      // Bei Verbindungsverlust ODER wenn ein Versuch gar kein Byte brachte (Zombie-WLAN):
      // WLAN sauber neu aufbauen!
      bool forceWifiHeal = (WiFi.status() != WL_CONNECTED) || (noProgress && (attempt == 3 || attempt == 5 || attempt == 7));
      if (forceWifiHeal) {
        if (!workerConnectWifi(c, WiFi.status() == WL_CONNECTED, false)) {
          lastErrMsg = "WLAN während Download verloren.";
          continue;
        }
        WiFi.setSleep(false);
        esp_wifi_set_ps(WIFI_PS_NONE);
        vTaskDelay(pdMS_TO_TICKS(250));
      }
    } else {
      workerSetOtaStatus("Fordere Firmware-Datei von ForgeBase an...", TONE_MUTED, 4, true, 1);
    }
    lastAttemptGot = got;

    WiFiClient client;
    client.setNoDelay(true);
    HTTPClient http;
    http.useHTTP10(true);
    http.setReuse(false);
    http.setConnectTimeout(12000);
    http.setTimeout(35000);
    http.collectHeaders(collectHdrs, 3);

    if (!http.begin(client, url)) {
      lastErrMsg = "Ungültige Download-URL.";
      break;
    }
    http.addHeader("X-Terminal-Token", c.fbToken);
    http.addHeader("X-Terminal-Firmware", TERMINAL_FW_VERSION);

    bool requestedRange = (psramBuf != nullptr && totalLen > 0 && got > 0 && got < totalLen);
    if (requestedRange) {
      http.addHeader("Range", "bytes=" + String((unsigned long)got) + "-" + String((unsigned long)(totalLen - 1)));
    }

    int code = http.GET();
    if (code != 200 && code != 206) {
      lastErrMsg = (code < 0)
        ? workerDescribeHttpError(code)
        : ("Download fehlgeschlagen (HTTP " + String(code) + ")");
      http.end();
      client.stop();
      if (code == 401 || code == 403 || code == 404) {
        break; // Permanente Fehler nicht wiederholen
      }
      continue;
    }

    String hdrSha = http.header("X-Firmware-SHA256");
    hdrSha.trim();
    hdrSha.toLowerCase();
    if (hdrSha.length() == 64 && expectedSha256.length() == 0) {
      expectedSha256 = hdrSha;
    }

    int respSize = http.getSize();
    if (!requestedRange || code == 200) {
      // Vollstaendiger Download (oder aelterer Server ohne Range-Support)
      if (respSize <= 65536 || respSize > (4 * 1024 * 1024)) {
        lastErrMsg = "Ungültige Firmware-Größe (" + String(respSize) + " Bytes).";
        http.end();
        client.stop();
        break;
      }
      if (!psramBuf || totalLen != (size_t)respSize) {
        if (psramBuf) {
          heap_caps_free(psramBuf);
          psramBuf = nullptr;
        }
        totalLen = (size_t)respSize;
        psramBuf = (uint8_t *)heap_caps_malloc(totalLen, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!psramBuf) {
          lastErrMsg = "Zu wenig PSRAM für Firmware-Puffer (" + String(totalLen / 1024) + " KB).";
          http.end();
          client.stop();
          break;
        }
      }
      got = 0;
      lastReportedPct = 5;
      workerSetOtaStatus("Lade Firmware herunter... 0 / " + String(totalLen / 1024) + " KB", TONE_MUTED, 5, true, 1);
    } else {
      // HTTP 206 Partial Content: nahtlos ab 'got' weiterschreiben
      if (respSize > 0 && (got + (size_t)respSize) != totalLen) {
        // Server hat evtl. neue Version oder unerwartete Range -> neu beginnen
        http.end();
        client.stop();
        got = 0;
        continue;
      }
    }

    WiFiClient *stream = http.getStreamPtr();
    uint32_t lastReadMs = millis();
    uint32_t disconnectedSinceMs = 0;

    while (got < totalLen) {
      int avail = stream->available();
      if (avail > 0) {
        disconnectedSinceMs = 0;
        size_t toRead = (size_t)avail > 4096 ? 4096 : (size_t)avail;
        size_t remain = totalLen - got;
        if (toRead > remain) toRead = remain;
        int n = stream->read(psramBuf + got, toRead);
        if (n > 0) {
          lastReadMs = millis();
          got += (size_t)n;
          int dlPct = (int)((got * 100ULL) / totalLen);
          int uiPct = 5 + (dlPct * 70) / 100; // 5..75 %
          if (uiPct >= lastReportedPct + 2 || got == totalLen) {
            lastReportedPct = uiPct;
            workerSetOtaStatus(
              "Lade Firmware herunter... " + String(got / 1024) + " / " + String(totalLen / 1024) + " KB",
              TONE_MUTED, uiPct, true, 1
            );
          }
          vTaskDelay(1);
        }
      } else {
        if (!stream->connected()) {
          // 350 ms Nachlaufzeit, damit letzte TCP-Pakete aus dem LwIP-Puffer noch sicher geleert werden!
          if (disconnectedSinceMs == 0) {
            disconnectedSinceMs = millis();
          } else if ((millis() - disconnectedSinceMs) > 350UL) {
            lastErrMsg = "Verbindung unterbrochen (" + String(got / 1024) + " / " + String(totalLen / 1024) + " KB).";
            break;
          }
        }
        if ((millis() - lastReadMs) > 12000UL) {
          lastErrMsg = "Download-Zeitüberschreitung (" + String(got / 1024) + " / " + String(totalLen / 1024) + " KB).";
          break;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
      }
    }

    http.end();
    client.stop();

    if (got == totalLen) {
      break; // Komplett heruntergeladen!
    }
  }

  if (!psramBuf || totalLen == 0 || got != totalLen) {
    if (psramBuf) heap_caps_free(psramBuf);
    workerSetOtaStatus(
      totalLen > 0
        ? ("Download abgebrochen (" + String(got / 1024) + " / " + String(totalLen / 1024) + " KB): " + lastErrMsg)
        : lastErrMsg,
      TONE_RED, 0, false, 0
    );
    return;
  }

  // ESP32-Firmware-Magic-Byte (0xE9) pruefen, bevor der Flash ueberhaupt angefasst wird
  if (psramBuf[0] != 0xE9) {
    heap_caps_free(psramBuf);
    workerSetOtaStatus("Ungültige Firmware-Datei (ESP32-Header fehlerhaft).", TONE_RED, 0, false, 0);
    return;
  }

  // SHA-256 Integritaetspruefung (sofern vom ForgeBase-Server geliefert)
  if (expectedSha256.length() == 64) {
    workerSetOtaStatus("Prüfe Prüfsumme (SHA-256)...", TONE_MUTED, 76, true, 1);
    uint8_t digest[32];
    mbedtls_sha256(psramBuf, totalLen, digest, 0);
    char hexBuf[65];
    static const char hexChars[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
      hexBuf[i * 2] = hexChars[(digest[i] >> 4) & 0x0F];
      hexBuf[i * 2 + 1] = hexChars[digest[i] & 0x0F];
    }
    hexBuf[64] = '\0';
    if (!expectedSha256.equalsIgnoreCase(String(hexBuf))) {
      heap_caps_free(psramBuf);
      workerSetOtaStatus("Prüfsummenfehler (SHA-256) – Flash wurde nicht verändert.", TONE_RED, 0, false, 0);
      return;
    }
  }

  // =========================================================================
  // PHASE 2 (78% -> 100%): Flash-Schreiben ueber 4 KB internen SRAM-Puffer!
  // Core-1 LVGL & RGB-Resync pausieren waehrenddessen sauber (g_otaFlashing),
  // Backlight kurz aus -> 0 % Flackern & maximale Flash-Stabilitaet.
  // =========================================================================
  workerSetOtaStatus("Download geprüft – schreibe in Flash (Display kurz dunkel)...", TONE_MUTED, 78, true, 1);
  vTaskDelay(pdMS_TO_TICKS(450));

  uint8_t *sramChunk = (uint8_t *)heap_caps_malloc(4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!sramChunk) {
    heap_caps_free(psramBuf);
    workerSetOtaStatus("Zu wenig interner SRAM für Flash-Puffer.", TONE_RED, 0, false, 0);
    return;
  }

  g_otaFlashing = true;
  vTaskDelay(pdMS_TO_TICKS(60));
  setBacklight(false);
  vTaskDelay(pdMS_TO_TICKS(40));

  if (!Update.begin(totalLen, U_FLASH)) {
    String err = String(Update.errorString());
    heap_caps_free(sramChunk);
    heap_caps_free(psramBuf);
    g_otaFlashing = false;
    setBacklight(true);
    resyncRgbDisplay();
    workerSetOtaStatus("OTA-Start fehlgeschlagen: " + err + " (OTA-Partition?)", TONE_RED, 0, false, 0);
    return;
  }

  size_t written = 0;
  bool writeFailed = false;
  String writeErr = "";

  while (written < totalLen) {
    size_t n = totalLen - written;
    if (n > 4096) n = 4096;
    // Niemals direkt aus PSRAM in Update.write() flashen -> ueber internen SRAM kopieren!
    memcpy(sramChunk, psramBuf + written, n);
    size_t w = Update.write(sramChunk, n);
    if (w != n) {
      writeFailed = true;
      writeErr = String(Update.errorString());
      break;
    }
    written += w;
    // Nach jedem 4-KB-Block kurz abgeben -> fuettert Core-0 Task-Watchdog zuverlaessig!
    vTaskDelay(pdMS_TO_TICKS(2));
  }

  heap_caps_free(sramChunk);
  heap_caps_free(psramBuf);

  if (writeFailed) {
    Update.abort();
    g_otaFlashing = false;
    resyncRgbDisplay();
    vTaskDelay(pdMS_TO_TICKS(40));
    setBacklight(true);
    workerSetOtaStatus("Flash-Schreibfehler: " + writeErr, TONE_RED, 0, false, 0);
    return;
  }

  if (!Update.end(true) || !Update.isFinished()) {
    String err = String(Update.errorString());
    g_otaFlashing = false;
    resyncRgbDisplay();
    vTaskDelay(pdMS_TO_TICKS(40));
    setBacklight(true);
    workerSetOtaStatus("OTA-Abschluss fehlgeschlagen: " + err, TONE_RED, 0, false, 0);
    return;
  }

  g_otaFlashing = false;
  workerSetOtaStatus("Update erfolgreich installiert! Starte neu...", TONE_GREEN, 100, true, 1);
  resyncRgbDisplay();
  vTaskDelay(pdMS_TO_TICKS(80));
  setBacklight(true);
  vTaskDelay(pdMS_TO_TICKS(900));
  ESP.restart();
}

static void workerSetBootState(uint8_t wifiSt, const String &wifiTxt,
                               uint8_t beSt, const String &beTxt,
                               uint8_t dataSt, const String &dataTxt,
                               bool done) {
  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
    netState.bootWifiState = wifiSt;
    netState.bootWifiText = wifiTxt;
    netState.bootBackendState = beSt;
    netState.bootBackendText = beTxt;
    netState.bootDataState = dataSt;
    netState.bootDataText = dataTxt;
    netState.bootCheckDone = done;
    netState.dirty = true;
    xSemaphoreGive(netState.mtx);
  }
}

static void workerBootCheck(const TerminalConfig &c) {
  if (c.wifiSsid.length() == 0) {
    workerSetBootState(
      2, "Noch nicht eingerichtet",
      2, "Einrichtung erforderlich",
      2, "Starte Ersteinrichtungs-Assistent...",
      true
    );
    return;
  }

  workerSetBootState(
    0, "Verbinde mit „" + c.wifiSsid + "“...",
    0, "Warte auf WLAN...",
    0, "Warte auf ForgeBase...",
    false
  );

  if (!workerConnectWifi(c, false, false)) {
    workerSetBootState(
      3, workerDescribeWifiError(),
      3, "Ohne WLAN nicht erreichbar",
      2, "Offline-Start (Daten nicht geladen)",
      true
    );
    return;
  }

  String wifiOkTxt = "Verbunden (" + WiFi.localIP().toString() + ", " + String(WiFi.RSSI()) + " dBm)";

  if (c.fbToken.length() == 0) {
    workerSetBootState(
      1, wifiOkTxt,
      2, "Noch nicht mit ForgeBase gekoppelt",
      2, "Kopplung über Assistent oder Einstellungen",
      true
    );
    return;
  }

  workerSetBootState(
    1, wifiOkTxt,
    0, "Prüfe ForgeBase (" + c.fbHost + ":" + String(c.fbPort) + ")...",
    0, "Lade Geräte...",
    false
  );

  workerFetchDevices(c);

  bool beOk = false;
  String devErr;
  size_t devCount = 0;
  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
    beOk = netState.lastBackendOk;
    devErr = netState.devicesError;
    devCount = netState.devices.size();
    xSemaphoreGive(netState.mtx);
  }

  if (!beOk) {
    workerSetBootState(
      1, wifiOkTxt,
      3, devErr.length() > 0 ? devErr : "ForgeBase nicht erreichbar",
      2, "Offline-Start (Prüfung in Einstellungen möglich)",
      true
    );
    return;
  }

  String tName = c.fbTerminalName.length() > 0 ? c.fbTerminalName : "Terminal";
  String beOkTxt = "Verbunden als " + tName + " (" + c.fbHost + ")";

  workerSetBootState(
    1, wifiOkTxt,
    1, beOkTxt,
    0, String(devCount) + " Geräte geladen – lade Material, Aufträge & Update...",
    false
  );

  workerFetchMaterials(c, false);
  workerFetchOrders(c, false);
  workerFetchDisplayTodos(c);
  workerOtaCheck(c, true);

  int matTotal = 0;
  size_t ordCount = 0;
  bool otaAvail = false;
  String otaVer;
  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
    matTotal = netState.materialsTotalCount;
    ordCount = netState.orders.size();
    otaAvail = netState.otaUpdateAvailable;
    otaVer = netState.otaLatestVersion;
    xSemaphoreGive(netState.mtx);
  }

  String dataTxt = String(devCount) + " Geräte  |  " + String(matTotal) + " Material  |  " + String(ordCount) + " Aufträge";
  if (otaAvail && otaVer.length() > 0) {
    dataTxt += "  |  Update v" + otaVer + " verfügbar";
  }

  workerSetBootState(1, wifiOkTxt, 1, beOkTxt, 1, dataTxt, true);
}

static void netWorkerTask(void *pvParameters) {
  for (;;) {
    NetJobType job = NET_JOB_NONE;
    TerminalConfig c;
    String pCode;
    int devId = 0;

    if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
      if (netState.pendingJob != NET_JOB_NONE) {
        job = netState.pendingJob;
        netState.pendingJob = NET_JOB_NONE;
        c = netState.jobCfg;
        pCode = netState.jobPairingCode;
        devId = netState.jobDeviceId;
      }
      xSemaphoreGive(netState.mtx);
    }

    if (job == NET_JOB_NONE) {
      vTaskDelay(pdMS_TO_TICKS(40));
      continue;
    }

    switch (job) {
      case NET_JOB_BOOT_CHECK:
        workerBootCheck(c);
        break;
      case NET_JOB_WIFI_CONNECT:
        if (workerConnectWifi(c, true, true)) {
          workerSetSettingsStatus("WLAN verbunden (" + WiFi.localIP().toString() + ")", TONE_GREEN);
        } else {
          workerSetSettingsStatus(workerDescribeWifiError(), TONE_RED);
        }
        break;
      case NET_JOB_BACKEND_TEST:
        workerTestBackend(c);
        break;
      case NET_JOB_PAIR_TERMINAL:
        workerPairTerminal(c, pCode);
        break;
      case NET_JOB_WIFI_SCAN:
        workerRunWifiScan(c);
        break;
      case NET_JOB_FETCH_DEVICES:
        workerFetchDevices(c);
        break;
      case NET_JOB_FETCH_DEVICE_DETAIL:
        workerFetchDeviceDetail(c, devId);
        break;
      case NET_JOB_FETCH_DEVICE_CAMERA:
        workerFetchDeviceCamera(c, devId);
        break;
      case NET_JOB_FETCH_MATERIALS:
        workerFetchMaterials(c, devId != 0);
        break;
      case NET_JOB_FETCH_DRYING:
        workerFetchDrying(c);
        break;
      case NET_JOB_FETCH_MATERIAL_UNITS:
        workerFetchMaterialUnits(c, devId);
        break;
      case NET_JOB_FETCH_UNIT_DETAIL:
        workerFetchUnitDetail(c, devId);
        break;
      case NET_JOB_FETCH_ORDERS:
        workerFetchOrders(c, devId != 0);
        break;
      case NET_JOB_FETCH_ORDER_DETAIL:
        workerFetchOrderDetail(c, devId);
        break;
      case NET_JOB_FETCH_ORDER_THUMBNAIL:
        workerFetchOrderThumbnail(c, devId);
        break;
      case NET_JOB_FETCH_PRODUCTION:
        workerFetchDisplayProduction(c);
        break;
      case NET_JOB_DISPLAY_START_JOB:
        workerDisplayJobAction(c, true, pCode);
        break;
      case NET_JOB_DISPLAY_SETUP_JOB:
        workerDisplayJobAction(c, false, pCode);
        break;
      case NET_JOB_FETCH_TODOS:
        workerFetchDisplayTodos(c);
        break;
      case NET_JOB_NFC_LOOKUP:
        workerNfcLookup(c, pCode);
        break;
      case NET_JOB_UNIT_ACTION:
        workerUnitAction(c, devId, pCode);
        break;
      case NET_JOB_OTA_CHECK:
        workerOtaCheck(c, devId != 0);
        break;
      case NET_JOB_OTA_INSTALL:
        workerOtaInstall(c);
        break;
      case NET_JOB_SILENT_RECONNECT:
        if (workerConnectWifi(c, false, false) && c.fbToken.length() > 0) {
          workerFetchDevices(c);
          workerFetchMaterials(c, false);
          workerFetchOrders(c, false);
          workerFetchDisplayTodos(c);
          workerOtaCheck(c, true);
        } else if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
          netState.dirty = true;
          xSemaphoreGive(netState.mtx);
        }
        break;
      default:
        break;
    }

    if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
      if (netState.hasQueuedJob) {
        netState.hasQueuedJob = false;
        netState.pendingJob = netState.queuedJob;
        netState.jobCfg = netState.queuedCfg;
        netState.jobPairingCode = netState.queuedPairingCode;
        netState.jobDeviceId = netState.queuedDeviceId;
        netState.updateSettingsLabel = netState.queuedUpdateSettingsLabel;
        // busy bleibt true -> naechste Schleife startet sofort den nachgelagerten Job!
      } else {
        netState.busy = false;
      }
      netState.dirty = true;
      xSemaphoreGive(netState.mtx);
    }
  }
}

bool enqueueNetJob(NetJobType job, bool updateSettingsUi, const String &pairCode, int deviceId) {
  if (!netState.mtx) return false;
  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(100)) != pdTRUE) return false;
  if (netState.busy) {
    // Auto-Refresh/Silent-Reconnect nicht vor einen echten Nutzer-Klick draengeln lassen
    if (job == NET_JOB_SILENT_RECONNECT) {
      xSemaphoreGive(netState.mtx);
      return false;
    }
    netState.hasQueuedJob = true;
    netState.queuedJob = job;
    netState.queuedCfg = cfg;
    netState.queuedPairingCode = pairCode;
    netState.queuedDeviceId = deviceId;
    netState.queuedUpdateSettingsLabel = updateSettingsUi;
    xSemaphoreGive(netState.mtx);
    return true;
  }
  netState.busy = true;
  netState.pendingJob = job;
  netState.jobCfg = cfg;
  netState.jobPairingCode = pairCode;
  netState.jobDeviceId = deviceId;
  netState.updateSettingsLabel = updateSettingsUi;
  xSemaphoreGive(netState.mtx);
  return true;
}

// ============================================================
// NFC WORKER TASK (PN532 an UART2 / Serial0, CORE 0)
// ============================================================
static void requestNfcReinit() {
  if (!nfcState.mtx) return;
  if (xSemaphoreTake(nfcState.mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
    nfcState.reinitRequested = true;
    nfcState.readerReady = false;
    nfcState.readerInfo = "Suche PN532 auf UART2 (GPIO 44/43 & 43/44)...";
    nfcState.dirty = true;
    xSemaphoreGive(nfcState.mtx);
  }
}

static void nfcWorkerTask(void *pvParameters) {
  auto tryInitReader = []() {
    bool ok = pn532.beginAutoPins(44, 43);
    if (xSemaphoreTake(nfcState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
      nfcState.readerReady = ok;
      if (ok) {
        nfcState.readerInfo = pn532.getFirmwareString() +
                              "  |  UART2 (RX=GPIO" + String(pn532.getRxPin()) +
                              ", TX=GPIO" + String(pn532.getTxPin()) +
                              ")  |  Bereit";
      } else {
        nfcState.readerInfo = "Kein PN532 auf UART2  |  Diag: " + pn532.getLastDiag();
      }
      nfcState.dirty = true;
      xSemaphoreGive(nfcState.mtx);
    }
  };

  vTaskDelay(pdMS_TO_TICKS(250));
  tryInitReader();

  String activeUid = "";
  uint8_t missCount = 0;

  for (;;) {
    bool doReinit = false;
    if (xSemaphoreTake(nfcState.mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
      if (nfcState.reinitRequested) {
        nfcState.reinitRequested = false;
        doReinit = true;
      }
      xSemaphoreGive(nfcState.mtx);
    }

    if (doReinit) {
      activeUid = "";
      missCount = 0;
      tryInitReader();
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }

    if (!pn532.isReady() || screenIsSleeping || netState.otaBusy) {
      vTaskDelay(pdMS_TO_TICKS(250));
      continue;
    }

    PN532TagInfo tag;
    if (pn532.readPassiveTarget(tag, 160)) {
      missCount = 0;
      bool isNewEvent = (tag.uidHex != activeUid);
      activeUid = tag.uidHex;
      if (isNewEvent) {
        if (xSemaphoreTake(nfcState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
          nfcState.hasTag = true;
          nfcState.cardOnReader = true;
          nfcState.scanCount++;
          nfcState.lastScanMs = millis();
          nfcState.lastTag = tag;
          nfcState.dirty = true;
          xSemaphoreGive(nfcState.mtx);
        }
      }
      vTaskDelay(pdMS_TO_TICKS(180));
    } else {
      if (activeUid.length() > 0) {
        missCount++;
        if (missCount >= 2) {
          activeUid = "";
          missCount = 0;
          if (xSemaphoreTake(nfcState.mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
            nfcState.cardOnReader = false;
            nfcState.dirty = true;
            xSemaphoreGive(nfcState.mtx);
          }
        }
      }
      vTaskDelay(pdMS_TO_TICKS(130));
    }
  }
}

// ============================================================
// UI-BAUSTEINE
// ============================================================
static lv_obj_t *createStyledCard(lv_obj_t *parent, lv_coord_t w, lv_coord_t h, lv_coord_t radius = 16) {
  lv_obj_t *card = lv_obj_create(parent);
  lv_obj_set_size(card, w, h);
  lv_obj_set_style_bg_color(card, COL_CARD, 0);
  lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
  lv_obj_set_style_border_color(card, COL_BORDER, 0);
  lv_obj_set_style_border_width(card, 1, 0);
  lv_obj_set_style_radius(card, radius, 0);
  lv_obj_set_style_pad_all(card, 14, 0);
  lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);
  return card;
}

static lv_obj_t *createSubScreenHeader(lv_obj_t *parent, const char *title, lv_event_cb_t backCb, lv_obj_t **outTitleLbl = nullptr) {
  lv_obj_t *header = lv_obj_create(parent);
  lv_obj_set_size(header, SCREEN_W, 60);
  lv_obj_align(header, LV_ALIGN_TOP_MID, 0, 0);
  lv_obj_set_style_bg_color(header, COL_CARD_DARK, 0);
  lv_obj_set_style_border_color(header, COL_BORDER, 0);
  lv_obj_set_style_border_width(header, 1, 0);
  lv_obj_set_style_border_side(header, LV_BORDER_SIDE_BOTTOM, 0);
  lv_obj_set_style_radius(header, 0, 0);
  lv_obj_set_style_pad_hor(header, 16, 0);
  lv_obj_clear_flag(header, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *btnBack = lv_btn_create(header);
  lv_obj_set_size(btnBack, 114, 40);
  lv_obj_align(btnBack, LV_ALIGN_LEFT_MID, 0, 0);
  lv_obj_set_style_bg_color(btnBack, COL_BORDER, 0);
  lv_obj_set_style_radius(btnBack, 10, 0);
  lv_obj_t *lblBack = lv_label_create(btnBack);
  lv_label_set_text(lblBack, LV_SYMBOL_LEFT " Zurück");
  lv_obj_set_style_text_color(lblBack, COL_TEXT, 0);
  lv_obj_center(lblBack);
  lv_obj_add_event_cb(btnBack, backCb, LV_EVENT_CLICKED, nullptr);

  lv_obj_t *lblTitle = lv_label_create(header);
  lv_label_set_text(lblTitle, title);
  lv_obj_set_style_text_font(lblTitle, &fb_font_de_20, 0);
  lv_obj_set_style_text_color(lblTitle, COL_TEXT, 0);
  lv_obj_align(lblTitle, LV_ALIGN_LEFT_MID, 130, 0);
  if (outTitleLbl) *outTitleLbl = lblTitle;

  return header;
}

// ============================================================
// VOLLBILD-EINGABE-EDITOR (QWERTZ, FELD IMMER 100 % SICHTBAR!)
// ============================================================
static void closeInputEditor(bool applyValue) {
  if (applyValue && editorTargetTa && editorTa) {
    lv_textarea_set_text(editorTargetTa, lv_textarea_get_text(editorTa));
  }
  editorTargetTa = nullptr;
  if (editorOverlay) lv_obj_add_flag(editorOverlay, LV_OBJ_FLAG_HIDDEN);
  if (editorKb) lv_keyboard_set_textarea(editorKb, nullptr);
}

static void openInputEditor(lv_obj_t *targetTa, const char *title, bool isSecret, bool numericOnly) {
  if (!editorOverlay || !editorTa || !editorKb || !targetTa) return;
  editorTargetTa = targetTa;
  lv_label_set_text(editorTitleLbl, title);
  lv_textarea_set_text(editorTa, lv_textarea_get_text(targetTa));
  lv_textarea_set_password_mode(editorTa, false);
  lv_textarea_set_cursor_pos(editorTa, LV_TEXTAREA_CURSOR_LAST);

  if (editorBtnTogglePass && editorLblTogglePass) {
    if (isSecret) {
      lv_obj_clear_flag(editorBtnTogglePass, LV_OBJ_FLAG_HIDDEN);
      lv_label_set_text(editorLblTogglePass, "Verbergen");
    } else {
      lv_obj_add_flag(editorBtnTogglePass, LV_OBJ_FLAG_HIDDEN);
    }
  }

  lv_keyboard_set_textarea(editorKb, editorTa);
  lv_keyboard_set_mode(editorKb, numericOnly ? LV_KEYBOARD_MODE_NUMBER : LV_KEYBOARD_MODE_TEXT_LOWER);
  lv_obj_clear_flag(editorOverlay, LV_OBJ_FLAG_HIDDEN);
  lv_obj_move_foreground(editorOverlay);
  lv_obj_add_state(editorTa, LV_STATE_FOCUSED);
}

static void buildInputEditorOverlay() {
  if (editorOverlay) {
    lv_obj_del(editorOverlay);
    editorOverlay = nullptr;
  }
  editorOverlay = lv_obj_create(lv_layer_top());
  lv_obj_set_size(editorOverlay, SCREEN_W, SCREEN_H);
  lv_obj_set_pos(editorOverlay, 0, 0);
  lv_obj_set_style_bg_color(editorOverlay, COL_BG, 0);
  lv_obj_set_style_bg_opa(editorOverlay, LV_OPA_COVER, 0);
  lv_obj_set_style_border_width(editorOverlay, 0, 0);
  lv_obj_set_style_radius(editorOverlay, 0, 0);
  lv_obj_set_style_pad_all(editorOverlay, 0, 0);
  lv_obj_clear_flag(editorOverlay, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_flag(editorOverlay, LV_OBJ_FLAG_HIDDEN);

  lv_obj_t *topPanel = lv_obj_create(editorOverlay);
  lv_obj_set_size(topPanel, SCREEN_W, 240);
  lv_obj_set_pos(topPanel, 0, 0);
  lv_obj_set_style_bg_color(topPanel, COL_CARD, 0);
  lv_obj_set_style_border_color(topPanel, COL_BORDER, 0);
  lv_obj_set_style_border_width(topPanel, 1, 0);
  lv_obj_set_style_border_side(topPanel, LV_BORDER_SIDE_BOTTOM, 0);
  lv_obj_set_style_radius(topPanel, 0, 0);
  lv_obj_set_style_pad_all(topPanel, 20, 0);
  lv_obj_clear_flag(topPanel, LV_OBJ_FLAG_SCROLLABLE);

  editorTitleLbl = lv_label_create(topPanel);
  lv_label_set_text(editorTitleLbl, "Eingabe");
  lv_obj_set_style_text_font(editorTitleLbl, &fb_font_de_20, 0);
  lv_obj_set_style_text_color(editorTitleLbl, COL_TEXT, 0);
  lv_obj_set_pos(editorTitleLbl, 0, 0);

  editorTa = lv_textarea_create(topPanel);
  lv_obj_set_size(editorTa, SCREEN_W - 40, 56);
  lv_obj_set_pos(editorTa, 0, 38);
  lv_textarea_set_one_line(editorTa, true);
  lv_obj_set_style_text_font(editorTa, &fb_font_de_20, 0);
  lv_obj_set_style_bg_color(editorTa, COL_CARD_DARK, 0);
  lv_obj_set_style_border_color(editorTa, COL_BLUE, 0);
  lv_obj_set_style_border_width(editorTa, 2, 0);
  lv_obj_set_style_text_color(editorTa, COL_TEXT, 0);
  lv_obj_set_style_radius(editorTa, 12, 0);
  lv_obj_set_style_pad_ver(editorTa, 14, 0);
  lv_obj_set_style_pad_hor(editorTa, 14, 0);

  lv_obj_t *btnCancel = lv_btn_create(topPanel);
  lv_obj_set_size(btnCancel, 150, 48);
  lv_obj_set_pos(btnCancel, 0, 122);
  lv_obj_set_style_bg_color(btnCancel, COL_BORDER, 0);
  lv_obj_set_style_radius(btnCancel, 10, 0);
  lv_obj_t *lCan = lv_label_create(btnCancel);
  lv_label_set_text(lCan, LV_SYMBOL_CLOSE "  Abbrechen");
  lv_obj_set_style_text_color(lCan, COL_TEXT, 0);
  lv_obj_center(lCan);
  lv_obj_add_event_cb(btnCancel, [](lv_event_t *) { closeInputEditor(false); }, LV_EVENT_CLICKED, nullptr);

  lv_obj_t *btnClear = lv_btn_create(topPanel);
  lv_obj_set_size(btnClear, 130, 48);
  lv_obj_set_pos(btnClear, 166, 122);
  lv_obj_set_style_bg_color(btnClear, COL_CARD_DARK, 0);
  lv_obj_set_style_border_color(btnClear, COL_BORDER, 0);
  lv_obj_set_style_border_width(btnClear, 1, 0);
  lv_obj_set_style_radius(btnClear, 10, 0);
  lv_obj_t *lClr = lv_label_create(btnClear);
  lv_label_set_text(lClr, LV_SYMBOL_TRASH "  Leeren");
  lv_obj_set_style_text_color(lClr, COL_TEXT, 0);
  lv_obj_center(lClr);
  lv_obj_add_event_cb(btnClear, [](lv_event_t *) {
    if (editorTa) lv_textarea_set_text(editorTa, "");
  }, LV_EVENT_CLICKED, nullptr);

  editorBtnTogglePass = lv_btn_create(topPanel);
  lv_obj_set_size(editorBtnTogglePass, 150, 48);
  lv_obj_set_pos(editorBtnTogglePass, 312, 122);
  lv_obj_set_style_bg_color(editorBtnTogglePass, COL_CARD_DARK, 0);
  lv_obj_set_style_border_color(editorBtnTogglePass, COL_BORDER, 0);
  lv_obj_set_style_border_width(editorBtnTogglePass, 1, 0);
  lv_obj_set_style_radius(editorBtnTogglePass, 10, 0);
  editorLblTogglePass = lv_label_create(editorBtnTogglePass);
  lv_label_set_text(editorLblTogglePass, "Verbergen");
  lv_obj_set_style_text_color(editorLblTogglePass, COL_TEXT, 0);
  lv_obj_center(editorLblTogglePass);
  lv_obj_add_event_cb(editorBtnTogglePass, [](lv_event_t *) {
    if (!editorTa || !editorLblTogglePass) return;
    bool curHidden = lv_textarea_get_password_mode(editorTa);
    lv_textarea_set_password_mode(editorTa, !curHidden);
    lv_label_set_text(editorLblTogglePass, curHidden ? "Verbergen" : "Anzeigen");
  }, LV_EVENT_CLICKED, nullptr);

  lv_obj_t *btnApply = lv_btn_create(topPanel);
  lv_obj_set_size(btnApply, 200, 48);
  lv_obj_align(btnApply, LV_ALIGN_TOP_RIGHT, 0, 122);
  lv_obj_set_style_bg_color(btnApply, COL_GREEN, 0);
  lv_obj_set_style_radius(btnApply, 10, 0);
  lv_obj_t *lApp = lv_label_create(btnApply);
  lv_label_set_text(lApp, LV_SYMBOL_OK "  Übernehmen");
  lv_obj_set_style_text_font(lApp, &fb_font_de_16, 0);
  lv_obj_center(lApp);
  lv_obj_add_event_cb(btnApply, [](lv_event_t *) { closeInputEditor(true); }, LV_EVENT_CLICKED, nullptr);

  editorKb = lv_keyboard_create(editorOverlay);
  lv_keyboard_set_map(editorKb, LV_KEYBOARD_MODE_TEXT_LOWER, qwertz_kb_map_lc, qwertz_kb_ctrl_map);
  lv_keyboard_set_map(editorKb, LV_KEYBOARD_MODE_TEXT_UPPER, qwertz_kb_map_uc, qwertz_kb_ctrl_map);
  lv_keyboard_set_mode(editorKb, LV_KEYBOARD_MODE_TEXT_LOWER);
  lv_obj_set_size(editorKb, SCREEN_W, 240);
  lv_obj_align(editorKb, LV_ALIGN_BOTTOM_MID, 0, 0);
  lv_obj_add_event_cb(editorKb, [](lv_event_t *e) {
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_READY) closeInputEditor(true);
    else if (code == LV_EVENT_CANCEL) closeInputEditor(false);
  }, LV_EVENT_ALL, nullptr);
}

// ============================================================
// SCREEN 1: HOME-SCREEN (APP-KACHEL-LAUNCHER)
// ============================================================
static lv_obj_t *createAppTile(lv_obj_t *parent, lv_coord_t x, lv_coord_t y, lv_coord_t w, lv_coord_t h,
                               const char *iconSym, lv_color_t accentCol,
                               const char *title, const char *subtitle,
                               lv_event_cb_t clickCb, lv_obj_t **outSubLbl = nullptr, bool dimmed = false) {
  lv_obj_t *tile = lv_btn_create(parent);
  lv_obj_set_size(tile, w, h);
  lv_obj_set_pos(tile, x, y);
  lv_obj_set_style_bg_color(tile, COL_CARD, 0);
  lv_obj_set_style_bg_color(tile, COL_PRESSED, LV_STATE_PRESSED);
  lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
  lv_obj_set_style_border_color(tile, dimmed ? COL_BORDER : accentCol, 0);
  lv_obj_set_style_border_width(tile, dimmed ? 1 : 2, 0);
  lv_obj_set_style_border_opa(tile, dimmed ? LV_OPA_70 : LV_OPA_70, 0);
  lv_obj_set_style_radius(tile, 20, 0);
  lv_obj_set_style_shadow_width(tile, 0, 0);
  lv_obj_set_style_pad_all(tile, 16, 0);

  // Runder farbiger Icon-Badge
  lv_obj_t *circle = lv_obj_create(tile);
  lv_obj_set_size(circle, 52, 52);
  lv_obj_align(circle, LV_ALIGN_TOP_LEFT, 0, 0);
  lv_obj_set_style_bg_color(circle, accentCol, 0);
  lv_obj_set_style_bg_opa(circle, dimmed ? LV_OPA_30 : LV_OPA_COVER, 0);
  lv_obj_set_style_border_width(circle, 0, 0);
  lv_obj_set_style_radius(circle, LV_RADIUS_CIRCLE, 0);
  lv_obj_clear_flag(circle, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_clear_flag(circle, LV_OBJ_FLAG_CLICKABLE);

  lv_obj_t *lIcon = lv_label_create(circle);
  lv_label_set_text(lIcon, iconSym);
  lv_obj_set_style_text_font(lIcon, &fb_font_de_24, 0);
  lv_obj_set_style_text_color(lIcon, dimmed ? COL_MUTED : COL_WHITE, 0);
  lv_obj_center(lIcon);

  if (dimmed) {
    lv_obj_t *badge = lv_obj_create(tile);
    lv_obj_set_size(badge, LV_SIZE_CONTENT, 24);
    lv_obj_align(badge, LV_ALIGN_TOP_RIGHT, 0, 2);
    lv_obj_set_style_bg_color(badge, COL_CARD_DARK, 0);
    lv_obj_set_style_border_color(badge, COL_BORDER, 0);
    lv_obj_set_style_border_width(badge, 1, 0);
    lv_obj_set_style_radius(badge, 12, 0);
    lv_obj_set_style_pad_hor(badge, 8, 0);
    lv_obj_set_style_pad_ver(badge, 2, 0);
    lv_obj_clear_flag(badge, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(badge, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *lB = lv_label_create(badge);
    lv_label_set_text(lB, "In Planung");
    lv_obj_set_style_text_font(lB, &fb_font_de_12, 0);
    lv_obj_set_style_text_color(lB, COL_AMBER, 0);
    lv_obj_center(lB);
  }

  lv_obj_t *lTitle = lv_label_create(tile);
  lv_label_set_text(lTitle, title);
  lv_label_set_long_mode(lTitle, LV_LABEL_LONG_DOT);
  lv_obj_set_width(lTitle, w - 32);
  lv_obj_set_style_text_font(lTitle, &fb_font_de_20, 0);
  lv_obj_set_style_text_color(lTitle, dimmed ? COL_MUTED : COL_TEXT, 0);
  lv_obj_align(lTitle, LV_ALIGN_BOTTOM_LEFT, 0, -24);

  lv_obj_t *lSub = lv_label_create(tile);
  lv_label_set_text(lSub, subtitle);
  lv_label_set_long_mode(lSub, LV_LABEL_LONG_DOT);
  lv_obj_set_width(lSub, w - 34);
  lv_obj_set_style_text_font(lSub, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lSub, dimmed ? COL_AMBER : COL_MUTED, 0);
  lv_obj_align(lSub, LV_ALIGN_BOTTOM_LEFT, 0, 0);
  if (outSubLbl) *outSubLbl = lSub;

  if (clickCb) {
    lv_obj_add_event_cb(tile, clickCb, LV_EVENT_CLICKED, nullptr);
  }
  return tile;
}

static void closePowerModal() {
  if (powerModal) {
    lv_obj_del(powerModal);
    powerModal = nullptr;
  }
}

static void openPowerModal() {
  closePowerModal();

  powerModal = lv_obj_create(lv_layer_top());
  lv_obj_set_size(powerModal, SCREEN_W, SCREEN_H);
  lv_obj_set_pos(powerModal, 0, 0);
  lv_obj_set_style_bg_color(powerModal, lv_color_hex(0x020617), 0);
  lv_obj_set_style_bg_opa(powerModal, LV_OPA_80, 0);
  lv_obj_set_style_border_width(powerModal, 0, 0);
  lv_obj_set_style_radius(powerModal, 0, 0);
  lv_obj_add_flag(powerModal, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_clear_flag(powerModal, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_move_foreground(powerModal);
  lv_obj_add_event_cb(powerModal, [](lv_event_t *e) {
    if (lv_event_get_target(e) == powerModal) closePowerModal();
  }, LV_EVENT_CLICKED, nullptr);

  lv_obj_t *box = lv_obj_create(powerModal);
  lv_obj_set_size(box, 440, 294);
  lv_obj_center(box);
  lv_obj_set_style_bg_color(box, COL_CARD, 0);
  lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
  lv_obj_set_style_border_color(box, COL_BORDER, 0);
  lv_obj_set_style_border_width(box, 2, 0);
  lv_obj_set_style_radius(box, 20, 0);
  lv_obj_set_style_pad_all(box, 22, 0);
  lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *lHead = lv_label_create(box);
  lv_label_set_text(lHead, LV_SYMBOL_POWER "  Energie & System");
  lv_obj_set_style_text_font(lHead, &fb_font_de_20, 0);
  lv_obj_set_style_text_color(lHead, COL_TEXT, 0);
  lv_obj_align(lHead, LV_ALIGN_TOP_MID, 0, 0);

  // Option 1: Display aus (Standby)
  lv_obj_t *btnSleep = lv_btn_create(box);
  lv_obj_set_size(btnSleep, 392, 62);
  lv_obj_align(btnSleep, LV_ALIGN_TOP_MID, 0, 42);
  lv_obj_set_style_bg_color(btnSleep, COL_BLUE, 0);
  lv_obj_set_style_radius(btnSleep, 14, 0);
  lv_obj_set_style_pad_hor(btnSleep, 16, 0);
  lv_obj_t *lSl1 = lv_label_create(btnSleep);
  lv_label_set_text(lSl1, LV_SYMBOL_EYE_CLOSE "  Display aus (Standby)");
  lv_obj_set_style_text_font(lSl1, &fb_font_de_16, 0);
  lv_obj_set_style_text_color(lSl1, COL_WHITE, 0);
  lv_obj_align(lSl1, LV_ALIGN_TOP_LEFT, 0, 6);
  lv_obj_t *lSl2 = lv_label_create(btnSleep);
  lv_label_set_text(lSl2, "Sofort dunkel – ein Tipp aufs Display weckt es auf");
  lv_obj_set_style_text_font(lSl2, &fb_font_de_12, 0);
  lv_obj_set_style_text_color(lSl2, lv_color_hex(0xDBEAFE), 0);
  lv_obj_align(lSl2, LV_ALIGN_BOTTOM_LEFT, 0, -6);
  lv_obj_add_event_cb(btnSleep, [](lv_event_t *) {
    closePowerModal();
    enterScreenSleep();
  }, LV_EVENT_CLICKED, nullptr);

  // Option 2: Neu starten
  lv_obj_t *btnReboot = lv_btn_create(box);
  lv_obj_set_size(btnReboot, 392, 62);
  lv_obj_align(btnReboot, LV_ALIGN_TOP_MID, 0, 118);
  lv_obj_set_style_bg_color(btnReboot, lv_color_hex(0xD97706), 0);
  lv_obj_set_style_radius(btnReboot, 14, 0);
  lv_obj_set_style_pad_hor(btnReboot, 16, 0);
  lv_obj_t *lRb1 = lv_label_create(btnReboot);
  lv_label_set_text(lRb1, LV_SYMBOL_REFRESH "  Neu starten");
  lv_obj_set_style_text_font(lRb1, &fb_font_de_16, 0);
  lv_obj_set_style_text_color(lRb1, COL_WHITE, 0);
  lv_obj_align(lRb1, LV_ALIGN_TOP_LEFT, 0, 6);
  lv_obj_t *lRb2 = lv_label_create(btnReboot);
  lv_label_set_text(lRb2, "Sauberer Neustart inkl. Systemcheck");
  lv_obj_set_style_text_font(lRb2, &fb_font_de_12, 0);
  lv_obj_set_style_text_color(lRb2, lv_color_hex(0xFEF3C7), 0);
  lv_obj_align(lRb2, LV_ALIGN_BOTTOM_LEFT, 0, -6);
  lv_obj_add_event_cb(btnReboot, [](lv_event_t *) {
    closePowerModal();
    showNfcToast(LV_SYMBOL_REFRESH "  Starte ForgeBase Display App neu...", COL_AMBER, 2000);
    pendingRestartAtMs = millis() + 350UL;
  }, LV_EVENT_CLICKED, nullptr);

  // Abbrechen
  lv_obj_t *btnCancel = lv_btn_create(box);
  lv_obj_set_size(btnCancel, 392, 44);
  lv_obj_align(btnCancel, LV_ALIGN_BOTTOM_MID, 0, 0);
  lv_obj_set_style_bg_color(btnCancel, COL_BORDER, 0);
  lv_obj_set_style_radius(btnCancel, 12, 0);
  lv_obj_t *lCan = lv_label_create(btnCancel);
  lv_label_set_text(lCan, "Abbrechen");
  lv_obj_set_style_text_font(lCan, &fb_font_de_16, 0);
  lv_obj_set_style_text_color(lCan, COL_TEXT, 0);
  lv_obj_center(lCan);
  lv_obj_add_event_cb(btnCancel, [](lv_event_t *) {
    closePowerModal();
  }, LV_EVENT_CLICKED, nullptr);
}

void buildHomeScreen() {
  scrHome = lv_obj_create(nullptr);
  lv_obj_set_style_bg_color(scrHome, COL_BG, 0);
  lv_obj_set_style_bg_opa(scrHome, LV_OPA_COVER, 0);
  lv_obj_clear_flag(scrHome, LV_OBJ_FLAG_SCROLLABLE);

  // Header
  lv_obj_t *header = lv_obj_create(scrHome);
  lv_obj_set_size(header, SCREEN_W, 66);
  lv_obj_align(header, LV_ALIGN_TOP_MID, 0, 0);
  lv_obj_set_style_bg_color(header, COL_CARD_DARK, 0);
  lv_obj_set_style_border_color(header, COL_BORDER, 0);
  lv_obj_set_style_border_width(header, 1, 0);
  lv_obj_set_style_border_side(header, LV_BORDER_SIDE_BOTTOM, 0);
  lv_obj_set_style_radius(header, 0, 0);
  lv_obj_set_style_pad_hor(header, 20, 0);
  lv_obj_clear_flag(header, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *lblTitle = lv_label_create(header);
  lv_label_set_text(lblTitle, "ForgeBase");
  lv_obj_set_style_text_font(lblTitle, &fb_font_de_24, 0);
  lv_obj_set_style_text_color(lblTitle, COL_TEXT, 0);
  lv_obj_align(lblTitle, LV_ALIGN_LEFT_MID, 0, 0);

  // Kompakter Power-Button oben rechts in der Kopfzeile (Standby / Neustart)
  btnHomePower = lv_btn_create(header);
  lv_obj_set_size(btnHomePower, 40, 40);
  lv_obj_align(btnHomePower, LV_ALIGN_RIGHT_MID, 0, 0);
  lv_obj_set_style_bg_color(btnHomePower, COL_CARD, 0);
  lv_obj_set_style_bg_color(btnHomePower, COL_PRESSED, LV_STATE_PRESSED);
  lv_obj_set_style_border_color(btnHomePower, COL_BORDER, 0);
  lv_obj_set_style_border_width(btnHomePower, 1, 0);
  lv_obj_set_style_radius(btnHomePower, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_shadow_width(btnHomePower, 0, 0);
  lv_obj_t *lPwr = lv_label_create(btnHomePower);
  lv_label_set_text(lPwr, LV_SYMBOL_POWER);
  lv_obj_set_style_text_font(lPwr, &fb_font_de_16, 0);
  lv_obj_set_style_text_color(lPwr, COL_RED, 0);
  lv_obj_center(lPwr);
  lv_obj_add_event_cb(btnHomePower, [](lv_event_t *) {
    openPowerModal();
  }, LV_EVENT_CLICKED, nullptr);

  // Status-Pills im Header (rechtsbuendig links neben Power-Button, sauber ohne Ueberlappung)
  pillBackend = lv_obj_create(header);
  lv_obj_set_size(pillBackend, LV_SIZE_CONTENT, 34);
  lv_obj_align_to(pillBackend, btnHomePower, LV_ALIGN_OUT_LEFT_MID, -12, 0);
  lv_obj_set_style_radius(pillBackend, 17, 0);
  lv_obj_set_style_border_width(pillBackend, 1, 0);
  lv_obj_set_style_pad_hor(pillBackend, 12, 0);
  lv_obj_set_style_pad_ver(pillBackend, 6, 0);
  lv_obj_clear_flag(pillBackend, LV_OBJ_FLAG_SCROLLABLE);
  lblBackendBadge = lv_label_create(pillBackend);
  lv_obj_set_style_text_font(lblBackendBadge, &fb_font_de_14, 0);
  lv_obj_center(lblBackendBadge);

  pillWifi = lv_obj_create(header);
  lv_obj_set_size(pillWifi, LV_SIZE_CONTENT, 34);
  lv_obj_align_to(pillWifi, pillBackend, LV_ALIGN_OUT_LEFT_MID, -10, 0);
  lv_obj_set_style_radius(pillWifi, 17, 0);
  lv_obj_set_style_border_width(pillWifi, 1, 0);
  lv_obj_set_style_pad_hor(pillWifi, 12, 0);
  lv_obj_set_style_pad_ver(pillWifi, 6, 0);
  lv_obj_clear_flag(pillWifi, LV_OBJ_FLAG_SCROLLABLE);
  lblWifiBadge = lv_label_create(pillWifi);
  lv_obj_set_style_text_font(lblWifiBadge, &fb_font_de_14, 0);
  lv_obj_center(lblWifiBadge);

  pillNfc = lv_obj_create(header);
  lv_obj_set_size(pillNfc, LV_SIZE_CONTENT, 34);
  lv_obj_align_to(pillNfc, pillWifi, LV_ALIGN_OUT_LEFT_MID, -10, 0);
  lv_obj_set_style_radius(pillNfc, 17, 0);
  lv_obj_set_style_border_width(pillNfc, 1, 0);
  lv_obj_set_style_pad_hor(pillNfc, 12, 0);
  lv_obj_set_style_pad_ver(pillNfc, 6, 0);
  lv_obj_clear_flag(pillNfc, LV_OBJ_FLAG_SCROLLABLE);
  lblNfcBadge = lv_label_create(pillNfc);
  lv_obj_set_style_text_font(lblNfcBadge, &fb_font_de_14, 0);
  lv_obj_center(lblNfcBadge);

  // App-Kachel-Raster (7 grosse runde Kacheln auf 800x480: Reihe 1 = 4, Reihe 2 = 3)
  const lv_coord_t gapX   = 16;
  const lv_coord_t gapY   = 18;
  const lv_coord_t startX = 22;
  const lv_coord_t startY = 84;
  const lv_coord_t tileH  = 170;
  const lv_coord_t tileW1 = 177; // 4*177 + 3*16 = 756
  const lv_coord_t tileW2 = 241; // 3*241 + 2*16 = 755

  // Reihe 1, Spalte 1: Geräteliste
  createAppTile(
    scrHome, startX + (tileW1 + gapX) * 0, startY, tileW1, tileH,
    LV_SYMBOL_LIST, COL_BLUE,
    "Geräte", "Geräteliste & Live",
    [](lv_event_t *) { openDevicesScreen(); },
    &lblTileDevicesSub
  );

  // Reihe 1, Spalte 2: Material (Bestand, Spulen & Live-NFC)
  createAppTile(
    scrHome, startX + (tileW1 + gapX) * 1, startY, tileW1, tileH,
    LV_SYMBOL_DRIVE, COL_PURPLE,
    "Material", "Bestand & Spulen",
    [](lv_event_t *) { openMaterialsScreen(); },
    &lblTileMaterialSub
  );

  // Reihe 1, Spalte 3: Aufträge (mit Filter wie am PC)
  createAppTile(
    scrHome, startX + (tileW1 + gapX) * 2, startY, tileW1, tileH,
    LV_SYMBOL_FILE, COL_AMBER,
    "Aufträge", "Alle Aufträge",
    [](lv_event_t *) { openOrdersScreen(); },
    &lblTileOrdersSub
  );

  // Reihe 1, Spalte 4: Timeline & Fertigung (Thin Client)
  lv_obj_t *tileTl = createAppTile(
    scrHome, startX + (tileW1 + gapX) * 3, startY, tileW1, tileH,
    LV_SYMBOL_LOOP, COL_BLUE,
    "Timeline", "Plan & Liste",
    [](lv_event_t *) { openTimelineScreen(); },
    &lblTileTimelineSub
  );
  dotTileTimelineAlert = lv_obj_create(tileTl);
  lv_obj_set_size(dotTileTimelineAlert, 16, 16);
  lv_obj_align(dotTileTimelineAlert, LV_ALIGN_TOP_RIGHT, -6, 6);
  lv_obj_set_style_bg_color(dotTileTimelineAlert, lv_color_hex(0xDC2626), 0);
  lv_obj_set_style_border_color(dotTileTimelineAlert, COL_CARD, 0);
  lv_obj_set_style_border_width(dotTileTimelineAlert, 2, 0);
  lv_obj_set_style_radius(dotTileTimelineAlert, LV_RADIUS_CIRCLE, 0);
  lv_obj_clear_flag(dotTileTimelineAlert, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_flag(dotTileTimelineAlert, LV_OBJ_FLAG_HIDDEN);

  // Reihe 2, Spalte 1: Offene ToDos (Rüsten, Wartungen, Reparaturen)
  lv_obj_t *tileTodos = createAppTile(
    scrHome, startX + (tileW2 + gapX) * 0, startY + tileH + gapY, tileW2, tileH,
    LV_SYMBOL_BELL, lv_color_hex(0xEA580C),
    "Offene ToDos", "Rüsten, Wartung & Reparatur",
    [](lv_event_t *) { openTodosScreen(); },
    &lblTileTodosSub
  );
  badgeTileTodosAlert = lv_obj_create(tileTodos);
  lv_obj_set_size(badgeTileTodosAlert, LV_SIZE_CONTENT, 30);
  lv_obj_align(badgeTileTodosAlert, LV_ALIGN_TOP_RIGHT, -2, 4);
  lv_obj_set_style_bg_color(badgeTileTodosAlert, lv_color_hex(0xD97706), 0);
  lv_obj_set_style_border_color(badgeTileTodosAlert, COL_CARD, 0);
  lv_obj_set_style_border_width(badgeTileTodosAlert, 2, 0);
  lv_obj_set_style_radius(badgeTileTodosAlert, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_pad_hor(badgeTileTodosAlert, 10, 0);
  lv_obj_set_style_pad_ver(badgeTileTodosAlert, 2, 0);
  lv_obj_clear_flag(badgeTileTodosAlert, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_clear_flag(badgeTileTodosAlert, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_flag(badgeTileTodosAlert, LV_OBJ_FLAG_HIDDEN);
  lblTileTodosAlert = lv_label_create(badgeTileTodosAlert);
  lv_label_set_text(lblTileTodosAlert, LV_SYMBOL_WARNING " 0");
  lv_obj_set_style_text_font(lblTileTodosAlert, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lblTileTodosAlert, COL_WHITE, 0);
  lv_obj_center(lblTileTodosAlert);

  // Reihe 2, Spalte 2: NFC-Reader
  createAppTile(
    scrHome, startX + (tileW2 + gapX) * 1, startY + tileH + gapY, tileW2, tileH,
    LV_SYMBOL_WIFI, COL_GREEN,
    "NFC-Reader", "PN532 bereit",
    [](lv_event_t *) { openNfcScreen(); },
    &lblTileNfcSub
  );

  // Reihe 2, Spalte 3: Einstellungen
  createAppTile(
    scrHome, startX + (tileW2 + gapX) * 2, startY + tileH + gapY, tileW2, tileH,
    LV_SYMBOL_SETTINGS, COL_SLATE,
    "Einstellungen", "WLAN, Kopplung & System",
    [](lv_event_t *) { openSettingsScreen(0); }
  );

  // Dezente Fusszeile (Terminal-Name & Firmware)
  lblHomeFooter = lv_label_create(scrHome);
  lv_label_set_text(lblHomeFooter, "ForgeBase Terminal v" TERMINAL_FW_VERSION);
  lv_obj_set_style_text_font(lblHomeFooter, &fb_font_de_12, 0);
  lv_obj_set_style_text_color(lblHomeFooter, COL_MUTED, 0);
  lv_obj_align(lblHomeFooter, LV_ALIGN_BOTTOM_MID, 0, -8);
}

// ============================================================
// SCREEN 2: GERAETELISTE
// ============================================================
void buildDevicesScreen() {
  scrDevices = lv_obj_create(nullptr);
  lv_obj_set_style_bg_color(scrDevices, COL_BG, 0);
  lv_obj_set_style_bg_opa(scrDevices, LV_OPA_COVER, 0);
  lv_obj_clear_flag(scrDevices, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *header = createSubScreenHeader(
    scrDevices,
    "Geräteliste",
    [](lv_event_t *) { openHomeScreen(); }
  );

  lv_obj_t *btnRefresh = lv_btn_create(header);
  lv_obj_set_size(btnRefresh, 146, 38);
  lv_obj_align(btnRefresh, LV_ALIGN_RIGHT_MID, 0, 0);
  lv_obj_set_style_bg_color(btnRefresh, COL_BLUE, 0);
  lv_obj_set_style_radius(btnRefresh, 10, 0);
  lv_obj_t *lRef = lv_label_create(btnRefresh);
  lv_label_set_text(lRef, LV_SYMBOL_REFRESH "  Aktualisieren");
  lv_obj_set_style_text_font(lRef, &fb_font_de_14, 0);
  lv_obj_center(lRef);
  lv_obj_add_event_cb(btnRefresh, [](lv_event_t *) {
    if (enqueueNetJob(NET_JOB_FETCH_DEVICES, false)) {
      if (lblDevicesStatus) {
        lv_label_set_text(lblDevicesStatus, "Lade Geräte...");
        lv_obj_set_style_text_color(lblDevicesStatus, COL_MUTED, 0);
      }
      lastDevicesAutoRefreshMs = millis();
    }
  }, LV_EVENT_CLICKED, nullptr);

  // Sortier- & Status-Leiste unter dem Header
  lv_obj_t *sortBar = lv_obj_create(scrDevices);
  lv_obj_set_size(sortBar, SCREEN_W - 24, 44);
  lv_obj_align(sortBar, LV_ALIGN_TOP_MID, 0, 66);
  lv_obj_set_style_bg_color(sortBar, COL_CARD, 0);
  lv_obj_set_style_border_color(sortBar, COL_BORDER, 0);
  lv_obj_set_style_border_width(sortBar, 1, 0);
  lv_obj_set_style_radius(sortBar, 12, 0);
  lv_obj_set_style_pad_hor(sortBar, 14, 0);
  lv_obj_set_style_pad_ver(sortBar, 4, 0);
  lv_obj_clear_flag(sortBar, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *lblSort = lv_label_create(sortBar);
  lv_label_set_text(lblSort, "Sortierung:");
  lv_obj_set_style_text_font(lblSort, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lblSort, COL_MUTED, 0);
  lv_obj_align(lblSort, LV_ALIGN_LEFT_MID, 0, 0);

  ddDeviceSort = lv_dropdown_create(sortBar);
  lv_dropdown_set_options(ddDeviceSort,
    "ID (aufsteigend)\n"
    "Name (A - Z)\n"
    "Name (Z - A)\n"
    "Status (Aktiv zuerst)\n"
    "Kategorie (A - Z)");
  lv_dropdown_set_selected(ddDeviceSort, cfg.deviceSortMode <= 4 ? cfg.deviceSortMode : 0);
  lv_obj_set_size(ddDeviceSort, 240, 34);
  lv_obj_align(ddDeviceSort, LV_ALIGN_LEFT_MID, 88, 0);
  lv_obj_set_style_text_font(ddDeviceSort, &fb_font_de_14, 0);
  lv_obj_add_event_cb(ddDeviceSort, [](lv_event_t *e) {
    uint16_t sel = lv_dropdown_get_selected(lv_event_get_target(e));
    cfg.deviceSortMode = (sel <= 4) ? (uint8_t)sel : 0;
    saveConfig();
    renderDevicesListUI();
  }, LV_EVENT_VALUE_CHANGED, nullptr);

  lblDevicesStatus = lv_label_create(sortBar);
  lv_label_set_text(lblDevicesStatus, "");
  lv_obj_set_style_text_font(lblDevicesStatus, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lblDevicesStatus, COL_MUTED, 0);
  lv_obj_align(lblDevicesStatus, LV_ALIGN_RIGHT_MID, 0, 0);

  // Scrollbare Geräteliste
  contDevicesList = lv_obj_create(scrDevices);
  lv_obj_set_size(contDevicesList, SCREEN_W - 24, SCREEN_H - 118);
  lv_obj_align(contDevicesList, LV_ALIGN_TOP_MID, 0, 114);
  lv_obj_set_style_bg_opa(contDevicesList, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(contDevicesList, 0, 0);
  lv_obj_set_style_pad_all(contDevicesList, 6, 0);
  lv_obj_set_style_pad_row(contDevicesList, 12, 0);
  lv_obj_set_flex_flow(contDevicesList, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_scroll_dir(contDevicesList, LV_DIR_VER);
  lv_obj_clear_flag(contDevicesList, LV_OBJ_FLAG_SCROLL_ELASTIC);
}

static String toLowerCopy(const String &s) {
  String out = s;
  out.toLowerCase();
  return out;
}

static int deviceLiveStatusRank(const String &st) {
  if (st == "printing" || st == "running" || st == "active" || st == "heating") return 0;
  if (st == "paused") return 1;
  if (st == "error" || st == "fault") return 2;
  if (st == "idle" || st == "ready" || st == "online" || st == "standby") return 3;
  return 4;
}

void renderDevicesListUI() {
  if (!contDevicesList) return;
  lv_obj_clean(contDevicesList);

  String err;
  std::vector<TerminalDeviceSummary> list;
  uint32_t updatedMs = 0;

  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
    err = netState.devicesError;
    list = netState.devices;
    updatedMs = netState.devicesUpdatedMs;
    xSemaphoreGive(netState.mtx);
  }

  if (lblDevicesStatus) {
    String st;
    if (err.length() > 0 && err != "NOT_PAIRED") {
      st = "Fehler";
      lv_obj_set_style_text_color(lblDevicesStatus, COL_RED, 0);
    } else if (cfg.autoRefreshSec > 0) {
      st = String(list.size()) + " Geräte  |  Auto: " + formatAutoRefreshLabel(cfg.autoRefreshSec);
      lv_obj_set_style_text_color(lblDevicesStatus, COL_MUTED, 0);
    } else {
      st = String(list.size()) + " Geräte  |  Manuell";
      lv_obj_set_style_text_color(lblDevicesStatus, COL_MUTED, 0);
    }
    lv_label_set_text(lblDevicesStatus, st.c_str());
    lv_obj_align(lblDevicesStatus, LV_ALIGN_RIGHT_MID, 0, 0);
  }

  if (err == "NOT_PAIRED") {
    lv_obj_t *box = createStyledCard(contDevicesList, 744, 170);
    lv_obj_t *l1 = lv_label_create(box);
    lv_label_set_text(l1, "Dieses Terminal ist noch nicht mit ForgeBase gekoppelt.");
    lv_obj_set_style_text_font(l1, &fb_font_de_20, 0);
    lv_obj_set_style_text_color(l1, COL_AMBER, 0);
    lv_obj_set_pos(l1, 8, 12);

    lv_obj_t *l2 = lv_label_create(box);
    lv_label_set_text(l2, "Erstelle in ForgeBase unter Einstellungen -> Externe Geräte einen 6-stelligen Code.");
    lv_obj_set_style_text_font(l2, &fb_font_de_14, 0);
    lv_obj_set_style_text_color(l2, COL_MUTED, 0);
    lv_obj_set_pos(l2, 8, 48);

    lv_obj_t *btnGo = lv_btn_create(box);
    lv_obj_set_size(btnGo, 240, 46);
    lv_obj_set_pos(btnGo, 8, 86);
    lv_obj_set_style_bg_color(btnGo, COL_BLUE, 0);
    lv_obj_set_style_radius(btnGo, 10, 0);
    lv_obj_t *lGo = lv_label_create(btnGo);
    lv_label_set_text(lGo, LV_SYMBOL_SETTINGS "  Jetzt koppeln");
    lv_obj_center(lGo);
    lv_obj_add_event_cb(btnGo, [](lv_event_t *) { openSettingsScreen(1); }, LV_EVENT_CLICKED, nullptr);
    return;
  }

  if (err.length() > 0) {
    lv_obj_t *box = createStyledCard(contDevicesList, 744, 110);
    lv_obj_t *l1 = lv_label_create(box);
    lv_label_set_text(l1, err.c_str());
    lv_obj_set_style_text_font(l1, &fb_font_de_16, 0);
    lv_obj_set_style_text_color(l1, COL_RED, 0);
    lv_obj_center(l1);
    return;
  }

  if (list.empty()) {
    lv_obj_t *box = createStyledCard(contDevicesList, 744, 110);
    lv_obj_t *l1 = lv_label_create(box);
    lv_label_set_text(l1, updatedMs == 0 ? "Lade Geräte aus ForgeBase..." : "Keine aktiven Geräte in ForgeBase vorhanden.");
    lv_obj_set_style_text_font(l1, &fb_font_de_16, 0);
    lv_obj_set_style_text_color(l1, COL_MUTED, 0);
    lv_obj_center(l1);
    return;
  }

  uiDevices = list;

  // Geräteliste nach gewählter Sortierung ordnen
  const uint8_t sortMode = cfg.deviceSortMode;
  std::sort(uiDevices.begin(), uiDevices.end(), [sortMode](const TerminalDeviceSummary &a, const TerminalDeviceSummary &b) {
    if (sortMode == 1) { // Name A - Z
      int cmp = toLowerCopy(a.name).compareTo(toLowerCopy(b.name));
      if (cmp != 0) return cmp < 0;
      return a.id < b.id;
    }
    if (sortMode == 2) { // Name Z - A
      int cmp = toLowerCopy(a.name).compareTo(toLowerCopy(b.name));
      if (cmp != 0) return cmp > 0;
      return a.id < b.id;
    }
    if (sortMode == 3) { // Status (Aktiv zuerst)
      int ra = deviceLiveStatusRank(a.liveStatus);
      int rb = deviceLiveStatusRank(b.liveStatus);
      if (ra != rb) return ra < rb;
      if (a.isOnline != b.isOnline) return a.isOnline && !b.isOnline;
      int cmp = toLowerCopy(a.name).compareTo(toLowerCopy(b.name));
      if (cmp != 0) return cmp < 0;
      return a.id < b.id;
    }
    if (sortMode == 4) { // Kategorie A - Z
      int cmpCat = toLowerCopy(a.category).compareTo(toLowerCopy(b.category));
      if (cmpCat != 0) return cmpCat < 0;
      int cmpName = toLowerCopy(a.name).compareTo(toLowerCopy(b.name));
      if (cmpName != 0) return cmpName < 0;
      return a.id < b.id;
    }
    // 0 = ID aufsteigend
    return a.id < b.id;
  });

  for (size_t i = 0; i < uiDevices.size(); i++) {
    const auto &d = uiDevices[i];
    bool hasJobRow = (d.progressPercent >= 0 || d.jobName.length() > 0 || d.timeRemaining.length() > 0 || d.timeElapsed.length() > 0);
    lv_coord_t cardH = hasJobRow ? 132 : 84;

    lv_obj_t *card = lv_btn_create(contDevicesList);
    lv_obj_set_size(card, 744, cardH);
    lv_obj_set_style_bg_color(card, COL_CARD, 0);
    lv_obj_set_style_bg_color(card, COL_PRESSED, LV_STATE_PRESSED);
    lv_obj_set_style_border_color(card, COL_BORDER, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_radius(card, 16, 0);
    lv_obj_set_style_shadow_width(card, 0, 0);
    lv_obj_set_style_pad_all(card, 14, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lv_color_t stCol = liveStatusColor(d.liveStatus);

    // Linker farbiger Status-Streifen
    lv_obj_t *bar = lv_obj_create(card);
    lv_obj_set_size(bar, 6, cardH - 28);
    lv_obj_set_pos(bar, 0, 0);
    lv_obj_set_style_bg_color(bar, stCol, 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_set_style_radius(bar, 3, 0);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_CLICKABLE);

    // Gerätename
    lv_obj_t *lName = lv_label_create(card);
    lv_label_set_text(lName, d.name.c_str());
    lv_obj_set_style_text_font(lName, &fb_font_de_20, 0);
    lv_obj_set_style_text_color(lName, COL_TEXT, 0);
    lv_obj_set_pos(lName, 18, 0);
    lv_obj_clear_flag(lName, LV_OBJ_FLAG_CLICKABLE);

    // ID + Kategorie + Stammdaten-Status + Filament-Hinweis
    String sub = "#" + String(d.id);
    if (d.category.length() > 0) sub += "  |  " + d.category;
    sub += "  |  Status: " + masterStatusLabel(d.status);
    if (d.loadedHeadsCount > 0) {
      sub += "  |  " + String(d.loadedHeadsCount) + "/" + String(d.toolheadsCount) + " Filament";
    }
    lv_obj_t *lSub = lv_label_create(card);
    lv_label_set_text(lSub, sub.c_str());
    lv_obj_set_style_text_font(lSub, &fb_font_de_14, 0);
    lv_obj_set_style_text_color(lSub, COL_MUTED, 0);
    lv_obj_set_pos(lSub, 18, 28);
    lv_obj_clear_flag(lSub, LV_OBJ_FLAG_CLICKABLE);

    // Live-Status-Pill rechts oben
    lv_obj_t *pill = lv_obj_create(card);
    lv_obj_set_size(pill, LV_SIZE_CONTENT, 30);
    lv_obj_align(pill, LV_ALIGN_TOP_RIGHT, -26, 0);
    lv_obj_set_style_bg_color(pill, stCol, 0);
    lv_obj_set_style_bg_opa(pill, LV_OPA_20, 0);
    lv_obj_set_style_border_color(pill, stCol, 0);
    lv_obj_set_style_border_width(pill, 1, 0);
    lv_obj_set_style_radius(pill, 15, 0);
    lv_obj_set_style_pad_hor(pill, 12, 0);
    lv_obj_set_style_pad_ver(pill, 4, 0);
    lv_obj_clear_flag(pill, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(pill, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *lPill = lv_label_create(pill);
    lv_label_set_text(lPill, d.liveStatusLabel.c_str());
    lv_obj_set_style_text_font(lPill, &fb_font_de_14, 0);
    lv_obj_set_style_text_color(lPill, stCol, 0);
    lv_obj_center(lPill);
    lv_obj_clear_flag(lPill, LV_OBJ_FLAG_CLICKABLE);

    // Chevron rechts
    lv_obj_t *lArrow = lv_label_create(card);
    lv_label_set_text(lArrow, LV_SYMBOL_RIGHT);
    lv_obj_set_style_text_color(lArrow, COL_MUTED, 0);
    lv_obj_align(lArrow, LV_ALIGN_RIGHT_MID, -2, 0);
    lv_obj_clear_flag(lArrow, LV_OBJ_FLAG_CLICKABLE);

    // Live-Fortschritt & Zeiten (falls Job/Telemetrie aktiv)
    if (hasJobRow) {
      lv_obj_t *progBar = lv_bar_create(card);
      lv_obj_set_size(progBar, 430, 12);
      lv_obj_set_pos(progBar, 18, 62);
      lv_bar_set_range(progBar, 0, 100);
      lv_bar_set_value(progBar, d.progressPercent >= 0 ? d.progressPercent : 0, LV_ANIM_OFF);
      lv_obj_set_style_bg_color(progBar, COL_CARD_DARK, LV_PART_MAIN);
      lv_obj_set_style_bg_color(progBar, stCol, LV_PART_INDICATOR);
      lv_obj_set_style_radius(progBar, 6, LV_PART_MAIN);
      lv_obj_set_style_radius(progBar, 6, LV_PART_INDICATOR);
      lv_obj_clear_flag(progBar, LV_OBJ_FLAG_CLICKABLE);

      String pctTxt = (d.progressPercent >= 0) ? (String(d.progressPercent) + " %") : "-- %";
      lv_obj_t *lPct = lv_label_create(card);
      lv_label_set_text(lPct, pctTxt.c_str());
      lv_obj_set_style_text_font(lPct, &fb_font_de_16, 0);
      lv_obj_set_style_text_color(lPct, COL_TEXT, 0);
      lv_obj_set_pos(lPct, 462, 58);
      lv_obj_clear_flag(lPct, LV_OBJ_FLAG_CLICKABLE);

      String timeLine;
      if (d.timeElapsed.length() > 0)   timeLine += "Laufzeit: " + d.timeElapsed;
      if (d.timeRemaining.length() > 0) {
        if (timeLine.length() > 0) timeLine += "  |  ";
        timeLine += "Rest: " + d.timeRemaining;
      }
      if (d.timeTotal.length() > 0 && d.timeRemaining.length() == 0) {
        if (timeLine.length() > 0) timeLine += "  |  ";
        timeLine += "Gesamt: " + d.timeTotal;
      }
      if (d.jobName.length() > 0) {
        String shortJob = d.jobName.length() > 36 ? (d.jobName.substring(0, 33) + "...") : d.jobName;
        if (timeLine.length() > 0) timeLine += "  |  ";
        timeLine += shortJob;
      }
      lv_obj_t *lTime = lv_label_create(card);
      lv_label_set_text(lTime, timeLine.c_str());
      lv_obj_set_style_text_font(lTime, &fb_font_de_14, 0);
      lv_obj_set_style_text_color(lTime, COL_MUTED, 0);
      lv_obj_set_pos(lTime, 18, 82);
      lv_obj_clear_flag(lTime, LV_OBJ_FLAG_CLICKABLE);
    }

    lv_obj_add_event_cb(card, [](lv_event_t *e) {
      size_t idx = (size_t)(uintptr_t)lv_event_get_user_data(e);
      if (idx < uiDevices.size()) {
        openDeviceDetailScreen(uiDevices[idx].id, uiDevices[idx].name);
      }
    }, LV_EVENT_CLICKED, (void *)(uintptr_t)i);
  }
}

// ============================================================
// SCREEN 3: GERAETEDETAIL (INKL. FILAMENTLADUNG)
// ============================================================
void buildDeviceDetailScreen() {
  scrDeviceDetail = lv_obj_create(nullptr);
  lv_obj_set_style_bg_color(scrDeviceDetail, COL_BG, 0);
  lv_obj_set_style_bg_opa(scrDeviceDetail, LV_OPA_COVER, 0);
  lv_obj_clear_flag(scrDeviceDetail, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *header = createSubScreenHeader(
    scrDeviceDetail,
    "Gerätedetails",
    [](lv_event_t *) { openDevicesScreen(); },
    &lblDetailTitle
  );

  lv_obj_t *btnRef = lv_btn_create(header);
  lv_obj_set_size(btnRef, 146, 38);
  lv_obj_align(btnRef, LV_ALIGN_RIGHT_MID, 0, 0);
  lv_obj_set_style_bg_color(btnRef, COL_BLUE, 0);
  lv_obj_set_style_radius(btnRef, 10, 0);
  lv_obj_t *lRef = lv_label_create(btnRef);
  lv_label_set_text(lRef, LV_SYMBOL_REFRESH "  Aktualisieren");
  lv_obj_set_style_text_font(lRef, &fb_font_de_14, 0);
  lv_obj_center(lRef);
  lv_obj_add_event_cb(btnRef, [](lv_event_t *) {
    if (selectedDeviceId > 0 && enqueueNetJob(NET_JOB_FETCH_DEVICE_DETAIL, false, "", selectedDeviceId)) {
      if (lblDetailStatus) lv_label_set_text(lblDetailStatus, "Lade...");
    }
  }, LV_EVENT_CLICKED, nullptr);

  lblDetailStatus = lv_label_create(header);
  lv_label_set_text(lblDetailStatus, "");
  lv_obj_set_style_text_font(lblDetailStatus, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lblDetailStatus, COL_MUTED, 0);
  lv_obj_align_to(lblDetailStatus, btnRef, LV_ALIGN_OUT_LEFT_MID, -14, 0);

  contDetailBody = lv_obj_create(scrDeviceDetail);
  lv_obj_set_size(contDetailBody, SCREEN_W - 24, SCREEN_H - 74);
  lv_obj_align(contDetailBody, LV_ALIGN_TOP_MID, 0, 68);
  lv_obj_set_style_bg_opa(contDetailBody, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(contDetailBody, 0, 0);
  lv_obj_set_style_pad_all(contDetailBody, 6, 0);
  lv_obj_set_style_pad_row(contDetailBody, 12, 0);
  lv_obj_set_flex_flow(contDetailBody, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_scroll_dir(contDetailBody, LV_DIR_VER);
}

void renderDeviceDetailUI() {
  if (!contDetailBody) return;
  imgDeviceCam = nullptr;
  lblDeviceCamState = nullptr;
  lv_obj_clean(contDetailBody);

  String err;
  TerminalDeviceDetail det;
  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
    err = netState.detailError;
    det = netState.detail;
    xSemaphoreGive(netState.mtx);
  }

  if (lblDetailStatus) lv_label_set_text(lblDetailStatus, "");

  if (err.length() > 0) {
    lv_obj_t *box = createStyledCard(contDetailBody, 744, 110);
    lv_obj_t *l = lv_label_create(box);
    lv_label_set_text(l, err.c_str());
    lv_obj_set_style_text_color(l, COL_RED, 0);
    lv_obj_center(l);
    return;
  }

  if (!det.valid) {
    lv_obj_t *box = createStyledCard(contDetailBody, 744, 110);
    lv_obj_t *l = lv_label_create(box);
    lv_label_set_text(l, "Lade Gerätedetails & Filamentladung...");
    lv_obj_set_style_text_color(l, COL_MUTED, 0);
    lv_obj_center(l);
    return;
  }

  if (lblDetailTitle) {
    lv_label_set_text(lblDetailTitle, det.name.c_str());
  }

  lv_color_t stCol = liveStatusColor(det.liveStatus);
  bool hasJob = (det.progressPercent >= 0 || det.jobName.length() > 0 || det.timeElapsed.length() > 0 || det.timeRemaining.length() > 0);
  bool hasTemps = (det.nozzleTemp > -100.0f || det.bedTemp > -100.0f);

  // Karte 1: Status, Live-Job, Fortschritt & Zeiten
  lv_coord_t infoH = 92;
  if (hasJob) infoH += 82;
  if (hasTemps) infoH += 26;

  lv_obj_t *infoCard = createStyledCard(contDetailBody, 744, infoH);

  String meta = det.category;
  if (det.manufacturer.length() > 0 || det.model.length() > 0) {
    if (meta.length() > 0) meta += "  |  ";
    meta += det.manufacturer;
    if (det.manufacturer.length() > 0 && det.model.length() > 0) meta += " ";
    meta += det.model;
  }
  if (det.location.length() > 0) {
    if (meta.length() > 0) meta += "  |  ";
    meta += det.location;
  }

  lv_obj_t *lMeta = lv_label_create(infoCard);
  lv_label_set_text(lMeta, meta.c_str());
  lv_obj_set_style_text_font(lMeta, &fb_font_de_16, 0);
  lv_obj_set_style_text_color(lMeta, COL_TEXT, 0);
  lv_obj_set_pos(lMeta, 2, 2);

  String stLine = "Stammdaten: " + masterStatusLabel(det.status) + "  |  Netzwerk: " + (det.isOnline ? "Online" : "Offline");
  lv_obj_t *lStLine = lv_label_create(infoCard);
  lv_label_set_text(lStLine, stLine.c_str());
  lv_obj_set_style_text_font(lStLine, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lStLine, COL_MUTED, 0);
  lv_obj_set_pos(lStLine, 2, 30);

  // Live-Status-Pill
  lv_obj_t *pill = lv_obj_create(infoCard);
  lv_obj_set_size(pill, LV_SIZE_CONTENT, 32);
  lv_obj_align(pill, LV_ALIGN_TOP_RIGHT, 0, 0);
  lv_obj_set_style_bg_color(pill, stCol, 0);
  lv_obj_set_style_bg_opa(pill, LV_OPA_20, 0);
  lv_obj_set_style_border_color(pill, stCol, 0);
  lv_obj_set_style_border_width(pill, 1, 0);
  lv_obj_set_style_radius(pill, 16, 0);
  lv_obj_set_style_pad_hor(pill, 14, 0);
  lv_obj_set_style_pad_ver(pill, 5, 0);
  lv_obj_clear_flag(pill, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_t *lPill = lv_label_create(pill);
  lv_label_set_text(lPill, det.liveStatusLabel.c_str());
  lv_obj_set_style_text_font(lPill, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lPill, stCol, 0);
  lv_obj_center(lPill);

  lv_coord_t curY = 62;
  if (hasJob) {
    if (det.jobName.length() > 0) {
      lv_obj_t *lJob = lv_label_create(infoCard);
      lv_label_set_text(lJob, ("Auftrag: " + det.jobName).c_str());
      lv_obj_set_style_text_font(lJob, &fb_font_de_14, 0);
      lv_obj_set_style_text_color(lJob, COL_TEXT, 0);
      lv_obj_set_pos(lJob, 2, curY);
      curY += 24;
    }

    lv_obj_t *pBar = lv_bar_create(infoCard);
    lv_obj_set_size(pBar, 600, 16);
    lv_obj_set_pos(pBar, 2, curY + 2);
    lv_bar_set_range(pBar, 0, 100);
    lv_bar_set_value(pBar, det.progressPercent >= 0 ? det.progressPercent : 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(pBar, COL_CARD_DARK, LV_PART_MAIN);
    lv_obj_set_style_bg_color(pBar, stCol, LV_PART_INDICATOR);
    lv_obj_set_style_radius(pBar, 8, LV_PART_MAIN);
    lv_obj_set_style_radius(pBar, 8, LV_PART_INDICATOR);

    String pct = (det.progressPercent >= 0) ? (String(det.progressPercent) + " %") : "-- %";
    lv_obj_t *lPct = lv_label_create(infoCard);
    lv_label_set_text(lPct, pct.c_str());
    lv_obj_set_style_text_font(lPct, &fb_font_de_20, 0);
    lv_obj_set_style_text_color(lPct, COL_TEXT, 0);
    lv_obj_set_pos(lPct, 620, curY - 2);
    curY += 28;

    String times;
    if (det.timeElapsed.length() > 0)   times += "Laufzeit: " + det.timeElapsed;
    if (det.timeRemaining.length() > 0) {
      if (times.length() > 0) times += "   |   ";
      times += "Restzeit: " + det.timeRemaining;
    }
    if (det.timeTotal.length() > 0) {
      if (times.length() > 0) times += "   |   ";
      times += "Gesamt: " + det.timeTotal;
    }
    if (times.length() > 0) {
      lv_obj_t *lTimes = lv_label_create(infoCard);
      lv_label_set_text(lTimes, times.c_str());
      lv_obj_set_style_text_font(lTimes, &fb_font_de_14, 0);
      lv_obj_set_style_text_color(lTimes, COL_MUTED, 0);
      lv_obj_set_pos(lTimes, 2, curY);
      curY += 24;
    }
  }

  if (hasTemps) {
    String tLine = "Temperaturen: ";
    if (det.nozzleTemp > -100.0f) tLine += "Düse " + String(det.nozzleTemp, 1) + " °C";
    if (det.nozzleTemp > -100.0f && det.bedTemp > -100.0f) tLine += "   |   ";
    if (det.bedTemp > -100.0f)    tLine += "Bett " + String(det.bedTemp, 1) + " °C";
    lv_obj_t *lTmp = lv_label_create(infoCard);
    lv_label_set_text(lTmp, tLine.c_str());
    lv_obj_set_style_text_font(lTmp, &fb_font_de_14, 0);
    lv_obj_set_style_text_color(lTmp, COL_AMBER, 0);
    lv_obj_set_pos(lTmp, 2, curY);
  }

  // Karte 2: Live-Kamera (falls fuer dieses Geraet aktiviert)
  if (det.hasCamera) {
    lv_obj_t *camCard = createStyledCard(contDetailBody, 744, LV_SIZE_CONTENT, 14);
    lv_obj_set_flex_flow(camCard, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(camCard, 10, 0);

    lv_obj_t *camTop = lv_obj_create(camCard);
    lv_obj_set_size(camTop, 714, 34);
    lv_obj_set_style_bg_opa(camTop, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(camTop, 0, 0);
    lv_obj_set_style_pad_all(camTop, 0, 0);
    lv_obj_clear_flag(camTop, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *lCamTitle = lv_label_create(camTop);
    lv_label_set_text(lCamTitle, LV_SYMBOL_EYE_OPEN "  Kamera-Ansicht");
    lv_obj_set_style_text_font(lCamTitle, &fb_font_de_16, 0);
    lv_obj_set_style_text_color(lCamTitle, COL_TEXT, 0);
    lv_obj_align(lCamTitle, LV_ALIGN_LEFT_MID, 0, 0);

    lv_obj_t *btnCamRef = lv_btn_create(camTop);
    lv_obj_set_size(btnCamRef, 164, 32);
    lv_obj_align(btnCamRef, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_bg_color(btnCamRef, COL_CARD_DARK, 0);
    lv_obj_set_style_border_color(btnCamRef, COL_BORDER, 0);
    lv_obj_set_style_border_width(btnCamRef, 1, 0);
    lv_obj_set_style_radius(btnCamRef, 8, 0);
    lv_obj_t *lCamBtn = lv_label_create(btnCamRef);
    lv_label_set_text(lCamBtn, LV_SYMBOL_REFRESH "  Foto laden");
    lv_obj_set_style_text_font(lCamBtn, &fb_font_de_14, 0);
    lv_obj_set_style_text_color(lCamBtn, COL_TEXT, 0);
    lv_obj_center(lCamBtn);
    lv_obj_add_event_cb(btnCamRef, [](lv_event_t *) {
      if (selectedDeviceId > 0) {
        if (lblDeviceCamState) {
          lv_label_set_text(lblDeviceCamState, "Lade Kamera-Snapshot...");
          lv_obj_set_style_text_color(lblDeviceCamState, COL_MUTED, 0);
          lv_obj_clear_flag(lblDeviceCamState, LV_OBJ_FLAG_HIDDEN);
        }
        enqueueNetJob(NET_JOB_FETCH_DEVICE_CAMERA, false, "", selectedDeviceId);
      }
    }, LV_EVENT_CLICKED, nullptr);

    lv_obj_t *camFrame = lv_obj_create(camCard);
    lv_obj_set_size(camFrame, 714, 214);
    lv_obj_set_style_bg_color(camFrame, lv_color_hex(0x090D16), 0);
    lv_obj_set_style_border_color(camFrame, COL_BORDER, 0);
    lv_obj_set_style_border_width(camFrame, 1, 0);
    lv_obj_set_style_radius(camFrame, 12, 0);
    lv_obj_set_style_pad_all(camFrame, 4, 0);
    lv_obj_clear_flag(camFrame, LV_OBJ_FLAG_SCROLLABLE);

    imgDeviceCam = lv_img_create(camFrame);
    lv_obj_center(imgDeviceCam);
    if (uiDeviceCamImg.validFor(det.id)) {
      lv_img_set_src(imgDeviceCam, &uiDeviceCamImg.dsc);
      lv_obj_clear_flag(imgDeviceCam, LV_OBJ_FLAG_HIDDEN);
    } else {
      lv_obj_add_flag(imgDeviceCam, LV_OBJ_FLAG_HIDDEN);
    }

    lblDeviceCamState = lv_label_create(camFrame);
    lv_obj_set_style_text_font(lblDeviceCamState, &fb_font_de_14, 0);
    lv_obj_set_style_text_color(lblDeviceCamState, COL_MUTED, 0);
    lv_obj_center(lblDeviceCamState);
    if (uiDeviceCamImg.validFor(det.id)) {
      lv_label_set_text(lblDeviceCamState, "");
      lv_obj_add_flag(lblDeviceCamState, LV_OBJ_FLAG_HIDDEN);
    } else if (!det.isOnline) {
      lv_label_set_text(lblDeviceCamState, "Gerät ist offline – kein Kamerabild verfügbar.");
    } else {
      lv_label_set_text(lblDeviceCamState, "Lade Kamera-Snapshot...");
    }
  }

  // Karte 3: Filamentladung (2 Spalten, echte Filamentfarben)
  lv_obj_t *filHeader = lv_label_create(contDetailBody);
  String fhTxt = "Filamentladung (" + String(det.slots.size()) + (det.slots.size() == 1 ? " Kopf)" : " Köpfe)");
  lv_label_set_text(filHeader, fhTxt.c_str());
  lv_obj_set_style_text_font(filHeader, &fb_font_de_16, 0);
  lv_obj_set_style_text_color(filHeader, COL_TEXT, 0);

  if (det.slots.empty()) {
    lv_obj_t *emptyBox = createStyledCard(contDetailBody, 744, 72);
    lv_obj_t *lE = lv_label_create(emptyBox);
    lv_label_set_text(lE, "Keine Material-Slots konfiguriert.");
    lv_obj_set_style_text_color(lE, COL_MUTED, 0);
    lv_obj_center(lE);
    return;
  }

  // 2-Spalten-Raster fuer Filament-Slots
  lv_obj_t *slotsGrid = lv_obj_create(contDetailBody);
  lv_obj_set_size(slotsGrid, 744, LV_SIZE_CONTENT);
  lv_obj_set_style_bg_opa(slotsGrid, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(slotsGrid, 0, 0);
  lv_obj_set_style_pad_all(slotsGrid, 0, 0);
  lv_obj_set_style_pad_column(slotsGrid, 12, 0);
  lv_obj_set_style_pad_row(slotsGrid, 12, 0);
  lv_obj_set_flex_flow(slotsGrid, LV_FLEX_FLOW_ROW_WRAP);
  lv_obj_clear_flag(slotsGrid, LV_OBJ_FLAG_SCROLLABLE);

  for (const auto &sl : det.slots) {
    bool hasColor = sl.loaded && sl.colorHex.length() >= 4;
    lv_color_t filCol = hasColor ? parseHexColor(sl.colorHex, COL_BLUE) : (sl.loaded ? COL_BLUE : COL_CARD_DARK);
    lv_coord_t tileH = sl.loaded ? 104 : 74;

    lv_obj_t *slotCard = createStyledCard(slotsGrid, 366, tileH, 12);
    lv_obj_clear_flag(slotCard, LV_OBJ_FLAG_SCROLLABLE);

    // Linker farbiger Akzentstreifen in echter Filamentfarbe
    lv_obj_t *accent = lv_obj_create(slotCard);
    lv_obj_set_size(accent, 6, tileH - 24);
    lv_obj_set_pos(accent, 0, 0);
    lv_obj_set_style_bg_color(accent, sl.loaded ? filCol : COL_BORDER, 0);
    lv_obj_set_style_border_width(accent, 0, 0);
    lv_obj_set_style_radius(accent, 3, 0);
    lv_obj_clear_flag(accent, LV_OBJ_FLAG_SCROLLABLE);

    // Prominenter Farb-Swatch mit automatischem Kontrast-Text (T0, T1, ...)
    lv_obj_t *swatch = lv_obj_create(slotCard);
    lv_obj_set_size(swatch, 42, 42);
    lv_obj_set_pos(swatch, 14, sl.loaded ? 4 : 4);
    lv_obj_set_style_bg_color(swatch, filCol, 0);
    lv_obj_set_style_border_color(swatch, COL_BORDER, 0);
    lv_obj_set_style_border_width(swatch, 2, 0);
    lv_obj_set_style_radius(swatch, 21, 0);
    lv_obj_clear_flag(swatch, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *lCode = lv_label_create(swatch);
    lv_label_set_text(lCode, sl.code.c_str());
    lv_obj_set_style_text_font(lCode, &fb_font_de_12, 0);
    lv_obj_set_style_text_color(lCode, sl.loaded ? (hasColor ? contrastTextForHex(sl.colorHex) : COL_WHITE) : COL_MUTED, 0);
    lv_obj_center(lCode);

    if (!sl.loaded) {
      lv_obj_t *lHead = lv_label_create(slotCard);
      lv_label_set_text(lHead, sl.label.c_str());
      lv_obj_set_style_text_font(lHead, &fb_font_de_16, 0);
      lv_obj_set_style_text_color(lHead, COL_TEXT, 0);
      lv_obj_set_pos(lHead, 66, 4);

      lv_obj_t *lEmpty = lv_label_create(slotCard);
      lv_label_set_text(lEmpty, "Kein Filament geladen");
      lv_obj_set_style_text_font(lEmpty, &fb_font_de_14, 0);
      lv_obj_set_style_text_color(lEmpty, COL_MUTED, 0);
      lv_obj_set_pos(lEmpty, 66, 28);
      continue;
    }

    String title = sl.label + ": " + sl.materialName;
    lv_obj_t *lMat = lv_label_create(slotCard);
    lv_label_set_text(lMat, title.c_str());
    lv_label_set_long_mode(lMat, LV_LABEL_LONG_DOT);
    lv_obj_set_size(lMat, 274, 22);
    lv_obj_set_style_text_font(lMat, &fb_font_de_16, 0);
    lv_obj_set_style_text_color(lMat, COL_TEXT, 0);
    lv_obj_set_pos(lMat, 66, 0);

    String sub;
    if (sl.colorName.length() > 0) sub += sl.colorName;
    if (sl.brand.length() > 0) {
      if (sub.length() > 0) sub += " · ";
      sub += sl.brand;
    }
    if (sl.unitNumber.length() > 0) {
      if (sub.length() > 0) sub += " · ";
      sub += "Spule " + sl.unitNumber;
    } else if (sl.categoryName.length() > 0) {
      if (sub.length() > 0) sub += " · ";
      sub += sl.categoryName;
    }
    lv_obj_t *lSub = lv_label_create(slotCard);
    lv_label_set_text(lSub, sub.c_str());
    lv_label_set_long_mode(lSub, LV_LABEL_LONG_DOT);
    lv_obj_set_size(lSub, 274, 20);
    lv_obj_set_style_text_font(lSub, &fb_font_de_12, 0);
    lv_obj_set_style_text_color(lSub, COL_MUTED, 0);
    lv_obj_set_pos(lSub, 66, 25);

    // Restmenge + kompakter Fuellstandsbalken unten
    if (sl.remainingAmount >= 0.0f) {
      lv_color_t remCol = COL_GREEN;
      if (sl.remainingPercent >= 0 && sl.remainingPercent < 20) remCol = COL_RED;
      else if (sl.remainingPercent >= 0 && sl.remainingPercent < 50) remCol = COL_AMBER;

      if (sl.remainingPercent >= 0) {
        lv_obj_t *rBar = lv_bar_create(slotCard);
        lv_obj_set_size(rBar, 148, 8);
        lv_obj_set_pos(rBar, 66, 62);
        lv_bar_set_range(rBar, 0, 100);
        lv_bar_set_value(rBar, sl.remainingPercent, LV_ANIM_OFF);
        lv_obj_set_style_bg_color(rBar, COL_CARD_DARK, LV_PART_MAIN);
        lv_obj_set_style_bg_color(rBar, remCol, LV_PART_INDICATOR);
        lv_obj_set_style_radius(rBar, 4, LV_PART_MAIN);
        lv_obj_set_style_radius(rBar, 4, LV_PART_INDICATOR);
      }

      String remTxt = String((int)roundf(sl.remainingAmount)) + " " + sl.unitLabel;
      if (sl.remainingPercent >= 0) {
        remTxt += " (" + String(sl.remainingPercent) + "%)";
      }
      lv_obj_t *lRem = lv_label_create(slotCard);
      lv_label_set_text(lRem, remTxt.c_str());
      lv_obj_set_style_text_font(lRem, &fb_font_de_14, 0);
      lv_obj_set_style_text_color(lRem, remCol, 0);
      lv_obj_align(lRem, LV_ALIGN_BOTTOM_RIGHT, -2, -2);
    } else if (sl.colorHex.length() >= 4) {
      // Farbpill als Hinweis fuer ungepflegtes / gewichtsloses Material
      lv_obj_t *lHex = lv_label_create(slotCard);
      lv_label_set_text(lHex, ("Farbe: " + (sl.colorName.length() > 0 ? sl.colorName : sl.colorHex)).c_str());
      lv_obj_set_style_text_font(lHex, &fb_font_de_12, 0);
      lv_obj_set_style_text_color(lHex, COL_MUTED, 0);
      lv_obj_set_pos(lHex, 66, 56);
    }
  }
}

// ============================================================
// SCREEN: AUFTRAEGE (MIT FILTERUNG WIE AM PC) & AUFTRAGSDETAIL
// ============================================================
static lv_color_t orderPriorityColor(const String &prio) {
  if (prio == "urgent") return COL_RED;
  if (prio == "high")   return COL_AMBER;
  if (prio == "low")    return COL_MUTED;
  return COL_BLUE;
}

static lv_color_t orderStatusColor(const String &st) {
  if (st == "inquiry")               return COL_BLUE;
  if (st == "awaiting_confirmation") return COL_AMBER;
  if (st == "production")            return lv_color_hex(0x2563EB);
  if (st == "shipping")              return lv_color_hex(0x6366F1);
  if (st == "completed")             return COL_GREEN;
  if (st == "rejected" || st == "cancelled") return COL_RED;
  return COL_MUTED;
}

static int orderPriorityRank(const String &prio) {
  if (prio == "urgent") return 4;
  if (prio == "high")   return 3;
  if (prio == "normal") return 2;
  return 1;
}

static lv_color_t positionStatusColor(const String &st) {
  if (st == "done")     return COL_GREEN;
  if (st == "printing") return COL_BLUE;
  if (st == "sliced")   return COL_PURPLE;
  if (st == "failed")   return COL_RED;
  return COL_MUTED;
}

// Auftrags-Filter-State (1:1 wie OrdersListView.jsx am PC)
static bool g_ordFilterArchived = false;
static String g_ordStatusFilter = "all"; // "all" oder einer der 7 PC-Status
static String g_ordSortMode = "newest";  // "newest", "due_date", "priority", "gross_desc", "number"
static std::vector<String> g_ordSelPriorities;
static std::vector<String> g_ordSelDueBuckets;
static std::vector<String> g_ordSelDevices;
static std::vector<String> g_ordSelMaterials;

static lv_obj_t *contOrdStatusBar = nullptr;
static lv_obj_t *btnOrdArchiveToggle = nullptr;
static lv_obj_t *lblOrdArchiveToggle = nullptr;
static lv_obj_t *btnOrdFilterModal = nullptr;
static lv_obj_t *lblOrdFilterModal = nullptr;
static lv_obj_t *ordFilterModalOverlay = nullptr;

// Temporärer State im Filter-Modal
static std::vector<String> g_ordTmpPriorities;
static std::vector<String> g_ordTmpDueBuckets;
static std::vector<String> g_ordTmpDevices;
static std::vector<String> g_ordTmpMaterials;
static String g_ordTmpSortMode = "newest";

static bool vecContainsStr(const std::vector<String> &v, const String &s) {
  return std::find(v.begin(), v.end(), s) != v.end();
}

static void vecToggleStr(std::vector<String> &v, const String &s) {
  auto it = std::find(v.begin(), v.end(), s);
  if (it != v.end()) v.erase(it);
  else v.push_back(s);
}

static int countActiveAdvancedOrderFilters() {
  return (int)g_ordSelPriorities.size()
       + (int)g_ordSelDueBuckets.size()
       + (int)g_ordSelDevices.size()
       + (int)g_ordSelMaterials.size()
       + (g_ordSortMode != "newest" ? 1 : 0);
}

static void closeOrderFilterModal() {
  if (ordFilterModalOverlay) {
    lv_obj_del(ordFilterModalOverlay);
    ordFilterModalOverlay = nullptr;
  }
}

static void styleFilterChipBtn(lv_obj_t *btn, lv_obj_t *lbl, bool active, lv_color_t activeCol) {
  lv_obj_set_style_bg_color(btn, active ? activeCol : COL_CARD_DARK, 0);
  lv_obj_set_style_bg_opa(btn, active ? LV_OPA_COVER : LV_OPA_COVER, 0);
  lv_obj_set_style_border_color(btn, active ? activeCol : COL_BORDER, 0);
  lv_obj_set_style_border_width(btn, 1, 0);
  lv_obj_set_style_text_color(lbl, active ? COL_WHITE : COL_TEXT, 0);
}

static void openOrderFilterModal() {
  closeOrderFilterModal();
  g_ordTmpPriorities = g_ordSelPriorities;
  g_ordTmpDueBuckets = g_ordSelDueBuckets;
  g_ordTmpDevices    = g_ordSelDevices;
  g_ordTmpMaterials  = g_ordSelMaterials;
  g_ordTmpSortMode   = g_ordSortMode;

  std::vector<String> availDevs;
  std::vector<String> availMats;
  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(80)) == pdTRUE) {
    for (const auto &o : netState.orders) {
      if (o.deviceNames.empty()) {
        if (!vecContainsStr(availDevs, "__none__")) availDevs.push_back("__none__");
      } else {
        for (const auto &dn : o.deviceNames) {
          if (!vecContainsStr(availDevs, dn)) availDevs.push_back(dn);
        }
      }
      if (o.materialNames.empty()) {
        if (!vecContainsStr(availMats, "__none__")) availMats.push_back("__none__");
      } else {
        for (const auto &mn : o.materialNames) {
          if (!vecContainsStr(availMats, mn)) availMats.push_back(mn);
        }
      }
    }
    xSemaphoreGive(netState.mtx);
  }
  std::sort(availDevs.begin(), availDevs.end());
  std::sort(availMats.begin(), availMats.end());

  lv_obj_t *scr = lv_scr_act();
  if (!scr) return;

  ordFilterModalOverlay = lv_obj_create(scr);
  lv_obj_set_size(ordFilterModalOverlay, SCREEN_W, SCREEN_H);
  lv_obj_align(ordFilterModalOverlay, LV_ALIGN_CENTER, 0, 0);
  lv_obj_set_style_bg_color(ordFilterModalOverlay, lv_color_hex(0x020617), 0);
  lv_obj_set_style_bg_opa(ordFilterModalOverlay, LV_OPA_70, 0);
  lv_obj_set_style_border_width(ordFilterModalOverlay, 0, 0);
  lv_obj_set_style_radius(ordFilterModalOverlay, 0, 0);
  lv_obj_clear_flag(ordFilterModalOverlay, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *card = lv_obj_create(ordFilterModalOverlay);
  lv_obj_set_size(card, 720, 430);
  lv_obj_align(card, LV_ALIGN_CENTER, 0, 0);
  lv_obj_set_style_bg_color(card, COL_CARD, 0);
  lv_obj_set_style_border_color(card, COL_BLUE, 0);
  lv_obj_set_style_border_width(card, 2, 0);
  lv_obj_set_style_radius(card, 16, 0);
  lv_obj_set_style_pad_all(card, 16, 0);
  lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *lHdr = lv_label_create(card);
  lv_label_set_text(lHdr, LV_SYMBOL_LIST "  Filter & Sortierung (wie am PC)");
  lv_obj_set_style_text_font(lHdr, &fb_font_de_20, 0);
  lv_obj_set_style_text_color(lHdr, COL_TEXT, 0);
  lv_obj_align(lHdr, LV_ALIGN_TOP_LEFT, 0, 0);

  lv_obj_t *btnCloseTop = lv_btn_create(card);
  lv_obj_set_size(btnCloseTop, 38, 34);
  lv_obj_align(btnCloseTop, LV_ALIGN_TOP_RIGHT, 0, -2);
  lv_obj_set_style_bg_color(btnCloseTop, COL_CARD_DARK, 0);
  lv_obj_set_style_border_color(btnCloseTop, COL_BORDER, 0);
  lv_obj_set_style_border_width(btnCloseTop, 1, 0);
  lv_obj_set_style_radius(btnCloseTop, 8, 0);
  lv_obj_set_style_shadow_width(btnCloseTop, 0, 0);
  lv_obj_t *lX = lv_label_create(btnCloseTop);
  lv_label_set_text(lX, LV_SYMBOL_CLOSE);
  lv_obj_set_style_text_color(lX, COL_TEXT, 0);
  lv_obj_center(lX);
  lv_obj_add_event_cb(btnCloseTop, [](lv_event_t *) { closeOrderFilterModal(); }, LV_EVENT_CLICKED, nullptr);

  lv_obj_t *scrollBody = lv_obj_create(card);
  lv_obj_set_size(scrollBody, 684, 304);
  lv_obj_align(scrollBody, LV_ALIGN_TOP_MID, 0, 42);
  lv_obj_set_style_bg_opa(scrollBody, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(scrollBody, 0, 0);
  lv_obj_set_style_pad_all(scrollBody, 2, 0);
  lv_obj_set_style_pad_row(scrollBody, 10, 0);
  lv_obj_set_flex_flow(scrollBody, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_scroll_dir(scrollBody, LV_DIR_VER);
  lv_obj_clear_flag(scrollBody, LV_OBJ_FLAG_SCROLL_ELASTIC);

  auto addSectionTitle = [&](const char *title) {
    lv_obj_t *lt = lv_label_create(scrollBody);
    lv_label_set_text(lt, title);
    lv_obj_set_style_text_font(lt, &fb_font_de_14, 0);
    lv_obj_set_style_text_color(lt, COL_MUTED, 0);
  };

  auto addChipRow = [&]() -> lv_obj_t * {
    lv_obj_t *r = lv_obj_create(scrollBody);
    lv_obj_set_size(r, 670, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(r, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(r, 0, 0);
    lv_obj_set_style_pad_all(r, 0, 0);
    lv_obj_set_style_pad_column(r, 8, 0);
    lv_obj_set_style_pad_row(r, 8, 0);
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_clear_flag(r, LV_OBJ_FLAG_SCROLLABLE);
    return r;
  };

  // Struktur für Chip-Callbacks (statisch im Heap-Vector, beim Modal-Reopen neu befüllt)
  struct FilterChipCtx {
    uint8_t group; // 0=prio, 1=due, 2=dev, 3=mat, 4=sort
    String value;
    lv_obj_t *lbl;
    lv_color_t activeCol;
  };
  static std::vector<FilterChipCtx *> chipCtxs;
  static std::vector<lv_obj_t *> sortBtns;
  static std::vector<lv_obj_t *> sortLbls;
  static std::vector<String> sortIds;
  for (auto *p : chipCtxs) delete p;
  chipCtxs.clear();
  sortBtns.clear();
  sortLbls.clear();
  sortIds.clear();

  auto makeChip = [&](lv_obj_t *row, uint8_t group, const String &val, const String &label, bool active, lv_color_t activeCol) {
    lv_obj_t *b = lv_btn_create(row);
    lv_obj_set_size(b, LV_SIZE_CONTENT, 38);
    lv_obj_set_style_radius(b, 10, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_set_style_pad_hor(b, 14, 0);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, label.c_str());
    lv_obj_set_style_text_font(l, &fb_font_de_14, 0);
    lv_obj_center(l);
    styleFilterChipBtn(b, l, active, activeCol);

    auto *ctx = new FilterChipCtx{group, val, l, activeCol};
    chipCtxs.push_back(ctx);
    if (group == 4) {
      sortBtns.push_back(b);
      sortLbls.push_back(l);
      sortIds.push_back(val);
    }

    lv_obj_add_event_cb(b, [](lv_event_t *e) {
      auto *c = (FilterChipCtx *)lv_event_get_user_data(e);
      lv_obj_t *btn = lv_event_get_target(e);
      if (!c) return;
      if (c->group == 0) {
        vecToggleStr(g_ordTmpPriorities, c->value);
        styleFilterChipBtn(btn, c->lbl, vecContainsStr(g_ordTmpPriorities, c->value), c->activeCol);
      } else if (c->group == 1) {
        vecToggleStr(g_ordTmpDueBuckets, c->value);
        styleFilterChipBtn(btn, c->lbl, vecContainsStr(g_ordTmpDueBuckets, c->value), c->activeCol);
      } else if (c->group == 2) {
        vecToggleStr(g_ordTmpDevices, c->value);
        styleFilterChipBtn(btn, c->lbl, vecContainsStr(g_ordTmpDevices, c->value), c->activeCol);
      } else if (c->group == 3) {
        vecToggleStr(g_ordTmpMaterials, c->value);
        styleFilterChipBtn(btn, c->lbl, vecContainsStr(g_ordTmpMaterials, c->value), c->activeCol);
      } else if (c->group == 4) {
        g_ordTmpSortMode = c->value;
        for (size_t k = 0; k < sortBtns.size(); k++) {
          styleFilterChipBtn(sortBtns[k], sortLbls[k], sortIds[k] == g_ordTmpSortMode, COL_BLUE);
        }
      }
    }, LV_EVENT_CLICKED, ctx);
  };

  // 1. Sortierung
  addSectionTitle("Sortierung");
  lv_obj_t *rSort = addChipRow();
  makeChip(rSort, 4, "newest",     "Neueste zuerst", g_ordTmpSortMode == "newest",     COL_BLUE);
  makeChip(rSort, 4, "due_date",   "Fälligkeit",     g_ordTmpSortMode == "due_date",   COL_BLUE);
  makeChip(rSort, 4, "priority",   "Priorität",      g_ordTmpSortMode == "priority",   COL_BLUE);
  makeChip(rSort, 4, "gross_desc", "Bruttopreis",    g_ordTmpSortMode == "gross_desc", COL_BLUE);
  makeChip(rSort, 4, "number",     "Auftragsnr.",    g_ordTmpSortMode == "number",     COL_BLUE);

  // 2. Priorität
  addSectionTitle("Priorität");
  lv_obj_t *rPrio = addChipRow();
  makeChip(rPrio, 0, "low",    "Niedrig",  vecContainsStr(g_ordTmpPriorities, "low"),    COL_SLATE);
  makeChip(rPrio, 0, "normal", "Normal",   vecContainsStr(g_ordTmpPriorities, "normal"), COL_BLUE);
  makeChip(rPrio, 0, "high",   "Hoch",     vecContainsStr(g_ordTmpPriorities, "high"),   COL_AMBER);
  makeChip(rPrio, 0, "urgent", "Dringend", vecContainsStr(g_ordTmpPriorities, "urgent"), COL_RED);

  // 3. Fälligkeit
  addSectionTitle("Fälligkeit");
  lv_obj_t *rDue = addChipRow();
  makeChip(rDue, 1, "overdue",     "Überfällig",      vecContainsStr(g_ordTmpDueBuckets, "overdue"),     COL_RED);
  makeChip(rDue, 1, "next_7d",     "Nächste 7 Tage",  vecContainsStr(g_ordTmpDueBuckets, "next_7d"),     COL_AMBER);
  makeChip(rDue, 1, "later",       "Später (> 7 T.)", vecContainsStr(g_ordTmpDueBuckets, "later"),       COL_GREEN);
  makeChip(rDue, 1, "past_closed", "Verg. (erled.)",  vecContainsStr(g_ordTmpDueBuckets, "past_closed"), COL_SLATE);
  makeChip(rDue, 1, "none",        "Ohne Termin",     vecContainsStr(g_ordTmpDueBuckets, "none"),        COL_SLATE);

  // 4. Geräte (dynamisch)
  if (!availDevs.empty()) {
    addSectionTitle("Gerät");
    lv_obj_t *rDev = addChipRow();
    for (const auto &dn : availDevs) {
      String lbl = (dn == "__none__") ? "Ohne Gerät" : dn;
      if (lbl.length() > 26) lbl = lbl.substring(0, 23) + "...";
      makeChip(rDev, 2, dn, lbl, vecContainsStr(g_ordTmpDevices, dn), COL_BLUE);
    }
  }

  // 5. Material (dynamisch)
  if (!availMats.empty()) {
    addSectionTitle("Material");
    lv_obj_t *rMat = addChipRow();
    for (const auto &mn : availMats) {
      String lbl = (mn == "__none__") ? "Ohne Material" : mn;
      if (lbl.length() > 26) lbl = lbl.substring(0, 23) + "...";
      makeChip(rMat, 3, mn, lbl, vecContainsStr(g_ordTmpMaterials, mn), COL_PURPLE);
    }
  }

  // Footer-Buttons (>= 44px)
  lv_obj_t *btnReset = lv_btn_create(card);
  lv_obj_set_size(btnReset, 180, 44);
  lv_obj_align(btnReset, LV_ALIGN_BOTTOM_LEFT, 0, 0);
  lv_obj_set_style_bg_color(btnReset, COL_CARD_DARK, 0);
  lv_obj_set_style_border_color(btnReset, COL_BORDER, 0);
  lv_obj_set_style_border_width(btnReset, 1, 0);
  lv_obj_set_style_radius(btnReset, 10, 0);
  lv_obj_set_style_shadow_width(btnReset, 0, 0);
  lv_obj_t *lRst = lv_label_create(btnReset);
  lv_label_set_text(lRst, LV_SYMBOL_REFRESH "  Zurücksetzen");
  lv_obj_set_style_text_font(lRst, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lRst, COL_TEXT, 0);
  lv_obj_center(lRst);
  lv_obj_add_event_cb(btnReset, [](lv_event_t *) {
    g_ordStatusFilter = "all";
    g_ordSelPriorities.clear();
    g_ordSelDueBuckets.clear();
    g_ordSelDevices.clear();
    g_ordSelMaterials.clear();
    g_ordSortMode = "newest";
    closeOrderFilterModal();
    renderOrdersListUI();
  }, LV_EVENT_CLICKED, nullptr);

  lv_obj_t *btnApply = lv_btn_create(card);
  lv_obj_set_size(btnApply, 200, 44);
  lv_obj_align(btnApply, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
  lv_obj_set_style_bg_color(btnApply, COL_BLUE, 0);
  lv_obj_set_style_radius(btnApply, 10, 0);
  lv_obj_set_style_shadow_width(btnApply, 0, 0);
  lv_obj_t *lApp = lv_label_create(btnApply);
  lv_label_set_text(lApp, LV_SYMBOL_OK "  Übernehmen");
  lv_obj_set_style_text_font(lApp, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lApp, COL_WHITE, 0);
  lv_obj_center(lApp);
  lv_obj_add_event_cb(btnApply, [](lv_event_t *) {
    g_ordSelPriorities = g_ordTmpPriorities;
    g_ordSelDueBuckets = g_ordTmpDueBuckets;
    g_ordSelDevices    = g_ordTmpDevices;
    g_ordSelMaterials  = g_ordTmpMaterials;
    g_ordSortMode      = g_ordTmpSortMode;
    closeOrderFilterModal();
    renderOrdersListUI();
  }, LV_EVENT_CLICKED, nullptr);
}

void buildOrdersScreen() {
  scrOrders = lv_obj_create(nullptr);
  lv_obj_set_style_bg_color(scrOrders, COL_BG, 0);
  lv_obj_set_style_bg_opa(scrOrders, LV_OPA_COVER, 0);
  lv_obj_clear_flag(scrOrders, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *header = createSubScreenHeader(
    scrOrders,
    "Aufträge",
    [](lv_event_t *) { openHomeScreen(); }
  );

  lv_obj_t *btnRefresh = lv_btn_create(header);
  lv_obj_set_size(btnRefresh, 126, 38);
  lv_obj_align(btnRefresh, LV_ALIGN_RIGHT_MID, 0, 0);
  lv_obj_set_style_bg_color(btnRefresh, COL_BLUE, 0);
  lv_obj_set_style_radius(btnRefresh, 10, 0);
  lv_obj_set_style_shadow_width(btnRefresh, 0, 0);
  lv_obj_t *lRef = lv_label_create(btnRefresh);
  lv_label_set_text(lRef, LV_SYMBOL_REFRESH " Laden");
  lv_obj_set_style_text_font(lRef, &fb_font_de_14, 0);
  lv_obj_center(lRef);
  lv_obj_add_event_cb(btnRefresh, [](lv_event_t *) {
    if (enqueueNetJob(NET_JOB_FETCH_ORDERS, false, "", g_ordFilterArchived ? 1 : 0)) {
      if (lblOrdersStatus) {
        lv_label_set_text(lblOrdersStatus, "Lade...");
        lv_obj_set_style_text_color(lblOrdersStatus, COL_MUTED, 0);
      }
      lastOrdersAutoRefreshMs = millis();
    }
  }, LV_EVENT_CLICKED, nullptr);

  btnOrdFilterModal = lv_btn_create(header);
  lv_obj_set_size(btnOrdFilterModal, 118, 38);
  lv_obj_align(btnOrdFilterModal, LV_ALIGN_RIGHT_MID, -134, 0);
  lv_obj_set_style_bg_color(btnOrdFilterModal, COL_CARD_DARK, 0);
  lv_obj_set_style_border_color(btnOrdFilterModal, COL_BORDER, 0);
  lv_obj_set_style_border_width(btnOrdFilterModal, 1, 0);
  lv_obj_set_style_radius(btnOrdFilterModal, 10, 0);
  lv_obj_set_style_shadow_width(btnOrdFilterModal, 0, 0);
  lblOrdFilterModal = lv_label_create(btnOrdFilterModal);
  lv_label_set_text(lblOrdFilterModal, LV_SYMBOL_LIST " Filter");
  lv_obj_set_style_text_font(lblOrdFilterModal, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lblOrdFilterModal, COL_TEXT, 0);
  lv_obj_center(lblOrdFilterModal);
  lv_obj_add_event_cb(btnOrdFilterModal, [](lv_event_t *) { openOrderFilterModal(); }, LV_EVENT_CLICKED, nullptr);

  btnOrdArchiveToggle = lv_btn_create(header);
  lv_obj_set_size(btnOrdArchiveToggle, 104, 38);
  lv_obj_align(btnOrdArchiveToggle, LV_ALIGN_RIGHT_MID, -260, 0);
  lv_obj_set_style_bg_color(btnOrdArchiveToggle, COL_CARD_DARK, 0);
  lv_obj_set_style_border_color(btnOrdArchiveToggle, COL_BORDER, 0);
  lv_obj_set_style_border_width(btnOrdArchiveToggle, 1, 0);
  lv_obj_set_style_radius(btnOrdArchiveToggle, 10, 0);
  lv_obj_set_style_shadow_width(btnOrdArchiveToggle, 0, 0);
  lblOrdArchiveToggle = lv_label_create(btnOrdArchiveToggle);
  lv_label_set_text(lblOrdArchiveToggle, "Archiv");
  lv_obj_set_style_text_font(lblOrdArchiveToggle, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lblOrdArchiveToggle, COL_TEXT, 0);
  lv_obj_center(lblOrdArchiveToggle);
  lv_obj_add_event_cb(btnOrdArchiveToggle, [](lv_event_t *) {
    g_ordFilterArchived = !g_ordFilterArchived;
    g_ordStatusFilter = "all";
    enqueueNetJob(NET_JOB_FETCH_ORDERS, false, "", g_ordFilterArchived ? 1 : 0);
    lastOrdersAutoRefreshMs = millis();
    renderOrdersListUI();
  }, LV_EVENT_CLICKED, nullptr);

  // Status-Tab-Leiste (horizontal scrollbar, wie am PC) + Zähler rechts
  lv_obj_t *infoBar = lv_obj_create(scrOrders);
  lv_obj_set_size(infoBar, SCREEN_W - 24, 46);
  lv_obj_align(infoBar, LV_ALIGN_TOP_MID, 0, 64);
  lv_obj_set_style_bg_color(infoBar, COL_CARD, 0);
  lv_obj_set_style_border_color(infoBar, COL_BORDER, 0);
  lv_obj_set_style_border_width(infoBar, 1, 0);
  lv_obj_set_style_radius(infoBar, 12, 0);
  lv_obj_set_style_pad_hor(infoBar, 8, 0);
  lv_obj_set_style_pad_ver(infoBar, 4, 0);
  lv_obj_clear_flag(infoBar, LV_OBJ_FLAG_SCROLLABLE);

  contOrdStatusBar = lv_obj_create(infoBar);
  lv_obj_set_size(contOrdStatusBar, SCREEN_W - 180, 38);
  lv_obj_align(contOrdStatusBar, LV_ALIGN_LEFT_MID, 0, 0);
  lv_obj_set_style_bg_opa(contOrdStatusBar, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(contOrdStatusBar, 0, 0);
  lv_obj_set_style_pad_all(contOrdStatusBar, 0, 0);
  lv_obj_set_style_pad_column(contOrdStatusBar, 6, 0);
  lv_obj_set_flex_flow(contOrdStatusBar, LV_FLEX_FLOW_ROW);
  lv_obj_set_scroll_dir(contOrdStatusBar, LV_DIR_HOR);
  lv_obj_set_scrollbar_mode(contOrdStatusBar, LV_SCROLLBAR_MODE_OFF);
  lv_obj_clear_flag(contOrdStatusBar, LV_OBJ_FLAG_SCROLL_ELASTIC);

  lblOrdersStatus = lv_label_create(infoBar);
  lv_label_set_text(lblOrdersStatus, "");
  lv_obj_set_style_text_font(lblOrdersStatus, &fb_font_de_12, 0);
  lv_obj_set_style_text_color(lblOrdersStatus, COL_MUTED, 0);
  lv_obj_align(lblOrdersStatus, LV_ALIGN_RIGHT_MID, -4, 0);

  // Scrollbare Auftragsliste
  contOrdersList = lv_obj_create(scrOrders);
  lv_obj_set_size(contOrdersList, SCREEN_W - 24, SCREEN_H - 120);
  lv_obj_align(contOrdersList, LV_ALIGN_TOP_MID, 0, 114);
  lv_obj_set_style_bg_opa(contOrdersList, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(contOrdersList, 0, 0);
  lv_obj_set_style_pad_all(contOrdersList, 6, 0);
  lv_obj_set_style_pad_row(contOrdersList, 10, 0);
  lv_obj_set_flex_flow(contOrdersList, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_scroll_dir(contOrdersList, LV_DIR_VER);
  lv_obj_clear_flag(contOrdersList, LV_OBJ_FLAG_SCROLL_ELASTIC);
}

void renderOrdersListUI() {
  if (!contOrdersList) return;
  lv_obj_clean(contOrdersList);

  String err;
  std::vector<TerminalOrderSummary> rawList;
  TerminalOrderCounts cnt;
  uint32_t updatedMs = 0;

  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
    err = netState.ordersError;
    rawList = netState.orders;
    cnt = netState.ordersCounts;
    updatedMs = netState.ordersUpdatedMs;
    xSemaphoreGive(netState.mtx);
  }

  // Header-Filter- & Archiv-Button stylen
  if (btnOrdArchiveToggle && lblOrdArchiveToggle) {
    lv_obj_set_style_bg_color(btnOrdArchiveToggle, g_ordFilterArchived ? COL_AMBER : COL_CARD_DARK, 0);
    lv_obj_set_style_border_color(btnOrdArchiveToggle, g_ordFilterArchived ? COL_AMBER : COL_BORDER, 0);
    lv_obj_set_style_text_color(lblOrdArchiveToggle, g_ordFilterArchived ? COL_WHITE : COL_TEXT, 0);
    String arcTxt = "Archiv";
    if (cnt.archived > 0) arcTxt += " (" + String(cnt.archived) + ")";
    lv_label_set_text(lblOrdArchiveToggle, arcTxt.c_str());
  }
  int advCnt = countActiveAdvancedOrderFilters();
  if (btnOrdFilterModal && lblOrdFilterModal) {
    lv_obj_set_style_bg_color(btnOrdFilterModal, advCnt > 0 ? COL_BLUE : COL_CARD_DARK, 0);
    lv_obj_set_style_border_color(btnOrdFilterModal, advCnt > 0 ? COL_BLUE : COL_BORDER, 0);
    lv_obj_set_style_text_color(lblOrdFilterModal, advCnt > 0 ? COL_WHITE : COL_TEXT, 0);
    String fTxt = advCnt > 0 ? (String(LV_SYMBOL_LIST " Filter (") + String(advCnt) + ")") : String(LV_SYMBOL_LIST " Filter");
    lv_label_set_text(lblOrdFilterModal, fTxt.c_str());
  }

  // Status-Pills aufbauen (exakt wie PC-Status)
  if (contOrdStatusBar) {
    lv_obj_clean(contOrdStatusBar);
    struct StTabDef { const char *id; const char *label; int count; };
    const StTabDef tabs[] = {
      {"all",                   "Alle",       g_ordFilterArchived ? (int)rawList.size() : cnt.all},
      {"inquiry",               "Anfrage",    cnt.inquiry},
      {"awaiting_confirmation", "Warten",     cnt.awaitingConfirmation},
      {"production",            "Fertigung",  cnt.production},
      {"shipping",              "Versand",    cnt.shipping},
      {"completed",             "Fertig",     cnt.completed},
      {"rejected",              "Abgelehnt",  cnt.rejected},
      {"cancelled",             "Storniert",  cnt.cancelled},
    };
    static const char *tabIds[8];
    for (int t = 0; t < 8; t++) {
      tabIds[t] = tabs[t].id;
      bool active = (g_ordStatusFilter == tabs[t].id);
      lv_obj_t *pill = lv_btn_create(contOrdStatusBar);
      lv_obj_set_size(pill, LV_SIZE_CONTENT, 32);
      lv_obj_set_style_bg_color(pill, active ? COL_BLUE : COL_CARD_DARK, 0);
      lv_obj_set_style_border_color(pill, active ? COL_BLUE : COL_BORDER, 0);
      lv_obj_set_style_border_width(pill, 1, 0);
      lv_obj_set_style_radius(pill, 16, 0);
      lv_obj_set_style_shadow_width(pill, 0, 0);
      lv_obj_set_style_pad_hor(pill, 11, 0);
      lv_obj_t *lp = lv_label_create(pill);
      String pTxt = String(tabs[t].label);
      if (!g_ordFilterArchived || t == 0) pTxt += " (" + String(tabs[t].count) + ")";
      lv_label_set_text(lp, pTxt.c_str());
      lv_obj_set_style_text_font(lp, &fb_font_de_12, 0);
      lv_obj_set_style_text_color(lp, active ? COL_WHITE : COL_TEXT, 0);
      lv_obj_center(lp);
      lv_obj_add_event_cb(pill, [](lv_event_t *e) {
        const char *id = (const char *)lv_event_get_user_data(e);
        if (id) {
          g_ordStatusFilter = String(id);
          renderOrdersListUI();
        }
      }, LV_EVENT_CLICKED, (void *)tabIds[t]);
    }
  }

  // Facet-Filter anwenden (wie matchesOrderFacetFilters am PC)
  std::vector<TerminalOrderSummary> filtered;
  for (const auto &o : rawList) {
    if (g_ordStatusFilter != "all" && o.status != g_ordStatusFilter) continue;
    if (!g_ordSelPriorities.empty() && !vecContainsStr(g_ordSelPriorities, o.priority)) continue;
    if (!g_ordSelDueBuckets.empty() && !vecContainsStr(g_ordSelDueBuckets, o.dueBucket)) continue;
    if (!g_ordSelDevices.empty()) {
      bool match = false;
      if (o.deviceNames.empty()) {
        match = vecContainsStr(g_ordSelDevices, "__none__");
      } else {
        for (const auto &dn : o.deviceNames) {
          if (vecContainsStr(g_ordSelDevices, dn)) { match = true; break; }
        }
      }
      if (!match) continue;
    }
    if (!g_ordSelMaterials.empty()) {
      bool match = false;
      if (o.materialNames.empty()) {
        match = vecContainsStr(g_ordSelMaterials, "__none__");
      } else {
        for (const auto &mn : o.materialNames) {
          if (vecContainsStr(g_ordSelMaterials, mn)) { match = true; break; }
        }
      }
      if (!match) continue;
    }
    filtered.push_back(o);
  }

  // Sortierung anwenden (exakt wie OrdersListView.jsx am PC)
  std::sort(filtered.begin(), filtered.end(), [](const TerminalOrderSummary &a, const TerminalOrderSummary &b) {
    if (g_ordSortMode == "due_date") {
      String da = a.dueIso.length() > 0 ? a.dueIso : String("9999-12-31");
      String db = b.dueIso.length() > 0 ? b.dueIso : String("9999-12-31");
      if (da != db) return da < db;
    } else if (g_ordSortMode == "priority") {
      int ra = orderPriorityRank(a.priority);
      int rb = orderPriorityRank(b.priority);
      if (ra != rb) return ra > rb;
    } else if (g_ordSortMode == "gross_desc") {
      if (a.grossPrice != b.grossPrice) return a.grossPrice > b.grossPrice;
    } else if (g_ordSortMode == "number") {
      if (a.orderNumber != b.orderNumber) return a.orderNumber < b.orderNumber;
    }
    return a.id > b.id;
  });

  if (lblOrdersStatus) {
    String st;
    if (err.length() > 0 && err != "NOT_PAIRED") {
      st = "Fehler";
      lv_obj_set_style_text_color(lblOrdersStatus, COL_RED, 0);
    } else {
      st = String(filtered.size()) + " / " + String(rawList.size()) + (g_ordFilterArchived ? " Arch." : " Treffer");
      lv_obj_set_style_text_color(lblOrdersStatus, COL_MUTED, 0);
    }
    lv_label_set_text(lblOrdersStatus, st.c_str());
    lv_obj_align(lblOrdersStatus, LV_ALIGN_RIGHT_MID, -4, 0);
  }

  if (err == "NOT_PAIRED") {
    lv_obj_t *box = createStyledCard(contOrdersList, 744, 170);
    lv_obj_t *l1 = lv_label_create(box);
    lv_label_set_text(l1, "Dieses Terminal ist noch nicht mit ForgeBase gekoppelt.");
    lv_obj_set_style_text_font(l1, &fb_font_de_20, 0);
    lv_obj_set_style_text_color(l1, COL_AMBER, 0);
    lv_obj_set_pos(l1, 8, 12);

    lv_obj_t *l2 = lv_label_create(box);
    lv_label_set_text(l2, "Erstelle in ForgeBase unter Einstellungen -> Externe Geräte einen 6-stelligen Code.");
    lv_obj_set_style_text_font(l2, &fb_font_de_14, 0);
    lv_obj_set_style_text_color(l2, COL_MUTED, 0);
    lv_obj_set_pos(l2, 8, 48);

    lv_obj_t *btnGo = lv_btn_create(box);
    lv_obj_set_size(btnGo, 240, 46);
    lv_obj_set_pos(btnGo, 8, 86);
    lv_obj_set_style_bg_color(btnGo, COL_BLUE, 0);
    lv_obj_set_style_radius(btnGo, 10, 0);
    lv_obj_t *lGo = lv_label_create(btnGo);
    lv_label_set_text(lGo, LV_SYMBOL_SETTINGS "  Jetzt koppeln");
    lv_obj_center(lGo);
    lv_obj_add_event_cb(btnGo, [](lv_event_t *) { openSettingsScreen(1); }, LV_EVENT_CLICKED, nullptr);
    return;
  }

  if (err.length() > 0) {
    lv_obj_t *box = createStyledCard(contOrdersList, 744, 110);
    lv_obj_t *l1 = lv_label_create(box);
    lv_label_set_text(l1, err.c_str());
    lv_obj_set_style_text_font(l1, &fb_font_de_16, 0);
    lv_obj_set_style_text_color(l1, COL_RED, 0);
    lv_obj_center(l1);
    return;
  }

  if (filtered.empty()) {
    lv_obj_t *box = createStyledCard(contOrdersList, 744, 120);
    lv_obj_t *l1 = lv_label_create(box);
    lv_label_set_text(l1, updatedMs == 0 ? "Lade Aufträge aus ForgeBase..." : "Keine Aufträge für diese Filterauswahl.");
    lv_obj_set_style_text_font(l1, &fb_font_de_16, 0);
    lv_obj_set_style_text_color(l1, COL_MUTED, 0);
    lv_obj_center(l1);
    return;
  }

  uiOrders = filtered;

  for (size_t i = 0; i < uiOrders.size(); i++) {
    const auto &o = uiOrders[i];
    bool hasProgBar = (o.positionsCount > 0);
    lv_coord_t cardH = hasProgBar ? 124 : 96;

    lv_obj_t *card = lv_btn_create(contOrdersList);
    lv_obj_set_size(card, 744, cardH);
    lv_obj_set_style_bg_color(card, COL_CARD, 0);
    lv_obj_set_style_bg_color(card, COL_PRESSED, LV_STATE_PRESSED);
    lv_obj_set_style_border_color(card, o.isOverdue ? COL_RED : COL_BORDER, 0);
    lv_obj_set_style_border_width(card, o.isOverdue ? 2 : 1, 0);
    lv_obj_set_style_radius(card, 16, 0);
    lv_obj_set_style_shadow_width(card, 0, 0);
    lv_obj_set_style_pad_all(card, 14, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lv_color_t prioCol = orderPriorityColor(o.priority);
    lv_color_t statCol = orderStatusColor(o.status);

    // Linker farbiger Status-Streifen
    lv_obj_t *bar = lv_obj_create(card);
    lv_obj_set_size(bar, 6, cardH - 28);
    lv_obj_set_pos(bar, 0, 0);
    lv_obj_set_style_bg_color(bar, o.isOverdue ? COL_RED : statCol, 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_set_style_radius(bar, 3, 0);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_CLICKABLE);

    // Auftragsnummer-Badge
    lv_obj_t *numBadge = lv_obj_create(card);
    lv_obj_set_size(numBadge, LV_SIZE_CONTENT, 26);
    lv_obj_set_pos(numBadge, 18, 0);
    lv_obj_set_style_bg_color(numBadge, COL_CARD_DARK, 0);
    lv_obj_set_style_border_color(numBadge, COL_BORDER, 0);
    lv_obj_set_style_border_width(numBadge, 1, 0);
    lv_obj_set_style_radius(numBadge, 8, 0);
    lv_obj_set_style_pad_hor(numBadge, 8, 0);
    lv_obj_set_style_pad_ver(numBadge, 2, 0);
    lv_obj_clear_flag(numBadge, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(numBadge, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *lNum = lv_label_create(numBadge);
    lv_label_set_text(lNum, o.orderNumber.c_str());
    lv_obj_set_style_text_font(lNum, &fb_font_de_14, 0);
    lv_obj_set_style_text_color(lNum, COL_TEXT, 0);
    lv_obj_center(lNum);
    lv_obj_clear_flag(lNum, LV_OBJ_FLAG_CLICKABLE);

    // Auftragstitel neben der Nummer
    String shortTitle = o.title.length() > 26 ? (o.title.substring(0, 23) + "...") : o.title;
    lv_obj_t *lTitle = lv_label_create(card);
    lv_label_set_text(lTitle, shortTitle.c_str());
    lv_obj_set_style_text_font(lTitle, &fb_font_de_20, 0);
    lv_obj_set_style_text_color(lTitle, COL_TEXT, 0);
    lv_obj_set_pos(lTitle, 118, 0);
    lv_obj_clear_flag(lTitle, LV_OBJ_FLAG_CLICKABLE);

    // Status-Pill rechts oben (neben Priorität)
    lv_obj_t *sPill = lv_obj_create(card);
    lv_obj_set_size(sPill, LV_SIZE_CONTENT, 26);
    lv_obj_align(sPill, LV_ALIGN_TOP_RIGHT, -108, 0);
    lv_obj_set_style_bg_color(sPill, statCol, 0);
    lv_obj_set_style_bg_opa(sPill, LV_OPA_20, 0);
    lv_obj_set_style_border_color(sPill, statCol, 0);
    lv_obj_set_style_border_width(sPill, 1, 0);
    lv_obj_set_style_radius(sPill, 13, 0);
    lv_obj_set_style_pad_hor(sPill, 9, 0);
    lv_obj_set_style_pad_ver(sPill, 2, 0);
    lv_obj_clear_flag(sPill, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(sPill, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *lSP = lv_label_create(sPill);
    String shortSt = o.statusLabel.length() > 16 ? (o.statusLabel.substring(0, 14) + ".") : o.statusLabel;
    lv_label_set_text(lSP, shortSt.c_str());
    lv_obj_set_style_text_font(lSP, &fb_font_de_12, 0);
    lv_obj_set_style_text_color(lSP, statCol, 0);
    lv_obj_center(lSP);
    lv_obj_clear_flag(lSP, LV_OBJ_FLAG_CLICKABLE);

    // Prioritaets-Pill rechts oben
    lv_obj_t *pill = lv_obj_create(card);
    lv_obj_set_size(pill, LV_SIZE_CONTENT, 26);
    lv_obj_align(pill, LV_ALIGN_TOP_RIGHT, -24, 0);
    lv_obj_set_style_bg_color(pill, prioCol, 0);
    lv_obj_set_style_bg_opa(pill, LV_OPA_20, 0);
    lv_obj_set_style_border_color(pill, prioCol, 0);
    lv_obj_set_style_border_width(pill, 1, 0);
    lv_obj_set_style_radius(pill, 13, 0);
    lv_obj_set_style_pad_hor(pill, 9, 0);
    lv_obj_set_style_pad_ver(pill, 2, 0);
    lv_obj_clear_flag(pill, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(pill, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *lPill = lv_label_create(pill);
    lv_label_set_text(lPill, o.priorityLabel.c_str());
    lv_obj_set_style_text_font(lPill, &fb_font_de_12, 0);
    lv_obj_set_style_text_color(lPill, prioCol, 0);
    lv_obj_center(lPill);
    lv_obj_clear_flag(lPill, LV_OBJ_FLAG_CLICKABLE);

    // Meta-Zeile: Kunde, Faelligkeit, Drucker, Druckzeit & Gewicht
    String meta;
    if (o.customerName.length() > 0) meta += o.customerName;
    if (o.dueDate.length() > 0) {
      if (meta.length() > 0) meta += "  |  ";
      meta += (o.isOverdue ? "Überfällig: " : "Fällig: ") + o.dueDate;
    }
    if (o.deviceName.length() > 0) {
      if (meta.length() > 0) meta += "  |  ";
      meta += o.deviceName;
    }
    if (o.printHoursText.length() > 0) {
      if (meta.length() > 0) meta += "  |  ";
      meta += o.printHoursText;
    }
    if (o.weightText.length() > 0) {
      if (meta.length() > 0) meta += "  |  ";
      meta += o.weightText;
    }
    if (meta.length() == 0) meta = "Aktiver Produktionsauftrag";
    if (meta.length() > 78) meta = meta.substring(0, 75) + "...";

    lv_obj_t *lMeta = lv_label_create(card);
    lv_label_set_text(lMeta, meta.c_str());
    lv_obj_set_style_text_font(lMeta, &fb_font_de_14, 0);
    lv_obj_set_style_text_color(lMeta, o.isOverdue ? COL_RED : COL_MUTED, 0);
    lv_obj_set_pos(lMeta, 18, 34);
    lv_obj_clear_flag(lMeta, LV_OBJ_FLAG_CLICKABLE);

    // Positions-Fortschrittsbalken unten
    if (hasProgBar) {
      int pct = (o.donePositionsCount * 100) / o.positionsCount;
      lv_color_t barCol = (pct >= 100) ? COL_GREEN : (o.printingPositionsCount > 0 ? COL_BLUE : COL_AMBER);

      lv_obj_t *progBar = lv_bar_create(card);
      lv_obj_set_size(progBar, 430, 12);
      lv_obj_set_pos(progBar, 18, 68);
      lv_bar_set_range(progBar, 0, 100);
      lv_bar_set_value(progBar, pct, LV_ANIM_OFF);
      lv_obj_set_style_bg_color(progBar, COL_CARD_DARK, LV_PART_MAIN);
      lv_obj_set_style_bg_color(progBar, barCol, LV_PART_INDICATOR);
      lv_obj_set_style_radius(progBar, 6, LV_PART_MAIN);
      lv_obj_set_style_radius(progBar, 6, LV_PART_INDICATOR);
      lv_obj_clear_flag(progBar, LV_OBJ_FLAG_CLICKABLE);

      String posTxt = String(o.donePositionsCount) + "/" + String(o.positionsCount) + " Pos. fertig";
      if (o.printingPositionsCount > 0) {
        posTxt += "  (" + String(o.printingPositionsCount) + " druckt)";
      }
      lv_obj_t *lPos = lv_label_create(card);
      lv_label_set_text(lPos, posTxt.c_str());
      lv_obj_set_style_text_font(lPos, &fb_font_de_14, 0);
      lv_obj_set_style_text_color(lPos, COL_TEXT, 0);
      lv_obj_set_pos(lPos, 462, 64);
      lv_obj_clear_flag(lPos, LV_OBJ_FLAG_CLICKABLE);
    }

    // Chevron rechts
    lv_obj_t *lArrow = lv_label_create(card);
    lv_label_set_text(lArrow, LV_SYMBOL_RIGHT);
    lv_obj_set_style_text_color(lArrow, COL_MUTED, 0);
    lv_obj_align(lArrow, LV_ALIGN_RIGHT_MID, -2, 0);
    lv_obj_clear_flag(lArrow, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_add_event_cb(card, [](lv_event_t *e) {
      size_t idx = (size_t)(uintptr_t)lv_event_get_user_data(e);
      if (idx < uiOrders.size()) {
        String hdr = uiOrders[idx].orderNumber + "  " + uiOrders[idx].title;
        openOrderDetailScreen(uiOrders[idx].id, hdr);
      }
    }, LV_EVENT_CLICKED, (void *)(uintptr_t)i);
  }
}

void buildOrderDetailScreen() {
  scrOrderDetail = lv_obj_create(nullptr);
  lv_obj_set_style_bg_color(scrOrderDetail, COL_BG, 0);
  lv_obj_set_style_bg_opa(scrOrderDetail, LV_OPA_COVER, 0);
  lv_obj_clear_flag(scrOrderDetail, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *header = createSubScreenHeader(
    scrOrderDetail,
    "Auftragsdetails",
    [](lv_event_t *) { openOrdersScreen(); },
    &lblOrderDetailTitle
  );

  lv_obj_t *btnRef = lv_btn_create(header);
  lv_obj_set_size(btnRef, 146, 38);
  lv_obj_align(btnRef, LV_ALIGN_RIGHT_MID, 0, 0);
  lv_obj_set_style_bg_color(btnRef, COL_BLUE, 0);
  lv_obj_set_style_radius(btnRef, 10, 0);
  lv_obj_t *lRef = lv_label_create(btnRef);
  lv_label_set_text(lRef, LV_SYMBOL_REFRESH "  Aktualisieren");
  lv_obj_set_style_text_font(lRef, &fb_font_de_14, 0);
  lv_obj_center(lRef);
  lv_obj_add_event_cb(btnRef, [](lv_event_t *) {
    if (selectedOrderId > 0 && enqueueNetJob(NET_JOB_FETCH_ORDER_DETAIL, false, "", selectedOrderId)) {
      if (lblOrderDetailStatus) lv_label_set_text(lblOrderDetailStatus, "Lade...");
    }
  }, LV_EVENT_CLICKED, nullptr);

  lblOrderDetailStatus = lv_label_create(header);
  lv_label_set_text(lblOrderDetailStatus, "");
  lv_obj_set_style_text_font(lblOrderDetailStatus, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lblOrderDetailStatus, COL_MUTED, 0);
  lv_obj_align_to(lblOrderDetailStatus, btnRef, LV_ALIGN_OUT_LEFT_MID, -14, 0);

  contOrderDetailBody = lv_obj_create(scrOrderDetail);
  lv_obj_set_size(contOrderDetailBody, SCREEN_W - 24, SCREEN_H - 74);
  lv_obj_align(contOrderDetailBody, LV_ALIGN_TOP_MID, 0, 68);
  lv_obj_set_style_bg_opa(contOrderDetailBody, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(contOrderDetailBody, 0, 0);
  lv_obj_set_style_pad_all(contOrderDetailBody, 6, 0);
  lv_obj_set_style_pad_row(contOrderDetailBody, 12, 0);
  lv_obj_set_flex_flow(contOrderDetailBody, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_scroll_dir(contOrderDetailBody, LV_DIR_VER);
  lv_obj_clear_flag(contOrderDetailBody, LV_OBJ_FLAG_SCROLL_ELASTIC);
}

void renderOrderDetailUI() {
  if (!contOrderDetailBody) return;
  imgOrderThumb = nullptr;
  lblOrderThumbState = nullptr;
  lv_obj_clean(contOrderDetailBody);

  String err;
  TerminalOrderDetail det;
  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
    err = netState.orderDetailError;
    det = netState.orderDetail;
    xSemaphoreGive(netState.mtx);
  }

  if (lblOrderDetailStatus) lv_label_set_text(lblOrderDetailStatus, "");

  if (err.length() > 0) {
    lv_obj_t *box = createStyledCard(contOrderDetailBody, 744, 110);
    lv_obj_t *l = lv_label_create(box);
    lv_label_set_text(l, err.c_str());
    lv_obj_set_style_text_font(l, &fb_font_de_16, 0);
    lv_obj_set_style_text_color(l, COL_RED, 0);
    lv_obj_center(l);
    return;
  }

  if (!det.valid) {
    lv_obj_t *box = createStyledCard(contOrderDetailBody, 744, 110);
    lv_obj_t *l = lv_label_create(box);
    lv_label_set_text(l, "Lade Auftragsdetails & Positionen...");
    lv_obj_set_style_text_font(l, &fb_font_de_16, 0);
    lv_obj_set_style_text_color(l, COL_MUTED, 0);
    lv_obj_center(l);
    return;
  }

  if (lblOrderDetailTitle) {
    String hdr = det.orderNumber;
    if (det.title.length() > 0) {
      String t = det.title.length() > 28 ? (det.title.substring(0, 25) + "...") : det.title;
      hdr += "  -  " + t;
    }
    lv_label_set_text(lblOrderDetailTitle, hdr.c_str());
  }

  // Karte 1: Auftrags-Übersicht (Thumbnail + optisch sortierte Kopfdaten & KPI-Kacheln)
  lv_obj_t *infoCard = createStyledCard(contOrderDetailBody, 744, LV_SIZE_CONTENT, 16);
  lv_obj_set_flex_flow(infoCard, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_row(infoCard, 12, 0);

  // Obere Reihe: Links Thumbnail (falls vorhanden), rechts strukturierte Stammdaten
  lv_obj_t *heroRow = lv_obj_create(infoCard);
  lv_obj_set_size(heroRow, 712, LV_SIZE_CONTENT);
  lv_obj_set_style_bg_opa(heroRow, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(heroRow, 0, 0);
  lv_obj_set_style_pad_all(heroRow, 0, 0);
  lv_obj_set_style_pad_column(heroRow, 16, 0);
  lv_obj_set_flex_flow(heroRow, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(heroRow, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
  lv_obj_clear_flag(heroRow, LV_OBJ_FLAG_SCROLLABLE);

  lv_coord_t metaColW = 712;
  if (det.hasThumbnail) {
    metaColW = 528;
    lv_obj_t *thumbBox = lv_obj_create(heroRow);
    lv_obj_set_size(thumbBox, 168, 168);
    lv_obj_set_style_bg_color(thumbBox, COL_CARD_DARK, 0);
    lv_obj_set_style_border_color(thumbBox, COL_BORDER, 0);
    lv_obj_set_style_border_width(thumbBox, 1, 0);
    lv_obj_set_style_radius(thumbBox, 12, 0);
    lv_obj_set_style_pad_all(thumbBox, 4, 0);
    lv_obj_clear_flag(thumbBox, LV_OBJ_FLAG_SCROLLABLE);

    imgOrderThumb = lv_img_create(thumbBox);
    lv_obj_center(imgOrderThumb);
    if (uiOrderThumbImg.validFor(det.id)) {
      lv_img_set_src(imgOrderThumb, &uiOrderThumbImg.dsc);
      lv_obj_clear_flag(imgOrderThumb, LV_OBJ_FLAG_HIDDEN);
    } else {
      lv_obj_add_flag(imgOrderThumb, LV_OBJ_FLAG_HIDDEN);
    }

    lblOrderThumbState = lv_label_create(thumbBox);
    lv_obj_set_style_text_font(lblOrderThumbState, &fb_font_de_12, 0);
    lv_obj_set_style_text_color(lblOrderThumbState, COL_MUTED, 0);
    lv_obj_set_style_text_align(lblOrderThumbState, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(lblOrderThumbState, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(lblOrderThumbState, 148);
    lv_obj_center(lblOrderThumbState);
    if (uiOrderThumbImg.validFor(det.id)) {
      lv_label_set_text(lblOrderThumbState, "");
      lv_obj_add_flag(lblOrderThumbState, LV_OBJ_FLAG_HIDDEN);
    } else {
      lv_label_set_text(lblOrderThumbState, "Lade\nVorschau...");
    }
  }

  lv_obj_t *metaCol = lv_obj_create(heroRow);
  lv_obj_set_size(metaCol, metaColW, LV_SIZE_CONTENT);
  lv_obj_set_style_bg_opa(metaCol, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(metaCol, 0, 0);
  lv_obj_set_style_pad_all(metaCol, 0, 0);
  lv_obj_set_style_pad_row(metaCol, 7, 0);
  lv_obj_set_flex_flow(metaCol, LV_FLEX_FLOW_COLUMN);
  lv_obj_clear_flag(metaCol, LV_OBJ_FLAG_SCROLLABLE);

  // Badges-Reihe: Auftragsnummer · Status · Priorität
  lv_obj_t *badgeRow = lv_obj_create(metaCol);
  lv_obj_set_size(badgeRow, metaColW, LV_SIZE_CONTENT);
  lv_obj_set_style_bg_opa(badgeRow, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(badgeRow, 0, 0);
  lv_obj_set_style_pad_all(badgeRow, 0, 0);
  lv_obj_set_style_pad_column(badgeRow, 8, 0);
  lv_obj_set_style_pad_row(badgeRow, 6, 0);
  lv_obj_set_flex_flow(badgeRow, LV_FLEX_FLOW_ROW_WRAP);
  lv_obj_clear_flag(badgeRow, LV_OBJ_FLAG_SCROLLABLE);

  auto addOrderPill = [&](const String &txt, lv_color_t col, bool filled) {
    lv_obj_t *p = lv_obj_create(badgeRow);
    lv_obj_set_size(p, LV_SIZE_CONTENT, 26);
    lv_obj_set_style_bg_color(p, filled ? col : COL_CARD_DARK, 0);
    lv_obj_set_style_bg_opa(p, filled ? LV_OPA_20 : LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(p, filled ? col : COL_BORDER, 0);
    lv_obj_set_style_border_width(p, 1, 0);
    lv_obj_set_style_radius(p, 13, 0);
    lv_obj_set_style_pad_hor(p, 10, 0);
    lv_obj_set_style_pad_ver(p, 2, 0);
    lv_obj_clear_flag(p, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *lp = lv_label_create(p);
    lv_label_set_text(lp, txt.c_str());
    lv_obj_set_style_text_font(lp, &fb_font_de_12, 0);
    lv_obj_set_style_text_color(lp, filled ? col : COL_TEXT, 0);
    lv_obj_center(lp);
  };

  if (det.orderNumber.length() > 0) addOrderPill(det.orderNumber, COL_TEXT, false);
  lv_color_t stOrderCol = (det.status == "completed") ? COL_GREEN : (det.status == "cancelled" ? COL_RED : COL_BLUE);
  addOrderPill(det.statusLabel.length() > 0 ? det.statusLabel : "Aktiv", stOrderCol, true);
  addOrderPill("Prio: " + det.priorityLabel, orderPriorityColor(det.priority), true);

  lv_obj_t *lHead = lv_label_create(metaCol);
  lv_label_set_text(lHead, det.title.c_str());
  lv_label_set_long_mode(lHead, LV_LABEL_LONG_WRAP);
  lv_obj_set_width(lHead, metaColW);
  lv_obj_set_style_text_font(lHead, &fb_font_de_20, 0);
  lv_obj_set_style_text_color(lHead, COL_TEXT, 0);

  auto addMetaLine = [&](const String &lbl, const String &val, lv_color_t valCol) {
    if (val.length() == 0) return;
    lv_obj_t *row = lv_obj_create(metaCol);
    lv_obj_set_size(row, metaColW, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_set_style_pad_column(row, 8, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *lK = lv_label_create(row);
    lv_label_set_text(lK, lbl.c_str());
    lv_obj_set_width(lK, 86);
    lv_obj_set_style_text_font(lK, &fb_font_de_14, 0);
    lv_obj_set_style_text_color(lK, COL_MUTED, 0);

    lv_obj_t *lV = lv_label_create(row);
    lv_label_set_text(lV, val.c_str());
    lv_label_set_long_mode(lV, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(lV, metaColW - 96);
    lv_obj_set_style_text_font(lV, &fb_font_de_14, 0);
    lv_obj_set_style_text_color(lV, valCol, 0);
  };

  String custVal = det.customerName;
  if (det.customerContact.length() > 0) {
    if (custVal.length() > 0) custVal += "  (" + det.customerContact + ")";
    else custVal = det.customerContact;
  }
  addMetaLine("Kunde:", custVal, COL_TEXT);

  String srcCreated = det.sourceLabel;
  if (det.createdAtText.length() > 0) {
    if (srcCreated.length() > 0) srcCreated += "  ·  Erstellt: ";
    else srcCreated = "Erstellt: ";
    srcCreated += det.createdAtText;
  }
  addMetaLine("Quelle:", srcCreated, COL_MUTED);
  addMetaLine("Drucker:", det.deviceSummary, COL_TEXT);

  String priceLine;
  if (det.grossTotalText.length() > 0) priceLine = det.grossTotalText + " (Brutto)";
  else if (det.netTotalText.length() > 0) priceLine = det.netTotalText + " (Netto)";
  addMetaLine("Betrag:", priceLine, COL_GREEN);

  // 4-Spalten KPI-Leiste: Faelligkeit | Druckzeit | Gewicht | Fortschritt
  lv_obj_t *kpiRow = lv_obj_create(infoCard);
  lv_obj_set_size(kpiRow, 712, LV_SIZE_CONTENT);
  lv_obj_set_style_bg_opa(kpiRow, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(kpiRow, 0, 0);
  lv_obj_set_style_pad_all(kpiRow, 0, 0);
  lv_obj_set_style_pad_column(kpiRow, 10, 0);
  lv_obj_set_flex_flow(kpiRow, LV_FLEX_FLOW_ROW);
  lv_obj_clear_flag(kpiRow, LV_OBJ_FLAG_SCROLLABLE);

  auto addKpiTile = [&](const String &title, const String &val, lv_color_t valCol, int progPct = -1) {
    lv_obj_t *tile = lv_obj_create(kpiRow);
    lv_obj_set_size(tile, 170, 66);
    lv_obj_set_style_bg_color(tile, COL_CARD_DARK, 0);
    lv_obj_set_style_border_color(tile, COL_BORDER, 0);
    lv_obj_set_style_border_width(tile, 1, 0);
    lv_obj_set_style_radius(tile, 10, 0);
    lv_obj_set_style_pad_all(tile, 8, 0);
    lv_obj_set_style_pad_row(tile, 3, 0);
    lv_obj_set_flex_flow(tile, LV_FLEX_FLOW_COLUMN);
    lv_obj_clear_flag(tile, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *lT = lv_label_create(tile);
    lv_label_set_text(lT, title.c_str());
    lv_obj_set_style_text_font(lT, &fb_font_de_12, 0);
    lv_obj_set_style_text_color(lT, COL_MUTED, 0);

    lv_obj_t *lV = lv_label_create(tile);
    lv_label_set_text(lV, val.length() > 0 ? val.c_str() : "--");
    lv_obj_set_style_text_font(lV, &fb_font_de_16, 0);
    lv_obj_set_style_text_color(lV, valCol, 0);

    if (progPct >= 0) {
      lv_obj_t *pb = lv_bar_create(tile);
      lv_obj_set_size(pb, 150, 6);
      lv_bar_set_range(pb, 0, 100);
      lv_bar_set_value(pb, progPct, LV_ANIM_OFF);
      lv_obj_set_style_bg_color(pb, COL_BG, LV_PART_MAIN);
      lv_obj_set_style_bg_color(pb, progPct >= 100 ? COL_GREEN : COL_BLUE, LV_PART_INDICATOR);
      lv_obj_set_style_radius(pb, 3, LV_PART_MAIN);
      lv_obj_set_style_radius(pb, 3, LV_PART_INDICATOR);
    }
  };

  String dueVal = det.dueDate.length() > 0 ? det.dueDate : "Kein Termin";
  addKpiTile(det.isOverdue ? "Überfällig" : "Fälligkeit", dueVal, det.isOverdue ? COL_RED : COL_TEXT);
  addKpiTile("Druckzeit", det.printHoursText, COL_BLUE);
  addKpiTile("Materialgewicht", det.weightText, COL_AMBER);
  int ordPct = (det.positionsCount > 0) ? ((det.donePositionsCount * 100) / det.positionsCount) : 0;
  String progVal = String(det.donePositionsCount) + "/" + String(det.positionsCount) + " Pos.";
  addKpiTile("Fortschritt", progVal, ordPct >= 100 ? COL_GREEN : COL_TEXT, ordPct);

  if (det.notes.length() > 0) {
    lv_obj_t *noteBox = lv_obj_create(infoCard);
    lv_obj_set_size(noteBox, 712, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(noteBox, COL_CARD_DARK, 0);
    lv_obj_set_style_border_color(noteBox, COL_BORDER, 0);
    lv_obj_set_style_border_width(noteBox, 1, 0);
    lv_obj_set_style_radius(noteBox, 10, 0);
    lv_obj_set_style_pad_all(noteBox, 10, 0);
    lv_obj_clear_flag(noteBox, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *lNote = lv_label_create(noteBox);
    lv_label_set_text(lNote, ("Notiz: " + det.notes).c_str());
    lv_label_set_long_mode(lNote, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(lNote, 688);
    lv_obj_set_style_text_font(lNote, &fb_font_de_14, 0);
    lv_obj_set_style_text_color(lNote, COL_TEXT, 0);
  }

  // Abschnitt: Positionen
  lv_obj_t *posHeader = lv_label_create(contOrderDetailBody);
  lv_label_set_text(posHeader, ("Positionen (" + String(det.positions.size()) + ")").c_str());
  lv_obj_set_style_text_font(posHeader, &fb_font_de_16, 0);
  lv_obj_set_style_text_color(posHeader, COL_TEXT, 0);

  if (det.positions.empty()) {
    lv_obj_t *emptyBox = createStyledCard(contOrderDetailBody, 744, 72);
    lv_obj_t *lE = lv_label_create(emptyBox);
    lv_label_set_text(lE, "Keine Positionen hinterlegt.");
    lv_obj_set_style_text_color(lE, COL_MUTED, 0);
    lv_obj_center(lE);
    return;
  }

  for (const auto &p : det.positions) {
    lv_obj_t *pCard = createStyledCard(contOrderDetailBody, 744, LV_SIZE_CONTENT, 14);
    lv_obj_set_flex_flow(pCard, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(pCard, 6, 0);

    // Kopfzeile der Position: Pos. 01 · 2x · Kategorie · Titel · Status-Pill
    lv_obj_t *pTop = lv_obj_create(pCard);
    lv_obj_set_size(pTop, 714, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(pTop, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(pTop, 0, 0);
    lv_obj_set_style_pad_all(pTop, 0, 0);
    lv_obj_clear_flag(pTop, LV_OBJ_FLAG_SCROLLABLE);

    char posPrefix[32];
    snprintf(posPrefix, sizeof(posPrefix), "Pos. %02d  (%dx)  ", p.positionNumber, p.quantity);
    String pTitleFull = String(posPrefix) + p.title;
    lv_obj_t *lPTitle = lv_label_create(pTop);
    lv_label_set_text(lPTitle, pTitleFull.c_str());
    lv_label_set_long_mode(lPTitle, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(lPTitle, 575);
    lv_obj_set_style_text_font(lPTitle, &fb_font_de_16, 0);
    lv_obj_set_style_text_color(lPTitle, COL_TEXT, 0);
    lv_obj_align(lPTitle, LV_ALIGN_LEFT_MID, 0, 0);

    lv_color_t stCol = positionStatusColor(p.status);
    lv_obj_t *stPill = lv_obj_create(pTop);
    lv_obj_set_size(stPill, LV_SIZE_CONTENT, 26);
    lv_obj_align(stPill, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_bg_color(stPill, stCol, 0);
    lv_obj_set_style_bg_opa(stPill, LV_OPA_20, 0);
    lv_obj_set_style_border_color(stPill, stCol, 0);
    lv_obj_set_style_border_width(stPill, 1, 0);
    lv_obj_set_style_radius(stPill, 13, 0);
    lv_obj_set_style_pad_hor(stPill, 10, 0);
    lv_obj_set_style_pad_ver(stPill, 2, 0);
    lv_obj_clear_flag(stPill, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *lSt = lv_label_create(stPill);
    lv_label_set_text(lSt, p.statusLabel.c_str());
    lv_obj_set_style_text_font(lSt, &fb_font_de_12, 0);
    lv_obj_set_style_text_color(lSt, stCol, 0);
    lv_obj_center(lSt);

    // Detailzeile 1: Kategorie, Drucker & Druckzeit
    String d1 = p.categoryLabel;
    if (p.deviceName.length() > 0) d1 += "  |  Drucker: " + p.deviceName;
    if (p.printHoursText.length() > 0) d1 += "  |  " + p.printHoursText;
    lv_obj_t *lD1 = lv_label_create(pCard);
    lv_label_set_text(lD1, d1.c_str());
    lv_obj_set_style_text_font(lD1, &fb_font_de_14, 0);
    lv_obj_set_style_text_color(lD1, COL_MUTED, 0);

    // Detailzeile 2: Material mit Farbpunkt (falls vorhanden)
    if (p.materialSummary.length() > 0) {
      lv_obj_t *matRow = lv_obj_create(pCard);
      lv_obj_set_size(matRow, 714, LV_SIZE_CONTENT);
      lv_obj_set_style_bg_opa(matRow, LV_OPA_TRANSP, 0);
      lv_obj_set_style_border_width(matRow, 0, 0);
      lv_obj_set_style_pad_all(matRow, 0, 0);
      lv_obj_set_flex_flow(matRow, LV_FLEX_FLOW_ROW);
      lv_obj_set_flex_align(matRow, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
      lv_obj_set_style_pad_column(matRow, 8, 0);
      lv_obj_clear_flag(matRow, LV_OBJ_FLAG_SCROLLABLE);

      for (const auto &hx : p.colorHexes) {
        if (hx.length() >= 4) {
          lv_obj_t *dot = lv_obj_create(matRow);
          lv_obj_set_size(dot, 16, 16);
          lv_obj_set_style_bg_color(dot, parseHexColor(hx, COL_BLUE), 0);
          lv_obj_set_style_border_color(dot, COL_BORDER, 0);
          lv_obj_set_style_border_width(dot, 1, 0);
          lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
          lv_obj_clear_flag(dot, LV_OBJ_FLAG_SCROLLABLE);
        }
      }

      lv_obj_t *lMat = lv_label_create(matRow);
      lv_label_set_text(lMat, ("Material: " + p.materialSummary).c_str());
      lv_label_set_long_mode(lMat, LV_LABEL_LONG_WRAP);
      lv_coord_t dotsW = (lv_coord_t)(p.colorHexes.size() * 24);
      lv_obj_set_width(lMat, 704 - dotsW);
      lv_obj_set_style_text_font(lMat, &fb_font_de_14, 0);
      lv_obj_set_style_text_color(lMat, COL_TEXT, 0);
    }

    // Zugeordnete CAD-Dateien
    if (p.filesSummary.length() > 0) {
      lv_obj_t *lFiles = lv_label_create(pCard);
      lv_label_set_text(lFiles, (String(LV_SYMBOL_FILE "  ") + p.filesSummary).c_str());
      lv_label_set_long_mode(lFiles, LV_LABEL_LONG_WRAP);
      lv_obj_set_width(lFiles, 710);
      lv_obj_set_style_text_font(lFiles, &fb_font_de_12, 0);
      lv_obj_set_style_text_color(lFiles, COL_BLUE, 0);
    }

    // Positionsnotiz
    if (p.notes.length() > 0) {
      lv_obj_t *lPNote = lv_label_create(pCard);
      lv_label_set_text(lPNote, ("Hinweis: " + p.notes).c_str());
      lv_label_set_long_mode(lPNote, LV_LABEL_LONG_WRAP);
      lv_obj_set_width(lPNote, 710);
      lv_obj_set_style_text_font(lPNote, &fb_font_de_12, 0);
      lv_obj_set_style_text_color(lPNote, COL_MUTED, 0);
    }
  }
}

// ============================================================
// TROCKNUNGS-TIMER HILFSFUNKTIONEN (LIVE-COUNTDOWN AUF DISPLAY)
// ============================================================
static int calcLiveRemainingSec(int baseRemSec, uint32_t fetchedAtMs) {
  if (baseRemSec <= 0) return 0;
  uint32_t elapsed = (millis() - fetchedAtMs) / 1000UL;
  if ((uint32_t)baseRemSec <= elapsed) return 0;
  return baseRemSec - (int)elapsed;
}

static int calcLiveDryingPct(int totalMin, int baseRemSec, uint32_t fetchedAtMs) {
  int rem = calcLiveRemainingSec(baseRemSec, fetchedAtMs);
  if (rem <= 0) return 100;
  int totalSec = totalMin > 0 ? totalMin * 60 : 14400;
  if (rem >= totalSec) return 0;
  int pct = ((totalSec - rem) * 100) / totalSec;
  if (pct < 0) pct = 0;
  if (pct > 99) pct = 99;
  return pct;
}

static String formatDryingDuration(int remSec) {
  if (remSec <= 0) return "FERTIG!";
  int h = remSec / 3600;
  int m = (remSec % 3600) / 60;
  int s = remSec % 60;
  if (h > 0) {
    return String(h) + "h " + (m < 10 ? "0" : "") + String(m) + "m";
  }
  return String(m) + "m " + (s < 10 ? "0" : "") + String(s) + "s";
}

static String formatDurationMinLabel(int mins) {
  int h = mins / 60;
  int m = mins % 60;
  if (m == 0) return String(h) + ",0 Std.";
  if (m == 30) return String(h) + ",5 Std.";
  return String(h) + "h " + String(m) + "m";
}

static void tickLiveDryingCountdowns() {
  // 1. Aktive Trocknung auf Spulen-Detailseite jede Sekunde aktualisieren
  if (activeScreen == SCR_UNIT_DETAIL && uiUnitDetail.valid && uiUnitDetail.isDrying) {
    int rem = calcLiveRemainingSec(uiUnitDetail.dryingRemainingSec, uiUnitDetail.dryingFetchedAtMs);
    int pct = calcLiveDryingPct(uiUnitDetail.dryingDurationMin, uiUnitDetail.dryingRemainingSec, uiUnitDetail.dryingFetchedAtMs);
    if (unitDryingCountdownLbl) {
      String txt = rem <= 0 ? "Trocknung FERTIG!" : ("Noch " + formatDryingDuration(rem));
      lv_label_set_text(unitDryingCountdownLbl, txt.c_str());
      lv_obj_set_style_text_color(unitDryingCountdownLbl, rem <= 0 ? COL_GREEN : COL_AMBER, 0);
    }
    if (unitDryingBar) {
      lv_bar_set_value(unitDryingBar, pct, LV_ANIM_OFF);
      lv_obj_set_style_bg_color(unitDryingBar, rem <= 0 ? COL_GREEN : COL_AMBER, LV_PART_INDICATOR);
    }
  }

  // 2. Aktive Trocknungs-Karten in Material -> "Trocknet" jede Sekunde aktualisieren
  if (activeScreen == SCR_MATERIALS && materialFilterMode == MAT_FILTER_DRYING) {
    size_t cnt = uiDryingItems.size();
    for (size_t i = 0; i < cnt; i++) {
      const auto &item = uiDryingItems[i];
      int rem = calcLiveRemainingSec(item.dryingRemainingSec, item.fetchedAtMs);
      int pct = calcLiveDryingPct(item.dryingDurationMin, item.dryingRemainingSec, item.fetchedAtMs);
      if (i < dryingCardRemainLbls.size() && dryingCardRemainLbls[i]) {
        String txt = formatDryingDuration(rem);
        lv_label_set_text(dryingCardRemainLbls[i], txt.c_str());
        lv_obj_set_style_text_color(dryingCardRemainLbls[i], rem <= 0 ? COL_GREEN : COL_AMBER, 0);
      }
      if (i < dryingCardBars.size() && dryingCardBars[i]) {
        lv_bar_set_value(dryingCardBars[i], pct, LV_ANIM_OFF);
        lv_obj_set_style_bg_color(dryingCardBars[i], rem <= 0 ? COL_GREEN : COL_AMBER, LV_PART_INDICATOR);
      }
    }
  }
}

// ============================================================
// SCREEN 4: MATERIAL-BESTANDSLISTE (ALLE / KNAPP / TROCKNET)
// ============================================================
static void updateMaterialFilterButtons() {
  if (!btnMatFilterAll || !btnMatFilterLow || !btnMatFilterDrying) return;
  lv_obj_set_style_bg_color(btnMatFilterAll,    materialFilterMode == MAT_FILTER_ALL    ? COL_PURPLE : COL_BORDER, 0);
  lv_obj_set_style_bg_color(btnMatFilterLow,    materialFilterMode == MAT_FILTER_LOW    ? COL_AMBER  : COL_BORDER, 0);
  lv_obj_set_style_bg_color(btnMatFilterDrying, materialFilterMode == MAT_FILTER_DRYING ? COL_AMBER  : COL_BORDER, 0);
  lv_obj_t *lA = lv_obj_get_child(btnMatFilterAll, 0);
  lv_obj_t *lL = lv_obj_get_child(btnMatFilterLow, 0);
  lv_obj_t *lD = lv_obj_get_child(btnMatFilterDrying, 0);
  if (lA) lv_obj_set_style_text_color(lA, materialFilterMode == MAT_FILTER_ALL    ? COL_WHITE : COL_TEXT, 0);
  if (lL) lv_obj_set_style_text_color(lL, materialFilterMode == MAT_FILTER_LOW    ? COL_WHITE : COL_TEXT, 0);
  if (lD) lv_obj_set_style_text_color(lD, materialFilterMode == MAT_FILTER_DRYING ? COL_WHITE : COL_TEXT, 0);
}

void buildMaterialsScreen() {
  scrMaterials = lv_obj_create(nullptr);
  lv_obj_set_style_bg_color(scrMaterials, COL_BG, 0);
  lv_obj_set_style_bg_opa(scrMaterials, LV_OPA_COVER, 0);
  lv_obj_clear_flag(scrMaterials, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *header = createSubScreenHeader(
    scrMaterials,
    "Material",
    [](lv_event_t *) { openHomeScreen(); }
  );

  // Schnellfilter: Alle | Knapp | Trocknet
  btnMatFilterAll = lv_btn_create(header);
  lv_obj_set_size(btnMatFilterAll, 70, 38);
  lv_obj_align(btnMatFilterAll, LV_ALIGN_LEFT_MID, 224, 0);
  lv_obj_set_style_radius(btnMatFilterAll, 10, 0);
  lv_obj_t *lFA = lv_label_create(btnMatFilterAll);
  lv_label_set_text(lFA, "Alle");
  lv_obj_set_style_text_font(lFA, &fb_font_de_14, 0);
  lv_obj_center(lFA);
  lv_obj_add_event_cb(btnMatFilterAll, [](lv_event_t *) {
    if (materialFilterMode != MAT_FILTER_ALL) {
      materialFilterMode = MAT_FILTER_ALL;
      updateMaterialFilterButtons();
      renderMaterialsListUI();
      enqueueNetJob(NET_JOB_FETCH_MATERIALS, false, "", 0);
    }
  }, LV_EVENT_CLICKED, nullptr);

  btnMatFilterLow = lv_btn_create(header);
  lv_obj_set_size(btnMatFilterLow, 102, 38);
  lv_obj_align(btnMatFilterLow, LV_ALIGN_LEFT_MID, 302, 0);
  lv_obj_set_style_radius(btnMatFilterLow, 10, 0);
  lv_obj_t *lFL = lv_label_create(btnMatFilterLow);
  lv_label_set_text(lFL, "Knapp");
  lv_obj_set_style_text_font(lFL, &fb_font_de_14, 0);
  lv_obj_center(lFL);
  lv_obj_add_event_cb(btnMatFilterLow, [](lv_event_t *) {
    if (materialFilterMode != MAT_FILTER_LOW) {
      materialFilterMode = MAT_FILTER_LOW;
      updateMaterialFilterButtons();
      renderMaterialsListUI();
      enqueueNetJob(NET_JOB_FETCH_MATERIALS, false, "", 1);
    }
  }, LV_EVENT_CLICKED, nullptr);

  btnMatFilterDrying = lv_btn_create(header);
  lv_obj_set_size(btnMatFilterDrying, 134, 38);
  lv_obj_align(btnMatFilterDrying, LV_ALIGN_LEFT_MID, 412, 0);
  lv_obj_set_style_radius(btnMatFilterDrying, 10, 0);
  lv_obj_t *lFD = lv_label_create(btnMatFilterDrying);
  lv_label_set_text(lFD, LV_SYMBOL_CHARGE " Trocknet");
  lv_obj_set_style_text_font(lFD, &fb_font_de_14, 0);
  lv_obj_center(lFD);
  lv_obj_add_event_cb(btnMatFilterDrying, [](lv_event_t *) {
    if (materialFilterMode != MAT_FILTER_DRYING) {
      materialFilterMode = MAT_FILTER_DRYING;
      updateMaterialFilterButtons();
      renderMaterialsListUI();
      enqueueNetJob(NET_JOB_FETCH_DRYING, false);
    }
  }, LV_EVENT_CLICKED, nullptr);

  updateMaterialFilterButtons();

  lv_obj_t *btnRef = lv_btn_create(header);
  lv_obj_set_size(btnRef, 132, 38);
  lv_obj_align(btnRef, LV_ALIGN_RIGHT_MID, 0, 0);
  lv_obj_set_style_bg_color(btnRef, COL_PURPLE, 0);
  lv_obj_set_style_radius(btnRef, 10, 0);
  lv_obj_t *lRef = lv_label_create(btnRef);
  lv_label_set_text(lRef, LV_SYMBOL_REFRESH "  Neu laden");
  lv_obj_set_style_text_font(lRef, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lRef, COL_WHITE, 0);
  lv_obj_center(lRef);
  lv_obj_add_event_cb(btnRef, [](lv_event_t *) {
    bool ok = false;
    if (materialFilterMode == MAT_FILTER_DRYING) {
      ok = enqueueNetJob(NET_JOB_FETCH_DRYING, false);
    } else {
      ok = enqueueNetJob(NET_JOB_FETCH_MATERIALS, false, "", materialFilterMode == MAT_FILTER_LOW ? 1 : 0);
    }
    if (ok && lblMaterialsStatus) lv_label_set_text(lblMaterialsStatus, "Lade...");
  }, LV_EVENT_CLICKED, nullptr);

  lblMaterialsStatus = lv_label_create(header);
  lv_label_set_text(lblMaterialsStatus, "");
  lv_obj_set_style_text_font(lblMaterialsStatus, &fb_font_de_12, 0);
  lv_obj_set_style_text_color(lblMaterialsStatus, COL_MUTED, 0);
  lv_obj_align_to(lblMaterialsStatus, btnRef, LV_ALIGN_OUT_LEFT_MID, -10, 0);

  contMaterialsList = lv_obj_create(scrMaterials);
  lv_obj_set_size(contMaterialsList, SCREEN_W - 24, SCREEN_H - 74);
  lv_obj_align(contMaterialsList, LV_ALIGN_TOP_MID, 0, 68);
  lv_obj_set_style_bg_opa(contMaterialsList, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(contMaterialsList, 0, 0);
  lv_obj_set_style_pad_all(contMaterialsList, 6, 0);
  lv_obj_set_style_pad_row(contMaterialsList, 10, 0);
  lv_obj_set_flex_flow(contMaterialsList, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_scroll_dir(contMaterialsList, LV_DIR_VER);
  lv_obj_clear_flag(contMaterialsList, LV_OBJ_FLAG_SCROLL_ELASTIC);
}

void renderMaterialsListUI() {
  if (!contMaterialsList) return;
  lv_obj_clean(contMaterialsList);
  dryingCardRemainLbls.clear();
  dryingCardBars.clear();
  updateMaterialFilterButtons();

  String err, dryErr;
  std::vector<TerminalMaterialSummary> list;
  std::vector<TerminalDryingRow> dryList;
  uint32_t updatedMs = 0, dryUpdatedMs = 0;
  int lowCnt = 0, dryCnt = 0;

  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
    err = netState.materialsError;
    list = netState.materials;
    updatedMs = netState.materialsUpdatedMs;
    lowCnt = netState.materialsLowCount;
    dryCnt = netState.materialsDryingCount;
    dryErr = netState.dryingError;
    dryList = netState.dryingItems;
    dryUpdatedMs = netState.dryingUpdatedMs;
    xSemaphoreGive(netState.mtx);
  }

  if (btnMatFilterLow) {
    lv_obj_t *lL = lv_obj_get_child(btnMatFilterLow, 0);
    if (lL) {
      String txt = lowCnt > 0 ? ("Knapp (" + String(lowCnt) + ")") : "Knapp";
      lv_label_set_text(lL, txt.c_str());
    }
  }
  if (btnMatFilterDrying) {
    lv_obj_t *lD = lv_obj_get_child(btnMatFilterDrying, 0);
    if (lD) {
      String txt = dryCnt > 0 ? (String(LV_SYMBOL_CHARGE " Trocknet (") + String(dryCnt) + ")") : String(LV_SYMBOL_CHARGE " Trocknet");
      lv_label_set_text(lD, txt.c_str());
    }
    if (materialFilterMode != MAT_FILTER_DRYING) {
      lv_obj_set_style_border_color(btnMatFilterDrying, dryCnt > 0 ? COL_AMBER : COL_BORDER, 0);
      lv_obj_set_style_border_width(btnMatFilterDrying, dryCnt > 0 ? 2 : 0, 0);
    } else {
      lv_obj_set_style_border_width(btnMatFilterDrying, 0, 0);
    }
  }

  // --- ANSICHT: AKTIV TROCKNENDE SPULEN MIT LIVE-COUNTDOWN ---
  if (materialFilterMode == MAT_FILTER_DRYING) {
    if (lblMaterialsStatus) {
      String s = dryErr.length() > 0 ? "Fehler" : (String(dryList.size()) + " aktiv");
      lv_label_set_text(lblMaterialsStatus, s.c_str());
      lv_obj_set_style_text_color(lblMaterialsStatus, dryErr.length() > 0 ? COL_RED : COL_AMBER, 0);
      lv_obj_align(lblMaterialsStatus, LV_ALIGN_RIGHT_MID, -142, 0);
    }

    if (dryErr == "NOT_PAIRED") {
      lv_obj_t *box = createStyledCard(contMaterialsList, 744, 140);
      lv_obj_t *l1 = lv_label_create(box);
      lv_label_set_text(l1, "Terminal noch nicht gekoppelt - bitte unter Einstellungen -> ForgeBase koppeln.");
      lv_obj_set_style_text_color(l1, COL_AMBER, 0);
      lv_obj_center(l1);
      return;
    }
    if (dryErr.length() > 0) {
      lv_obj_t *box = createStyledCard(contMaterialsList, 744, 100);
      lv_obj_t *l1 = lv_label_create(box);
      lv_label_set_text(l1, dryErr.c_str());
      lv_obj_set_style_text_color(l1, COL_RED, 0);
      lv_obj_center(l1);
      return;
    }

    uiDryingItems = dryList;
    if (uiDryingItems.empty()) {
      lv_obj_t *box = createStyledCard(contMaterialsList, 744, 130);
      lv_obj_t *l1 = lv_label_create(box);
      lv_label_set_text(l1, dryUpdatedMs == 0
        ? "Lade aktive Trocknungen..."
        : "Aktuell trocknet keine Spule.\nTippe eine Spule an (oder halte sie an NFC) -> 'Trocknen starten'.");
      lv_obj_set_style_text_align(l1, LV_TEXT_ALIGN_CENTER, 0);
      lv_obj_set_style_text_color(l1, COL_MUTED, 0);
      lv_obj_center(l1);
      return;
    }

    for (size_t i = 0; i < uiDryingItems.size(); i++) {
      const auto &it = uiDryingItems[i];
      int remSec = calcLiveRemainingSec(it.dryingRemainingSec, it.fetchedAtMs);
      int pct = calcLiveDryingPct(it.dryingDurationMin, it.dryingRemainingSec, it.fetchedAtMs);
      bool done = (remSec <= 0);
      lv_color_t accent = done ? COL_GREEN : COL_AMBER;

      lv_obj_t *card = lv_btn_create(contMaterialsList);
      lv_obj_set_size(card, 744, 106);
      lv_obj_set_style_bg_color(card, COL_CARD, 0);
      lv_obj_set_style_bg_color(card, COL_PRESSED, LV_STATE_PRESSED);
      lv_obj_set_style_border_color(card, accent, 0);
      lv_obj_set_style_border_width(card, 2, 0);
      lv_obj_set_style_radius(card, 14, 0);
      lv_obj_set_style_shadow_width(card, 0, 0);
      lv_obj_set_style_pad_all(card, 12, 0);
      lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

      lv_obj_t *sw = lv_obj_create(card);
      lv_obj_set_size(sw, 48, 48);
      lv_obj_set_pos(sw, 2, 4);
      lv_obj_set_style_bg_color(sw, parseHexColor(it.colorHex, COL_PURPLE), 0);
      lv_obj_set_style_border_color(sw, COL_BORDER, 0);
      lv_obj_set_style_border_width(sw, 2, 0);
      lv_obj_set_style_radius(sw, 12, 0);
      lv_obj_clear_flag(sw, LV_OBJ_FLAG_CLICKABLE);
      lv_obj_clear_flag(sw, LV_OBJ_FLAG_SCROLLABLE);
      lv_obj_t *lNum = lv_label_create(sw);
      lv_label_set_text(lNum, it.unitNumber.c_str());
      lv_obj_set_style_text_font(lNum, &fb_font_de_12, 0);
      lv_obj_set_style_text_color(lNum, COL_WHITE, 0);
      lv_obj_center(lNum);

      String title = it.materialName;
      if (title.length() > 30) title = title.substring(0, 27) + "...";
      title += " " + it.unitNumber;
      lv_obj_t *lTitle = lv_label_create(card);
      lv_label_set_text(lTitle, title.c_str());
      lv_obj_set_style_text_font(lTitle, &fb_font_de_16, 0);
      lv_obj_set_style_text_color(lTitle, COL_TEXT, 0);
      lv_obj_set_pos(lTitle, 62, 2);
      lv_obj_clear_flag(lTitle, LV_OBJ_FLAG_CLICKABLE);

      String meta;
      if (it.dryingTempC > 0) meta += String(it.dryingTempC) + " °C";
      if (it.dryingDurationMin > 0) {
        if (meta.length() > 0) meta += "  |  ";
        meta += formatDurationMinLabel(it.dryingDurationMin);
      }
      if (it.dryingStartedLabel.length() > 0 && it.dryingEndsLabel.length() > 0) {
        if (meta.length() > 0) meta += "  |  ";
        meta += it.dryingStartedLabel + " -> " + it.dryingEndsLabel;
      }
      lv_obj_t *lMeta = lv_label_create(card);
      lv_label_set_text(lMeta, meta.c_str());
      lv_obj_set_style_text_font(lMeta, &fb_font_de_14, 0);
      lv_obj_set_style_text_color(lMeta, COL_MUTED, 0);
      lv_obj_set_pos(lMeta, 62, 26);
      lv_obj_clear_flag(lMeta, LV_OBJ_FLAG_CLICKABLE);

      // Fortschrittsbalken
      lv_obj_t *pBar = lv_bar_create(card);
      lv_obj_set_size(pBar, 460, 12);
      lv_obj_set_pos(pBar, 62, 60);
      lv_bar_set_range(pBar, 0, 100);
      lv_bar_set_value(pBar, pct, LV_ANIM_OFF);
      lv_obj_set_style_bg_color(pBar, COL_CARD_DARK, LV_PART_MAIN);
      lv_obj_set_style_bg_color(pBar, accent, LV_PART_INDICATOR);
      lv_obj_set_style_radius(pBar, 6, LV_PART_MAIN);
      lv_obj_set_style_radius(pBar, 6, LV_PART_INDICATOR);
      lv_obj_clear_flag(pBar, LV_OBJ_FLAG_CLICKABLE);
      dryingCardBars.push_back(pBar);

      // Live-Restzeit oben rechts
      lv_obj_t *lRem = lv_label_create(card);
      lv_label_set_text(lRem, formatDryingDuration(remSec).c_str());
      lv_obj_set_style_text_font(lRem, &fb_font_de_20, 0);
      lv_obj_set_style_text_color(lRem, accent, 0);
      lv_obj_align(lRem, LV_ALIGN_TOP_RIGHT, -6, 2);
      lv_obj_clear_flag(lRem, LV_OBJ_FLAG_CLICKABLE);
      dryingCardRemainLbls.push_back(lRem);

      // 1-Tap "Beenden"-Button unten rechts
      lv_obj_t *btnStop = lv_btn_create(card);
      lv_obj_set_size(btnStop, 126, 36);
      lv_obj_align(btnStop, LV_ALIGN_BOTTOM_RIGHT, -2, -2);
      lv_obj_set_style_bg_color(btnStop, done ? COL_GREEN : COL_BORDER, 0);
      lv_obj_set_style_radius(btnStop, 9, 0);
      lv_obj_t *lStop = lv_label_create(btnStop);
      lv_label_set_text(lStop, LV_SYMBOL_OK "  Beenden");
      lv_obj_set_style_text_font(lStop, &fb_font_de_14, 0);
      lv_obj_set_style_text_color(lStop, done ? COL_WHITE : COL_TEXT, 0);
      lv_obj_center(lStop);
      lv_obj_add_event_cb(btnStop, [](lv_event_t *e) {
        lv_event_stop_bubbling(e);
        int uid = (int)(intptr_t)lv_event_get_user_data(e);
        if (uid > 0) {
          showNfcToast("Beende Trocknung...", COL_AMBER, 2500);
          enqueueNetJob(NET_JOB_UNIT_ACTION, false, "{\"action\":\"stop_drying\"}", uid);
        }
      }, LV_EVENT_CLICKED, (void *)(intptr_t)it.unitId);

      // Tippen auf Karte -> Spulen-Details oeffnen
      lv_obj_add_event_cb(card, [](lv_event_t *e) {
        size_t idx = (size_t)(uintptr_t)lv_event_get_user_data(e);
        if (idx < uiDryingItems.size()) {
          openUnitDetailScreen(uiDryingItems[idx].unitId, uiDryingItems[idx].materialName, SCR_MATERIALS);
        }
      }, LV_EVENT_CLICKED, (void *)(uintptr_t)i);
    }
    return;
  }

  // --- STANDARD-ANSICHT: ALLE / KNAPP ---
  if (lblMaterialsStatus) {
    String s = err.length() > 0 ? "Fehler" : (String(list.size()) + " Art.");
    lv_label_set_text(lblMaterialsStatus, s.c_str());
    lv_obj_set_style_text_color(lblMaterialsStatus, err.length() > 0 ? COL_RED : COL_MUTED, 0);
    lv_obj_align(lblMaterialsStatus, LV_ALIGN_RIGHT_MID, -142, 0);
  }

  if (err == "NOT_PAIRED") {
    lv_obj_t *box = createStyledCard(contMaterialsList, 744, 150);
    lv_obj_t *l1 = lv_label_create(box);
    lv_label_set_text(l1, "Terminal noch nicht gekoppelt - bitte unter Einstellungen -> ForgeBase koppeln.");
    lv_obj_set_style_text_color(l1, COL_AMBER, 0);
    lv_obj_center(l1);
    return;
  }

  if (err.length() > 0) {
    lv_obj_t *box = createStyledCard(contMaterialsList, 744, 100);
    lv_obj_t *l1 = lv_label_create(box);
    lv_label_set_text(l1, err.c_str());
    lv_obj_set_style_text_color(l1, COL_RED, 0);
    lv_obj_center(l1);
    return;
  }

  if (list.empty()) {
    lv_obj_t *box = createStyledCard(contMaterialsList, 744, 100);
    lv_obj_t *l1 = lv_label_create(box);
    lv_label_set_text(l1, updatedMs == 0 ? "Lade Materialien..." : (materialFilterMode == MAT_FILTER_LOW ? "Keine knappen Materialien." : "Noch keine Materialien im Bestand."));
    lv_obj_set_style_text_color(l1, COL_MUTED, 0);
    lv_obj_center(l1);
    return;
  }

  uiMaterials = list;
  for (size_t i = 0; i < uiMaterials.size(); i++) {
    const auto &m = uiMaterials[i];

    lv_obj_t *card = lv_btn_create(contMaterialsList);
    lv_obj_set_size(card, 744, 78);
    lv_obj_set_style_bg_color(card, COL_CARD, 0);
    lv_obj_set_style_bg_color(card, COL_PRESSED, LV_STATE_PRESSED);
    lv_obj_set_style_border_color(card, m.isBelowMin ? COL_RED : COL_BORDER, 0);
    lv_obj_set_style_border_width(card, m.isBelowMin ? 2 : 1, 0);
    lv_obj_set_style_radius(card, 14, 0);
    lv_obj_set_style_shadow_width(card, 0, 0);
    lv_obj_set_style_pad_all(card, 12, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    // Farbfeld
    lv_obj_t *sw = lv_obj_create(card);
    lv_obj_set_size(sw, 42, 42);
    lv_obj_align(sw, LV_ALIGN_LEFT_MID, 2, 0);
    lv_obj_set_style_bg_color(sw, parseHexColor(m.colorHex, COL_PURPLE), 0);
    lv_obj_set_style_border_color(sw, COL_BORDER, 0);
    lv_obj_set_style_border_width(sw, 2, 0);
    lv_obj_set_style_radius(sw, 11, 0);
    lv_obj_clear_flag(sw, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(sw, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *lName = lv_label_create(card);
    String shortName = m.name.length() > 34 ? (m.name.substring(0, 31) + "...") : m.name;
    lv_label_set_text(lName, shortName.c_str());
    lv_obj_set_style_text_font(lName, &fb_font_de_16, 0);
    lv_obj_set_style_text_color(lName, COL_TEXT, 0);
    lv_obj_set_pos(lName, 58, 2);
    lv_obj_clear_flag(lName, LV_OBJ_FLAG_CLICKABLE);

    String sub;
    if (m.brand.length() > 0) sub += m.brand;
    if (m.categoryName.length() > 0) { if (sub.length() > 0) sub += "  |  "; sub += m.categoryName; }
    if (m.unitsCount > 0) {
      if (sub.length() > 0) sub += "  |  ";
      sub += String(m.unitsCount) + (m.unitsCount == 1 ? " Spule" : " Spulen");
    }
    lv_obj_t *lSub = lv_label_create(card);
    lv_label_set_text(lSub, sub.c_str());
    lv_obj_set_style_text_font(lSub, &fb_font_de_14, 0);
    lv_obj_set_style_text_color(lSub, COL_MUTED, 0);
    lv_obj_set_pos(lSub, 58, 28);
    lv_obj_clear_flag(lSub, LV_OBJ_FLAG_CLICKABLE);

    // Bestand rechts farbcodiert
    lv_color_t stCol = COL_GREEN;
    if (m.isBelowMin || m.stockPercent < 20) stCol = COL_RED;
    else if (m.stockPercent < 50) stCol = COL_AMBER;

    String stockTxt = String((int)roundf(m.stock)) + " " + m.unitLabel + " (" + String(m.stockPercent) + "%)";
    lv_obj_t *lStock = lv_label_create(card);
    lv_label_set_text(lStock, stockTxt.c_str());
    lv_obj_set_style_text_font(lStock, &fb_font_de_16, 0);
    lv_obj_set_style_text_color(lStock, stCol, 0);
    lv_obj_align(lStock, LV_ALIGN_RIGHT_MID, -26, 0);
    lv_obj_clear_flag(lStock, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *lArr = lv_label_create(card);
    lv_label_set_text(lArr, LV_SYMBOL_RIGHT);
    lv_obj_set_style_text_color(lArr, COL_MUTED, 0);
    lv_obj_align(lArr, LV_ALIGN_RIGHT_MID, -2, 0);
    lv_obj_clear_flag(lArr, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_add_event_cb(card, [](lv_event_t *e) {
      size_t idx = (size_t)(uintptr_t)lv_event_get_user_data(e);
      if (idx < uiMaterials.size()) {
        const auto &mat = uiMaterials[idx];
        if (mat.unitsCount == 1 && mat.firstUnitId > 0) {
          openUnitDetailScreen(mat.firstUnitId, mat.name, SCR_MATERIALS);
        } else {
          openMaterialUnitsScreen(mat.id, mat.name);
        }
      }
    }, LV_EVENT_CLICKED, (void *)(uintptr_t)i);
  }
}

// ============================================================
// SCREEN 4b: SPULEN-AUSWAHL EINES MATERIALS
// ============================================================
void buildMaterialUnitsScreen() {
  scrMaterialUnits = lv_obj_create(nullptr);
  lv_obj_set_style_bg_color(scrMaterialUnits, COL_BG, 0);
  lv_obj_set_style_bg_opa(scrMaterialUnits, LV_OPA_COVER, 0);
  lv_obj_clear_flag(scrMaterialUnits, LV_OBJ_FLAG_SCROLLABLE);

  createSubScreenHeader(
    scrMaterialUnits,
    "Spulen",
    [](lv_event_t *) { openMaterialsScreen(); },
    &lblMatUnitsTitle
  );

  contMatUnitsList = lv_obj_create(scrMaterialUnits);
  lv_obj_set_size(contMatUnitsList, SCREEN_W - 24, SCREEN_H - 74);
  lv_obj_align(contMatUnitsList, LV_ALIGN_TOP_MID, 0, 68);
  lv_obj_set_style_bg_opa(contMatUnitsList, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(contMatUnitsList, 0, 0);
  lv_obj_set_style_pad_all(contMatUnitsList, 6, 0);
  lv_obj_set_style_pad_row(contMatUnitsList, 10, 0);
  lv_obj_set_flex_flow(contMatUnitsList, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_scroll_dir(contMatUnitsList, LV_DIR_VER);
}

void renderMaterialUnitsUI() {
  if (!contMatUnitsList) return;
  lv_obj_clean(contMatUnitsList);

  String err;
  TerminalMaterialUnitsView v;
  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
    err = netState.materialUnitsError;
    v = netState.materialUnits;
    xSemaphoreGive(netState.mtx);
  }

  if (err.length() > 0) {
    lv_obj_t *box = createStyledCard(contMatUnitsList, 744, 100);
    lv_obj_t *l = lv_label_create(box);
    lv_label_set_text(l, err.c_str());
    lv_obj_set_style_text_color(l, COL_RED, 0);
    lv_obj_center(l);
    return;
  }

  if (!v.valid) {
    lv_obj_t *box = createStyledCard(contMatUnitsList, 744, 100);
    lv_obj_t *l = lv_label_create(box);
    lv_label_set_text(l, "Lade Spulen...");
    lv_obj_set_style_text_color(l, COL_MUTED, 0);
    lv_obj_center(l);
    return;
  }

  if (lblMatUnitsTitle) lv_label_set_text(lblMatUnitsTitle, v.name.c_str());
  uiMatUnits = v.units;

  if (uiMatUnits.empty()) {
    lv_obj_t *box = createStyledCard(contMatUnitsList, 744, 100);
    lv_obj_t *l = lv_label_create(box);
    lv_label_set_text(l, "Keine Einzelspulen für dieses Material vorhanden.");
    lv_obj_set_style_text_color(l, COL_MUTED, 0);
    lv_obj_center(l);
    return;
  }

  for (size_t i = 0; i < uiMatUnits.size(); i++) {
    const auto &u = uiMatUnits[i];
    lv_obj_t *card = lv_btn_create(contMatUnitsList);
    lv_obj_set_size(card, 744, 82);
    lv_obj_set_style_bg_color(card, COL_CARD, 0);
    lv_obj_set_style_bg_color(card, COL_PRESSED, LV_STATE_PRESSED);
    lv_obj_set_style_border_color(card, COL_BORDER, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_radius(card, 14, 0);
    lv_obj_set_style_shadow_width(card, 0, 0);
    lv_obj_set_style_pad_all(card, 12, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *sw = lv_obj_create(card);
    lv_obj_set_size(sw, 44, 44);
    lv_obj_align(sw, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_bg_color(sw, parseHexColor(v.colorHex, COL_PURPLE), 0);
    lv_obj_set_style_border_color(sw, COL_BORDER, 0);
    lv_obj_set_style_border_width(sw, 2, 0);
    lv_obj_set_style_radius(sw, 11, 0);
    lv_obj_clear_flag(sw, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(sw, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *lNum = lv_label_create(sw);
    lv_label_set_text(lNum, u.unitNumber.c_str());
    lv_obj_set_style_text_font(lNum, &fb_font_de_12, 0);
    lv_obj_set_style_text_color(lNum, COL_WHITE, 0);
    lv_obj_center(lNum);

    String title = u.label + "  (" + u.statusLabel + ")";
    lv_obj_t *lT = lv_label_create(card);
    lv_label_set_text(lT, title.c_str());
    lv_obj_set_style_text_font(lT, &fb_font_de_16, 0);
    lv_obj_set_style_text_color(lT, COL_TEXT, 0);
    lv_obj_set_pos(lT, 58, 2);
    lv_obj_clear_flag(lT, LV_OBJ_FLAG_CLICKABLE);

    String sub = u.hasNfc ? "NFC OK" : "Kein NFC";
    if (u.assignedDeviceName.length() > 0) {
      sub += "  |  In: " + u.assignedDeviceName;
      if (u.assignedHeadCode.length() > 0) sub += " (" + u.assignedHeadCode + ")";
    } else if (u.storageLocation.length() > 0) {
      sub += "  |  " + u.storageLocation;
    }
    lv_obj_t *lS = lv_label_create(card);
    lv_label_set_text(lS, sub.c_str());
    lv_obj_set_style_text_font(lS, &fb_font_de_14, 0);
    lv_obj_set_style_text_color(lS, u.hasNfc ? COL_GREEN : COL_MUTED, 0);
    lv_obj_set_pos(lS, 58, 30);
    lv_obj_clear_flag(lS, LV_OBJ_FLAG_CLICKABLE);

    lv_color_t remCol = (u.remainingPercent < 20) ? COL_RED : ((u.remainingPercent < 50) ? COL_AMBER : COL_GREEN);
    String rem = String((int)roundf(u.remainingAmount)) + " / " + String((int)roundf(u.initialAmount)) + " " + v.unitLabel;
    lv_obj_t *lR = lv_label_create(card);
    lv_label_set_text(lR, rem.c_str());
    lv_obj_set_style_text_font(lR, &fb_font_de_16, 0);
    lv_obj_set_style_text_color(lR, remCol, 0);
    lv_obj_align(lR, LV_ALIGN_RIGHT_MID, -26, 0);
    lv_obj_clear_flag(lR, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *lArr = lv_label_create(card);
    lv_label_set_text(lArr, LV_SYMBOL_RIGHT);
    lv_obj_set_style_text_color(lArr, COL_MUTED, 0);
    lv_obj_align(lArr, LV_ALIGN_RIGHT_MID, -2, 0);
    lv_obj_clear_flag(lArr, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_add_event_cb(card, [](lv_event_t *e) {
      size_t idx = (size_t)(uintptr_t)lv_event_get_user_data(e);
      if (idx < uiMatUnits.size()) {
        openUnitDetailScreen(uiMatUnits[idx].unitId, uiMatUnits[idx].label, SCR_MATERIAL_UNITS);
      }
    }, LV_EVENT_CLICKED, (void *)(uintptr_t)i);
  }
}

// ============================================================
// SCREEN 4c: SPULEN-DETAILANSICHT & WERKSTATT-AKTIONEN
// ============================================================
static lv_obj_t *weightModeConsumeBtn = nullptr;
static lv_obj_t *weightModeConsumeLbl = nullptr;
static lv_obj_t *weightModeSetBtn = nullptr;
static lv_obj_t *weightModeSetLbl = nullptr;
static lv_obj_t *weightPreviewLbl = nullptr;
static lv_obj_t *weightSaveBtn = nullptr;
static lv_obj_t *weightSaveBtnLbl = nullptr;
static int weightModalMode = 0; // 0 = Verbrauch, 1 = Neues Rollengewicht

static void closeUnitModal() {
  if (unitModalOverlay) {
    lv_obj_del(unitModalOverlay);
    unitModalOverlay = nullptr;
    unitWeightTa = nullptr;
    unitWeightKb = nullptr;
    weightModeConsumeBtn = nullptr;
    weightModeConsumeLbl = nullptr;
    weightModeSetBtn = nullptr;
    weightModeSetLbl = nullptr;
    weightPreviewLbl = nullptr;
    weightSaveBtn = nullptr;
    weightSaveBtnLbl = nullptr;
    dryingModalDurLbl = nullptr;
    dryingModalTempLbl = nullptr;
    dryingModalStartBtnLbl = nullptr;
  }
}

static void sendUnitActionJson(int unitId, const String &jsonBody, const char *busyMsg) {
  closeUnitModal();
  if (lblUnitActionFeedback) {
    lv_label_set_text(lblUnitActionFeedback, busyMsg);
    lv_obj_set_style_text_color(lblUnitActionFeedback, COL_MUTED, 0);
  }
  enqueueNetJob(NET_JOB_UNIT_ACTION, false, jsonBody, unitId);
}

static bool parseWeightModalInput(float &outVal) {
  if (!unitWeightTa) return false;
  String raw = String(lv_textarea_get_text(unitWeightTa));
  raw.trim();
  if (raw.length() == 0) return false;
  raw.replace(",", ".");
  // Nur gültige Zahl mit max. einem Dezimalpunkt akzeptieren
  bool hasDigit = false;
  int dots = 0;
  for (size_t i = 0; i < raw.length(); i++) {
    char ch = raw[i];
    if (ch >= '0' && ch <= '9') {
      hasDigit = true;
    } else if (ch == '.') {
      dots++;
      if (dots > 1) return false;
    } else if (ch == '-' && i == 0) {
      // negatives Vorzeichen zum Validieren zulassen
    } else {
      return false;
    }
  }
  if (!hasDigit) return false;
  outVal = raw.toFloat();
  return true;
}

static String fmtWeightNum(float v) {
  float r = roundf(v * 10.0f) / 10.0f;
  if (fabsf(r - roundf(r)) < 0.05f) {
    return String((int)roundf(r));
  }
  String s = String(r, 1);
  s.replace(".", ",");
  return s;
}

static void refreshWeightModalUi() {
  String unitLbl = uiUnitDetail.unitLabel.length() > 0 ? uiUnitDetail.unitLabel : "g";
  float curRem = uiUnitDetail.remainingAmount > 0.0f ? uiUnitDetail.remainingAmount : 0.0f;

  // Toggle-Buttons einfärben
  if (weightModeConsumeBtn && weightModeConsumeLbl) {
    bool act = (weightModalMode == 0);
    lv_obj_set_style_bg_color(weightModeConsumeBtn, act ? COL_BLUE : COL_CARD_DARK, 0);
    lv_obj_set_style_border_color(weightModeConsumeBtn, act ? COL_BLUE : COL_BORDER, 0);
    lv_obj_set_style_text_color(weightModeConsumeLbl, act ? COL_WHITE : COL_MUTED, 0);
  }
  if (weightModeSetBtn && weightModeSetLbl) {
    bool act = (weightModalMode == 1);
    lv_obj_set_style_bg_color(weightModeSetBtn, act ? COL_BLUE : COL_CARD_DARK, 0);
    lv_obj_set_style_border_color(weightModeSetBtn, act ? COL_BLUE : COL_BORDER, 0);
    lv_obj_set_style_text_color(weightModeSetLbl, act ? COL_WHITE : COL_MUTED, 0);
  }

  if (unitWeightTa) {
    String ph = (weightModalMode == 0)
      ? ("Verbrauchte Menge in " + unitLbl + " eingeben...")
      : ("Neues Gewicht in " + unitLbl + " eingeben...");
    lv_textarea_set_placeholder_text(unitWeightTa, ph.c_str());
  }

  if (weightSaveBtnLbl) {
    lv_label_set_text(
      weightSaveBtnLbl,
      weightModalMode == 0 ? (LV_SYMBOL_OK "  Verbrauch buchen") : (LV_SYMBOL_OK "  Gewicht speichern")
    );
  }

  float val = 0.0f;
  bool hasVal = parseWeightModalInput(val);
  bool isValid = false;
  String previewTxt;
  lv_color_t previewCol = COL_MUTED;

  if (!hasVal) {
    previewTxt = "Aktuell: " + fmtWeightNum(curRem) + " " + unitLbl +
      (weightModalMode == 0 ? "  -  Bitte Verbrauchsmenge eingeben" : "  -  Bitte neues Restgewicht eingeben");
    previewCol = COL_MUTED;
    isValid = false;
  } else if (weightModalMode == 0) {
    if (val <= 0.0f) {
      previewTxt = LV_SYMBOL_WARNING "  Verbrauch muss größer als 0 " + unitLbl + " sein.";
      previewCol = COL_RED;
      isValid = false;
    } else if (val > curRem + 0.05f) {
      previewTxt = LV_SYMBOL_WARNING "  Verbrauch (" + fmtWeightNum(val) + " " + unitLbl +
        ") übersteigt Restgewicht (" + fmtWeightNum(curRem) + " " + unitLbl + ")!";
      previewCol = COL_RED;
      isValid = false;
    } else {
      float nextRem = curRem - val;
      if (nextRem < 0.0f) nextRem = 0.0f;
      previewTxt = "Aktuell: " + fmtWeightNum(curRem) + " " + unitLbl +
        "  -  " + fmtWeightNum(val) + " " + unitLbl +
        "  ->  Neues Restgewicht: " + fmtWeightNum(nextRem) + " " + unitLbl;
      previewCol = COL_GREEN;
      isValid = true;
    }
  } else {
    if (val < 0.0f) {
      previewTxt = LV_SYMBOL_WARNING "  Restgewicht darf nicht negativ sein.";
      previewCol = COL_RED;
      isValid = false;
    } else {
      float delta = curRem - val;
      if (delta >= 0.0f) {
        previewTxt = "Aktuell: " + fmtWeightNum(curRem) + " " + unitLbl +
          "  ->  Neu: " + fmtWeightNum(val) + " " + unitLbl +
          "  (Berechneter Verbrauch: " + fmtWeightNum(delta) + " " + unitLbl + ")";
        previewCol = COL_GREEN;
      } else {
        previewTxt = "Aktuell: " + fmtWeightNum(curRem) + " " + unitLbl +
          "  ->  Neu: " + fmtWeightNum(val) + " " + unitLbl +
          "  (Korrektur: +" + fmtWeightNum(-delta) + " " + unitLbl + ")";
        previewCol = COL_AMBER;
      }
      isValid = true;
    }
  }

  if (weightPreviewLbl) {
    lv_label_set_text(weightPreviewLbl, previewTxt.c_str());
    lv_obj_set_style_text_color(weightPreviewLbl, previewCol, 0);
  }
  if (weightSaveBtn) {
    if (isValid) {
      lv_obj_clear_state(weightSaveBtn, LV_STATE_DISABLED);
      lv_obj_set_style_bg_color(weightSaveBtn, COL_GREEN, 0);
      lv_obj_set_style_bg_opa(weightSaveBtn, LV_OPA_COVER, 0);
    } else {
      lv_obj_add_state(weightSaveBtn, LV_STATE_DISABLED);
      lv_obj_set_style_bg_color(weightSaveBtn, COL_BORDER, 0);
      lv_obj_set_style_bg_opa(weightSaveBtn, LV_OPA_70, 0);
    }
  }
}

static void submitWeightActionModal() {
  float val = 0.0f;
  if (!parseWeightModalInput(val)) return;
  float curRem = uiUnitDetail.remainingAmount > 0.0f ? uiUnitDetail.remainingAmount : 0.0f;

  if (weightModalMode == 0) {
    if (val <= 0.0f || val > curRem + 0.05f) return;
    String body = "{\"action\":\"consume\",\"delta_amount\":" + String(val, 1) + "}";
    sendUnitActionJson(uiUnitDetail.unitId, body, "Verbuche Verbrauch...");
  } else {
    if (val < 0.0f) return;
    String body = "{\"action\":\"set_weight\",\"remaining_amount\":" + String(val, 1) + "}";
    sendUnitActionJson(uiUnitDetail.unitId, body, "Speichere Restgewicht...");
  }
}

static void openWeightActionModal() {
  closeUnitModal();
  weightModalMode = 0; // Standard: Verbrauch

  unitModalOverlay = lv_obj_create(scrUnitDetail);
  lv_obj_set_size(unitModalOverlay, SCREEN_W, SCREEN_H);
  lv_obj_set_pos(unitModalOverlay, 0, 0);
  lv_obj_set_style_bg_color(unitModalOverlay, COL_BG, 0);
  lv_obj_set_style_bg_opa(unitModalOverlay, LV_OPA_COVER, 0);
  lv_obj_set_style_border_width(unitModalOverlay, 0, 0);
  lv_obj_set_style_radius(unitModalOverlay, 0, 0);
  lv_obj_set_style_pad_all(unitModalOverlay, 0, 0);
  lv_obj_clear_flag(unitModalOverlay, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *top = lv_obj_create(unitModalOverlay);
  lv_obj_set_size(top, SCREEN_W, 250);
  lv_obj_set_pos(top, 0, 0);
  lv_obj_set_style_bg_color(top, COL_CARD, 0);
  lv_obj_set_style_border_color(top, COL_BORDER, 0);
  lv_obj_set_style_border_width(top, 1, 0);
  lv_obj_set_style_border_side(top, LV_BORDER_SIDE_BOTTOM, 0);
  lv_obj_set_style_radius(top, 0, 0);
  lv_obj_set_style_pad_all(top, 16, 0);
  lv_obj_clear_flag(top, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *lHead = lv_label_create(top);
  String unitLbl = uiUnitDetail.unitLabel.length() > 0 ? uiUnitDetail.unitLabel : "g";
  String h = "Material buchen (" + unitLbl + ")";
  lv_label_set_text(lHead, h.c_str());
  lv_obj_set_style_text_font(lHead, &fb_font_de_20, 0);
  lv_obj_set_style_text_color(lHead, COL_TEXT, 0);
  lv_obj_set_pos(lHead, 0, 2);

  lv_obj_t *btnCan = lv_btn_create(top);
  lv_obj_set_size(btnCan, 140, 36);
  lv_obj_align(btnCan, LV_ALIGN_TOP_RIGHT, 0, -2);
  lv_obj_set_style_bg_color(btnCan, COL_BORDER, 0);
  lv_obj_set_style_radius(btnCan, 10, 0);
  lv_obj_t *lCan = lv_label_create(btnCan);
  lv_label_set_text(lCan, "Abbrechen");
  lv_obj_set_style_text_color(lCan, COL_TEXT, 0);
  lv_obj_center(lCan);
  lv_obj_add_event_cb(btnCan, [](lv_event_t *) { closeUnitModal(); }, LV_EVENT_CLICKED, nullptr);

  // 2-Wege-Umschalter (Segmented Control): Verbrauch vs. Neues Rollengewicht
  weightModeConsumeBtn = lv_btn_create(top);
  lv_obj_set_size(weightModeConsumeBtn, 376, 46);
  lv_obj_set_pos(weightModeConsumeBtn, 0, 44);
  lv_obj_set_style_radius(weightModeConsumeBtn, 10, 0);
  lv_obj_set_style_border_width(weightModeConsumeBtn, 2, 0);
  weightModeConsumeLbl = lv_label_create(weightModeConsumeBtn);
  lv_label_set_text(weightModeConsumeLbl, "Verbrauch");
  lv_obj_set_style_text_font(weightModeConsumeLbl, &fb_font_de_16, 0);
  lv_obj_center(weightModeConsumeLbl);
  lv_obj_add_event_cb(weightModeConsumeBtn, [](lv_event_t *) {
    if (weightModalMode != 0) {
      weightModalMode = 0;
      if (unitWeightTa) lv_textarea_set_text(unitWeightTa, "");
      refreshWeightModalUi();
    }
  }, LV_EVENT_CLICKED, nullptr);

  weightModeSetBtn = lv_btn_create(top);
  lv_obj_set_size(weightModeSetBtn, 376, 46);
  lv_obj_set_pos(weightModeSetBtn, 392, 44);
  lv_obj_set_style_radius(weightModeSetBtn, 10, 0);
  lv_obj_set_style_border_width(weightModeSetBtn, 2, 0);
  weightModeSetLbl = lv_label_create(weightModeSetBtn);
  lv_label_set_text(weightModeSetLbl, "Neues Rollengewicht");
  lv_obj_set_style_text_font(weightModeSetLbl, &fb_font_de_16, 0);
  lv_obj_center(weightModeSetLbl);
  lv_obj_add_event_cb(weightModeSetBtn, [](lv_event_t *) {
    if (weightModalMode != 1) {
      weightModalMode = 1;
      if (unitWeightTa) lv_textarea_set_text(unitWeightTa, "");
      refreshWeightModalUi();
    }
  }, LV_EVENT_CLICKED, nullptr);

  // Großes freies Eingabefeld (auto-fokussiert) + Buchen/Speichern-Button
  unitWeightTa = lv_textarea_create(top);
  lv_obj_set_size(unitWeightTa, 516, 54);
  lv_obj_set_pos(unitWeightTa, 0, 104);
  lv_textarea_set_one_line(unitWeightTa, true);
  lv_textarea_set_accepted_chars(unitWeightTa, "0123456789.,");
  lv_textarea_set_max_length(unitWeightTa, 10);
  lv_textarea_set_text(unitWeightTa, "");
  lv_obj_set_style_text_font(unitWeightTa, &fb_font_de_20, 0);
  lv_obj_set_style_bg_color(unitWeightTa, COL_CARD_DARK, 0);
  lv_obj_set_style_border_color(unitWeightTa, COL_BLUE, 0);
  lv_obj_set_style_border_width(unitWeightTa, 2, 0);
  lv_obj_set_style_text_color(unitWeightTa, COL_TEXT, 0);
  lv_obj_set_style_radius(unitWeightTa, 10, 0);
  lv_obj_add_event_cb(unitWeightTa, [](lv_event_t *) {
    refreshWeightModalUi();
  }, LV_EVENT_VALUE_CHANGED, nullptr);

  weightSaveBtn = lv_btn_create(top);
  lv_obj_set_size(weightSaveBtn, 236, 54);
  lv_obj_align(weightSaveBtn, LV_ALIGN_TOP_RIGHT, 0, 104);
  lv_obj_set_style_bg_color(weightSaveBtn, COL_GREEN, 0);
  lv_obj_set_style_radius(weightSaveBtn, 10, 0);
  weightSaveBtnLbl = lv_label_create(weightSaveBtn);
  lv_label_set_text(weightSaveBtnLbl, LV_SYMBOL_OK "  Verbrauch buchen");
  lv_obj_set_style_text_font(weightSaveBtnLbl, &fb_font_de_16, 0);
  lv_obj_set_style_text_color(weightSaveBtnLbl, COL_WHITE, 0);
  lv_obj_center(weightSaveBtnLbl);
  lv_obj_add_event_cb(weightSaveBtn, [](lv_event_t *) {
    submitWeightActionModal();
  }, LV_EVENT_CLICKED, nullptr);

  // Live-Vorschau & Plausibilitätsprüfung direkt unter dem Eingabefeld
  weightPreviewLbl = lv_label_create(top);
  lv_label_set_long_mode(weightPreviewLbl, LV_LABEL_LONG_WRAP);
  lv_obj_set_width(weightPreviewLbl, 768);
  lv_obj_set_pos(weightPreviewLbl, 2, 170);
  lv_obj_set_style_text_font(weightPreviewLbl, &fb_font_de_16, 0);

  // Touch-Zifferntastatur direkt verknüpft (automatisch fokussiert)
  unitWeightKb = lv_keyboard_create(unitModalOverlay);
  lv_keyboard_set_mode(unitWeightKb, LV_KEYBOARD_MODE_NUMBER);
  lv_keyboard_set_textarea(unitWeightKb, unitWeightTa);
  lv_obj_add_state(unitWeightTa, LV_STATE_FOCUSED);
  lv_obj_set_size(unitWeightKb, SCREEN_W, 230);
  lv_obj_align(unitWeightKb, LV_ALIGN_BOTTOM_MID, 0, 0);
  lv_obj_add_event_cb(unitWeightKb, [](lv_event_t *e) {
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_READY) {
      submitWeightActionModal();
    } else if (code == LV_EVENT_CANCEL) {
      closeUnitModal();
    }
  }, LV_EVENT_ALL, nullptr);

  refreshWeightModalUi();
}

static void openStatusActionModal() {
  closeUnitModal();
  unitModalOverlay = lv_obj_create(scrUnitDetail);
  lv_obj_set_size(unitModalOverlay, SCREEN_W, SCREEN_H);
  lv_obj_set_pos(unitModalOverlay, 0, 0);
  lv_obj_set_style_bg_color(unitModalOverlay, lv_color_hex(0x020617), 0);
  lv_obj_set_style_bg_opa(unitModalOverlay, LV_OPA_80, 0);
  lv_obj_set_style_border_width(unitModalOverlay, 0, 0);
  lv_obj_set_style_radius(unitModalOverlay, 0, 0);
  lv_obj_clear_flag(unitModalOverlay, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *box = createStyledCard(unitModalOverlay, 520, 260);
  lv_obj_center(box);

  lv_obj_t *lH = lv_label_create(box);
  lv_label_set_text(lH, "Spulen-Status wählen");
  lv_obj_set_style_text_font(lH, &fb_font_de_20, 0);
  lv_obj_set_style_text_color(lH, COL_TEXT, 0);
  lv_obj_set_pos(lH, 4, 4);

  auto addStBtn = [&](const char *label, const char *stKey, lv_color_t col, lv_coord_t x) {
    lv_obj_t *b = lv_btn_create(box);
    lv_obj_set_size(b, 152, 68);
    lv_obj_set_pos(b, x, 64);
    lv_obj_set_style_bg_color(b, col, 0);
    lv_obj_set_style_radius(b, 12, 0);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, label);
    lv_obj_set_style_text_color(l, COL_WHITE, 0);
    lv_obj_center(l);
    lv_obj_add_event_cb(b, [](lv_event_t *e) {
      const char *key = (const char *)lv_event_get_user_data(e);
      String body = String("{\"action\":\"set_status\",\"status\":\"") + key + "\"}";
      sendUnitActionJson(uiUnitDetail.unitId, body, "Ändere Status...");
    }, LV_EVENT_CLICKED, (void *)stKey);
  };

  addStBtn("OVP", "sealed", COL_BLUE, 4);
  addStBtn("Angebrochen", "opened", COL_GREEN, 168);
  addStBtn("Trocknet", "drying", COL_AMBER, 332);

  lv_obj_t *btnCan = lv_btn_create(box);
  lv_obj_set_size(btnCan, 160, 44);
  lv_obj_align(btnCan, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
  lv_obj_set_style_bg_color(btnCan, COL_BORDER, 0);
  lv_obj_set_style_radius(btnCan, 10, 0);
  lv_obj_t *lC = lv_label_create(btnCan);
  lv_label_set_text(lC, "Abbrechen");
  lv_obj_set_style_text_color(lC, COL_TEXT, 0);
  lv_obj_center(lC);
  lv_obj_add_event_cb(btnCan, [](lv_event_t *) { closeUnitModal(); }, LV_EVENT_CLICKED, nullptr);
}

static int pendingOverwriteDevId = 0;
static int pendingOverwriteHeadIdx = 0;

static void openLoadDeviceModal();

static void openConfirmOverwriteSlotModal(
    int devId,
    const String &devName,
    int headIdx,
    const String &occupiedDesc) {
  closeUnitModal();
  pendingOverwriteDevId = devId;
  pendingOverwriteHeadIdx = headIdx;

  unitModalOverlay = lv_obj_create(scrUnitDetail);
  lv_obj_set_size(unitModalOverlay, SCREEN_W, SCREEN_H);
  lv_obj_set_pos(unitModalOverlay, 0, 0);
  lv_obj_set_style_bg_color(unitModalOverlay, lv_color_hex(0x020617), 0);
  lv_obj_set_style_bg_opa(unitModalOverlay, LV_OPA_80, 0);
  lv_obj_set_style_border_width(unitModalOverlay, 0, 0);
  lv_obj_set_style_radius(unitModalOverlay, 0, 0);
  lv_obj_clear_flag(unitModalOverlay, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *box = createStyledCard(unitModalOverlay, 580, 270);
  lv_obj_center(box);
  lv_obj_set_style_border_color(box, COL_RED, 0);
  lv_obj_set_style_border_width(box, 2, 0);

  lv_obj_t *lH = lv_label_create(box);
  lv_label_set_text(lH, LV_SYMBOL_WARNING "  Slot bereits belegt - Material ersetzen?");
  lv_obj_set_style_text_font(lH, &fb_font_de_20, 0);
  lv_obj_set_style_text_color(lH, COL_RED, 0);
  lv_obj_set_pos(lH, 4, 4);

  String newMat = uiUnitDetail.materialName.length() > 0 ? uiUnitDetail.materialName : "diesem Material";
  String msg = "In " + devName + " - T" + String(headIdx) + " (Kopf " + String(headIdx + 1) + ") ist aktuell\n";
  msg += occupiedDesc + " geladen.\n\n";
  msg += "Entladen/freigeben und durch " + newMat + " ersetzen?";

  lv_obj_t *lBody = lv_label_create(box);
  lv_label_set_long_mode(lBody, LV_LABEL_LONG_WRAP);
  lv_obj_set_width(lBody, 536);
  lv_label_set_text(lBody, msg.c_str());
  lv_obj_set_style_text_font(lBody, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lBody, COL_TEXT, 0);
  lv_obj_set_style_text_line_space(lBody, 4, 0);
  lv_obj_set_pos(lBody, 4, 48);

  lv_obj_t *btnCancel = lv_btn_create(box);
  lv_obj_set_size(btnCancel, 220, 48);
  lv_obj_align(btnCancel, LV_ALIGN_BOTTOM_LEFT, 4, -4);
  lv_obj_set_style_bg_color(btnCancel, COL_BORDER, 0);
  lv_obj_set_style_radius(btnCancel, 10, 0);
  lv_obj_t *lCan = lv_label_create(btnCancel);
  lv_label_set_text(lCan, "Abbrechen");
  lv_obj_set_style_text_font(lCan, &fb_font_de_16, 0);
  lv_obj_set_style_text_color(lCan, COL_TEXT, 0);
  lv_obj_center(lCan);
  lv_obj_add_event_cb(btnCancel, [](lv_event_t *) { openLoadDeviceModal(); }, LV_EVENT_CLICKED, nullptr);

  lv_obj_t *btnOk = lv_btn_create(box);
  lv_obj_set_size(btnOk, 290, 48);
  lv_obj_align(btnOk, LV_ALIGN_BOTTOM_RIGHT, -4, -4);
  lv_obj_set_style_bg_color(btnOk, COL_RED, 0);
  lv_obj_set_style_radius(btnOk, 10, 0);
  lv_obj_t *lOk = lv_label_create(btnOk);
  lv_label_set_text(lOk, LV_SYMBOL_OK "  Ersetzen & zuweisen");
  lv_obj_set_style_text_font(lOk, &fb_font_de_16, 0);
  lv_obj_set_style_text_color(lOk, COL_WHITE, 0);
  lv_obj_center(lOk);
  lv_obj_add_event_cb(btnOk, [](lv_event_t *) {
    String body = "{\"action\":\"load_device\",\"device_id\":" + String(pendingOverwriteDevId) +
                  ",\"head_index\":" + String(pendingOverwriteHeadIdx) + "}";
    sendUnitActionJson(uiUnitDetail.unitId, body, "Ersetze Material im Slot...");
  }, LV_EVENT_CLICKED, nullptr);
}

static void openLoadDeviceModal() {
  closeUnitModal();
  std::vector<TerminalDeviceSummary> devs;
  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
    devs = netState.devices;
    xSemaphoreGive(netState.mtx);
  }

  unitModalOverlay = lv_obj_create(scrUnitDetail);
  lv_obj_set_size(unitModalOverlay, SCREEN_W, SCREEN_H);
  lv_obj_set_pos(unitModalOverlay, 0, 0);
  lv_obj_set_style_bg_color(unitModalOverlay, lv_color_hex(0x020617), 0);
  lv_obj_set_style_bg_opa(unitModalOverlay, LV_OPA_80, 0);
  lv_obj_set_style_border_width(unitModalOverlay, 0, 0);
  lv_obj_set_style_radius(unitModalOverlay, 0, 0);
  lv_obj_clear_flag(unitModalOverlay, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *box = createStyledCard(unitModalOverlay, 640, 420);
  lv_obj_center(box);

  lv_obj_t *lH = lv_label_create(box);
  lv_label_set_text(lH, "Spule in Gerät / Kopf laden");
  lv_obj_set_style_text_font(lH, &fb_font_de_20, 0);
  lv_obj_set_style_text_color(lH, COL_TEXT, 0);
  lv_obj_align(lH, LV_ALIGN_TOP_LEFT, 4, 0);

  lv_obj_t *lLeg = lv_label_create(box);
  lv_label_set_text(lLeg, "Grün = Frei   |   Rot = Belegt (Voll)");
  lv_obj_set_style_text_font(lLeg, &fb_font_de_12, 0);
  lv_obj_set_style_text_color(lLeg, COL_MUTED, 0);
  lv_obj_align(lLeg, LV_ALIGN_TOP_LEFT, 4, 28);

  lv_obj_t *btnClose = lv_btn_create(box);
  lv_obj_set_size(btnClose, 120, 36);
  lv_obj_align(btnClose, LV_ALIGN_TOP_RIGHT, 0, -2);
  lv_obj_set_style_bg_color(btnClose, COL_BORDER, 0);
  lv_obj_set_style_radius(btnClose, 8, 0);
  lv_obj_t *lCl = lv_label_create(btnClose);
  lv_label_set_text(lCl, "Schließen");
  lv_obj_set_style_text_color(lCl, COL_TEXT, 0);
  lv_obj_center(lCl);
  lv_obj_add_event_cb(btnClose, [](lv_event_t *) { closeUnitModal(); }, LV_EVENT_CLICKED, nullptr);

  lv_obj_t *cont = lv_obj_create(box);
  lv_obj_set_size(cont, 608, 326);
  lv_obj_align(cont, LV_ALIGN_TOP_MID, 0, 50);
  lv_obj_set_style_bg_opa(cont, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(cont, 0, 0);
  lv_obj_set_style_pad_all(cont, 4, 0);
  lv_obj_set_style_pad_row(cont, 8, 0);
  lv_obj_set_flex_flow(cont, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_scroll_dir(cont, LV_DIR_VER);

  if (uiUnitDetail.assignedDeviceId > 0) {
    lv_obj_t *bUn = lv_btn_create(cont);
    lv_obj_set_size(bUn, 588, 46);
    lv_obj_set_style_bg_color(bUn, COL_AMBER, 0);
    lv_obj_set_style_radius(bUn, 10, 0);
    lv_obj_t *lU = lv_label_create(bUn);
    String uTxt = LV_SYMBOL_EJECT "  Aus " + uiUnitDetail.assignedDeviceName + " entladen";
    lv_label_set_text(lU, uTxt.c_str());
    lv_obj_set_style_text_color(lU, COL_WHITE, 0);
    lv_obj_center(lU);
    lv_obj_add_event_cb(bUn, [](lv_event_t *) {
      sendUnitActionJson(uiUnitDetail.unitId, "{\"action\":\"load_device\",\"device_id\":0}", "Entlade Spule...");
    }, LV_EVENT_CLICKED, nullptr);
  }

  if (devs.empty()) {
    lv_obj_t *lNo = lv_label_create(cont);
    lv_label_set_text(lNo, "Bitte einmal kurz die Geräteliste öffnen, um Geräte zu laden.");
    lv_obj_set_style_text_color(lNo, COL_MUTED, 0);
    return;
  }

  for (const auto &d : devs) {
    int heads = d.toolheadsCount < 1 ? 1 : (d.toolheadsCount > 6 ? 6 : d.toolheadsCount);
    lv_obj_t *row = createStyledCard(cont, 588, 74, 12);
    lv_obj_set_style_bg_color(row, COL_CARD_DARK, 0);
    lv_obj_set_style_pad_all(row, 10, 0);

    lv_obj_t *lD = lv_label_create(row);
    String dn = d.name.length() > 22 ? (d.name.substring(0, 19) + "...") : d.name;
    lv_label_set_text(lD, dn.c_str());
    lv_obj_set_style_text_font(lD, &fb_font_de_16, 0);
    lv_obj_set_style_text_color(lD, COL_TEXT, 0);
    lv_obj_align(lD, LV_ALIGN_LEFT_MID, 4, -8);

    int freeCnt = 0;
    for (int h = 0; h < heads; h++) {
      bool isLoaded = false;
      for (const auto &sb : d.slots) {
        if (sb.headIndex == h) { isLoaded = sb.loaded; break; }
      }
      if (!isLoaded) freeCnt++;
    }
    lv_obj_t *lSub = lv_label_create(row);
    String subTxt = String(freeCnt) + "/" + String(heads) + " frei";
    lv_label_set_text(lSub, subTxt.c_str());
    lv_obj_set_style_text_font(lSub, &fb_font_de_12, 0);
    lv_obj_set_style_text_color(lSub, freeCnt > 0 ? COL_GREEN : COL_RED, 0);
    lv_obj_align(lSub, LV_ALIGN_LEFT_MID, 4, 12);

    for (int h = 0; h < heads; h++) {
      bool isLoaded = false;
      bool isOwn = false;
      for (const auto &sb : d.slots) {
        if (sb.headIndex == h) {
          isLoaded = sb.loaded;
          isOwn = sb.loaded && sb.unitId > 0 && sb.unitId == uiUnitDetail.unitId;
          break;
        }
      }
      lv_obj_t *bh = lv_btn_create(row);
      lv_obj_set_size(bh, 60, 44);
      lv_obj_align(bh, LV_ALIGN_RIGHT_MID, -(heads - 1 - h) * 66, 0);
      lv_obj_set_style_bg_color(bh, isOwn ? COL_BLUE : (isLoaded ? COL_RED : COL_GREEN), 0);
      lv_obj_set_style_radius(bh, 8, 0);
      lv_obj_t *lh = lv_label_create(bh);
      String btnLbl = "T" + String(h) + "\n" + (isOwn ? "Aktiv" : (isLoaded ? "Voll" : "Frei"));
      lv_label_set_text(lh, btnLbl.c_str());
      lv_obj_set_style_text_font(lh, &fb_font_de_12, 0);
      lv_obj_set_style_text_align(lh, LV_TEXT_ALIGN_CENTER, 0);
      lv_obj_set_style_text_color(lh, COL_WHITE, 0);
      lv_obj_center(lh);
      uint32_t packed = (((uint32_t)d.id) << 8) | ((uint32_t)h & 0xFF);
      lv_obj_add_event_cb(bh, [](lv_event_t *e) {
        uint32_t pk = (uint32_t)(uintptr_t)lv_event_get_user_data(e);
        int devId = (int)(pk >> 8);
        int hIdx  = (int)(pk & 0xFF);
        bool occupiedByOther = false;
        String devName = "Drucker";
        String occDesc = "ein anderes Material";
        if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(80)) == pdTRUE) {
          for (const auto &devItem : netState.devices) {
            if (devItem.id == devId) {
              devName = devItem.name;
              for (const auto &sb : devItem.slots) {
                if (sb.headIndex == hIdx && sb.loaded && sb.unitId != uiUnitDetail.unitId) {
                  occupiedByOther = true;
                  occDesc = sb.materialName.length() > 0 ? sb.materialName : "Material";
                  if (sb.colorName.length() > 0 && occDesc.indexOf(sb.colorName) < 0) {
                    occDesc += " " + sb.colorName;
                  }
                  if (sb.remainingAmount >= 0.0f) {
                    occDesc += " - " + String((int)roundf(sb.remainingAmount)) + " " + (sb.unitLabel.length() > 0 ? sb.unitLabel : "g");
                  }
                  break;
                }
              }
              break;
            }
          }
          xSemaphoreGive(netState.mtx);
        }
        if (occupiedByOther) {
          openConfirmOverwriteSlotModal(devId, devName, hIdx, occDesc);
          return;
        }
        String body = "{\"action\":\"load_device\",\"device_id\":" + String(devId) + ",\"head_index\":" + String(hIdx) + "}";
        sendUnitActionJson(uiUnitDetail.unitId, body, "Lade Spule in Gerät...");
      }, LV_EVENT_CLICKED, (void *)(uintptr_t)packed);
    }
  }
}

static void refreshDryingModalLabels() {
  if (dryingModalDurLbl) {
    lv_label_set_text(dryingModalDurLbl, formatDurationMinLabel(dryingModalDurMin).c_str());
  }
  if (dryingModalTempLbl) {
    String t = dryingModalTempC > 0 ? (String(dryingModalTempC) + " °C") : "–";
    lv_label_set_text(dryingModalTempLbl, t.c_str());
  }
  if (dryingModalStartBtnLbl) {
    String btnTxt = LV_SYMBOL_CHARGE "  Starten (";
    if (dryingModalTempC > 0) btnTxt += String(dryingModalTempC) + " °C, ";
    btnTxt += formatDurationMinLabel(dryingModalDurMin) + ")";
    lv_label_set_text(dryingModalStartBtnLbl, btnTxt.c_str());
  }
}

static void openDryingActionModal() {
  closeUnitModal();
  unitModalOverlay = lv_obj_create(scrUnitDetail);
  lv_obj_set_size(unitModalOverlay, SCREEN_W, SCREEN_H);
  lv_obj_set_pos(unitModalOverlay, 0, 0);
  lv_obj_set_style_bg_color(unitModalOverlay, lv_color_hex(0x020617), 0);
  lv_obj_set_style_bg_opa(unitModalOverlay, LV_OPA_80, 0);
  lv_obj_set_style_border_width(unitModalOverlay, 0, 0);
  lv_obj_set_style_radius(unitModalOverlay, 0, 0);
  lv_obj_clear_flag(unitModalOverlay, LV_OBJ_FLAG_SCROLLABLE);

  // FALL A: Spule trocknet bereits -> Live-Status & Beenden-Dialog
  if (uiUnitDetail.isDrying) {
    int rem = calcLiveRemainingSec(uiUnitDetail.dryingRemainingSec, uiUnitDetail.dryingFetchedAtMs);
    int pct = calcLiveDryingPct(uiUnitDetail.dryingDurationMin, uiUnitDetail.dryingRemainingSec, uiUnitDetail.dryingFetchedAtMs);
    bool done = (rem <= 0);

    lv_obj_t *box = createStyledCard(unitModalOverlay, 580, 290);
    lv_obj_center(box);

    lv_obj_t *lH = lv_label_create(box);
    lv_label_set_text(lH, done ? (LV_SYMBOL_OK "  Trocknung abgeschlossen!") : (LV_SYMBOL_CHARGE "  Aktive Trocknung"));
    lv_obj_set_style_text_font(lH, &fb_font_de_20, 0);
    lv_obj_set_style_text_color(lH, done ? COL_GREEN : COL_AMBER, 0);
    lv_obj_set_pos(lH, 4, 2);

    String info = uiUnitDetail.materialName + " " + uiUnitDetail.unitNumber + "\n";
    if (uiUnitDetail.dryingTempC > 0) info += "Temperatur: " + String(uiUnitDetail.dryingTempC) + " °C   |   ";
    info += "Dauer: " + formatDurationMinLabel(uiUnitDetail.dryingDurationMin > 0 ? uiUnitDetail.dryingDurationMin : 240);
    if (uiUnitDetail.dryingStartedLabel.length() > 0 && uiUnitDetail.dryingEndsLabel.length() > 0) {
      info += "\nZeitraum: " + uiUnitDetail.dryingStartedLabel + " -> " + uiUnitDetail.dryingEndsLabel;
    }
    lv_obj_t *lInfo = lv_label_create(box);
    lv_label_set_text(lInfo, info.c_str());
    lv_obj_set_style_text_font(lInfo, &fb_font_de_14, 0);
    lv_obj_set_style_text_color(lInfo, COL_MUTED, 0);
    lv_obj_set_style_text_line_space(lInfo, 4, 0);
    lv_obj_set_pos(lInfo, 4, 40);

    lv_obj_t *lRem = lv_label_create(box);
    String rTxt = done ? "FERTIG!" : ("Verbleibend:  " + formatDryingDuration(rem));
    lv_label_set_text(lRem, rTxt.c_str());
    lv_obj_set_style_text_font(lRem, &fb_font_de_20, 0);
    lv_obj_set_style_text_color(lRem, done ? COL_GREEN : COL_AMBER, 0);
    lv_obj_set_pos(lRem, 4, 118);

    lv_obj_t *bar = lv_bar_create(box);
    lv_obj_set_size(bar, 536, 16);
    lv_obj_set_pos(bar, 4, 152);
    lv_bar_set_range(bar, 0, 100);
    lv_bar_set_value(bar, pct, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(bar, COL_CARD_DARK, LV_PART_MAIN);
    lv_obj_set_style_bg_color(bar, done ? COL_GREEN : COL_AMBER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(bar, 8, LV_PART_MAIN);
    lv_obj_set_style_radius(bar, 8, LV_PART_INDICATOR);

    lv_obj_t *bCan = lv_btn_create(box);
    lv_obj_set_size(bCan, 170, 48);
    lv_obj_align(bCan, LV_ALIGN_BOTTOM_LEFT, 4, 0);
    lv_obj_set_style_bg_color(bCan, COL_BORDER, 0);
    lv_obj_set_style_radius(bCan, 10, 0);
    lv_obj_t *lC = lv_label_create(bCan);
    lv_label_set_text(lC, "Schließen");
    lv_obj_set_style_text_color(lC, COL_TEXT, 0);
    lv_obj_center(lC);
    lv_obj_add_event_cb(bCan, [](lv_event_t *) { closeUnitModal(); }, LV_EVENT_CLICKED, nullptr);

    lv_obj_t *bStop = lv_btn_create(box);
    lv_obj_set_size(bStop, 340, 48);
    lv_obj_align(bStop, LV_ALIGN_BOTTOM_RIGHT, -4, 0);
    lv_obj_set_style_bg_color(bStop, COL_GREEN, 0);
    lv_obj_set_style_radius(bStop, 10, 0);
    lv_obj_t *lS = lv_label_create(bStop);
    lv_label_set_text(lS, LV_SYMBOL_OK "  Trocknung beenden & speichern");
    lv_obj_set_style_text_font(lS, &fb_font_de_16, 0);
    lv_obj_set_style_text_color(lS, COL_WHITE, 0);
    lv_obj_center(lS);
    lv_obj_add_event_cb(bStop, [](lv_event_t *) {
      sendUnitActionJson(uiUnitDetail.unitId, "{\"action\":\"stop_drying\"}", "Beende Trocknung...");
    }, LV_EVENT_CLICKED, nullptr);
    return;
  }

  // FALL B: Trocknung starten -> Empfehlungen anzeigen & Dauer/Temp waehlbar
  dryingModalDurMin = (uiUnitDetail.dryTimeHours > 0.0f) ? (int)roundf(uiUnitDetail.dryTimeHours * 60.0f) : 240;
  if (dryingModalDurMin < 30) dryingModalDurMin = 30;
  dryingModalTempC = uiUnitDetail.dryTemp > 0 ? uiUnitDetail.dryTemp : 55;

  lv_obj_t *box = createStyledCard(unitModalOverlay, 660, 404);
  lv_obj_center(box);

  lv_obj_t *lH = lv_label_create(box);
  lv_label_set_text(lH, LV_SYMBOL_CHARGE "  Filament-Trocknung starten");
  lv_obj_set_style_text_font(lH, &fb_font_de_20, 0);
  lv_obj_set_style_text_color(lH, COL_TEXT, 0);
  lv_obj_set_pos(lH, 4, 2);

  // Empfehlungs-Banner (aus Material / Kategorie / Standard)
  lv_obj_t *recBox = lv_obj_create(box);
  lv_obj_set_size(recBox, 616, 66);
  lv_obj_set_pos(recBox, 4, 38);
  lv_obj_set_style_bg_color(recBox, colPillBlueBg(), 0);
  lv_obj_set_style_border_color(recBox, COL_BLUE, 0);
  lv_obj_set_style_border_width(recBox, 1, 0);
  lv_obj_set_style_radius(recBox, 12, 0);
  lv_obj_set_style_pad_all(recBox, 10, 0);
  lv_obj_clear_flag(recBox, LV_OBJ_FLAG_SCROLLABLE);

  String recHead = "Trocknungsempfehlung";
  if (uiUnitDetail.dryRecSource == "material") recHead += " (Material-Daten):";
  else if (uiUnitDetail.dryRecSource == "category") recHead += " (Kategorie):";
  else if (uiUnitDetail.dryRecSource == "preset") recHead += " (Richtwert " + uiUnitDetail.categoryName + "):";
  else recHead += " (Standard-Richtwert):";

  lv_obj_t *lRec1 = lv_label_create(recBox);
  lv_label_set_text(lRec1, recHead.c_str());
  lv_obj_set_style_text_font(lRec1, &fb_font_de_12, 0);
  lv_obj_set_style_text_color(lRec1, COL_MUTED, 0);
  lv_obj_set_pos(lRec1, 2, 0);

  String recVal;
  if (uiUnitDetail.dryTemp > 0 || uiUnitDetail.dryTimeHours > 0.0f) {
    if (uiUnitDetail.dryTemp > 0) recVal += String(uiUnitDetail.dryTemp) + " °C";
    if (uiUnitDetail.dryTimeHours > 0.0f) {
      if (recVal.length() > 0) recVal += "   für   ";
      recVal += formatDurationMinLabel((int)roundf(uiUnitDetail.dryTimeHours * 60.0f));
    }
  } else {
    recVal = "Keine feste Empfehlung hinterlegt (Vorschlag: 55 °C für 4,0 Std.)";
  }
  if (uiUnitDetail.lastDriedLabel.length() > 0) {
    recVal += "   |   Zuletzt: " + uiUnitDetail.lastDriedLabel;
  }
  lv_obj_t *lRec2 = lv_label_create(recBox);
  lv_label_set_text(lRec2, recVal.c_str());
  lv_obj_set_style_text_font(lRec2, &fb_font_de_16, 0);
  lv_obj_set_style_text_color(lRec2, COL_TEXT, 0);
  lv_obj_set_pos(lRec2, 2, 20);

  // Dauer-Auswahl: Schnell-Presets (2h, 4h, 6h, 8h, 12h) + -30m / +30m
  lv_obj_t *lDurT = lv_label_create(box);
  lv_label_set_text(lDurT, "Trocknungsdauer:");
  lv_obj_set_style_text_font(lDurT, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lDurT, COL_MUTED, 0);
  lv_obj_set_pos(lDurT, 4, 118);

  lv_obj_t *bDurM = lv_btn_create(box);
  lv_obj_set_size(bDurM, 74, 42);
  lv_obj_set_pos(bDurM, 4, 142);
  lv_obj_set_style_bg_color(bDurM, COL_BORDER, 0);
  lv_obj_set_style_radius(bDurM, 10, 0);
  lv_obj_t *lDM = lv_label_create(bDurM);
  lv_label_set_text(lDM, "-30m");
  lv_obj_set_style_text_color(lDM, COL_TEXT, 0);
  lv_obj_center(lDM);
  lv_obj_add_event_cb(bDurM, [](lv_event_t *) {
    if (dryingModalDurMin > 30) dryingModalDurMin -= 30;
    refreshDryingModalLabels();
  }, LV_EVENT_CLICKED, nullptr);

  dryingModalDurLbl = lv_label_create(box);
  lv_obj_set_width(dryingModalDurLbl, 114);
  lv_obj_set_style_text_align(dryingModalDurLbl, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_set_style_text_font(dryingModalDurLbl, &fb_font_de_20, 0);
  lv_obj_set_style_text_color(dryingModalDurLbl, COL_AMBER, 0);
  lv_obj_set_pos(dryingModalDurLbl, 84, 150);

  lv_obj_t *bDurP = lv_btn_create(box);
  lv_obj_set_size(bDurP, 74, 42);
  lv_obj_set_pos(bDurP, 204, 142);
  lv_obj_set_style_bg_color(bDurP, COL_BORDER, 0);
  lv_obj_set_style_radius(bDurP, 10, 0);
  lv_obj_t *lDP = lv_label_create(bDurP);
  lv_label_set_text(lDP, "+30m");
  lv_obj_set_style_text_color(lDP, COL_TEXT, 0);
  lv_obj_center(lDP);
  lv_obj_add_event_cb(bDurP, [](lv_event_t *) {
    if (dryingModalDurMin < 48 * 60) dryingModalDurMin += 30;
    refreshDryingModalLabels();
  }, LV_EVENT_CLICKED, nullptr);

  static const int presetHours[] = {2, 4, 6, 8, 12};
  for (int i = 0; i < 5; i++) {
    lv_obj_t *bp = lv_btn_create(box);
    lv_obj_set_size(bp, 60, 42);
    lv_obj_set_pos(bp, 294 + i * 66, 142);
    lv_obj_set_style_bg_color(bp, COL_CARD_DARK, 0);
    lv_obj_set_style_border_color(bp, COL_BORDER, 0);
    lv_obj_set_style_border_width(bp, 1, 0);
    lv_obj_set_style_radius(bp, 10, 0);
    lv_obj_t *lp = lv_label_create(bp);
    lv_label_set_text(lp, (String(presetHours[i]) + "h").c_str());
    lv_obj_set_style_text_font(lp, &fb_font_de_14, 0);
    lv_obj_set_style_text_color(lp, COL_TEXT, 0);
    lv_obj_center(lp);
    lv_obj_add_event_cb(bp, [](lv_event_t *e) {
      int hrs = (int)(intptr_t)lv_event_get_user_data(e);
      dryingModalDurMin = hrs * 60;
      refreshDryingModalLabels();
    }, LV_EVENT_CLICKED, (void *)(intptr_t)presetHours[i]);
  }

  // Temperatur-Auswahl: -5 C / Wert / +5 C + Schnell-Presets (45, 55, 65, 70, 80)
  lv_obj_t *lTmpT = lv_label_create(box);
  lv_label_set_text(lTmpT, "Trocknungstemperatur:");
  lv_obj_set_style_text_font(lTmpT, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lTmpT, COL_MUTED, 0);
  lv_obj_set_pos(lTmpT, 4, 202);

  lv_obj_t *bTmpM = lv_btn_create(box);
  lv_obj_set_size(bTmpM, 74, 42);
  lv_obj_set_pos(bTmpM, 4, 226);
  lv_obj_set_style_bg_color(bTmpM, COL_BORDER, 0);
  lv_obj_set_style_radius(bTmpM, 10, 0);
  lv_obj_t *lTM = lv_label_create(bTmpM);
  lv_label_set_text(lTM, "-5 °C");
  lv_obj_set_style_text_color(lTM, COL_TEXT, 0);
  lv_obj_center(lTM);
  lv_obj_add_event_cb(bTmpM, [](lv_event_t *) {
    if (dryingModalTempC > 30) dryingModalTempC -= 5;
    refreshDryingModalLabels();
  }, LV_EVENT_CLICKED, nullptr);

  dryingModalTempLbl = lv_label_create(box);
  lv_obj_set_width(dryingModalTempLbl, 114);
  lv_obj_set_style_text_align(dryingModalTempLbl, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_set_style_text_font(dryingModalTempLbl, &fb_font_de_20, 0);
  lv_obj_set_style_text_color(dryingModalTempLbl, COL_BLUE, 0);
  lv_obj_set_pos(dryingModalTempLbl, 84, 234);

  lv_obj_t *bTmpP = lv_btn_create(box);
  lv_obj_set_size(bTmpP, 74, 42);
  lv_obj_set_pos(bTmpP, 204, 226);
  lv_obj_set_style_bg_color(bTmpP, COL_BORDER, 0);
  lv_obj_set_style_radius(bTmpP, 10, 0);
  lv_obj_t *lTP = lv_label_create(bTmpP);
  lv_label_set_text(lTP, "+5 °C");
  lv_obj_set_style_text_color(lTP, COL_TEXT, 0);
  lv_obj_center(lTP);
  lv_obj_add_event_cb(bTmpP, [](lv_event_t *) {
    if (dryingModalTempC < 120) dryingModalTempC += 5;
    refreshDryingModalLabels();
  }, LV_EVENT_CLICKED, nullptr);

  static const int presetTemps[] = {45, 55, 65, 70, 80};
  for (int i = 0; i < 5; i++) {
    lv_obj_t *bt = lv_btn_create(box);
    lv_obj_set_size(bt, 60, 42);
    lv_obj_set_pos(bt, 294 + i * 66, 226);
    lv_obj_set_style_bg_color(bt, COL_CARD_DARK, 0);
    lv_obj_set_style_border_color(bt, COL_BORDER, 0);
    lv_obj_set_style_border_width(bt, 1, 0);
    lv_obj_set_style_radius(bt, 10, 0);
    lv_obj_t *lt = lv_label_create(bt);
    lv_label_set_text(lt, (String(presetTemps[i]) + "°").c_str());
    lv_obj_set_style_text_font(lt, &fb_font_de_14, 0);
    lv_obj_set_style_text_color(lt, COL_TEXT, 0);
    lv_obj_center(lt);
    lv_obj_add_event_cb(bt, [](lv_event_t *e) {
      dryingModalTempC = (int)(intptr_t)lv_event_get_user_data(e);
      refreshDryingModalLabels();
    }, LV_EVENT_CLICKED, (void *)(intptr_t)presetTemps[i]);
  }

  // Untere Aktionsleiste
  lv_obj_t *bNo = lv_btn_create(box);
  lv_obj_set_size(bNo, 170, 50);
  lv_obj_align(bNo, LV_ALIGN_BOTTOM_LEFT, 4, 0);
  lv_obj_set_style_bg_color(bNo, COL_BORDER, 0);
  lv_obj_set_style_radius(bNo, 12, 0);
  lv_obj_t *lN = lv_label_create(bNo);
  lv_label_set_text(lN, "Abbrechen");
  lv_obj_set_style_text_color(lN, COL_TEXT, 0);
  lv_obj_center(lN);
  lv_obj_add_event_cb(bNo, [](lv_event_t *) { closeUnitModal(); }, LV_EVENT_CLICKED, nullptr);

  lv_obj_t *bGo = lv_btn_create(box);
  lv_obj_set_size(bGo, 420, 50);
  lv_obj_align(bGo, LV_ALIGN_BOTTOM_RIGHT, -4, 0);
  lv_obj_set_style_bg_color(bGo, COL_AMBER, 0);
  lv_obj_set_style_radius(bGo, 12, 0);
  dryingModalStartBtnLbl = lv_label_create(bGo);
  lv_obj_set_style_text_font(dryingModalStartBtnLbl, &fb_font_de_16, 0);
  lv_obj_set_style_text_color(dryingModalStartBtnLbl, COL_WHITE, 0);
  lv_obj_center(dryingModalStartBtnLbl);
  lv_obj_add_event_cb(bGo, [](lv_event_t *) {
    String body = "{\"action\":\"start_drying\",\"duration_minutes\":" + String(dryingModalDurMin) +
                  ",\"temp_c\":" + String(dryingModalTempC) + "}";
    sendUnitActionJson(uiUnitDetail.unitId, body, "Starte Trocknung...");
  }, LV_EVENT_CLICKED, nullptr);

  refreshDryingModalLabels();
}

static void openMarkEmptyModal() {
  closeUnitModal();
  unitModalOverlay = lv_obj_create(scrUnitDetail);
  lv_obj_set_size(unitModalOverlay, SCREEN_W, SCREEN_H);
  lv_obj_set_pos(unitModalOverlay, 0, 0);
  lv_obj_set_style_bg_color(unitModalOverlay, lv_color_hex(0x020617), 0);
  lv_obj_set_style_bg_opa(unitModalOverlay, LV_OPA_80, 0);
  lv_obj_set_style_border_width(unitModalOverlay, 0, 0);
  lv_obj_set_style_radius(unitModalOverlay, 0, 0);
  lv_obj_clear_flag(unitModalOverlay, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *box = createStyledCard(unitModalOverlay, 540, 230);
  lv_obj_center(box);

  lv_obj_t *lH = lv_label_create(box);
  lv_label_set_text(lH, LV_SYMBOL_WARNING "  Spule als leer markieren?");
  lv_obj_set_style_text_font(lH, &fb_font_de_20, 0);
  lv_obj_set_style_text_color(lH, COL_RED, 0);
  lv_obj_set_pos(lH, 4, 4);

  lv_obj_t *lInfo = lv_label_create(box);
  lv_label_set_text(lInfo, "Restbestand wird auf 0 gebucht, die Spule entfernt\nund ein verknüpfter NFC-Tag automatisch freigegeben.");
  lv_obj_set_style_text_font(lInfo, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lInfo, COL_MUTED, 0);
  lv_obj_set_pos(lInfo, 4, 48);

  lv_obj_t *bNo = lv_btn_create(box);
  lv_obj_set_size(bNo, 160, 48);
  lv_obj_align(bNo, LV_ALIGN_BOTTOM_LEFT, 4, 0);
  lv_obj_set_style_bg_color(bNo, COL_BORDER, 0);
  lv_obj_set_style_radius(bNo, 10, 0);
  lv_obj_t *lN = lv_label_create(bNo);
  lv_label_set_text(lN, "Abbrechen");
  lv_obj_set_style_text_color(lN, COL_TEXT, 0);
  lv_obj_center(lN);
  lv_obj_add_event_cb(bNo, [](lv_event_t *) { closeUnitModal(); }, LV_EVENT_CLICKED, nullptr);

  lv_obj_t *bYes = lv_btn_create(box);
  lv_obj_set_size(bYes, 230, 48);
  lv_obj_align(bYes, LV_ALIGN_BOTTOM_RIGHT, -4, 0);
  lv_obj_set_style_bg_color(bYes, COL_RED, 0);
  lv_obj_set_style_radius(bYes, 10, 0);
  lv_obj_t *lY = lv_label_create(bYes);
  lv_label_set_text(lY, LV_SYMBOL_TRASH "  Ja, als leer buchen");
  lv_obj_set_style_text_color(lY, COL_WHITE, 0);
  lv_obj_center(lY);
  lv_obj_add_event_cb(bYes, [](lv_event_t *) {
    sendUnitActionJson(uiUnitDetail.unitId, "{\"action\":\"mark_empty\"}", "Verbuche Spule als leer...");
  }, LV_EVENT_CLICKED, nullptr);
}

void buildUnitDetailScreen() {
  scrUnitDetail = lv_obj_create(nullptr);
  lv_obj_set_style_bg_color(scrUnitDetail, COL_BG, 0);
  lv_obj_set_style_bg_opa(scrUnitDetail, LV_OPA_COVER, 0);
  lv_obj_clear_flag(scrUnitDetail, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *header = createSubScreenHeader(
    scrUnitDetail,
    "Spule",
    [](lv_event_t *) {
      closeUnitModal();
      if (unitDetailBackTarget == SCR_MATERIAL_UNITS && selectedMaterialId > 0) {
        openMaterialUnitsScreen(selectedMaterialId, "Spulen");
      } else if (unitDetailBackTarget == SCR_HOME) {
        openHomeScreen();
      } else {
        openMaterialsScreen();
      }
    },
    &lblUnitDetailTitle
  );

  lv_obj_t *btnRef = lv_btn_create(header);
  lv_obj_set_size(btnRef, 140, 38);
  lv_obj_align(btnRef, LV_ALIGN_RIGHT_MID, 0, 0);
  lv_obj_set_style_bg_color(btnRef, COL_PURPLE, 0);
  lv_obj_set_style_radius(btnRef, 10, 0);
  lv_obj_t *lRef = lv_label_create(btnRef);
  lv_label_set_text(lRef, LV_SYMBOL_REFRESH "  Neu laden");
  lv_obj_set_style_text_font(lRef, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lRef, COL_WHITE, 0);
  lv_obj_center(lRef);
  lv_obj_add_event_cb(btnRef, [](lv_event_t *) {
    if (selectedUnitId > 0) enqueueNetJob(NET_JOB_FETCH_UNIT_DETAIL, false, "", selectedUnitId);
  }, LV_EVENT_CLICKED, nullptr);

  lblUnitActionFeedback = lv_label_create(header);
  lv_label_set_text(lblUnitActionFeedback, "");
  lv_obj_set_style_text_font(lblUnitActionFeedback, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lblUnitActionFeedback, COL_GREEN, 0);
  lv_obj_align_to(lblUnitActionFeedback, btnRef, LV_ALIGN_OUT_LEFT_MID, -14, 0);

  contUnitDetailBody = lv_obj_create(scrUnitDetail);
  lv_obj_set_size(contUnitDetailBody, SCREEN_W - 24, SCREEN_H - 74);
  lv_obj_align(contUnitDetailBody, LV_ALIGN_TOP_MID, 0, 68);
  lv_obj_set_style_bg_opa(contUnitDetailBody, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(contUnitDetailBody, 0, 0);
  lv_obj_set_style_pad_all(contUnitDetailBody, 6, 0);
  lv_obj_set_style_pad_row(contUnitDetailBody, 12, 0);
  lv_obj_set_flex_flow(contUnitDetailBody, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_scroll_dir(contUnitDetailBody, LV_DIR_VER);
}

void renderUnitDetailUI() {
  if (!contUnitDetailBody) return;
  lv_obj_clean(contUnitDetailBody);
  unitDryingCountdownLbl = nullptr;
  unitDryingBar = nullptr;

  String err;
  TerminalUnitDetail u;
  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
    err = netState.unitDetailError;
    u = netState.unitDetail;
    xSemaphoreGive(netState.mtx);
  }

  if (err.length() > 0) {
    lv_obj_t *box = createStyledCard(contUnitDetailBody, 744, 110);
    lv_obj_t *l = lv_label_create(box);
    lv_label_set_text(l, err.c_str());
    lv_obj_set_style_text_color(l, COL_RED, 0);
    lv_obj_center(l);
    return;
  }

  if (!u.valid) {
    lv_obj_t *box = createStyledCard(contUnitDetailBody, 744, 110);
    lv_obj_t *l = lv_label_create(box);
    lv_label_set_text(l, "Lade Spulendetails...");
    lv_obj_set_style_text_color(l, COL_MUTED, 0);
    lv_obj_center(l);
    return;
  }

  uiUnitDetail = u;
  selectedUnitId = u.unitId;
  if (lblUnitDetailTitle) {
    String t = u.materialName.length() > 28 ? (u.materialName.substring(0, 25) + "...") : u.materialName;
    lv_label_set_text(lblUnitDetailTitle, t.c_str());
  }

  // Haupt-Info-Karte der Spule
  lv_obj_t *card = createStyledCard(contUnitDetailBody, 744, 212);

  lv_obj_t *sw = lv_obj_create(card);
  lv_obj_set_size(sw, 64, 64);
  lv_obj_set_pos(sw, 2, 2);
  lv_obj_set_style_bg_color(sw, parseHexColor(u.colorHex, COL_PURPLE), 0);
  lv_obj_set_style_border_color(sw, COL_BORDER, 0);
  lv_obj_set_style_border_width(sw, 2, 0);
  lv_obj_set_style_radius(sw, 14, 0);
  lv_obj_clear_flag(sw, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_t *lSw = lv_label_create(sw);
  lv_label_set_text(lSw, u.unitNumber.c_str());
  lv_obj_set_style_text_font(lSw, &fb_font_de_20, 0);
  lv_obj_set_style_text_color(lSw, COL_WHITE, 0);
  lv_obj_center(lSw);

  lv_obj_t *lMat = lv_label_create(card);
  lv_label_set_text(lMat, u.materialName.c_str());
  lv_obj_set_style_text_font(lMat, &fb_font_de_20, 0);
  lv_obj_set_style_text_color(lMat, COL_TEXT, 0);
  lv_obj_set_pos(lMat, 82, 2);

  String meta;
  if (u.brand.length() > 0) meta += u.brand;
  if (u.categoryName.length() > 0) { if (meta.length() > 0) meta += "  |  "; meta += u.categoryName; }
  if (u.colorName.length() > 0) { if (meta.length() > 0) meta += "  |  "; meta += u.colorName; }
  lv_obj_t *lMeta = lv_label_create(card);
  lv_label_set_text(lMeta, meta.c_str());
  lv_obj_set_style_text_font(lMeta, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lMeta, COL_MUTED, 0);
  lv_obj_set_pos(lMeta, 82, 30);

  // Status- & NFC-Pills rechts oben
  lv_color_t stCol = (u.status == "drying") ? COL_AMBER : ((u.status == "opened") ? COL_GREEN : COL_BLUE);
  lv_obj_t *stPill = lv_obj_create(card);
  lv_obj_set_size(stPill, LV_SIZE_CONTENT, 30);
  lv_obj_align(stPill, LV_ALIGN_TOP_RIGHT, 0, 2);
  lv_obj_set_style_bg_color(stPill, stCol, 0);
  lv_obj_set_style_bg_opa(stPill, LV_OPA_20, 0);
  lv_obj_set_style_border_color(stPill, stCol, 0);
  lv_obj_set_style_border_width(stPill, 1, 0);
  lv_obj_set_style_radius(stPill, 15, 0);
  lv_obj_set_style_pad_hor(stPill, 12, 0);
  lv_obj_set_style_pad_ver(stPill, 4, 0);
  lv_obj_clear_flag(stPill, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_t *lSt = lv_label_create(stPill);
  lv_label_set_text(lSt, u.statusLabel.c_str());
  lv_obj_set_style_text_font(lSt, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lSt, stCol, 0);
  lv_obj_center(lSt);

  // Fuellstandsbalken + Restgewicht
  lv_color_t barCol = (u.remainingPercent < 20) ? COL_RED : ((u.remainingPercent < 50) ? COL_AMBER : COL_GREEN);
  lv_obj_t *pBar = lv_bar_create(card);
  lv_obj_set_size(pBar, 480, 18);
  lv_obj_set_pos(pBar, 2, 86);
  lv_bar_set_range(pBar, 0, 100);
  lv_bar_set_value(pBar, u.remainingPercent, LV_ANIM_OFF);
  lv_obj_set_style_bg_color(pBar, COL_CARD_DARK, LV_PART_MAIN);
  lv_obj_set_style_bg_color(pBar, barCol, LV_PART_INDICATOR);
  lv_obj_set_style_radius(pBar, 9, LV_PART_MAIN);
  lv_obj_set_style_radius(pBar, 9, LV_PART_INDICATOR);

  String remTxt = String((int)roundf(u.remainingAmount)) + " / " + String((int)roundf(u.initialAmount)) + " " + u.unitLabel + " (" + String(u.remainingPercent) + "%)";
  lv_obj_t *lRem = lv_label_create(card);
  lv_label_set_text(lRem, remTxt.c_str());
  lv_obj_set_style_text_font(lRem, &fb_font_de_16, 0);
  lv_obj_set_style_text_color(lRem, barCol, 0);
  lv_obj_set_pos(lRem, 496, 84);

  // Detail-Zeile 1: Lagerort, Drucker & NFC
  String d1 = u.hasNfc ? ("NFC: " + u.nfcCode) : "NFC: nicht verknüpft";
  if (u.assignedDeviceName.length() > 0) {
    d1 += "   |   Geladen in: " + u.assignedDeviceName;
    if (u.assignedHeadCode.length() > 0) d1 += " (" + u.assignedHeadCode + ")";
  } else if (u.storageLocation.length() > 0) {
    d1 += "   |   Lagerort: " + u.storageLocation;
  }
  lv_obj_t *lD1 = lv_label_create(card);
  lv_label_set_text(lD1, d1.c_str());
  lv_obj_set_style_text_font(lD1, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lD1, COL_TEXT, 0);
  lv_obj_set_pos(lD1, 2, 122);

  // Detail-Zeile 2: Drucktemperaturen & Trocknungsempfehlung
  String d2;
  if (u.nozzleMin > 0 || u.nozzleMax > 0) {
    d2 += "Düse: ";
    if (u.nozzleMin > 0 && u.nozzleMax > 0 && u.nozzleMin != u.nozzleMax) {
      d2 += String(u.nozzleMin) + "-" + String(u.nozzleMax) + " °C";
    } else {
      d2 += String(u.nozzleMax > 0 ? u.nozzleMax : u.nozzleMin) + " °C";
    }
  }
  if (u.bedTemp > 0) {
    if (d2.length() > 0) d2 += "  |  ";
    d2 += "Bett: " + String(u.bedTemp) + " °C";
  }
  if (u.dryTemp > 0 || u.dryTimeHours > 0.0f) {
    if (d2.length() > 0) d2 += "  |  ";
    d2 += "Trocknen: ";
    if (u.dryTemp > 0) d2 += String(u.dryTemp) + " °C";
    if (u.dryTimeHours > 0.0f) {
      if (u.dryTemp > 0) d2 += " / ";
      d2 += formatDurationMinLabel((int)roundf(u.dryTimeHours * 60.0f));
    }
  }
  if (u.lastDriedLabel.length() > 0 && !u.isDrying) {
    if (d2.length() > 0) d2 += "  |  ";
    d2 += "Getrocknet: " + u.lastDriedLabel;
  }
  if (d2.length() == 0) d2 = "Tipp: Halte jederzeit eine andere NFC-Spule an den Leser, um direkt zu wechseln.";
  lv_obj_t *lD2 = lv_label_create(card);
  lv_label_set_text(lD2, d2.c_str());
  lv_label_set_long_mode(lD2, LV_LABEL_LONG_DOT);
  lv_obj_set_width(lD2, 708);
  lv_obj_set_style_text_font(lD2, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lD2, COL_MUTED, 0);
  lv_obj_set_pos(lD2, 2, 152);

  // Live-Trocknungs-Karte, wenn diese Spule gerade trocknet!
  if (u.isDrying) {
    int remSec = calcLiveRemainingSec(u.dryingRemainingSec, u.dryingFetchedAtMs);
    int pct = calcLiveDryingPct(u.dryingDurationMin, u.dryingRemainingSec, u.dryingFetchedAtMs);
    bool done = (remSec <= 0);
    lv_color_t dryCol = done ? COL_GREEN : COL_AMBER;

    lv_obj_t *dryCard = createStyledCard(contUnitDetailBody, 744, 88, 14);
    lv_obj_set_style_border_color(dryCard, dryCol, 0);
    lv_obj_set_style_border_width(dryCard, 2, 0);

    String dryHead = done ? (LV_SYMBOL_OK "  Trocknung abgeschlossen") : (LV_SYMBOL_CHARGE "  Trocknung läuft");
    if (u.dryingTempC > 0) dryHead += "  (" + String(u.dryingTempC) + " °C)";
    lv_obj_t *lDH = lv_label_create(dryCard);
    lv_label_set_text(lDH, dryHead.c_str());
    lv_obj_set_style_text_font(lDH, &fb_font_de_16, 0);
    lv_obj_set_style_text_color(lDH, dryCol, 0);
    lv_obj_set_pos(lDH, 2, 0);

    unitDryingCountdownLbl = lv_label_create(dryCard);
    String cdTxt = done ? "Trocknung FERTIG!" : ("Noch " + formatDryingDuration(remSec));
    lv_label_set_text(unitDryingCountdownLbl, cdTxt.c_str());
    lv_obj_set_style_text_font(unitDryingCountdownLbl, &fb_font_de_20, 0);
    lv_obj_set_style_text_color(unitDryingCountdownLbl, dryCol, 0);
    lv_obj_align(unitDryingCountdownLbl, LV_ALIGN_TOP_RIGHT, -2, -2);

    unitDryingBar = lv_bar_create(dryCard);
    lv_obj_set_size(unitDryingBar, 450, 14);
    lv_obj_set_pos(unitDryingBar, 2, 38);
    lv_bar_set_range(unitDryingBar, 0, 100);
    lv_bar_set_value(unitDryingBar, pct, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(unitDryingBar, COL_CARD_DARK, LV_PART_MAIN);
    lv_obj_set_style_bg_color(unitDryingBar, dryCol, LV_PART_INDICATOR);
    lv_obj_set_style_radius(unitDryingBar, 7, LV_PART_MAIN);
    lv_obj_set_style_radius(unitDryingBar, 7, LV_PART_INDICATOR);

    String dryTimes;
    if (u.dryingStartedLabel.length() > 0 && u.dryingEndsLabel.length() > 0) {
      dryTimes = u.dryingStartedLabel + " -> " + u.dryingEndsLabel;
    }
    if (u.dryingDurationMin > 0) {
      if (dryTimes.length() > 0) dryTimes += "  |  ";
      dryTimes += formatDurationMinLabel(u.dryingDurationMin);
    }
    lv_obj_t *lDT = lv_label_create(dryCard);
    lv_label_set_text(lDT, dryTimes.c_str());
    lv_obj_set_style_text_font(lDT, &fb_font_de_14, 0);
    lv_obj_set_style_text_color(lDT, COL_MUTED, 0);
    lv_obj_align(lDT, LV_ALIGN_BOTTOM_RIGHT, -2, -2);
  }

  // Aktions-Buttons (wenn Freigabe materials_write aktiv!)
  if (!u.canWrite) {
    lv_obj_t *roBox = createStyledCard(contUnitDetailBody, 744, 68);
    lv_obj_t *lRo = lv_label_create(roBox);
    lv_label_set_text(lRo, "Nur Lesezugriff (Freigabe 'Material buchen & NFC zuweisen' in ForgeBase aktivieren).");
    lv_obj_set_style_text_font(lRo, &fb_font_de_14, 0);
    lv_obj_set_style_text_color(lRo, COL_MUTED, 0);
    lv_obj_center(lRo);
    return;
  }

  lv_obj_t *actRow = lv_obj_create(contUnitDetailBody);
  lv_obj_set_size(actRow, 744, 150);
  lv_obj_set_style_bg_opa(actRow, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(actRow, 0, 0);
  lv_obj_set_style_pad_all(actRow, 0, 0);
  lv_obj_clear_flag(actRow, LV_OBJ_FLAG_SCROLLABLE);

  auto addActionBtn = [&](lv_coord_t x, lv_coord_t y, lv_coord_t w, lv_coord_t h,
                          const char *txt, lv_color_t bg, lv_event_cb_t cb) {
    lv_obj_t *b = lv_btn_create(actRow);
    lv_obj_set_size(b, w, h);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_style_bg_color(b, bg, 0);
    lv_obj_set_style_radius(b, 14, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_font(l, &fb_font_de_16, 0);
    lv_obj_set_style_text_color(l, COL_WHITE, 0);
    lv_obj_center(l);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, nullptr);
  };

  addActionBtn(0,   0,  364, 66, LV_SYMBOL_EDIT "  Gewicht / Verbrauch", COL_BLUE, [](lv_event_t *) { openWeightActionModal(); });
  addActionBtn(380, 0,  364, 66, LV_SYMBOL_UPLOAD "  In Drucker laden",  COL_GREEN, [](lv_event_t *) { openLoadDeviceModal(); });
  if (u.isDrying) {
    addActionBtn(0,   78, 286, 66, LV_SYMBOL_OK "  Trocknen beenden", COL_GREEN, [](lv_event_t *) { openDryingActionModal(); });
  } else {
    addActionBtn(0,   78, 286, 66, LV_SYMBOL_CHARGE "  Trocknen starten", COL_AMBER, [](lv_event_t *) { openDryingActionModal(); });
  }
  addActionBtn(298, 78, 218, 66, LV_SYMBOL_REFRESH "  Status", COL_SLATE, [](lv_event_t *) { openStatusActionModal(); });
  addActionBtn(528, 78, 216, 66, LV_SYMBOL_TRASH "  Als leer", COL_RED,   [](lv_event_t *) { openMarkEmptyModal(); });
}

// ============================================================
// SCREEN 4d: UNBEKANNTER NFC-TAG -> 1-TAP SPULEN-ZUWEISUNG
// ============================================================
void buildNfcAssignScreen() {
  scrNfcAssign = lv_obj_create(nullptr);
  lv_obj_set_style_bg_color(scrNfcAssign, COL_BG, 0);
  lv_obj_set_style_bg_opa(scrNfcAssign, LV_OPA_COVER, 0);
  lv_obj_clear_flag(scrNfcAssign, LV_OBJ_FLAG_SCROLLABLE);

  createSubScreenHeader(
    scrNfcAssign,
    "Unbekannter NFC-Tag",
    [](lv_event_t *) { openHomeScreen(); },
    &lblNfcAssignTitle
  );

  contNfcAssignBody = lv_obj_create(scrNfcAssign);
  lv_obj_set_size(contNfcAssignBody, SCREEN_W - 24, SCREEN_H - 74);
  lv_obj_align(contNfcAssignBody, LV_ALIGN_TOP_MID, 0, 68);
  lv_obj_set_style_bg_opa(contNfcAssignBody, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(contNfcAssignBody, 0, 0);
  lv_obj_set_style_pad_all(contNfcAssignBody, 6, 0);
  lv_obj_set_style_pad_row(contNfcAssignBody, 10, 0);
  lv_obj_set_flex_flow(contNfcAssignBody, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_scroll_dir(contNfcAssignBody, LV_DIR_VER);
}

void renderNfcAssignUI() {
  if (!contNfcAssignBody) return;
  lv_obj_clean(contNfcAssignBody);

  String uid, err;
  bool canWrite = false;
  std::vector<TerminalFreeUnitRow> freeUnits;
  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
    uid = netState.nfcLookupUid;
    err = netState.nfcLookupError;
    canWrite = netState.nfcLookupCanWrite;
    freeUnits = netState.nfcFreeUnits;
    xSemaphoreGive(netState.mtx);
  }

  pendingAssignNfcUid = uid;
  if (lblNfcAssignTitle) {
    lv_label_set_text(lblNfcAssignTitle, ("Freier NFC-Tag: " + uid).c_str());
  }

  if (err.length() > 0) {
    lv_obj_t *b = createStyledCard(contNfcAssignBody, 744, 100);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, err.c_str());
    lv_obj_set_style_text_color(l, COL_RED, 0);
    lv_obj_center(l);
    return;
  }

  lv_obj_t *headCard = createStyledCard(contNfcAssignBody, 744, 74);
  lv_obj_t *lInfo = lv_label_create(headCard);
  if (!canWrite) {
    lv_label_set_text(lInfo, "Dieser Tag ist noch keiner Spule zugewiesen (Schreibfreigabe im Terminal nicht aktiv).");
    lv_obj_set_style_text_color(lInfo, COL_AMBER, 0);
  } else if (freeUnits.empty()) {
    lv_label_set_text(lInfo, "Dieser Tag ist frei, aber alle vorhandenen Spulen haben bereits einen NFC-Tag.");
    lv_obj_set_style_text_color(lInfo, COL_MUTED, 0);
  } else {
    lv_label_set_text(lInfo, "Tag ist noch frei! Tippe unten eine Spule ohne NFC-Tag an, um sie direkt zu verknüpfen:");
    lv_obj_set_style_text_color(lInfo, COL_TEXT, 0);
  }
  lv_obj_set_style_text_font(lInfo, &fb_font_de_14, 0);
  lv_obj_align(lInfo, LV_ALIGN_LEFT_MID, 4, 0);

  uiFreeUnits = freeUnits;
  for (size_t i = 0; i < uiFreeUnits.size(); i++) {
    const auto &u = uiFreeUnits[i];
    lv_obj_t *card = lv_btn_create(contNfcAssignBody);
    lv_obj_set_size(card, 744, 70);
    lv_obj_set_style_bg_color(card, COL_CARD, 0);
    lv_obj_set_style_bg_color(card, COL_PRESSED, LV_STATE_PRESSED);
    lv_obj_set_style_border_color(card, COL_BORDER, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_radius(card, 14, 0);
    lv_obj_set_style_shadow_width(card, 0, 0);
    lv_obj_set_style_pad_all(card, 10, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *sw = lv_obj_create(card);
    lv_obj_set_size(sw, 38, 38);
    lv_obj_align(sw, LV_ALIGN_LEFT_MID, 2, 0);
    lv_obj_set_style_bg_color(sw, parseHexColor(u.colorHex, COL_PURPLE), 0);
    lv_obj_set_style_border_color(sw, COL_BORDER, 0);
    lv_obj_set_style_border_width(sw, 2, 0);
    lv_obj_set_style_radius(sw, 10, 0);
    lv_obj_clear_flag(sw, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(sw, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *ln = lv_label_create(sw);
    lv_label_set_text(ln, u.unitNumber.c_str());
    lv_obj_set_style_text_font(ln, &fb_font_de_12, 0);
    lv_obj_set_style_text_color(ln, COL_WHITE, 0);
    lv_obj_center(ln);

    lv_obj_t *lM = lv_label_create(card);
    lv_label_set_text(lM, u.materialName.c_str());
    lv_obj_set_style_text_font(lM, &fb_font_de_16, 0);
    lv_obj_set_style_text_color(lM, COL_TEXT, 0);
    lv_obj_set_pos(lM, 54, 2);
    lv_obj_clear_flag(lM, LV_OBJ_FLAG_CLICKABLE);

    String sub = u.brand;
    if (u.categoryName.length() > 0) { if (sub.length() > 0) sub += "  |  "; sub += u.categoryName; }
    sub += "  |  " + String((int)roundf(u.remainingAmount)) + " " + u.unitLabel;
    lv_obj_t *lS = lv_label_create(card);
    lv_label_set_text(lS, sub.c_str());
    lv_obj_set_style_text_font(lS, &fb_font_de_14, 0);
    lv_obj_set_style_text_color(lS, COL_MUTED, 0);
    lv_obj_set_pos(lS, 54, 26);
    lv_obj_clear_flag(lS, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *lTag = lv_label_create(card);
    lv_label_set_text(lTag, LV_SYMBOL_PLUS " Zuweisen");
    lv_obj_set_style_text_font(lTag, &fb_font_de_14, 0);
    lv_obj_set_style_text_color(lTag, COL_GREEN, 0);
    lv_obj_align(lTag, LV_ALIGN_RIGHT_MID, -6, 0);
    lv_obj_clear_flag(lTag, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_add_event_cb(card, [](lv_event_t *e) {
      size_t idx = (size_t)(uintptr_t)lv_event_get_user_data(e);
      if (idx < uiFreeUnits.size() && pendingAssignNfcUid.length() > 0) {
        int uId = uiFreeUnits[idx].unitId;
        selectedUnitId = uId;
        unitDetailBackTarget = SCR_MATERIALS;
        String body = "{\"action\":\"assign_nfc\",\"nfc_code\":\"" + pendingAssignNfcUid + "\"}";
        showNfcToast("Verknüpfe NFC-Tag...", COL_BLUE, 4000);
        enqueueNetJob(NET_JOB_UNIT_ACTION, false, body, uId);
      }
    }, LV_EVENT_CLICKED, (void *)(uintptr_t)i);
  }
}

// ============================================================
// SCREEN 5: NFC-READER DIAGNOSE-SCREEN (PN532 UART2 CHECK)
// ============================================================
void buildNfcScreen() {
  scrNfc = lv_obj_create(nullptr);
  lv_obj_set_style_bg_color(scrNfc, COL_BG, 0);
  lv_obj_set_style_bg_opa(scrNfc, LV_OPA_COVER, 0);
  lv_obj_clear_flag(scrNfc, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *header = createSubScreenHeader(
    scrNfc,
    "NFC-Reader (PN532 / UART2)",
    [](lv_event_t *) { openHomeScreen(); }
  );

  lv_obj_t *btnReinit = lv_btn_create(header);
  lv_obj_set_size(btnReinit, 168, 38);
  lv_obj_align(btnReinit, LV_ALIGN_RIGHT_MID, 0, 0);
  lv_obj_set_style_bg_color(btnReinit, COL_BORDER, 0);
  lv_obj_set_style_radius(btnReinit, 10, 0);
  lv_obj_t *lRe = lv_label_create(btnReinit);
  lv_label_set_text(lRe, LV_SYMBOL_REFRESH "  Reader prüfen");
  lv_obj_set_style_text_font(lRe, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lRe, COL_TEXT, 0);
  lv_obj_center(lRe);
  lv_obj_add_event_cb(btnReinit, [](lv_event_t *) {
    requestNfcReinit();
    updateNfcUI();
  }, LV_EVENT_CLICKED, nullptr);

  lv_obj_t *card = createStyledCard(scrNfc, SCREEN_W - 40, 380);
  lv_obj_align(card, LV_ALIGN_TOP_MID, 0, 80);

  lblNfcReaderInfo = lv_label_create(card);
  lv_label_set_text(lblNfcReaderInfo, "Initialisiere PN532...");
  lv_obj_set_style_text_font(lblNfcReaderInfo, &fb_font_de_16, 0);
  lv_obj_set_style_text_color(lblNfcReaderInfo, COL_MUTED, 0);
  lv_obj_set_pos(lblNfcReaderInfo, 4, 6);

  boxNfcTag = lv_obj_create(card);
  lv_obj_set_size(boxNfcTag, SCREEN_W - 76, 280);
  lv_obj_set_pos(boxNfcTag, 2, 48);
  lv_obj_set_style_bg_color(boxNfcTag, COL_CARD_DARK, 0);
  lv_obj_set_style_border_color(boxNfcTag, COL_BORDER, 0);
  lv_obj_set_style_border_width(boxNfcTag, 1, 0);
  lv_obj_set_style_radius(boxNfcTag, 14, 0);
  lv_obj_set_style_pad_all(boxNfcTag, 20, 0);
  lv_obj_clear_flag(boxNfcTag, LV_OBJ_FLAG_SCROLLABLE);

  lblNfcUid = lv_label_create(boxNfcTag);
  lv_label_set_text(lblNfcUid, "Warte auf NFC-Karte...");
  lv_obj_set_style_text_font(lblNfcUid, &fb_font_de_24, 0);
  lv_obj_set_style_text_color(lblNfcUid, COL_MUTED, 0);
  lv_obj_set_pos(lblNfcUid, 0, 14);

  lblNfcMeta = lv_label_create(boxNfcTag);
  lv_label_set_text(lblNfcMeta, "Unterstützt: NTAG213/215/216, Mifare Classic/Ultralight, Bambu RFID");
  lv_obj_set_style_text_font(lblNfcMeta, &fb_font_de_16, 0);
  lv_obj_set_style_text_color(lblNfcMeta, COL_TEXT, 0);
  lv_obj_set_pos(lblNfcMeta, 0, 82);

  lblNfcExtra = lv_label_create(boxNfcTag);
  lv_label_set_text(lblNfcExtra, "Material-Buchung ueber NFC folgt im nächsten Ausbauschritt.");
  lv_obj_set_style_text_font(lblNfcExtra, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lblNfcExtra, COL_MUTED, 0);
  lv_obj_set_pos(lblNfcExtra, 0, 134);
}

// ============================================================
// WLAN-SCAN-POPUP
// ============================================================
static void closeWifiScanModal() {
  if (wifiScanModal) {
    lv_obj_del(wifiScanModal);
    wifiScanModal = nullptr;
  }
}

static void showWifiScanResultsModal(const std::vector<String> &ssids, const std::vector<String> &labels) {
  closePowerModal();
  closeWifiScanModal();
  uiScannedSsids = ssids;

  wifiScanModal = lv_obj_create(lv_layer_top());
  lv_obj_set_size(wifiScanModal, SCREEN_W, SCREEN_H);
  lv_obj_set_pos(wifiScanModal, 0, 0);
  lv_obj_set_style_bg_color(wifiScanModal, lv_color_hex(0x020617), 0);
  lv_obj_set_style_bg_opa(wifiScanModal, LV_OPA_80, 0);
  lv_obj_set_style_border_width(wifiScanModal, 0, 0);
  lv_obj_set_style_radius(wifiScanModal, 0, 0);
  lv_obj_add_flag(wifiScanModal, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_clear_flag(wifiScanModal, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_move_foreground(wifiScanModal);

  lv_obj_t *box = createStyledCard(wifiScanModal, 580, 390);
  lv_obj_center(box);

  lv_obj_t *lblHead = lv_label_create(box);
  lv_label_set_text(lblHead, LV_SYMBOL_WIFI "  Gefundene 2,4-GHz-WLANs");
  lv_obj_set_style_text_font(lblHead, &fb_font_de_20, 0);
  lv_obj_set_style_text_color(lblHead, COL_TEXT, 0);
  lv_obj_align(lblHead, LV_ALIGN_TOP_LEFT, 4, 0);

  lv_obj_t *btnClose = lv_btn_create(box);
  lv_obj_set_size(btnClose, 120, 36);
  lv_obj_align(btnClose, LV_ALIGN_TOP_RIGHT, 0, -4);
  lv_obj_set_style_bg_color(btnClose, COL_BORDER, 0);
  lv_obj_set_style_radius(btnClose, 8, 0);
  lv_obj_t *lCl = lv_label_create(btnClose);
  lv_label_set_text(lCl, "Schließen");
  lv_obj_center(lCl);
  lv_obj_add_event_cb(btnClose, [](lv_event_t *) { closeWifiScanModal(); }, LV_EVENT_CLICKED, nullptr);

  lv_obj_t *list = lv_list_create(box);
  lv_obj_set_size(list, 540, 270);
  lv_obj_align(list, LV_ALIGN_TOP_MID, 0, 44);
  lv_obj_set_style_bg_color(list, COL_CARD_DARK, 0);
  lv_obj_set_style_border_color(list, COL_BORDER, 0);
  lv_obj_set_style_radius(list, 10, 0);

  if (uiScannedSsids.empty()) {
    lv_list_add_text(list, "Keine sichtbaren 2,4-GHz-Netze gefunden.");
  } else {
    for (size_t i = 0; i < uiScannedSsids.size(); i++) {
      lv_obj_t *btn = lv_list_add_btn(list, LV_SYMBOL_WIFI, labels[i].c_str());
      lv_obj_set_style_bg_color(btn, COL_CARD_DARK, 0);
      lv_obj_set_style_text_color(btn, COL_TEXT, 0);
      lv_obj_add_event_cb(btn, [](lv_event_t *e) {
        size_t idx = (size_t)(uintptr_t)lv_event_get_user_data(e);
        if (idx < uiScannedSsids.size()) {
          if (activeScreen == SCR_WIZARD && wizTaSsid) {
            lv_textarea_set_text(wizTaSsid, uiScannedSsids[idx].c_str());
            if (wizCbHiddenWifi) lv_obj_clear_state(wizCbHiddenWifi, LV_STATE_CHECKED);
          } else if (taSsid) {
            lv_textarea_set_text(taSsid, uiScannedSsids[idx].c_str());
            if (cbHiddenWifi) lv_obj_clear_state(cbHiddenWifi, LV_STATE_CHECKED);
          }
        }
        closePowerModal();
  closeWifiScanModal();
      }, LV_EVENT_CLICKED, (void *)(uintptr_t)i);
    }
  }
}

// ============================================================
// SCREEN 5: EINSTELLUNGEN (3 TABS: WLAN | FORGEBASE | ENERGIE)
// ============================================================
static lv_obj_t *settingsTabview = nullptr;

struct FieldMeta {
  const char *title;
  bool isSecret;
  bool numericOnly;
};

static const FieldMeta META_SSID = {"WLAN-Name (SSID)", false, false};
static const FieldMeta META_PASS = {"WLAN-Passwort", true, false};
static const FieldMeta META_HOST = {"ForgeBase Server IP / Hostname", false, false};
static const FieldMeta META_PORT = {"ForgeBase Backend Port", false, true};
static const FieldMeta META_PAIR = {"6-stelliger Kopplungs-Code (aus ForgeBase)", false, true};

static void field_click_cb(lv_event_t *e) {
  lv_obj_t *ta = lv_event_get_target(e);
  const FieldMeta *meta = (const FieldMeta *)lv_event_get_user_data(e);
  if (meta) openInputEditor(ta, meta->title, meta->isSecret, meta->numericOnly);
}

static lv_obj_t *createEditableField(lv_obj_t *parent, const char *labelTxt, const char *placeholder,
                                     lv_coord_t x, lv_coord_t y, lv_coord_t w, const FieldMeta *meta) {
  lv_obj_t *lbl = lv_label_create(parent);
  lv_label_set_text(lbl, labelTxt);
  lv_obj_set_style_text_font(lbl, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lbl, COL_MUTED, 0);
  lv_obj_set_pos(lbl, x, y);

  lv_obj_t *ta = lv_textarea_create(parent);
  lv_obj_set_size(ta, w, 44);
  lv_obj_set_pos(ta, x, y + 22);
  lv_textarea_set_one_line(ta, true);
  lv_textarea_set_placeholder_text(ta, placeholder);
  lv_textarea_set_password_mode(ta, meta->isSecret);
  lv_textarea_set_cursor_click_pos(ta, false);
  lv_obj_set_style_bg_color(ta, COL_CARD_DARK, 0);
  lv_obj_set_style_border_color(ta, COL_BORDER, 0);
  lv_obj_set_style_text_color(ta, COL_TEXT, 0);
  lv_obj_set_style_radius(ta, 10, 0);
  lv_obj_clear_flag(ta, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_event_cb(ta, field_click_cb, LV_EVENT_CLICKED, (void *)meta);
  return ta;
}

static void applyFormToConfig() {
  if (taSsid) cfg.wifiSsid = String(lv_textarea_get_text(taSsid));
  if (taPass) cfg.wifiPass = String(lv_textarea_get_text(taPass));
  if (cbHiddenWifi) cfg.wifiHidden = lv_obj_has_state(cbHiddenWifi, LV_STATE_CHECKED);
  if (taHost) cfg.fbHost = String(lv_textarea_get_text(taHost));
  if (taPort) {
    int p = String(lv_textarea_get_text(taPort)).toInt();
    cfg.fbPort = (p > 0 && p <= 65535) ? (uint16_t)p : 8090;
  }
  if (ddSleepDelay) {
    static const uint16_t sleepValues[] = {0, 30, 60, 120, 300};
    uint16_t idx = lv_dropdown_get_selected(ddSleepDelay);
    cfg.screenOffSec = (idx < 5) ? sleepValues[idx] : 120;
  }
  if (ddWifiPower) {
    cfg.wifiPowerMode = (uint8_t)lv_dropdown_get_selected(ddWifiPower);
  }
  if (ddAutoRefresh) {
    static const uint16_t refValues[] = {0, 10, 30, 60, 120};
    uint16_t idx = lv_dropdown_get_selected(ddAutoRefresh);
    cfg.autoRefreshSec = (idx < 5) ? refValues[idx] : 30;
  }
  if (ddThemeMode) {
    cfg.lightMode = (lv_dropdown_get_selected(ddThemeMode) == 1);
  }
  if (ddRotation) {
    cfg.rotate180 = (lv_dropdown_get_selected(ddRotation) == 1);
  }
  if (sliderBrightness) {
    int v = (int)lv_slider_get_value(sliderBrightness);
    if (v < 25) v = 25;
    if (v > 100) v = 100;
    cfg.brightnessPct = (uint8_t)v;
  }
  cfg.wifiSsid.trim();
  cfg.fbHost.trim();
}

static void refreshPairInfoLabel() {
  if (!lblPairInfo) return;
  if (cfg.fbToken.length() > 0) {
    String txt = LV_SYMBOL_OK "  Gekoppelt als: ";
    txt += cfg.fbTerminalName.length() > 0 ? cfg.fbTerminalName : "ForgeBase Terminal";
    lv_label_set_text(lblPairInfo, txt.c_str());
    lv_obj_set_style_text_color(lblPairInfo, COL_GREEN, 0);
  } else {
    lv_label_set_text(lblPairInfo, LV_SYMBOL_WARNING "  Noch nicht gekoppelt (Code aus ForgeBase -> Externe Geräte)");
    lv_obj_set_style_text_color(lblPairInfo, COL_AMBER, 0);
  }
}

static void syncConfigToSettingsForm() {
  if (taSsid) lv_textarea_set_text(taSsid, cfg.wifiSsid.c_str());
  if (taPass) lv_textarea_set_text(taPass, cfg.wifiPass.c_str());
  if (cbHiddenWifi) {
    if (cfg.wifiHidden) lv_obj_add_state(cbHiddenWifi, LV_STATE_CHECKED);
    else lv_obj_clear_state(cbHiddenWifi, LV_STATE_CHECKED);
  }
  if (taHost) lv_textarea_set_text(taHost, cfg.fbHost.c_str());
  if (taPort) lv_textarea_set_text(taPort, String(cfg.fbPort).c_str());
  if (taPairCode) lv_textarea_set_text(taPairCode, "");
  refreshPairInfoLabel();

  if (ddSleepDelay) {
    uint16_t idx = 3;
    if (cfg.screenOffSec == 0) idx = 0;
    else if (cfg.screenOffSec <= 30) idx = 1;
    else if (cfg.screenOffSec <= 60) idx = 2;
    else if (cfg.screenOffSec <= 120) idx = 3;
    else idx = 4;
    lv_dropdown_set_selected(ddSleepDelay, idx);
  }
  if (ddWifiPower) {
    lv_dropdown_set_selected(ddWifiPower, cfg.wifiPowerMode == 1 ? 1 : 0);
  }
  if (ddAutoRefresh) {
    uint16_t idx = 2; // 30s
    if (cfg.autoRefreshSec == 0) idx = 0;
    else if (cfg.autoRefreshSec <= 10) idx = 1;
    else if (cfg.autoRefreshSec <= 30) idx = 2;
    else if (cfg.autoRefreshSec <= 60) idx = 3;
    else idx = 4;
    lv_dropdown_set_selected(ddAutoRefresh, idx);
  }
  if (ddThemeMode) {
    lv_dropdown_set_selected(ddThemeMode, cfg.lightMode ? 1 : 0);
  }
  if (ddRotation) {
    lv_dropdown_set_selected(ddRotation, cfg.rotate180 ? 1 : 0);
  }
  if (sliderBrightness) {
    lv_slider_set_value(sliderBrightness, cfg.brightnessPct, LV_ANIM_OFF);
  }
  if (lblBrightnessVal) {
    lv_label_set_text(lblBrightnessVal, (String(cfg.brightnessPct) + " %").c_str());
  }
}

void buildSettingsScreen() {
  scrSettings = lv_obj_create(nullptr);
  lv_obj_set_style_bg_color(scrSettings, COL_BG, 0);
  lv_obj_set_style_bg_opa(scrSettings, LV_OPA_COVER, 0);
  lv_obj_clear_flag(scrSettings, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *header = createSubScreenHeader(
    scrSettings,
    LV_SYMBOL_SETTINGS "  Einstellungen",
    [](lv_event_t *) {
      closeInputEditor(false);
      closePowerModal();
  closeWifiScanModal();
      openHomeScreen();
    }
  );

  lblSettingsStatus = lv_label_create(header);
  lv_label_set_text(lblSettingsStatus, "");
  lv_obj_set_style_text_font(lblSettingsStatus, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lblSettingsStatus, COL_GREEN, 0);
  lv_obj_align(lblSettingsStatus, LV_ALIGN_RIGHT_MID, 0, 0);

  settingsTabview = lv_tabview_create(scrSettings, LV_DIR_TOP, 46);
  lv_obj_set_size(settingsTabview, SCREEN_W - 32, SCREEN_H - 76);
  lv_obj_align(settingsTabview, LV_ALIGN_TOP_MID, 0, 68);
  lv_obj_set_style_bg_color(settingsTabview, COL_CARD, 0);
  lv_obj_set_style_border_color(settingsTabview, COL_BORDER, 0);
  lv_obj_set_style_border_width(settingsTabview, 1, 0);
  lv_obj_set_style_radius(settingsTabview, 14, 0);
  lv_obj_clear_flag(lv_tabview_get_content(settingsTabview), LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *tabWifi   = lv_tabview_add_tab(settingsTabview, LV_SYMBOL_WIFI "  WLAN");
  lv_obj_t *tabServer = lv_tabview_add_tab(settingsTabview, LV_SYMBOL_HOME "  ForgeBase");
  lv_obj_t *tabPower  = lv_tabview_add_tab(settingsTabview, LV_SYMBOL_BATTERY_FULL "  Energie");
  lv_obj_t *tabUpdate = lv_tabview_add_tab(settingsTabview, LV_SYMBOL_DOWNLOAD "  Update");
  lv_obj_clear_flag(tabWifi, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_clear_flag(tabServer, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_clear_flag(tabPower, LV_OBJ_FLAG_SCROLLABLE);

  // --- TAB 1: WLAN ---
  taSsid = createEditableField(tabWifi, "WLAN-Name (SSID - zum Bearbeiten antippen)", "SSID eintippen oder scannen", 10, 4, 460, &META_SSID);

  lv_obj_t *btnScanWifi = lv_btn_create(tabWifi);
  lv_obj_set_size(btnScanWifi, 150, 44);
  lv_obj_set_pos(btnScanWifi, 484, 26);
  lv_obj_set_style_bg_color(btnScanWifi, COL_BORDER, 0);
  lv_obj_set_style_radius(btnScanWifi, 10, 0);
  lv_obj_t *lScan = lv_label_create(btnScanWifi);
  lv_label_set_text(lScan, LV_SYMBOL_REFRESH "  Suchen");
  lv_obj_set_style_text_color(lScan, COL_TEXT, 0);
  lv_obj_center(lScan);
  lv_obj_add_event_cb(btnScanWifi, [](lv_event_t *) {
    if (enqueueNetJob(NET_JOB_WIFI_SCAN, true)) {
      lv_label_set_text(lblSettingsStatus, "Suche 2,4-GHz-WLANs...");
      lv_obj_set_style_text_color(lblSettingsStatus, COL_MUTED, 0);
    }
  }, LV_EVENT_CLICKED, nullptr);

  taPass = createEditableField(tabWifi, "WLAN-Passwort (zum Bearbeiten antippen)", "Passwort eingeben", 10, 82, 460, &META_PASS);

  lv_obj_t *cbShowPass = lv_checkbox_create(tabWifi);
  lv_checkbox_set_text(cbShowPass, "Anzeigen");
  lv_obj_set_pos(cbShowPass, 488, 114);
  lv_obj_add_event_cb(cbShowPass, [](lv_event_t *e) {
    bool checked = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    if (taPass) lv_textarea_set_password_mode(taPass, !checked);
  }, LV_EVENT_VALUE_CHANGED, nullptr);

  cbHiddenWifi = lv_checkbox_create(tabWifi);
  lv_checkbox_set_text(cbHiddenWifi, "Unsichtbares WLAN (Hidden SSID)");
  lv_obj_set_pos(cbHiddenWifi, 10, 162);

  lv_obj_t *btnSaveWifi = lv_btn_create(tabWifi);
  lv_obj_set_size(btnSaveWifi, 260, 48);
  lv_obj_set_pos(btnSaveWifi, 10, 210);
  lv_obj_set_style_bg_color(btnSaveWifi, COL_BLUE, 0);
  lv_obj_set_style_radius(btnSaveWifi, 10, 0);
  lv_obj_t *lSW = lv_label_create(btnSaveWifi);
  lv_label_set_text(lSW, LV_SYMBOL_OK "  Speichern & verbinden");
  lv_obj_center(lSW);
  lv_obj_add_event_cb(btnSaveWifi, [](lv_event_t *) {
    applyFormToConfig();
    saveConfig();
    if (enqueueNetJob(NET_JOB_WIFI_CONNECT, true)) {
      lv_label_set_text(lblSettingsStatus, cfg.wifiHidden ? "Suche unsichtbares WLAN..." : "Verbinde mit WLAN...");
      lv_obj_set_style_text_color(lblSettingsStatus, COL_MUTED, 0);
    }
  }, LV_EVENT_CLICKED, nullptr);

  lv_obj_t *lblWifiNote = lv_label_create(tabWifi);
  lv_label_set_text(lblWifiNote, "Hinweis: ESP32-S3 nutzt 2,4 GHz (Kanäle 1-13)");
  lv_obj_set_style_text_font(lblWifiNote, &fb_font_de_12, 0);
  lv_obj_set_style_text_color(lblWifiNote, COL_MUTED, 0);
  lv_obj_set_pos(lblWifiNote, 286, 226);

  // --- TAB 2: FORGEBASE (SERVER + 6-STELLIGER KOPPLUNGS-CODE) ---
  taHost = createEditableField(tabServer, "ForgeBase Server IP / Hostname", "z. B. 192.168.178.10", 10, 6, 440, &META_HOST);
  taPort = createEditableField(tabServer, "Port", "8090", 470, 6, 160, &META_PORT);

  taPairCode = createEditableField(tabServer, "6-stelliger Kopplungs-Code (ForgeBase -> Externe Geräte)", "z. B. 482917", 10, 84, 300, &META_PAIR);

  lv_obj_t *btnPair = lv_btn_create(tabServer);
  lv_obj_set_size(btnPair, 210, 44);
  lv_obj_set_pos(btnPair, 330, 106);
  lv_obj_set_style_bg_color(btnPair, COL_GREEN, 0);
  lv_obj_set_style_radius(btnPair, 10, 0);
  lv_obj_t *lPair = lv_label_create(btnPair);
  lv_label_set_text(lPair, LV_SYMBOL_OK "  Koppeln");
  lv_obj_center(lPair);
  lv_obj_add_event_cb(btnPair, [](lv_event_t *) {
    applyFormToConfig();
    saveConfig();
    String code = taPairCode ? String(lv_textarea_get_text(taPairCode)) : "";
    if (enqueueNetJob(NET_JOB_PAIR_TERMINAL, true, code)) {
      lv_label_set_text(lblSettingsStatus, "Kopple mit ForgeBase...");
      lv_obj_set_style_text_color(lblSettingsStatus, COL_MUTED, 0);
    }
  }, LV_EVENT_CLICKED, nullptr);

  lblPairInfo = lv_label_create(tabServer);
  lv_label_set_text(lblPairInfo, "");
  lv_obj_set_style_text_font(lblPairInfo, &fb_font_de_14, 0);
  lv_obj_set_pos(lblPairInfo, 10, 168);

  lv_obj_t *btnTestSrv = lv_btn_create(tabServer);
  lv_obj_set_size(btnTestSrv, 260, 46);
  lv_obj_set_pos(btnTestSrv, 10, 208);
  lv_obj_set_style_bg_color(btnTestSrv, COL_BLUE, 0);
  lv_obj_set_style_radius(btnTestSrv, 10, 0);
  lv_obj_t *lTS = lv_label_create(btnTestSrv);
  lv_label_set_text(lTS, LV_SYMBOL_REFRESH "  Verbindung testen");
  lv_obj_center(lTS);
  lv_obj_add_event_cb(btnTestSrv, [](lv_event_t *) {
    applyFormToConfig();
    saveConfig();
    if (enqueueNetJob(NET_JOB_BACKEND_TEST, true)) {
      lv_label_set_text(lblSettingsStatus, "Prüfe ForgeBase...");
      lv_obj_set_style_text_color(lblSettingsStatus, COL_MUTED, 0);
    }
  }, LV_EVENT_CLICKED, nullptr);

  lv_obj_t *btnStartWiz = lv_btn_create(tabServer);
  lv_obj_set_size(btnStartWiz, 270, 46);
  lv_obj_set_pos(btnStartWiz, 290, 208);
  lv_obj_set_style_bg_color(btnStartWiz, COL_BORDER, 0);
  lv_obj_set_style_radius(btnStartWiz, 10, 0);
  lv_obj_t *lWiz = lv_label_create(btnStartWiz);
  lv_label_set_text(lWiz, LV_SYMBOL_SETTINGS "  Einrichtungs-Assistent");
  lv_obj_set_style_text_color(lWiz, COL_TEXT, 0);
  lv_obj_center(lWiz);
  lv_obj_add_event_cb(btnStartWiz, [](lv_event_t *) {
    openWizardScreen(0);
  }, LV_EVENT_CLICKED, nullptr);

  // --- TAB 3: DISPLAY & ENERGIE (HELL/DUNKEL, HELLIGKEIT, STANDBY, AUTO-REFRESH, WLAN) ---
  lv_obj_t *lblTheme = lv_label_create(tabPower);
  lv_label_set_text(lblTheme, "Design-Modus:");
  lv_obj_set_style_text_font(lblTheme, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lblTheme, COL_MUTED, 0);
  lv_obj_set_pos(lblTheme, 10, 4);

  ddThemeMode = lv_dropdown_create(tabPower);
  lv_dropdown_set_options(ddThemeMode, "Dunkel (Dark Mode)\nHell (Light Mode)");
  lv_obj_set_size(ddThemeMode, 310, 42);
  lv_obj_set_pos(ddThemeMode, 10, 26);

  lv_obj_t *lblBri = lv_label_create(tabPower);
  lv_label_set_text(lblBri, "Helligkeit (Dimmer):");
  lv_obj_set_style_text_font(lblBri, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lblBri, COL_MUTED, 0);
  lv_obj_set_pos(lblBri, 356, 4);

  lblBrightnessVal = lv_label_create(tabPower);
  lv_label_set_text(lblBrightnessVal, "100 %");
  lv_obj_set_style_text_font(lblBrightnessVal, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lblBrightnessVal, COL_TEXT, 0);
  lv_obj_set_pos(lblBrightnessVal, 636, 4);

  sliderBrightness = lv_slider_create(tabPower);
  lv_slider_set_range(sliderBrightness, 25, 100);
  lv_slider_set_value(sliderBrightness, cfg.brightnessPct, LV_ANIM_OFF);
  lv_obj_set_size(sliderBrightness, 326, 16);
  lv_obj_set_pos(sliderBrightness, 356, 38);
  lv_obj_set_style_bg_color(sliderBrightness, COL_BORDER, LV_PART_MAIN);
  lv_obj_set_style_bg_color(sliderBrightness, COL_BLUE, LV_PART_INDICATOR);
  lv_obj_set_style_bg_color(sliderBrightness, COL_BLUE, LV_PART_KNOB);
  lv_obj_add_event_cb(sliderBrightness, [](lv_event_t *e) {
    int v = (int)lv_slider_get_value(lv_event_get_target(e));
    if (v < 25) v = 25;
    if (v > 100) v = 100;
    cfg.brightnessPct = (uint8_t)v;
    if (lblBrightnessVal) {
      lv_label_set_text(lblBrightnessVal, (String(v) + " %").c_str());
    }
    applyBrightnessOverlay(cfg.brightnessPct);
  }, LV_EVENT_VALUE_CHANGED, nullptr);

  lv_obj_t *lblSleep = lv_label_create(tabPower);
  lv_label_set_text(lblSleep, "Display ausschalten (Standby):");
  lv_obj_set_style_text_font(lblSleep, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lblSleep, COL_MUTED, 0);
  lv_obj_set_pos(lblSleep, 10, 82);

  ddSleepDelay = lv_dropdown_create(tabPower);
  lv_dropdown_set_options(ddSleepDelay, "Nie\nNach 30 Sekunden\nNach 1 Minute\nNach 2 Minuten\nNach 5 Minuten");
  lv_obj_set_size(ddSleepDelay, 310, 42);
  lv_obj_set_pos(ddSleepDelay, 10, 104);

  lv_obj_t *lblRef = lv_label_create(tabPower);
  lv_label_set_text(lblRef, "Auto-Refresh (Geräteliste):");
  lv_obj_set_style_text_font(lblRef, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lblRef, COL_MUTED, 0);
  lv_obj_set_pos(lblRef, 356, 82);

  ddAutoRefresh = lv_dropdown_create(tabPower);
  lv_dropdown_set_options(ddAutoRefresh, "Manuell (Aus)\nAlle 10 Sekunden\nAlle 30 Sekunden\nAlle 60 Sekunden\nAlle 2 Minuten");
  lv_obj_set_size(ddAutoRefresh, 326, 42);
  lv_obj_set_pos(ddAutoRefresh, 356, 104);

  lv_obj_t *lblPM = lv_label_create(tabPower);
  lv_label_set_text(lblPM, "WLAN-Energiesparmodus:");
  lv_obj_set_style_text_font(lblPM, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lblPM, COL_MUTED, 0);
  lv_obj_set_pos(lblPM, 10, 160);

  ddWifiPower = lv_dropdown_create(tabPower);
  lv_dropdown_set_options(ddWifiPower,
    "USB-Netzteil (sofort wach)\n"
    "Akku-Sparmodus (WLAN im Standby aus)");
  lv_obj_set_size(ddWifiPower, 310, 42);
  lv_obj_set_pos(ddWifiPower, 10, 182);

  lv_obj_t *lblRot = lv_label_create(tabPower);
  lv_label_set_text(lblRot, "Bildschirm-Ausrichtung:");
  lv_obj_set_style_text_font(lblRot, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lblRot, COL_MUTED, 0);
  lv_obj_set_pos(lblRot, 356, 160);

  ddRotation = lv_dropdown_create(tabPower);
  lv_dropdown_set_options(ddRotation, "Normal (0°)\nGedreht (180° / über Kopf)");
  lv_obj_set_size(ddRotation, 326, 42);
  lv_obj_set_pos(ddRotation, 356, 182);

  lv_obj_t *lblPwrHint = lv_label_create(tabPower);
  lv_label_set_text(lblPwrHint, "Helligkeit & 180°-Drehung werden sofort nach\nSpeichern aktiv und dauerhaft gespeichert.");
  lv_obj_set_style_text_font(lblPwrHint, &fb_font_de_12, 0);
  lv_obj_set_style_text_color(lblPwrHint, COL_MUTED, 0);
  lv_obj_set_pos(lblPwrHint, 10, 242);

  lv_obj_t *btnSavePower = lv_btn_create(tabPower);
  lv_obj_set_size(btnSavePower, 234, 44);
  lv_obj_set_pos(btnSavePower, 448, 238);
  lv_obj_set_style_bg_color(btnSavePower, COL_GREEN, 0);
  lv_obj_set_style_radius(btnSavePower, 10, 0);
  lv_obj_t *lSP = lv_label_create(btnSavePower);
  lv_label_set_text(lSP, LV_SYMBOL_OK "  Speichern");
  lv_obj_set_style_text_color(lSP, COL_WHITE, 0);
  lv_obj_center(lSP);
  lv_obj_add_event_cb(btnSavePower, [](lv_event_t *) {
    bool prevLight = cfg.lightMode;
    applyFormToConfig();
    saveConfig();
    applyBrightnessOverlay(cfg.brightnessPct);
    applyRotation180(cfg.rotate180);
    if (WiFi.getMode() != WIFI_OFF) {
      WiFi.setSleep(false);
      esp_wifi_set_ps(WIFI_PS_NONE);
    }
    if (cfg.lightMode != prevLight) {
      pendingThemeRebuild = true;
    } else {
      lv_label_set_text(lblSettingsStatus, "Einstellungen gespeichert.");
      lv_obj_set_style_text_color(lblSettingsStatus, COL_GREEN, 0);
    }
  }, LV_EVENT_CLICKED, nullptr);

  // --- TAB 4: DRAHTLOSES OTA-UPDATE (UEBER FORGEBASE / GITHUB RELEASES) ---
  lv_obj_t *otaInfoCard = lv_obj_create(tabUpdate);
  lv_obj_set_size(otaInfoCard, 672, 92);
  lv_obj_set_pos(otaInfoCard, 10, 8);
  lv_obj_set_style_bg_color(otaInfoCard, COL_CARD_DARK, 0);
  lv_obj_set_style_border_color(otaInfoCard, COL_BORDER, 0);
  lv_obj_set_style_border_width(otaInfoCard, 1, 0);
  lv_obj_set_style_radius(otaInfoCard, 12, 0);
  lv_obj_set_style_pad_all(otaInfoCard, 12, 0);
  lv_obj_clear_flag(otaInfoCard, LV_OBJ_FLAG_SCROLLABLE);

  lblOtaCurrent = lv_label_create(otaInfoCard);
  lv_label_set_text(lblOtaCurrent, "Installierte Firmware:  v" TERMINAL_FW_VERSION);
  lv_obj_set_style_text_font(lblOtaCurrent, &fb_font_de_16, 0);
  lv_obj_set_style_text_color(lblOtaCurrent, COL_TEXT, 0);
  lv_obj_set_pos(lblOtaCurrent, 4, 2);

  lblOtaLatest = lv_label_create(otaInfoCard);
  lv_label_set_text(lblOtaLatest, "Neuestes GitHub-Release:  –");
  lv_obj_set_style_text_font(lblOtaLatest, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lblOtaLatest, COL_MUTED, 0);
  lv_obj_set_pos(lblOtaLatest, 4, 32);

  lblOtaStatus = lv_label_create(otaInfoCard);
  lv_label_set_text(lblOtaStatus, "Tippe auf „Nach Update suchen“, um GitHub über ForgeBase zu prüfen.");
  lv_obj_set_style_text_font(lblOtaStatus, &fb_font_de_12, 0);
  lv_obj_set_style_text_color(lblOtaStatus, COL_MUTED, 0);
  lv_obj_set_pos(lblOtaStatus, 4, 54);

  barOtaProgress = lv_bar_create(tabUpdate);
  lv_obj_set_size(barOtaProgress, 672, 18);
  lv_obj_set_pos(barOtaProgress, 10, 114);
  lv_bar_set_range(barOtaProgress, 0, 100);
  lv_bar_set_value(barOtaProgress, 0, LV_ANIM_OFF);
  lv_obj_set_style_bg_color(barOtaProgress, COL_BORDER, LV_PART_MAIN);
  lv_obj_set_style_bg_color(barOtaProgress, COL_BLUE, LV_PART_INDICATOR);
  lv_obj_set_style_radius(barOtaProgress, 9, LV_PART_MAIN);
  lv_obj_set_style_radius(barOtaProgress, 9, LV_PART_INDICATOR);

  lv_obj_t *otaNotesBox = lv_obj_create(tabUpdate);
  lv_obj_set_size(otaNotesBox, 672, 86);
  lv_obj_set_pos(otaNotesBox, 10, 144);
  lv_obj_set_style_bg_color(otaNotesBox, COL_CARD_DARK, 0);
  lv_obj_set_style_border_color(otaNotesBox, COL_BORDER, 0);
  lv_obj_set_style_border_width(otaNotesBox, 1, 0);
  lv_obj_set_style_radius(otaNotesBox, 10, 0);
  lv_obj_set_style_pad_all(otaNotesBox, 10, 0);

  lblOtaNotes = lv_label_create(otaNotesBox);
  lv_label_set_text(lblOtaNotes, "Updates werden über dein lokales ForgeBase vom GitHub-Release geladen und mit Rollback-Schutz installiert.");
  lv_label_set_long_mode(lblOtaNotes, LV_LABEL_LONG_WRAP);
  lv_obj_set_width(lblOtaNotes, 646);
  lv_obj_set_style_text_font(lblOtaNotes, &fb_font_de_12, 0);
  lv_obj_set_style_text_color(lblOtaNotes, COL_MUTED, 0);

  btnOtaCheck = lv_btn_create(tabUpdate);
  lv_obj_set_size(btnOtaCheck, 326, 46);
  lv_obj_set_pos(btnOtaCheck, 10, 242);
  lv_obj_set_style_bg_color(btnOtaCheck, COL_BLUE, 0);
  lv_obj_set_style_radius(btnOtaCheck, 10, 0);
  lv_obj_t *lOC = lv_label_create(btnOtaCheck);
  lv_label_set_text(lOC, LV_SYMBOL_REFRESH "  Nach Update suchen");
  lv_obj_set_style_text_color(lOC, COL_WHITE, 0);
  lv_obj_center(lOC);
  lv_obj_add_event_cb(btnOtaCheck, [](lv_event_t *) {
    enqueueNetJob(NET_JOB_OTA_CHECK, false, "", 0);
  }, LV_EVENT_CLICKED, nullptr);

  btnOtaInstall = lv_btn_create(tabUpdate);
  lv_obj_set_size(btnOtaInstall, 326, 46);
  lv_obj_set_pos(btnOtaInstall, 356, 242);
  lv_obj_set_style_bg_color(btnOtaInstall, COL_GREEN, 0);
  lv_obj_set_style_radius(btnOtaInstall, 10, 0);
  lv_obj_add_state(btnOtaInstall, LV_STATE_DISABLED);
  lv_obj_t *lOI = lv_label_create(btnOtaInstall);
  lv_label_set_text(lOI, LV_SYMBOL_DOWNLOAD "  Update installieren");
  lv_obj_set_style_text_color(lOI, COL_WHITE, 0);
  lv_obj_center(lOI);
  lv_obj_add_event_cb(btnOtaInstall, [](lv_event_t *) {
    enqueueNetJob(NET_JOB_OTA_INSTALL, false);
  }, LV_EVENT_CLICKED, nullptr);

  buildInputEditorOverlay();
}

// ============================================================
// SCREEN 0: BOOT-SPLASH & LIVE-SYSTEMCHECK
// ============================================================
static void setBootRowStatus(int idx, uint8_t state, const String &txt) {
  if (idx < 0 || idx >= 4) return;
  if (bootRowIcon[idx]) {
    const char *sym = LV_SYMBOL_REFRESH;
    lv_color_t col = lv_color_hex(0x38BDF8);
    if (state == 1)      { sym = LV_SYMBOL_OK;      col = lv_color_hex(0x10B981); }
    else if (state == 2) { sym = LV_SYMBOL_WARNING; col = lv_color_hex(0xF59E0B); }
    else if (state == 3) { sym = LV_SYMBOL_CLOSE;   col = lv_color_hex(0xEF4444); }
    lv_label_set_text(bootRowIcon[idx], sym);
    lv_obj_set_style_text_color(bootRowIcon[idx], col, 0);
  }
  if (bootRowText[idx]) {
    lv_label_set_text(bootRowText[idx], txt.c_str());
    lv_color_t tCol = lv_color_hex(0xCBD5E1);
    if (state == 1)      tCol = lv_color_hex(0x10B981);
    else if (state == 2) tCol = lv_color_hex(0xFBBF24);
    else if (state == 3) tCol = lv_color_hex(0xF87171);
    lv_obj_set_style_text_color(bootRowText[idx], tCol, 0);
  }
}

static void finishBootTransition() {
  bool needsWizard = (!cfg.setupDone && (cfg.wifiSsid.length() == 0 || cfg.fbToken.length() == 0));
  if (needsWizard) {
    openWizardScreen(0);
  } else {
    openHomeScreen();
  }
}

void buildBootScreen() {
  scrBoot = lv_obj_create(nullptr);
  lv_obj_set_style_bg_color(scrBoot, lv_color_hex(0x050810), 0);
  lv_obj_set_style_bg_opa(scrBoot, LV_OPA_COVER, 0);
  lv_obj_clear_flag(scrBoot, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *lblApp = lv_label_create(scrBoot);
  lv_label_set_text(lblApp, "ForgeBase Display App");
  lv_obj_set_style_text_font(lblApp, &fb_font_de_28, 0);
  lv_obj_set_style_text_color(lblApp, lv_color_hex(0xF8FAFC), 0);
  lv_obj_align(lblApp, LV_ALIGN_TOP_MID, 0, 22);

  lv_obj_t *lblVer = lv_label_create(scrBoot);
  lv_label_set_text(lblVer, "ForgeBase Display App wird geladen...   |   Version " TERMINAL_FW_VERSION);
  lv_obj_set_style_text_font(lblVer, &fb_font_de_16, 0);
  lv_obj_set_style_text_color(lblVer, lv_color_hex(0x38BDF8), 0);
  lv_obj_align(lblVer, LV_ALIGN_TOP_MID, 0, 60);

  bootBar = lv_bar_create(scrBoot);
  lv_obj_set_size(bootBar, 660, 14);
  lv_obj_align(bootBar, LV_ALIGN_TOP_MID, 0, 92);
  lv_bar_set_range(bootBar, 0, 100);
  lv_bar_set_value(bootBar, 15, LV_ANIM_OFF);
  lv_obj_set_style_bg_color(bootBar, lv_color_hex(0x1E293B), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(bootBar, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_style_radius(bootBar, 7, LV_PART_MAIN);
  lv_obj_set_style_bg_color(bootBar, lv_color_hex(0x2563EB), LV_PART_INDICATOR);
  lv_obj_set_style_bg_opa(bootBar, LV_OPA_COVER, LV_PART_INDICATOR);
  lv_obj_set_style_radius(bootBar, 7, LV_PART_INDICATOR);

  lv_obj_t *card = lv_obj_create(scrBoot);
  lv_obj_set_size(card, 660, 266);
  lv_obj_align(card, LV_ALIGN_TOP_MID, 0, 120);
  lv_obj_set_style_bg_color(card, lv_color_hex(0x0F172A), 0);
  lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
  lv_obj_set_style_border_color(card, lv_color_hex(0x1E293B), 0);
  lv_obj_set_style_border_width(card, 2, 0);
  lv_obj_set_style_radius(card, 18, 0);
  lv_obj_set_style_pad_all(card, 20, 0);
  lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *lblCheckHead = lv_label_create(card);
  lv_label_set_text(lblCheckHead, LV_SYMBOL_LIST "  Systemcheck");
  lv_obj_set_style_text_font(lblCheckHead, &fb_font_de_16, 0);
  lv_obj_set_style_text_color(lblCheckHead, lv_color_hex(0x94A3B8), 0);
  lv_obj_set_pos(lblCheckHead, 0, 0);

  static const char *rowTitles[4] = {
    "System & Speicher",
    "PN532 NFC-Reader",
    "WLAN-Verbindung",
    "ForgeBase-Server"
  };

  for (int i = 0; i < 4; i++) {
    lv_coord_t ry = 32 + i * 42;

    lv_obj_t *rowBg = lv_obj_create(card);
    lv_obj_set_size(rowBg, 616, 36);
    lv_obj_set_pos(rowBg, 0, ry);
    lv_obj_set_style_bg_color(rowBg, lv_color_hex(0x131D33), 0);
    lv_obj_set_style_border_width(rowBg, 0, 0);
    lv_obj_set_style_radius(rowBg, 10, 0);
    lv_obj_set_style_pad_hor(rowBg, 12, 0);
    lv_obj_set_style_pad_ver(rowBg, 0, 0);
    lv_obj_clear_flag(rowBg, LV_OBJ_FLAG_SCROLLABLE);

    bootRowIcon[i] = lv_label_create(rowBg);
    lv_label_set_text(bootRowIcon[i], LV_SYMBOL_REFRESH);
    lv_obj_set_style_text_font(bootRowIcon[i], &fb_font_de_16, 0);
    lv_obj_set_style_text_color(bootRowIcon[i], lv_color_hex(0x38BDF8), 0);
    lv_obj_align(bootRowIcon[i], LV_ALIGN_LEFT_MID, 0, 0);

    lv_obj_t *lName = lv_label_create(rowBg);
    lv_label_set_text(lName, rowTitles[i]);
    lv_obj_set_style_text_font(lName, &fb_font_de_14, 0);
    lv_obj_set_style_text_color(lName, lv_color_hex(0xF8FAFC), 0);
    lv_obj_align(lName, LV_ALIGN_LEFT_MID, 30, 0);

    bootRowText[i] = lv_label_create(rowBg);
    lv_label_set_text(bootRowText[i], "Prüfe...");
    lv_label_set_long_mode(bootRowText[i], LV_LABEL_LONG_DOT);
    lv_obj_set_width(bootRowText[i], 386);
    lv_obj_set_style_text_align(bootRowText[i], LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_text_font(bootRowText[i], &fb_font_de_14, 0);
    lv_obj_set_style_text_color(bootRowText[i], lv_color_hex(0x94A3B8), 0);
    lv_obj_align(bootRowText[i], LV_ALIGN_RIGHT_MID, 0, 0);
  }

  bootDataSummaryLbl = lv_label_create(card);
  lv_label_set_text(bootDataSummaryLbl, "Initialisiere Hintergrunddienste...");
  lv_label_set_long_mode(bootDataSummaryLbl, LV_LABEL_LONG_DOT);
  lv_obj_set_width(bootDataSummaryLbl, 616);
  lv_obj_set_style_text_align(bootDataSummaryLbl, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_set_style_text_font(bootDataSummaryLbl, &fb_font_de_12, 0);
  lv_obj_set_style_text_color(bootDataSummaryLbl, lv_color_hex(0x64748B), 0);
  lv_obj_set_pos(bootDataSummaryLbl, 0, 206);

  bootFooterLbl = lv_label_create(scrBoot);
  lv_label_set_text(bootFooterLbl, "Systemcheck läuft...");
  lv_obj_set_style_text_font(bootFooterLbl, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(bootFooterLbl, lv_color_hex(0x94A3B8), 0);
  lv_obj_align(bootFooterLbl, LV_ALIGN_BOTTOM_LEFT, 70, -24);

  bootBtnSkip = lv_btn_create(scrBoot);
  lv_obj_set_size(bootBtnSkip, 160, 38);
  lv_obj_align(bootBtnSkip, LV_ALIGN_BOTTOM_RIGHT, -70, -16);
  lv_obj_set_style_bg_color(bootBtnSkip, lv_color_hex(0x1E293B), 0);
  lv_obj_set_style_radius(bootBtnSkip, 10, 0);
  lv_obj_t *lSkip = lv_label_create(bootBtnSkip);
  lv_label_set_text(lSkip, "Überspringen  " LV_SYMBOL_RIGHT);
  lv_obj_set_style_text_font(lSkip, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lSkip, lv_color_hex(0xE2E8F0), 0);
  lv_obj_center(lSkip);
  lv_obj_add_flag(bootBtnSkip, LV_OBJ_FLAG_HIDDEN);
  lv_obj_add_event_cb(bootBtnSkip, [](lv_event_t *) {
    finishBootTransition();
  }, LV_EVENT_CLICKED, nullptr);
}

void openBootScreen() {
  activeScreen = SCR_BOOT;
  bootStartedMs = millis();
  bootFinishedAtMs = 0;
  lv_scr_load(scrBoot);
  updateBootScreenUI();
}

static void updateBootScreenUI() {
  if (activeScreen != SCR_BOOT || !scrBoot) return;

  uint32_t elapsed = millis() - bootStartedMs;

  // Zeile 0: Hardware & Speicher (sofort gruen)
  uint32_t psramMb = (uint32_t)((heap_caps_get_free_size(MALLOC_CAP_SPIRAM) + 524288UL) / 1048576UL);
  uint32_t sramKb  = (uint32_t)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024UL);
  setBootRowStatus(0, 1, "800x480 RGB  |  " + String(psramMb) + " MB PSRAM  |  " + String(sramKb) + " KB SRAM");

  // Zeile 1: PN532 NFC-Reader live aus nfcState
  bool nfcReady = false;
  if (nfcState.mtx && xSemaphoreTake(nfcState.mtx, 0) == pdTRUE) {
    nfcReady = nfcState.readerReady;
    xSemaphoreGive(nfcState.mtx);
  }
  if (nfcReady) {
    setBootRowStatus(1, 1, "Bereit (UART2, GPIO 43/44)");
  } else if (elapsed > 2200UL) {
    setBootRowStatus(1, 2, "Kein PN532 erkannt (optional)");
  } else {
    setBootRowStatus(1, 0, "Suche PN532 auf UART2...");
  }

  // Zeilen 2 & 3: WLAN, ForgeBase & Daten aus netState
  bool checkDone = false;
  uint8_t wifiSt = 0, beSt = 0, dataSt = 0;
  String wifiTxt, beTxt, dataTxt;
  if (netState.mtx && xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(20)) == pdTRUE) {
    checkDone = netState.bootCheckDone;
    wifiSt = netState.bootWifiState;
    wifiTxt = netState.bootWifiText;
    beSt = netState.bootBackendState;
    beTxt = netState.bootBackendText;
    dataSt = netState.bootDataState;
    dataTxt = netState.bootDataText;
    xSemaphoreGive(netState.mtx);
  }

  setBootRowStatus(2, wifiSt, wifiTxt);
  setBootRowStatus(3, beSt, beTxt);
  if (bootDataSummaryLbl) {
    lv_label_set_text(bootDataSummaryLbl, dataTxt.c_str());
  }

  // Fortschrittsbalken berechnen
  int pct = 20;
  if (nfcReady || elapsed > 1200UL) pct += 15;
  if (wifiSt != 0) pct += 25;
  if (beSt != 0) pct += 20;
  if (checkDone) pct = 100;
  if (bootBar) {
    lv_bar_set_value(bootBar, pct, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(
      bootBar,
      pct >= 100 ? lv_color_hex(0x10B981) : lv_color_hex(0x2563EB),
      LV_PART_INDICATOR
    );
  }

  // Nach 1,5 Sek. Ueberspringen-Button anzeigen
  if (bootBtnSkip && elapsed >= 1500UL && lv_obj_has_flag(bootBtnSkip, LV_OBJ_FLAG_HIDDEN)) {
    lv_obj_clear_flag(bootBtnSkip, LV_OBJ_FLAG_HIDDEN);
  }

  // Automatischer Uebergang nach Abschluss (mind. 1,5s sichtbar) oder nach Failsafe-Timeout (18s)
  bool readyToProceed = (checkDone && elapsed >= 1500UL) || (elapsed >= 18000UL);
  if (readyToProceed) {
    if (bootFinishedAtMs == 0) {
      bootFinishedAtMs = millis();
      bool needsWizard = (!cfg.setupDone && (cfg.wifiSsid.length() == 0 || cfg.fbToken.length() == 0));
      if (bootFooterLbl) {
        lv_label_set_text(
          bootFooterLbl,
          needsWizard ? "Ersteinrichtung erforderlich – starte Assistent..." : "Systemcheck abgeschlossen – starte ForgeBase..."
        );
        lv_obj_set_style_text_color(
          bootFooterLbl,
          needsWizard ? lv_color_hex(0xFBBF24) : lv_color_hex(0x10B981),
          0
        );
      }
    } else if ((millis() - bootFinishedAtMs) >= 850UL) {
      finishBootTransition();
    }
  }
}

// ============================================================
// SCREEN 0b: ERSTEINRICHTUNGS-ASSISTENT (WIZARD, 4 SCHRITTE)
// ============================================================
static void applyWizardFieldsToConfig() {
  if (wizTaSsid) cfg.wifiSsid = String(lv_textarea_get_text(wizTaSsid));
  if (wizTaPass) cfg.wifiPass = String(lv_textarea_get_text(wizTaPass));
  if (wizCbHiddenWifi) cfg.wifiHidden = lv_obj_has_state(wizCbHiddenWifi, LV_STATE_CHECKED);
  if (wizTaHost) cfg.fbHost = String(lv_textarea_get_text(wizTaHost));
  if (wizTaPort) {
    int p = String(lv_textarea_get_text(wizTaPort)).toInt();
    cfg.fbPort = (p > 0 && p <= 65535) ? (uint16_t)p : 8090;
  }
  cfg.wifiSsid.trim();
  cfg.fbHost.trim();
}

static void syncConfigToWizardForm() {
  if (wizDdTheme) lv_dropdown_set_selected(wizDdTheme, cfg.lightMode ? 1 : 0);
  if (wizDdRotation) lv_dropdown_set_selected(wizDdRotation, cfg.rotate180 ? 1 : 0);
  if (wizTaSsid) lv_textarea_set_text(wizTaSsid, cfg.wifiSsid.c_str());
  if (wizTaPass) lv_textarea_set_text(wizTaPass, cfg.wifiPass.c_str());
  if (wizCbHiddenWifi) {
    if (cfg.wifiHidden) lv_obj_add_state(wizCbHiddenWifi, LV_STATE_CHECKED);
    else lv_obj_clear_state(wizCbHiddenWifi, LV_STATE_CHECKED);
  }
  if (wizTaHost) lv_textarea_set_text(wizTaHost, cfg.fbHost.c_str());
  if (wizTaPort) lv_textarea_set_text(wizTaPort, String(cfg.fbPort).c_str());
  if (wizTaPairCode) lv_textarea_set_text(wizTaPairCode, "");

  if (wizLblWifiStatus) {
    if (WiFi.status() == WL_CONNECTED) {
      lv_label_set_text(wizLblWifiStatus, (String(LV_SYMBOL_OK "  Verbunden: ") + WiFi.localIP().toString()).c_str());
      lv_obj_set_style_text_color(wizLblWifiStatus, COL_GREEN, 0);
    } else if (cfg.wifiSsid.length() > 0) {
      lv_label_set_text(wizLblWifiStatus, "Tippe auf „WLAN verbinden & testen“.");
      lv_obj_set_style_text_color(wizLblWifiStatus, COL_MUTED, 0);
    } else {
      lv_label_set_text(wizLblWifiStatus, "Wähle dein 2,4-GHz-WLAN aus oder tippe es ein.");
      lv_obj_set_style_text_color(wizLblWifiStatus, COL_MUTED, 0);
    }
  }
  if (wizLblPairStatus) {
    if (cfg.fbToken.length() > 0) {
      String nm = cfg.fbTerminalName.length() > 0 ? cfg.fbTerminalName : "ForgeBase Terminal";
      lv_label_set_text(wizLblPairStatus, (String(LV_SYMBOL_OK "  Gekoppelt als: ") + nm).c_str());
      lv_obj_set_style_text_color(wizLblPairStatus, COL_GREEN, 0);
    } else {
      lv_label_set_text(wizLblPairStatus, "Noch nicht gekoppelt – Server-IP & 6-stelligen Code eingeben.");
      lv_obj_set_style_text_color(wizLblPairStatus, COL_AMBER, 0);
    }
  }
}

static void refreshWizardSummary() {
  if (!wizLblSummary) return;
  bool wifiOk = (WiFi.status() == WL_CONNECTED);
  bool nfcReady = false;
  if (nfcState.mtx && xSemaphoreTake(nfcState.mtx, pdMS_TO_TICKS(30)) == pdTRUE) {
    nfcReady = nfcState.readerReady;
    xSemaphoreGive(nfcState.mtx);
  }

  String sum;
  sum += "WLAN:  ";
  if (wifiOk) sum += cfg.wifiSsid + " (" + WiFi.localIP().toString() + ")\n";
  else if (cfg.wifiSsid.length() > 0) sum += cfg.wifiSsid + " (noch nicht verbunden)\n";
  else sum += "Noch nicht eingerichtet\n";

  sum += "ForgeBase:  ";
  if (cfg.fbToken.length() > 0) {
    String nm = cfg.fbTerminalName.length() > 0 ? cfg.fbTerminalName : "Terminal";
    sum += nm + " @ " + cfg.fbHost + ":" + String(cfg.fbPort) + "\n";
  } else {
    sum += cfg.fbHost + ":" + String(cfg.fbPort) + " (noch nicht gekoppelt)\n";
  }

  sum += "NFC-Reader:  ";
  sum += nfcReady ? "PN532 bereit (UART2)\n" : "Nicht erkannt (optional)\n";

  sum += "Anzeige:  ";
  sum += cfg.lightMode ? "Hell-Modus" : "Dunkel-Modus";
  sum += "  |  ";
  sum += cfg.rotate180 ? "180° gedreht" : "Normal (0°)";

  lv_label_set_text(wizLblSummary, sum.c_str());
}

static void showWizardStep(uint8_t step) {
  if (step > 3) step = 3;
  wizStep = step;

  for (int i = 0; i < 4; i++) {
    if (wizStepPanel[i]) {
      if (i == (int)wizStep) lv_obj_clear_flag(wizStepPanel[i], LV_OBJ_FLAG_HIDDEN);
      else lv_obj_add_flag(wizStepPanel[i], LV_OBJ_FLAG_HIDDEN);
    }
    if (wizStepBadge[i]) {
      lv_color_t bg = COL_CARD;
      lv_color_t border = COL_BORDER;
      if (i < (int)wizStep)       { bg = colPillGreenBg(); border = COL_GREEN; }
      else if (i == (int)wizStep) { bg = COL_BLUE;         border = COL_BLUE; }
      lv_obj_set_style_bg_color(wizStepBadge[i], bg, 0);
      lv_obj_set_style_border_color(wizStepBadge[i], border, 0);
      lv_obj_t *lbl = lv_obj_get_child(wizStepBadge[i], 0);
      if (lbl) {
        lv_color_t tc = COL_MUTED;
        if (i < (int)wizStep) tc = COL_GREEN;
        else if (i == (int)wizStep) tc = COL_WHITE;
        lv_obj_set_style_text_color(lbl, tc, 0);
      }
    }
  }

  if (wizLblBack) {
    lv_label_set_text(wizLblBack, wizStep == 0 ? "Später einrichten" : (LV_SYMBOL_LEFT "  Zurück"));
  }
  if (wizBtnNext && wizLblNext) {
    if (wizStep == 3) {
      lv_obj_set_style_bg_color(wizBtnNext, COL_GREEN, 0);
      lv_label_set_text(wizLblNext, LV_SYMBOL_OK "  Fertig & starten");
      refreshWizardSummary();
    } else {
      lv_obj_set_style_bg_color(wizBtnNext, COL_BLUE, 0);
      lv_label_set_text(wizLblNext, "Weiter  " LV_SYMBOL_RIGHT);
    }
  }
}

void buildWizardScreen() {
  scrWizard = lv_obj_create(nullptr);
  lv_obj_set_style_bg_color(scrWizard, COL_BG, 0);
  lv_obj_set_style_bg_opa(scrWizard, LV_OPA_COVER, 0);
  lv_obj_clear_flag(scrWizard, LV_OBJ_FLAG_SCROLLABLE);

  // Header mit 4 Schritt-Pills
  lv_obj_t *header = lv_obj_create(scrWizard);
  lv_obj_set_size(header, SCREEN_W, 64);
  lv_obj_align(header, LV_ALIGN_TOP_MID, 0, 0);
  lv_obj_set_style_bg_color(header, COL_CARD_DARK, 0);
  lv_obj_set_style_border_color(header, COL_BORDER, 0);
  lv_obj_set_style_border_width(header, 1, 0);
  lv_obj_set_style_border_side(header, LV_BORDER_SIDE_BOTTOM, 0);
  lv_obj_set_style_radius(header, 0, 0);
  lv_obj_set_style_pad_hor(header, 20, 0);
  lv_obj_clear_flag(header, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *lblTitle = lv_label_create(header);
  lv_label_set_text(lblTitle, "Ersteinrichtung");
  lv_obj_set_style_text_font(lblTitle, &fb_font_de_20, 0);
  lv_obj_set_style_text_color(lblTitle, COL_TEXT, 0);
  lv_obj_align(lblTitle, LV_ALIGN_LEFT_MID, 0, 0);

  static const char *stepLabels[4] = {"1. Anzeige", "2. WLAN", "3. ForgeBase", "4. Fertig"};
  for (int i = 0; i < 4; i++) {
    wizStepBadge[i] = lv_obj_create(header);
    lv_obj_set_size(wizStepBadge[i], 116, 32);
    lv_obj_align(wizStepBadge[i], LV_ALIGN_RIGHT_MID, -(3 - i) * 124, 0);
    lv_obj_set_style_radius(wizStepBadge[i], 16, 0);
    lv_obj_set_style_border_width(wizStepBadge[i], 1, 0);
    lv_obj_set_style_pad_all(wizStepBadge[i], 0, 0);
    lv_obj_clear_flag(wizStepBadge[i], LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *lS = lv_label_create(wizStepBadge[i]);
    lv_label_set_text(lS, stepLabels[i]);
    lv_obj_set_style_text_font(lS, &fb_font_de_12, 0);
    lv_obj_center(lS);
  }

  // Hauptkarte fuer den jeweiligen Schritt
  lv_obj_t *mainCard = lv_obj_create(scrWizard);
  lv_obj_set_size(mainCard, 752, 326);
  lv_obj_align(mainCard, LV_ALIGN_TOP_MID, 0, 76);
  lv_obj_set_style_bg_color(mainCard, COL_CARD, 0);
  lv_obj_set_style_border_color(mainCard, COL_BORDER, 0);
  lv_obj_set_style_border_width(mainCard, 1, 0);
  lv_obj_set_style_radius(mainCard, 18, 0);
  lv_obj_set_style_pad_all(mainCard, 22, 0);
  lv_obj_clear_flag(mainCard, LV_OBJ_FLAG_SCROLLABLE);

  for (int i = 0; i < 4; i++) {
    wizStepPanel[i] = lv_obj_create(mainCard);
    lv_obj_set_size(wizStepPanel[i], 704, 278);
    lv_obj_set_pos(wizStepPanel[i], 0, 0);
    lv_obj_set_style_bg_opa(wizStepPanel[i], LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(wizStepPanel[i], 0, 0);
    lv_obj_set_style_pad_all(wizStepPanel[i], 0, 0);
    lv_obj_clear_flag(wizStepPanel[i], LV_OBJ_FLAG_SCROLLABLE);
  }

  // --- SCHRITT 1: WILLKOMMEN & ANZEIGE ---
  lv_obj_t *p0 = wizStepPanel[0];
  lv_obj_t *w0Head = lv_label_create(p0);
  lv_label_set_text(w0Head, "Willkommen bei ForgeBase Display App v" TERMINAL_FW_VERSION);
  lv_obj_set_style_text_font(w0Head, &fb_font_de_24, 0);
  lv_obj_set_style_text_color(w0Head, COL_TEXT, 0);
  lv_obj_set_pos(w0Head, 0, 4);

  lv_obj_t *w0Sub = lv_label_create(p0);
  lv_label_set_text(w0Sub,
    "Dieser Assistent richtet dein 7-Zoll-Touch-Terminal in wenigen Schritten ein.\n"
    "Wähle zuerst Design und Ausrichtung – danach verbinden wir WLAN & ForgeBase.");
  lv_label_set_long_mode(w0Sub, LV_LABEL_LONG_WRAP);
  lv_obj_set_width(w0Sub, 700);
  lv_obj_set_style_text_font(w0Sub, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(w0Sub, COL_MUTED, 0);
  lv_obj_set_pos(w0Sub, 0, 44);

  lv_obj_t *lWTh = lv_label_create(p0);
  lv_label_set_text(lWTh, "Design-Modus:");
  lv_obj_set_style_text_font(lWTh, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lWTh, COL_MUTED, 0);
  lv_obj_set_pos(lWTh, 0, 114);

  wizDdTheme = lv_dropdown_create(p0);
  lv_dropdown_set_options(wizDdTheme, "Dunkel (Dark Mode)\nHell (Light Mode)");
  lv_obj_set_size(wizDdTheme, 326, 44);
  lv_obj_set_pos(wizDdTheme, 0, 138);
  lv_obj_add_event_cb(wizDdTheme, [](lv_event_t *e) {
    bool wantLight = (lv_dropdown_get_selected(lv_event_get_target(e)) == 1);
    if (wantLight != cfg.lightMode) {
      cfg.lightMode = wantLight;
      saveConfig();
      pendingThemeRebuild = true;
    }
  }, LV_EVENT_VALUE_CHANGED, nullptr);

  lv_obj_t *lWRot = lv_label_create(p0);
  lv_label_set_text(lWRot, "Bildschirm-Ausrichtung:");
  lv_obj_set_style_text_font(lWRot, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lWRot, COL_MUTED, 0);
  lv_obj_set_pos(lWRot, 360, 114);

  wizDdRotation = lv_dropdown_create(p0);
  lv_dropdown_set_options(wizDdRotation, "Normal (0°)\nGedreht (180° / über Kopf)");
  lv_obj_set_size(wizDdRotation, 340, 44);
  lv_obj_set_pos(wizDdRotation, 360, 138);
  lv_obj_add_event_cb(wizDdRotation, [](lv_event_t *e) {
    bool wantRot = (lv_dropdown_get_selected(lv_event_get_target(e)) == 1);
    cfg.rotate180 = wantRot;
    saveConfig();
    applyRotation180(cfg.rotate180);
  }, LV_EVENT_VALUE_CHANGED, nullptr);

  lv_obj_t *w0Hint = lv_label_create(p0);
  lv_label_set_text(w0Hint, LV_SYMBOL_OK "  Änderungen an Design & 180°-Drehung werden sofort live angewendet.");
  lv_obj_set_style_text_font(w0Hint, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(w0Hint, COL_GREEN, 0);
  lv_obj_set_pos(w0Hint, 0, 214);

  // --- SCHRITT 2: WLAN VERBINDEN ---
  lv_obj_t *p1 = wizStepPanel[1];
  wizTaSsid = createEditableField(p1, "WLAN-Name (SSID – zum Bearbeiten antippen)", "SSID eintippen oder scannen", 0, 0, 496, &META_SSID);

  lv_obj_t *btnWizScan = lv_btn_create(p1);
  lv_obj_set_size(btnWizScan, 184, 44);
  lv_obj_set_pos(btnWizScan, 514, 22);
  lv_obj_set_style_bg_color(btnWizScan, COL_BORDER, 0);
  lv_obj_set_style_radius(btnWizScan, 10, 0);
  lv_obj_t *lWSc = lv_label_create(btnWizScan);
  lv_label_set_text(lWSc, LV_SYMBOL_REFRESH "  WLAN suchen");
  lv_obj_set_style_text_color(lWSc, COL_TEXT, 0);
  lv_obj_center(lWSc);
  lv_obj_add_event_cb(btnWizScan, [](lv_event_t *) {
    if (enqueueNetJob(NET_JOB_WIFI_SCAN, true)) {
      if (wizLblWifiStatus) {
        lv_label_set_text(wizLblWifiStatus, "Suche 2,4-GHz-WLANs...");
        lv_obj_set_style_text_color(wizLblWifiStatus, COL_MUTED, 0);
      }
    }
  }, LV_EVENT_CLICKED, nullptr);

  wizTaPass = createEditableField(p1, "WLAN-Passwort (zum Bearbeiten antippen)", "Passwort eingeben", 0, 78, 496, &META_PASS);

  lv_obj_t *cbWizShowPass = lv_checkbox_create(p1);
  lv_checkbox_set_text(cbWizShowPass, "Anzeigen");
  lv_obj_set_pos(cbWizShowPass, 516, 110);
  lv_obj_add_event_cb(cbWizShowPass, [](lv_event_t *e) {
    bool checked = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    if (wizTaPass) lv_textarea_set_password_mode(wizTaPass, !checked);
  }, LV_EVENT_VALUE_CHANGED, nullptr);

  wizCbHiddenWifi = lv_checkbox_create(p1);
  lv_checkbox_set_text(wizCbHiddenWifi, "Unsichtbares WLAN (Hidden SSID)");
  lv_obj_set_pos(wizCbHiddenWifi, 0, 158);

  lv_obj_t *btnWizConn = lv_btn_create(p1);
  lv_obj_set_size(btnWizConn, 260, 48);
  lv_obj_set_pos(btnWizConn, 0, 206);
  lv_obj_set_style_bg_color(btnWizConn, COL_BLUE, 0);
  lv_obj_set_style_radius(btnWizConn, 10, 0);
  lv_obj_t *lWC = lv_label_create(btnWizConn);
  lv_label_set_text(lWC, LV_SYMBOL_WIFI "  WLAN verbinden");
  lv_obj_set_style_text_color(lWC, COL_WHITE, 0);
  lv_obj_center(lWC);
  lv_obj_add_event_cb(btnWizConn, [](lv_event_t *) {
    applyWizardFieldsToConfig();
    saveConfig();
    if (enqueueNetJob(NET_JOB_WIFI_CONNECT, true)) {
      if (wizLblWifiStatus) {
        lv_label_set_text(wizLblWifiStatus, cfg.wifiHidden ? "Suche unsichtbares WLAN..." : "Verbinde mit WLAN...");
        lv_obj_set_style_text_color(wizLblWifiStatus, COL_MUTED, 0);
      }
    }
  }, LV_EVENT_CLICKED, nullptr);

  wizLblWifiStatus = lv_label_create(p1);
  lv_obj_set_width(wizLblWifiStatus, 420);
  lv_label_set_long_mode(wizLblWifiStatus, LV_LABEL_LONG_WRAP);
  lv_label_set_text(wizLblWifiStatus, "Wähle dein 2,4-GHz-WLAN aus oder tippe es ein.");
  lv_obj_set_style_text_font(wizLblWifiStatus, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(wizLblWifiStatus, COL_MUTED, 0);
  lv_obj_set_pos(wizLblWifiStatus, 276, 214);

  // --- SCHRITT 3: MIT FORGEBASE KOPPELN ---
  lv_obj_t *p2 = wizStepPanel[2];
  lv_obj_t *w2Hint = lv_label_create(p2);
  lv_label_set_text(w2Hint, "Erstelle in ForgeBase unter Einstellungen -> Externe Terminals einen 6-stelligen Kopplungs-Code.");
  lv_label_set_long_mode(w2Hint, LV_LABEL_LONG_WRAP);
  lv_obj_set_width(w2Hint, 700);
  lv_obj_set_style_text_font(w2Hint, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(w2Hint, COL_MUTED, 0);
  lv_obj_set_pos(w2Hint, 0, 0);

  wizTaHost = createEditableField(p2, "ForgeBase Server IP / Hostname", "z. B. 192.168.178.10", 0, 34, 480, &META_HOST);
  wizTaPort = createEditableField(p2, "Port", "8090", 500, 34, 198, &META_PORT);

  wizTaPairCode = createEditableField(p2, "6-stelliger Kopplungs-Code", "z. B. 482917", 0, 114, 320, &META_PAIR);

  lv_obj_t *btnWizPair = lv_btn_create(p2);
  lv_obj_set_size(btnWizPair, 230, 44);
  lv_obj_set_pos(btnWizPair, 340, 136);
  lv_obj_set_style_bg_color(btnWizPair, COL_GREEN, 0);
  lv_obj_set_style_radius(btnWizPair, 10, 0);
  lv_obj_t *lWP = lv_label_create(btnWizPair);
  lv_label_set_text(lWP, LV_SYMBOL_OK "  Jetzt koppeln");
  lv_obj_set_style_text_color(lWP, COL_WHITE, 0);
  lv_obj_center(lWP);
  lv_obj_add_event_cb(btnWizPair, [](lv_event_t *) {
    applyWizardFieldsToConfig();
    saveConfig();
    String code = wizTaPairCode ? String(lv_textarea_get_text(wizTaPairCode)) : "";
    if (enqueueNetJob(NET_JOB_PAIR_TERMINAL, true, code)) {
      if (wizLblPairStatus) {
        lv_label_set_text(wizLblPairStatus, "Kopple mit ForgeBase...");
        lv_obj_set_style_text_color(wizLblPairStatus, COL_MUTED, 0);
      }
    }
  }, LV_EVENT_CLICKED, nullptr);

  wizLblPairStatus = lv_label_create(p2);
  lv_obj_set_width(wizLblPairStatus, 696);
  lv_label_set_long_mode(wizLblPairStatus, LV_LABEL_LONG_WRAP);
  lv_label_set_text(wizLblPairStatus, "Noch nicht gekoppelt.");
  lv_obj_set_style_text_font(wizLblPairStatus, &fb_font_de_16, 0);
  lv_obj_set_style_text_color(wizLblPairStatus, COL_AMBER, 0);
  lv_obj_set_pos(wizLblPairStatus, 0, 206);

  // --- SCHRITT 4: FERTIG ---
  lv_obj_t *p3 = wizStepPanel[3];
  lv_obj_t *w3Head = lv_label_create(p3);
  lv_label_set_text(w3Head, LV_SYMBOL_OK "  Einrichtung abgeschlossen!");
  lv_obj_set_style_text_font(w3Head, &fb_font_de_24, 0);
  lv_obj_set_style_text_color(w3Head, COL_GREEN, 0);
  lv_obj_set_pos(w3Head, 0, 4);

  lv_obj_t *sumBox = lv_obj_create(p3);
  lv_obj_set_size(sumBox, 700, 174);
  lv_obj_set_pos(sumBox, 0, 48);
  lv_obj_set_style_bg_color(sumBox, COL_CARD_DARK, 0);
  lv_obj_set_style_border_color(sumBox, COL_BORDER, 0);
  lv_obj_set_style_border_width(sumBox, 1, 0);
  lv_obj_set_style_radius(sumBox, 14, 0);
  lv_obj_set_style_pad_all(sumBox, 18, 0);
  lv_obj_clear_flag(sumBox, LV_OBJ_FLAG_SCROLLABLE);

  wizLblSummary = lv_label_create(sumBox);
  lv_obj_set_width(wizLblSummary, 660);
  lv_label_set_long_mode(wizLblSummary, LV_LABEL_LONG_WRAP);
  lv_label_set_text(wizLblSummary, "");
  lv_obj_set_style_text_font(wizLblSummary, &fb_font_de_16, 0);
  lv_obj_set_style_text_color(wizLblSummary, COL_TEXT, 0);
  lv_obj_set_style_text_line_space(wizLblSummary, 8, 0);
  lv_obj_set_pos(wizLblSummary, 0, 0);

  lv_obj_t *w3Hint = lv_label_create(p3);
  lv_label_set_text(w3Hint, "Alle Einstellungen kannst du jederzeit über die Kachel „Einstellungen“ anpassen.");
  lv_obj_set_style_text_font(w3Hint, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(w3Hint, COL_MUTED, 0);
  lv_obj_set_pos(w3Hint, 0, 238);

  // Untere Navigationsleiste (Zurueck / Weiter / Starten)
  wizBtnBack = lv_btn_create(scrWizard);
  lv_obj_set_size(wizBtnBack, 210, 48);
  lv_obj_align(wizBtnBack, LV_ALIGN_BOTTOM_LEFT, 24, -14);
  lv_obj_set_style_bg_color(wizBtnBack, COL_BORDER, 0);
  lv_obj_set_style_radius(wizBtnBack, 12, 0);
  wizLblBack = lv_label_create(wizBtnBack);
  lv_label_set_text(wizLblBack, "Später einrichten");
  lv_obj_set_style_text_font(wizLblBack, &fb_font_de_16, 0);
  lv_obj_set_style_text_color(wizLblBack, COL_TEXT, 0);
  lv_obj_center(wizLblBack);
  lv_obj_add_event_cb(wizBtnBack, [](lv_event_t *) {
    closeInputEditor(false);
    closePowerModal();
  closeWifiScanModal();
    if (wizStep == 0) {
      cfg.setupDone = true;
      saveConfig();
      openHomeScreen();
    } else {
      applyWizardFieldsToConfig();
      saveConfig();
      showWizardStep(wizStep - 1);
    }
  }, LV_EVENT_CLICKED, nullptr);

  wizBtnNext = lv_btn_create(scrWizard);
  lv_obj_set_size(wizBtnNext, 230, 48);
  lv_obj_align(wizBtnNext, LV_ALIGN_BOTTOM_RIGHT, -24, -14);
  lv_obj_set_style_bg_color(wizBtnNext, COL_BLUE, 0);
  lv_obj_set_style_radius(wizBtnNext, 12, 0);
  wizLblNext = lv_label_create(wizBtnNext);
  lv_label_set_text(wizLblNext, "Weiter  " LV_SYMBOL_RIGHT);
  lv_obj_set_style_text_font(wizLblNext, &fb_font_de_16, 0);
  lv_obj_set_style_text_color(wizLblNext, COL_WHITE, 0);
  lv_obj_center(wizLblNext);
  lv_obj_add_event_cb(wizBtnNext, [](lv_event_t *) {
    closeInputEditor(false);
    closePowerModal();
  closeWifiScanModal();
    applyWizardFieldsToConfig();
    if (wizStep < 3) {
      saveConfig();
      showWizardStep(wizStep + 1);
    } else {
      cfg.setupDone = true;
      saveConfig();
      openHomeScreen();
      if (cfg.wifiSsid.length() > 0 && cfg.fbToken.length() > 0) {
        enqueueNetJob(NET_JOB_SILENT_RECONNECT, false);
      }
    }
  }, LV_EVENT_CLICKED, nullptr);
}

void openWizardScreen(uint8_t step) {
  activeScreen = SCR_WIZARD;
  syncConfigToWizardForm();
  showWizardStep(step);
  lv_scr_load(scrWizard);
}

// ============================================================
// NAVIGATION & UI-SYNC
// ============================================================
void openHomeScreen() {
  activeScreen = SCR_HOME;
  updateHomeStatusUI();
  lv_scr_load(scrHome);
}

void openDevicesScreen() {
  activeScreen = SCR_DEVICES;
  if (ddDeviceSort) {
    lv_dropdown_set_selected(ddDeviceSort, cfg.deviceSortMode <= 4 ? cfg.deviceSortMode : 0);
  }
  lv_scr_load(scrDevices);
  renderDevicesListUI();
  lastDevicesAutoRefreshMs = millis();
  if (cfg.fbToken.length() > 0) {
    enqueueNetJob(NET_JOB_FETCH_DEVICES, false);
  }
}

void openDeviceDetailScreen(int deviceId, const String &initialTitle) {
  selectedDeviceId = deviceId;
  activeScreen = SCR_DEVICE_DETAIL;
  if (imgDeviceCam) lv_obj_add_flag(imgDeviceCam, LV_OBJ_FLAG_HIDDEN);
  uiDeviceCamImg.clear();
  if (lblDetailTitle) lv_label_set_text(lblDetailTitle, initialTitle.c_str());
  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
    netState.detail = TerminalDeviceDetail();
    netState.detailError = "";
    netState.deviceCamReady = false;
    if (netState.deviceCamBuf) { free(netState.deviceCamBuf); netState.deviceCamBuf = nullptr; }
    xSemaphoreGive(netState.mtx);
  }
  lv_scr_load(scrDeviceDetail);
  renderDeviceDetailUI();
  enqueueNetJob(NET_JOB_FETCH_DEVICE_DETAIL, false, "", deviceId);
}

void openMaterialsScreen() {
  activeScreen = SCR_MATERIALS;
  lv_scr_load(scrMaterials);
  renderMaterialsListUI();
  if (cfg.fbToken.length() > 0) {
    if (materialFilterMode == MAT_FILTER_DRYING) {
      enqueueNetJob(NET_JOB_FETCH_DRYING, false);
    } else {
      enqueueNetJob(NET_JOB_FETCH_MATERIALS, false, "", materialFilterMode == MAT_FILTER_LOW ? 1 : 0);
    }
  }
}

void openMaterialUnitsScreen(int materialId, const String &initialTitle) {
  selectedMaterialId = materialId;
  activeScreen = SCR_MATERIAL_UNITS;
  if (lblMatUnitsTitle) lv_label_set_text(lblMatUnitsTitle, initialTitle.c_str());
  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
    netState.materialUnits = TerminalMaterialUnitsView();
    netState.materialUnitsError = "";
    xSemaphoreGive(netState.mtx);
  }
  lv_scr_load(scrMaterialUnits);
  renderMaterialUnitsUI();
  enqueueNetJob(NET_JOB_FETCH_MATERIAL_UNITS, false, "", materialId);
}

void openUnitDetailScreen(int unitId, const String &initialTitle, ActiveScreenId backTarget) {
  selectedUnitId = unitId;
  unitDetailBackTarget = backTarget;
  activeScreen = SCR_UNIT_DETAIL;
  closeUnitModal();
  if (lblUnitDetailTitle) lv_label_set_text(lblUnitDetailTitle, initialTitle.c_str());
  if (lblUnitActionFeedback) lv_label_set_text(lblUnitActionFeedback, "");
  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
    netState.unitDetail = TerminalUnitDetail();
    netState.unitDetailError = "";
    xSemaphoreGive(netState.mtx);
  }
  lv_scr_load(scrUnitDetail);
  renderUnitDetailUI();
  enqueueNetJob(NET_JOB_FETCH_UNIT_DETAIL, false, "", unitId);
}

void openOrdersScreen() {
  activeScreen = SCR_ORDERS;
  lv_scr_load(scrOrders);
  renderOrdersListUI();
  lastOrdersAutoRefreshMs = millis();
  if (cfg.fbToken.length() > 0) {
    enqueueNetJob(NET_JOB_FETCH_ORDERS, false, "", g_ordFilterArchived ? 1 : 0);
  }
}

void openOrderDetailScreen(int orderId, const String &initialTitle) {
  selectedOrderId = orderId;
  activeScreen = SCR_ORDER_DETAIL;
  if (imgOrderThumb) lv_obj_add_flag(imgOrderThumb, LV_OBJ_FLAG_HIDDEN);
  uiOrderThumbImg.clear();
  if (lblOrderDetailTitle) lv_label_set_text(lblOrderDetailTitle, initialTitle.c_str());
  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
    netState.orderDetail = TerminalOrderDetail();
    netState.orderDetailError = "";
    netState.orderThumbReady = false;
    if (netState.orderThumbBuf) { free(netState.orderThumbBuf); netState.orderThumbBuf = nullptr; }
    xSemaphoreGive(netState.mtx);
  }
  lv_scr_load(scrOrderDetail);
  renderOrderDetailUI();
  enqueueNetJob(NET_JOB_FETCH_ORDER_DETAIL, false, "", orderId);
}

void openNfcAssignScreen() {
  activeScreen = SCR_NFC_ASSIGN;
  lv_scr_load(scrNfcAssign);
  renderNfcAssignUI();
}

void showNfcToast(const String &msg, lv_color_t accentCol, uint32_t durationMs) {
  if (!nfcToastBox) {
    nfcToastBox = lv_obj_create(lv_layer_top());
    lv_obj_set_size(nfcToastBox, LV_SIZE_CONTENT, 44);
    lv_obj_align(nfcToastBox, LV_ALIGN_BOTTOM_MID, 0, -18);
    lv_obj_set_style_bg_color(nfcToastBox, lv_color_hex(0x0F172A), 0);
    lv_obj_set_style_bg_opa(nfcToastBox, LV_OPA_90, 0);
    lv_obj_set_style_border_width(nfcToastBox, 2, 0);
    lv_obj_set_style_radius(nfcToastBox, 22, 0);
    lv_obj_set_style_pad_hor(nfcToastBox, 20, 0);
    lv_obj_set_style_pad_ver(nfcToastBox, 8, 0);
    lv_obj_clear_flag(nfcToastBox, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(nfcToastBox, LV_OBJ_FLAG_SCROLLABLE);

    nfcToastLbl = lv_label_create(nfcToastBox);
    lv_obj_set_style_text_font(nfcToastLbl, &fb_font_de_16, 0);
    lv_obj_set_style_text_color(nfcToastLbl, COL_WHITE, 0);
    lv_obj_center(nfcToastLbl);
  }
  lv_obj_set_style_border_color(nfcToastBox, accentCol, 0);
  lv_label_set_text(nfcToastLbl, msg.c_str());
  lv_obj_clear_flag(nfcToastBox, LV_OBJ_FLAG_HIDDEN);
  lv_obj_move_foreground(nfcToastBox);
  nfcToastHideAtMs = millis() + durationMs;
}

void openNfcScreen() {
  activeScreen = SCR_NFC;
  updateNfcUI();
  lv_scr_load(scrNfc);
}

void openSettingsScreen(uint16_t tabIndex) {
  activeScreen = SCR_SETTINGS;
  syncConfigToSettingsForm();
  updateOtaUI();
  if (lblSettingsStatus) lv_label_set_text(lblSettingsStatus, "");
  if (settingsTabview) lv_tabview_set_act(settingsTabview, tabIndex, LV_ANIM_OFF);
  lv_scr_load(scrSettings);
}

void updateNfcUI() {
  bool ready = false;
  bool hasTag = false;
  bool onReader = false;
  uint32_t scans = 0;
  uint32_t lastMs = 0;
  String readerInfo;
  PN532TagInfo tag;

  if (!nfcState.mtx) return;
  if (xSemaphoreTake(nfcState.mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
    ready = nfcState.readerReady;
    hasTag = nfcState.hasTag;
    onReader = nfcState.cardOnReader;
    scans = nfcState.scanCount;
    lastMs = nfcState.lastScanMs;
    readerInfo = nfcState.readerInfo;
    tag = nfcState.lastTag;
    xSemaphoreGive(nfcState.mtx);
  }

  if (lblNfcBadge && pillNfc) {
    if (ready) {
      lv_label_set_text(lblNfcBadge, LV_SYMBOL_OK " NFC");
      lv_obj_set_style_bg_color(pillNfc, colPillGreenBg(), 0);
      lv_obj_set_style_border_color(pillNfc, COL_GREEN, 0);
      lv_obj_set_style_text_color(lblNfcBadge, COL_GREEN, 0);
    } else {
      lv_label_set_text(lblNfcBadge, LV_SYMBOL_WARNING " NFC");
      lv_obj_set_style_bg_color(pillNfc, colPillRedBg(), 0);
      lv_obj_set_style_border_color(pillNfc, COL_RED, 0);
      lv_obj_set_style_text_color(lblNfcBadge, COL_RED, 0);
    }
  }

  if (lblTileNfcSub) {
    lv_label_set_text(lblTileNfcSub, ready ? "PN532 bereit (UART2)" : "PN532 nicht gefunden");
  }

  if (lblNfcReaderInfo) {
    lv_label_set_text(lblNfcReaderInfo, readerInfo.c_str());
    lv_obj_set_style_text_color(lblNfcReaderInfo, ready ? COL_GREEN : COL_AMBER, 0);
  }

  if (boxNfcTag && lblNfcUid && lblNfcMeta && lblNfcExtra) {
    if (!hasTag) {
      lv_obj_set_style_border_color(boxNfcTag, COL_BORDER, 0);
      lv_obj_set_style_border_width(boxNfcTag, 1, 0);
      lv_label_set_text(lblNfcUid, ready ? "Bereit - beliebige NFC-Karte anhalten..." : "Warte auf PN532-Reader...");
      lv_obj_set_style_text_font(lblNfcUid, &fb_font_de_20, 0);
      lv_obj_set_style_text_color(lblNfcUid, COL_MUTED, 0);
    } else {
      bool highlight = onReader || ((millis() - lastMs) < 1800);
      lv_obj_set_style_border_color(boxNfcTag, highlight ? COL_GREEN : COL_BLUE, 0);
      lv_obj_set_style_border_width(boxNfcTag, highlight ? 2 : 1, 0);
      lv_label_set_text(lblNfcUid, ("UID:  " + tag.uidHex).c_str());
      lv_obj_set_style_text_font(lblNfcUid, &fb_font_de_28, 0);
      lv_obj_set_style_text_color(lblNfcUid, highlight ? COL_GREEN : COL_TEXT, 0);

      char metaBuf[128];
      snprintf(metaBuf, sizeof(metaBuf), "%s  |  %u Bytes  |  ATQA %04X  SAK %02X",
               tag.cardType.c_str(), (unsigned)tag.uidLen, (unsigned)tag.atqa, (unsigned)tag.sak);
      lv_label_set_text(lblNfcMeta, metaBuf);

      uint32_t ageSec = (millis() - lastMs) / 1000;
      String extra = "Scan #" + String(scans);
      extra += onReader ? "  (Karte liegt auf)" : ("  (vor " + String(ageSec) + "s)");
      extra += tag.ndefText.length() > 0 ? ("  |  NDEF: " + tag.ndefText) : "  |  NDEF: (leer)";
      lv_label_set_text(lblNfcExtra, extra.c_str());
    }
  }
}

void updateHomeStatusUI() {
  bool wifiOk = (WiFi.status() == WL_CONNECTED);
  bool backendOk = false;
  size_t devCount = 0;
  size_t onlineCount = 0;
  size_t printingCount = 0;
  uint32_t devUpdatedMs = 0;
  int matTotal = 0;
  int matLow = 0;
  int matDrying = 0;
  uint32_t matUpdatedMs = 0;
  size_t ordCount = 0;
  size_t ordOverdue = 0;
  uint32_t ordUpdatedMs = 0;

  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
    backendOk = netState.lastBackendOk;
    devCount = netState.devices.size();
    devUpdatedMs = netState.devicesUpdatedMs;
    matTotal = netState.materialsTotalCount;
    matLow = netState.materialsLowCount;
    matDrying = netState.materialsDryingCount;
    matUpdatedMs = netState.materialsUpdatedMs;
    ordCount = netState.orders.size();
    ordUpdatedMs = netState.ordersUpdatedMs;
    for (const auto &o : netState.orders) {
      if (o.isOverdue) ordOverdue++;
    }
    for (const auto &d : netState.devices) {
      if (d.isOnline) onlineCount++;
      if (d.liveStatus == "printing") printingCount++;
    }
    xSemaphoreGive(netState.mtx);
  }

  if (lblWifiBadge && pillWifi) {
    if (wifiOk) {
      String txt = LV_SYMBOL_WIFI " " + WiFi.localIP().toString();
      lv_label_set_text(lblWifiBadge, txt.c_str());
      lv_obj_set_style_bg_color(pillWifi, colPillGreenBg(), 0);
      lv_obj_set_style_border_color(pillWifi, COL_GREEN, 0);
      lv_obj_set_style_text_color(lblWifiBadge, COL_GREEN, 0);
    } else {
      lv_label_set_text(lblWifiBadge, LV_SYMBOL_WIFI " Getrennt");
      lv_obj_set_style_bg_color(pillWifi, colPillNeutBg(), 0);
      lv_obj_set_style_border_color(pillWifi, COL_BORDER, 0);
      lv_obj_set_style_text_color(lblWifiBadge, COL_MUTED, 0);
    }
  }

  if (lblBackendBadge && pillBackend) {
    if (cfg.fbToken.length() > 0 && backendOk) {
      lv_label_set_text(lblBackendBadge, LV_SYMBOL_OK " Gekoppelt");
      lv_obj_set_style_bg_color(pillBackend, colPillGreenBg(), 0);
      lv_obj_set_style_border_color(pillBackend, COL_GREEN, 0);
      lv_obj_set_style_text_color(lblBackendBadge, COL_GREEN, 0);
    } else if (cfg.fbToken.length() > 0) {
      lv_label_set_text(lblBackendBadge, LV_SYMBOL_HOME " Bereit");
      lv_obj_set_style_bg_color(pillBackend, colPillBlueBg(), 0);
      lv_obj_set_style_border_color(pillBackend, COL_BLUE, 0);
      lv_obj_set_style_text_color(lblBackendBadge, COL_TEXT, 0);
    } else {
      lv_label_set_text(lblBackendBadge, LV_SYMBOL_WARNING " Nicht gekoppelt");
      lv_obj_set_style_bg_color(pillBackend, colPillNeutBg(), 0);
      lv_obj_set_style_border_color(pillBackend, COL_BORDER, 0);
      lv_obj_set_style_text_color(lblBackendBadge, COL_AMBER, 0);
    }
  }

  if (lblTileDevicesSub) {
    if (cfg.fbToken.length() == 0) {
      lv_label_set_text(lblTileDevicesSub, "Zuerst in Einstellungen koppeln");
    } else if (devUpdatedMs > 0) {
      String s = String(devCount) + " Geräte  |  " + String(onlineCount) + " online";
      if (printingCount > 0) s += "  |  " + String(printingCount) + " druckt";
      lv_label_set_text(lblTileDevicesSub, s.c_str());
    } else {
      lv_label_set_text(lblTileDevicesSub, "Geräteliste & Live-Status");
    }
  }

  if (lblTileMaterialSub) {
    if (cfg.fbToken.length() == 0) {
      lv_label_set_text(lblTileMaterialSub, "Zuerst in Einstellungen koppeln");
      lv_obj_set_style_text_color(lblTileMaterialSub, COL_MUTED, 0);
    } else if (matDrying > 0) {
      String s = String(matDrying) + (matDrying == 1 ? " Spule trocknet!" : " Spulen trocknen!");
      if (matTotal > 0) s += "  (" + String(matTotal) + " Art.)";
      lv_label_set_text(lblTileMaterialSub, s.c_str());
      lv_obj_set_style_text_color(lblTileMaterialSub, COL_AMBER, 0);
    } else if (matUpdatedMs > 0) {
      String s = String(matTotal) + " Artikel";
      if (matLow > 0) s += "  |  " + String(matLow) + " knapp";
      lv_label_set_text(lblTileMaterialSub, s.c_str());
      lv_obj_set_style_text_color(lblTileMaterialSub, COL_MUTED, 0);
    } else {
      lv_label_set_text(lblTileMaterialSub, "Bestand, Spulen & NFC");
      lv_obj_set_style_text_color(lblTileMaterialSub, COL_MUTED, 0);
    }
  }

  if (lblTileOrdersSub) {
    if (cfg.fbToken.length() == 0) {
      lv_label_set_text(lblTileOrdersSub, "Erst koppeln");
      lv_obj_set_style_text_color(lblTileOrdersSub, COL_MUTED, 0);
    } else if (ordUpdatedMs > 0) {
      if (ordCount == 0) {
        lv_label_set_text(lblTileOrdersSub, "Keine Aufträge");
        lv_obj_set_style_text_color(lblTileOrdersSub, COL_MUTED, 0);
      } else {
        String s = String(ordCount) + (ordCount == 1 ? " Auftrag" : " Aufträge");
        if (ordOverdue > 0) {
          s += " (" + String(ordOverdue) + " überf.)";
          lv_obj_set_style_text_color(lblTileOrdersSub, COL_RED, 0);
        } else {
          lv_obj_set_style_text_color(lblTileOrdersSub, COL_AMBER, 0);
        }
        lv_label_set_text(lblTileOrdersSub, s.c_str());
      }
    } else {
      lv_label_set_text(lblTileOrdersSub, "Alle Aufträge");
      lv_obj_set_style_text_color(lblTileOrdersSub, COL_MUTED, 0);
    }
  }

  // Kachel "Offene ToDos" (Rüsten, Wartungen, Reparaturen)
  bool todosValid = false, todosHasCrit = false;
  int todosTotal = 0;
  if (xSemaphoreTake(netState.mtx, 0) == pdTRUE) {
    todosValid = netState.displayTodos.valid;
    todosTotal = netState.displayTodos.totalActiveCount;
    todosHasCrit = netState.displayTodos.hasCritical;
    xSemaphoreGive(netState.mtx);
  }
  if (badgeTileTodosAlert && lblTileTodosAlert) {
    if (todosValid && todosTotal > 0) {
      lv_obj_set_style_bg_color(badgeTileTodosAlert, todosHasCrit ? lv_color_hex(0xDC2626) : lv_color_hex(0xD97706), 0);
      String bTxt = String(LV_SYMBOL_WARNING " ") + String(todosTotal);
      lv_label_set_text(lblTileTodosAlert, bTxt.c_str());
      lv_obj_clear_flag(badgeTileTodosAlert, LV_OBJ_FLAG_HIDDEN);
    } else {
      lv_obj_add_flag(badgeTileTodosAlert, LV_OBJ_FLAG_HIDDEN);
    }
  }
  if (lblTileTodosSub) {
    if (cfg.fbToken.length() == 0) {
      lv_label_set_text(lblTileTodosSub, "Zuerst in Einstellungen koppeln");
      lv_obj_set_style_text_color(lblTileTodosSub, COL_MUTED, 0);
    } else if (!todosValid) {
      lv_label_set_text(lblTileTodosSub, "Rüsten, Wartung & Reparatur");
      lv_obj_set_style_text_color(lblTileTodosSub, COL_MUTED, 0);
    } else if (todosTotal == 0) {
      lv_label_set_text(lblTileTodosSub, "Alles erledigt");
      lv_obj_set_style_text_color(lblTileTodosSub, COL_GREEN, 0);
    } else {
      String ts = String(todosTotal) + (todosTotal == 1 ? " Aufgabe offen" : " Aufgaben offen");
      if (todosHasCrit) ts += " (dringend)";
      lv_label_set_text(lblTileTodosSub, ts.c_str());
      lv_obj_set_style_text_color(lblTileTodosSub, todosHasCrit ? COL_RED : COL_AMBER, 0);
    }
  }

  bool otaAvail = false;
  String otaVer;
  if (xSemaphoreTake(netState.mtx, 0) == pdTRUE) {
    otaAvail = netState.otaUpdateAvailable;
    otaVer = netState.otaLatestVersion;
    xSemaphoreGive(netState.mtx);
  }
  if (lblHomeFooter) {
    String f = cfg.fbTerminalName.length() > 0 ? cfg.fbTerminalName : "ForgeBase Terminal";
    f += "  |  FW v" TERMINAL_FW_VERSION "  |  " + buildForgeBaseUrl(cfg);
    if (otaAvail && otaVer.length() > 0) {
      f += "  |  Update v" + otaVer + "!";
    }
    lv_label_set_text(lblHomeFooter, f.c_str());
  }

  updateNfcUI();

  if (pillBackend && pillWifi && pillNfc) {
    lv_obj_update_layout(pillBackend);
    lv_obj_update_layout(pillWifi);
    lv_obj_update_layout(pillNfc);
    if (btnHomePower) {
      lv_obj_align_to(pillBackend, btnHomePower, LV_ALIGN_OUT_LEFT_MID, -12, 0);
    } else {
      lv_obj_align(pillBackend, LV_ALIGN_RIGHT_MID, 0, 0);
    }
    lv_obj_align_to(pillWifi, pillBackend, LV_ALIGN_OUT_LEFT_MID, -10, 0);
    lv_obj_align_to(pillNfc, pillWifi, LV_ALIGN_OUT_LEFT_MID, -10, 0);
  }
}

static void applyLvglTheme() {
  lv_disp_t *disp = lv_disp_get_default();
  if (!disp) return;
  lv_theme_t *th = lv_theme_default_init(disp, COL_BLUE, COL_GREEN, !cfg.lightMode, &fb_font_de_16);
  lv_disp_set_theme(disp, th);
}

static void ensureOtaOverlay() {
  if (otaOverlay) return;
  otaOverlay = lv_obj_create(lv_layer_top());
  lv_obj_set_size(otaOverlay, SCREEN_W, SCREEN_H);
  lv_obj_align(otaOverlay, LV_ALIGN_CENTER, 0, 0);
  lv_obj_set_style_bg_color(otaOverlay, lv_color_hex(0x050810), 0);
  lv_obj_set_style_bg_opa(otaOverlay, LV_OPA_COVER, 0);
  lv_obj_set_style_border_width(otaOverlay, 0, 0);
  lv_obj_set_style_radius(otaOverlay, 0, 0);
  lv_obj_set_style_pad_all(otaOverlay, 0, 0);
  lv_obj_add_flag(otaOverlay, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_clear_flag(otaOverlay, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *card = lv_obj_create(otaOverlay);
  lv_obj_set_size(card, 640, 290);
  lv_obj_center(card);
  lv_obj_set_style_bg_color(card, lv_color_hex(0x0F172A), 0);
  lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
  lv_obj_set_style_border_color(card, lv_color_hex(0x1E293B), 0);
  lv_obj_set_style_border_width(card, 2, 0);
  lv_obj_set_style_radius(card, 20, 0);
  lv_obj_set_style_pad_all(card, 28, 0);
  lv_obj_set_style_pad_row(card, 16, 0);
  lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_flex_align(card, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

  otaOverlayTitle = lv_label_create(card);
  lv_label_set_text(otaOverlayTitle, LV_SYMBOL_DOWNLOAD "  Firmware-Update");
  lv_obj_set_style_text_font(otaOverlayTitle, &fb_font_de_24, 0);
  lv_obj_set_style_text_color(otaOverlayTitle, lv_color_hex(0xF8FAFC), 0);

  otaOverlayPct = lv_label_create(card);
  lv_label_set_text(otaOverlayPct, "0 %");
  lv_obj_set_style_text_font(otaOverlayPct, &fb_font_de_28, 0);
  lv_obj_set_style_text_color(otaOverlayPct, lv_color_hex(0x38BDF8), 0);

  otaOverlayBar = lv_bar_create(card);
  lv_obj_set_size(otaOverlayBar, 560, 22);
  lv_bar_set_range(otaOverlayBar, 0, 100);
  lv_bar_set_value(otaOverlayBar, 0, LV_ANIM_OFF);
  lv_obj_set_style_bg_color(otaOverlayBar, lv_color_hex(0x1E293B), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(otaOverlayBar, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_style_radius(otaOverlayBar, 11, LV_PART_MAIN);
  lv_obj_set_style_bg_color(otaOverlayBar, lv_color_hex(0x2563EB), LV_PART_INDICATOR);
  lv_obj_set_style_bg_opa(otaOverlayBar, LV_OPA_COVER, LV_PART_INDICATOR);
  lv_obj_set_style_radius(otaOverlayBar, 11, LV_PART_INDICATOR);

  otaOverlayMsg = lv_label_create(card);
  lv_obj_set_width(otaOverlayMsg, 560);
  lv_label_set_long_mode(otaOverlayMsg, LV_LABEL_LONG_WRAP);
  lv_obj_set_style_text_align(otaOverlayMsg, LV_TEXT_ALIGN_CENTER, 0);
  lv_label_set_text(otaOverlayMsg, "Bereite Update vor...");
  lv_obj_set_style_text_font(otaOverlayMsg, &fb_font_de_16, 0);
  lv_obj_set_style_text_color(otaOverlayMsg, lv_color_hex(0x94A3B8), 0);

  lv_obj_t *lblWarn = lv_label_create(card);
  lv_label_set_text(lblWarn, LV_SYMBOL_WARNING "  Bitte Stromversorgung nicht trennen");
  lv_obj_set_style_text_font(lblWarn, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lblWarn, lv_color_hex(0x64748B), 0);

  lv_obj_add_flag(otaOverlay, LV_OBJ_FLAG_HIDDEN);
}

static void updateOtaUI() {
  bool busy = false;
  bool overlayVisible = false;
  bool avail = false;
  int pct = 0;
  String latest, notes, stText;
  StatusTone stTone = TONE_MUTED;
  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
    busy = netState.otaBusy;
    overlayVisible = netState.otaOverlayVisible;
    avail = netState.otaUpdateAvailable;
    pct = netState.otaProgressPct;
    latest = netState.otaLatestVersion;
    notes = netState.otaReleaseNotes;
    stText = netState.otaStatusText;
    stTone = netState.otaTone;
    xSemaphoreGive(netState.mtx);
  }
  if (lblOtaLatest) {
    String txt = "Neuestes GitHub-Release:  ";
    txt += latest.length() > 0 ? ("v" + latest) : "–";
    lv_label_set_text(lblOtaLatest, txt.c_str());
    lv_obj_set_style_text_color(lblOtaLatest, avail ? COL_GREEN : COL_MUTED, 0);
  }
  if (lblOtaStatus) {
    lv_label_set_text(lblOtaStatus, stText.c_str());
    lv_obj_set_style_text_color(lblOtaStatus, toneToColor(stTone), 0);
  }
  if (barOtaProgress) {
    lv_bar_set_value(barOtaProgress, pct, LV_ANIM_OFF);
  }
  if (lblOtaNotes && notes.length() > 0) {
    lv_label_set_text(lblOtaNotes, notes.c_str());
  }
  if (btnOtaCheck) {
    if (busy) lv_obj_add_state(btnOtaCheck, LV_STATE_DISABLED);
    else lv_obj_clear_state(btnOtaCheck, LV_STATE_DISABLED);
  }
  if (btnOtaInstall) {
    if (!busy && avail) lv_obj_clear_state(btnOtaInstall, LV_STATE_DISABLED);
    else lv_obj_add_state(btnOtaInstall, LV_STATE_DISABLED);
  }

  // Dunklen Vollbild-Update-Screen mit Ladebalken steuern
  if (overlayVisible) {
    ensureOtaOverlay();
    lastActivityMs = millis();
    if (otaOverlayTitle) {
      String title = latest.length() > 0
        ? (String(LV_SYMBOL_DOWNLOAD "  Update auf v") + latest)
        : String(LV_SYMBOL_DOWNLOAD "  Firmware-Update");
      lv_label_set_text(otaOverlayTitle, title.c_str());
    }
    if (otaOverlayPct) {
      String pStr = String(pct) + " %";
      lv_label_set_text(otaOverlayPct, pStr.c_str());
      lv_obj_set_style_text_color(
        otaOverlayPct,
        pct >= 100 ? lv_color_hex(0x10B981) : lv_color_hex(0x38BDF8),
        0
      );
    }
    if (otaOverlayBar) {
      lv_bar_set_value(otaOverlayBar, pct, LV_ANIM_OFF);
      lv_obj_set_style_bg_color(
        otaOverlayBar,
        pct >= 100 ? lv_color_hex(0x10B981) : lv_color_hex(0x2563EB),
        LV_PART_INDICATOR
      );
    }
    if (otaOverlayMsg) {
      lv_label_set_text(otaOverlayMsg, stText.c_str());
      lv_color_t msgCol = lv_color_hex(0xCBD5E1);
      if (stTone == TONE_GREEN) msgCol = lv_color_hex(0x10B981);
      else if (stTone == TONE_RED) msgCol = lv_color_hex(0xF87171);
      else if (stTone == TONE_AMBER) msgCol = lv_color_hex(0xFBBF24);
      lv_obj_set_style_text_color(otaOverlayMsg, msgCol, 0);
    }
    lv_obj_clear_flag(otaOverlay, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(otaOverlay);
  } else if (otaOverlay) {
    lv_obj_add_flag(otaOverlay, LV_OBJ_FLAG_HIDDEN);
  }
}

static void initDimmerOverlay() {
  g_dimLevel = pctToDimLevel(cfg.brightnessPct);
  g_rotate180 = cfg.rotate180;
}

// ============================================================
// THIN-CLIENT: FERTIGUNGS-TIMELINE & FERTIGUNGSLISTE (800x480)
// Alle Zeiten, Puffer, Ruhezeiten, Kaskaden & Aktionen kommen
// vollständig vorberechnet aus `GET /api/display/production`.
// ============================================================

static const lv_coord_t TL_DEV_COL_W   = 148;
static const lv_coord_t TL_ROW_H       = 54;
static const lv_coord_t TL_HEADER_H    = 28;
static const lv_coord_t TL_BAR_H       = 42;
static const lv_coord_t TL_PX_PER_HOUR = 42;
static const lv_coord_t TL_TOPBAR_H    = 50;
static const lv_coord_t TL_ALERT_H     = 32;

// Persistente Referenzen für beide Screens + geteiltes Touch-Detail-Modal
static lv_obj_t *contTlDevices       = nullptr;
static lv_obj_t *contTlTimeHeader    = nullptr;
static lv_obj_t *contTlTimeInner     = nullptr;
static lv_obj_t *contTlGrid          = nullptr;
static lv_obj_t *contTlGridInner     = nullptr;
static lv_obj_t *tlAlertBanner       = nullptr;
static lv_obj_t *tlAlertLabel        = nullptr;
static lv_obj_t *tlStatusPill        = nullptr;
static lv_obj_t *tlStatusLbl         = nullptr;
static lv_obj_t *tlNavAlertDot       = nullptr;
static lv_obj_t *tlNavProdAlertDot   = nullptr;

static lv_obj_t *contProdList        = nullptr;
static lv_obj_t *prodAlertBanner     = nullptr;
static lv_obj_t *prodAlertLabel      = nullptr;
static lv_obj_t *prodStatusPill      = nullptr;
static lv_obj_t *prodStatusLbl       = nullptr;
static lv_obj_t *prodNavAlertDot     = nullptr;
static lv_obj_t *prodNavTlAlertDot   = nullptr;
static lv_obj_t *prodFilterBtns[4]   = {nullptr, nullptr, nullptr, nullptr};
static lv_obj_t *prodFilterLbls[4]   = {nullptr, nullptr, nullptr, nullptr};

static lv_obj_t *displayJobModalOverlay = nullptr;
static lv_obj_t *displayCbLeveling      = nullptr;
static lv_obj_t *displayCbFlowCal       = nullptr;
static lv_obj_t *displayCbTimelapse     = nullptr;
static lv_obj_t *displayModalActionBtn  = nullptr;
static lv_obj_t *displayModalActionLbl  = nullptr;
static DisplayJobRow g_activeModalJob;
static bool g_displayModalBusy          = false;

static uint8_t g_prodFilterIdx          = 0; // 0=Alle, 1=Aktiv, 2=Bereit, 3=Verzögert
static String g_dismissedAlertJobId     = "";
static bool g_tlScrollSyncing           = false;
static bool g_tlInitialScrollDone       = false;

static lv_color_t displayVisualColor(const String &state) {
  if (state == "active")  return lv_color_hex(0x16A34A); // Grün
  if (state == "delayed" || state == "blocker") return lv_color_hex(0xDC2626); // Rot
  if (state == "shifted") return lv_color_hex(0xD97706); // Amber
  if (state == "external") return lv_color_hex(0x64748B); // Grau
  return lv_color_hex(0x2563EB); // Blau (planned/ready)
}

static lv_color_t displayDeviceDotColor(const String &status) {
  if (status == "online_idle" || status == "printing") return lv_color_hex(0x16A34A);
  if (status == "setup_required") return lv_color_hex(0xD97706);
  if (status == "error") return lv_color_hex(0xDC2626);
  return lv_color_hex(0x64748B);
}

static String displayFmtDurMin(int mins) {
  if (mins <= 0) return "-";
  int h = mins / 60;
  int m = mins % 60;
  if (h > 0) return String(h) + "h " + String(m) + "m";
  return String(m) + "m";
}

static void parseDisplayJobObj(JsonObject obj, DisplayJobRow &j) {
  j.id                = String(obj["id"] | "");
  j.orderId           = obj["orderId"] | 0;
  j.fileId            = String(obj["fileId"] | "");
  j.orderNumber       = toLvglText(obj["orderNumber"] | "");
  j.title             = toLvglText(obj["title"] | "Platte");
  j.deviceId          = obj["deviceId"] | 0;
  j.deviceName        = toLvglText(obj["deviceName"] | "");
  j.isExternal        = obj["isExternal"] | false;
  j.startMs           = obj["startMs"] | (int64_t)0;
  j.endMs             = obj["endMs"] | (int64_t)0;
  j.etaLabel          = toLvglText(obj["etaLabel"] | "");
  j.progressPercent   = obj["progressPercent"] | 0;
  j.visualState       = String(obj["visualState"] | "planned");
  j.autoShifted       = obj["autoShifted"] | false;
  j.shiftedByMinutes  = obj["shiftedByMinutes"] | 0;
  j.isStartDelayed    = obj["isStartDelayed"] | false;
  j.startDelayMinutes = obj["startDelayMinutes"] | 0;
  j.setupMinutes      = obj["setupMinutes"] | 0;
  j.durationMinutes   = obj["durationMinutes"] | 0;
  j.weightGrams       = obj["weightGrams"] | 0.0f;
  j.availableAction   = String(obj["availableAction"] | "none");
  j.filterBucket      = String(obj["filterBucket"] | "ready");
  j.hasCamera         = obj["hasCamera"] | false;
  JsonObject caps     = obj["startCapabilities"].as<JsonObject>();
  if (!caps.isNull()) {
    j.capLeveling  = caps["leveling"] | false;
    j.capFlowCal   = caps["flowCalibration"] | false;
    j.capTimelapse = caps["timelapse"] | false;
  }
  j.warnings.clear();
  JsonArray wArr = obj["warnings"].as<JsonArray>();
  for (JsonVariant wv : wArr) {
    String ws = toLvglText(wv.as<const char *>() ? wv.as<const char *>() : "");
    if (ws.length() > 0) j.warnings.push_back(ws);
  }
}

static void parseDisplayProductionDoc(JsonObject root, DisplayProductionState &out) {
  out.valid         = true;
  out.serverTimeMs  = root["serverTimeMs"] | (int64_t)0;
  out.windowStartMs = root["windowStartMs"] | (int64_t)0;
  out.windowEndMs   = root["windowEndMs"] | (int64_t)0;
  out.error         = "";
  out.updatedMs     = millis();
  out.hasActiveJob  = false;

  out.restBlocks.clear();
  for (JsonObject rb : root["restBlocks"].as<JsonArray>()) {
    DisplayRestBlock b;
    b.startMs = rb["startMs"] | (int64_t)0;
    b.endMs   = rb["endMs"] | (int64_t)0;
    if (b.endMs > b.startMs) out.restBlocks.push_back(b);
  }

  out.devices.clear();
  for (JsonObject dObj : root["devices"].as<JsonArray>()) {
    DisplayDeviceRow d;
    d.id          = dObj["id"] | 0;
    d.name        = toLvglText(dObj["name"] | "Gerät");
    d.category    = toLvglText(dObj["category"] | "");
    d.status      = String(dObj["status"] | "offline");
    d.statusLabel = toLvglText(dObj["statusLabel"] | "Offline");
    d.activeJobId = String(dObj["activeJobId"] | "");
    d.hasCamera   = dObj["hasCamera"] | false;
    JsonObject caps = dObj["startCapabilities"].as<JsonObject>();
    if (!caps.isNull()) {
      d.capLeveling  = caps["leveling"] | false;
      d.capFlowCal   = caps["flowCalibration"] | false;
      d.capTimelapse = caps["timelapse"] | false;
    }
    if (d.status == "printing") out.hasActiveJob = true;
    out.devices.push_back(d);
  }

  out.timelineJobs.clear();
  for (JsonObject jObj : root["timelineJobs"].as<JsonArray>()) {
    DisplayJobRow j;
    parseDisplayJobObj(jObj, j);
    if (j.visualState == "active") out.hasActiveJob = true;
    out.timelineJobs.push_back(j);
  }

  out.productionList.clear();
  for (JsonObject jObj : root["productionList"].as<JsonArray>()) {
    DisplayJobRow j;
    parseDisplayJobObj(jObj, j);
    if (j.visualState == "active") out.hasActiveJob = true;
    out.productionList.push_back(j);
  }

  out.alerts.clear();
  for (JsonObject aObj : root["alerts"].as<JsonArray>()) {
    DisplayAlertRow a;
    a.jobId       = String(aObj["jobId"] | "");
    a.orderNumber = toLvglText(aObj["orderNumber"] | "");
    a.deviceName  = toLvglText(aObj["deviceName"] | "");
    a.severity    = String(aObj["severity"] | "warning");
    a.type        = String(aObj["type"] | "");
    a.message     = toLvglText(aObj["message"] | "");
    out.alerts.push_back(a);
  }
}

static void workerFetchDisplayProduction(const TerminalConfig &c) {
  auto fail = [&](const String &errMsg) {
    if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
      netState.displayProd.error = errMsg;
      netState.lastBackendOk = false;
      netState.displayProdReady = true;
      netState.dirty = true;
      xSemaphoreGive(netState.mtx);
    }
  };
  if (c.fbToken.length() == 0) { fail("Nicht gekoppelt"); return; }
  if (!workerConnectWifi(c, false, false)) { fail("Offline (WLAN)"); return; }

  int code = -1;
  String body;
  if (!workerHttpRequest(c, false, buildForgeBaseUrl(c) + "/api/display/production", c.fbToken, "", code, body, 12000)) {
    fail("Offline");
    return;
  }
  if (code != 200) {
    fail(code < 0 ? "Offline" : ("HTTP " + String(code)));
    return;
  }

  JsonDocument doc;
  if (deserializeJson(doc, body) != DeserializationError::Ok) {
    fail("JSON-Fehler");
    return;
  }

  DisplayProductionState nextState;
  parseDisplayProductionDoc(doc.as<JsonObject>(), nextState);
  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
    netState.displayProd = nextState;
    netState.lastBackendOk = true;
    netState.displayProdReady = true;
    netState.dirty = true;
    xSemaphoreGive(netState.mtx);
  }
}

// payload format for start: "<jobId>|<0/1>|<0/1>|<0/1>" (leveling, flowCal, timelapse)
static void workerDisplayJobAction(const TerminalConfig &c, bool isStart, const String &payload) {
  auto finish = [&](bool ok, const String &msg, const DisplayProductionState *optProd) {
    if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
      netState.displayActionOk = ok;
      netState.displayActionMsg = msg;
      netState.displayActionReady = true;
      if (optProd && optProd->valid) {
        netState.displayProd = *optProd;
        netState.displayProdReady = true;
      }
      netState.dirty = true;
      xSemaphoreGive(netState.mtx);
    }
  };

  if (c.fbToken.length() == 0) { finish(false, "Terminal nicht gekoppelt.", nullptr); return; }
  if (!workerConnectWifi(c, false, false)) { finish(false, "Kein WLAN.", nullptr); return; }

  String jobId = payload;
  bool lev = false, flow = false, tl = false;
  if (isStart) {
    int p1 = payload.indexOf('|');
    if (p1 > 0) {
      jobId = payload.substring(0, p1);
      String flags = payload.substring(p1 + 1);
      if (flags.length() >= 5) {
        lev  = (flags.charAt(0) == '1');
        flow = (flags.charAt(2) == '1');
        tl   = (flags.charAt(4) == '1');
      }
    }
  }

  String url = buildForgeBaseUrl(c) + "/api/display/jobs/" + jobId + (isStart ? "/start" : "/setup");
  String reqBody = "";
  if (isStart) {
    JsonDocument reqDoc;
    reqDoc["leveling_before_print"] = lev;
    reqDoc["flow_calibration"] = flow;
    reqDoc["timelapse"] = tl;
    serializeJson(reqDoc, reqBody);
  }

  int code = -1;
  String body;
  if (!workerHttpRequest(c, true, url, c.fbToken, reqBody, code, body, isStart ? 60000 : 10000)) {
    finish(false, "Verbindung fehlgeschlagen.", nullptr);
    return;
  }

  JsonDocument respDoc;
  bool jsonOk = (deserializeJson(respDoc, body) == DeserializationError::Ok);
  if (code != 200) {
    String fallbackMsg = "HTTP " + String(code);
    String errMsg = fallbackMsg;
    if (jsonOk) {
      const char *det = respDoc["detail"].as<const char *>();
      const char *msg = respDoc["message"].as<const char *>();
      if (det && det[0] != '\0') errMsg = String(det);
      else if (msg && msg[0] != '\0') errMsg = String(msg);
    }
    finish(false, toLvglText(errMsg), nullptr);
    return;
  }

  String okMsg = jsonOk ? String(respDoc["message"] | (isStart ? "Druck gestartet." : "Bitte rüsten.")) : "OK";
  DisplayProductionState updatedProd;
  bool hasProd = false;
  if (jsonOk && respDoc["production"].is<JsonObject>()) {
    parseDisplayProductionDoc(respDoc["production"].as<JsonObject>(), updatedProd);
    hasProd = true;
  }
  finish(true, toLvglText(okMsg), hasProd ? &updatedProd : nullptr);
}

static bool copyDisplayProductionSnapshot(DisplayProductionState &out) {
  if (!netState.mtx || xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(60)) != pdTRUE) return false;
  out = netState.displayProd;
  xSemaphoreGive(netState.mtx);
  return true;
}

static bool findDisplayJobById(const DisplayProductionState &st, const String &jobId, DisplayJobRow &out) {
  for (const auto &j : st.timelineJobs) {
    if (j.id == jobId) { out = j; return true; }
  }
  for (const auto &j : st.productionList) {
    if (j.id == jobId) { out = j; return true; }
  }
  return false;
}

static void closeDisplayJobModal() {
  g_displayModalBusy = false;
  displayCbLeveling = nullptr;
  displayCbFlowCal = nullptr;
  displayCbTimelapse = nullptr;
  displayModalActionBtn = nullptr;
  displayModalActionLbl = nullptr;
  if (displayJobModalOverlay) {
    lv_obj_del(displayJobModalOverlay);
    displayJobModalOverlay = nullptr;
  }
}

static void openDisplayJobModal(const DisplayJobRow &job) {
  closeDisplayJobModal();
  g_activeModalJob = job;
  g_displayModalBusy = false;

  lv_obj_t *scr = lv_scr_act();
  if (!scr) return;

  displayJobModalOverlay = lv_obj_create(scr);
  lv_obj_set_size(displayJobModalOverlay, SCREEN_W, SCREEN_H);
  lv_obj_align(displayJobModalOverlay, LV_ALIGN_CENTER, 0, 0);
  lv_obj_set_style_bg_color(displayJobModalOverlay, lv_color_hex(0x020617), 0);
  lv_obj_set_style_bg_opa(displayJobModalOverlay, LV_OPA_70, 0);
  lv_obj_set_style_border_width(displayJobModalOverlay, 0, 0);
  lv_obj_set_style_radius(displayJobModalOverlay, 0, 0);
  lv_obj_clear_flag(displayJobModalOverlay, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *card = lv_obj_create(displayJobModalOverlay);
  lv_obj_set_size(card, 620, LV_SIZE_CONTENT);
  lv_obj_set_style_max_height(card, SCREEN_H - 28, 0);
  lv_obj_align(card, LV_ALIGN_CENTER, 0, 0);
  lv_obj_set_style_bg_color(card, COL_CARD, 0);
  lv_obj_set_style_border_color(card, displayVisualColor(job.visualState), 0);
  lv_obj_set_style_border_width(card, 2, 0);
  lv_obj_set_style_radius(card, 16, 0);
  lv_obj_set_style_pad_all(card, 18, 0);
  lv_obj_set_style_pad_row(card, 10, 0);
  lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_scroll_dir(card, LV_DIR_VER);

  // Kopfzeile
  lv_obj_t *lblHead = lv_label_create(card);
  String headTxt = job.orderNumber + "  ·  " + job.title;
  lv_label_set_text(lblHead, headTxt.c_str());
  lv_label_set_long_mode(lblHead, LV_LABEL_LONG_DOT);
  lv_obj_set_width(lblHead, 580);
  lv_obj_set_style_text_font(lblHead, &fb_font_de_20, 0);
  lv_obj_set_style_text_color(lblHead, COL_TEXT, 0);

  // Meta-Zeile
  lv_obj_t *lblMeta = lv_label_create(card);
  String metaTxt = job.deviceName + "  ·  " + job.etaLabel +
                   "  ·  " + displayFmtDurMin(job.durationMinutes);
  if (job.setupMinutes > 0) metaTxt += "  ·  Rüst: " + String(job.setupMinutes) + "m";
  if (job.weightGrams > 0.1f) metaTxt += "  ·  " + String(job.weightGrams, 1) + " g";
  lv_label_set_text(lblMeta, metaTxt.c_str());
  lv_obj_set_width(lblMeta, 580);
  lv_obj_set_style_text_font(lblMeta, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lblMeta, COL_MUTED, 0);

  if (job.visualState == "active" && job.progressPercent >= 0) {
    lv_obj_t *bar = lv_bar_create(card);
    lv_obj_set_size(bar, 580, 12);
    lv_bar_set_range(bar, 0, 100);
    lv_bar_set_value(bar, job.progressPercent, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(bar, COL_BORDER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(bar, lv_color_hex(0x16A34A), LV_PART_INDICATOR);
    lv_obj_set_style_radius(bar, 6, LV_PART_MAIN);
    lv_obj_set_style_radius(bar, 6, LV_PART_INDICATOR);
  }

  // Warnungen (kurz, ohne Dopplungen)
  if (!job.warnings.empty()) {
    lv_obj_t *warnBox = lv_obj_create(card);
    lv_obj_set_size(warnBox, 580, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(warnBox, job.isStartDelayed ? lv_color_hex(0xDC2626) : lv_color_hex(0xD97706), 0);
    lv_obj_set_style_bg_opa(warnBox, LV_OPA_20, 0);
    lv_obj_set_style_border_color(warnBox, job.isStartDelayed ? lv_color_hex(0xDC2626) : lv_color_hex(0xD97706), 0);
    lv_obj_set_style_border_width(warnBox, 1, 0);
    lv_obj_set_style_radius(warnBox, 10, 0);
    lv_obj_set_style_pad_all(warnBox, 10, 0);
    lv_obj_clear_flag(warnBox, LV_OBJ_FLAG_SCROLLABLE);
    String wJoined = "";
    for (size_t i = 0; i < job.warnings.size(); i++) {
      if (i > 0) wJoined += "\n";
      wJoined += LV_SYMBOL_WARNING "  " + job.warnings[i];
    }
    lv_obj_t *lw = lv_label_create(warnBox);
    lv_label_set_text(lw, wJoined.c_str());
    lv_obj_set_width(lw, 556);
    lv_obj_set_style_text_font(lw, &fb_font_de_14, 0);
    lv_obj_set_style_text_color(lw, job.isStartDelayed ? COL_RED : COL_AMBER, 0);
  }

  // Start-Optionen (alle standardmäßig AUS, streng nach startCapabilities)
  if (job.availableAction == "start") {
    lv_obj_t *optsLbl = lv_label_create(card);
    lv_label_set_text(optsLbl, "Start-Optionen (optional, Standard: Aus):");
    lv_obj_set_style_text_font(optsLbl, &fb_font_de_12, 0);
    lv_obj_set_style_text_color(optsLbl, COL_MUTED, 0);

    if (job.capLeveling) {
      displayCbLeveling = lv_checkbox_create(card);
      lv_checkbox_set_text(displayCbLeveling, "  Bett-Leveling vor dem Druck");
      lv_obj_set_style_text_font(displayCbLeveling, &fb_font_de_14, 0);
      lv_obj_set_style_text_color(displayCbLeveling, COL_TEXT, 0);
    }
    if (job.capFlowCal) {
      displayCbFlowCal = lv_checkbox_create(card);
      lv_checkbox_set_text(displayCbFlowCal, "  Flow-Kalibrierung");
      lv_obj_set_style_text_font(displayCbFlowCal, &fb_font_de_14, 0);
      lv_obj_set_style_text_color(displayCbFlowCal, COL_TEXT, 0);
    }
    if (job.capTimelapse) {
      displayCbTimelapse = lv_checkbox_create(card);
      lv_checkbox_set_text(displayCbTimelapse, "  Timelapse aufnehmen");
      lv_obj_set_style_text_font(displayCbTimelapse, &fb_font_de_14, 0);
      lv_obj_set_style_text_color(displayCbTimelapse, COL_TEXT, 0);
    } else if (job.hasCamera) {
      lv_obj_t *cbDis = lv_checkbox_create(card);
      lv_checkbox_set_text(cbDis, "  Timelapse (über LAN-API nicht steuerbar)");
      lv_obj_add_state(cbDis, LV_STATE_DISABLED);
      lv_obj_set_style_text_font(cbDis, &fb_font_de_12, 0);
      lv_obj_set_style_text_color(cbDis, COL_MUTED, 0);
    }
  }

  // Footer-Buttons (Touch-freundlich >= 48px)
  lv_obj_t *btnRow = lv_obj_create(card);
  lv_obj_set_size(btnRow, 580, 52);
  lv_obj_set_style_bg_opa(btnRow, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(btnRow, 0, 0);
  lv_obj_set_style_pad_all(btnRow, 0, 0);
  lv_obj_set_style_pad_column(btnRow, 12, 0);
  lv_obj_set_flex_flow(btnRow, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(btnRow, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_clear_flag(btnRow, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *btnClose = lv_btn_create(btnRow);
  lv_obj_set_size(btnClose, 160, 48);
  lv_obj_set_style_bg_color(btnClose, COL_CARD_DARK, 0);
  lv_obj_set_style_border_color(btnClose, COL_BORDER, 0);
  lv_obj_set_style_border_width(btnClose, 1, 0);
  lv_obj_set_style_radius(btnClose, 12, 0);
  lv_obj_t *lClose = lv_label_create(btnClose);
  lv_label_set_text(lClose, "Schließen");
  lv_obj_set_style_text_font(lClose, &fb_font_de_16, 0);
  lv_obj_set_style_text_color(lClose, COL_TEXT, 0);
  lv_obj_center(lClose);
  lv_obj_add_event_cb(btnClose, [](lv_event_t *) {
    if (!g_displayModalBusy) closeDisplayJobModal();
  }, LV_EVENT_CLICKED, nullptr);

  if (job.availableAction == "start" || job.availableAction == "setup") {
    bool isStart = (job.availableAction == "start");
    displayModalActionBtn = lv_btn_create(btnRow);
    lv_obj_set_size(displayModalActionBtn, isStart ? 240 : 180, 48);
    lv_obj_set_style_bg_color(displayModalActionBtn, isStart ? COL_BLUE : lv_color_hex(0xD97706), 0);
    lv_obj_set_style_radius(displayModalActionBtn, 12, 0);
    displayModalActionLbl = lv_label_create(displayModalActionBtn);
    lv_label_set_text(displayModalActionLbl, isStart ? LV_SYMBOL_PLAY "  Druck jetzt starten" : LV_SYMBOL_SETTINGS "  Rüsten");
    lv_obj_set_style_text_font(displayModalActionLbl, &fb_font_de_16, 0);
    lv_obj_set_style_text_color(displayModalActionLbl, COL_WHITE, 0);
    lv_obj_center(displayModalActionLbl);
    lv_obj_add_event_cb(displayModalActionBtn, [](lv_event_t *) {
      if (g_displayModalBusy) return;
      g_displayModalBusy = true;
      if (displayModalActionBtn) lv_obj_add_state(displayModalActionBtn, LV_STATE_DISABLED);
      if (displayModalActionLbl) lv_label_set_text(displayModalActionLbl, "Sende...");
      if (g_activeModalJob.availableAction == "start") {
        bool lev  = displayCbLeveling  && lv_obj_has_state(displayCbLeveling, LV_STATE_CHECKED);
        bool flow = displayCbFlowCal   && lv_obj_has_state(displayCbFlowCal, LV_STATE_CHECKED);
        bool tl   = displayCbTimelapse && lv_obj_has_state(displayCbTimelapse, LV_STATE_CHECKED);
        String payload = g_activeModalJob.id + "|" + (lev ? "1" : "0") + "|" + (flow ? "1" : "0") + "|" + (tl ? "1" : "0");
        enqueueNetJob(NET_JOB_DISPLAY_START_JOB, false, payload);
      } else {
        enqueueNetJob(NET_JOB_DISPLAY_SETUP_JOB, false, g_activeModalJob.id);
      }
    }, LV_EVENT_CLICKED, nullptr);
  }
}

static void updateAlertBannerForScreen(lv_obj_t *banner, lv_obj_t *lbl, const DisplayProductionState &st) {
  if (!banner || !lbl) return;
  const DisplayAlertRow *activeAlert = nullptr;
  for (const auto &a : st.alerts) {
    if (a.severity == "critical" && a.jobId != g_dismissedAlertJobId) { activeAlert = &a; break; }
  }
  if (!activeAlert) {
    for (const auto &a : st.alerts) {
      if (a.jobId != g_dismissedAlertJobId) { activeAlert = &a; break; }
    }
  }
  if (!activeAlert) {
    lv_obj_add_flag(banner, LV_OBJ_FLAG_HIDDEN);
    return;
  }
  bool isCrit = (activeAlert->severity == "critical");
  lv_obj_set_style_bg_color(banner, isCrit ? lv_color_hex(0xDC2626) : lv_color_hex(0xD97706), 0);
  String txt = String(LV_SYMBOL_WARNING "  ") + activeAlert->orderNumber + ": " + activeAlert->message;
  lv_label_set_text(lbl, txt.c_str());
  lv_obj_clear_flag(banner, LV_OBJ_FLAG_HIDDEN);
}

static void updateDisplayAlertBadges() {
  DisplayProductionState st;
  copyDisplayProductionSnapshot(st);
  bool hasAlert = !st.alerts.empty();
  auto setDot = [&](lv_obj_t *d) {
    if (!d) return;
    if (hasAlert) lv_obj_clear_flag(d, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(d, LV_OBJ_FLAG_HIDDEN);
  };
  setDot(dotTileTimelineAlert);
  setDot(tlNavAlertDot);
  setDot(tlNavProdAlertDot);
  setDot(prodNavAlertDot);
  setDot(prodNavTlAlertDot);
  if (lblTileTimelineSub) {
    if (!st.valid) lv_label_set_text(lblTileTimelineSub, "Fertigungsplan & Liste");
    else if (hasAlert) lv_label_set_text(lblTileTimelineSub, (String(st.alerts.size()) + " Alarm(e) aktiv").c_str());
    else lv_label_set_text(lblTileTimelineSub, (String(st.productionList.size()) + " Jobs · Plan & Liste").c_str());
  }
  updateAlertBannerForScreen(tlAlertBanner, tlAlertLabel, st);
  updateAlertBannerForScreen(prodAlertBanner, prodAlertLabel, st);

  bool isOnline = st.error.length() == 0 && st.valid;
  auto setPill = [&](lv_obj_t *pill, lv_obj_t *lbl) {
    if (!pill || !lbl) return;
    if (!st.valid && st.error.length() == 0) {
      lv_label_set_text(lbl, "Lade...");
      lv_obj_set_style_bg_color(pill, COL_SLATE, 0);
    } else if (isOnline) {
      lv_label_set_text(lbl, "Online");
      lv_obj_set_style_bg_color(pill, lv_color_hex(0x16A34A), 0);
    } else {
      lv_label_set_text(lbl, "Offline");
      lv_obj_set_style_bg_color(pill, lv_color_hex(0xDC2626), 0);
    }
  };
  setPill(tlStatusPill, tlStatusLbl);
  setPill(prodStatusPill, prodStatusLbl);
}

static void createDisplayAlertBanner(lv_obj_t *parent, lv_obj_t **outBanner, lv_obj_t **outLabel) {
  lv_obj_t *b = lv_obj_create(parent);
  lv_obj_set_size(b, SCREEN_W - 16, TL_ALERT_H);
  lv_obj_align(b, LV_ALIGN_TOP_MID, 0, TL_TOPBAR_H + 4);
  lv_obj_set_style_bg_color(b, lv_color_hex(0xDC2626), 0);
  lv_obj_set_style_border_width(b, 0, 0);
  lv_obj_set_style_radius(b, 8, 0);
  lv_obj_set_style_pad_hor(b, 12, 0);
  lv_obj_set_style_pad_ver(b, 2, 0);
  lv_obj_clear_flag(b, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_flag(b, LV_OBJ_FLAG_HIDDEN);

  lv_obj_t *lbl = lv_label_create(b);
  lv_obj_set_style_text_font(lbl, &fb_font_de_12, 0);
  lv_obj_set_style_text_color(lbl, COL_WHITE, 0);
  lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
  lv_obj_set_width(lbl, SCREEN_W - 84);
  lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 0, 0);

  // Klick auf Banner springt direkt zum betroffenen Job-Modal
  lv_obj_add_event_cb(b, [](lv_event_t *) {
    DisplayProductionState st;
    if (!copyDisplayProductionSnapshot(st) || st.alerts.empty()) return;
    String targetId = "";
    for (const auto &a : st.alerts) {
      if (a.severity == "critical" && a.jobId != g_dismissedAlertJobId) { targetId = a.jobId; break; }
    }
    if (targetId.length() == 0) targetId = st.alerts[0].jobId;
    DisplayJobRow j;
    if (findDisplayJobById(st, targetId, j)) openDisplayJobModal(j);
  }, LV_EVENT_CLICKED, nullptr);

  lv_obj_t *btnX = lv_btn_create(b);
  lv_obj_set_size(btnX, 28, 24);
  lv_obj_align(btnX, LV_ALIGN_RIGHT_MID, 4, 0);
  lv_obj_set_style_bg_opa(btnX, LV_OPA_30, 0);
  lv_obj_set_style_bg_color(btnX, lv_color_hex(0x000000), 0);
  lv_obj_set_style_radius(btnX, 6, 0);
  lv_obj_set_style_shadow_width(btnX, 0, 0);
  lv_obj_t *lx = lv_label_create(btnX);
  lv_label_set_text(lx, LV_SYMBOL_CLOSE);
  lv_obj_set_style_text_font(lx, &fb_font_de_12, 0);
  lv_obj_set_style_text_color(lx, COL_WHITE, 0);
  lv_obj_center(lx);
  lv_obj_add_event_cb(btnX, [](lv_event_t *) {
    DisplayProductionState st;
    if (!copyDisplayProductionSnapshot(st) || st.alerts.empty()) return;
    String shownId = "";
    for (const auto &a : st.alerts) {
      if (a.severity == "critical" && a.jobId != g_dismissedAlertJobId) { shownId = a.jobId; break; }
    }
    if (shownId.length() == 0) {
      for (const auto &a : st.alerts) {
        if (a.jobId != g_dismissedAlertJobId) { shownId = a.jobId; break; }
      }
    }
    if (shownId.length() > 0) {
      g_dismissedAlertJobId = shownId;
      updateDisplayAlertBadges();
    }
  }, LV_EVENT_CLICKED, nullptr);

  *outBanner = b;
  *outLabel = lbl;
}

static void createDisplayNavTopbar(
    lv_obj_t *parent,
    bool isTimelineActive,
    lv_obj_t **outTlDot,
    lv_obj_t **outProdDot,
    lv_obj_t **outStatusPill,
    lv_obj_t **outStatusLbl,
    bool includeNowBtn) {
  lv_obj_t *bar = lv_obj_create(parent);
  lv_obj_set_size(bar, SCREEN_W, TL_TOPBAR_H);
  lv_obj_align(bar, LV_ALIGN_TOP_MID, 0, 0);
  lv_obj_set_style_bg_color(bar, COL_CARD_DARK, 0);
  lv_obj_set_style_border_color(bar, COL_BORDER, 0);
  lv_obj_set_style_border_width(bar, 1, 0);
  lv_obj_set_style_border_side(bar, LV_BORDER_SIDE_BOTTOM, 0);
  lv_obj_set_style_radius(bar, 0, 0);
  lv_obj_set_style_pad_hor(bar, 10, 0);
  lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *btnBack = lv_btn_create(bar);
  lv_obj_set_size(btnBack, 76, 36);
  lv_obj_align(btnBack, LV_ALIGN_LEFT_MID, 0, 0);
  lv_obj_set_style_bg_color(btnBack, COL_CARD, 0);
  lv_obj_set_style_border_color(btnBack, COL_BORDER, 0);
  lv_obj_set_style_border_width(btnBack, 1, 0);
  lv_obj_set_style_radius(btnBack, 8, 0);
  lv_obj_set_style_shadow_width(btnBack, 0, 0);
  lv_obj_t *lb = lv_label_create(btnBack);
  lv_label_set_text(lb, LV_SYMBOL_LEFT " Home");
  lv_obj_set_style_text_font(lb, &fb_font_de_12, 0);
  lv_obj_set_style_text_color(lb, COL_TEXT, 0);
  lv_obj_center(lb);
  lv_obj_add_event_cb(btnBack, [](lv_event_t *) { openHomeScreen(); }, LV_EVENT_CLICKED, nullptr);

  // Switcher: Timeline | Fertigungsliste
  lv_obj_t *btnTl = lv_btn_create(bar);
  lv_obj_set_size(btnTl, 120, 36);
  lv_obj_align(btnTl, LV_ALIGN_LEFT_MID, 86, 0);
  lv_obj_set_style_bg_color(btnTl, isTimelineActive ? COL_BLUE : COL_CARD, 0);
  lv_obj_set_style_border_color(btnTl, isTimelineActive ? COL_BLUE : COL_BORDER, 0);
  lv_obj_set_style_border_width(btnTl, 1, 0);
  lv_obj_set_style_radius(btnTl, 8, 0);
  lv_obj_set_style_shadow_width(btnTl, 0, 0);
  lv_obj_t *ltl = lv_label_create(btnTl);
  lv_label_set_text(ltl, "Timeline");
  lv_obj_set_style_text_font(ltl, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(ltl, isTimelineActive ? COL_WHITE : COL_TEXT, 0);
  lv_obj_center(ltl);
  lv_obj_add_event_cb(btnTl, [](lv_event_t *) { openTimelineScreen(); }, LV_EVENT_CLICKED, nullptr);

  lv_obj_t *dot1 = lv_obj_create(btnTl);
  lv_obj_set_size(dot1, 10, 10);
  lv_obj_align(dot1, LV_ALIGN_TOP_RIGHT, -3, 3);
  lv_obj_set_style_bg_color(dot1, lv_color_hex(0xDC2626), 0);
  lv_obj_set_style_border_width(dot1, 0, 0);
  lv_obj_set_style_radius(dot1, LV_RADIUS_CIRCLE, 0);
  lv_obj_add_flag(dot1, LV_OBJ_FLAG_HIDDEN);
  *outTlDot = dot1;

  lv_obj_t *btnProd = lv_btn_create(bar);
  lv_obj_set_size(btnProd, 146, 36);
  lv_obj_align(btnProd, LV_ALIGN_LEFT_MID, 212, 0);
  lv_obj_set_style_bg_color(btnProd, !isTimelineActive ? COL_BLUE : COL_CARD, 0);
  lv_obj_set_style_border_color(btnProd, !isTimelineActive ? COL_BLUE : COL_BORDER, 0);
  lv_obj_set_style_border_width(btnProd, 1, 0);
  lv_obj_set_style_radius(btnProd, 8, 0);
  lv_obj_set_style_shadow_width(btnProd, 0, 0);
  lv_obj_t *lpr = lv_label_create(btnProd);
  lv_label_set_text(lpr, "Fertigungsliste");
  lv_obj_set_style_text_font(lpr, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lpr, !isTimelineActive ? COL_WHITE : COL_TEXT, 0);
  lv_obj_center(lpr);
  lv_obj_add_event_cb(btnProd, [](lv_event_t *) { openProdListScreen(); }, LV_EVENT_CLICKED, nullptr);

  lv_obj_t *dot2 = lv_obj_create(btnProd);
  lv_obj_set_size(dot2, 10, 10);
  lv_obj_align(dot2, LV_ALIGN_TOP_RIGHT, -3, 3);
  lv_obj_set_style_bg_color(dot2, lv_color_hex(0xDC2626), 0);
  lv_obj_set_style_border_width(dot2, 0, 0);
  lv_obj_set_style_radius(dot2, LV_RADIUS_CIRCLE, 0);
  lv_obj_add_flag(dot2, LV_OBJ_FLAG_HIDDEN);
  *outProdDot = dot2;

  // Rechts: Refresh, Status-Pill & optional „• Jetzt“
  lv_obj_t *btnRef = lv_btn_create(bar);
  lv_obj_set_size(btnRef, 40, 36);
  lv_obj_align(btnRef, LV_ALIGN_RIGHT_MID, 0, 0);
  lv_obj_set_style_bg_color(btnRef, COL_CARD, 0);
  lv_obj_set_style_border_color(btnRef, COL_BORDER, 0);
  lv_obj_set_style_border_width(btnRef, 1, 0);
  lv_obj_set_style_radius(btnRef, 8, 0);
  lv_obj_set_style_shadow_width(btnRef, 0, 0);
  lv_obj_t *lr = lv_label_create(btnRef);
  lv_label_set_text(lr, LV_SYMBOL_REFRESH);
  lv_obj_set_style_text_font(lr, &fb_font_de_14, 0);
  lv_obj_set_style_text_color(lr, COL_TEXT, 0);
  lv_obj_center(lr);
  lv_obj_add_event_cb(btnRef, [](lv_event_t *) {
    enqueueNetJob(NET_JOB_FETCH_PRODUCTION, false);
  }, LV_EVENT_CLICKED, nullptr);

  lv_obj_t *sPill = lv_obj_create(bar);
  lv_obj_set_size(sPill, 72, 28);
  lv_obj_align_to(sPill, btnRef, LV_ALIGN_OUT_LEFT_MID, -8, 0);
  lv_obj_set_style_bg_color(sPill, COL_SLATE, 0);
  lv_obj_set_style_border_width(sPill, 0, 0);
  lv_obj_set_style_radius(sPill, 14, 0);
  lv_obj_clear_flag(sPill, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_t *sLbl = lv_label_create(sPill);
  lv_label_set_text(sLbl, "Lade...");
  lv_obj_set_style_text_font(sLbl, &fb_font_de_12, 0);
  lv_obj_set_style_text_color(sLbl, COL_WHITE, 0);
  lv_obj_center(sLbl);
  *outStatusPill = sPill;
  *outStatusLbl = sLbl;

  if (includeNowBtn) {
    lv_obj_t *btnNow = lv_btn_create(bar);
    lv_obj_set_size(btnNow, 80, 36);
    lv_obj_align_to(btnNow, sPill, LV_ALIGN_OUT_LEFT_MID, -8, 0);
    lv_obj_set_style_bg_color(btnNow, lv_color_hex(0xDC2626), 0);
    lv_obj_set_style_bg_opa(btnNow, LV_OPA_20, 0);
    lv_obj_set_style_border_color(btnNow, lv_color_hex(0xDC2626), 0);
    lv_obj_set_style_border_width(btnNow, 1, 0);
    lv_obj_set_style_radius(btnNow, 8, 0);
    lv_obj_set_style_shadow_width(btnNow, 0, 0);
    lv_obj_t *ln = lv_label_create(btnNow);
    lv_label_set_text(ln, LV_SYMBOL_BULLET " Jetzt");
    lv_obj_set_style_text_font(ln, &fb_font_de_12, 0);
    lv_obj_set_style_text_color(ln, COL_RED, 0);
    lv_obj_center(ln);
    lv_obj_add_event_cb(btnNow, [](lv_event_t *) {
      renderTimelineUI(true);
    }, LV_EVENT_CLICKED, nullptr);
  }
}

static void onTlGridScroll(lv_event_t *) {
  if (g_tlScrollSyncing || !contTlGrid) return;
  g_tlScrollSyncing = true;
  lv_coord_t sx = lv_obj_get_scroll_x(contTlGrid);
  lv_coord_t sy = lv_obj_get_scroll_y(contTlGrid);
  if (contTlTimeHeader) lv_obj_scroll_to_x(contTlTimeHeader, sx, LV_ANIM_OFF);
  if (contTlDevices) lv_obj_scroll_to_y(contTlDevices, sy, LV_ANIM_OFF);
  g_tlScrollSyncing = false;
}

static void onTlDevicesScroll(lv_event_t *) {
  if (g_tlScrollSyncing || !contTlDevices || !contTlGrid) return;
  g_tlScrollSyncing = true;
  lv_coord_t sy = lv_obj_get_scroll_y(contTlDevices);
  lv_obj_scroll_to_y(contTlGrid, sy, LV_ANIM_OFF);
  g_tlScrollSyncing = false;
}

static void buildTimelineScreen() {
  scrTimeline = lv_obj_create(nullptr);
  lv_obj_set_style_bg_color(scrTimeline, COL_BG, 0);
  lv_obj_set_style_bg_opa(scrTimeline, LV_OPA_COVER, 0);
  lv_obj_clear_flag(scrTimeline, LV_OBJ_FLAG_SCROLLABLE);

  createDisplayNavTopbar(
    scrTimeline, true,
    &tlNavAlertDot, &tlNavProdAlertDot,
    &tlStatusPill, &tlStatusLbl,
    true
  );
  createDisplayAlertBanner(scrTimeline, &tlAlertBanner, &tlAlertLabel);

  const lv_coord_t bodyY = TL_TOPBAR_H + 40;
  const lv_coord_t bodyH = SCREEN_H - bodyY;

  // Fixierte Ecke oben links ("GERÄT")
  lv_obj_t *corner = lv_obj_create(scrTimeline);
  lv_obj_set_size(corner, TL_DEV_COL_W, TL_HEADER_H);
  lv_obj_set_pos(corner, 0, bodyY);
  lv_obj_set_style_bg_color(corner, COL_CARD_DARK, 0);
  lv_obj_set_style_border_color(corner, COL_BORDER, 0);
  lv_obj_set_style_border_width(corner, 1, 0);
  lv_obj_set_style_radius(corner, 0, 0);
  lv_obj_clear_flag(corner, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_t *lDev = lv_label_create(corner);
  lv_label_set_text(lDev, "GERÄT");
  lv_obj_set_style_text_font(lDev, &fb_font_de_12, 0);
  lv_obj_set_style_text_color(lDev, COL_MUTED, 0);
  lv_obj_align(lDev, LV_ALIGN_LEFT_MID, 10, 0);

  // Synchronisierte Stunden-Kopfzeile
  contTlTimeHeader = lv_obj_create(scrTimeline);
  lv_obj_set_size(contTlTimeHeader, SCREEN_W - TL_DEV_COL_W, TL_HEADER_H);
  lv_obj_set_pos(contTlTimeHeader, TL_DEV_COL_W, bodyY);
  lv_obj_set_style_bg_color(contTlTimeHeader, COL_CARD_DARK, 0);
  lv_obj_set_style_border_color(contTlTimeHeader, COL_BORDER, 0);
  lv_obj_set_style_border_width(contTlTimeHeader, 1, 0);
  lv_obj_set_style_border_side(contTlTimeHeader, LV_BORDER_SIDE_BOTTOM, 0);
  lv_obj_set_style_radius(contTlTimeHeader, 0, 0);
  lv_obj_set_style_pad_all(contTlTimeHeader, 0, 0);
  lv_obj_set_scroll_dir(contTlTimeHeader, LV_DIR_HOR);
  lv_obj_set_scrollbar_mode(contTlTimeHeader, LV_SCROLLBAR_MODE_OFF);
  contTlTimeInner = lv_obj_create(contTlTimeHeader);
  lv_obj_set_style_bg_opa(contTlTimeInner, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(contTlTimeInner, 0, 0);
  lv_obj_set_style_pad_all(contTlTimeInner, 0, 0);
  lv_obj_clear_flag(contTlTimeInner, LV_OBJ_FLAG_SCROLLABLE);

  // Fixierte linke Geräte-Spalte (vertikal gesynct)
  contTlDevices = lv_obj_create(scrTimeline);
  lv_obj_set_size(contTlDevices, TL_DEV_COL_W, bodyH - TL_HEADER_H);
  lv_obj_set_pos(contTlDevices, 0, bodyY + TL_HEADER_H);
  lv_obj_set_style_bg_color(contTlDevices, COL_CARD, 0);
  lv_obj_set_style_border_color(contTlDevices, COL_BORDER, 0);
  lv_obj_set_style_border_width(contTlDevices, 1, 0);
  lv_obj_set_style_border_side(contTlDevices, LV_BORDER_SIDE_RIGHT, 0);
  lv_obj_set_style_radius(contTlDevices, 0, 0);
  lv_obj_set_style_pad_all(contTlDevices, 0, 0);
  lv_obj_set_scroll_dir(contTlDevices, LV_DIR_VER);
  lv_obj_set_scrollbar_mode(contTlDevices, LV_SCROLLBAR_MODE_OFF);
  lv_obj_add_event_cb(contTlDevices, onTlDevicesScroll, LV_EVENT_SCROLL, nullptr);

  // Scrollbares Haupt-Raster (horizontal + vertikal per Finger wischen)
  contTlGrid = lv_obj_create(scrTimeline);
  lv_obj_set_size(contTlGrid, SCREEN_W - TL_DEV_COL_W, bodyH - TL_HEADER_H);
  lv_obj_set_pos(contTlGrid, TL_DEV_COL_W, bodyY + TL_HEADER_H);
  lv_obj_set_style_bg_color(contTlGrid, COL_BG, 0);
  lv_obj_set_style_border_width(contTlGrid, 0, 0);
  lv_obj_set_style_radius(contTlGrid, 0, 0);
  lv_obj_set_style_pad_all(contTlGrid, 0, 0);
  lv_obj_set_scroll_dir(contTlGrid, (lv_dir_t)(LV_DIR_HOR | LV_DIR_VER));
  lv_obj_clear_flag(contTlGrid, LV_OBJ_FLAG_SCROLL_ELASTIC);
  lv_obj_add_event_cb(contTlGrid, onTlGridScroll, LV_EVENT_SCROLL, nullptr);
  contTlGridInner = lv_obj_create(contTlGrid);
  lv_obj_set_style_bg_opa(contTlGridInner, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(contTlGridInner, 0, 0);
  lv_obj_set_style_pad_all(contTlGridInner, 0, 0);
  lv_obj_clear_flag(contTlGridInner, LV_OBJ_FLAG_SCROLLABLE);
}

static void renderTimelineUI(bool forceScrollNow) {
  if (!contTlGridInner || !contTlDevices || !contTlTimeInner) return;

  lv_coord_t prevScrollX = lv_obj_get_scroll_x(contTlGrid);
  lv_coord_t prevScrollY = lv_obj_get_scroll_y(contTlGrid);

  DisplayProductionState st;
  copyDisplayProductionSnapshot(st);

  lv_obj_clean(contTlTimeInner);
  lv_obj_clean(contTlDevices);
  lv_obj_clean(contTlGridInner);

  if (!st.valid || st.devices.empty() || st.windowEndMs <= st.windowStartMs) {
    lv_obj_set_size(contTlGridInner, SCREEN_W - TL_DEV_COL_W, 120);
    lv_obj_t *lEmpty = lv_label_create(contTlGridInner);
    lv_label_set_text(lEmpty, st.error.length() > 0 ? ("Verbindungsfehler: " + st.error).c_str() : "Lade Fertigungs-Timeline...");
    lv_obj_set_style_text_font(lEmpty, &fb_font_de_14, 0);
    lv_obj_set_style_text_color(lEmpty, COL_MUTED, 0);
    lv_obj_align(lEmpty, LV_ALIGN_CENTER, 0, 0);
    return;
  }

  int64_t winMs = st.windowEndMs - st.windowStartMs;
  double totalHours = (double)winMs / 3600000.0;
  lv_coord_t gridW = (lv_coord_t)(totalHours * TL_PX_PER_HOUR);
  if (gridW < SCREEN_W - TL_DEV_COL_W) gridW = SCREEN_W - TL_DEV_COL_W;
  lv_coord_t gridH = (lv_coord_t)(st.devices.size() * TL_ROW_H);

  lv_obj_set_size(contTlTimeInner, gridW, TL_HEADER_H);
  lv_obj_set_size(contTlGridInner, gridW, gridH);

  auto msToX = [&](int64_t ms) -> lv_coord_t {
    if (ms <= st.windowStartMs) return 0;
    if (ms >= st.windowEndMs) return gridW;
    return (lv_coord_t)(((double)(ms - st.windowStartMs) / (double)winMs) * (double)gridW);
  };

  // 1. Ruhezeit-Schattierung (vorberechnet aus Backend)
  for (const auto &rb : st.restBlocks) {
    lv_coord_t rx1 = msToX(rb.startMs);
    lv_coord_t rx2 = msToX(rb.endMs);
    if (rx2 <= rx1) continue;
    lv_obj_t *shade = lv_obj_create(contTlGridInner);
    lv_obj_set_pos(shade, rx1, 0);
    lv_obj_set_size(shade, rx2 - rx1, gridH);
    lv_obj_set_style_bg_color(shade, lv_color_hex(0x64748B), 0);
    lv_obj_set_style_bg_opa(shade, LV_OPA_10, 0);
    lv_obj_set_style_border_width(shade, 0, 0);
    lv_obj_set_style_radius(shade, 0, 0);
    lv_obj_clear_flag(shade, LV_OBJ_FLAG_CLICKABLE);
  }

  // 2. Stunden-Skala (alle 2 Stunden) & vertikale Linien
  int64_t firstHourMs = ((st.windowStartMs + 3599999LL) / 3600000LL) * 3600000LL;
  for (int64_t t = firstHourMs; t < st.windowEndMs; t += 2 * 3600000LL) {
    lv_coord_t x = msToX(t);
    time_t secs = (time_t)(t / 1000LL);
    struct tm lt;
    localtime_r(&secs, &lt);
    char buf[16];
    if (lt.tm_hour == 0) snprintf(buf, sizeof(buf), "%02d.%02d.", lt.tm_mday, lt.tm_mon + 1);
    else snprintf(buf, sizeof(buf), "%02d:00", lt.tm_hour);

    lv_obj_t *lblH = lv_label_create(contTlTimeInner);
    lv_label_set_text(lblH, buf);
    lv_obj_set_style_text_font(lblH, &fb_font_de_12, 0);
    lv_obj_set_style_text_color(lblH, lt.tm_hour == 0 ? COL_BLUE : COL_MUTED, 0);
    lv_obj_set_pos(lblH, x + 3, 6);

    lv_obj_t *line = lv_obj_create(contTlGridInner);
    lv_obj_set_pos(line, x, 0);
    lv_obj_set_size(line, 1, gridH);
    lv_obj_set_style_bg_color(line, COL_BORDER, 0);
    lv_obj_set_style_bg_opa(line, LV_OPA_60, 0);
    lv_obj_set_style_border_width(line, 0, 0);
    lv_obj_clear_flag(line, LV_OBJ_FLAG_CLICKABLE);
  }

  // 3. Gerätezeilen (fixiert links + horizontale Trennlinien rechts)
  for (size_t i = 0; i < st.devices.size(); i++) {
    const auto &dev = st.devices[i];
    lv_coord_t y = (lv_coord_t)(i * TL_ROW_H);

    lv_obj_t *row = lv_obj_create(contTlDevices);
    lv_obj_set_size(row, TL_DEV_COL_W, TL_ROW_H);
    lv_obj_set_pos(row, 0, y);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_color(row, COL_BORDER, 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_radius(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *dot = lv_obj_create(row);
    lv_obj_set_size(dot, 10, 10);
    lv_obj_set_pos(dot, 8, 12);
    lv_obj_set_style_bg_color(dot, displayDeviceDotColor(dev.status), 0);
    lv_obj_set_style_border_width(dot, 0, 0);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);

    lv_obj_t *ln = lv_label_create(row);
    lv_label_set_text(ln, dev.name.c_str());
    lv_label_set_long_mode(ln, LV_LABEL_LONG_DOT);
    lv_obj_set_width(ln, TL_DEV_COL_W - 26);
    lv_obj_set_pos(ln, 22, 8);
    lv_obj_set_style_text_font(ln, &fb_font_de_12, 0);
    lv_obj_set_style_text_color(ln, COL_TEXT, 0);

    lv_obj_t *ls = lv_label_create(row);
    lv_label_set_text(ls, dev.statusLabel.c_str());
    lv_label_set_long_mode(ls, LV_LABEL_LONG_DOT);
    lv_obj_set_width(ls, TL_DEV_COL_W - 26);
    lv_obj_set_pos(ls, 22, 28);
    lv_obj_set_style_text_font(ls, &fb_font_de_12, 0);
    lv_obj_set_style_text_color(ls, COL_MUTED, 0);

    lv_obj_t *lane = lv_obj_create(contTlGridInner);
    lv_obj_set_pos(lane, 0, y + TL_ROW_H - 1);
    lv_obj_set_size(lane, gridW, 1);
    lv_obj_set_style_bg_color(lane, COL_BORDER, 0);
    lv_obj_set_style_border_width(lane, 0, 0);
    lv_obj_clear_flag(lane, LV_OBJ_FLAG_CLICKABLE);
  }

  // 4. Job-Balken (1:1 Farbcodierung)
  for (size_t ji = 0; ji < st.timelineJobs.size(); ji++) {
    const auto &j = st.timelineJobs[ji];
    int rowIdx = -1;
    for (size_t di = 0; di < st.devices.size(); di++) {
      if (st.devices[di].id == j.deviceId) { rowIdx = (int)di; break; }
    }
    if (rowIdx < 0) continue;

    lv_coord_t bx1 = msToX(j.startMs);
    lv_coord_t bx2 = msToX(j.endMs);
    lv_coord_t bw = bx2 - bx1;
    if (bw < 34) bw = 34;
    lv_coord_t by = (lv_coord_t)(rowIdx * TL_ROW_H + 6);
    lv_color_t col = displayVisualColor(j.visualState);

    lv_obj_t *bar = lv_btn_create(contTlGridInner);
    lv_obj_set_pos(bar, bx1, by);
    lv_obj_set_size(bar, bw, TL_BAR_H);
    lv_obj_set_style_bg_color(bar, col, 0);
    lv_obj_set_style_bg_opa(bar, j.isExternal ? LV_OPA_70 : LV_OPA_90, 0);
    lv_obj_set_style_border_color(bar, col, 0);
    lv_obj_set_style_border_width(bar, 1, 0);
    lv_obj_set_style_radius(bar, 8, 0);
    lv_obj_set_style_pad_hor(bar, 6, 0);
    lv_obj_set_style_pad_ver(bar, 2, 0);
    lv_obj_set_style_shadow_width(bar, 0, 0);

    String labelTxt = j.orderNumber;
    if (bw >= 90) labelTxt += " · " + j.title;
    if (j.autoShifted && j.shiftedByMinutes > 0 && bw >= 70) {
      labelTxt += " (+" + String(j.shiftedByMinutes) + "m)";
    }
    lv_obj_t *lbl = lv_label_create(bar);
    lv_label_set_text(lbl, labelTxt.c_str());
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_width(lbl, bw - 14);
    lv_obj_align(lbl, LV_ALIGN_TOP_LEFT, 0, 4);
    lv_obj_set_style_text_font(lbl, &fb_font_de_12, 0);
    lv_obj_set_style_text_color(lbl, COL_WHITE, 0);

    if (j.visualState == "active") {
      lv_obj_t *pbar = lv_bar_create(bar);
      lv_obj_set_size(pbar, bw - 12, 6);
      lv_obj_align(pbar, LV_ALIGN_BOTTOM_LEFT, 0, -2);
      lv_bar_set_range(pbar, 0, 100);
      lv_bar_set_value(pbar, j.progressPercent, LV_ANIM_OFF);
      lv_obj_set_style_bg_color(pbar, lv_color_hex(0x052E16), LV_PART_MAIN);
      lv_obj_set_style_bg_opa(pbar, LV_OPA_50, LV_PART_MAIN);
      lv_obj_set_style_bg_color(pbar, COL_WHITE, LV_PART_INDICATOR);
      lv_obj_set_style_radius(pbar, 3, LV_PART_MAIN);
      lv_obj_set_style_radius(pbar, 3, LV_PART_INDICATOR);
    } else if (bw >= 90) {
      lv_obj_t *lSub = lv_label_create(bar);
      lv_label_set_text(lSub, j.etaLabel.c_str());
      lv_label_set_long_mode(lSub, LV_LABEL_LONG_DOT);
      lv_obj_set_width(lSub, bw - 14);
      lv_obj_align(lSub, LV_ALIGN_BOTTOM_LEFT, 0, -2);
      lv_obj_set_style_text_font(lSub, &fb_font_de_12, 0);
      lv_obj_set_style_text_color(lSub, COL_WHITE, 0);
      lv_obj_set_style_text_opa(lSub, LV_OPA_80, 0);
    }

    lv_obj_add_event_cb(bar, [](lv_event_t *e) {
      uintptr_t idx = (uintptr_t)lv_event_get_user_data(e);
      DisplayProductionState snap;
      if (copyDisplayProductionSnapshot(snap) && idx < snap.timelineJobs.size()) {
        openDisplayJobModal(snap.timelineJobs[idx]);
      }
    }, LV_EVENT_CLICKED, (void *)(uintptr_t)ji);
  }

  // 5. Rote vertikale JETZT-Linie
  lv_coord_t nowX = msToX(st.serverTimeMs);
  lv_obj_t *nowLine = lv_obj_create(contTlGridInner);
  lv_obj_set_pos(nowLine, nowX, 0);
  lv_obj_set_size(nowLine, 2, gridH);
  lv_obj_set_style_bg_color(nowLine, lv_color_hex(0xDC2626), 0);
  lv_obj_set_style_border_width(nowLine, 0, 0);
  lv_obj_clear_flag(nowLine, LV_OBJ_FLAG_CLICKABLE);

  // Scroll-Position erhalten (kein Springen beim Polling!) oder einmalig auf JETZT zentrieren
  g_tlScrollSyncing = true;
  if (forceScrollNow || !g_tlInitialScrollDone) {
    lv_coord_t targetX = nowX > 60 ? (nowX - 60) : 0;
    lv_obj_scroll_to(contTlGrid, targetX, 0, LV_ANIM_OFF);
    lv_obj_scroll_to_x(contTlTimeHeader, targetX, LV_ANIM_OFF);
    lv_obj_scroll_to_y(contTlDevices, 0, LV_ANIM_OFF);
    g_tlInitialScrollDone = true;
  } else {
    lv_obj_scroll_to(contTlGrid, prevScrollX, prevScrollY, LV_ANIM_OFF);
    lv_obj_scroll_to_x(contTlTimeHeader, prevScrollX, LV_ANIM_OFF);
    lv_obj_scroll_to_y(contTlDevices, prevScrollY, LV_ANIM_OFF);
  }
  g_tlScrollSyncing = false;
}

static void buildProdListScreen() {
  scrProdList = lv_obj_create(nullptr);
  lv_obj_set_style_bg_color(scrProdList, COL_BG, 0);
  lv_obj_set_style_bg_opa(scrProdList, LV_OPA_COVER, 0);
  lv_obj_clear_flag(scrProdList, LV_OBJ_FLAG_SCROLLABLE);

  createDisplayNavTopbar(
    scrProdList, false,
    &prodNavTlAlertDot, &prodNavAlertDot,
    &prodStatusPill, &prodStatusLbl,
    false
  );
  createDisplayAlertBanner(scrProdList, &prodAlertBanner, &prodAlertLabel);

  // Filter-Leiste (große Touch-Pills mit Zähler)
  lv_obj_t *fBar = lv_obj_create(scrProdList);
  lv_obj_set_size(fBar, SCREEN_W - 16, 44);
  lv_obj_set_pos(fBar, 8, TL_TOPBAR_H + 40);
  lv_obj_set_style_bg_opa(fBar, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(fBar, 0, 0);
  lv_obj_set_style_pad_all(fBar, 0, 0);
  lv_obj_set_style_pad_column(fBar, 10, 0);
  lv_obj_set_flex_flow(fBar, LV_FLEX_FLOW_ROW);
  lv_obj_clear_flag(fBar, LV_OBJ_FLAG_SCROLLABLE);

  const char *fNames[4] = {"Alle", "Aktiv", "Bereit", "Verzögert"};
  for (int i = 0; i < 4; i++) {
    lv_obj_t *btn = lv_btn_create(fBar);
    lv_obj_set_size(btn, 140, 38);
    lv_obj_set_style_radius(btn, 19, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, fNames[i]);
    lv_obj_set_style_text_font(lbl, &fb_font_de_14, 0);
    lv_obj_center(lbl);
    lv_obj_add_event_cb(btn, [](lv_event_t *e) {
      g_prodFilterIdx = (uint8_t)(uintptr_t)lv_event_get_user_data(e);
      renderProdListUI();
    }, LV_EVENT_CLICKED, (void *)(uintptr_t)i);
    prodFilterBtns[i] = btn;
    prodFilterLbls[i] = lbl;
  }

  contProdList = lv_obj_create(scrProdList);
  lv_obj_set_size(contProdList, SCREEN_W - 16, SCREEN_H - (TL_TOPBAR_H + 92));
  lv_obj_set_pos(contProdList, 8, TL_TOPBAR_H + 88);
  lv_obj_set_style_bg_opa(contProdList, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(contProdList, 0, 0);
  lv_obj_set_style_pad_all(contProdList, 4, 0);
  lv_obj_set_style_pad_row(contProdList, 8, 0);
  lv_obj_set_flex_flow(contProdList, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_scroll_dir(contProdList, LV_DIR_VER);
  lv_obj_clear_flag(contProdList, LV_OBJ_FLAG_SCROLL_ELASTIC);
}

static void renderProdListUI() {
  if (!contProdList) return;
  lv_coord_t prevScrollY = lv_obj_get_scroll_y(contProdList);

  DisplayProductionState st;
  copyDisplayProductionSnapshot(st);

  int cntAll = 0, cntAct = 0, cntReady = 0, cntDel = 0;
  for (const auto &j : st.productionList) {
    cntAll++;
    if (j.filterBucket == "active") cntAct++;
    else if (j.filterBucket == "delayed") cntDel++;
    else cntReady++;
  }
  int counts[4] = {cntAll, cntAct, cntReady, cntDel};
  const char *names[4] = {"Alle", "Aktiv", "Bereit", "Verzögert"};
  for (int i = 0; i < 4; i++) {
    if (!prodFilterBtns[i] || !prodFilterLbls[i]) continue;
    bool active = (g_prodFilterIdx == i);
    lv_obj_set_style_bg_color(prodFilterBtns[i], active ? COL_BLUE : COL_CARD, 0);
    lv_obj_set_style_border_color(prodFilterBtns[i], active ? COL_BLUE : COL_BORDER, 0);
    lv_obj_set_style_text_color(prodFilterLbls[i], active ? COL_WHITE : COL_TEXT, 0);
    String txt = String(names[i]) + " (" + String(counts[i]) + ")";
    lv_label_set_text(prodFilterLbls[i], txt.c_str());
  }

  lv_obj_clean(contProdList);

  int shown = 0;
  for (size_t i = 0; i < st.productionList.size(); i++) {
    const auto &j = st.productionList[i];
    if (g_prodFilterIdx == 1 && j.filterBucket != "active") continue;
    if (g_prodFilterIdx == 2 && j.filterBucket != "ready") continue;
    if (g_prodFilterIdx == 3 && j.filterBucket != "delayed") continue;
    shown++;

    lv_color_t accent = displayVisualColor(j.visualState);
    lv_obj_t *card = lv_obj_create(contProdList);
    lv_obj_set_size(card, SCREEN_W - 28, 72);
    lv_obj_set_style_bg_color(card, COL_CARD, 0);
    lv_obj_set_style_border_color(card, COL_BORDER, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_radius(card, 12, 0);
    lv_obj_set_style_pad_all(card, 0, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    // 4px linker Farbindikator
    lv_obj_t *stripe = lv_obj_create(card);
    lv_obj_set_size(stripe, 5, 70);
    lv_obj_set_pos(stripe, 0, 0);
    lv_obj_set_style_bg_color(stripe, accent, 0);
    lv_obj_set_style_border_width(stripe, 0, 0);
    lv_obj_set_style_radius(stripe, 4, 0);
    lv_obj_clear_flag(stripe, LV_OBJ_FLAG_CLICKABLE);

    // Zeile 1: Auftragsnummer + Titel
    lv_obj_t *l1 = lv_label_create(card);
    String t1 = j.orderNumber + "  ·  " + j.title;
    lv_label_set_text(l1, t1.c_str());
    lv_label_set_long_mode(l1, LV_LABEL_LONG_DOT);
    lv_obj_set_width(l1, SCREEN_W - 180);
    lv_obj_set_pos(l1, 16, 12);
    lv_obj_set_style_text_font(l1, &fb_font_de_16, 0);
    lv_obj_set_style_text_color(l1, COL_TEXT, 0);

    // Zeile 2: Gerät + ETA + Dauer + Gewicht
    lv_obj_t *l2 = lv_label_create(card);
    String t2 = j.deviceName + "  ·  " + j.etaLabel + "  ·  " + displayFmtDurMin(j.durationMinutes);
    if (j.weightGrams > 0.1f) t2 += "  ·  " + String(j.weightGrams, 1) + " g";
    lv_label_set_text(l2, t2.c_str());
    lv_label_set_long_mode(l2, LV_LABEL_LONG_DOT);
    lv_obj_set_width(l2, SCREEN_W - 180);
    lv_obj_set_pos(l2, 16, 38);
    lv_obj_set_style_text_font(l2, &fb_font_de_12, 0);
    lv_obj_set_style_text_color(l2, COL_MUTED, 0);

    // Fortschrittsbalken unten bei aktiven Jobs
    if (j.visualState == "active") {
      lv_obj_t *pb = lv_bar_create(card);
      lv_obj_set_size(pb, SCREEN_W - 42, 5);
      lv_obj_set_pos(pb, 8, 63);
      lv_bar_set_range(pb, 0, 100);
      lv_bar_set_value(pb, j.progressPercent, LV_ANIM_OFF);
      lv_obj_set_style_bg_color(pb, COL_BORDER, LV_PART_MAIN);
      lv_obj_set_style_bg_color(pb, lv_color_hex(0x16A34A), LV_PART_INDICATOR);
    }

    // Rechte Seite: Direkt-Button (Start / Rüsten) oder Status-Badge
    if (j.availableAction == "start" || j.availableAction == "setup") {
      bool isStart = (j.availableAction == "start");
      lv_obj_t *btnAct = lv_btn_create(card);
      lv_obj_set_size(btnAct, 98, 44);
      lv_obj_align(btnAct, LV_ALIGN_RIGHT_MID, -12, 0);
      lv_obj_set_style_bg_color(btnAct, isStart ? COL_BLUE : lv_color_hex(0xD97706), 0);
      lv_obj_set_style_radius(btnAct, 10, 0);
      lv_obj_set_style_shadow_width(btnAct, 0, 0);
      lv_obj_t *la = lv_label_create(btnAct);
      lv_label_set_text(la, isStart ? "Start" : "Rüsten");
      lv_obj_set_style_text_font(la, &fb_font_de_14, 0);
      lv_obj_set_style_text_color(la, COL_WHITE, 0);
      lv_obj_center(la);
      lv_obj_add_event_cb(btnAct, [](lv_event_t *e) {
        uintptr_t idx = (uintptr_t)lv_event_get_user_data(e);
        DisplayProductionState snap;
        if (copyDisplayProductionSnapshot(snap) && idx < snap.productionList.size()) {
          openDisplayJobModal(snap.productionList[idx]);
        }
      }, LV_EVENT_CLICKED, (void *)(uintptr_t)i);
    } else {
      lv_obj_t *badge = lv_obj_create(card);
      lv_obj_set_size(badge, 98, 30);
      lv_obj_align(badge, LV_ALIGN_RIGHT_MID, -12, 0);
      lv_obj_set_style_bg_color(badge, accent, 0);
      lv_obj_set_style_bg_opa(badge, LV_OPA_20, 0);
      lv_obj_set_style_border_color(badge, accent, 0);
      lv_obj_set_style_border_width(badge, 1, 0);
      lv_obj_set_style_radius(badge, 15, 0);
      lv_obj_clear_flag(badge, LV_OBJ_FLAG_SCROLLABLE);
      lv_obj_t *lbd = lv_label_create(badge);
      const char *bTxt = j.visualState == "active" ? "Läuft" : (j.isExternal ? "Extern" : (j.isStartDelayed ? "Verzögert" : "Blockiert"));
      lv_label_set_text(lbd, bTxt);
      lv_obj_set_style_text_font(lbd, &fb_font_de_12, 0);
      lv_obj_set_style_text_color(lbd, accent, 0);
      lv_obj_center(lbd);
    }

    // Tipp auf Karte öffnet ebenfalls das Detail-Modal
    lv_obj_add_event_cb(card, [](lv_event_t *e) {
      uintptr_t idx = (uintptr_t)lv_event_get_user_data(e);
      DisplayProductionState snap;
      if (copyDisplayProductionSnapshot(snap) && idx < snap.productionList.size()) {
        openDisplayJobModal(snap.productionList[idx]);
      }
    }, LV_EVENT_CLICKED, (void *)(uintptr_t)i);
  }

  if (shown == 0) {
    lv_obj_t *lNone = lv_label_create(contProdList);
    lv_label_set_text(lNone, st.valid ? "Keine Jobs in diesem Filter." : "Lade Fertigungsliste...");
    lv_obj_set_style_text_font(lNone, &fb_font_de_14, 0);
    lv_obj_set_style_text_color(lNone, COL_MUTED, 0);
  }

  lv_obj_scroll_to_y(contProdList, prevScrollY, LV_ANIM_OFF);
}

void openTimelineScreen() {
  activeScreen = SCR_TIMELINE;
  lv_scr_load(scrTimeline);
  updateDisplayAlertBadges();
  renderTimelineUI(false);
  if (cfg.fbToken.length() > 0) {
    enqueueNetJob(NET_JOB_FETCH_PRODUCTION, false);
  }
}

void openProdListScreen() {
  activeScreen = SCR_PRODUCTION_LIST;
  lv_scr_load(scrProdList);
  updateDisplayAlertBadges();
  renderProdListUI();
  if (cfg.fbToken.length() > 0) {
    enqueueNetJob(NET_JOB_FETCH_PRODUCTION, false);
  }
}

// ============================================================
// SCREEN: OFFENE TODOS (RUESTEN, WARTUNGEN, REPARATUREN)
// ============================================================
static lv_obj_t *contTodosList      = nullptr;
static lv_obj_t *todosStatusPill    = nullptr;
static lv_obj_t *todosStatusLbl     = nullptr;
static lv_obj_t *todosTabBtns[3]    = {nullptr, nullptr, nullptr};
static lv_obj_t *todosTabLbls[3]    = {nullptr, nullptr, nullptr};
static lv_obj_t *todosTabDots[3]    = {nullptr, nullptr, nullptr};
static uint8_t g_todosActiveTab     = 0; // 0=Rüsten, 1=Wartungen, 2=Reparaturen
static std::vector<int> g_todosCardDeviceIds;
static std::vector<String> g_todosCardDeviceNames;

static void parseDisplayTodoArr(JsonArray arr, std::vector<DisplayTodoItem> &out) {
  out.clear();
  for (JsonObject obj : arr) {
    DisplayTodoItem it;
    it.id          = String(obj["id"] | "");
    it.kind        = String(obj["kind"] | "");
    it.severity    = String(obj["severity"] | "info");
    it.statusLabel = toLvglText(obj["statusLabel"] | "");
    it.title       = toLvglText(obj["title"] | "Aufgabe");
    it.subtitle    = toLvglText(obj["subtitle"] | "");
    it.deviceId    = obj["deviceId"] | 0;
    it.deviceName  = toLvglText(obj["deviceName"] | "");
    it.orderId     = obj["orderId"] | 0;
    it.orderNumber = toLvglText(obj["orderNumber"] | "");
    it.dueLabel    = toLvglText(obj["dueLabel"] | "");
    it.details     = toLvglText(obj["details"] | "");
    it.isActive    = obj["isActive"] | true;
    out.push_back(it);
  }
}

static void workerFetchDisplayTodos(const TerminalConfig &c) {
  auto fail = [&](const String &errMsg) {
    if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
      netState.displayTodos.error = errMsg;
      netState.todosReady = true;
      netState.dirty = true;
      xSemaphoreGive(netState.mtx);
    }
  };
  if (c.fbToken.length() == 0) { fail("Nicht gekoppelt"); return; }
  if (!workerConnectWifi(c, false, false)) { fail("Offline (WLAN)"); return; }

  int code = -1;
  String body;
  if (!workerHttpRequest(c, false, buildForgeBaseUrl(c) + "/api/display/todos", c.fbToken, "", code, body, 12000)) {
    fail("Offline");
    return;
  }
  if (code != 200) {
    fail(code < 0 ? "Offline" : ("HTTP " + String(code)));
    return;
  }

  JsonDocument doc;
  if (deserializeJson(doc, body) != DeserializationError::Ok) {
    fail("JSON-Fehler");
    return;
  }

  DisplayTodosState nextState;
  nextState.valid                    = true;
  nextState.ordersPluginEnabled      = doc["ordersPluginEnabled"] | true;
  nextState.maintenancePluginEnabled = doc["maintenancePluginEnabled"] | true;
  JsonObject sum = doc["summary"].as<JsonObject>();
  if (!sum.isNull()) {
    nextState.setupCount         = sum["setupCount"] | 0;
    nextState.maintenanceCount   = sum["maintenanceCount"] | 0;
    nextState.repairActiveCount  = sum["repairActiveCount"] | 0;
    nextState.repairHistoryCount = sum["repairHistoryCount"] | 0;
    nextState.totalActiveCount   = sum["totalActiveCount"] | 0;
    nextState.hasActive          = sum["hasActive"] | false;
    nextState.hasCritical        = sum["hasCritical"] | false;
  }
  parseDisplayTodoArr(doc["setup"].as<JsonArray>(), nextState.setup);
  parseDisplayTodoArr(doc["maintenance"].as<JsonArray>(), nextState.maintenance);
  parseDisplayTodoArr(doc["repairs"].as<JsonArray>(), nextState.repairs);
  nextState.updatedMs = millis();
  nextState.error = "";

  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(200)) == pdTRUE) {
    netState.displayTodos = nextState;
    netState.lastBackendOk = true;
    netState.todosReady = true;
    netState.dirty = true;
    xSemaphoreGive(netState.mtx);
  }
}

static lv_color_t todoSeverityColor(const String &sev) {
  if (sev == "critical") return lv_color_hex(0xDC2626);
  if (sev == "warning")  return lv_color_hex(0xD97706);
  return COL_SLATE;
}

static void buildTodosScreen() {
  scrTodos = lv_obj_create(nullptr);
  lv_obj_set_style_bg_color(scrTodos, COL_BG, 0);
  lv_obj_set_style_bg_opa(scrTodos, LV_OPA_COVER, 0);
  lv_obj_clear_flag(scrTodos, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *header = createSubScreenHeader(
    scrTodos,
    "Offene ToDos",
    [](lv_event_t *) { openHomeScreen(); }
  );

  // Online/Offline Status-Pill
  todosStatusPill = lv_obj_create(header);
  lv_obj_set_size(todosStatusPill, LV_SIZE_CONTENT, 28);
  lv_obj_align(todosStatusPill, LV_ALIGN_RIGHT_MID, -156, 0);
  lv_obj_set_style_bg_color(todosStatusPill, COL_SLATE, 0);
  lv_obj_set_style_border_width(todosStatusPill, 0, 0);
  lv_obj_set_style_radius(todosStatusPill, 14, 0);
  lv_obj_set_style_pad_hor(todosStatusPill, 10, 0);
  lv_obj_set_style_pad_ver(todosStatusPill, 3, 0);
  lv_obj_clear_flag(todosStatusPill, LV_OBJ_FLAG_SCROLLABLE);
  todosStatusLbl = lv_label_create(todosStatusPill);
  lv_label_set_text(todosStatusLbl, "Lade...");
  lv_obj_set_style_text_font(todosStatusLbl, &fb_font_de_12, 0);
  lv_obj_set_style_text_color(todosStatusLbl, COL_WHITE, 0);
  lv_obj_center(todosStatusLbl);

  lv_obj_t *btnRef = lv_btn_create(header);
  lv_obj_set_size(btnRef, 146, 38);
  lv_obj_align(btnRef, LV_ALIGN_RIGHT_MID, 0, 0);
  lv_obj_set_style_bg_color(btnRef, COL_BLUE, 0);
  lv_obj_set_style_radius(btnRef, 10, 0);
  lv_obj_set_style_shadow_width(btnRef, 0, 0);
  lv_obj_t *lRef = lv_label_create(btnRef);
  lv_label_set_text(lRef, LV_SYMBOL_REFRESH "  Aktualisieren");
  lv_obj_set_style_text_font(lRef, &fb_font_de_14, 0);
  lv_obj_center(lRef);
  lv_obj_add_event_cb(btnRef, [](lv_event_t *) {
    enqueueNetJob(NET_JOB_FETCH_TODOS, false);
  }, LV_EVENT_CLICKED, nullptr);

  // 3 umschaltbare Tabs: Rüsten | Wartungen | Reparaturen
  lv_obj_t *tabBar = lv_obj_create(scrTodos);
  lv_obj_set_size(tabBar, SCREEN_W - 24, 54);
  lv_obj_align(tabBar, LV_ALIGN_TOP_MID, 0, 66);
  lv_obj_set_style_bg_color(tabBar, COL_CARD, 0);
  lv_obj_set_style_border_color(tabBar, COL_BORDER, 0);
  lv_obj_set_style_border_width(tabBar, 1, 0);
  lv_obj_set_style_radius(tabBar, 14, 0);
  lv_obj_set_style_pad_all(tabBar, 5, 0);
  lv_obj_set_style_pad_column(tabBar, 8, 0);
  lv_obj_set_flex_flow(tabBar, LV_FLEX_FLOW_ROW);
  lv_obj_clear_flag(tabBar, LV_OBJ_FLAG_SCROLLABLE);

  const char *tabNames[3] = {"Rüsten", "Wartungen", "Reparaturen"};
  for (uint8_t i = 0; i < 3; i++) {
    lv_obj_t *tb = lv_btn_create(tabBar);
    lv_obj_set_size(tb, 248, 42);
    lv_obj_set_style_radius(tb, 10, 0);
    lv_obj_set_style_shadow_width(tb, 0, 0);
    lv_obj_clear_flag(tb, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *tl = lv_label_create(tb);
    lv_label_set_text(tl, tabNames[i]);
    lv_obj_set_style_text_font(tl, &fb_font_de_16, 0);
    lv_obj_center(tl);

    lv_obj_t *dot = lv_obj_create(tb);
    lv_obj_set_size(dot, 12, 12);
    lv_obj_align(dot, LV_ALIGN_TOP_RIGHT, -6, 6);
    lv_obj_set_style_bg_color(dot, lv_color_hex(0xDC2626), 0);
    lv_obj_set_style_border_color(dot, COL_CARD, 0);
    lv_obj_set_style_border_width(dot, 2, 0);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_clear_flag(dot, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(dot, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(dot, LV_OBJ_FLAG_HIDDEN);

    todosTabBtns[i] = tb;
    todosTabLbls[i] = tl;
    todosTabDots[i] = dot;

    lv_obj_add_event_cb(tb, [](lv_event_t *e) {
      g_todosActiveTab = (uint8_t)(uintptr_t)lv_event_get_user_data(e);
      renderTodosUI();
    }, LV_EVENT_CLICKED, (void *)(uintptr_t)i);
  }

  // Scrollbare Aufgabenliste
  contTodosList = lv_obj_create(scrTodos);
  lv_obj_set_size(contTodosList, SCREEN_W - 24, SCREEN_H - 132);
  lv_obj_align(contTodosList, LV_ALIGN_TOP_MID, 0, 126);
  lv_obj_set_style_bg_opa(contTodosList, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(contTodosList, 0, 0);
  lv_obj_set_style_pad_all(contTodosList, 6, 0);
  lv_obj_set_style_pad_row(contTodosList, 10, 0);
  lv_obj_set_flex_flow(contTodosList, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_scroll_dir(contTodosList, LV_DIR_VER);
  lv_obj_clear_flag(contTodosList, LV_OBJ_FLAG_SCROLL_ELASTIC);
}

static void renderTodosUI() {
  if (!contTodosList) return;
  lv_coord_t prevScrollY = lv_obj_get_scroll_y(contTodosList);
  lv_obj_clean(contTodosList);
  g_todosCardDeviceIds.clear();
  g_todosCardDeviceNames.clear();

  DisplayTodosState st;
  if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(80)) == pdTRUE) {
    st = netState.displayTodos;
    xSemaphoreGive(netState.mtx);
  }

  if (todosStatusPill && todosStatusLbl) {
    if (!st.valid && st.error.length() == 0) {
      lv_label_set_text(todosStatusLbl, "Lade...");
      lv_obj_set_style_bg_color(todosStatusPill, COL_SLATE, 0);
    } else if (st.error.length() > 0) {
      lv_label_set_text(todosStatusLbl, "Offline");
      lv_obj_set_style_bg_color(todosStatusPill, lv_color_hex(0xDC2626), 0);
    } else {
      lv_label_set_text(todosStatusLbl, "Online");
      lv_obj_set_style_bg_color(todosStatusPill, lv_color_hex(0x16A34A), 0);
    }
  }

  const int tabCounts[3] = {st.setupCount, st.maintenanceCount, st.repairActiveCount};
  const char *tabNames[3] = {"Rüsten", "Wartungen", "Reparaturen"};
  const lv_color_t tabAccents[3] = {lv_color_hex(0xD97706), COL_BLUE, lv_color_hex(0xDC2626)};
  bool tabCrit[3] = {false, false, false};
  for (const auto &it : st.setup)       if (it.severity == "critical" && it.isActive) tabCrit[0] = true;
  for (const auto &it : st.maintenance) if (it.severity == "critical" && it.isActive) tabCrit[1] = true;
  for (const auto &it : st.repairs)     if (it.severity == "critical" && it.isActive) tabCrit[2] = true;

  for (int i = 0; i < 3; i++) {
    if (!todosTabBtns[i] || !todosTabLbls[i]) continue;
    bool active = (g_todosActiveTab == i);
    lv_obj_set_style_bg_color(todosTabBtns[i], active ? tabAccents[i] : COL_CARD_DARK, 0);
    lv_obj_set_style_border_color(todosTabBtns[i], active ? tabAccents[i] : COL_BORDER, 0);
    lv_obj_set_style_border_width(todosTabBtns[i], 1, 0);
    String txt = String(tabNames[i]) + " (" + String(tabCounts[i]) + ")";
    lv_label_set_text(todosTabLbls[i], txt.c_str());
    lv_obj_set_style_text_color(todosTabLbls[i], active ? COL_WHITE : COL_TEXT, 0);
    if (todosTabDots[i]) {
      if (tabCounts[i] > 0) {
        lv_obj_set_style_bg_color(todosTabDots[i], tabCrit[i] ? lv_color_hex(0xDC2626) : lv_color_hex(0xF59E0B), 0);
        lv_obj_clear_flag(todosTabDots[i], LV_OBJ_FLAG_HIDDEN);
      } else {
        lv_obj_add_flag(todosTabDots[i], LV_OBJ_FLAG_HIDDEN);
      }
    }
  }

  if (cfg.fbToken.length() == 0) {
    lv_obj_t *box = createStyledCard(contTodosList, 744, 120);
    lv_obj_t *l = lv_label_create(box);
    lv_label_set_text(l, "Terminal nicht mit ForgeBase gekoppelt.");
    lv_obj_set_style_text_font(l, &fb_font_de_16, 0);
    lv_obj_set_style_text_color(l, COL_AMBER, 0);
    lv_obj_center(l);
    return;
  }

  const std::vector<DisplayTodoItem> &items =
    (g_todosActiveTab == 0) ? st.setup :
    (g_todosActiveTab == 1) ? st.maintenance : st.repairs;

  if (!st.valid && items.empty()) {
    lv_obj_t *box = createStyledCard(contTodosList, 744, 110);
    lv_obj_t *l = lv_label_create(box);
    lv_label_set_text(l, st.error.length() > 0 ? st.error.c_str() : "Lade offene Aufgaben aus ForgeBase...");
    lv_obj_set_style_text_font(l, &fb_font_de_16, 0);
    lv_obj_set_style_text_color(l, st.error.length() > 0 ? COL_RED : COL_MUTED, 0);
    lv_obj_center(l);
    return;
  }

  if (items.empty()) {
    lv_obj_t *box = createStyledCard(contTodosList, 744, 130);
    lv_obj_t *l1 = lv_label_create(box);
    const char *emptyTxt =
      (g_todosActiveTab == 0) ? LV_SYMBOL_OK "  Keine offenen Rüstaufgaben." :
      (g_todosActiveTab == 1) ? LV_SYMBOL_OK "  Alle Wartungen sind aktuell erledigt." :
                                LV_SYMBOL_OK "  Keine offenen Reparaturen oder Gerätefehler.";
    lv_label_set_text(l1, emptyTxt);
    lv_obj_set_style_text_font(l1, &fb_font_de_16, 0);
    lv_obj_set_style_text_color(l1, COL_GREEN, 0);
    lv_obj_center(l1);
    return;
  }

  bool historyDividerShown = false;
  for (size_t i = 0; i < items.size(); i++) {
    const auto &it = items[i];
    if (g_todosActiveTab == 2 && !it.isActive && !historyDividerShown) {
      historyDividerShown = true;
      lv_obj_t *lDiv = lv_label_create(contTodosList);
      lv_label_set_text(lDiv, "Letzte Reparaturen (Protokoll)");
      lv_obj_set_style_text_font(lDiv, &fb_font_de_14, 0);
      lv_obj_set_style_text_color(lDiv, COL_MUTED, 0);
      lv_obj_set_style_pad_top(lDiv, 6, 0);
    }

    lv_color_t stripeCol = todoSeverityColor(it.severity);
    lv_obj_t *card = lv_btn_create(contTodosList);
    lv_obj_set_size(card, 744, 102);
    lv_obj_set_style_bg_color(card, COL_CARD, 0);
    lv_obj_set_style_bg_color(card, COL_PRESSED, LV_STATE_PRESSED);
    lv_obj_set_style_border_color(card, (it.isActive && it.severity == "critical") ? stripeCol : COL_BORDER, 0);
    lv_obj_set_style_border_width(card, (it.isActive && it.severity == "critical") ? 2 : 1, 0);
    lv_obj_set_style_radius(card, 14, 0);
    lv_obj_set_style_shadow_width(card, 0, 0);
    lv_obj_set_style_pad_all(card, 12, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    // 4-px linker Farbstreifen
    lv_obj_t *bar = lv_obj_create(card);
    lv_obj_set_size(bar, 5, 76);
    lv_obj_set_pos(bar, 0, 1);
    lv_obj_set_style_bg_color(bar, stripeCol, 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_set_style_radius(bar, 3, 0);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_CLICKABLE);

    // Titel
    lv_obj_t *lTitle = lv_label_create(card);
    lv_label_set_text(lTitle, it.title.c_str());
    lv_label_set_long_mode(lTitle, LV_LABEL_LONG_DOT);
    lv_obj_set_width(lTitle, 470);
    lv_obj_set_style_text_font(lTitle, &fb_font_de_16, 0);
    lv_obj_set_style_text_color(lTitle, COL_TEXT, 0);
    lv_obj_set_pos(lTitle, 16, 0);
    lv_obj_clear_flag(lTitle, LV_OBJ_FLAG_CLICKABLE);

    // Status-Pill oben rechts
    lv_obj_t *pill = lv_obj_create(card);
    lv_obj_set_size(pill, LV_SIZE_CONTENT, 24);
    lv_obj_align(pill, LV_ALIGN_TOP_RIGHT, -22, 0);
    lv_obj_set_style_bg_color(pill, stripeCol, 0);
    lv_obj_set_style_bg_opa(pill, LV_OPA_20, 0);
    lv_obj_set_style_border_color(pill, stripeCol, 0);
    lv_obj_set_style_border_width(pill, 1, 0);
    lv_obj_set_style_radius(pill, 12, 0);
    lv_obj_set_style_pad_hor(pill, 9, 0);
    lv_obj_set_style_pad_ver(pill, 2, 0);
    lv_obj_clear_flag(pill, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(pill, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *lP = lv_label_create(pill);
    lv_label_set_text(lP, it.statusLabel.c_str());
    lv_obj_set_style_text_font(lP, &fb_font_de_12, 0);
    lv_obj_set_style_text_color(lP, stripeCol, 0);
    lv_obj_center(lP);
    lv_obj_clear_flag(lP, LV_OBJ_FLAG_CLICKABLE);

    // Subtitle + DueLabel
    String meta = it.subtitle;
    if (it.dueLabel.length() > 0) {
      if (meta.length() > 0) meta += "  |  ";
      meta += it.dueLabel;
    }
    lv_obj_t *lSub = lv_label_create(card);
    lv_label_set_text(lSub, meta.c_str());
    lv_label_set_long_mode(lSub, LV_LABEL_LONG_DOT);
    lv_obj_set_width(lSub, 670);
    lv_obj_set_style_text_font(lSub, &fb_font_de_14, 0);
    lv_obj_set_style_text_color(lSub, (it.isActive && it.severity == "critical") ? stripeCol : COL_MUTED, 0);
    lv_obj_set_pos(lSub, 16, 26);
    lv_obj_clear_flag(lSub, LV_OBJ_FLAG_CLICKABLE);

    // Details-Zeile
    lv_obj_t *lDet = lv_label_create(card);
    lv_label_set_text(lDet, it.details.c_str());
    lv_label_set_long_mode(lDet, LV_LABEL_LONG_DOT);
    lv_obj_set_width(lDet, 670);
    lv_obj_set_style_text_font(lDet, &fb_font_de_12, 0);
    lv_obj_set_style_text_color(lDet, COL_MUTED, 0);
    lv_obj_set_pos(lDet, 16, 52);
    lv_obj_clear_flag(lDet, LV_OBJ_FLAG_CLICKABLE);

    if (it.deviceId > 0) {
      lv_obj_t *lArr = lv_label_create(card);
      lv_label_set_text(lArr, LV_SYMBOL_RIGHT);
      lv_obj_set_style_text_color(lArr, COL_MUTED, 0);
      lv_obj_align(lArr, LV_ALIGN_RIGHT_MID, -2, 0);
      lv_obj_clear_flag(lArr, LV_OBJ_FLAG_CLICKABLE);

      size_t idx = g_todosCardDeviceIds.size();
      g_todosCardDeviceIds.push_back(it.deviceId);
      g_todosCardDeviceNames.push_back(it.deviceName.length() > 0 ? it.deviceName : String("Gerät"));
      lv_obj_add_event_cb(card, [](lv_event_t *e) {
        size_t k = (size_t)(uintptr_t)lv_event_get_user_data(e);
        if (k < g_todosCardDeviceIds.size() && g_todosCardDeviceIds[k] > 0) {
          openDeviceDetailScreen(g_todosCardDeviceIds[k], g_todosCardDeviceNames[k]);
        }
      }, LV_EVENT_CLICKED, (void *)(uintptr_t)idx);
    }
  }

  lv_obj_scroll_to_y(contTodosList, prevScrollY, LV_ANIM_OFF);
}

void openTodosScreen() {
  activeScreen = SCR_TODOS;
  lv_scr_load(scrTodos);
  renderTodosUI();
  if (cfg.fbToken.length() > 0) {
    enqueueNetJob(NET_JOB_FETCH_TODOS, false);
  }
}

static void rebuildAllScreensForTheme() {
  ActiveScreenId prevScreen = activeScreen;
  uint8_t prevWizStep = wizStep;

  lv_obj_t *oldBoot     = scrBoot;
  lv_obj_t *oldWizard   = scrWizard;
  lv_obj_t *oldHome     = scrHome;
  lv_obj_t *oldDevices  = scrDevices;
  lv_obj_t *oldDetail   = scrDeviceDetail;
  lv_obj_t *oldMats     = scrMaterials;
  lv_obj_t *oldMatUnits = scrMaterialUnits;
  lv_obj_t *oldUnitDet  = scrUnitDetail;
  lv_obj_t *oldOrders   = scrOrders;
  lv_obj_t *oldOrdDet   = scrOrderDetail;
  lv_obj_t *oldTl       = scrTimeline;
  lv_obj_t *oldProd     = scrProdList;
  lv_obj_t *oldTodos    = scrTodos;
  lv_obj_t *oldNfcAss   = scrNfcAssign;
  lv_obj_t *oldNfc      = scrNfc;
  lv_obj_t *oldSettings = scrSettings;

  closePowerModal();
  closeWifiScanModal();
  closeDisplayJobModal();
  closeOrderFilterModal();
  g_tlInitialScrollDone = false;
  if (editorOverlay) {
    lv_obj_del(editorOverlay);
    editorOverlay = nullptr;
  }
  unitModalOverlay = nullptr;
  unitDryingCountdownLbl = nullptr;
  unitDryingBar = nullptr;
  dryingCardRemainLbls.clear();
  dryingCardBars.clear();

  applyLvglTheme();

  buildBootScreen();
  buildWizardScreen();
  buildHomeScreen();
  buildDevicesScreen();
  buildDeviceDetailScreen();
  buildMaterialsScreen();
  buildMaterialUnitsScreen();
  buildUnitDetailScreen();
  buildOrdersScreen();
  buildOrderDetailScreen();
  buildTimelineScreen();
  buildProdListScreen();
  buildTodosScreen();
  buildNfcAssignScreen();
  buildNfcScreen();
  buildSettingsScreen();

  if (prevScreen == SCR_WIZARD) {
    openWizardScreen(prevWizStep);
  } else {
    openSettingsScreen(2);
    if (lblSettingsStatus) {
      lv_label_set_text(lblSettingsStatus, cfg.lightMode ? "Hell-Modus aktiviert." : "Dunkel-Modus aktiviert.");
      lv_obj_set_style_text_color(lblSettingsStatus, COL_GREEN, 0);
    }
  }
  updateHomeStatusUI();
  applyBrightnessOverlay(cfg.brightnessPct);

  if (oldBoot)     lv_obj_del(oldBoot);
  if (oldWizard)   lv_obj_del(oldWizard);
  if (oldHome)     lv_obj_del(oldHome);
  if (oldDevices)  lv_obj_del(oldDevices);
  if (oldDetail)   lv_obj_del(oldDetail);
  if (oldMats)     lv_obj_del(oldMats);
  if (oldMatUnits) lv_obj_del(oldMatUnits);
  if (oldUnitDet)  lv_obj_del(oldUnitDet);
  if (oldOrders)   lv_obj_del(oldOrders);
  if (oldOrdDet)   lv_obj_del(oldOrdDet);
  if (oldTl)       lv_obj_del(oldTl);
  if (oldProd)     lv_obj_del(oldProd);
  if (oldTodos)    lv_obj_del(oldTodos);
  if (oldNfcAss)   lv_obj_del(oldNfcAss);
  if (oldNfc)      lv_obj_del(oldNfc);
  if (oldSettings) lv_obj_del(oldSettings);
}

// ============================================================
// SETUP & LOOP
// ============================================================
void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println("\n[ForgeBase Terminal] Starte v" TERMINAL_FW_VERSION "...");

  netState.mtx = xSemaphoreCreateMutex();
  nfcState.mtx = xSemaphoreCreateMutex();
  loadConfig();

  // 1. Waveshare ESP32-S3-Touch-LCD-7 initialisieren (Anti-Drift: 12 MHz PCLK + 16-Zeilen SRAM-Bounce-Buffer)
  panel = new ESP_Panel();
  panel->init();
  if (panel->getLcd() && panel->getLcd()->getBus() &&
      panel->getLcd()->getBus()->getType() == ESP_PANEL_BUS_TYPE_RGB) {
    auto *rgbBus = static_cast<ESP_PanelBus_RGB *>(panel->getLcd()->getBus());
    rgbBus->configRgbTimingFreqHz(12 * 1000 * 1000);
    rgbBus->configRgbBounceBufferSize(SCREEN_W * 16);
  }
  panel->begin();
  resyncRgbDisplay();
  setBacklight(true);

  // 2. LVGL initialisieren (Widgets liegen im 8 MB PSRAM -> 64 KB SRAM-Draw-Buffer + viel Headroom fuer WLAN/HTTP/OTA!)
  lv_init();
  size_t bufPixels = SCREEN_W * 20;
  buf1 = (lv_color_t *)heap_caps_malloc(bufPixels * sizeof(lv_color_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  buf2 = (lv_color_t *)heap_caps_malloc(bufPixels * sizeof(lv_color_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!buf1 || !buf2) {
    if (buf1) { free(buf1); buf1 = nullptr; }
    if (buf2) { free(buf2); buf2 = nullptr; }
    bufPixels = SCREEN_W * 12;
    buf1 = (lv_color_t *)heap_caps_malloc(bufPixels * sizeof(lv_color_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    buf2 = (lv_color_t *)heap_caps_malloc(bufPixels * sizeof(lv_color_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  }
  if (!buf1 || !buf2) {
    if (buf1) { free(buf1); buf1 = nullptr; }
    if (buf2) { free(buf2); buf2 = nullptr; }
    bufPixels = SCREEN_W * 40;
    buf1 = (lv_color_t *)heap_caps_malloc(bufPixels * sizeof(lv_color_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    buf2 = (lv_color_t *)heap_caps_malloc(bufPixels * sizeof(lv_color_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  }
  lv_disp_draw_buf_init(&draw_buf, buf1, buf2, bufPixels);

  static lv_disp_drv_t disp_drv;
  lv_disp_drv_init(&disp_drv);
  disp_drv.hor_res = SCREEN_W;
  disp_drv.ver_res = SCREEN_H;
  disp_drv.flush_cb = my_disp_flush;
  disp_drv.draw_buf = &draw_buf;
  lv_disp_drv_register(&disp_drv);

  static lv_indev_drv_t indev_drv;
  lv_indev_drv_init(&indev_drv);
  indev_drv.type = LV_INDEV_TYPE_POINTER;
  indev_drv.read_cb = my_touchpad_read;
  lv_indev_drv_register(&indev_drv);

  // 3. Theme, Dimmer-Overlay & alle Screens aufbauen
  applyLvglTheme();
  initDimmerOverlay();

  buildBootScreen();
  buildWizardScreen();
  buildHomeScreen();
  buildDevicesScreen();
  buildDeviceDetailScreen();
  buildMaterialsScreen();
  buildMaterialUnitsScreen();
  buildUnitDetailScreen();
  buildOrdersScreen();
  buildOrderDetailScreen();
  buildTimelineScreen();
  buildProdListScreen();
  buildTodosScreen();
  buildNfcAssignScreen();
  buildNfcScreen();
  buildSettingsScreen();

  openBootScreen();
  lastActivityMs = millis();

  // Nach sauberem Start OTA-Slot als gueltig markieren (verhindert automatischen Rollback)
  esp_ota_mark_app_valid_cancel_rollback();

  Serial.printf("[MEM] Interner SRAM frei: %u KB | PSRAM frei: %u KB\n",
                (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));

  // 4. Hintergrund-Worker auf Core 0 starten (grosszuegige Stacks gegen Overflows)
  xTaskCreatePinnedToCore(netWorkerTask, "fb_net_worker", 16384, nullptr, 1, nullptr, 0);
  xTaskCreatePinnedToCore(nfcWorkerTask, "fb_nfc_worker", 6144, nullptr, 1, nullptr, 0);

  // Live-Systemcheck beim Einschalten (WLAN, ForgeBase, Daten & ggf. Erst-Einrichtung)
  enqueueNetJob(NET_JOB_BOOT_CHECK, false);
}

void loop() {
  if (g_otaFlashing) {
    delay(20);
    return;
  }
  lv_timer_handler();

  if (pendingRestartAtMs != 0 && (int32_t)(millis() - pendingRestartAtMs) >= 0) {
    pendingRestartAtMs = 0;
    setBacklight(false);
    delay(40);
    ESP.restart();
  }

  if (pendingThemeRebuild) {
    pendingThemeRebuild = false;
    rebuildAllScreensForTheme();
  }

  // Rueckmeldungen vom Core-0 Netzwerk-Worker verarbeiten
  bool needHomeRefresh = false;
  bool openScanPopup = false;
  bool didPair = false;
  bool needDevicesRender = false;
  bool needDetailRender = false;
  bool gotDeviceCam = false;
  int deviceCamId = 0;
  uint8_t *deviceCamBuf = nullptr;
  uint16_t deviceCamW = 0, deviceCamH = 0;
  String deviceCamErr;
  bool needMaterialsRender = false;
  bool needDryingRender = false;
  bool needMatUnitsRender = false;
  bool needUnitDetailRender = false;
  bool needOrdersRender = false;
  bool needOrderDetailRender = false;
  bool needDisplayProdRender = false;
  bool didDisplayAction = false;
  bool displayActionOk = false;
  String displayActionMsg;
  bool needTodosRender = false;
  bool gotOrderThumb = false;
  int orderThumbId = 0;
  uint8_t *orderThumbBuf = nullptr;
  uint16_t orderThumbW = 0, orderThumbH = 0;
  String orderThumbErr;
  bool didNfcLookup = false;
  bool nfcLookupFound = false;
  bool didUnitAction = false;
  bool unitActionOk = false;
  bool unitActionDeleted = false;
  String unitActionMsg;
  bool needOtaRefresh = false;
  bool hasSettingsUpdate = false;
  String settingsMsg;
  StatusTone settingsTone = TONE_MUTED;
  String pairedToken, pairedName;
  std::vector<String> scanSsids, scanLabels;

  if (xSemaphoreTake(netState.mtx, 0) == pdTRUE) {
    if (netState.dirty) {
      netState.dirty = false;
      needHomeRefresh = true;
      if (netState.updateSettingsLabel) {
        settingsMsg = netState.settingsStatus;
        settingsTone = netState.settingsTone;
        hasSettingsUpdate = true;
      }
      if (netState.scanReady) {
        netState.scanReady = false;
        openScanPopup = true;
        scanSsids = netState.scannedSsids;
        scanLabels = netState.scannedLabels;
      }
      if (netState.pairCompleted) {
        netState.pairCompleted = false;
        didPair = true;
        pairedToken = netState.pairedTokenResult;
        pairedName = netState.pairedNameResult;
      }
      if (netState.devicesReady) {
        netState.devicesReady = false;
        needDevicesRender = true;
      }
      if (netState.deviceDetailReady) {
        netState.deviceDetailReady = false;
        needDetailRender = true;
      }
      if (netState.deviceCamReady) {
        netState.deviceCamReady = false;
        gotDeviceCam = true;
        deviceCamId = netState.deviceCamId;
        deviceCamBuf = netState.deviceCamBuf;
        netState.deviceCamBuf = nullptr;
        deviceCamW = netState.deviceCamW;
        deviceCamH = netState.deviceCamH;
        deviceCamErr = netState.deviceCamError;
      }
      if (netState.materialsReady) {
        netState.materialsReady = false;
        needMaterialsRender = true;
      }
      if (netState.dryingReady) {
        netState.dryingReady = false;
        needDryingRender = true;
      }
      if (netState.materialUnitsReady) {
        netState.materialUnitsReady = false;
        needMatUnitsRender = true;
      }
      if (netState.unitDetailReady) {
        netState.unitDetailReady = false;
        needUnitDetailRender = true;
      }
      if (netState.ordersReady) {
        netState.ordersReady = false;
        needOrdersRender = true;
      }
      if (netState.orderDetailReady) {
        netState.orderDetailReady = false;
        needOrderDetailRender = true;
      }
      if (netState.displayProdReady) {
        netState.displayProdReady = false;
        needDisplayProdRender = true;
      }
      if (netState.displayActionReady) {
        netState.displayActionReady = false;
        didDisplayAction = true;
        displayActionOk = netState.displayActionOk;
        displayActionMsg = netState.displayActionMsg;
      }
      if (netState.todosReady) {
        netState.todosReady = false;
        needTodosRender = true;
      }
      if (netState.orderThumbReady) {
        netState.orderThumbReady = false;
        gotOrderThumb = true;
        orderThumbId = netState.orderThumbId;
        orderThumbBuf = netState.orderThumbBuf;
        netState.orderThumbBuf = nullptr;
        orderThumbW = netState.orderThumbW;
        orderThumbH = netState.orderThumbH;
        orderThumbErr = netState.orderThumbError;
      }
      if (netState.nfcLookupReady) {
        netState.nfcLookupReady = false;
        didNfcLookup = true;
        nfcLookupFound = netState.nfcLookupFound;
      }
      if (netState.unitActionReady) {
        netState.unitActionReady = false;
        didUnitAction = true;
        unitActionOk = netState.unitActionOk;
        unitActionDeleted = netState.unitActionDeleted;
        unitActionMsg = netState.unitActionMessage;
      }
      if (netState.otaDirty) {
        netState.otaDirty = false;
        needOtaRefresh = true;
      }
    }
    xSemaphoreGive(netState.mtx);
  }

  if (didPair) {
    cfg.fbToken = pairedToken;
    cfg.fbTerminalName = pairedName;
    saveConfig();
    if (taPairCode) lv_textarea_set_text(taPairCode, "");
    if (wizTaPairCode) lv_textarea_set_text(wizTaPairCode, "");
    refreshPairInfoLabel();
    if (wizLblPairStatus) {
      String nm = cfg.fbTerminalName.length() > 0 ? cfg.fbTerminalName : "ForgeBase Terminal";
      lv_label_set_text(wizLblPairStatus, (String(LV_SYMBOL_OK "  Erfolgreich gekoppelt als: ") + nm).c_str());
      lv_obj_set_style_text_color(wizLblPairStatus, COL_GREEN, 0);
    }
    if (activeScreen == SCR_WIZARD && wizStep == 3) {
      refreshWizardSummary();
    }
  }
  if (hasSettingsUpdate) {
    if (lblSettingsStatus) {
      lv_label_set_text(lblSettingsStatus, settingsMsg.c_str());
      lv_obj_set_style_text_color(lblSettingsStatus, toneToColor(settingsTone), 0);
    }
    if (activeScreen == SCR_WIZARD) {
      if (wizStep == 1 && wizLblWifiStatus) {
        lv_label_set_text(wizLblWifiStatus, settingsMsg.c_str());
        lv_obj_set_style_text_color(wizLblWifiStatus, toneToColor(settingsTone), 0);
      } else if (wizStep == 2 && wizLblPairStatus) {
        lv_label_set_text(wizLblPairStatus, settingsMsg.c_str());
        lv_obj_set_style_text_color(wizLblPairStatus, toneToColor(settingsTone), 0);
      }
    }
  }
  if (openScanPopup) {
    showWifiScanResultsModal(scanSsids, scanLabels);
  }
  if (needDevicesRender && activeScreen == SCR_DEVICES) {
    renderDevicesListUI();
  }
  if (needDetailRender && activeScreen == SCR_DEVICE_DETAIL) {
    renderDeviceDetailUI();
    bool triggerCam = false;
    int camDevId = 0;
    if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
      if (netState.detail.valid && netState.detail.hasCamera && netState.detail.isOnline) {
        triggerCam = true;
        camDevId = netState.detail.id;
      }
      xSemaphoreGive(netState.mtx);
    }
    if (triggerCam && camDevId > 0) {
      enqueueNetJob(NET_JOB_FETCH_DEVICE_CAMERA, false, "", camDevId);
    }
  }
  if (gotDeviceCam) {
    if (activeScreen == SCR_DEVICE_DETAIL && selectedDeviceId == deviceCamId) {
      if (deviceCamBuf && deviceCamW > 0 && deviceCamH > 0) {
        if (imgDeviceCam) lv_obj_add_flag(imgDeviceCam, LV_OBJ_FLAG_HIDDEN);
        uiDeviceCamImg.adopt(deviceCamBuf, deviceCamW, deviceCamH, deviceCamId);
        deviceCamBuf = nullptr;
        if (imgDeviceCam) {
          lv_img_set_src(imgDeviceCam, &uiDeviceCamImg.dsc);
          lv_obj_clear_flag(imgDeviceCam, LV_OBJ_FLAG_HIDDEN);
        }
        if (lblDeviceCamState) {
          lv_label_set_text(lblDeviceCamState, "");
          lv_obj_add_flag(lblDeviceCamState, LV_OBJ_FLAG_HIDDEN);
        }
      } else if (lblDeviceCamState) {
        lv_label_set_text(lblDeviceCamState, deviceCamErr.length() > 0 ? deviceCamErr.c_str() : "Kein Kamerabild verfügbar.");
        lv_obj_set_style_text_color(lblDeviceCamState, COL_MUTED, 0);
        lv_obj_clear_flag(lblDeviceCamState, LV_OBJ_FLAG_HIDDEN);
      }
    }
    if (deviceCamBuf) free(deviceCamBuf);
  }
  if (needMaterialsRender && activeScreen == SCR_MATERIALS) {
    renderMaterialsListUI();
  }
  if (needDryingRender && activeScreen == SCR_MATERIALS && materialFilterMode == MAT_FILTER_DRYING) {
    renderMaterialsListUI();
  }
  if (needMatUnitsRender && activeScreen == SCR_MATERIAL_UNITS) {
    renderMaterialUnitsUI();
  }
  if (needUnitDetailRender && activeScreen == SCR_UNIT_DETAIL) {
    renderUnitDetailUI();
  }
  if (needOrdersRender && activeScreen == SCR_ORDERS) {
    renderOrdersListUI();
  }
  if (needOrderDetailRender && activeScreen == SCR_ORDER_DETAIL) {
    renderOrderDetailUI();
    bool triggerThumb = false;
    int thumbOrdId = 0;
    if (xSemaphoreTake(netState.mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
      if (netState.orderDetail.valid && netState.orderDetail.hasThumbnail) {
        triggerThumb = true;
        thumbOrdId = netState.orderDetail.id;
      }
      xSemaphoreGive(netState.mtx);
    }
    if (triggerThumb && thumbOrdId > 0) {
      enqueueNetJob(NET_JOB_FETCH_ORDER_THUMBNAIL, false, "", thumbOrdId);
    }
  }
  if (needDisplayProdRender) {
    updateDisplayAlertBadges();
    if (activeScreen == SCR_TIMELINE) {
      renderTimelineUI(false);
    } else if (activeScreen == SCR_PRODUCTION_LIST) {
      renderProdListUI();
    }
  }
  if (didDisplayAction) {
    closeDisplayJobModal();
    showNfcToast(
      String(displayActionOk ? LV_SYMBOL_OK "  " : LV_SYMBOL_WARNING "  ") + displayActionMsg,
      displayActionOk ? COL_GREEN : COL_RED,
      displayActionOk ? 2600 : 3600
    );
    updateDisplayAlertBadges();
    if (activeScreen == SCR_TIMELINE) renderTimelineUI(false);
    else if (activeScreen == SCR_PRODUCTION_LIST) renderProdListUI();
  }
  if (needTodosRender) {
    updateHomeStatusUI();
    if (activeScreen == SCR_TODOS) {
      renderTodosUI();
    }
  }
  if (gotOrderThumb) {
    if (activeScreen == SCR_ORDER_DETAIL && selectedOrderId == orderThumbId) {
      if (orderThumbBuf && orderThumbW > 0 && orderThumbH > 0) {
        if (imgOrderThumb) lv_obj_add_flag(imgOrderThumb, LV_OBJ_FLAG_HIDDEN);
        uiOrderThumbImg.adopt(orderThumbBuf, orderThumbW, orderThumbH, orderThumbId);
        orderThumbBuf = nullptr;
        if (imgOrderThumb) {
          lv_img_set_src(imgOrderThumb, &uiOrderThumbImg.dsc);
          lv_obj_clear_flag(imgOrderThumb, LV_OBJ_FLAG_HIDDEN);
        }
        if (lblOrderThumbState) {
          lv_label_set_text(lblOrderThumbState, "");
          lv_obj_add_flag(lblOrderThumbState, LV_OBJ_FLAG_HIDDEN);
        }
      } else if (lblOrderThumbState) {
        lv_label_set_text(lblOrderThumbState, "Kein\nVorschaubild");
        lv_obj_clear_flag(lblOrderThumbState, LV_OBJ_FLAG_HIDDEN);
      }
    }
    if (orderThumbBuf) free(orderThumbBuf);
  }
  if (didNfcLookup) {
    if (nfcLookupFound) {
      // Bekannter NFC-Tag -> direkt in die Spulen-Detailansicht springen!
      closeUnitModal();
      unitDetailBackTarget = (activeScreen == SCR_MATERIALS || activeScreen == SCR_MATERIAL_UNITS) ? activeScreen : SCR_HOME;
      activeScreen = SCR_UNIT_DETAIL;
      lv_scr_load(scrUnitDetail);
      renderUnitDetailUI();
      showNfcToast(LV_SYMBOL_OK "  NFC-Spule erkannt", COL_GREEN, 2000);
    } else {
      // Unbekannter Tag -> direkt Zuweisungs-Screen oeffnen!
      openNfcAssignScreen();
      showNfcToast("Freier NFC-Tag erkannt", COL_AMBER, 2200);
    }
  }
  if (didUnitAction) {
    if (unitActionOk && unitActionDeleted) {
      // Spule als leer markiert & geloescht -> zurueck zur Materialliste + Toast!
      showNfcToast(LV_SYMBOL_OK "  " + unitActionMsg, COL_GREEN, 3000);
      openMaterialsScreen();
    } else if (unitActionOk) {
      // Falls wir aus dem NFC-Assign-Screen kamen, direkt in die frisch verknuepfte Spule springen!
      if (activeScreen == SCR_NFC_ASSIGN) {
        activeScreen = SCR_UNIT_DETAIL;
        lv_scr_load(scrUnitDetail);
      }
      if (activeScreen == SCR_UNIT_DETAIL) {
        renderUnitDetailUI();
        if (lblUnitActionFeedback) {
          lv_label_set_text(lblUnitActionFeedback, unitActionMsg.c_str());
          lv_obj_set_style_text_color(lblUnitActionFeedback, COL_GREEN, 0);
        }
      } else if (activeScreen == SCR_MATERIALS && materialFilterMode == MAT_FILTER_DRYING) {
        enqueueNetJob(NET_JOB_FETCH_DRYING, false);
      }
      showNfcToast(LV_SYMBOL_OK "  " + unitActionMsg, COL_GREEN, 2400);
    } else {
      if (lblUnitActionFeedback && activeScreen == SCR_UNIT_DETAIL) {
        lv_label_set_text(lblUnitActionFeedback, unitActionMsg.c_str());
        lv_obj_set_style_text_color(lblUnitActionFeedback, COL_RED, 0);
      }
      showNfcToast(LV_SYMBOL_WARNING "  " + unitActionMsg, COL_RED, 3200);
    }
  }
  if (needHomeRefresh) {
    updateHomeStatusUI();
    if (activeScreen == SCR_BOOT) updateBootScreenUI();
  }
  if (needOtaRefresh) {
    updateOtaUI();
  }

  // Boot-Systemcheck waehrend Startphase alle 120 ms aktualisieren
  static uint32_t lastBootTickMs = 0;
  if (activeScreen == SCR_BOOT && (millis() - lastBootTickMs) >= 120) {
    lastBootTickMs = millis();
    updateBootScreenUI();
  }

  // NFC-Updates uebernehmen & Hintergrund-NFC-Jump ausloesen!
  bool nfcDirty = false;
  uint32_t curScanCount = 0;
  String scannedUid;
  if (nfcState.mtx && xSemaphoreTake(nfcState.mtx, 0) == pdTRUE) {
    if (nfcState.dirty) {
      nfcState.dirty = false;
      nfcDirty = true;
    }
    curScanCount = nfcState.scanCount;
    if (nfcState.hasTag) scannedUid = nfcState.lastTag.uidHex;
    xSemaphoreGive(nfcState.mtx);
  }
  if (nfcDirty) {
    lastActivityMs = millis();
    updateNfcUI();
    if (activeScreen == SCR_BOOT) updateBootScreenUI();
  }
  // Hintergrund-NFC-Lauschen: ueberall ausser Boot, Assistent, Einstellungen & NFC-Diagnose direkt ans Material springen!
  if (curScanCount != lastHandledNfcScanCount) {
    lastHandledNfcScanCount = curScanCount;
    if (activeScreen != SCR_BOOT && activeScreen != SCR_WIZARD &&
        activeScreen != SCR_SETTINGS && activeScreen != SCR_NFC &&
        cfg.fbToken.length() > 0 && scannedUid.length() > 0) {
      showNfcToast(LV_SYMBOL_WIFI "  NFC erkannt - lade Material...", COL_BLUE, 4000);
      enqueueNetJob(NET_JOB_NFC_LOOKUP, false, scannedUid);
    }
  }

  // NFC-Toast nach Ablauf ausblenden
  if (nfcToastBox && !lv_obj_has_flag(nfcToastBox, LV_OBJ_FLAG_HIDDEN) && millis() >= nfcToastHideAtMs) {
    lv_obj_add_flag(nfcToastBox, LV_OBJ_FLAG_HIDDEN);
  }

  // Auto-Refresh für Geräteliste (nur wenn Geräteliste offen & Display wach!)
  if (!screenIsSleeping && activeScreen == SCR_DEVICES && cfg.autoRefreshSec > 0 && cfg.fbToken.length() > 0) {
    if ((millis() - lastDevicesAutoRefreshMs) >= (uint32_t)cfg.autoRefreshSec * 1000UL) {
      lastDevicesAutoRefreshMs = millis();
      enqueueNetJob(NET_JOB_FETCH_DEVICES, false);
    }
  }

  // Auto-Refresh für Aufträge (nur wenn Auftragsliste offen & Display wach!)
  if (!screenIsSleeping && activeScreen == SCR_ORDERS && cfg.autoRefreshSec > 0 && cfg.fbToken.length() > 0) {
    if ((millis() - lastOrdersAutoRefreshMs) >= (uint32_t)cfg.autoRefreshSec * 1000UL) {
      lastOrdersAutoRefreshMs = millis();
      enqueueNetJob(NET_JOB_FETCH_ORDERS, false, "", g_ordFilterArchived ? 1 : 0);
    }
  }

  // Periodisches Polling für "Offene ToDos" auf Startseite und ToDo-Screen (20 Sek.)
  if (!screenIsSleeping && (activeScreen == SCR_HOME || activeScreen == SCR_TODOS) && cfg.fbToken.length() > 0) {
    static uint32_t lastTodosPollMs = 0;
    if ((millis() - lastTodosPollMs) >= 20000UL) {
      lastTodosPollMs = millis();
      enqueueNetJob(NET_JOB_FETCH_TODOS, false);
    }
  }

  // Smart-Polling für Thin-Client Timeline & Fertigungsliste (8 Sek. bei aktivem Druck, sonst 30 Sek.)
  if (!screenIsSleeping && (activeScreen == SCR_TIMELINE || activeScreen == SCR_PRODUCTION_LIST) && cfg.fbToken.length() > 0) {
    static uint32_t lastDisplayProdPollMs = 0;
    bool hasAct = false;
    if (xSemaphoreTake(netState.mtx, 0) == pdTRUE) {
      hasAct = netState.displayProd.hasActiveJob;
      xSemaphoreGive(netState.mtx);
    }
    uint32_t intervalMs = hasAct ? 8000UL : 30000UL;
    if ((millis() - lastDisplayProdPollMs) >= intervalMs) {
      lastDisplayProdPollMs = millis();
      enqueueNetJob(NET_JOB_FETCH_PRODUCTION, false);
    }
  }

  // Alle 250 ms VSYNC-Resync-Flag setzen (emuliert CONFIG_LCD_RGB_RESTART_IN_VSYNC in Arduino-ESP32):
  // Verhindert dauerhaften vertikalen/horizontalen RGB-Bildversatz (Wraparound) zu 100 % ohne Flackern!
  static uint32_t lastLcdResyncMs = 0;
  if (!screenIsSleeping && (millis() - lastLcdResyncMs) >= 250) {
    lastLcdResyncMs = millis();
    resyncRgbDisplay();
  }

  // Alle 15 Sekunden stilles WLAN-Auto-Heal, falls Verbindung im wachen Zustand abgebrochen ist
  bool otaOverlayActive = (otaOverlay && !lv_obj_has_flag(otaOverlay, LV_OBJ_FLAG_HIDDEN));
  bool blockBgDuringBootOrWiz = (activeScreen == SCR_BOOT || activeScreen == SCR_WIZARD);
  static uint32_t lastWifiWatchdogMs = 0;
  if (!screenIsSleeping && !otaOverlayActive && !blockBgDuringBootOrWiz &&
      cfg.wifiSsid.length() > 0 && WiFi.status() != WL_CONNECTED) {
    if ((millis() - lastWifiWatchdogMs) >= 15000UL) {
      lastWifiWatchdogMs = millis();
      enqueueNetJob(NET_JOB_SILENT_RECONNECT, false);
    }
  }

  // Jede Sekunde Live-Trocknungs-Countdowns lokal weiterticken (0 Netzwerklast!)
  static uint32_t lastDryingTickMs = 0;
  if (!screenIsSleeping && !otaOverlayActive && (millis() - lastDryingTickMs) >= 1000) {
    lastDryingTickMs = millis();
    tickLiveDryingCountdowns();
  }

  // Alle 2 Sekunden Status-Pills aktualisieren
  static uint32_t lastUiRefresh = 0;
  if (!screenIsSleeping && !otaOverlayActive && (millis() - lastUiRefresh) >= 2000) {
    lastUiRefresh = millis();
    if (activeScreen == SCR_HOME) updateHomeStatusUI();
    else if (activeScreen == SCR_NFC) updateNfcUI();
  }

  // Automatisches Display-Standby (nicht waehrend Boot-Check oder aktivem OTA-Update!)
  if (!screenIsSleeping && !otaOverlayActive && activeScreen != SCR_BOOT && cfg.screenOffSec > 0) {
    if ((millis() - lastActivityMs) >= (uint32_t)cfg.screenOffSec * 1000UL) {
      enterScreenSleep();
    }
  }

  delay(screenIsSleeping ? 40 : 1);
}
