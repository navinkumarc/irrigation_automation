/*
  Node Controller - Heltec V3 (ESP32 + LoRa + OLED)
  - FIXED Display Initialization for Heltec V3
  - Enhanced Display with Multiple Screens
  - Fixed to match Main Controller LoRa architecture
  - Supports up to 4 valves with optional soil sensors
  - Solar + Battery monitoring
  - Interrupt-driven LoRa communication
*/

#include <Arduino.h>
#include <Preferences.h>
#include "heltec.h"
#include "HT_SSD1306Wire.h"
#include "LoRaWan_APP.h"
#include <vector>

// ========== Display Configuration ==========
// Pin definitions for Heltec V3
#define OLED_SDA    17
#define OLED_SCL    18
#define OLED_RST    21
#define OLED_ADDR   0x3c

// Create display object using Heltec's library
static SSD1306Wire display(0x3c, 500000, SDA_OLED, SCL_OLED, GEOMETRY_128_64, RST_OLED);

// ========== LoRa Configuration (MUST MATCH MAIN CONTROLLER) ==========
#define RF_FREQUENCY              865000000  // Hz
#define TX_OUTPUT_POWER           14         // dBm
#define LORA_BANDWIDTH            0          // [0:125kHz]
#define LORA_SPREADING_FACTOR     10         // *** CHANGED FROM 7 TO 10 ***
#define LORA_CODINGRATE           1          // [1:4/5]
#define LORA_PREAMBLE_LENGTH      8
#define LORA_SYMBOL_TIMEOUT       0
#define LORA_FIX_LENGTH_PAYLOAD_ON false
#define LORA_IQ_INVERSION_ON      false
#define BUFFER_SIZE               256

// ========== Node Configuration ==========
#define DEFAULT_NODE_ID 1  // Change for each node: 1, 2, 3, 4...
#define VALVE_COUNT 4

// Valve pins (set to -1 to disable)
int VALVE_PINS[VALVE_COUNT] = {41, 42, 45, 46};
bool VALVE_ACTIVE_HIGH[VALVE_COUNT] = {true, true, true, true};

// Soil sensor pins (set to -1 if no sensor)
int SOIL_SENSOR_PIN[VALVE_COUNT] = {
  2,   // Valve 1 soil sensor
  4,   // Valve 2 soil sensor
  5,   // Valve 3 soil sensor
  -1   // Valve 4 no sensor
};

// ADC pins for battery and solar
#define BATTERY_ADC_PIN   1    // Adjust for your board
#define SOLAR_ADC_PIN     3    // Adjust for your board
#define SOLAR_CURRENT_PIN -1   // Optional

// Calibration constants
const float ADC_REF_VOLTAGE = 3.30f;
const int ADC_MAX = 4095;
const float BAT_DIVIDER_RATIO = 2.0f;  // Adjust based on your voltage divider
const float SOL_DIVIDER_RATIO = 3.0f;  // Adjust based on your voltage divider
const float BATTERY_MAX_VOLT = 4.20f;
const float BATTERY_MIN_VOLT = 3.30f;

// Soil moisture calibration
const int SOIL_DRY_RAW = 3400;
const int SOIL_WET_RAW = 1600;

// Button and display
#define BUTTON_PIN 0
#define DEBOUNCE_MS 50
#define Vext 36  // Vext pin for Heltec V3
const unsigned long DISPLAY_REFRESH_MS = 1000;
const unsigned long TELEMETRY_INTERVAL_MS = 5 * 60 * 1000UL; // 5 minutes

// ========== Global Variables ==========
Preferences prefs;
int NODE_ID = DEFAULT_NODE_ID;

bool valveOpen[VALVE_COUNT];
unsigned long valveOpenUntilMs[VALVE_COUNT];

String lastSchedId = "";
int lastSeqIndex = -1;

volatile bool buttonPressed = false;
unsigned long lastButtonMs = 0;
unsigned long lastDisplayMs = 0;
unsigned long lastTelemetryMs = 0;

// ========== LoRa Variables (Interrupt-driven) ==========
char txpacket[BUFFER_SIZE];
char rxpacket[BUFFER_SIZE];
volatile bool loraRxFlag = false;
volatile bool loraTxDoneFlag = false;
String lastLoraRxMessage = "";
int loraRxCount = 0;
int loraTxCount = 0;
int lastRssi = 0;
int lastSnr = 0;

static RadioEvents_t RadioEvents;

// ========== Display Screens ==========
enum DisplayScreen {
  SCREEN_OVERVIEW = 0,
  SCREEN_VALVES,
  SCREEN_SENSORS,
  SCREEN_POWER,
  SCREEN_LORA,
  SCREEN_COUNT
};

DisplayScreen currentScreen = SCREEN_OVERVIEW;

// ========== Function Prototypes ==========
void OnTxDone(void);
void OnTxTimeout(void);
void OnRxDone(uint8_t *payload, uint16_t size, int16_t rssi, int8_t snr);
void handleCommand(const String &msg);
void sendLoRaPacket(const String &msg);
void sendAck(uint32_t mid, const String &type, const String &sched, int seqIndex, const String &extra);
void nextScreen();

// ========== Utility Functions ==========
void VextON() { 
  pinMode(Vext, OUTPUT); 
  digitalWrite(Vext, LOW);  // Active LOW
}

void VextOFF() { 
  pinMode(Vext, OUTPUT); 
  digitalWrite(Vext, HIGH);  // Active HIGH to turn off
}

String safeField(const String &s) {
  String out = s;
  out.replace(",", "_");
  out.replace("|", "_");
  return out;
}

// ========== ADC & Sensor Functions ==========
int readAdcRaw(int pin) {
  if (pin < 0) return 0;
  return analogRead(pin);
}

float adcToVoltage(int raw) {
  return ((float)raw / (float)ADC_MAX) * ADC_REF_VOLTAGE;
}

float readBatteryVoltage() {
  if (BATTERY_ADC_PIN < 0) return 0.0f;
  int raw = readAdcRaw(BATTERY_ADC_PIN);
  float v_adc = adcToVoltage(raw);
  return v_adc * BAT_DIVIDER_RATIO;
}

float batteryPctFromVoltage(float v) {
  if (v >= BATTERY_MAX_VOLT) return 100.0f;
  if (v <= BATTERY_MIN_VOLT) return 0.0f;
  return ((v - BATTERY_MIN_VOLT) / (BATTERY_MAX_VOLT - BATTERY_MIN_VOLT)) * 100.0f;
}

float readSolarVoltage() {
  if (SOLAR_ADC_PIN < 0) return 0.0f;
  int raw = readAdcRaw(SOLAR_ADC_PIN);
  float v_adc = adcToVoltage(raw);
  return v_adc * SOL_DIVIDER_RATIO;
}

float readSolarCurrent_mA() {
  if (SOLAR_CURRENT_PIN < 0) return -1.0f;
  int raw = readAdcRaw(SOLAR_CURRENT_PIN);
  float v_adc = adcToVoltage(raw);
  float v_mV = v_adc * 1000.0f;
  float vzero_mV = (ADC_REF_VOLTAGE / 2.0f) * 1000.0f;
  const float sensitivity_mV_per_A = 185.0f;
  float iA = (v_mV - vzero_mV) / sensitivity_mV_per_A;
  return iA * 1000.0f;
}

int moisturePercentFromRaw(int raw) {
  if (raw <= 0) return 0;
  if (raw >= SOIL_DRY_RAW) return 0;
  if (raw <= SOIL_WET_RAW) return 100;
  float pct = (float)(SOIL_DRY_RAW - raw) / (float)(SOIL_DRY_RAW - SOIL_WET_RAW) * 100.0f;
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;
  return (int)round(pct);
}

// ========== Valve Control ==========
void setValveState(int vidx, bool on) {
  if (vidx < 0 || vidx >= VALVE_COUNT) return;
  int pin = VALVE_PINS[vidx];
  if (pin < 0) return;
  
  pinMode(pin, OUTPUT);
  if (VALVE_ACTIVE_HIGH[vidx]) {
    digitalWrite(pin, on ? HIGH : LOW);
  } else {
    digitalWrite(pin, on ? LOW : HIGH);
  }
  
  valveOpen[vidx] = on;
  Serial.printf("[Valve %d] %s\n", vidx + 1, on ? "OPEN" : "CLOSED");
}

// ========== Telemetry Builder ==========
String buildTelemetry() {
  String tele = "";
  
  // Valve states
  for (int i = 0; i < VALVE_COUNT; ++i) {
    if (VALVE_PINS[i] < 0) continue;
    
    tele += String("V") + String(i + 1) + "=" + (valveOpen[i] ? "OPEN" : "CLOSED");
    
    // Remaining time if open
    if (valveOpen[i] && valveOpenUntilMs[i] > millis()) {
      unsigned long remaining = (valveOpenUntilMs[i] - millis()) / 1000;
      tele += String(",VT") + String(i + 1) + "=" + String(remaining);
    }
    
    // Soil moisture
    int sPin = SOIL_SENSOR_PIN[i];
    if (sPin >= 0) {
      int raw = readAdcRaw(sPin);
      int perc = moisturePercentFromRaw(raw);
      tele += String(",M") + String(i + 1) + "=" + String(perc);
    }
    
    tele += ",";
  }
  
  // Remove trailing comma
  if (tele.endsWith(",")) tele.remove(tele.length() - 1);
  
  // Battery info
  float battV = readBatteryVoltage();
  float battPct = batteryPctFromVoltage(battV);
  tele += String(",BATT=") + String((int)round(battPct));
  tele += String(",BV=") + String(battV, 2);
  
  // Solar info
  float sVolt = readSolarVoltage();
  tele += String(",SOLV=") + String(sVolt, 2);
  
  float sCur = readSolarCurrent_mA();
  if (sCur >= 0) {
    tele += String(",SOLI=") + String((int)round(sCur));
  }
  
  return tele;
}

// ========== LoRa Radio Functions (FIXED) ==========
void OnTxDone(void) {
  Serial.println("[LoRa] TX Done");
  loraTxDoneFlag = true;
  loraTxCount++;
  Radio.Rx(0);
}

void OnTxTimeout(void) {
  Serial.println("[LoRa] TX Timeout");
  Radio.Rx(0);
}

void OnRxDone(uint8_t *payload, uint16_t size, int16_t rssi, int8_t snr) {
  if (size >= BUFFER_SIZE) size = BUFFER_SIZE - 1;
  memcpy(rxpacket, payload, size);
  rxpacket[size] = '\0';
  lastLoraRxMessage = String(rxpacket);
  loraRxFlag = true;
  loraRxCount++;
  lastRssi = rssi;
  lastSnr = snr;
  Serial.printf("[LoRa] RX: %s (RSSI=%d, SNR=%d)\n", rxpacket, rssi, snr);
}

void loraInit() {
  Serial.println("[LoRa] Initializing...");
  
  Mcu.begin(HELTEC_BOARD, SLOW_CLK_TPYE);
  
  RadioEvents.TxDone = OnTxDone;
  RadioEvents.TxTimeout = OnTxTimeout;
  RadioEvents.RxDone = OnRxDone;
  
  Radio.Init(&RadioEvents);
  Radio.SetChannel(RF_FREQUENCY);
  
  Radio.SetTxConfig(MODEM_LORA, TX_OUTPUT_POWER, 0, LORA_BANDWIDTH,
                    LORA_SPREADING_FACTOR, LORA_CODINGRATE,
                    LORA_PREAMBLE_LENGTH, LORA_FIX_LENGTH_PAYLOAD_ON,
                    true, 0, 0, LORA_IQ_INVERSION_ON, 3000);
  
  Radio.SetRxConfig(MODEM_LORA, LORA_BANDWIDTH, LORA_SPREADING_FACTOR,
                    LORA_CODINGRATE, 0, LORA_PREAMBLE_LENGTH,
                    LORA_SYMBOL_TIMEOUT, LORA_FIX_LENGTH_PAYLOAD_ON,
                    0, true, 0, 0, LORA_IQ_INVERSION_ON, true);
  
  Radio.Rx(0);  // *** CRITICAL: Start listening ***
  
  Serial.println("[LoRa] Init OK, listening...");
}

void sendLoRaPacket(const String &msg) {
  snprintf(txpacket, BUFFER_SIZE, "%s", msg.c_str());
  Serial.printf("[LoRa] TX: %s\n", txpacket);
  
  loraTxDoneFlag = false;
  Radio.Send((uint8_t *)txpacket, strlen(txpacket));
  
  // Wait for TX to complete
  unsigned long start = millis();
  while (!loraTxDoneFlag && (millis() - start < 3000)) {
    delay(10);
    Radio.IrqProcess();
  }
}

void processLoRa() {
  Radio.IrqProcess();  // *** CRITICAL: Process radio interrupts ***
  
  if (loraRxFlag) {
    loraRxFlag = false;
    String msg = lastLoraRxMessage;
    msg.trim();
    
    if (msg.length() > 0) {
      handleCommand(msg);
    }
  }
}

// ========== Command Parser ==========
bool parseCommand(const String &msg, uint32_t &mid, String &type, int &node, 
                  String &sched, int &seqIdx, uint32_t &duration) {
  // Expected format: CMD|MID=123|OPEN|N=1,S=SC001,I=0,T=60000
  
  mid = 0; type = ""; node = -1; sched = ""; seqIdx = -1; duration = 0;
  
  if (!msg.startsWith("CMD|")) return false;
  
  std::vector<String> parts;
  int start = 0;
  for (int i = 0; i < (int)msg.length(); ++i) {
    if (msg[i] == '|') {
      parts.push_back(msg.substring(start, i));
      start = i + 1;
    }
  }
  parts.push_back(msg.substring(start));
  
  if (parts.size() < 4) return false;
  
  // Parse MID
  String midPart = parts[1];
  if (!midPart.startsWith("MID=")) return false;
  mid = (uint32_t)midPart.substring(4).toInt();
  
  // Parse TYPE
  type = parts[2];
  
  // Parse key-value pairs
  String kvPart = parts[3];
  int pos = 0;
  while (pos < (int)kvPart.length()) {
    int comma = kvPart.indexOf(',', pos);
    String token = (comma == -1) ? kvPart.substring(pos) : kvPart.substring(pos, comma);
    token.trim();
    
    int eq = token.indexOf('=');
    if (eq > 0) {
      String k = token.substring(0, eq);
      String v = token.substring(eq + 1);
      k.trim(); v.trim();
      
      if (k == "N") node = v.toInt();
      else if (k == "S") sched = v;
      else if (k == "I") seqIdx = v.toInt();
      else if (k == "T") duration = (uint32_t)v.toInt();
    }
    
    if (comma == -1) break;
    pos = comma + 1;
  }
  
  return true;
}

void sendAck(uint32_t mid, const String &type, const String &sched, int seqIndex, const String &extra) {
  String kv = String("N=") + String(NODE_ID) + 
              String(",S=") + safeField(sched) + 
              String(",I=") + String(seqIndex);
  
  String msg = String("ACK|MID=") + String(mid) + 
               String("|") + type + 
               String("|") + kv + 
               String("|OK");
  
  if (extra.length()) {
    msg += String("|") + extra;
  }
  
  sendLoRaPacket(msg);
}

void handleCommand(const String &msg) {
  uint32_t mid = 0;
  String type = "";
  int node = -1;
  String sched = "";
  int seqIdx = -1;
  uint32_t duration = 0;
  
  if (!parseCommand(msg, mid, type, node, sched, seqIdx, duration)) {
    Serial.println("[CMD] Parse failed");
    return;
  }
  
  Serial.printf("[CMD] MID=%u TYPE=%s N=%d S=%s I=%d T=%lu\n", 
                mid, type.c_str(), node, sched.c_str(), seqIdx, duration);
  
  // Check if command is for this node
  if (node != NODE_ID) {
    Serial.printf("[CMD] Not for this node (got %d, I am %d)\n", node, NODE_ID);
    return;
  }
  
  lastSchedId = sched;
  lastSeqIndex = seqIdx;
  
  // Process command
  if (type == "OPEN") {
    // For simplicity, open first enabled valve
    // You can extend this to support V= parameter for multi-valve selection
    int valveIdx = -1;
    for (int i = 0; i < VALVE_COUNT; ++i) {
      if (VALVE_PINS[i] >= 0) {
        valveIdx = i;
        break;
      }
    }
    
    if (valveIdx >= 0) {
      setValveState(valveIdx, true);
      if (duration > 0) {
        valveOpenUntilMs[valveIdx] = millis() + duration;
      } else {
        valveOpenUntilMs[valveIdx] = 0;
      }
      Serial.printf("[CMD] Valve %d opened for %lu ms\n", valveIdx + 1, duration);
    }
    
    sendAck(mid, "OPEN", sched, seqIdx, buildTelemetry());
    
  } else if (type == "CLOSE") {
    // Close all valves
    for (int i = 0; i < VALVE_COUNT; ++i) {
      if (VALVE_PINS[i] >= 0) {
        setValveState(i, false);
        valveOpenUntilMs[i] = 0;
      }
    }
    
    sendAck(mid, "CLOSE", sched, seqIdx, buildTelemetry());
    
  } else if (type == "STATUS") {
    sendAck(mid, "STATUS", sched, seqIdx, buildTelemetry());
    
  } else if (type == "PING") {
    sendAck(mid, "PONG", sched, seqIdx, buildTelemetry());
    
  } else {
    Serial.println("[CMD] Unknown type: " + type);
    sendAck(mid, type, sched, seqIdx, "ERR_UNKNOWN");
  }
}

// ========== Display Functions ==========
String formatUptime() {
  unsigned long s = millis() / 1000;
  unsigned long days = s / 86400;
  int hh = (s / 3600) % 24;
  int mm = (s / 60) % 60;
  int ss = s % 60;
  
  char buf[32];
  if (days > 0) {
    snprintf(buf, sizeof(buf), "%lud %02d:%02d:%02d", days, hh, mm, ss);
  } else {
    snprintf(buf, sizeof(buf), "%02d:%02d:%02d", hh, mm, ss);
  }
  return String(buf);
}

String formatDuration(unsigned long ms) {
  unsigned long s = ms / 1000;
  if (s < 60) {
    return String(s) + "s";
  } else if (s < 3600) {
    int mm = s / 60;
    int ss = s % 60;
    return String(mm) + "m" + String(ss) + "s";
  } else {
    int hh = s / 3600;
    int mm = (s / 60) % 60;
    return String(hh) + "h" + String(mm) + "m";
  }
}

void drawBatteryIcon(int x, int y, float pct) {
  // Battery outline
  display.drawRect(x, y, 20, 10);
  display.drawRect(x + 20, y + 3, 2, 4);
  
  // Fill level
  int fillWidth = (int)((pct / 100.0f) * 18.0f);
  if (fillWidth > 0) {
    display.fillRect(x + 1, y + 1, fillWidth, 8);
  }
  
  // Low battery warning
  if (pct < 20) {
    display.drawString(x + 25, y, "!");
  }
}

void drawSolarIcon(int x, int y, bool active) {
  // Sun rays
  if (active) {
    display.drawLine(x + 5, y, x + 5, y + 2);
    display.drawLine(x + 5, y + 8, x + 5, y + 10);
    display.drawLine(x, y + 5, x + 2, y + 5);
    display.drawLine(x + 8, y + 5, x + 10, y + 5);
    display.drawLine(x + 2, y + 2, x + 3, y + 3);
    display.drawLine(x + 7, y + 7, x + 8, y + 8);
    display.drawLine(x + 2, y + 8, x + 3, y + 7);
    display.drawLine(x + 7, y + 3, x + 8, y + 2);
  }
  
  // Sun circle
  display.drawCircle(x + 5, y + 5, 3);
  if (active) {
    display.fillCircle(x + 5, y + 5, 2);
  }
}

void drawValveIcon(int x, int y, bool open) {
  if (open) {
    // Open valve (vertical line with sides)
    display.drawLine(x + 3, y, x + 3, y + 10);
    display.drawLine(x, y + 3, x + 6, y + 3);
    display.drawLine(x, y + 7, x + 6, y + 7);
    display.fillRect(x + 1, y + 4, 5, 3);
  } else {
    // Closed valve (crossed)
    display.drawRect(x, y, 7, 10);
    display.drawLine(x + 1, y + 1, x + 5, y + 9);
    display.drawLine(x + 5, y + 1, x + 1, y + 9);
  }
}

void drawProgressBar(int x, int y, int width, int height, float pct) {
  display.drawRect(x, y, width, height);
  int fillWidth = (int)((pct / 100.0f) * (float)(width - 2));
  if (fillWidth > 0) {
    display.fillRect(x + 1, y + 1, fillWidth, height - 2);
  }
}

void displayOverviewScreen() {
  display.setFont(ArialMT_Plain_10);
  
  // Header: Node ID + Uptime
  display.drawString(0, 0, "N" + String(NODE_ID) + " " + formatUptime());
  display.drawLine(0, 11, 128, 11);
  
  // Valve status row
  int vx = 0;
  int activeValves = 0;
  for (int i = 0; i < VALVE_COUNT; ++i) {
    if (VALVE_PINS[i] >= 0) {
      drawValveIcon(vx, 14, valveOpen[i]);
      display.setFont(ArialMT_Plain_10);
      display.drawString(vx, 25, String(i + 1));
      
      if (valveOpen[i]) activeValves++;
      
      vx += 20;
    }
  }
  
  if (activeValves > 0) {
    display.setFont(ArialMT_Plain_10);
    display.drawString(vx + 5, 17, String(activeValves) + " OPEN");
  }
  
  // Battery info
  float battV = readBatteryVoltage();
  float battPct = batteryPctFromVoltage(battV);
  drawBatteryIcon(0, 38, battPct);
  display.setFont(ArialMT_Plain_10);
  display.drawString(30, 38, String((int)round(battPct)) + "% " + String(battV, 2) + "V");
  
  // Solar info
  float sVolt = readSolarVoltage();
  bool solarActive = sVolt > 1.0f;
  drawSolarIcon(0, 52, solarActive);
  display.setFont(ArialMT_Plain_10);
  display.drawString(15, 50, "Solar " + String(sVolt, 2) + "V");
  
  // Footer: Screen indicator
  display.setFont(ArialMT_Plain_10);
  display.drawString(110, 54, "1/" + String(SCREEN_COUNT));
}

void displayValvesScreen() {
  display.setFont(ArialMT_Plain_10);
  
  // Header
  display.drawString(0, 0, "VALVES");
  display.drawLine(0, 11, 128, 11);
  
  int y = 14;
  for (int i = 0; i < VALVE_COUNT; ++i) {
    if (VALVE_PINS[i] < 0) continue;
    
    // Valve icon and number
    drawValveIcon(0, y, valveOpen[i]);
    display.drawString(10, y, "V" + String(i + 1) + ":");
    
    // Status
    if (valveOpen[i]) {
      display.drawString(30, y, "OPEN");
      
      // Remaining time
      if (valveOpenUntilMs[i] > millis()) {
        unsigned long remaining = valveOpenUntilMs[i] - millis();
        display.drawString(70, y, formatDuration(remaining));
      } else {
        display.drawString(70, y, "MANUAL");
      }
    } else {
      display.drawString(30, y, "CLOSED");
    }
    
    y += 12;
    if (y > 50) break;
  }
  
  // Footer
  display.drawString(110, 54, "2/" + String(SCREEN_COUNT));
}

void displaySensorsScreen() {
  display.setFont(ArialMT_Plain_10);
  
  // Header
  display.drawString(0, 0, "SENSORS");
  display.drawLine(0, 11, 128, 11);
  
  int y = 14;
  bool hasSensors = false;
  
  for (int i = 0; i < VALVE_COUNT; ++i) {
    int sPin = SOIL_SENSOR_PIN[i];
    if (sPin < 0) continue;
    
    hasSensors = true;
    
    int raw = readAdcRaw(sPin);
    int perc = moisturePercentFromRaw(raw);
    
    // Sensor label
    display.drawString(0, y, "M" + String(i + 1) + ":");
    
    // Moisture bar
    drawProgressBar(20, y + 2, 60, 8, perc);
    
    // Percentage
    display.drawString(85, y, String(perc) + "%");
    
    // Status indicator
    if (perc < 30) {
      display.drawString(110, y, "DRY");
    } else if (perc > 70) {
      display.drawString(110, y, "WET");
    }
    
    y += 12;
    if (y > 50) break;
  }
  
  if (!hasSensors) {
    display.setFont(ArialMT_Plain_10);
    display.drawString(20, 28, "No sensors");
    display.drawString(20, 40, "configured");
  }
  
  // Footer
  display.drawString(110, 54, "3/" + String(SCREEN_COUNT));
}

void displayPowerScreen() {
  display.setFont(ArialMT_Plain_10);
  
  // Header
  display.drawString(0, 0, "POWER");
  display.drawLine(0, 11, 128, 11);
  
  // Battery section
  float battV = readBatteryVoltage();
  float battPct = batteryPctFromVoltage(battV);
  
  display.drawString(0, 14, "Battery:");
  drawProgressBar(50, 16, 75, 8, battPct);
  display.drawString(0, 26, String(battV, 2) + "V");
  display.drawString(50, 26, String((int)round(battPct)) + "%");
  
  // Estimate runtime (assuming 2000mAh battery, 50mA avg draw)
  if (battPct > 0) {
    float remainingAh = 2.0f * (battPct / 100.0f);
    float hoursLeft = remainingAh / 0.05f;
    display.drawString(85, 26, "~" + String((int)hoursLeft) + "h");
  }
  
  // Solar section
  float sVolt = readSolarVoltage();
  float sCur = readSolarCurrent_mA();
  
  display.drawString(0, 38, "Solar:");
  display.drawString(50, 38, String(sVolt, 2) + "V");
  
  if (sCur >= 0) {
    display.drawString(0, 48, "Current:");
    display.drawString(50, 48, String((int)round(sCur)) + "mA");
    
    // Power estimate
    float powerW = (sVolt * sCur) / 1000.0f;
    display.drawString(100, 48, String(powerW, 2) + "W");
  }
  
  // Footer
  display.drawString(110, 54, "4/" + String(SCREEN_COUNT));
}

void displayLoRaScreen() {
  display.setFont(ArialMT_Plain_10);
  
  // Header
  display.drawString(0, 0, "LoRa STATUS");
  display.drawLine(0, 11, 128, 11);
  
  // Frequency
  display.drawString(0, 14, "Freq:");
  display.drawString(50, 14, String(RF_FREQUENCY / 1000000) + " MHz");
  
  // Spreading factor
  display.drawString(0, 26, "SF:");
  display.drawString(50, 26, String(LORA_SPREADING_FACTOR));
  
  // TX Power
  display.drawString(70, 26, "Pwr:");
  display.drawString(100, 26, String(TX_OUTPUT_POWER) + "dBm");
  
  // Message counts
  display.drawString(0, 38, "TX:");
  display.drawString(30, 38, String(loraTxCount));
  display.drawString(60, 38, "RX:");
  display.drawString(85, 38, String(loraRxCount));
  
  // Last RSSI/SNR
  if (loraRxCount > 0) {
    display.drawString(0, 50, "RSSI:");
    display.drawString(35, 50, String(lastRssi) + "dBm");
    display.drawString(75, 50, "SNR:");
    display.drawString(100, 50, String(lastSnr));
  }
  
  // Footer
  display.drawString(110, 54, "5/" + String(SCREEN_COUNT));
}

void displayInit() {
  Serial.println("[Display] Initializing...");
  
  // Turn on display power (Vext)
  VextON();
  delay(100);  // Wait for power to stabilize
  
  // Initialize display
  display.init();
  display.clear();
  display.display();
  
  // Splash screen
  display.setFont(ArialMT_Plain_16);
  display.setTextAlignment(TEXT_ALIGN_LEFT);
  display.drawString(10, 5, "Node Controller");
  display.setFont(ArialMT_Plain_10);
  display.drawString(20, 25, String("Node ID: ") + String(NODE_ID));
  display.drawString(15, 40, "Initializing...");
  display.display();
  
  Serial.println("[Display] Init complete");
}

void displayLoop() {
  unsigned long now = millis();
  if (now - lastDisplayMs < DISPLAY_REFRESH_MS) return;
  lastDisplayMs = now;
  
  display.clear();
  
  switch (currentScreen) {
    case SCREEN_OVERVIEW:
      displayOverviewScreen();
      break;
    case SCREEN_VALVES:
      displayValvesScreen();
      break;
    case SCREEN_SENSORS:
      displaySensorsScreen();
      break;
    case SCREEN_POWER:
      displayPowerScreen();
      break;
    case SCREEN_LORA:
      displayLoRaScreen();
      break;
    default:
      currentScreen = SCREEN_OVERVIEW;
      break;
  }
  
  display.display();
}

void nextScreen() {
  currentScreen = (DisplayScreen)((currentScreen + 1) % SCREEN_COUNT);
  lastDisplayMs = 0; // Force immediate refresh
  Serial.printf("[Display] Switched to screen %d\n", currentScreen);
}

// ========== Button ISR ==========
void IRAM_ATTR buttonISR() {
  unsigned long now = millis();
  if (now - lastButtonMs < DEBOUNCE_MS) return;
  lastButtonMs = now;
  buttonPressed = true;
}

// ========== Periodic Telemetry ==========
void sendPeriodicTelemetry() {
  String tele = buildTelemetry();
  String msg = String("STAT|N=") + String(NODE_ID) + String("|") + tele;
  sendLoRaPacket(msg);
  Serial.println("[Telemetry] Sent periodic update");
}

// ========== Setup ==========
void setup() {
  Serial.begin(115200);
  delay(500);
  
  Serial.println("\n========================================");
  Serial.println("  Node Controller v1.0");
  Serial.println("========================================\n");
  
  // Load preferences
  prefs.begin("nodecfg", false);
  NODE_ID = prefs.getInt("node_id", DEFAULT_NODE_ID);
  Serial.printf("Node ID: %d\n", NODE_ID);
  
  // Initialize valves (all closed)
  for (int i = 0; i < VALVE_COUNT; ++i) {
    if (VALVE_PINS[i] >= 0) {
      setValveState(i, false);
      valveOpenUntilMs[i] = 0;
    }
  }
  
  // Initialize ADC
  analogReadResolution(12);
  
  // Initialize button
  pinMode(BUTTON_PIN, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(BUTTON_PIN), buttonISR, FALLING);
  
  // Initialize display BEFORE LoRa
  displayInit();
  delay(2000);  // Show splash screen
  
  // Initialize LoRa
  loraInit();
  
  Serial.println("✓ Node setup complete\n");
  lastTelemetryMs = millis();
}

// ========== Main Loop ==========
void loop() {
  // Process LoRa incoming
  processLoRa();
  
  // Handle button press (cycle through display screens)
  if (buttonPressed) {
    buttonPressed = false;
    nextScreen();
  }
  
  // Auto-close valves when timer expires
  unsigned long now = millis();
  for (int i = 0; i < VALVE_COUNT; ++i) {
    if (VALVE_PINS[i] >= 0 && valveOpen[i] && 
        valveOpenUntilMs[i] > 0 && now >= valveOpenUntilMs[i]) {
      
      Serial.printf("[Auto-close] Valve %d\n", i + 1);
      setValveState(i, false);
      valveOpenUntilMs[i] = 0;
      
      // Notify main controller
      String msg = String("AUTO_CLOSE|N=") + String(NODE_ID) + 
                   String("|S=") + safeField(lastSchedId) + 
                   String(",I=") + String(lastSeqIndex) + 
                   String(",V=") + String(i + 1);
      sendLoRaPacket(msg);
    }
  }
  
  // Send periodic telemetry
  if (now - lastTelemetryMs >= TELEMETRY_INTERVAL_MS) {
    lastTelemetryMs = now;
    sendPeriodicTelemetry();
  }
  
  // Update display
  displayLoop();
  
  delay(10);
}
