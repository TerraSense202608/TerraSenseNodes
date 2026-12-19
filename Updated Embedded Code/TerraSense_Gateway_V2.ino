// TERRASENSE V2 - THREE-HOP SELF-HEALING GATEWAY
// ESP32 + SX1278 / RA-02, Sandeep Mistry Arduino LoRa, ArduinoJson 7.
// Wire contract: MESH_PROTOCOL_V2.md. Flash matching V2 firmware on all nodes.
// Centralized scheduling; prototype, not a certified warning system.
#include <Arduino.h>
#include <SPI.h>
#include <LoRa.h>
#include <ArduinoJson.h>
#include <stdlib.h>
#include <math.h>
#include <esp_system.h>

// ================= LORA CONFIGURATION =================

#define LORA_SCK 18
#define LORA_MISO 19
#define LORA_MOSI 23
#define LORA_SS 5
#define LORA_RST 13
#define LORA_DIO0 33

#define LORA_FREQUENCY 433E6

// ================= PACKET FIELD COUNTS ================

#define LANDSLIDE_FIELDS 17
#define LANDSLIDE_FIELDS_CTR 18

#define FIRE_FIELDS 6
#define FIRE_FIELDS_CTR 7
#define FIRE_FIELDS_UPDATED 10

#define FLOOD_FIELDS 10
#define FLOOD_FIELDS_UPDATED 11

#define AIR_FIELDS 7
#define AIR_FIELDS_CTR 8

#define MAX_FIELDS 24

#define VERBOSE 0

// Enable for mesh diagnostics.
// Set to 0 when connecting directly to Raspberry Pi.
#define MESH_DEBUG 1

#include <errno.h>

// ===================== COMMON V2 WIRE CONTRACT =====================
#define MESH_MAGIC 0xA5
#define MESH_PROTOCOL_VERSION 2
#define HEADER_SIZE 11
#define MAX_PAYLOAD 244
#define PACKET_REQUEST 1
#define PACKET_DATA 2
#define PACKET_ACK 3                 // Reserved; never transmitted
#define PACKET_HELLO 4
#define PACKET_HELLO_REPLY 5
#define PACKET_TOPOLOGY_REPORT 6
#define GATEWAY_ADDRESS 0
#define BROADCAST_ADDRESS 255
#define TOTAL_NODES 5
#define NODE_COUNT 4

#define BASE_HOP_TIMEOUT 1500UL
#define MAX_ADAPTIVE_TIMEOUT 5500UL
#define POLL_GAP 100UL
#define RETRY_GAP 100UL
#define TX_TIMEOUT_MS 700UL
#define HELLO_INTERVAL_MS 15000UL     // One scanner per interval, fair round robin
#define HELLO_SLOT_MS 400UL
#define HELLO_SLOT_START_MS 100UL
#define DISCOVERY_WINDOW_MS 2500UL
#define REMOTE_DISCOVERY_TIMEOUT 8000UL
#define LINK_STALE_MS 240000UL
#define MAX_REPORT_AGE_MS 3000UL
#define MAX_CANDIDATE_ROUTES 10
#define MAX_ROUTE_ATTEMPTS_PER_POLL 4
#define ALT_PROBE_INTERVAL 8
#define DIRECT_PROBE_INTERVAL 5
#define OFFLINE_THRESHOLD 3
#define OFFLINE_SKIP_CYCLES 2
#define ROUTE_COOLDOWN_MS 15000UL
#define DUP_CACHE_SIZE 64
#define DUP_CACHE_MS 60000UL
#define STATS_INTERVAL_MS 60000UL
#define RADIO_HEALTH_MS 1000UL
#define RADIO_RETRY_MS 5000UL
#define RECOVERY_GUARD_MS 9000UL

// SX127x registers; access via the same SPI bus, only in the foreground.
// No ISR, no private LoRaClass functions, no unbounded synchronous TX.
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

struct LinkMetrics {
  bool active;
  int rssi;
  float snr;
  uint32_t measuredAt;
  uint16_t observations;
};

struct Observation {
  uint8_t from, to;
  int rssi;
  float snr;
  uint32_t age;
};

struct RouteCandidate {
  uint8_t relay1, relay2, hops, id;
  int score;
};

struct RouteRecord {
  uint32_t successes, failures;
  uint16_t consecutiveFailures;
  uint32_t lastFailed, avgRttMs;
};

struct NodeState {
  bool online, everSeen;
  uint8_t lastRelay1, lastRelay2;
  uint8_t skipCyclesRemaining, pollsSinceAltProbe, pollsSinceDirectProbe, probeCursor;
  uint32_t lastSeen, successfulPackets, failedPolls, consecutiveFailures;
  uint32_t e2eSuccesses, e2eFailures, relayedPackets;
};

struct SeenPacket {
  bool valid;
  uint8_t type, source, destination, nextHop, relay1, relay2, ttl;
  uint16_t sequence;
  uint32_t acceptedAt;
};

// One independent record for every ordered route to every sensor.
LinkMetrics topology[TOTAL_NODES][TOTAL_NODES] = {};
RouteRecord routeRecords[TOTAL_NODES][MAX_CANDIDATE_ROUTES] = {};
NodeState nodeStates[TOTAL_NODES] = {};
SeenPacket dupCache[DUP_CACHE_SIZE] = {};
uint8_t dupCacheIdx = 0;

enum Phase : uint8_t { IDLE, POLL_TX, POLL_WAIT, POLL_RETRY, SCAN_TX, SCAN_WAIT };
enum TxPurpose : uint8_t { TX_NONE, TX_POLL, TX_SCAN, TX_HELLO_REPLY };
Phase phase = IDLE;
TxPurpose txPurpose = TX_NONE;

uint8_t currentNode = 1;
uint16_t sequenceCounter = 0, currentSequence = 0;
RouteCandidate activeRoutes[MAX_CANDIDATE_ROUTES] = {};
uint8_t activeRouteIdx = 0, activeRouteCount = 0, probeRouteId = 255;
uint8_t localRetries = 0;
uint32_t requestSentAt = 0, currentTimeout = BASE_HOP_TIMEOUT;
uint32_t nextPollAt = 0, nextRetryAt = 0;

uint8_t nextScanner = 0, scanner = 0;
uint16_t scanSequence = 0;
RouteCandidate scanRoute = {};
uint32_t scanStartedAt = 0, nextScanAt = 0;
bool peerReplyPending = false;
uint32_t peerReplyAt = 0;
int peerReplyRssi = 0;
float peerReplySnr = 0;

bool radioReady = false;
bool recoveryGuard = false;
uint32_t quietUntil = 0, nextRadioInitAt = 0, txStartedAt = 0;
uint32_t lastRadioHealthAt = 0, lastStatsAt = 0;

uint32_t totalReceived = 0, totalRelayed = 0, totalThreeHop = 0;
uint32_t totalFailed = 0, totalDuplicates = 0, totalRadioRecoveries = 0;
uint32_t totalLocalFailures = 0, totalRejected = 0, totalHelloRx = 0;
uint32_t totalReports = 0, totalScanTimeouts = 0, totalCrcErrors = 0;

bool due(uint32_t now, uint32_t deadline) {
  return (int32_t)(now - deadline) >= 0;
}

// =====================================================
// NUMERIC & JSON VALIDATION (PRESERVED)
// =====================================================

void setNumber(JsonDocument &doc, const char *key, const String &value) {
  String v = value;
  v.trim();
  const char *start = v.c_str();
  char *end;
  double number = strtod(start, &end);

  if (v.length() == 0 || end == start || *end != '\0' || !isfinite(number) || fabs(number) > 1.0e12) {
    doc[key] = nullptr;
  } else {
    doc[key] = number;
  }
}

void setInteger(JsonDocument &doc, const char *key, const String &value) {
  String v = value;
  v.trim();
  const char *start = v.c_str();
  char *end;
  long long number = strtoll(start, &end, 10);

  if (v.length() == 0 || end == start || *end != '\0' || number < -2147483648LL || number > 4294967295LL) {
    doc[key] = nullptr;
  } else {
    doc[key] = number;
  }
}

void setBoolean(JsonDocument &doc, const char *key, const String &value) {
  if (value == "1" || value.equalsIgnoreCase("true") || value.equalsIgnoreCase("YES") || value.equalsIgnoreCase("DETECTED")) {
    doc[key] = true;
  } else if (value == "0" || value.equalsIgnoreCase("false") || value.equalsIgnoreCase("NO") || value.equalsIgnoreCase("NOT DETECTED")) {
    doc[key] = false;
  } else {
    doc[key] = nullptr;
  }
}

void copyJsonNumber(JsonDocument &output, const char *outputKey, const JsonDocument &input, const char *inputKey) {
  JsonVariantConst value = input[inputKey];
  if (value.is<double>()) {
    double number = value.as<double>();
    if (isfinite(number) && fabs(number) <= 1.0e12) {
      output[outputKey] = number;
      return;
    }
  }
  output[outputKey] = nullptr;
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

// =====================================================
// COMMON JSON OUTPUT (PRESERVED FOR RASPBERRY PI)
// =====================================================

void setHeader(JsonDocument &doc, const String &nodeID, const String &nodeType, const String &status) {
  doc["node_id"] = nodeID;
  doc["node_type"] = nodeType;
  doc["status"] = status;
  doc["counter"] = -1;
  doc["gw_ms"] = millis();
}

void printJson(JsonDocument &doc, int rssi, float snr, const String &raw) {
  doc["rssi"] = rssi;
  if (isfinite(snr)) {
    doc["snr"] = snr;
  } else {
    doc["snr"] = nullptr;
  }
  doc["online"] = true;
  doc["lastPacket"] = raw;

  String output;
  output.reserve(measureJson(doc) + 1);
  serializeJson(doc, output);
  Serial.println(output);
}

void printLandslideJson(String values[], int fieldCount, int rssi, float snr, const String &raw) {
  JsonDocument doc;
  setHeader(doc, values[0], "landslide", values[1]);
  if (fieldCount == LANDSLIDE_FIELDS_CTR) {
    setInteger(doc, "counter", values[17]);
  }
  setNumber(doc, "tiltX", values[2]);
  setNumber(doc, "tiltY", values[3]);
  setNumber(doc, "maxTilt", values[4]);
  setInteger(doc, "soilRaw", values[5]);
  doc["soilWet"] = values[6];
  setInteger(doc, "rainRaw", values[7]);
  doc["rainDetected"] = values[8];
  setInteger(doc, "hx711Raw", values[9]);
  setNumber(doc, "accX", values[10]);
  setNumber(doc, "accY", values[11]);
  setNumber(doc, "accZ", values[12]);
  setNumber(doc, "gyroX", values[13]);
  setNumber(doc, "gyroY", values[14]);
  setNumber(doc, "gyroZ", values[15]);
  setNumber(doc, "temperature", values[16]);
  printJson(doc, rssi, snr, raw);
}

void printFireJson(String values[], int fieldCount, int rssi, float snr, const String &raw) {
  JsonDocument doc;
  setHeader(doc, values[0], "fire", values[1]);
  if (fieldCount == FIRE_FIELDS_CTR || fieldCount == FIRE_FIELDS_UPDATED) {
    setInteger(doc, "counter", values[6]);
  }
  setBoolean(doc, "flame", values[2]);
  setInteger(doc, "mq2Raw", values[3]);
  setInteger(doc, "smoke", values[3]);
  setNumber(doc, "temperature", values[4]);
  setNumber(doc, "pressure", values[5]);
  doc["mq7Raw"] = nullptr;
  doc["dhtTemperature"] = nullptr;
  doc["humidity"] = nullptr;

  if (fieldCount == FIRE_FIELDS_UPDATED) {
    setInteger(doc, "mq7Raw", values[7]);
    setInteger(doc, "gas", values[7]);
    setNumber(doc, "dhtTemperature", values[8]);
    setNumber(doc, "humidity", values[9]);
  } else {
    setInteger(doc, "gas", values[3]);
  }
  printJson(doc, rssi, snr, raw);
}

void printFloodCsv(String values[], int fieldCount, int rssi, float snr, const String &raw) {
  JsonDocument doc;
  setHeader(doc, "FLOOD03", "flood", values[1]);
  setInteger(doc, "counter", values[9]);
  setNumber(doc, "distance_cm", values[2]);
  setNumber(doc, "water_level_cm", values[3]);
  setInteger(doc, "float_status", values[4]);
  setInteger(doc, "rain_tips", values[5]);
  setNumber(doc, "rainfall_mm", values[6]);
  setNumber(doc, "temperature_c", values[7]);
  setNumber(doc, "humidity_pct", values[8]);
  doc["rise_rate_cm_min"] = nullptr;
  if (fieldCount == FLOOD_FIELDS_UPDATED) {
    setNumber(doc, "rise_rate_cm_min", values[10]);
  }
  printJson(doc, rssi, snr, raw);
}

bool handleJsonPacket(const String &data, int rssi, float snr) {
  JsonDocument input;
  DeserializationError error = deserializeJson(input, data);
  if (error || !input.is<JsonObject>()) {
    return false;
  }

  String nodeID = input["node"] | "";
  String nodeType = input["type"] | "";
  if (nodeID != "FLOOD_01" || nodeType != "flood") {
    return false;
  }

  JsonDocument doc;
  String status = input["status"] | "UNKNOWN";
  setHeader(doc, "FLOOD03", "flood", status);
  doc["source_node_id"] = nodeID;
  doc["counter"] = -1;
  doc["distance_cm"] = nullptr;
  doc["rain_tips"] = nullptr;

  copyJsonNumber(doc, "water_level_cm", input, "waterLevel");
  copyJsonNumber(doc, "rise_rate_cm_min", input, "riseRate");
  copyJsonNumber(doc, "temperature_c", input, "temperature");
  copyJsonNumber(doc, "humidity_pct", input, "humidity");
  copyJsonNumber(doc, "rainfall_mm", input, "rainfall");

  JsonVariantConst floatValue = input["floatSwitch"];
  if (floatValue.is<int>() && (floatValue.as<int>() == 0 || floatValue.as<int>() == 1)) {
    doc["float_status"] = floatValue.as<int>();
  } else {
    doc["float_status"] = nullptr;
  }

  printJson(doc, rssi, snr, data);
  return true;
}

void printAirJson(String values[], int fieldCount, int rssi, float snr, const String &raw) {
  JsonDocument doc;
  setHeader(doc, values[0], "air_pollution", values[1]);
  if (fieldCount == AIR_FIELDS_CTR) {
    setInteger(doc, "counter", values[7]);
  }
  setInteger(doc, "mq135_raw", values[2]);
  setInteger(doc, "mq7_raw", values[3]);
  setInteger(doc, "dust_raw", values[4]);
  setNumber(doc, "temperature_c", values[5]);
  setNumber(doc, "humidity_pct", values[6]);

  bool dhtValid = !doc["temperature_c"].isNull() &&
                  !doc["humidity_pct"].isNull() &&
                  doc["temperature_c"].as<double>() >= -40.0 &&
                  doc["temperature_c"].as<double>() <= 80.0 &&
                  doc["humidity_pct"].as<double>() >= 0.0 &&
                  doc["humidity_pct"].as<double>() <= 100.0;

  if (!dhtValid) {
    doc["temperature_c"] = nullptr;
    doc["humidity_pct"] = nullptr;
  }
  doc["dht_valid"] = dhtValid;
  printJson(doc, rssi, snr, raw);
}

void printBadPacket(const String &data, int fieldCount, int rssi, float snr) {
  Serial.print("BAD,");
  Serial.print(millis());
  Serial.print(",");
  Serial.print(fieldCount);
  Serial.print(",");
  Serial.print(rssi);
  Serial.print(",");
  Serial.println(snr, 2);
}

bool handlePacket(const String &data, int rssi, float snr, uint8_t expectedSource) {
  if (data.startsWith("{")) {
    if (expectedSource == 3 && handleJsonPacket(data, rssi, snr)) {
      return true;
    }
    printBadPacket(data, -1, rssi, snr);
    return false;
  }

  String values[MAX_FIELDS];
  int fieldCount = splitPacket(data, values, MAX_FIELDS);
  if (fieldCount <= 0) {
    printBadPacket(data, fieldCount, rssi, snr);
    return false;
  }

  String nodeID = values[0];
  if (expectedSource == 1 && nodeID == "NODE1" && (fieldCount == LANDSLIDE_FIELDS || fieldCount == LANDSLIDE_FIELDS_CTR)) {
    printLandslideJson(values, fieldCount, rssi, snr, data);
    return true;
  }
  if (expectedSource == 2 && nodeID == "FIRE01" && (fieldCount == FIRE_FIELDS || fieldCount == FIRE_FIELDS_CTR || fieldCount == FIRE_FIELDS_UPDATED)) {
    printFireJson(values, fieldCount, rssi, snr, data);
    return true;
  }
  if (expectedSource == 3 && nodeID == "FLOOD03" && (fieldCount == FLOOD_FIELDS || fieldCount == FLOOD_FIELDS_UPDATED)) {
    printFloodCsv(values, fieldCount, rssi, snr, data);
    return true;
  }
  if (expectedSource == 4 && nodeID == "AIR04" && (fieldCount == AIR_FIELDS || fieldCount == AIR_FIELDS_CTR)) {
    printAirJson(values, fieldCount, rssi, snr, data);
    return true;
  }

  printBadPacket(data, fieldCount, rssi, snr);
  return false;
}


// ===================== PACKET AND PATH VALIDATION =====================
// Relay1 is always closest to gateway. Relay2 is closest to the target.
// TTL = number of radio hops still remaining, including the current hop.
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

void rejectPacket(const char *reason) {
  ++totalRejected;
#if MESH_DEBUG && VERBOSE
  Serial.printf("MESH,REJECT,REASON=%s\n", reason);
#else
  (void)reason;
#endif
}

// ===================== TOPOLOGY / QUALITY =====================
// All rows are directional: topology[transmitter][receiver].
// Relayed RSSI/SNR describe the final physical link, not the entire path.
bool validSignal(long rssi, float snr) {
  return rssi >= -164 && rssi <= 0 && isfinite(snr) && snr >= -32.0f && snr <= 31.75f;
}

void updateLink(uint8_t from, uint8_t to, int rssi, float snr, uint32_t age) {
  if (from >= TOTAL_NODES || to >= TOTAL_NODES || from == to ||
      age >= LINK_STALE_MS || !validSignal(rssi, snr)) return;
  LinkMetrics &m = topology[from][to];
  uint32_t now = millis();
  if (m.active && (uint32_t)(now - m.measuredAt) < age) return;
  m.active = true;
  m.rssi = rssi;
  m.snr = snr;
  m.measuredAt = now - age;
  if (m.observations < 65535) ++m.observations;
}

bool freshLink(uint8_t from, uint8_t to) {
  const LinkMetrics &m = topology[from][to];
  return m.active && (uint32_t)(millis() - m.measuredAt) < LINK_STALE_MS;
}

void expireLinks() {
  for (uint8_t a = 0; a < TOTAL_NODES; ++a)
    for (uint8_t b = 0; b < TOTAL_NODES; ++b)
      if (topology[a][b].active && !freshLink(a, b)) {
        topology[a][b].active = false;
#if MESH_DEBUG
        Serial.printf("MESH,LINK_EXPIRED,FROM=%s,TO=%s\n", nodeNames[a], nodeNames[b]);
#endif
      }
}

int directionScore(uint8_t a, uint8_t b) {
  if (!freshLink(a, b)) return -90;
  const LinkMetrics &m = topology[a][b];
  int quality = constrain(m.rssi + 130, 0, 100) +
                constrain((int)(m.snr * 4) + 40, 0, 80);
  // Age penalty grows continuously to avoid favoring stale measurements.
  uint32_t age = millis() - m.measuredAt;
  return quality - (int)(age / 10000UL);
}

int linkScore(uint8_t a, uint8_t b) {
  bool forward = freshLink(a, b), reverse = freshLink(b, a);
  if (forward && reverse) return min(directionScore(a, b), directionScore(b, a));
  if (forward) return directionScore(a, b) / 2 - 50;
  if (reverse) return directionScore(b, a) / 2 - 50;
  return -90;
}

// Enumerate 1 + 3 + 6 = 10 routes, including UNKNOWN / offline relays.
// No topology assumption can permanently exclude a possible route.
uint8_t enumerateRoutes(uint8_t dest, RouteCandidate out[]) {
  uint8_t n = 0;
  out[n] = {0, 0, 1, n, 0}; ++n;
  for (uint8_t a = 1; a < TOTAL_NODES; ++a) {
    if (a == dest) continue;
    out[n] = {a, 0, 2, n, 0}; ++n;
  }
  for (uint8_t a = 1; a < TOTAL_NODES; ++a) {
    if (a == dest) continue;
    for (uint8_t b = 1; b < TOTAL_NODES; ++b) {
      if (b == dest || b == a) continue;
      out[n] = {a, b, 3, n, 0}; ++n;
    }
  }
  return n;
}

void rankRoutes(uint8_t dest, RouteCandidate out[]) {
  const NodeState &ns = nodeStates[dest];
  uint8_t count = enumerateRoutes(dest, out);
  for (uint8_t i = 0; i < count; ++i) {
    RouteCandidate &r = out[i];
    uint8_t path[4] = {0, 0, 0, 0};
    if (r.relay1) path[1] = r.relay1;
    if (r.relay2) path[2] = r.relay2;
    path[r.hops] = dest;
    int weakest = 200, sum = 0;
    for (uint8_t h = 0; h < r.hops; ++h) {
      int q = linkScore(path[h], path[h+1]);
      weakest = min(weakest, q);
      sum += q;
    }
    const RouteRecord &rec = routeRecords[dest][r.id];
    // Smoothed success rate, end-to-end evidence, cost, recent failures.
    uint32_t total = rec.successes + rec.failures;
    int reliability = (int)((rec.successes + 1UL) * 180UL / (total + 2UL));
    r.score = weakest + sum / (4 * r.hops) + reliability - 35 * (r.hops - 1);
    if (rec.successes) r.score += 45;
    if (ns.online && r.relay1 == ns.lastRelay1 && r.relay2 == ns.lastRelay2) r.score += 35;
    if (rec.consecutiveFailures) {
      r.score -= min((int)rec.consecutiveFailures * 25, 150);
      if ((uint32_t)(millis() - rec.lastFailed) < ROUTE_COOLDOWN_MS) r.score -= 100;
    }
  }
  // Stable descending sort, deterministic on ties.
  for (uint8_t i = 1; i < count; ++i) {
    RouteCandidate x = out[i];
    int j = (int)i - 1;
    while (j >= 0 && out[j].score < x.score) { out[j+1] = out[j]; --j; }
    out[j+1] = x;
  }
}

void moveRouteTo(uint8_t id, uint8_t position) {
  uint8_t i = position;
  while (i < activeRouteCount && activeRoutes[i].id != id) ++i;
  if (i == activeRouteCount) return;
  RouteCandidate r = activeRoutes[i];
  while (i > position) { activeRoutes[i] = activeRoutes[i-1]; --i; }
  activeRoutes[position] = r;
}

void buildCandidateRoutes(uint8_t dest) {
  NodeState &ns = nodeStates[dest];
  rankRoutes(dest, activeRoutes);
  activeRouteCount = MAX_CANDIDATE_ROUTES;
  activeRouteIdx = 0;
  // Periodic first-choice exploration guarantees progress even if the best
  // route never fails. Otherwise reserve the second attempt for exploration.
  if (ns.pollsSinceAltProbe < ALT_PROBE_INTERVAL) ++ns.pollsSinceAltProbe;
  if (ns.lastRelay1 && ns.pollsSinceDirectProbe < DIRECT_PROBE_INTERVAL)
    ++ns.pollsSinceDirectProbe;
  probeRouteId = ns.probeCursor;
  if (ns.pollsSinceAltProbe >= ALT_PROBE_INTERVAL) {
    moveRouteTo(probeRouteId, 0);
    ns.pollsSinceAltProbe = 0;
  } else {
    if (ns.pollsSinceDirectProbe >= DIRECT_PROBE_INTERVAL) moveRouteTo(0, 0);
    if (probeRouteId == activeRoutes[0].id)
      probeRouteId = (probeRouteId + 1) % MAX_CANDIDATE_ROUTES;
    moveRouteTo(probeRouteId, 1);
  }
}

void recordRoute(bool success, uint32_t rtt) {
  RouteRecord &rec = routeRecords[currentNode][activeRoutes[activeRouteIdx].id];
  // Bound history and arithmetic; maintain a decaying long-term ratio.
  if (rec.successes + rec.failures >= 10000UL) {
    rec.successes /= 2;
    rec.failures /= 2;
  }
  if (success) {
    ++rec.successes;
    rec.consecutiveFailures = 0;
    rec.avgRttMs = rec.avgRttMs ? (3 * rec.avgRttMs + rtt) / 4 : rtt;
  } else {
    ++rec.failures;
    if (rec.consecutiveFailures < 65535) ++rec.consecutiveFailures;
    rec.lastFailed = millis();
  }
}

void printRoute(const char *event, uint8_t dest, const RouteCandidate &r, uint16_t seq) {
#if MESH_DEBUG
  Serial.printf("MESH,%s,%s,SEQ=%u,HOPS=%u,ROUTE=GATEWAY",
                event, nodeNames[dest], (unsigned)seq, (unsigned)r.hops);
  if (r.relay1) Serial.printf("->%s", nodeNames[r.relay1]);
  if (r.relay2) Serial.printf("->%s", nodeNames[r.relay2]);
  Serial.printf("->%s,SCORE=%d\n", nodeNames[dest], r.score);
#else
  (void)event; (void)dest; (void)r; (void)seq;
#endif
}

// ===================== BOUNDED RADIO DRIVER =====================
// LoRa.endPacket(true) only starts TX. Read TxDone directly from the SX127x.
// Never call LoRa.parsePacket while TX is active. Only parse an asserted RX_DONE;
// then restore continuous RX, even for CRC errors and rejected frames.
void advanceNode();
void failRadio(const char *reason);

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
  if (!LoRa.begin(LORA_FREQUENCY)) return false;
  LoRa.setTxPower(17);
  LoRa.setSpreadingFactor(7);
  LoRa.setSignalBandwidth(125E3);
  LoRa.setCodingRate4(5);
  LoRa.setPreambleLength(8);
  LoRa.setSyncWord(0x12);
  LoRa.enableCrc();
  radioWrite(SX_IRQ_FLAGS, 0xFF);
  LoRa.receive();
  bool ok = radioRead(SX_VERSION) == 0x12 && (radioRead(SX_OP_MODE) & 0x87) == 0x85;
  lastRadioHealthAt = millis();
  return ok;
}

void advanceNode() {
  phase = IDLE;
  currentNode = currentNode % NODE_COUNT + 1;
  nextPollAt = millis() + POLL_GAP;
}

void failRadio(const char *reason) {
  uint32_t now = millis();
  ++totalRadioRecoveries;
  ++totalLocalFailures;
#if MESH_DEBUG
  Serial.printf("MESH,RADIO_RECOVERY,REASON=%s\n", reason);
#else
  (void)reason;
#endif
  // Do not blame remote routes for a local TX/SPI/radio failure.
  if (phase == POLL_TX || phase == POLL_WAIT || phase == POLL_RETRY) {
    if (localRetries == 0) {
      ++localRetries;
      currentSequence = ++sequenceCounter; // Cancel old transaction; avoid relay cache hits
      phase = POLL_RETRY;
      nextRetryAt = now + RECOVERY_GUARD_MS;
#if MESH_DEBUG
      Serial.printf("MESH,POLL_RESCHEDULED,%s,SEQ=%u\n", nodeNames[currentNode], (unsigned)currentSequence);
#endif
    } else {
#if MESH_DEBUG
      Serial.printf("MESH,POLL_LOCAL_ABORT,%s\n", nodeNames[currentNode]);
#endif
      advanceNode();
    }
  } else if (phase == SCAN_TX || phase == SCAN_WAIT) {
    phase = IDLE;
    nextPollAt = now + RECOVERY_GUARD_MS;
    nextScanAt = now + HELLO_INTERVAL_MS;
  }
  peerReplyPending = false;
  txPurpose = TX_NONE;
  if (radioReady) LoRa.end(); // also ends SPI; reinitialize with the original pins
  radioReady = false;
  recoveryGuard = true;
  quietUntil = now + RECOVERY_GUARD_MS; // Let any old packets/HELLO slots finish
  nextRadioInitAt = now + 100UL;
}

void serviceRadioInit() {
  if (radioReady || !due(millis(), nextRadioInitAt)) return;
  radioReady = initLoRaRadio();
  nextRadioInitAt = millis() + RADIO_RETRY_MS;
#if MESH_DEBUG
  Serial.printf("MESH,RADIO_INIT,%s\n", radioReady ? "READY" : "FAILED");
#endif
}

bool startTx(const MeshPacket &p, TxPurpose purpose) {
  if (!radioReady || txPurpose != TX_NONE || !validHeader(p)) return false;
  if (radioRead(SX_VERSION) != 0x12) { failRadio("SPI_VERSION"); return false; }
  if (!LoRa.beginPacket()) { failRadio("TX_BEGIN"); return false; }
  radioWrite(SX_IRQ_FLAGS, 0xFF);
  uint8_t header[HEADER_SIZE] = {MESH_MAGIC, MESH_PROTOCOL_VERSION, p.type,
    p.source, p.destination, p.nextHop, p.relay1, p.relay2,
    (uint8_t)(p.sequence & 0xFF), (uint8_t)(p.sequence >> 8), p.ttl};
  if (LoRa.write(header, sizeof(header)) != sizeof(header) ||
      LoRa.write((const uint8_t *)p.payload.c_str(), p.payload.length()) != p.payload.length()) {
    failRadio("FIFO_WRITE"); return false;
  }
  txPurpose = purpose;
  txStartedAt = millis();
  if (LoRa.endPacket(true) != 1) { failRadio("TX_START"); return false; }
  return true;
}

void serviceTxCompletion() {
  if (txPurpose == TX_NONE) return;
  uint8_t flags = radioRead(SX_IRQ_FLAGS);
  // A disconnected MISO can return 0xFF; never mistake it for a valid TxDone.
  if (flags & SX_IRQ_TX_DONE) {
    if (radioRead(SX_VERSION) != 0x12) { failRadio("TX_SPI_LOST"); return; }
    radioWrite(SX_IRQ_FLAGS, SX_IRQ_TX_DONE);
    TxPurpose completed = txPurpose;
    txPurpose = TX_NONE;
    LoRa.receive();
    uint32_t now = millis();
    if (completed == TX_POLL) {
      phase = POLL_WAIT;
      requestSentAt = now; // Deadline begins after actual transmission
      NodeState &ns = nodeStates[currentNode];
      if (activeRoutes[activeRouteIdx].id == probeRouteId) {
        ns.probeCursor = (probeRouteId + 1) % MAX_CANDIDATE_ROUTES;
        probeRouteId = 255;
      }
      if (!activeRoutes[activeRouteIdx].relay1) ns.pollsSinceDirectProbe = 0;
    } else if (completed == TX_SCAN) {
      phase = SCAN_WAIT;
      scanStartedAt = now;
    }
    return;
  }
  if ((uint32_t)(millis() - txStartedAt) >= TX_TIMEOUT_MS) failRadio("TX_TIMEOUT");
}

void serviceRadioHealth() {
  uint32_t now = millis();
  if (txPurpose != TX_NONE || (uint32_t)(now - lastRadioHealthAt) < RADIO_HEALTH_MS) return;
  lastRadioHealthAt = now;
  // RF silence is NOT a hardware fault. Verify SPI identity and RX mode.
  if (radioRead(SX_VERSION) != 0x12 || (radioRead(SX_OP_MODE) & 0x87) != 0x85)
    failRadio("RX_MODE_OR_SPI");
}

bool receiveMeshPacket(MeshPacket &p, int &rssi, float &snr) {
  if (txPurpose != TX_NONE || !radioReady) return false;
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

// ===================== SCHEDULED NEIGHBOUR DISCOVERY =====================
// One scanner owns the channel at a time. Gateway either broadcasts its HELLO
// or sends a HELLO/SCAN on a previously successful route to a remote scanner.
// All other nodes respond ONLY in their assigned address slots.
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

void startDiscovery() {
  scanner = nextScanner;
  nextScanner = (nextScanner + 1) % TOTAL_NODES;
  nextScanAt = millis() + HELLO_INTERVAL_MS;
  peerReplyPending = false;
  scanSequence = ++sequenceCounter;
  scanRoute = {0, 0, 1, 0, 0};
  MeshPacket p = {MESH_PROTOCOL_VERSION, PACKET_HELLO, GATEWAY_ADDRESS,
                  BROADCAST_ADDRESS, BROADCAST_ADDRESS, 0, 0, scanSequence, 1, "SLOT=400"};
  if (scanner != GATEWAY_ADDRESS) {
    // Sensor polling is also the recovery mechanism for previously unreachable
    // nodes. Do not waste a long scan on a node with no successful path yet.
    if (!nodeStates[scanner].online) {
#if MESH_DEBUG
      Serial.printf("MESH,SCAN_DEFERRED,%s,REASON=NO_LIVE_ROUTE\n", nodeNames[scanner]);
#endif
      nextPollAt = millis();
      return;
    }
    RouteCandidate candidates[MAX_CANDIDATE_ROUTES];
    enumerateRoutes(scanner, candidates);
    for (const RouteCandidate &r : candidates)
      if (r.relay1 == nodeStates[scanner].lastRelay1 && r.relay2 == nodeStates[scanner].lastRelay2) {
        scanRoute = r;
        break;
      }
    p.destination = scanner;
    p.nextHop = scanRoute.relay1 ? scanRoute.relay1 : scanner;
    p.relay1 = scanRoute.relay1;
    p.relay2 = scanRoute.relay2;
    p.ttl = scanRoute.hops;
    p.payload = "SCAN";
  }
  phase = SCAN_TX;
#if MESH_DEBUG
  Serial.printf("MESH,HELLO_TX,SCANNER=%s,SEQ=%u,HOPS=%u\n",
                nodeNames[scanner], (unsigned)scanSequence, (unsigned)scanRoute.hops);
#endif
  if (!startTx(p, TX_SCAN) && radioReady) failRadio("SCAN_TX_STATE");
}

bool scanOpen() {
  uint32_t elapsed = millis() - scanStartedAt;
  return phase == SCAN_WAIT &&
         elapsed < (scanner == GATEWAY_ADDRESS ? DISCOVERY_WINDOW_MS : REMOTE_DISCOVERY_TIMEOUT);
}

void finishDiscovery(bool reportReceived) {
  if (scanner && !reportReceived) {
    ++totalScanTimeouts;
#if MESH_DEBUG
    Serial.printf("MESH,SCAN_TIMEOUT,%s,SEQ=%u\n", nodeNames[scanner], (unsigned)scanSequence);
#endif
  }
  phase = IDLE;
  peerReplyPending = false;
  nextPollAt = millis() + POLL_GAP;
}

void logHello(const MeshPacket &p, int rssi, float snr) {
  ++totalHelloRx;
#if MESH_DEBUG
  Serial.printf("MESH,HELLO PACKET RECEIVED,TYPE=%u,SOURCE=%s,SEQ=%u,RSSI=%d,SNR=%.2f\n",
                (unsigned)p.type, nodeNames[p.source], (unsigned)p.sequence, rssi, snr);
#else
  (void)p; (void)rssi; (void)snr;
#endif
}

void handleDiscoveryPacket(const MeshPacket &p, int rssi, float snr) {
  if (!scanOpen() || p.sequence != scanSequence || !validSignal(rssi, snr)) return;
  if (p.type == PACKET_HELLO_REPLY && scanner == GATEWAY_ADDRESS) {
    // Direct replies must be addressed to the gateway and in their own slot.
    if (p.source == GATEWAY_ADDRESS || p.destination != GATEWAY_ADDRESS ||
        p.nextHop != GATEWAY_ADDRESS) return;
    uint32_t elapsed = millis() - scanStartedAt;
    uint32_t slot = HELLO_SLOT_START_MS + p.source * HELLO_SLOT_MS;
    if (elapsed + 100UL < slot || elapsed > slot + HELLO_SLOT_MS) {
      rejectPacket("HELLO_SLOT"); return;
    }
    long measuredRssi;
    float measuredSnr;
    if (!parseHelloSignal(p.payload, measuredRssi, measuredSnr)) {
      rejectPacket("HELLO_METRIC"); return;
    }
    if (seenPacket(p)) { ++totalDuplicates; return; }
    updateLink(p.source, GATEWAY_ADDRESS, rssi, snr, 0);
    updateLink(GATEWAY_ADDRESS, p.source, (int)measuredRssi, measuredSnr, elapsed);
    rememberPacket(p);
    logHello(p, rssi, snr);
    return;
  }

  if (p.type == PACKET_HELLO && scanner != GATEWAY_ADDRESS &&
      p.source == scanner && p.destination == BROADCAST_ADDRESS) {
    // Gateway participates as neighbour 0, only for the authorized scan.
    // Its reply is scheduled relative to the scanner's received HELLO.
    if (seenPacket(p)) { ++totalDuplicates; return; }
    // Reserve enough remaining time for the complete slot and report.
    if ((uint32_t)(millis() - scanStartedAt) > REMOTE_DISCOVERY_TIMEOUT - 3500UL) return;
    rememberPacket(p);
    updateLink(scanner, GATEWAY_ADDRESS, rssi, snr, 0);
    peerReplyRssi = rssi;
    peerReplySnr = snr;
    peerReplyAt = millis() + HELLO_SLOT_START_MS;
    peerReplyPending = true;
    logHello(p, rssi, snr);
    return;
  }

  if (p.type == PACKET_TOPOLOGY_REPORT && scanner != GATEWAY_ADDRESS &&
      p.source == scanner && p.destination == GATEWAY_ADDRESS &&
      p.nextHop == GATEWAY_ADDRESS && p.ttl == 1 &&
      p.relay1 == scanRoute.relay1 && p.relay2 == scanRoute.relay2) {
    uint32_t elapsed = millis() - scanStartedAt;
    if (elapsed < DISCOVERY_WINDOW_MS) { rejectPacket("EARLY_REPORT"); return; }
    Observation observations[8];
    int count;
    if (!parseReport(p.payload, scanner, observations, count)) {
      rejectPacket("TOPOLOGY_FORMAT"); return;
    }
    if (seenPacket(p)) { ++totalDuplicates; return; }
    // Use a conservative upper bound for travel after the local scan.
    uint32_t travelUpper = elapsed - DISCOVERY_WINDOW_MS;
    for (int i = 0; i < count; ++i) {
      const Observation &o = observations[i];
      updateLink(o.from, o.to, o.rssi, o.snr, o.age + travelUpper);
    }
    uint8_t physicalSender = p.relay1 ? p.relay1 : p.source;
    updateLink(physicalSender, GATEWAY_ADDRESS, rssi, snr, 0);
    rememberPacket(p);
    ++totalReports;
#if MESH_DEBUG
    Serial.printf("MESH,TOPOLOGY_RX,%s,SEQ=%u,OBSERVATIONS=%d,RSSI=%d,SNR=%.2f\n",
                  nodeNames[scanner], (unsigned)p.sequence, count, rssi, snr);
#endif
    finishDiscovery(true);
  }
}

void serviceDiscovery() {
  if (!scanOpen()) { finishDiscovery(scanner == GATEWAY_ADDRESS); return; }
  if (!peerReplyPending || !due(millis(), peerReplyAt)) return;
  peerReplyPending = false;
  // Missed slot? Skip, rather than collide with a later neighbour.
  if ((uint32_t)(millis() - peerReplyAt) > 100UL) {
#if MESH_DEBUG
    Serial.println("MESH,HELLO_REPLY_SLOT_MISSED");
#endif
    return;
  }
  String metrics = String(peerReplyRssi) + ":" + String(peerReplySnr, 2);
  MeshPacket p = {MESH_PROTOCOL_VERSION, PACKET_HELLO_REPLY, GATEWAY_ADDRESS,
                  scanner, scanner, 0, 0, scanSequence, 1, metrics};
#if MESH_DEBUG
  Serial.printf("MESH,HELLO_REPLY_TX,TO=%s,SEQ=%u\n", nodeNames[scanner], (unsigned)scanSequence);
#endif
  if (!startTx(p, TX_HELLO_REPLY) && radioReady) failRadio("HELLO_REPLY_TX_STATE");
}

// ===================== ROUND ROBIN / FAILURE RECOVERY =====================
void sendCurrentRouteRequest() {
  const RouteCandidate &r = activeRoutes[activeRouteIdx];
  const RouteRecord &rec = routeRecords[currentNode][r.id];
  currentTimeout = BASE_HOP_TIMEOUT * r.hops;
  if (rec.avgRttMs) currentTimeout = max(currentTimeout, (uint32_t)(rec.avgRttMs * 2UL + 500UL));
  currentTimeout = min(currentTimeout, (uint32_t)MAX_ADAPTIVE_TIMEOUT);

  MeshPacket p = {MESH_PROTOCOL_VERSION, PACKET_REQUEST, GATEWAY_ADDRESS, currentNode,
                  r.relay1 ? r.relay1 : currentNode, r.relay1, r.relay2,
                  currentSequence, r.hops, ""};
  phase = POLL_TX;
  printRoute("POLL", currentNode, r, currentSequence);
  if (!startTx(p, TX_POLL) && radioReady) failRadio("POLL_TX_STATE");
}

void pollNextNode() {
  NodeState &ns = nodeStates[currentNode];
  if (ns.skipCyclesRemaining) {
    --ns.skipCyclesRemaining;
#if MESH_DEBUG
    Serial.printf("MESH,SKIP_OFFLINE,%s\n", nodeNames[currentNode]);
#endif
    advanceNode();
    return;
  }
  currentSequence = ++sequenceCounter;
  localRetries = 0;
  buildCandidateRoutes(currentNode);
  sendCurrentRouteRequest();
}

void handleTimeout() {
  // Only called after confirmed TxDone while the local radio remains healthy.
  if (radioRead(SX_VERSION) != 0x12 || (radioRead(SX_OP_MODE) & 0x87) != 0x85) {
    failRadio("RADIO_AT_RESPONSE_DEADLINE"); return;
  }
  const RouteCandidate &r = activeRoutes[activeRouteIdx];
  recordRoute(false, 0);
  ++nodeStates[currentNode].e2eFailures;
  printRoute("ROUTE_FAIL", currentNode, r, currentSequence);
  ++activeRouteIdx;
  if (activeRouteIdx < activeRouteCount && activeRouteIdx < MAX_ROUTE_ATTEMPTS_PER_POLL) {
    phase = POLL_RETRY;
    nextRetryAt = millis() + RETRY_GAP;
    printRoute("REROUTING", currentNode, activeRoutes[activeRouteIdx], currentSequence);
    return;
  }
  NodeState &ns = nodeStates[currentNode];
  ++ns.failedPolls;
  ++ns.consecutiveFailures;
  ++totalFailed;
  if (ns.consecutiveFailures >= OFFLINE_THRESHOLD) {
    ns.online = false;
    ns.skipCyclesRemaining = OFFLINE_SKIP_CYCLES;
#if MESH_DEBUG
    Serial.printf("MESH,NODE_UNAVAILABLE,%s,FAILED_POLLS=%lu\n", nodeNames[currentNode],
                  (unsigned long)ns.consecutiveFailures);
#endif
  } else {
#if MESH_DEBUG
    Serial.printf("MESH,POLL_MISSED,%s,FAILED_POLLS=%lu\n", nodeNames[currentNode],
                  (unsigned long)ns.consecutiveFailures);
#endif
  }
  advanceNode();
}

void handleData(const MeshPacket &p, int rssi, float snr) {
  if (p.destination != GATEWAY_ADDRESS || p.nextHop != GATEWAY_ADDRESS || p.ttl != 1) return;
  if (seenPacket(p)) { ++totalDuplicates; return; }
  if (phase != POLL_WAIT || p.source != currentNode || p.sequence != currentSequence ||
      (uint32_t)(millis() - requestSentAt) >= currentTimeout) return;
  const RouteCandidate &r = activeRoutes[activeRouteIdx];
  if (p.relay1 != r.relay1 || p.relay2 != r.relay2) return;
  String payload = p.payload;
  payload.trim();
  if (!payload.length() || !handlePacket(payload, rssi, snr, p.source)) {
    rejectPacket("SENSOR_FORMAT");
    return;
  }
  // Only a structurally accepted sensor payload is counted as communication.
  // A SENSOR_ERROR / null value is still valid communication, not a safe reading.
  rememberPacket(p);
  NodeState &ns = nodeStates[currentNode];
  bool wasOnline = ns.online, wasSeen = ns.everSeen;
  bool changed = ns.lastRelay1 != r.relay1 || ns.lastRelay2 != r.relay2;
  ns.online = ns.everSeen = true;
  ns.lastRelay1 = r.relay1;
  ns.lastRelay2 = r.relay2;
  ns.lastSeen = millis();
  ns.consecutiveFailures = 0;
  ns.skipCyclesRemaining = 0;
  ++ns.successfulPackets;
  ++ns.e2eSuccesses;
  recordRoute(true, millis() - requestSentAt);
  updateLink(r.relay1 ? r.relay1 : currentNode, GATEWAY_ADDRESS, rssi, snr, 0);
  ++totalReceived;
  if (r.hops > 1) { ++totalRelayed; ++ns.relayedPackets; }
  if (r.hops == 3) ++totalThreeHop;
#if MESH_DEBUG
  Serial.printf("MESH,DATA PACKET RECEIVED,%s,SEQ=%u,RSSI=%d,SNR=%.2f\n",
                nodeNames[currentNode], (unsigned)currentSequence, rssi, snr);
  if (!wasOnline) Serial.printf("MESH,%s,%s\n", wasSeen ? "NODE_REJOIN" : "NODE_ONLINE", nodeNames[currentNode]);
  if (changed && wasSeen) printRoute("ROUTE_SWITCH", currentNode, r, currentSequence);
  if (activeRouteIdx > 0) printRoute("SELF_HEAL", currentNode, r, currentSequence);
#endif
  printRoute("SUCCESS", currentNode, r, currentSequence);
  advanceNode();
}

void printStats() {
#if MESH_DEBUG
  Serial.printf("MESH,STATS,RX=%lu,RELAY=%lu,3HOP=%lu,FAIL=%lu,DUP=%lu,REC=%lu,LOCAL_FAIL=%lu,REJECT=%lu,HELLO_RX=%lu,REPORTS=%lu,SCAN_TIMEOUT=%lu,CRC=%lu\n",
                (unsigned long)totalReceived, (unsigned long)totalRelayed, (unsigned long)totalThreeHop,
                (unsigned long)totalFailed, (unsigned long)totalDuplicates, (unsigned long)totalRadioRecoveries,
                (unsigned long)totalLocalFailures, (unsigned long)totalRejected, (unsigned long)totalHelloRx,
                (unsigned long)totalReports, (unsigned long)totalScanTimeouts, (unsigned long)totalCrcErrors);
  for (uint8_t a = 0; a < TOTAL_NODES; ++a)
    for (uint8_t b = 0; b < TOTAL_NODES; ++b)
      if (freshLink(a, b)) {
        const LinkMetrics &m = topology[a][b];
        Serial.printf("MESH,LINK,FROM=%s,TO=%s,RSSI=%d,SNR=%.2f,AGE_MS=%lu\n",
                      nodeNames[a], nodeNames[b], m.rssi, m.snr, (unsigned long)(millis() - m.measuredAt));
      }
  for (uint8_t n = 1; n < TOTAL_NODES; ++n) {
    const NodeState &s = nodeStates[n];
    Serial.printf("MESH,NODE,%s,ONLINE=%u,RX=%lu,FAIL=%lu,RELAY=%lu,AGE_MS=",
                  nodeNames[n], (unsigned)s.online, (unsigned long)s.successfulPackets,
                  (unsigned long)s.failedPolls, (unsigned long)s.relayedPackets);
    if (s.everSeen) Serial.println((unsigned long)(millis() - s.lastSeen));
    else Serial.println("NEVER");
  }
#endif
}

// ===================== SETUP / COOPERATIVE SCHEDULER =====================
void setup() {
  Serial.begin(115200);
  sequenceCounter = (uint16_t)esp_random();
  uint32_t now = millis();
  nextPollAt = now + 3000UL;
  nextScanAt = now + 3000UL;
  nextRadioInitAt = now;
  lastStatsAt = now;
  // A reboot may occur during an old remote discovery. Stay quiet first.
  recoveryGuard = true;
  quietUntil = now + RECOVERY_GUARD_MS;
#if MESH_DEBUG
  Serial.println("TERRASENSE MESH GATEWAY V2 - 1/2/3 HOPS");
  Serial.println("MESH,CONFIG,FREQ=433MHz,SF=7,BW=125kHz,CR=4/5,CRC=1,HEADER=11");
#endif
}

void loop() {
  serviceRadioInit();
  if (!radioReady) { delay(1); return; }
  serviceTxCompletion();
  if (!radioReady || txPurpose != TX_NONE) { delay(1); return; }

  MeshPacket packet;
  int rssi = 0; float snr = 0;
  if (receiveMeshPacket(packet, rssi, snr) && !recoveryGuard) {
    if (packet.type == PACKET_DATA) handleData(packet, rssi, snr);
    else if (packet.type == PACKET_HELLO || packet.type == PACKET_HELLO_REPLY ||
             packet.type == PACKET_TOPOLOGY_REPORT) handleDiscoveryPacket(packet, rssi, snr);
  }
  if (!radioReady) { delay(1); return; }
  serviceRadioHealth();
  if (!radioReady) { delay(1); return; }

  uint32_t now = millis();
  if (recoveryGuard) {
    if (!due(now, quietUntil)) { delay(1); return; }
    recoveryGuard = false;
  }

  switch (phase) {
    case POLL_WAIT:
      if ((uint32_t)(now - requestSentAt) >= currentTimeout) handleTimeout();
      break;
    case POLL_RETRY:
      if (due(now, nextRetryAt)) sendCurrentRouteRequest();
      break;
    case SCAN_WAIT:
      serviceDiscovery();
      break;
    case IDLE:
      expireLinks();
      if ((uint32_t)(now - lastStatsAt) >= STATS_INTERVAL_MS) {
        printStats();
        lastStatsAt = millis();
      }
      // Never schedule discovery inside a poll, retry, or active scan.
      if (due(millis(), nextPollAt)) {
        if (due(millis(), nextScanAt)) startDiscovery();
        else pollNextNode();
      }
      break;
    case POLL_TX:
    case SCAN_TX:
      // Only TxDone can leave these phases. A timeout enters recovery.
      break;
  }
  delay(1);
}
