// TERRASENSE V2 - LANDSLIDE NODE (NODE1, address 1)
// Matches the finalized TerraSense_Gateway_V2.ino / MESH_PROTOCOL_V2.md.
// Original sensor pins, MPU6050 calibration, HX711, indicator thresholds
// and 18-field CSV retained. Prototype, not a certified warning device.
#include <Arduino.h>
#include <Wire.h>
#include <SPI.h>
#include <LoRa.h>
#include <MPU6050_tockn.h>
#include <HX711.h>
#include <math.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>

#define NODE_ID "NODE1"
#define NODE_ADDRESS 1
#define GATEWAY_ADDRESS 0

// -------------------- Sensor pins --------------------

#define SOIL_PIN       34
#define RAIN_PIN       35

#define HX711_DT       16
#define HX711_SCK      17

#define GREEN_LED      25
#define YELLOW_LED     26
#define RED_LED        27
#define BUZZER         14

#define GREEN_ON       HIGH
#define GREEN_OFF      LOW
#define YELLOW_ON      HIGH
#define YELLOW_OFF     LOW
#define RED_ON         HIGH
#define RED_OFF        LOW
#define BUZZER_ON      LOW
#define BUZZER_OFF     HIGH

#define SOIL_WET_THRESHOLD  2000
#define RAIN_WET_THRESHOLD  2000

#define TILT_WARNING   15.0
#define TILT_DANGER    35.0

// -------------------- LoRa pins/settings --------------------

#define LORA_SCK       18
#define LORA_MISO      19
#define LORA_MOSI      23
#define LORA_SS         5
#define LORA_RST       13
#define LORA_DIO0      33

#define LORA_FREQUENCY 433E6
#define LORA_SYNC_WORD 0x12
#define LORA_TX_POWER  17

#define LORA_FREQ LORA_FREQUENCY

// ================= COMMON V2 MESH PROTOCOL =================
#define MESH_MAGIC 0xA5
#define MESH_PROTOCOL_VERSION 2
#define PACKET_REQUEST 1
#define PACKET_DATA 2
#define PACKET_ACK 3   // Reserved
#define PACKET_HELLO 4
#define PACKET_HELLO_REPLY 5
#define PACKET_TOPOLOGY_REPORT 6
#define HEADER_SIZE 11
#define MAX_PAYLOAD 244
#define BROADCAST_ADDRESS 255
#define TOTAL_NODES 5

#define TURNAROUND_MS 30UL
#define MAX_TURNAROUND_MS 100UL
#define RESPONSE_CACHE_MS 60000UL
#define RESPONSE_CACHE_SIZE 128
#define DUP_CACHE_MS 60000UL
#define DUP_CACHE_SIZE 256
#define HELLO_SLOT_MS 400UL
#define HELLO_SLOT_START_MS 100UL
#define HELLO_SLOT_LATE_MS 100UL
#define DISCOVERY_WINDOW_MS 2500UL
#define MAX_REPORT_AGE_MS 3000UL
#define REMOTE_DISCOVERY_TIMEOUT 8000UL
#define LINK_STALE_MS 240000UL
#define TX_TIMEOUT_MS 700UL
#define RADIO_HEALTH_MS 1000UL
#define RADIO_RETRY_MS 5000UL
#define STATS_INTERVAL_MS 60000UL
#define MESH_DEBUG 1

// Existing test switch: ignore direct own REQUESTs only, normal operation false.
const bool SIMULATE_DIRECT_FAILURE = false;

#define SENSOR_SAMPLE_INTERVAL_MS 100
#define SENSOR_PRINT_INTERVAL_MS 1000
#define HX711_RETRY_INTERVAL_MS 2000

MPU6050 mpu(Wire);
HX711 scale;

bool mpuConnected = false;
bool hx711Connected = false;

float baseTiltX = 0.0;
float baseTiltY = 0.0;

float accX = 0.0;
float accY = 0.0;
float accZ = 0.0;

float gyroX = 0.0;
float gyroY = 0.0;
float gyroZ = 0.0;

float temperature = 0.0;
float relativeTiltX = 0.0;
float relativeTiltY = 0.0;
float maxTilt = 0.0;

int soilValue = 0;
int rainValue = 0;
long hx711Value = 0;

bool soilWet = false;
bool raining = false;

const char *currentStatus = "SAFE";

unsigned long lastSensorSample = 0;
unsigned long lastSensorPrint = 0;
unsigned long lastHX711Retry = 0;
unsigned long lastBuzzerTime = 0;
bool buzzerState = false;

const unsigned long BUZZER_INTERVAL_MS = 300;

bool sampleReady = false;
uint32_t lastLocalIndicatorService = 0;

constexpr uint8_t SX_IRQ_FLAGS = 0x12;
constexpr uint8_t SX_IRQ_TX_DONE = 0x08;
constexpr uint8_t SX_IRQ_RX_DONE = 0x40;
constexpr uint8_t SX_IRQ_CRC_ERROR = 0x20;
constexpr uint8_t SX_VERSION = 0x42;
constexpr uint8_t SX_OP_MODE = 0x01;

const char *const nodeNames[TOTAL_NODES] = {
  "GATEWAY", "NODE1", "FIRE01", "FLOOD03", "AIR04"
};

struct MeshPacket {
  uint8_t version, type, source, destination, nextHop, relay1, relay2;
  uint16_t sequence;
  uint8_t ttl;
  String payload;
};

struct SeenPacket {
  bool valid;
  uint8_t type, source, destination, nextHop, relay1, relay2, ttl;
  uint16_t sequence;
  uint32_t acceptedAt;
};

struct Observation {
  uint8_t from, to;
  int rssi;
  float snr;
  uint32_t age;
};

// ===================== NODE MESH STATE =====================
enum TxPurpose : uint8_t { TX_NONE, TX_OWN_DATA, TX_RELAY, TX_SCAN_BEACON, TX_HELLO_REPLY, TX_REPORT };
enum ScanPhase : uint8_t { SCAN_IDLE, SCAN_BEACON_QUEUED, SCAN_COLLECT, SCAN_REPORT_QUEUED };
struct ResponseEntry {
  bool valid;
  uint16_t sequence;
  uint32_t createdAt;
  String payload;
};
struct Measurement {
  bool valid;
  int rssi;
  float snr;
  uint32_t measuredAt;
};
struct Neighbour {
  Measurement inbound;  // neighbour -> this node
  Measurement outbound; // this node -> neighbour, measured by neighbour
};
struct ScanMeasurement {
  bool valid;
  int receivedRssi;
  float receivedSnr;
  int reportedRssi;
  float reportedSnr;
  uint32_t receivedAt;
};

SeenPacket dupCache[DUP_CACHE_SIZE] = {};
uint16_t dupCacheIdx = 0;
ResponseEntry responseCache[RESPONSE_CACHE_SIZE] = {};
Neighbour neighbours[TOTAL_NODES] = {};
ScanMeasurement scanMeasurements[TOTAL_NODES] = {};

bool loraReady = false;
TxPurpose txPurpose = TX_NONE, queuedPurpose = TX_NONE;
bool pendingTx = false;
MeshPacket queuedPacket = {};
uint32_t txStartedAt = 0, queuedAt = 0, queuedDeadline = 0;
uint32_t nextRadioInitAt = 0, lastRadioHealthAt = 0, lastStatsAt = 0;

ScanPhase scanPhase = SCAN_IDLE;
uint16_t scanSequence = 0;
uint8_t scanRelay1 = 0, scanRelay2 = 0;
uint32_t scanCommandAt = 0, scanStartedAt = 0;

uint32_t ownPackets = 0, relayedPackets = 0, failedPackets = 0;
uint32_t totalDuplicates = 0, totalRejected = 0, totalCrcErrors = 0;
uint32_t totalHelloRx = 0, totalHelloTx = 0, totalReports = 0, totalRadioRecoveries = 0;
uint32_t totalSlotMisses = 0;

bool due(uint32_t now, uint32_t deadline) {
  return (int32_t)(now - deadline) >= 0;
}
void updateIndicators();

float normalizeAngle(float angle) {
  while (angle > 180.0) angle -= 360.0;
  while (angle < -180.0) angle += 360.0;
  return angle;
}

// -------------------- Sensor sampling --------------------

// Called regularly from loop(). No delay() is used here.
// The latest cached readings are sent immediately when polled.
bool i2cDevicePresent(uint8_t address) {
  Wire.beginTransmission(address);
  return (Wire.endTransmission() == 0);
}

void printSensorReadings() {
  Serial.println();
  Serial.println("========== NODE1 SENSOR READINGS ==========");
  Serial.print("MPU6050: "); Serial.println(mpuConnected ? "CONNECTED" : "NOT DETECTED");
  Serial.print("HX711: "); Serial.println(hx711Connected ? "CONNECTED" : "NOT READY");
  Serial.print("Soil raw: "); Serial.print(soilValue);
  Serial.print(" | Soil wet: "); Serial.println(soilWet ? "YES" : "NO");
  Serial.print("Rain raw: "); Serial.print(rainValue);
  Serial.print(" | Raining: "); Serial.println(raining ? "YES" : "NO");
  Serial.print("Tilt X: "); Serial.print(relativeTiltX, 2);
  Serial.print(" | Tilt Y: "); Serial.print(relativeTiltY, 2);
  Serial.print(" | Max tilt: "); Serial.println(maxTilt, 2);
  Serial.print("HX711 raw: "); Serial.println(hx711Value);
  Serial.print("Acceleration XYZ: ");
  Serial.print(accX, 2); Serial.print(", ");
  Serial.print(accY, 2); Serial.print(", ");
  Serial.println(accZ, 2);
  Serial.print("Gyro XYZ: ");
  Serial.print(gyroX, 2); Serial.print(", ");
  Serial.print(gyroY, 2); Serial.print(", ");
  Serial.println(gyroZ, 2);
  Serial.print("Temperature: "); Serial.println(temperature, 2);
  Serial.print("Status: "); Serial.println(currentStatus);
  Serial.println("===========================================");
}

void sampleSensors() {
  unsigned long now = millis();

  if (now - lastSensorSample < SENSOR_SAMPLE_INTERVAL_MS) {
    return;
  }

  lastSensorSample = now;

  soilValue = analogRead(SOIL_PIN);
  rainValue = analogRead(RAIN_PIN);

  soilWet = (soilValue >= 0 &&
             soilValue <= 4095 &&
             soilValue < SOIL_WET_THRESHOLD);

  raining = (rainValue >= 0 &&
             rainValue <= 4095 &&
             rainValue < RAIN_WET_THRESHOLD);

  if (mpuConnected) {
    mpu.update();

    accX = mpu.getAccX();
    accY = mpu.getAccY();
    accZ = mpu.getAccZ();

    gyroX = mpu.getGyroX();
    gyroY = mpu.getGyroY();
    gyroZ = mpu.getGyroZ();

    temperature = mpu.getTemp();

    float tiltX = atan2(accY, accZ) * 180.0 / PI;

    float tiltY = atan2(
      -accX,
      sqrt((accY * accY) + (accZ * accZ))
    ) * 180.0 / PI;

    relativeTiltX = normalizeAngle(tiltX - baseTiltX);
    relativeTiltY = normalizeAngle(tiltY - baseTiltY);

    maxTilt = fmax(fabs(relativeTiltX), fabs(relativeTiltY));
  }

  // Retry HX711 detection if it was unavailable during startup.
  if (!hx711Connected && now - lastHX711Retry >= HX711_RETRY_INTERVAL_MS) {
    lastHX711Retry = now;
    if (scale.is_ready()) {
      hx711Connected = true;
      Serial.println("HX711 is now READY.");
    }
  }

  if (hx711Connected) {
    if (scale.is_ready()) {
      hx711Value = scale.read();
    } else {
      hx711Connected = false;
      Serial.println("HX711 became NOT READY; retrying.");
      lastHX711Retry = now;
    }
  }

  if (maxTilt >= TILT_DANGER) {
    currentStatus = "DANGER";
  } else if (maxTilt >= TILT_WARNING) {
    currentStatus = "WARNING";
  } else {
    currentStatus = "SAFE";
  }

  updateIndicators();

  if (now - lastSensorPrint >= SENSOR_PRINT_INTERVAL_MS) {
    lastSensorPrint = now;
    printSensorReadings();
  }
}

void updateIndicators() {
  digitalWrite(GREEN_LED, GREEN_OFF);
  digitalWrite(YELLOW_LED, YELLOW_OFF);
  digitalWrite(RED_LED, RED_OFF);

  if (maxTilt < TILT_WARNING) {
    digitalWrite(GREEN_LED, GREEN_ON);
  } else if (maxTilt < TILT_DANGER) {
    digitalWrite(YELLOW_LED, YELLOW_ON);
  } else {
    digitalWrite(RED_LED, RED_ON);
  }

  unsigned long now = millis();

  if (maxTilt >= TILT_DANGER) {
    if (now - lastBuzzerTime >= BUZZER_INTERVAL_MS) {
      lastBuzzerTime = now;
      buzzerState = !buzzerState;
      digitalWrite(BUZZER, buzzerState ? BUZZER_ON : BUZZER_OFF);
    }
  } else {
    buzzerState = false;
    digitalWrite(BUZZER, BUZZER_OFF);
    lastBuzzerTime = now;
  }
}

// NODE1's final CSV field is the gateway request sequence, not a separate counter.
String createPayload(uint16_t sequence) {
  if (!sampleReady) {
    String error = String(NODE_ID) + ",SENSOR_ERROR";
    for (uint8_t i = 0; i < 15; ++i) error += ",null";
    error += ","; error += String(sequence);
    return error;
  }
  char payload[MAX_PAYLOAD + 1];
  // 18 CSV fields:
  // NODE1,status,tiltX,tiltY,maxTilt,soilValue,soilWet,
  // rainValue,raining,hx711,accX,accY,accZ,
  // gyroX,gyroY,gyroZ,temperature,sequence
  int written = snprintf(
    payload,
    sizeof(payload),
    "NODE1,%s,%.2f,%.2f,%.2f,%d,%s,%d,%s,%ld,"
    "%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%u",
    currentStatus,
    relativeTiltX,
    relativeTiltY,
    maxTilt,
    soilValue,
    soilWet ? "YES" : "NO",
    rainValue,
    raining ? "YES" : "NO",
    hx711Value,
    accX,
    accY,
    accZ,
    gyroX,
    gyroY,
    gyroZ,
    temperature,
    (unsigned)sequence
  );

  if (written <= 0 || written > MAX_PAYLOAD) return "";
  return String(payload);
}

bool validRoute(uint8_t node, uint8_t r1, uint8_t r2) {
  return node > 0 && node < TOTAL_NODES &&
         r1 < TOTAL_NODES && r2 < TOTAL_NODES &&
         r1 != node && r2 != node &&
         (r2 == 0 || (r1 != 0 && r1 != r2));
}

uint8_t hopCount(uint8_t r1, uint8_t r2) {
  return r2 ? 3 : (r1 ? 2 : 1);
}

// Validate the exact next-hop/TTL pair for every legal path leg.
bool validRoutedLeg(const MeshPacket &p, bool outbound) {
  uint8_t node = outbound ? p.destination : p.source;
  if (!validRoute(node, p.relay1, p.relay2)) return false;
  if (outbound ? p.source != GATEWAY_ADDRESS : p.destination != GATEWAY_ADDRESS) return false;
  uint8_t path[4] = {0, 0, 0, 0};
  uint8_t hops = hopCount(p.relay1, p.relay2);
  if (p.relay1) path[1] = p.relay1;
  if (p.relay2) path[2] = p.relay2;
  path[hops] = node;
  for (uint8_t i = 1; i <= hops; ++i) {
    uint8_t receiver = outbound ? path[i] : path[hops - i];
    if (p.nextHop == receiver && p.ttl == hops - i + 1) return true;
  }
  return false;
}

bool validHeader(const MeshPacket &p) {
  if (p.version != MESH_PROTOCOL_VERSION || p.source >= TOTAL_NODES ||
      p.ttl < 1 || p.ttl > 3 || p.payload.length() > MAX_PAYLOAD) return false;
  switch (p.type) {
    case PACKET_REQUEST:
      return p.payload.length() == 0 && validRoutedLeg(p, true);
    case PACKET_DATA:
    case PACKET_TOPOLOGY_REPORT:
      return p.payload.length() > 0 && validRoutedLeg(p, false);
    case PACKET_HELLO:
      if (p.destination == BROADCAST_ADDRESS) {
        return p.nextHop == BROADCAST_ADDRESS && p.ttl == 1 &&
               p.relay1 == 0 && p.relay2 == 0 && p.payload == "SLOT=400";
      }
      return p.payload == "SCAN" && validRoutedLeg(p, true);
    case PACKET_HELLO_REPLY:
      return p.destination < TOTAL_NODES && p.source != p.destination &&
             p.nextHop == p.destination && p.relay1 == 0 && p.relay2 == 0 &&
             p.ttl == 1 && p.payload.length() > 0;
    default:
      return false;                 // ACK reserved; reject unknown types
  }
}

bool seenPacket(const MeshPacket &p) {
  uint32_t now = millis();
  for (const SeenPacket &s : dupCache) {
    if (s.valid && (uint32_t)(now - s.acceptedAt) < DUP_CACHE_MS &&
        s.type == p.type && s.source == p.source && s.destination == p.destination &&
        s.nextHop == p.nextHop && s.relay1 == p.relay1 && s.relay2 == p.relay2 &&
        s.ttl == p.ttl && s.sequence == p.sequence) return true;
  }
  return false;
}

void rememberPacket(const MeshPacket &p) {
  dupCache[dupCacheIdx] = {true, p.type, p.source, p.destination, p.nextHop,
                          p.relay1, p.relay2, p.ttl, p.sequence, millis()};
  dupCacheIdx = (dupCacheIdx + 1) % DUP_CACHE_SIZE;
}

bool validSignal(long rssi, float snr) {
  return rssi >= -164 && rssi <= 0 && isfinite(snr) && snr >= -32.0f && snr <= 31.75f;
}

int splitPacket(const String &data, String values[], int maxFields) {
  int index = 0;
  int start = 0;
  while (start <= (int)data.length()) {
    if (index >= maxFields) {
      return -1;
    }
    int comma = data.indexOf(',', start);
    if (comma == -1) {
      values[index] = data.substring(start);
      values[index].trim();
      index++;
      break;
    }
    values[index] = data.substring(start, comma);
    values[index].trim();
    index++;
    start = comma + 1;
  }
  return index;
}

bool parseLongStrict(const String &s, long &v) {
  if (!s.length()) return false;
  // decimal integers only, no whitespace or trailing bytes
  unsigned i = (s[0] == '-' || s[0] == '+') ? 1 : 0;
  if (i == s.length()) return false;
  for (; i < s.length(); ++i) if (s[i] < '0' || s[i] > '9') return false;
  char *end;
  errno = 0;
  v = strtol(s.c_str(), &end, 10);
  return errno == 0 && *end == '\0';
}

bool parseFloatStrict(const String &s, float &v) {
  if (!s.length()) return false;
  // Decimal, optional sign, at most one decimal point; no NaN/Inf/exponent.
  unsigned i = (s[0] == '-' || s[0] == '+') ? 1 : 0;
  bool dot = false, digit = false;
  for (; i < s.length(); ++i) {
    if (s[i] == '.' && !dot) dot = true;
    else if (s[i] >= '0' && s[i] <= '9') digit = true;
    else return false;
  }
  if (!digit) return false;
  char *end;
  errno = 0;
  v = strtof(s.c_str(), &end);
  return errno == 0 && *end == '\0' && isfinite(v);
}

int splitColon(const String &s, String parts[], int limit) {
  int start = 0;
  int n = 0;
  while (start <= (int)s.length()) {
    if (n >= limit) return -1;
    int stop = s.indexOf(':', start);
    if (stop == start) return -1;
    if (stop < 0) {
      parts[n++] = s.substring(start);
      return parts[n-1].length() ? n : -1;
    }
    parts[n++] = s.substring(start, stop);
    start = stop + 1;
  }
  return -1;
}

bool parseHelloSignal(const String &payload, long &rssi, float &snr) {
  String f[2];
  return splitColon(payload, f, 2) == 2 && parseLongStrict(f[0], rssi) &&
         parseFloatStrict(f[1], snr) && validSignal(rssi, snr);
}

// Atomic validation: an invalid entry rejects the whole report. Never update
// topology or duplicate cache with a partially validated report.
bool parseReport(const String &payload, uint8_t owner, Observation out[], int &count) {
  count = 0;
  if (payload == "NONE") return true;
  for (unsigned i = 0; i < payload.length(); ++i)
    if (payload[i] == ' ' || payload[i] == '\t' || payload[i] == '\r' || payload[i] == '\n') return false;
  String entries[8]; // up to 4 neighbours, two directions per neighbour
  int n = splitPacket(payload, entries, 8);
  if (n < 1 || n > 8) return false;
  bool present[TOTAL_NODES][TOTAL_NODES] = {};
  for (int i = 0; i < n; ++i) {
    String f[5];
    long a, b, r, age;
    float snr;
    if (splitColon(entries[i], f, 5) != 5 ||
        !parseLongStrict(f[0], a) || !parseLongStrict(f[1], b) ||
        !parseLongStrict(f[2], r) || !parseFloatStrict(f[3], snr) ||
        !parseLongStrict(f[4], age)) return false;
    if (a < 0 || a >= TOTAL_NODES || b < 0 || b >= TOTAL_NODES || a == b ||
        (a != owner && b != owner) || !validSignal(r, snr) ||
        age < 0 || age > (long)MAX_REPORT_AGE_MS || present[a][b]) return false;
    present[a][b] = true;
    out[i] = {(uint8_t)a, (uint8_t)b, (int)r, snr, (uint32_t)age};
  }
  count = n;
  return true;
}

uint8_t radioRead(uint8_t address) {
  SPI.beginTransaction(SPISettings(4000000, MSBFIRST, SPI_MODE0));
  digitalWrite(LORA_SS, LOW);
  SPI.transfer(address & 0x7F);
  uint8_t value = SPI.transfer((uint8_t)0);
  digitalWrite(LORA_SS, HIGH);
  SPI.endTransaction();
  return value;
}

void radioWrite(uint8_t address, uint8_t value) {
  SPI.beginTransaction(SPISettings(4000000, MSBFIRST, SPI_MODE0));
  digitalWrite(LORA_SS, LOW);
  SPI.transfer(address | 0x80);
  SPI.transfer(value);
  digitalWrite(LORA_SS, HIGH);
  SPI.endTransaction();
}

bool initLoRaRadio() {

  SPI.begin(LORA_SCK, LORA_MISO, LORA_MOSI, LORA_SS);

  LoRa.setPins(LORA_SS, LORA_RST, LORA_DIO0);

  LoRa.setSPI(SPI);
  LoRa.setSPIFrequency(4000000);

  delay(500);

  if (!LoRa.begin(LORA_FREQ)) {
    Serial.printf("LORA_BEGIN_FAILED: VERSION=0x%02X\n",
                  (unsigned)radioRead(SX_VERSION));
    return false;
  }

  Serial.println("LORA_BEGIN_SUCCESS");

  LoRa.setTxPower(17);
  LoRa.setSpreadingFactor(7);
  LoRa.setSignalBandwidth(125E3);
  LoRa.setCodingRate4(5);
  LoRa.setPreambleLength(8);
  LoRa.setSyncWord(0x12);
  LoRa.enableCrc();

  radioWrite(SX_IRQ_FLAGS, 0xFF);

  LoRa.receive();

  delay(20);

  uint8_t version = radioRead(SX_VERSION);
  uint8_t mode = radioRead(SX_OP_MODE);

  Serial.printf("RADIO_VERSION=0x%02X\n", (unsigned)version);
  Serial.printf("RADIO_MODE=0x%02X\n", (unsigned)mode);

  lastRadioHealthAt = millis();

  return version == 0x12 && (mode & 0x87) == 0x85;
}
void rejectPacket(const char *reason) {
  ++totalRejected;
#if MESH_DEBUG
  // Avoid per-frame serial flooding under RF interference.
  if (totalRejected == 1 || (totalRejected % 32) == 0)
    Serial.printf("MESH,REJECT,%s,REASON=%s,COUNT=%lu\n", NODE_ID, reason, (unsigned long)totalRejected);
#else
  (void)reason;
#endif
}

void cancelQueuedWork() {
  pendingTx = false;
  queuedPurpose = TX_NONE;
  txPurpose = TX_NONE;
  scanPhase = SCAN_IDLE;
  // Retain response/duplicate caches across radio reinitialization.
}

void failRadio(const char *reason) {
  ++failedPackets;
  ++totalRadioRecoveries;
#if MESH_DEBUG
  Serial.printf("MESH,RADIO_RECOVERY,%s,REASON=%s\n", NODE_ID, reason);
#else
  (void)reason;
#endif
  cancelQueuedWork();
  if (loraReady) LoRa.end();
  loraReady = false;
  nextRadioInitAt = millis() + 100UL;
}

void serviceRadioInit() {
  if (loraReady || !due(millis(), nextRadioInitAt)) return;
  loraReady = initLoRaRadio();
  nextRadioInitAt = millis() + RADIO_RETRY_MS;
#if MESH_DEBUG
  Serial.printf("MESH,RADIO_INIT,%s,%s\n", NODE_ID, loraReady ? "READY" : "FAILED");
#endif
}

bool scheduleTx(const MeshPacket &p, TxPurpose purpose, uint32_t start, uint32_t deadline) {
  if (!loraReady || pendingTx || txPurpose != TX_NONE || purpose == TX_NONE ||
      !validHeader(p) || (int32_t)(millis() - deadline) > 0) return false;
  queuedPacket = p;
  if (queuedPacket.payload != p.payload) { rejectPacket("QUEUE_MEMORY"); return false; }
  queuedPurpose = purpose;
  queuedAt = start;
  queuedDeadline = deadline;
  pendingTx = true;
  return true;
}

bool startTx(const MeshPacket &p, TxPurpose purpose) {
  if (!loraReady || txPurpose != TX_NONE || !validHeader(p)) return false;
  if (radioRead(SX_VERSION) != 0x12) { failRadio("SPI_VERSION"); return false; }
  if (!LoRa.beginPacket()) { failRadio("TX_BEGIN"); return false; }
  radioWrite(SX_IRQ_FLAGS, 0xFF);
  uint8_t header[HEADER_SIZE] = {MESH_MAGIC, MESH_PROTOCOL_VERSION, p.type,
    p.source, p.destination, p.nextHop, p.relay1, p.relay2,
    (uint8_t)(p.sequence & 0xFF), (uint8_t)(p.sequence >> 8), p.ttl};
  if (LoRa.write(header, sizeof(header)) != sizeof(header) ||
      (p.payload.length() && LoRa.write((const uint8_t *)p.payload.c_str(), p.payload.length()) != p.payload.length())) {
    failRadio("FIFO_WRITE"); return false;
  }
  txPurpose = purpose;
  txStartedAt = millis();
  if (LoRa.endPacket(true) != 1) { failRadio("TX_START"); return false; }
  return true;
}

void servicePendingTx() {
  uint32_t now = millis();
  if (!pendingTx || !due(now, queuedAt)) return;
  TxPurpose purpose = queuedPurpose;
  pendingTx = false;
  queuedPurpose = TX_NONE;
  if ((int32_t)(now - queuedDeadline) > 0) {
    ++totalSlotMisses;
    if (purpose == TX_SCAN_BEACON || purpose == TX_REPORT) scanPhase = SCAN_IDLE;
#if MESH_DEBUG
    Serial.printf("MESH,TX_SLOT_MISSED,%s,TYPE=%u,SEQ=%u\n",
                  NODE_ID, (unsigned)queuedPacket.type, (unsigned)queuedPacket.sequence);
#endif
    return;
  }
  if (!startTx(queuedPacket, purpose) && loraReady) failRadio("TX_STATE");
}

void serviceTxCompletion() {
  if (!loraReady || txPurpose == TX_NONE) return;
  uint8_t flags = radioRead(SX_IRQ_FLAGS);
  if (flags & SX_IRQ_TX_DONE) {
    if (radioRead(SX_VERSION) != 0x12) { failRadio("TX_SPI_LOST"); return; }
    radioWrite(SX_IRQ_FLAGS, SX_IRQ_TX_DONE);
    TxPurpose completed = txPurpose;
    txPurpose = TX_NONE;
    LoRa.receive();
    uint32_t now = millis();
    if (completed == TX_SCAN_BEACON) {
      scanStartedAt = now;
      scanPhase = SCAN_COLLECT;
      ++totalHelloTx;
    } else if (completed == TX_HELLO_REPLY) {
      ++totalHelloTx;
    } else if (completed == TX_REPORT) {
      ++totalReports;
      scanPhase = SCAN_IDLE;
    } else if (completed == TX_OWN_DATA) {
      ++ownPackets;
    } else if (completed == TX_RELAY) {
      ++relayedPackets;
    }
#if MESH_DEBUG
    const char *event = completed == TX_OWN_DATA ? "OWN DATA TRANSMITTED" :
                        completed == TX_RELAY ? "PACKET_RELAYED" :
                        completed == TX_SCAN_BEACON ? "HELLO_TX" :
                        completed == TX_HELLO_REPLY ? "HELLO_REPLY_TX" : "TOPOLOGY_TX";
    Serial.printf("MESH,%s,%s,TYPE=%u,SRC=%u,DST=%u,NEXT=%u,R1=%u,R2=%u,SEQ=%u,TTL=%u\n",
                  event, NODE_ID, (unsigned)queuedPacket.type, (unsigned)queuedPacket.source,
                  (unsigned)queuedPacket.destination, (unsigned)queuedPacket.nextHop,
                  (unsigned)queuedPacket.relay1, (unsigned)queuedPacket.relay2,
                  (unsigned)queuedPacket.sequence, (unsigned)queuedPacket.ttl);
    if (completed == TX_OWN_DATA || completed == TX_REPORT) {
      Serial.print("MESH,PAYLOAD,"); Serial.println(queuedPacket.payload);
    }
#endif
    return;
  }
  if ((uint32_t)(millis() - txStartedAt) >= TX_TIMEOUT_MS) failRadio("TX_TIMEOUT");
}

void serviceRadioHealth() {
  uint32_t now = millis();
  if (!loraReady || txPurpose != TX_NONE || (uint32_t)(now - lastRadioHealthAt) < RADIO_HEALTH_MS) return;
  lastRadioHealthAt = now;
  if (radioRead(SX_VERSION) != 0x12 || (radioRead(SX_OP_MODE) & 0x87) != 0x85)
    failRadio("RX_MODE_OR_SPI");
}
bool receiveMeshPacket(MeshPacket &p, int &rssi, float &snr) {
  if (txPurpose != TX_NONE || !loraReady) return false;
  uint8_t flags = radioRead(SX_IRQ_FLAGS);
  if (!(flags & SX_IRQ_RX_DONE)) return false;
  if (radioRead(SX_VERSION) != 0x12) { failRadio("RX_SPI_LOST"); return false; }
  int size = LoRa.parsePacket();
  if (size <= 0) {
    if (flags & SX_IRQ_CRC_ERROR) ++totalCrcErrors;
    LoRa.receive();
    return false;
  }
  rssi = LoRa.packetRssi();
  snr = LoRa.packetSnr();
  uint8_t frame[HEADER_SIZE + MAX_PAYLOAD];
  bool ok = size >= HEADER_SIZE && size <= (int)sizeof(frame);
  // Read bounded bytes only; no infinite read if hardware misbehaves.
  for (int i = 0; ok && i < size; ++i) {
    int value = LoRa.read();
    if (value < 0) { ok = false; break; }
    frame[i] = (uint8_t)value;
  }
  LoRa.receive();
  if (!ok || frame[0] != MESH_MAGIC) { rejectPacket("FRAME"); return false; }
  p.version = frame[1]; p.type = frame[2]; p.source = frame[3];
  p.destination = frame[4]; p.nextHop = frame[5]; p.relay1 = frame[6]; p.relay2 = frame[7];
  p.sequence = (uint16_t)frame[8] | ((uint16_t)frame[9] << 8);
  p.ttl = frame[10];
  p.payload = "";
  if (size > HEADER_SIZE && !p.payload.reserve(size - HEADER_SIZE)) {
    rejectPacket("PAYLOAD_MEMORY"); return false;
  }
  for (int i = HEADER_SIZE; i < size; ++i) {
    if (!frame[i]) { rejectPacket("NUL_PAYLOAD"); return false; }
    p.payload += (char)frame[i];
  }
  if (p.payload.length() != (unsigned)(size - HEADER_SIZE) || !validHeader(p)) {
    rejectPacket("HEADER_OR_PAYLOAD"); return false;
  }
  return true;
}

// ===================== PATH HELPERS AND NEIGHBOUR METRICS =====================
bool outboundType(const MeshPacket &p) {
  return p.type == PACKET_REQUEST || (p.type == PACKET_HELLO && p.destination != BROADCAST_ADDRESS);
}

// Returns physical sender and subsequent hop for this exact routed leg.
// The logical source is NOT necessarily the transmitter on a relayed frame.
bool routedNeighbours(const MeshPacket &p, uint8_t &previous, uint8_t &next) {
  bool outbound = outboundType(p);
  if (!outbound && p.type != PACKET_DATA && p.type != PACKET_TOPOLOGY_REPORT) return false;
  if (!validRoutedLeg(p, outbound) || p.nextHop != NODE_ADDRESS) return false;
  uint8_t target = outbound ? p.destination : p.source;
  uint8_t hops = hopCount(p.relay1, p.relay2);
  uint8_t path[4] = {0, 0, 0, 0};
  if (p.relay1) path[1] = p.relay1;
  if (p.relay2) path[2] = p.relay2;
  path[hops] = target;
  uint8_t index = outbound ? hops - p.ttl + 1 : p.ttl - 1;
  if (path[index] != NODE_ADDRESS) return false;
  previous = outbound ? path[index - 1] : path[index + 1];
  next = p.ttl > 1 ? (outbound ? path[index + 1] : path[index - 1]) : NODE_ADDRESS;
  return true;
}

void recordMeasurement(Measurement &m, int rssi, float snr, uint32_t at) {
  if (!validSignal(rssi, snr)) return;
  uint32_t now = millis();
  if (m.valid && (uint32_t)(now - m.measuredAt) < (uint32_t)(now - at)) return;
  m.valid = true;
  m.rssi = rssi;
  m.snr = snr;
  m.measuredAt = at;
}

void recordInbound(uint8_t neighbour, int rssi, float snr, uint32_t at) {
  if (neighbour >= TOTAL_NODES || neighbour == NODE_ADDRESS) return;
  recordMeasurement(neighbours[neighbour].inbound, rssi, snr, at);
}

void expireNeighbours() {
  uint32_t now = millis();
  for (uint8_t n = 0; n < TOTAL_NODES; ++n) {
    bool had = neighbours[n].inbound.valid || neighbours[n].outbound.valid;
    Measurement &in = neighbours[n].inbound;
    Measurement &out = neighbours[n].outbound;
    if (in.valid && (uint32_t)(now - in.measuredAt) >= LINK_STALE_MS) in.valid = false;
    if (out.valid && (uint32_t)(now - out.measuredAt) >= LINK_STALE_MS) out.valid = false;
#if MESH_DEBUG
    if (had && !in.valid && !out.valid)
      Serial.printf("MESH,NEIGHBOUR_EXPIRED,%s,PEER=%s\n", NODE_ID, nodeNames[n]);
#else
    (void)had;
#endif
  }
}

MeshPacket reverseResponse(const MeshPacket &request, uint8_t type, const String &payload) {
  return {MESH_PROTOCOL_VERSION, type, NODE_ADDRESS, GATEWAY_ADDRESS,
          request.relay2 ? request.relay2 : request.relay1,
          request.relay1, request.relay2, request.sequence,
          hopCount(request.relay1, request.relay2), payload};
}

// Only the addressed sensor creates a payload; relays preserve it byte-for-byte.
bool sendOwnData(const MeshPacket &request, uint32_t receivedAt) {
  uint32_t now = millis();
  ResponseEntry *entry = nullptr;
  for (ResponseEntry &candidate : responseCache) {
    if (candidate.valid && candidate.sequence == request.sequence &&
        (uint32_t)(now - candidate.createdAt) < RESPONSE_CACHE_MS) {
      entry = &candidate; break;
    }
  }
  if (!entry) {
    // Prefer an unused/expired entry, otherwise replace the oldest bounded slot.
    for (ResponseEntry &candidate : responseCache) {
      if (!candidate.valid || (uint32_t)(now - candidate.createdAt) >= RESPONSE_CACHE_MS) {
        entry = &candidate; break;
      }
    }
    if (!entry) {
      entry = &responseCache[0];
      for (ResponseEntry &candidate : responseCache)
        if ((uint32_t)(now - candidate.createdAt) > (uint32_t)(now - entry->createdAt)) entry = &candidate;
    }
    // Original NODE1 uses gateway sequence in field 18; preserve it on every retry.
    String payload = createPayload(request.sequence);
    String fields[18];
    if (payload.length() > MAX_PAYLOAD || splitPacket(payload, fields, 18) != 18 ||
        fields[0] != NODE_ID || fields[1].length() == 0) {
      rejectPacket("SENSOR_PAYLOAD_LENGTH"); return false;
    }
    entry->valid = false;
    entry->payload = payload;
    if (entry->payload != payload) { rejectPacket("RESPONSE_MEMORY"); return false; }
    entry->sequence = request.sequence;
    entry->createdAt = now;
    entry->valid = true;
  }
  // Different valid retry paths reuse exactly the same sample and counter.
  MeshPacket response = reverseResponse(request, PACKET_DATA, entry->payload);
  return scheduleTx(response, TX_OWN_DATA, receivedAt + TURNAROUND_MS, receivedAt + MAX_TURNAROUND_MS);
}

bool forwardPacket(const MeshPacket &p, uint8_t next, uint32_t receivedAt) {
  if (p.ttl <= 1 || p.nextHop != NODE_ADDRESS || p.destination == NODE_ADDRESS ||
      (p.relay1 != NODE_ADDRESS && p.relay2 != NODE_ADDRESS)) return false;
  if (p.type == PACKET_TOPOLOGY_REPORT) {
    Observation observations[8];
    int count = 0;
    if (!parseReport(p.payload, p.source, observations, count)) {
      rejectPacket("TOPOLOGY_FORMAT"); return false;
    }
  }
  MeshPacket forwarded = p;
  forwarded.nextHop = next;
  --forwarded.ttl;
  if (forwarded.payload != p.payload) { rejectPacket("RELAY_MEMORY"); return false; }
  return scheduleTx(forwarded, TX_RELAY, receivedAt + TURNAROUND_MS, receivedAt + MAX_TURNAROUND_MS);
}

// ===================== EXCLUSIVE SCHEDULED HELLO DISCOVERY =====================
bool beginRemoteScan(const MeshPacket &command, uint32_t receivedAt) {
  MeshPacket hello = {MESH_PROTOCOL_VERSION, PACKET_HELLO, NODE_ADDRESS,
                      BROADCAST_ADDRESS, BROADCAST_ADDRESS, 0, 0, command.sequence, 1, "SLOT=400"};
  if (!scheduleTx(hello, TX_SCAN_BEACON, receivedAt + TURNAROUND_MS, receivedAt + MAX_TURNAROUND_MS))
    return false;
  scanSequence = command.sequence;
  scanRelay1 = command.relay1;
  scanRelay2 = command.relay2;
  scanCommandAt = receivedAt;
  scanPhase = SCAN_BEACON_QUEUED;
  for (auto &m : scanMeasurements) m = {};
  return true;
}

void logHello(const MeshPacket &p, int rssi, float snr) {
  ++totalHelloRx;
#if MESH_DEBUG
  Serial.printf("MESH,HELLO PACKET RECEIVED,%s,TYPE=%u,SRC=%s,SEQ=%u,RSSI=%d,SNR=%.2f\n",
                NODE_ID, (unsigned)p.type, nodeNames[p.source], (unsigned)p.sequence, rssi, snr);
#else
  (void)p; (void)rssi; (void)snr;
#endif
}

void handleHelloBroadcast(const MeshPacket &p, int rssi, float snr, uint32_t receivedAt) {
  if (p.source == NODE_ADDRESS || !validSignal(rssi, snr) ||
      scanPhase != SCAN_IDLE || pendingTx) return;
  if (seenPacket(p)) { ++totalDuplicates; return; }
  uint32_t slot = receivedAt + HELLO_SLOT_START_MS + NODE_ADDRESS * HELLO_SLOT_MS;
  String metrics = String(rssi) + ":" + String(snr, 2);
  long checkedRssi;
  float checkedSnr;
  if (!parseHelloSignal(metrics, checkedRssi, checkedSnr)) return;
  MeshPacket reply = {MESH_PROTOCOL_VERSION, PACKET_HELLO_REPLY, NODE_ADDRESS,
                      p.source, p.source, 0, 0, p.sequence, 1, metrics};
  if (!scheduleTx(reply, TX_HELLO_REPLY, slot, slot + HELLO_SLOT_LATE_MS)) return;
  rememberPacket(p);
  recordInbound(p.source, rssi, snr, receivedAt);
  logHello(p, rssi, snr);
}

void handleHelloReply(const MeshPacket &p, int rssi, float snr, uint32_t receivedAt) {
  if (scanPhase != SCAN_COLLECT || p.sequence != scanSequence ||
      p.destination != NODE_ADDRESS || p.nextHop != NODE_ADDRESS ||
      !validSignal(rssi, snr)) return;
  uint32_t elapsed = receivedAt - scanStartedAt;
  uint32_t slot = HELLO_SLOT_START_MS + p.source * HELLO_SLOT_MS;
  if (elapsed >= DISCOVERY_WINDOW_MS || elapsed + 100UL < slot || elapsed > slot + HELLO_SLOT_MS) {
    rejectPacket("HELLO_SLOT"); return;
  }
  long measuredRssi;
  float measuredSnr;
  if (!parseHelloSignal(p.payload, measuredRssi, measuredSnr)) {
    rejectPacket("HELLO_METRIC"); return;
  }
  if (seenPacket(p) || scanMeasurements[p.source].valid) { ++totalDuplicates; return; }
  rememberPacket(p);
  scanMeasurements[p.source] = {true, rssi, snr, (int)measuredRssi, measuredSnr, receivedAt};
  recordInbound(p.source, rssi, snr, receivedAt);
  recordMeasurement(neighbours[p.source].outbound, (int)measuredRssi, measuredSnr, scanStartedAt);
  logHello(p, rssi, snr);
}

bool appendObservation(String &payload, uint8_t from, uint8_t to, int rssi, float snr, uint32_t age) {
  if (!validSignal(rssi, snr) || age > MAX_REPORT_AGE_MS) return false;
  char entry[48];
  int len = snprintf(entry, sizeof(entry), "%u:%u:%d:%.2f:%lu",
                     (unsigned)from, (unsigned)to, rssi, snr, (unsigned long)age);
  if (len <= 0 || len >= (int)sizeof(entry)) return false;
  unsigned before = payload.length();
  unsigned expected = before + (before ? 1 : 0) + (unsigned)len;
  if (expected > MAX_PAYLOAD) return false;
  if (before) payload += ",";
  payload += entry;
  return payload.length() == expected;
}

void serviceScan() {
  if (scanPhase != SCAN_COLLECT) return;
  uint32_t now = millis();
  uint32_t windowEnd = scanStartedAt + DISCOVERY_WINDOW_MS;
  if (!due(now, windowEnd)) return;
  // Window end +100 ms is a hard local deadline. No out-of-slot report.
  if ((int32_t)(now - (windowEnd + MAX_TURNAROUND_MS)) > 0 ||
      (uint32_t)(now - scanCommandAt) > REMOTE_DISCOVERY_TIMEOUT - 2500UL) {
    scanPhase = SCAN_IDLE;
    ++totalSlotMisses;
    return;
  }
  String report;
  if (!report.reserve(MAX_PAYLOAD)) { scanPhase = SCAN_IDLE; rejectPacket("REPORT_MEMORY"); return; }
  for (uint8_t peer = 0; peer < TOTAL_NODES; ++peer) {
    const ScanMeasurement &m = scanMeasurements[peer];
    if (!m.valid) continue;
    if (!appendObservation(report, peer, NODE_ADDRESS, m.receivedRssi, m.receivedSnr, now - m.receivedAt) ||
        !appendObservation(report, NODE_ADDRESS, peer, m.reportedRssi, m.reportedSnr, now - scanStartedAt)) {
      scanPhase = SCAN_IDLE;
      rejectPacket("REPORT_BUILD");
      return;
    }
  }
  if (!report.length()) report = "NONE";
  Observation observations[8];
  int count = 0;
  if (!parseReport(report, NODE_ADDRESS, observations, count)) {
    scanPhase = SCAN_IDLE; rejectPacket("REPORT_FORMAT"); return;
  }
  MeshPacket command = {MESH_PROTOCOL_VERSION, PACKET_HELLO, GATEWAY_ADDRESS, NODE_ADDRESS,
                        NODE_ADDRESS, scanRelay1, scanRelay2, scanSequence, 1, "SCAN"};
  MeshPacket packet = reverseResponse(command, PACKET_TOPOLOGY_REPORT, report);
  if (scheduleTx(packet, TX_REPORT, windowEnd + TURNAROUND_MS, windowEnd + MAX_TURNAROUND_MS))
    scanPhase = SCAN_REPORT_QUEUED;
  else
    scanPhase = SCAN_IDLE;
}

// ===================== INPUT ROUTER =====================
void handleMeshPacket(const MeshPacket &p, int rssi, float snr, uint32_t receivedAt) {
  if (!validHeader(p)) { rejectPacket("HEADER"); return; }
  if (p.type == PACKET_HELLO && p.destination == BROADCAST_ADDRESS) {
    handleHelloBroadcast(p, rssi, snr, receivedAt);
    return;
  }
  if (p.type == PACKET_HELLO_REPLY) {
    handleHelloReply(p, rssi, snr, receivedAt);
    return;
  }
  if (p.nextHop != NODE_ADDRESS || scanPhase != SCAN_IDLE || pendingTx) return;
  uint8_t previous, next;
  if (!routedNeighbours(p, previous, next)) { rejectPacket("PATH"); return; }
  if (seenPacket(p)) { ++totalDuplicates; return; }
  bool accepted = false;
  if (p.destination == NODE_ADDRESS && p.ttl == 1) {
    if (p.type == PACKET_REQUEST) {
      if (SIMULATE_DIRECT_FAILURE && !p.relay1) {
#if MESH_DEBUG
        Serial.println("MESH,TEST_DIRECT_REQUEST_IGNORED");
#endif
        return;
      }
      accepted = sendOwnData(p, receivedAt);
#if MESH_DEBUG
      if (accepted) Serial.printf("MESH,GATEWAY REQUEST RECEIVED,%s,SEQ=%u,R1=%u,R2=%u\n",
                                 NODE_ID, (unsigned)p.sequence, (unsigned)p.relay1, (unsigned)p.relay2);
#endif
    } else if (p.type == PACKET_HELLO) {
      accepted = beginRemoteScan(p, receivedAt);
      if (accepted) logHello(p, rssi, snr);
    }
  } else if (p.ttl > 1) {
    accepted = forwardPacket(p, next, receivedAt);
  }
  if (accepted) {
    rememberPacket(p);
    recordInbound(previous, rssi, snr, receivedAt);
  }
}

void printMeshStats() {
#if MESH_DEBUG
  Serial.printf("MESH,STATS,%s,OWN=%lu,RELAY=%lu,HELLO_RX=%lu,HELLO_TX=%lu,REPORTS=%lu,FAIL=%lu,DUP=%lu,REJECT=%lu,REC=%lu,CRC=%lu,SLOT_MISS=%lu\n",
                NODE_ID, (unsigned long)ownPackets, (unsigned long)relayedPackets,
                (unsigned long)totalHelloRx, (unsigned long)totalHelloTx, (unsigned long)totalReports,
                (unsigned long)failedPackets, (unsigned long)totalDuplicates, (unsigned long)totalRejected,
                (unsigned long)totalRadioRecoveries, (unsigned long)totalCrcErrors, (unsigned long)totalSlotMisses);
  for (uint8_t peer = 0; peer < TOTAL_NODES; ++peer) {
    const Neighbour &n = neighbours[peer];
    if (n.inbound.valid)
      Serial.printf("MESH,LINK,FROM=%s,TO=%s,RSSI=%d,SNR=%.2f,AGE_MS=%lu\n", nodeNames[peer], NODE_ID,
                    n.inbound.rssi, n.inbound.snr, (unsigned long)(millis() - n.inbound.measuredAt));
    if (n.outbound.valid)
      Serial.printf("MESH,LINK,FROM=%s,TO=%s,RSSI=%d,SNR=%.2f,AGE_MS=%lu\n", NODE_ID, nodeNames[peer],
                    n.outbound.rssi, n.outbound.snr, (unsigned long)(millis() - n.outbound.measuredAt));
  }
#endif
}

void serviceMesh() {
  serviceRadioInit();
  if (!loraReady) return;
  serviceTxCompletion();
  if (!loraReady || txPurpose != TX_NONE) return;
  MeshPacket packet;
  int rssi = 0;
  float snr = 0;
  if (receiveMeshPacket(packet, rssi, snr)) handleMeshPacket(packet, rssi, snr, millis());
  if (!loraReady) return;
  serviceRadioHealth();
  if (!loraReady) return;
  serviceScan();
  servicePendingTx();
  if (!loraReady || pendingTx || txPurpose != TX_NONE || scanPhase != SCAN_IDLE) return;
  expireNeighbours();
  if ((uint32_t)(millis() - lastStatsAt) >= STATS_INTERVAL_MS) {
    printMeshStats();
    lastStatsAt = millis();
  }
}

// ===================== SETUP / LOOP =====================
void setup() {
  Serial.begin(115200);

  analogReadResolution(12);
  pinMode(SOIL_PIN, INPUT);
  pinMode(RAIN_PIN, INPUT);

  pinMode(GREEN_LED, OUTPUT);
  pinMode(YELLOW_LED, OUTPUT);
  pinMode(RED_LED, OUTPUT);
  pinMode(BUZZER, OUTPUT);

  digitalWrite(GREEN_LED, GREEN_OFF);
  digitalWrite(YELLOW_LED, YELLOW_OFF);
  digitalWrite(RED_LED, RED_OFF);
  digitalWrite(BUZZER, BUZZER_OFF);

  Wire.begin(21, 22);

  Serial.println();
  Serial.println("======================================");
  Serial.println("       TERRASENSE LANDSLIDE NODE 1 V2");
  Serial.println("======================================");

  // MPU6050 initialization: verify the I2C device before using it.
  Serial.println("Checking MPU6050 at I2C address 0x68...");
  if (i2cDevicePresent(0x68)) {
    mpu.begin();
    Serial.println("Keep MPU6050 completely still during calibration...");
    mpu.calcGyroOffsets(true);
    mpu.update();

    float ax = mpu.getAccX();
    float ay = mpu.getAccY();
    float az = mpu.getAccZ();

    baseTiltX = atan2(ay, az) * 180.0 / PI;
    baseTiltY = atan2(-ax, sqrt((ay * ay) + (az * az))) * 180.0 / PI;
    mpuConnected = true;
    Serial.println("MPU6050: CONNECTED; base tilt stored.");
  } else {
    mpuConnected = false;
    Serial.println("ERROR: MPU6050 not detected. Check 3.3V, GND, SDA=21, SCL=22.");
  }

  // HX711 initialization. It will be checked again if not ready now.
  Serial.println("Checking HX711...");
  scale.begin(HX711_DT, HX711_SCK);
  if (scale.is_ready()) {
    hx711Connected = true;
    hx711Value = scale.read();
    Serial.println("HX711: CONNECTED");
  } else {
    hx711Connected = false;
    lastHX711Retry = millis();
    Serial.println("HX711: NOT READY; automatic retry enabled.");
  }

  // Initialize V2 radio using original pins. Recovery stays in foreground loop.
  nextRadioInitAt = millis();
  lastStatsAt = millis();
  serviceRadioInit();

  // Preserve initial snapshot and original calibration sequence.
  lastSensorSample = millis() - SENSOR_SAMPLE_INTERVAL_MS;
  lastSensorPrint = millis();
  sampleSensors();
  sampleReady = true;
  printSensorReadings();
  lastLocalIndicatorService = millis();
  Serial.println("MESH V2 | 1/2/3 HOPS | HELLO | TOPOLOGY | POLL-ONLY DATA");
}

void loop() {
  serviceMesh();

  // NODE1 local alarms remain active during discovery. Give exact TX slots
  // priority, but use the rest of the discovery window for local sensing.
  // No sensor I/O while radio TX is in flight, to restore RX promptly.
  uint32_t now = millis();
  bool roomBeforeTx = !pendingTx || (int32_t)(queuedAt - now) > 100;
  bool roomBeforeReport = scanPhase != SCAN_COLLECT ||
      (int32_t)((scanStartedAt + DISCOVERY_WINDOW_MS) - now) > 100;
  if (txPurpose == TX_NONE && roomBeforeTx && roomBeforeReport) sampleSensors();
  // Maintain original buzzer/LED update rate even when sensor I/O is deferred.
  if ((uint32_t)(millis() - lastLocalIndicatorService) >= SENSOR_SAMPLE_INTERVAL_MS) {
    lastLocalIndicatorService = millis();
    updateIndicators();
  }
  delay(1);
}
