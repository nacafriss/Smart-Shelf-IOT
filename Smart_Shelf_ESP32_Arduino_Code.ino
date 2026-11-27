#include <WiFi.h>
#include <HTTPClient.h>
#include <Wire.h>
#include <ArduinoJson.h>
#include <HX711.h>
#include <ESP32Servo.h>
#include <Preferences.h>
#include "esp_timer.h"
#include <math.h>

// ===================== CONFIGURATION =====================

const char* WIFI_SSID  = "YOUR_WIFI_SSID";
const char* WIFI_PASS  = "YOUR_WIFI_PASSWORD";
const char* SERVER_URL = "http://YOUR_SERVER_IP:3000/api/telemetry";
const char* API_KEY    = "";  // Enter your API key here if your backend requires one.

// Before uploading this sketch:
// 1. Replace YOUR_WIFI_SSID and YOUR_WIFI_PASSWORD with your Wi-Fi credentials.
// 2. Replace YOUR_SERVER_IP with the IP address of the computer running your backend.
// 3. Make sure the ESP32 and the backend computer are connected to the same network.
// 4. If your backend uses an API key, enter it in API_KEY.
// 5. Keep the /api/telemetry endpoint and port number consistent with your backend setup.

// ---- Pin Definitions ----
const int PIN_SDA    = 21;
const int PIN_SCL    = 22;
const int PIN_SERVO  = 18;
const int PIN_BUZZER = 23;

const int PIN_HX_DT  = 32;
const int PIN_HX_SCK = 33;

const int PIN_LED_R  = 25;
const int PIN_LED_G  = 26;
const int PIN_LED_B  = 27;

// ---- RGB LED ----
// true  = common anode (longest leg connected to 3.3V) -> LED turns on when the pin is LOW
// false = common cathode (longest leg connected to GND) -> LED turns on when the pin is HIGH
const bool LED_COMMON_ANODE = false;

// Green brightness during WARNING (0..16). Red is always set to 16 (maximum).
// YELLOW = full red + dim green. If it looks too green, lower this value (e.g. 3);
// if it looks too orange/red, increase the value (e.g. 7).
const uint8_t YELLOW_G_DUTY = 10;

// ---- Servo Parameters ----
const int SERVO_OPEN_ANGLE   = 30;
const int SERVO_CLOSED_ANGLE = 90;

// true  = in MANUAL MODE (dashboard), the user can open the barrier even when the status is DANGER.
// false = the barrier ALWAYS closes during DANGER, regardless of the selected mode.
const bool MANUAL_OVERRIDES_DANGER = true;

// ---- DEFAULT Thresholds ----
// After the ESP32 connects to the server, these values are automatically replaced with
// the dashboard settings (the server sends them with every telemetry response).
const float DEF_WARN_DEG   = 7.0;
const float DEF_DANGER_DEG = 10.0;
const float DEF_MAX_LOAD   = 2.0;   // kg
const float DEG_HYSTERESIS  = 0.5;
const float LOAD_HYSTERESIS = 0.05;

// ---- HX711 Calibration ----
// This is only the default value. CALIBRATE USING THE SERIAL MONITOR (see the section below);
// the calibration result is permanently saved in flash memory.
// The scale.get_units() result is in GRAMS (the code divides it by 1000 to convert it to kg).
const float HX_CALIBRATION_FACTOR_DEFAULT = 420.0;

// ---- Intervals ----
const unsigned long SENSOR_INTERVAL_MS = 50;
const unsigned long SEND_INTERVAL_MS   = 250;   // real-time updates to the dashboard
const unsigned long SEND_RETRY_MS      = 2000;  // retry delay if the server connection fails
const unsigned long PRINT_INTERVAL_MS  = 1000;

// ---- Load Cell: Filtering & Protection ----
const unsigned long HX_TIMEOUT_MS   = 2000;   // no sample for more than 2 seconds is treated as an error
const unsigned long SERVO_SETTLE_MS = 300;    // temporarily hold the weight reading while the servo is moving
const float         LOAD_EMA_ALPHA  = 0.5f;   // 0..1; higher values make the filter more responsive
const unsigned long HX_RECOVER_MS   = 3000;   // reset the HX711 if it remains unresponsive for this duration

// ========================================================

enum Level : uint8_t {
  LVL_OK = 0,
  LVL_WARN = 1,
  LVL_DANGER = 2
};

enum LedColor : uint8_t {
  LED_NONE = 0,
  LED_HIJAU,
  LED_KUNING,
  LED_MERAH,
  LED_BIRU,
  LED_UNGU
};

const uint8_t MPU_ADDR = 0x68;

HX711 scale;
Servo gate;
HTTPClient http;       // only used by netTask
Preferences prefs;

// ---- Active Thresholds (updated from the dashboard) ----
volatile float cfgWarnDeg   = DEF_WARN_DEG;
volatile float cfgDangerDeg = DEF_DANGER_DEG;
volatile float cfgMaxLoad   = DEF_MAX_LOAD;

// ---- Sensor Data ----
float pitchOffset = 0;
float rollOffset = 0;

float filteredPitch = 0;
float filteredRoll = 0;
bool isFirstTiltSample = true;

float curPitch = 0;
float curRoll = 0;
float curLoad = 0;

float hxFactor = HX_CALIBRATION_FACTOR_DEFAULT;
float lastLoadKg = 0;
float lastGrams = 0;
bool loadInitialized = false;
unsigned long lastHxSample = 0;
unsigned long lastHxRecover = 0;
unsigned long hxReads = 0;
unsigned long hxBad = 0;

// ---- Data Shared with netTask ----
volatile float shPitch = 0;
volatile float shRoll = 0;
volatile float shLoad = 0;

// ---- Server Response (written by netTask, read by loop) ----
volatile bool     serverSynced   = false;
volatile uint8_t  serverLevel    = LVL_OK;
volatile bool     serverCmdOpen  = false;
volatile bool     serverAuto     = true;
volatile uint32_t cmdSeq         = 0;     // increases after each successful server response
volatile bool     netBootPending = true;  // send "boot":true until the server responds
char serverStatusStr[12] = "-";

// ---- Status ----
int currentServoAngle = -1;
unsigned long lastServoMoveMs = 0;

bool desiredOpen = false;      // desired barrier position (initially closed)
uint32_t lastCmdSeq = 0;
unsigned long lastRefuseLog = 0;

String currentSystemStatus = "INIT";

Level localLevel   = LVL_OK;
Level currentLevel = LVL_DANGER;   // combined local and server status

bool mpuAvailable = false;
bool hxAvailable = false;
bool sensorFault = false;

bool alarmOn = false;
bool buzzerState = false;
bool curSensorOk = false;

unsigned long lastSensor = 0;
unsigned long lastPrint = 0;
unsigned long lastBeep = 0;
unsigned long lastWifiTry = 0;

// ========================================================
// RGB LED using software PWM (esp_timer)
// - Does not use LEDC, so it does not conflict with servo PWM.
// - Runs on a timer, so it is not delayed by other processes.
// - This allows a cleaner yellow color (full red + dim green).
// ========================================================

const uint8_t SOFT_PWM_STEPS = 16;

volatile uint8_t ledDutyR = 0;
volatile uint8_t ledDutyG = 0;
volatile uint8_t ledDutyB = 0;
volatile uint8_t pwmPhase = 0;

LedColor ledColor = LED_NONE;
esp_timer_handle_t ledTimer = nullptr;

static inline void ledWrite(int pin, bool on) {
  digitalWrite(pin, (on != LED_COMMON_ANODE) ? HIGH : LOW);
}

void ledPwmTick(void* arg) {
  pwmPhase = (pwmPhase + 1) % SOFT_PWM_STEPS;
  ledWrite(PIN_LED_R, pwmPhase < ledDutyR);
  ledWrite(PIN_LED_G, pwmPhase < ledDutyG);
  ledWrite(PIN_LED_B, pwmPhase < ledDutyB);
}

void startLedPwm() {
  pinMode(PIN_LED_R, OUTPUT);
  pinMode(PIN_LED_G, OUTPUT);
  pinMode(PIN_LED_B, OUTPUT);

  ledWrite(PIN_LED_R, false);
  ledWrite(PIN_LED_G, false);
  ledWrite(PIN_LED_B, false);

  esp_timer_create_args_t args = {};
  args.callback = &ledPwmTick;
  args.name = "ledpwm";

  if (esp_timer_create(&args, &ledTimer) == ESP_OK) {
    esp_timer_start_periodic(ledTimer, 200);   // 200 us x 16 steps ~ 310 Hz
  } else {
    Serial.println("[LED] Gagal membuat timer PWM!");
  }
}

void applyLedColor(LedColor c) {

  if (c == ledColor) return;

  ledColor = c;

  uint8_t r = 0, g = 0, b = 0;

  switch (c) {
    case LED_MERAH:  r = 16; g = 0;            b = 0;  break;
    case LED_HIJAU:  r = 0;  g = 16;           b = 0;  break;
    case LED_KUNING: r = 16; g = YELLOW_G_DUTY; b = 0; break;
    case LED_BIRU:   r = 0;  g = 0;            b = 16; break;
    case LED_UNGU:   r = 10; g = 0;            b = 16; break;
    default: break;
  }

  ledDutyR = r;
  ledDutyG = g;
  ledDutyB = b;
}

const char* ledName() {
  switch (ledColor) {
    case LED_MERAH:  return "MERAH";
    case LED_HIJAU:  return "HIJAU";
    case LED_KUNING: return "KUNING";
    case LED_BIRU:   return "BIRU";
    case LED_UNGU:   return "UNGU";
    default:         return "-";
  }
}

// ========================================================
// SERVO
// ========================================================

void moveGate(int angle) {

  if (angle != currentServoAngle) {

    gate.write(angle);
    currentServoAngle = angle;
    lastServoMoveMs = millis();

    Serial.printf(
      "[SERVO] Bergerak ke %d derajat (%s)\n",
      angle,
      angle == SERVO_OPEN_ANGLE ? "BUKA" : "TUTUP"
    );
  }
}

// Servo rules:
//  1. The barrier can ONLY be opened by an "open" command from the server
//     (= the dashboard button). It never opens automatically.
//  2. DANGER (automatic mode) -> the barrier is forced to close and stays closed
//     until a new "open" command is received from the dashboard.
//  3. Automatic mode: an open command is rejected if the status is not SAFE.
//  4. Manual mode: the user can open or close the barrier (see MANUAL_OVERRIDES_DANGER).
//  5. Tilt sensor error -> the barrier always stays closed.
//  6. Server offline -> the current position is held (the barrier will not open).
void updateServo() {

  // Is there a new command from the server?
  if (cmdSeq != lastCmdSeq) {

    lastCmdSeq = cmdSeq;

    bool wantOpen = serverCmdOpen;

    if (wantOpen && !desiredOpen && serverAuto && currentLevel != LVL_OK) {

      // The server requested an open action, but the local sensor does not report a safe condition.
      wantOpen = false;

      if (millis() - lastRefuseLog > 2000) {
        lastRefuseLog = millis();
        Serial.println("[SERVO] Perintah buka ditolak: kondisi belum AMAN.");
      }
    }

    desiredOpen = wantOpen;
  }

  bool forceClose = false;

  if (sensorFault) {
    forceClose = true;
  }
  else if (currentLevel == LVL_DANGER &&
           (serverAuto || !MANUAL_OVERRIDES_DANGER)) {
    forceClose = true;
  }

  if (forceClose) {
    desiredOpen = false;   // remains locked closed until a new open command is received
  }

  moveGate(desiredOpen ? SERVO_OPEN_ANGLE : SERVO_CLOSED_ANGLE);
}

// ========================================================
// BUZZER
// ========================================================

void handleBuzzer(unsigned long now) {

  if (!alarmOn) {

    if (buzzerState) {

      buzzerState = false;

      digitalWrite(PIN_BUZZER, LOW);
    }

    return;
  }

  if (now - lastBeep >= 200) {

    lastBeep = now;

    buzzerState = !buzzerState;

    digitalWrite(
      PIN_BUZZER,
      buzzerState ? HIGH : LOW
    );
  }
}

// ========================================================
// LOAD CELL HX711 (non-blocking + EMA filter)
// ========================================================

float readLoadKg() {

  unsigned long now = millis();

  // When the servo has just moved, its current spike can interfere with the HX711.
  if (now - lastServoMoveMs < SERVO_SETTLE_MS) {
    return lastLoadKg;
  }

  if (scale.is_ready()) {

    float grams = scale.get_units(1);   // unit: GRAMS (based on the calibration)

    hxReads++;

    if (!isfinite(grams) || fabsf(grams) > 100000.0f) {

      hxBad++;

      return lastLoadKg;
    }

    lastGrams = grams;

    float kg = fmaxf(0.0f, grams / 1000.0f);

    if (!loadInitialized) {

      lastLoadKg = kg;
      loadInitialized = true;

    } else {

      lastLoadKg += LOAD_EMA_ALPHA * (kg - lastLoadKg);
    }

    lastHxSample = now;

    if (!hxAvailable) {

      Serial.println("[LOADCELL] HX711 kembali normal.");
    }

    hxAvailable = true;
  }
  else {

    if (hxAvailable && (now - lastHxSample > HX_TIMEOUT_MS)) {

      hxAvailable = false;

      Serial.println("[LOADCELL] ERROR: HX711 tidak siap / terputus!");
    }

    // Auto-recovery: restart the HX711 if it becomes unresponsive
    if (!hxAvailable && (now - lastHxRecover > HX_RECOVER_MS)) {

      lastHxRecover = now;

      scale.power_down();
      delay(1);
      scale.power_up();

      Serial.println("[LOADCELL] Mencoba reset HX711...");
    }
  }

  return lastLoadKg;
}

// ========================================================
// MPU6050
// ========================================================

bool checkMpuConnection() {

  Wire.beginTransmission(MPU_ADDR);

  return (Wire.endTransmission() == 0);
}

bool readAccel(float &ax, float &ay, float &az) {

  Wire.beginTransmission(MPU_ADDR);
  Wire.write(0x3B);

  if (Wire.endTransmission(false) != 0) {
    return false;
  }

  if (Wire.requestFrom(MPU_ADDR, (uint8_t)6) != 6) {
    return false;
  }

  uint8_t xh = Wire.read();
  uint8_t xl = Wire.read();

  uint8_t yh = Wire.read();
  uint8_t yl = Wire.read();

  uint8_t zh = Wire.read();
  uint8_t zl = Wire.read();

  ax = (int16_t)((xh << 8) | xl) / 16384.0f;
  ay = (int16_t)((yh << 8) | yl) / 16384.0f;
  az = (int16_t)((zh << 8) | zl) / 16384.0f;

  return true;
}

bool readAnglesRaw(float &pitch, float &roll) {

  float sx = 0;
  float sy = 0;
  float sz = 0;

  int valid = 0;

  for (int i = 0; i < 4; i++) {

    float ax, ay, az;

    if (readAccel(ax, ay, az)) {

      sx += ax;
      sy += ay;
      sz += az;

      valid++;
    }
  }

  if (valid == 0) return false;

  float ax = sx / valid;
  float ay = sy / valid;
  float az = sz / valid;

  pitch = atan2(
    -ax,
    sqrt(ay * ay + az * az)
  ) * 180.0f / PI;

  roll = atan2(
    ay,
    az
  ) * 180.0f / PI;

  return true;
}

bool readAngles(float &pitch, float &roll) {

  if (!mpuAvailable) {

    if (checkMpuConnection()) {

      Wire.beginTransmission(MPU_ADDR);
      Wire.write(0x6B);
      Wire.write(0x00);
      Wire.endTransmission();

      mpuAvailable = true;

    } else {

      return false;
    }
  }

  float rawPitch, rawRoll;

  if (!readAnglesRaw(rawPitch, rawRoll)) {

    mpuAvailable = false;

    return false;
  }

  rawPitch -= pitchOffset;
  rawRoll -= rollOffset;

  if (isFirstTiltSample) {

    filteredPitch = rawPitch;
    filteredRoll = rawRoll;

    isFirstTiltSample = false;
  }

  filteredPitch =
    (0.75f * filteredPitch) +
    (0.25f * rawPitch);

  filteredRoll =
    (0.75f * filteredRoll) +
    (0.25f * rawRoll);

  pitch = filteredPitch;
  roll = filteredRoll;

  return true;
}

// ========================================================
// STATUS EVALUATION (local + server) -> LED, buzzer, and system status
// ========================================================

void updateLevels(float pitch, float roll, float loadKg) {

  const float warnDeg   = cfgWarnDeg;
  const float dangerDeg = cfgDangerDeg;
  const float maxLoad   = cfgMaxLoad;
  const float warnLoad  = maxLoad * 0.8f;   // follows the server rule (80%)

  float maxTilt = max(fabsf(pitch), fabsf(roll));

  bool dangerNow  = (maxTilt >= dangerDeg) || (loadKg > maxLoad);
  bool dangerHold = (maxTilt >= dangerDeg - DEG_HYSTERESIS) ||
                    (loadKg > maxLoad - LOAD_HYSTERESIS);

  bool warnNow  = (maxTilt >= warnDeg) || (loadKg >= warnLoad);
  bool warnHold = (maxTilt >= warnDeg - DEG_HYSTERESIS) ||
                  (loadKg >= warnLoad - LOAD_HYSTERESIS);

  Level newLocal;

  if (dangerNow) {
    newLocal = LVL_DANGER;
  }
  else if (localLevel == LVL_DANGER && dangerHold) {
    newLocal = LVL_DANGER;
  }
  else if (warnNow) {
    newLocal = LVL_WARN;
  }
  else if (localLevel >= LVL_WARN && warnHold) {
    newLocal = LVL_WARN;
  }
  else {
    newLocal = LVL_OK;
  }

  localLevel = newLocal;

  // Final status = the more severe result between the local sensors and the server assessment,
  // so the LED status matches the status displayed on the dashboard.
  Level sv = (Level)serverLevel;
  currentLevel = (sv > localLevel) ? sv : localLevel;

  switch (currentLevel) {

    case LVL_DANGER:

      alarmOn = true;

      applyLedColor(LED_MERAH);

      currentSystemStatus =
        (loadKg > maxLoad)
        ? "BAHAYA: OVERLOAD BEBAN!"
        : "BAHAYA: KEMIRINGAN RAK!";

      break;

    case LVL_WARN:

      alarmOn = false;

      applyLedColor(LED_KUNING);

      currentSystemStatus =
        (loadKg >= warnLoad)
        ? "WASPADA: BEBAN MENDEKATI BATAS"
        : "WASPADA: RAK SEDIKIT MIRING";

      break;

    default:

      alarmOn = false;

      applyLedColor(LED_HIJAU);

      currentSystemStatus = "AMAN (NORMAL)";

      break;
  }
}

// ========================================================
// WI-FI
// ========================================================

void ensureWifi() {

  if (WiFi.status() == WL_CONNECTED) return;

  if (millis() - lastWifiTry < 8000) return;

  lastWifiTry = millis();

  WiFi.disconnect();
  WiFi.begin(WIFI_SSID, WIFI_PASS);
}

// ========================================================
// ESP32 <-> BACKEND COMMUNICATION (server.js)
// Runs in a separate task (core 0) so slow HTTP requests
// do not block sensor and load cell readings in loop().
// ========================================================

bool sendTelemetry() {

  if (WiFi.status() != WL_CONNECTED) {
    return false;
  }

  char body[200];

  snprintf(
    body,
    sizeof(body),
    "{\"pitch\":%.2f,\"roll\":%.2f,\"load\":%.3f,\"rssi\":%d%s}",
    (float)shPitch,
    (float)shRoll,
    (float)shLoad,
    WiFi.RSSI(),
    netBootPending ? ",\"boot\":true" : ""
  );

  http.setReuse(true);
  http.setConnectTimeout(800);
  http.setTimeout(800);

  if (!http.begin(SERVER_URL)) {
    return false;
  }

  http.addHeader("Content-Type", "application/json");

  if (API_KEY[0] != '\0') {
    http.addHeader("x-api-key", API_KEY);
  }

  int code = http.POST((uint8_t*)body, strlen(body));

  static int lastCode = 200;

  if (code != 200) {

    if (code != lastCode) {
      Serial.printf("[SERVER] HTTP Error: %d\n", code);
    }

    lastCode = code;

    http.end();

    return false;
  }

  lastCode = code;

  String response = http.getString();

  http.end();

  JsonDocument doc;

  DeserializationError err = deserializeJson(doc, response);

  if (err) {

    Serial.println("[SERVER] Gagal membaca JSON.");

    return false;
  }

  // Convert server status to a level
  const char* st = doc["status"] | "safe";

  strncpy(serverStatusStr, st, sizeof(serverStatusStr) - 1);
  serverStatusStr[sizeof(serverStatusStr) - 1] = '\0';

  if (strcmp(st, "danger") == 0)      serverLevel = LVL_DANGER;
  else if (strcmp(st, "warn") == 0)   serverLevel = LVL_WARN;
  else                                serverLevel = LVL_OK;

  // Thresholds received from the dashboard
  float w = doc["settings"]["warn"]    | 0.0f;
  float d = doc["settings"]["danger"]  | 0.0f;
  float m = doc["settings"]["maxLoad"] | 0.0f;

  if (w > 0 && d > w && m > 0) {
    cfgWarnDeg   = w;
    cfgDangerDeg = d;
    cfgMaxLoad   = m;
  }

  // Servo command + mode (automatic/manual)
  const char* command = doc["servo"]["command"] | "close";

  serverAuto    = doc["servo"]["auto"] | true;
  serverCmdOpen = (strcmp(command, "open") == 0);

  cmdSeq = cmdSeq + 1;

  netBootPending = false;   // the server has received the ESP32 startup notification

  return true;
}

void netTask(void* param) {

  for (;;) {

    ensureWifi();

    bool ok = sendTelemetry();

    if (!ok) {
      serverLevel = LVL_OK;   // server is unreachable: use local sensor readings only
    }

    serverSynced = ok;

    vTaskDelay(pdMS_TO_TICKS(ok ? SEND_INTERVAL_MS : SEND_RETRY_MS));
  }
}

// ========================================================
// SERIAL: LOAD CELL CALIBRATION
//   t         -> tare (zero the reading) while the shelf is EMPTY
//   c <grams> -> calibrate, e.g. c 500 (place a 500 g weight on the shelf first)
//   f <number> -> set the calibration factor manually
//   h         -> show help
// ========================================================

String cmdBuf;

void hxTare() {

  if (!scale.is_ready()) {
    Serial.println("[CAL] HX711 belum siap, coba lagi.");
    return;
  }

  Serial.println("[CAL] Tare... kosongkan rak, jangan disentuh.");

  scale.tare(10);

  loadInitialized = false;
  lastLoadKg = 0;
  lastGrams = 0;

  Serial.println("[CAL] Tare selesai.");
}

void hxCalibrate(float knownGrams) {

  if (knownGrams <= 0) {
    Serial.println("[CAL] Berat harus > 0 (gram).");
    return;
  }

  if (!scale.is_ready()) {
    Serial.println("[CAL] HX711 belum siap, coba lagi.");
    return;
  }

  Serial.printf("[CAL] Mengukur beban %.1f g...\n", knownGrams);

  scale.set_scale(1.0f);                 // raw value
  float raw = scale.get_value(10);       // average of 10 samples - offset

  float factor = raw / knownGrams;

  if (!isfinite(factor) || fabsf(factor) < 1.0f) {

    Serial.printf(
      "[CAL] Gagal (nilai mentah %.1f). Pastikan sudah tare & beban terpasang.\n",
      raw
    );

    scale.set_scale(hxFactor);

    return;
  }

  hxFactor = factor;

  scale.set_scale(hxFactor);

  prefs.putFloat("hxfac", hxFactor);

  loadInitialized = false;

  Serial.printf(
    "[CAL] Selesai. Faktor = %.4f (tersimpan). Angka kini dalam GRAM.\n",
    hxFactor
  );
}

void processCommand(String s) {

  s.trim();

  if (s.length() == 0) return;

  char k = s[0];

  String arg = s.substring(1);
  arg.trim();

  switch (k) {

    case 't':
    case 'T':
      hxTare();
      break;

    case 'c':
    case 'C':
      hxCalibrate(arg.toFloat());
      break;

    case 'f':
    case 'F': {
      float f = arg.toFloat();

      if (isfinite(f) && fabsf(f) >= 1.0f) {
        hxFactor = f;
        scale.set_scale(hxFactor);
        prefs.putFloat("hxfac", hxFactor);
        Serial.printf("[CAL] Faktor diset ke %.4f (tersimpan).\n", hxFactor);
      } else {
        Serial.println("[CAL] Faktor tidak valid.");
      }
      break;
    }

    default:
      Serial.println("[CAL] Perintah: t (tare) | c <gram> (kalibrasi) | f <faktor>");
      break;
  }
}

void handleSerial() {

  while (Serial.available()) {

    char c = Serial.read();

    if (c == '\n' || c == '\r') {

      if (cmdBuf.length() > 0) {
        processCommand(cmdBuf);
        cmdBuf = "";
      }

    } else if (cmdBuf.length() < 32) {

      cmdBuf += c;
    }
  }
}

// ========================================================
// SERIAL MONITOR (115200 baud)
// ========================================================

void printDashboard() {

  Serial.println(
    "================= SMART SHELF SYSTEM ================="
  );

  if (mpuAvailable) {

    Serial.printf(
      " [MPU6050] Pitch: %6.2f | Roll: %6.2f\n",
      curPitch,
      curRoll
    );

  } else {

    Serial.println(" [MPU6050] ERROR: Sensor Terputus!");
  }

  if (hxAvailable) {

    Serial.printf(
      " [LOADCELL] %.1f g = %.3f kg (maks %.1f kg) | faktor %.2f | sampel/dtk: %lu, invalid: %lu\n",
      lastGrams,
      lastLoadKg,
      (float)cfgMaxLoad,
      hxFactor,
      hxReads,
      hxBad
    );

  } else {

    Serial.println(" [LOADCELL] ERROR: HX711 Tidak Siap!");
  }

  hxReads = 0;
  hxBad = 0;

  Serial.printf(
    " [AKTUATOR] Servo: %d (%s) | Buzzer: %s | LED: %s\n",
    currentServoAngle,
    currentServoAngle == SERVO_OPEN_ANGLE ? "TERBUKA" : "TERTUTUP",
    alarmOn ? "ON" : "OFF",
    ledName()
  );

  if (WiFi.status() == WL_CONNECTED) {

    Serial.printf(
      " [KONEKSI] Wi-Fi: OK (%d dBm) | Server: %s (%s) | Mode servo: %s\n",
      WiFi.RSSI(),
      serverSynced ? "SYNCED" : "OFFLINE",
      serverStatusStr,
      serverAuto ? "OTOMATIS" : "MANUAL"
    );

  } else {

    Serial.println(" [KONEKSI] Wi-Fi: DISCONNECTED (Failsafe Aktif)");
  }

  Serial.printf(
    " [STATUS] %s\n",
    currentSystemStatus.c_str()
  );

  Serial.println(
    "------------------------------------------------------\n"
  );
}

// ========================================================
// SETUP
// ========================================================

void setup() {

  Serial.begin(115200);

  delay(300);

  Serial.println("\n[BOOT] Inisialisasi Smart Shelf...");

  // RGB LED (software PWM)
  startLedPwm();
  applyLedColor(LED_BIRU);

  // BUZZER
  pinMode(PIN_BUZZER, OUTPUT);
  digitalWrite(PIN_BUZZER, LOW);

  // Load the saved calibration factor
  prefs.begin("shelf", false);
  hxFactor = prefs.getFloat("hxfac", HX_CALIBRATION_FACTOR_DEFAULT);

  // SERVO
  ESP32PWM::allocateTimer(0);

  gate.setPeriodHertz(50);

  gate.attach(PIN_SERVO, 500, 2400);

  // Safe initial position: closed
  desiredOpen = false;
  moveGate(SERVO_CLOSED_ANGLE);

  // ------------------------------------
  // HX711
  // ------------------------------------

  Serial.println("\n[LOADCELL] Inisialisasi HX711...");

  scale.begin(PIN_HX_DT, PIN_HX_SCK);

  scale.set_scale(hxFactor);

  unsigned long hxStart = millis();

  while (!scale.is_ready() && millis() - hxStart < 3000) {
    delay(10);
  }

  if (scale.is_ready()) {

    Serial.println("[OK] HX711 Terdeteksi.");

    scale.tare(10);

    hxAvailable = true;
    lastHxSample = millis();

    Serial.printf("[OK] Tare berhasil. Faktor kalibrasi = %.2f\n", hxFactor);
    Serial.println("[LOADCELL] Kalibrasi: kosongkan rak -> kirim 't'; taruh beban -> kirim 'c <gram>'.");

  } else {

    hxAvailable = false;

    Serial.println("[ERR] HX711 Tidak Terdeteksi!");
    Serial.println("[CHECK] Periksa VCC, GND, DT, dan SCK.");
  }

  // ------------------------------------
  // MPU6050
  // ------------------------------------

  Wire.begin(PIN_SDA, PIN_SCL);

  Wire.setClock(400000);

  Wire.beginTransmission(MPU_ADDR);
  Wire.write(0x6B);
  Wire.write(0x00);

  if (Wire.endTransmission() == 0) {

    mpuAvailable = true;

    Serial.println("[OK] MPU6050 Terdeteksi.");

  } else {

    mpuAvailable = false;

    Serial.println("[ERR] MPU6050 Tidak Ditemukan!");
  }

  if (mpuAvailable) {

    float sp = 0;
    float sr = 0;

    int n = 0;

    for (int i = 0; i < 15; i++) {

      float p, r;

      if (readAnglesRaw(p, r)) {

        sp += p;
        sr += r;

        n++;
      }

      delay(15);
    }

    if (n > 0) {

      pitchOffset = sp / n;
      rollOffset = sr / n;

      Serial.println("[OK] Kalibrasi MPU6050 selesai.");
    }
  }

  // ------------------------------------
  // WI-FI
  // ------------------------------------

  WiFi.mode(WIFI_STA);

  WiFi.begin(WIFI_SSID, WIFI_PASS);

  WiFi.setSleep(false);

  Serial.print("[WiFi] Menghubungkan");

  unsigned long t0 = millis();

  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 6000) {

    delay(200);

    Serial.print(".");
  }

  if (WiFi.status() == WL_CONNECTED) {

    Serial.printf(
      "\n[OK] Terhubung! IP: %s\n",
      WiFi.localIP().toString().c_str()
    );

  } else {

    Serial.println("\n[WARN] Wi-Fi Belum Terhubung.");
  }

  // Server communication task on core 0
  xTaskCreatePinnedToCore(
    netTask,
    "netTask",
    10240,
    NULL,
    1,
    NULL,
    0
  );

  Serial.println("[BOOT] Sistem Smart Shelf Siap.");
}

// ========================================================
// LOOP
// ========================================================

void loop() {

  unsigned long now = millis();

  handleBuzzer(now);

  handleSerial();

  if (now - lastSensor >= SENSOR_INTERVAL_MS) {

    lastSensor = now;

    curSensorOk = readAngles(curPitch, curRoll);

    curLoad = readLoadKg();

    // Data to be sent by netTask
    shPitch = curPitch;
    shRoll  = curRoll;
    shLoad  = curLoad;

    if (curSensorOk) {

      sensorFault = false;

      updateLevels(curPitch, curRoll, curLoad);

    } else {

      // Tilt sensor failure: the barrier must remain locked.
      sensorFault = true;

      currentLevel = LVL_DANGER;

      alarmOn = false;

      applyLedColor(LED_UNGU);

      currentSystemStatus = "ERROR SENSOR TILT";
    }

    updateServo();
  }

  if (now - lastPrint >= PRINT_INTERVAL_MS) {

    lastPrint = now;

    printDashboard();
  }
}