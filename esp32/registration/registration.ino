// ---------------------------------------------------------------------------
// SmartClass registration device — headless enrollment-only firmware.
//
// Hardware: ESP32 devkit + AS608-family fingerprint sensor ONLY.
//   Sensor TX -> GPIO16 (ESP RX2), Sensor RX -> GPIO17 (ESP TX2), 3.3V + GND.
//   Status LED: onboard GPIO2. No LCD, keypad, DHT, IR, GSM, buzzer or relay.
//
// Purpose: this device is selected as the portal's enrollment scanner. It
// polls for an admin-authorized enrollment operation, captures the faculty
// fingerprint (two placements), stores it in the globally assigned slot,
// finishes the guarded enrollment, and uploads the template blob for
// distribution to classroom scanners. It never posts attendance scans.
//
// Build: open this folder in the Arduino IDE (board: ESP32 Dev Module) and
// upload — the shared protocol headers are mirrored into this folder by
// sync-shared-headers.ps1. After changing any header in esp32\smartclass,
// rerun that script so the copies here stay identical.
//   arduino-cli alternative:
//   arduino-cli compile --fqbn esp32:esp32:esp32 D:\SmartClassAC\esp32\registration
//
// Serial console (115200, newline line ending):
//   STATUS                     show pairing, WiFi, server and sensor state
//   SC-PAIR <adminPin> <code>  pair using the portal admin PIN + pairing code
//   SC-KEY-INFO / SC-KEY-BEGIN used by scripts\provision-enrollment-key.ps1
//   HELP                       list commands
//
// Enrollment flow (no on-device controls):
//   1. Portal: prepare + authorize enrollment for a teacher (5-minute window).
//   2. This device polls /api/device/enrollment/operation every 5 seconds.
//   3. LED turns solid: faculty places the finger twice as Serial instructs.
//   4. On success the template uploads automatically; LED blinks three times.
//
// LED on GPIO13 (external, admin-facing) mirrored on the onboard GPIO2 LED:
//   off               WiFi/server unavailable or device unpaired
//   slow heartbeat    idle and ready for the next authorized enrollment
//   solid ON          place (or keep) the finger on the sensor
//   OFF mid-capture   lift the finger (between the two placements)
//   3 short blinks    enrolled AND template uploaded — fully done
//   2 long blinks     enrolled, but the template upload failed (retry later)
//   6 rapid blinks    capture failed or enrollment refused — authorize again
// ---------------------------------------------------------------------------

#include <WiFi.h>
#include <Preferences.h>
#include <HTTPClient.h>
#include <esp_system.h>
#include <mbedtls/platform_util.h>
#include "enrollment_auth.h"
#include "enrollment_capture.h"
#include "enrollment_inventory.h"
#include "enrollment_journal.h"
#include "enrollment_sensor.h"
#include "enrollment_recovery.h"
#include "enrollment_step.h"
#include "template_upload.h"
#include "template_install.h"

const char* FIRMWARE_VERSION = "1.0.2";

// --- device config: must match the portal deployment -----------------------
const char* ssid = "WiFi_Nang_Laroza";
const char* password = "Larozawifi01$$$";
const char* baseUrl = "http://192.168.68.113:5062";
const char* deviceApiKey = "dev-device-key-smartclass";  // must match DeviceApi:ApiKey

#define SERIAL_BAUD 115200
#define FINGERPRINT_BAUD 57600
#define FINGERPRINT_RX_PIN 16  // ESP RX <- sensor TX
#define FINGERPRINT_TX_PIN 17  // ESP TX -> sensor RX
#define STATUS_LED_PIN 2      // onboard, mirrors the external LED
#define OPERATION_LED_PIN 13  // external admin-facing status LED

#define OPERATION_POLL_MS 5000
#define HEALTH_POLL_MS 30000
#define INVENTORY_INTERVAL_MS 60000

// LED timing (ms) — tune to taste.
#define LED_HEARTBEAT_PERIOD_MS 2000  // one short pulse every 2 s while idle
#define LED_HEARTBEAT_PULSE_MS 150
#define LED_SUCCESS_BLINK_MS 400      // 3 blinks: enrolled + uploaded
#define LED_WARNING_BLINK_MS 800      // 2 long blinks: enrolled, upload failed
#define LED_ERROR_BLINK_MS 200        // 6 blinks: capture failed / refused

Preferences devicePrefs;
HardwareSerial sensorSerial(2);
char deviceId[24] = "";
bool serverOnline = false;
unsigned long lastHealthCheck = 0;
unsigned long lastOperationPoll = 0;
unsigned long lastInventoryAttempt = 0;
unsigned long lastTemplateInstallAttempt = 0;
// Lengthened after a failure or when distribution is off; reset on success.
unsigned long templateInstallIntervalMs = 60000;

// Serial command / provisioning state
char serialLineBuf[96];
size_t serialLineLen = 0;
bool provisioningKey = false;
unsigned long provisioningStarted = 0;
uint8_t provisioningBuffer[EnrollmentAuth::KeySize + EnrollmentAuth::ChallengeSize];
size_t provisioningLength = 0;

bool retirementBlocked = false;
String retirementDeviceId;

bool isDevicePaired() { return !retirementBlocked && deviceId[0] != '\0'; }

// --------------------------- LED task ----------------------------------------
// HTTP calls block loop() for seconds at a time, so the LED is rendered by a
// dedicated FreeRTOS task from this shared state: a steady mode plus an
// optional one-shot pattern that plays to completion before resuming.

enum class LedSteady : uint8_t { Off, Heartbeat, Solid };
enum class LedPattern : uint8_t { None, Success, Warning, Error };
volatile LedSteady ledSteady = LedSteady::Off;
volatile LedPattern ledPattern = LedPattern::None;

void setLed(bool on) {
  digitalWrite(STATUS_LED_PIN, on ? HIGH : LOW);
  digitalWrite(OPERATION_LED_PIN, on ? HIGH : LOW);
}

void playPattern(int times, int onMs, int offMs) {
  for (int i = 0; i < times; ++i) {
    setLed(true);
    vTaskDelay(pdMS_TO_TICKS(onMs));
    setLed(false);
    vTaskDelay(pdMS_TO_TICKS(offMs));
  }
}

void ledTask(void*) {
  for (;;) {
    LedPattern pattern = ledPattern;
    if (pattern != LedPattern::None) {
      switch (pattern) {
        case LedPattern::Success: playPattern(3, LED_SUCCESS_BLINK_MS, LED_SUCCESS_BLINK_MS); break;
        case LedPattern::Warning: playPattern(2, LED_WARNING_BLINK_MS, LED_SUCCESS_BLINK_MS); break;
        case LedPattern::Error: playPattern(6, LED_ERROR_BLINK_MS, LED_ERROR_BLINK_MS); break;
        default: break;
      }
      ledPattern = LedPattern::None;
      continue;
    }
    switch (ledSteady) {
      case LedSteady::Off: setLed(false); break;
      case LedSteady::Solid: setLed(true); break;
      case LedSteady::Heartbeat:
        setLed((millis() % LED_HEARTBEAT_PERIOD_MS) < LED_HEARTBEAT_PULSE_MS);
        break;
    }
    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

// --------------------------- HTTP helpers -----------------------------------

String extractJsonString(const String& body, const char* key) {
  String needle = String("\"") + key + "\":";
  int i = body.indexOf(needle);
  if (i < 0) return "";
  i += needle.length();
  while (i < (int)body.length() && (body[i] == ' ' || body[i] == '\t')) i++;
  if (i >= (int)body.length()) return "";
  if (body[i] == '"') {
    i++;
    int end = body.indexOf('"', i);
    return end < 0 ? "" : body.substring(i, end);
  }
  int end = i;
  while (end < (int)body.length() && body[end] != ',' && body[end] != '}' && body[end] != ' ') end++;
  return body.substring(i, end);
}

bool extractJsonBool(const String& body, const char* key, bool defaultValue) {
  String value = extractJsonString(body, key);
  return value.length() == 0 ? defaultValue : value.equalsIgnoreCase("true");
}

bool httpGet(const String& path, String& responseBody, int& httpCode) {
  responseBody = "";
  httpCode = -1;
  if (WiFi.status() != WL_CONNECTED) return false;
  String url = String(baseUrl) + path;
  WiFiClient client;
  HTTPClient http;
  http.setConnectTimeout(5000);
  http.setTimeout(8000);
  if (!http.begin(client, url)) return false;
  httpCode = http.GET();
  responseBody = http.getString();
  http.end();
  return httpCode > 0;
}

bool httpPostJson(const String& path, const String& jsonBody, String& responseBody, int& httpCode,
                  bool touchServerOnline = true) {
  responseBody = "";
  httpCode = -1;
  if (WiFi.status() != WL_CONNECTED) {
    if (touchServerOnline) serverOnline = false;
    return false;
  }
  String url = String(baseUrl) + path;
  WiFiClient client;
  HTTPClient http;
  http.setConnectTimeout(8000);
  http.setTimeout(12000);
  if (!http.begin(client, url)) {
    if (touchServerOnline) serverOnline = false;
    return false;
  }
  http.addHeader("Content-Type", "application/json");
  http.addHeader("X-Device-Api-Key", deviceApiKey);
  Serial.printf("POST %s\n", url.c_str());
  httpCode = http.POST(jsonBody);
  responseBody = http.getString();
  if (httpCode <= 0) {
    if (touchServerOnline) serverOnline = false;
    Serial.printf("HTTP failed code=%d err=%s\n", httpCode, http.errorToString(httpCode).c_str());
  } else {
    if (touchServerOnline && httpCode >= 200 && httpCode < 500) serverOnline = true;
    Serial.printf("HTTP %d\n", httpCode);
  }
  http.end();
  return httpCode > 0;
}

bool checkServerHealth() {
  lastHealthCheck = millis();
  String body;
  int httpCode = -1;
  serverOnline = WiFi.status() == WL_CONNECTED && httpGet("/health", body, httpCode) && httpCode == 200;
  return serverOnline;
}

// Fire-and-forget progress telemetry so the portal fingerprint dialog can
// mirror the operation live. Never used for authorization; failures are fine.
volatile uint16_t progressSlot = 0;

void reportProgress(const char* stage) {
  if (!isDevicePaired()) return;
  String response;
  int httpCode = -1;
  String payload = String("{\"deviceId\":\"") + deviceId + "\",\"stage\":\"" + stage +
                   "\",\"slot\":" + String(progressSlot) + "}";
  httpPostJson("/api/device/enrollment/progress", payload, response, httpCode, false);
}

// --------------------------- journal storage --------------------------------

struct EnrollmentJournalStorage {
  EnrollmentJournal::ReadStatus read(EnrollmentJournal::Record& record) {
    if (!devicePrefs.begin("smartclass", false)) return EnrollmentJournal::ReadStatus::Error;
    if (!devicePrefs.isKey("enrollJournal")) {
      devicePrefs.end();
      return EnrollmentJournal::ReadStatus::Empty;
    }
    uint8_t bytes[EnrollmentJournal::AttemptRecordSize];
    size_t length = devicePrefs.getBytesLength("enrollJournal");
    bool ok = (length == EnrollmentJournal::RecordSize || length == EnrollmentJournal::AttemptRecordSize) &&
      devicePrefs.getBytes("enrollJournal", bytes, length) == length;
    devicePrefs.end();
    return ok && (length == EnrollmentJournal::RecordSize
                    ? EnrollmentJournal::decode(bytes, record) : EnrollmentJournal::decodeAttempt(bytes, record))
      ? EnrollmentJournal::ReadStatus::Valid : EnrollmentJournal::ReadStatus::Error;
  }

  bool write(const EnrollmentJournal::Record& record) {
    if (!EnrollmentJournal::valid(record)) return false;
    uint8_t bytes[EnrollmentJournal::AttemptRecordSize];
    uint8_t verified[EnrollmentJournal::AttemptRecordSize];
    size_t length = record.kind == EnrollmentJournal::Kind::ReplacementAttempt
      ? EnrollmentJournal::AttemptRecordSize : EnrollmentJournal::RecordSize;
    if (record.kind == EnrollmentJournal::Kind::ReplacementAttempt) EnrollmentJournal::encodeAttempt(record, bytes);
    else EnrollmentJournal::encode(record, bytes);
    if (!devicePrefs.begin("smartclass", false)) return false;
    bool ok = devicePrefs.putBytes("enrollJournal", bytes, length) == length &&
      devicePrefs.getBytesLength("enrollJournal") == length &&
      devicePrefs.getBytes("enrollJournal", verified, length) == length &&
      memcmp(bytes, verified, length) == 0;
    devicePrefs.end();
    return ok;
  }

  bool clear() {
    if (!devicePrefs.begin("smartclass", false)) return false;
    bool ok = !devicePrefs.isKey("enrollJournal") ||
      (devicePrefs.remove("enrollJournal") && !devicePrefs.isKey("enrollJournal"));
    devicePrefs.end();
    return ok;
  }
};

bool enrollmentJournalIsClear() {
  EnrollmentJournalStorage storage;
  EnrollmentJournal::Record record{};
  return storage.read(record) == EnrollmentJournal::ReadStatus::Empty;
}

// --------------------------- identity & key ---------------------------------

void loadDeviceId() {
  if (!devicePrefs.begin("smartclass", false)) {
    retirementBlocked = true;
    Serial.println("Device storage unavailable.");
    return;
  }
  retirementBlocked = devicePrefs.isKey("retireId");
  retirementDeviceId = retirementBlocked ? devicePrefs.getString("retireId", "") : "";
  String stored = devicePrefs.getString("deviceId", "");
  devicePrefs.end();
  strncpy(deviceId, stored.c_str(), sizeof(deviceId) - 1);
  deviceId[sizeof(deviceId) - 1] = '\0';
}

bool saveDeviceId(const String& id) {
  if (!enrollmentJournalIsClear()) {
    Serial.println("Cannot change pairing: enrollment journal is pending or unavailable.");
    return false;
  }
  if (!devicePrefs.begin("smartclass", false)) return false;
  if (devicePrefs.isKey("enrollKey") && devicePrefs.getString("deviceId", "") != id) {
    devicePrefs.end();
    Serial.println("Cannot change pairing while an enrollment key is provisioned.");
    return false;
  }
  size_t written = devicePrefs.putString("deviceId", id);
  devicePrefs.end();
  if (written != id.length()) return false;
  strncpy(deviceId, id.c_str(), sizeof(deviceId) - 1);
  deviceId[sizeof(deviceId) - 1] = '\0';
  return true;
}

bool loadEnrollKey(uint8_t* key, size_t keyLength) {
  Preferences prefs;
  bool ok = prefs.begin("smartclass", true) &&
            prefs.getBytesLength("enrollKey") == keyLength &&
            prefs.getBytes("enrollKey", key, keyLength) == keyLength;
  prefs.end();
  return ok;
}

bool fillHardwareRandom(uint8_t* out, size_t length) {
  for (size_t i = 0; i < length; i += 4) {
    uint32_t word = esp_random();
    for (size_t j = 0; j < 4 && i + j < length; ++j) out[i + j] = static_cast<uint8_t>(word >> (8 * j));
  }
  return true;
}

// --------------------------- enrollment server calls ------------------------

bool verifyRecoveryResponse(const uint8_t* challenge, size_t challengeLength,
                            const EnrollmentRecovery::Expected& expected,
                            const uint8_t* body, size_t bodyLength,
                            const uint8_t* tag, size_t tagLength,
                            EnrollmentRecovery::State& state) {
  uint8_t key[EnrollmentAuth::KeySize] = {};
  bool haveKey = loadEnrollKey(key, sizeof(key));
  bool ok = haveKey && EnrollmentRecovery::verifyResponse(
      expected,
      [&](const uint8_t* b, size_t bl, const uint8_t* t, size_t tl) {
        return EnrollmentAuth::verifyTag(key, sizeof(key), true, deviceId, "recover",
                                         challenge, challengeLength, b, bl, t, tl);
      },
      body, bodyLength, tag, tagLength, state);
  mbedtls_platform_zeroize(key, sizeof(key));
  return ok;
}

bool requestRecoveryState(const char* preparationId, const char* operationId, uint16_t slot,
                          EnrollmentRecovery::State& state) {
  if (!isDevicePaired()) return false;
  String response;
  int httpCode = -1;
  String challengePayload = String("{\"deviceId\":\"") + deviceId + "\"}";
  if (!httpPostJson("/api/device/enrollment/recovery/challenge", challengePayload, response, httpCode, false) ||
      httpCode != 200) return false;
  String challengeHex = extractJsonString(response, "challenge");
  uint8_t challenge[EnrollmentAuth::ChallengeSize];
  if (!EnrollmentRecovery::decodeHex(challengeHex.c_str(), challengeHex.length(), challenge, sizeof(challenge)))
    return false;

  uint8_t key[EnrollmentAuth::KeySize] = {};
  bool ok = loadEnrollKey(key, sizeof(key));
  char nonce[EnrollmentRecovery::NonceHexLength + 1];
  char requestBody[160];
  size_t requestLength = 0;
  uint8_t requestTag[EnrollmentAuth::TagSize];
  ok = ok && EnrollmentRecovery::makeClientNonce(fillHardwareRandom, nonce, sizeof(nonce)) &&
       EnrollmentRecovery::buildRequestBody(preparationId, operationId, slot, nonce,
                                            requestBody, sizeof(requestBody), requestLength) &&
       EnrollmentAuth::computeTag(key, sizeof(key), false, deviceId, "recover", challenge, sizeof(challenge),
                                  reinterpret_cast<const uint8_t*>(requestBody), requestLength, requestTag);
  mbedtls_platform_zeroize(key, sizeof(key));
  if (!ok) return false;

  char challengeText[EnrollmentAuth::ChallengeSize * 2 + 1];
  char tagText[EnrollmentAuth::TagSize * 2 + 1];
  EnrollmentAuth::toHex(challenge, sizeof(challenge), challengeText);
  EnrollmentAuth::toHex(requestTag, sizeof(requestTag), tagText);
  String recoveryPayload = String("{\"deviceId\":\"") + deviceId +
                           "\",\"preparationId\":\"" + preparationId +
                           "\",\"operationId\":\"" + operationId +
                           "\",\"slot\":" + String(slot) +
                           ",\"challenge\":\"" + challengeText +
                           "\",\"clientNonce\":\"" + nonce +
                           "\",\"tag\":\"" + tagText + "\"}";
  if (!httpPostJson("/api/device/enrollment/recovery", recoveryPayload, response, httpCode, false) ||
      httpCode != 200) return false;

  String escapedBody = extractJsonString(response, "body");
  String responseTagHex = extractJsonString(response, "tag");
  char responseBody[256];
  size_t responseBodyLength = 0;
  uint8_t responseTag[EnrollmentAuth::TagSize];
  if (!EnrollmentRecovery::decodeJsonBody(escapedBody.c_str(), escapedBody.length(),
                                          responseBody, sizeof(responseBody), responseBodyLength) ||
      !EnrollmentRecovery::decodeHex(responseTagHex.c_str(), responseTagHex.length(),
                                     responseTag, sizeof(responseTag))) return false;
  return verifyRecoveryResponse(challenge, sizeof(challenge),
                                EnrollmentRecovery::Expected{preparationId, operationId, slot, nonce},
                                reinterpret_cast<const uint8_t*>(responseBody), responseBodyLength,
                                responseTag, sizeof(responseTag), state);
}

bool requestClaimWrite(const char* preparationId, const char* operationId, uint16_t slot) {
  if (!isDevicePaired()) return false;
  String response;
  int httpCode = -1;
  String challengePayload = String("{\"deviceId\":\"") + deviceId + "\"}";
  if (!httpPostJson("/api/device/enrollment/claim/challenge", challengePayload, response, httpCode, false) ||
      httpCode != 200) return false;
  String challengeHex = extractJsonString(response, "challenge");
  uint8_t challenge[EnrollmentAuth::ChallengeSize];
  if (!EnrollmentRecovery::decodeHex(challengeHex.c_str(), challengeHex.length(), challenge, sizeof(challenge)))
    return false;

  char claimBody[160];
  int claimLength = snprintf(claimBody, sizeof(claimBody), "%s\n%s\n%u\nempty\n",
                             preparationId, operationId, static_cast<unsigned>(slot));
  if (claimLength <= 0 || static_cast<size_t>(claimLength) >= sizeof(claimBody)) return false;

  uint8_t key[EnrollmentAuth::KeySize] = {};
  bool ok = loadEnrollKey(key, sizeof(key));
  uint8_t claimTag[EnrollmentAuth::TagSize];
  ok = ok && EnrollmentAuth::computeTag(key, sizeof(key), false, deviceId, "claim", challenge, sizeof(challenge),
                                        reinterpret_cast<const uint8_t*>(claimBody), claimLength, claimTag);
  if (!ok) {
    mbedtls_platform_zeroize(key, sizeof(key));
    return false;
  }

  char challengeText[EnrollmentAuth::ChallengeSize * 2 + 1];
  char tagText[EnrollmentAuth::TagSize * 2 + 1];
  EnrollmentAuth::toHex(challenge, sizeof(challenge), challengeText);
  EnrollmentAuth::toHex(claimTag, sizeof(claimTag), tagText);
  String claimPayload = String("{\"deviceId\":\"") + deviceId +
                        "\",\"preparationId\":\"" + preparationId +
                        "\",\"operationId\":\"" + operationId +
                        "\",\"slot\":" + String(slot) +
                        ",\"occupied\":false,\"challenge\":\"" + challengeText +
                        "\",\"tag\":\"" + tagText + "\"}";
  if (!httpPostJson("/api/device/enrollment/claim", claimPayload, response, httpCode, false) ||
      httpCode != 200) {
    mbedtls_platform_zeroize(key, sizeof(key));
    return false;
  }

  String escapedBody = extractJsonString(response, "body");
  String responseTagHex = extractJsonString(response, "tag");
  char responseBody[256];
  size_t responseBodyLength = 0;
  uint8_t responseTag[EnrollmentAuth::TagSize];
  ok = EnrollmentRecovery::decodeJsonBody(escapedBody.c_str(), escapedBody.length(),
                                          responseBody, sizeof(responseBody), responseBodyLength) &&
       EnrollmentRecovery::decodeHex(responseTagHex.c_str(), responseTagHex.length(),
                                     responseTag, sizeof(responseTag));
  char expectedBody[192];
  int expectedLength = snprintf(expectedBody, sizeof(expectedBody), "%s\n%s\n%u\nempty\ngranted\n",
                                preparationId, operationId, static_cast<unsigned>(slot));
  ok = ok && expectedLength > 0 && static_cast<size_t>(expectedLength) < sizeof(expectedBody) &&
       responseBodyLength == static_cast<size_t>(expectedLength) &&
       memcmp(responseBody, expectedBody, responseBodyLength) == 0 &&
       EnrollmentAuth::verifyTag(key, sizeof(key), true, deviceId, "claim", challenge, sizeof(challenge),
                                 reinterpret_cast<const uint8_t*>(responseBody), responseBodyLength,
                                 responseTag, sizeof(responseTag));
  mbedtls_platform_zeroize(key, sizeof(key));
  return ok;
}

bool requestFinishWrite(const char* preparationId, const char* operationId, uint16_t slot) {
  if (!isDevicePaired()) return false;
  String response;
  int httpCode = -1;
  String challengePayload = String("{\"deviceId\":\"") + deviceId + "\"}";
  if (!httpPostJson("/api/device/enrollment/finish/challenge", challengePayload, response, httpCode, false) ||
      httpCode != 200) return false;
  String challengeHex = extractJsonString(response, "challenge");
  uint8_t challenge[EnrollmentAuth::ChallengeSize];
  if (!EnrollmentRecovery::decodeHex(challengeHex.c_str(), challengeHex.length(), challenge, sizeof(challenge)))
    return false;

  char finishBody[160];
  int bodyLength = snprintf(finishBody, sizeof(finishBody), "%s\n%s\n%u\nconfirmed\n",
                            preparationId, operationId, static_cast<unsigned>(slot));
  if (bodyLength <= 0 || static_cast<size_t>(bodyLength) >= sizeof(finishBody)) return false;

  uint8_t key[EnrollmentAuth::KeySize] = {};
  bool ok = loadEnrollKey(key, sizeof(key));
  uint8_t finishTag[EnrollmentAuth::TagSize];
  ok = ok && EnrollmentAuth::computeTag(
    key, sizeof(key), false, deviceId, "finish", challenge, sizeof(challenge),
    reinterpret_cast<const uint8_t*>(finishBody), static_cast<size_t>(bodyLength), finishTag);
  if (!ok) {
    mbedtls_platform_zeroize(key, sizeof(key));
    return false;
  }

  char challengeText[EnrollmentAuth::ChallengeSize * 2 + 1];
  char tagText[EnrollmentAuth::TagSize * 2 + 1];
  EnrollmentAuth::toHex(challenge, sizeof(challenge), challengeText);
  EnrollmentAuth::toHex(finishTag, sizeof(finishTag), tagText);
  String finishPayload = String("{\"deviceId\":\"") + deviceId +
                         "\",\"preparationId\":\"" + preparationId +
                         "\",\"operationId\":\"" + operationId +
                         "\",\"slot\":" + String(slot) +
                         ",\"challenge\":\"" + challengeText +
                         "\",\"tag\":\"" + tagText + "\"}";
  if (!httpPostJson("/api/device/enrollment/finish", finishPayload, response, httpCode, false) ||
      httpCode != 200) {
    mbedtls_platform_zeroize(key, sizeof(key));
    return false;
  }

  String escapedBody = extractJsonString(response, "body");
  String responseTagHex = extractJsonString(response, "tag");
  char responseBody[192];
  size_t responseBodyLength = 0;
  uint8_t responseTag[EnrollmentAuth::TagSize];
  char expectedBody[160];
  int expectedLength = snprintf(expectedBody, sizeof(expectedBody), "%s\n%s\n%u\ncompleted\n",
                                preparationId, operationId, static_cast<unsigned>(slot));
  ok = EnrollmentRecovery::decodeJsonBody(escapedBody.c_str(), escapedBody.length(),
                                          responseBody, sizeof(responseBody), responseBodyLength) &&
       EnrollmentRecovery::decodeHex(responseTagHex.c_str(), responseTagHex.length(),
                                     responseTag, sizeof(responseTag)) &&
       expectedLength > 0 && static_cast<size_t>(expectedLength) < sizeof(expectedBody) &&
       responseBodyLength == static_cast<size_t>(expectedLength) &&
       memcmp(responseBody, expectedBody, responseBodyLength) == 0 &&
       EnrollmentAuth::verifyTag(
         key, sizeof(key), true, deviceId, "finish", challenge, sizeof(challenge),
         reinterpret_cast<const uint8_t*>(responseBody), responseBodyLength,
         responseTag, sizeof(responseTag));
  mbedtls_platform_zeroize(key, sizeof(key));
  return ok;
}

bool parseEnrollmentId(const String& text, uint8_t output[EnrollmentJournal::IdSize]) {
  if (text.length() != 36) return false;
  size_t byteIndex = 0;
  int highNibble = -1;
  for (size_t i = 0; i < text.length(); ++i) {
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (text[i] != '-') return false;
      continue;
    }
    char ch = text[i];
    uint8_t digit;
    if (ch >= '0' && ch <= '9') digit = static_cast<uint8_t>(ch - '0');
    else if (ch >= 'a' && ch <= 'f') digit = static_cast<uint8_t>(ch - 'a' + 10);
    else return false;
    if (highNibble < 0) highNibble = digit;
    else {
      if (byteIndex >= EnrollmentJournal::IdSize) return false;
      output[byteIndex++] = static_cast<uint8_t>((highNibble << 4) | digit);
      highNibble = -1;
    }
  }
  return byteIndex == EnrollmentJournal::IdSize && highNibble < 0 &&
         EnrollmentJournal::validId(output);
}

bool requestEnrollmentOperation(EnrollmentJournal::Record& operation, int& httpCode) {
  httpCode = -1;
  if (!isDevicePaired()) return false;
  String response;
  String payload = String("{\"deviceId\":\"") + deviceId + "\"}";
  if (!httpPostJson("/api/device/enrollment/operation", payload, response, httpCode, false) ||
      httpCode != 200) {
    if (httpCode != 404 && httpCode > 0)
      Serial.printf("Enrollment operation request failed: HTTP %d.\n", httpCode);
    return false;
  }
  String preparationId = extractJsonString(response, "preparationId");
  String operationId = extractJsonString(response, "operationId");
  String slotText = extractJsonString(response, "slot");
  if (!parseEnrollmentId(preparationId, operation.preparation) ||
      !parseEnrollmentId(operationId, operation.operation) ||
      slotText.length() == 0) {
    Serial.println("Enrollment operation response was invalid.");
    return false;
  }
  char* end = nullptr;
  unsigned long slot = strtoul(slotText.c_str(), &end, 10);
  if (end == slotText.c_str() || *end != '\0' || slot == 0 || slot > UINT16_MAX) {
    Serial.println("Enrollment operation slot was invalid.");
    return false;
  }
  operation.slot = static_cast<uint16_t>(slot);
  operation.state = EnrollmentJournal::State::Uncertain;
  operation.kind = EnrollmentJournal::Kind::NewEnrollment;
  return true;
}

// --------------------------- sensor adapters --------------------------------

struct SensorTransport {
  int available() { return sensorSerial.available(); }
  int read() { return sensorSerial.read(); }
  size_t write(uint8_t value) { return sensorSerial.write(value); }
};

struct SensorClock {
  uint32_t now() { return millis(); }
  void pause(uint32_t duration) { delay(duration); }
};

struct SerialCaptureDisplay {
  // The LED doubles as the finger cue: ON = place/keep the finger,
  // OFF = lift it between the two placements.
  void show(EnrollmentCapture::Stage stage) {
    switch (stage) {
      case EnrollmentCapture::Stage::FirstFinger:
        ledSteady = LedSteady::Solid;
        Serial.println(">> Place finger on the sensor");
        reportProgress("place_finger");
        break;
      case EnrollmentCapture::Stage::RemoveFinger:
        ledSteady = LedSteady::Off;
        Serial.println(">> Remove finger");
        reportProgress("remove_finger");
        break;
      case EnrollmentCapture::Stage::SecondFinger:
        ledSteady = LedSteady::Solid;
        Serial.println(">> Place the same finger again");
        reportProgress("place_again");
        break;
    }
  }
};

struct RegistrationSensorAdapter {
  EnrollmentSensor::CheckedSensor<SensorTransport, SensorClock>& checked;
  SensorClock& clock;
  SerialCaptureDisplay& display;

  uint8_t inspectSlot(uint16_t slot, bool& occupied) {
    return checked.inspectSlot(slot, occupied);
  }

  bool prepareModel() {
    EnrollmentCapture::Result result = EnrollmentCapture::captureModel(checked, clock, display);
    if (result.status == EnrollmentCapture::Status::ModelReady) return true;
    Serial.printf("Capture failed: stage=%u sensor=%u (%s)\n",
                  static_cast<unsigned>(result.stage), result.sensorCode,
                  result.status == EnrollmentCapture::Status::TimedOut ? "timed out" : "sensor error");
    return false;
  }

  uint8_t storeModel(uint16_t slot) {
    reportProgress("storing");
    uint8_t result = checked.storeModel(slot);
    if (result != EnrollmentSensor::Ok)
      Serial.printf("Store acknowledgement failed: %u\n", result);
    return result;
  }
};

struct EnrollmentServerAdapter {
  bool fetchRecoveryState(const EnrollmentJournal::Record& record, EnrollmentRecovery::State& state) {
    char preparation[37], operation[37];
    if (!EnrollmentJournal::formatId(record.preparation, preparation) ||
        !EnrollmentJournal::formatId(record.operation, operation)) return false;
    return requestRecoveryState(preparation, operation, record.slot, state);
  }

  bool claimWrite(const uint8_t* preparationId, const uint8_t* operationId, uint16_t slot) {
    char preparation[37], operation[37];
    if (!EnrollmentJournal::formatId(preparationId, preparation) ||
        !EnrollmentJournal::formatId(operationId, operation)) return false;
    return requestClaimWrite(preparation, operation, slot);
  }

  bool finishWrite(const uint8_t* preparationId, const uint8_t* operationId, uint16_t slot) {
    char preparation[37], operation[37];
    if (!EnrollmentJournal::formatId(preparationId, preparation) ||
        !EnrollmentJournal::formatId(operationId, operation)) return false;
    return requestFinishWrite(preparation, operation, slot);
  }
};

// --------------------------- template upload --------------------------------

struct TemplateUploadAdapter {
  uint8_t key[EnrollmentAuth::KeySize] = {};
  ~TemplateUploadAdapter() { mbedtls_platform_zeroize(key, sizeof(key)); }

  bool getChallenge(uint8_t* challenge) {
    if (!isDevicePaired() || !loadEnrollKey(key, sizeof(key))) return false;
    String response;
    int httpCode = -1;
    String payload = String("{\"deviceId\":\"") + deviceId + "\"}";
    if (!httpPostJson("/api/device/fingerprint/template/upload/challenge", payload, response, httpCode, false) ||
        httpCode != 200) {
      Serial.printf("Template upload challenge failed: HTTP %d.\n", httpCode);
      return false;
    }
    String text = extractJsonString(response, "challenge");
    return EnrollmentRecovery::decodeHex(text.c_str(), text.length(), challenge, EnrollmentAuth::ChallengeSize);
  }

  bool makeNonce(char* nonce) {
    return EnrollmentRecovery::makeClientNonce(fillHardwareRandom, nonce, EnrollmentRecovery::NonceHexLength + 1);
  }

  bool sign(const uint8_t* challenge, const uint8_t* body, size_t length, uint8_t* tag) {
    return EnrollmentAuth::computeTag(key, sizeof(key), false, deviceId, "template_upload",
        challenge, EnrollmentAuth::ChallengeSize, body, length, tag);
  }

  bool exchange(uint16_t slot, const char* encoded, const char* nonce,
                const uint8_t* challenge, const uint8_t* tag, uint8_t* body, size_t bodySize,
                size_t& bodyLength, uint8_t* responseTag) {
    char challengeText[EnrollmentAuth::ChallengeSize * 2 + 1], tagText[EnrollmentAuth::TagSize * 2 + 1];
    EnrollmentAuth::toHex(challenge, EnrollmentAuth::ChallengeSize, challengeText);
    EnrollmentAuth::toHex(tag, EnrollmentAuth::TagSize, tagText);
    String payload = String("{\"deviceId\":\"") + deviceId + "\",\"slot\":" + String(slot) +
        ",\"template\":\"" + encoded + "\",\"challenge\":\"" + challengeText +
        "\",\"clientNonce\":\"" + nonce + "\",\"tag\":\"" + tagText + "\"}";
    String response;
    int httpCode = -1;
    if (!httpPostJson("/api/device/fingerprint/template/upload", payload, response, httpCode, false) ||
        httpCode != 200) {
      Serial.printf("Template upload request failed: HTTP %d.\n", httpCode);
      return false;
    }
    String escapedBody = extractJsonString(response, "body");
    String tagHex = extractJsonString(response, "tag");
    return EnrollmentRecovery::decodeJsonBody(escapedBody.c_str(), escapedBody.length(),
               reinterpret_cast<char*>(body), bodySize, bodyLength) &&
           EnrollmentRecovery::decodeHex(tagHex.c_str(), tagHex.length(), responseTag, EnrollmentAuth::TagSize);
  }

  bool verify(const uint8_t* challenge, const uint8_t* body, size_t length, const uint8_t* tag) {
    return EnrollmentAuth::verifyTag(key, sizeof(key), true, deviceId, "template_upload",
        challenge, EnrollmentAuth::ChallengeSize, body, length, tag, EnrollmentAuth::TagSize);
  }
};

bool uploadEnrolledTemplate(uint16_t slot) {
  static TemplateUpload::Workspace workspace;
  SensorTransport transport;
  SensorClock clock;
  EnrollmentSensor::CheckedSensor<SensorTransport, SensorClock> sensor(transport, clock);
  TemplateUploadAdapter adapter;
  switch (TemplateUpload::runOnce(sensor, adapter, slot, workspace)) {
    case TemplateUpload::Result::Uploaded:
      Serial.printf("Template for slot %u uploaded for distribution.\n", static_cast<unsigned>(slot));
      return true;
    case TemplateUpload::Result::SensorFailure:
      Serial.println("Template upload skipped: sensor template read failed."); return false;
    case TemplateUpload::Result::EncodeFailure:
      Serial.println("Template upload skipped: template encoding failed."); return false;
    case TemplateUpload::Result::AuthFailure:
      Serial.println("Template upload skipped: challenge or key unavailable."); return false;
    case TemplateUpload::Result::ServerFailure:
      Serial.println("Template upload failed: server rejected or unreachable."); return false;
    case TemplateUpload::Result::VerifyFailure:
      Serial.println("Template upload unverified: receipt missing or invalid."); return false;
  }
  return false;
}

// --------------------------- sensor inventory --------------------------------

// The portal's automatic slot selection requires a recent authenticated
// inventory snapshot from the configured enrollment scanner (90-second
// freshness window), so this device reports one every minute while idle.
void reportSensorInventory() {
  if (!isDevicePaired()) return;
  String response;
  int httpCode = -1;
  String challengePayload = String("{\"deviceId\":\"") + deviceId + "\"}";
  if (!httpPostJson("/api/device/enrollment/inventory/challenge", challengePayload, response, httpCode, false) ||
      httpCode != 200) {
    Serial.printf("Inventory challenge failed: HTTP %d.\n", httpCode);
    return;
  }
  String challengeHex = extractJsonString(response, "challenge");
  uint8_t challenge[EnrollmentAuth::ChallengeSize];
  if (!EnrollmentRecovery::decodeHex(challengeHex.c_str(), challengeHex.length(), challenge, sizeof(challenge))) {
    Serial.println("Inventory challenge was invalid.");
    return;
  }
  SensorTransport transport;
  SensorClock clock;
  EnrollmentSensor::CheckedSensor<SensorTransport, SensorClock> sensor(transport, clock);
  uint16_t capacity = 0;
  uint8_t bitmap[EnrollmentInventory::MaxBitmapBytes] = {};
  size_t length = 0;
  uint8_t status = EnrollmentInventory::read(sensor, capacity, bitmap, length);
  if (status != EnrollmentSensor::Ok) {
    Serial.printf("Sensor inventory failed: %u.\n", status);
    return;
  }
  char bitmapText[EnrollmentInventory::MaxBitmapBytes * 2 + 1];
  EnrollmentAuth::toHex(bitmap, length, bitmapText);
  String body = String(capacity) + "\n" + bitmapText + "\n";
  uint8_t key[EnrollmentAuth::KeySize] = {};
  uint8_t tag[EnrollmentAuth::TagSize];
  bool ok = loadEnrollKey(key, sizeof(key)) &&
            EnrollmentAuth::computeTag(key, sizeof(key), false, deviceId, "inventory", challenge, sizeof(challenge),
                                       reinterpret_cast<const uint8_t*>(body.c_str()), body.length(), tag);
  mbedtls_platform_zeroize(key, sizeof(key));
  if (!ok) {
    Serial.println("Inventory authentication failed locally.");
    return;
  }
  char tagText[EnrollmentAuth::TagSize * 2 + 1];
  EnrollmentAuth::toHex(tag, sizeof(tag), tagText);
  String payload = String("{\"deviceId\":\"") + deviceId + "\",\"capacity\":" + String(capacity) +
                   ",\"bitmap\":\"" + bitmapText + "\",\"challenge\":\"" + challengeHex +
                   "\",\"tag\":\"" + tagText + "\"}";
  if (!httpPostJson("/api/device/enrollment/inventory", payload, response, httpCode, false) || httpCode != 200)
    Serial.printf("Inventory report failed: HTTP %d.\n", httpCode);
  else
    Serial.printf("Sensor inventory reported: capacity %u.\n", static_cast<unsigned>(capacity));
}

// --------------------------- template distribution ---------------------------

// The registration device participates in distribution like any scanner: it
// receives queued slot removals (it holds every template it captured) and any
// templates enrolled elsewhere. Backoff mirrors the classroom firmware.
struct TemplateInstallAdapter {
  uint8_t key[EnrollmentAuth::KeySize] = {};
  bool disabled = false;
  ~TemplateInstallAdapter() { mbedtls_platform_zeroize(key, sizeof(key)); }

  bool getChallenge(const char* action, uint8_t* challenge) {
    if (!isDevicePaired() || !loadEnrollKey(key, sizeof(key))) return false;
    String response;
    int httpCode = -1;
    String route = String("/api/device/fingerprint/template/") + action + "/challenge";
    String payload = String("{\"deviceId\":\"") + deviceId + "\"}";
    if (!httpPostJson(route, payload, response, httpCode, false) || httpCode != 200) {
      disabled = disabled || httpCode == 503;
      return false;
    }
    String text = extractJsonString(response, "challenge");
    return EnrollmentRecovery::decodeHex(text.c_str(), text.length(), challenge, EnrollmentAuth::ChallengeSize);
  }

  bool makeNonce(char* nonce) {
    return EnrollmentRecovery::makeClientNonce(fillHardwareRandom, nonce, EnrollmentRecovery::NonceHexLength + 1);
  }

  bool sign(const char* action, const uint8_t* challenge, const uint8_t* body, size_t length, uint8_t* tag) {
    String purpose = String("template_") + action;
    return EnrollmentAuth::computeTag(key, sizeof(key), false, deviceId, purpose.c_str(),
        challenge, EnrollmentAuth::ChallengeSize, body, length, tag);
  }

  bool exchange(const char* action, const char* templateId, uint16_t slot, const char* nonce,
                const uint8_t* challenge, const uint8_t* tag, uint8_t* body, size_t bodySize,
                size_t& bodyLength, uint8_t* responseTag) {
    char challengeText[EnrollmentAuth::ChallengeSize * 2 + 1], tagText[EnrollmentAuth::TagSize * 2 + 1];
    EnrollmentAuth::toHex(challenge, EnrollmentAuth::ChallengeSize, challengeText);
    EnrollmentAuth::toHex(tag, EnrollmentAuth::TagSize, tagText);
    String payload = String("{\"deviceId\":\"") + deviceId + "\"";
    if (templateId != nullptr)
      payload += String(",\"templateId\":") + templateId + ",\"slot\":" + String(slot);
    payload += String(",\"challenge\":\"") + challengeText + "\",\"clientNonce\":\"" + nonce +
        "\",\"tag\":\"" + tagText + "\"}";
    String response;
    int httpCode = -1;
    String route = String("/api/device/fingerprint/template/") + action;
    if (!httpPostJson(route, payload, response, httpCode, false) || httpCode != 200) {
      disabled = disabled || httpCode == 503;
      return false;
    }
    String escapedBody = extractJsonString(response, "body");
    String tagHex = extractJsonString(response, "tag");
    return EnrollmentRecovery::decodeJsonBody(escapedBody.c_str(), escapedBody.length(),
               reinterpret_cast<char*>(body), bodySize, bodyLength) &&
           EnrollmentRecovery::decodeHex(tagHex.c_str(), tagHex.length(), responseTag, EnrollmentAuth::TagSize);
  }

  bool verify(const char* action, const uint8_t* challenge, const uint8_t* body, size_t length, const uint8_t* tag) {
    String purpose = String("template_") + action;
    return EnrollmentAuth::verifyTag(key, sizeof(key), true, deviceId, purpose.c_str(),
        challenge, EnrollmentAuth::ChallengeSize, body, length, tag, EnrollmentAuth::TagSize);
  }
};

void runTemplateInstallCycle() {
  if (!enrollmentJournalIsClear()) return;
  static TemplateInstall::Workspace installWorkspace;
  for (int pass = 0; pass < 3; ++pass) {
    SensorTransport transport;
    SensorClock clock;
    EnrollmentSensor::CheckedSensor<SensorTransport, SensorClock> sensor(transport, clock);
    TemplateInstallAdapter adapter;
    TemplateInstall::Pending processed{};
    switch (TemplateInstall::runOnce(sensor, adapter, installWorkspace, &processed)) {
      case TemplateInstall::Result::Installed:
        Serial.printf("Template install: slot %u stored and confirmed (template %s).\n",
                      static_cast<unsigned>(processed.slot), processed.templateId);
        templateInstallIntervalMs = 60000;
        continue;
      case TemplateInstall::Result::Removed:
        Serial.printf("Template removal: slot %u cleared and confirmed.\n",
                      static_cast<unsigned>(processed.slot));
        templateInstallIntervalMs = 60000;
        continue;
      case TemplateInstall::Result::NothingPending:
        templateInstallIntervalMs = 60000;
        return;
      case TemplateInstall::Result::Disabled:
        templateInstallIntervalMs = 600000;
        return;
      case TemplateInstall::Result::SensorFailure:
        Serial.println("Template sync failed at the sensor; will retry.");
        templateInstallIntervalMs = 180000;
        return;
      case TemplateInstall::Result::DecodeFailure:
        Serial.println("Template sync response malformed; will retry.");
        templateInstallIntervalMs = 180000;
        return;
      case TemplateInstall::Result::AuthFailure:
        Serial.println("Template sync skipped: challenge or key unavailable.");
        templateInstallIntervalMs = 180000;
        return;
      case TemplateInstall::Result::ServerFailure:
        Serial.println("Template sync request failed; will retry.");
        templateInstallIntervalMs = 180000;
        return;
      case TemplateInstall::Result::VerifyFailure:
        Serial.println("Template sync response unverified; will retry.");
        templateInstallIntervalMs = 180000;
        return;
    }
  }
}

// --------------------------- enrollment pass --------------------------------

EnrollmentStep::Result runEnrollmentOnce(const EnrollmentJournal::Record& intended) {
  SensorTransport transport;
  SensorClock clock;
  SerialCaptureDisplay display;
  EnrollmentSensor::CheckedSensor<SensorTransport, SensorClock> checked(transport, clock);
  RegistrationSensorAdapter sensor{checked, clock, display};
  EnrollmentJournalStorage storage;
  EnrollmentServerAdapter server;
  return EnrollmentStep::runOnce(storage, sensor, server, intended);
}

void pollEnrollment() {
  EnrollmentJournalStorage storage;
  EnrollmentJournal::Record pending{};
  EnrollmentJournal::ReadStatus journal = storage.read(pending);
  if (journal == EnrollmentJournal::ReadStatus::Error) {
    Serial.println("Enrollment journal is corrupt or unavailable; investigate before enrolling.");
    return;
  }
  EnrollmentJournal::Record intended{};
  uint16_t activeSlot = 0;
  if (journal == EnrollmentJournal::ReadStatus::Empty) {
    int httpCode = -1;
    if (!requestEnrollmentOperation(intended, httpCode)) return;  // 404 = nothing authorized
    activeSlot = intended.slot;
    Serial.printf("Enrollment authorized for slot %u — starting capture.\n",
                  static_cast<unsigned>(intended.slot));
  } else {
    activeSlot = pending.slot;
    Serial.println("Resuming pending enrollment journal...");
  }
  progressSlot = activeSlot;
  reportProgress("authorized");
  ledSteady = LedSteady::Solid;
  EnrollmentStep::Result result = runEnrollmentOnce(intended);
  ledSteady = LedSteady::Heartbeat;
  Serial.printf("Enrollment pass outcome=%u decision=%u\n",
                static_cast<unsigned>(result.outcome), static_cast<unsigned>(result.decision));
  switch (result.outcome) {
    case EnrollmentStep::Outcome::Written:
      reportProgress("uploading");
      if (uploadEnrolledTemplate(activeSlot)) {
        Serial.println("Enrollment complete.");
        reportProgress("complete");
        ledPattern = LedPattern::Success;
      } else {
        Serial.println("Enrollment complete, but the template upload failed; it is not distributed yet.");
        reportProgress("upload_failed");
        ledPattern = LedPattern::Warning;
      }
      break;
    case EnrollmentStep::Outcome::Resumed:
      Serial.println("Earlier enrollment confirmed from server completion.");
      reportProgress("complete");
      ledPattern = LedPattern::Success;
      break;
    case EnrollmentStep::Outcome::CaptureFailure:
      Serial.println("Capture failed or timed out; authorize again in the portal to retry.");
      reportProgress("capture_failed");
      ledPattern = LedPattern::Error;
      break;
    case EnrollmentStep::Outcome::Uncertain:
    case EnrollmentStep::Outcome::Held:
    case EnrollmentStep::Outcome::CompletionPending:
      Serial.println("Enrollment held or pending; it will retry automatically. Do not clear the journal.");
      reportProgress("held");
      break;
    case EnrollmentStep::Outcome::Refused:
    case EnrollmentStep::Outcome::JournalFailure:
      Serial.println("Enrollment refused or journal failure; check the portal and storage.");
      reportProgress("failed");
      ledPattern = LedPattern::Error;
      break;
    case EnrollmentStep::Outcome::Idle:
      break;
  }
}

// --------------------------- serial commands --------------------------------

void pairWithCode(const String& arguments) {
  if (retirementBlocked) {
    Serial.println("Pairing blocked. Finish retirement or reboot after verified retirement.");
    return;
  }
  int space = arguments.indexOf(' ');
  if (space <= 0) {
    Serial.println("Usage: SC-PAIR <adminPin> <pairingCode>");
    return;
  }
  String adminPin = arguments.substring(0, space);
  String code = arguments.substring(space + 1);
  adminPin.trim();
  code.trim();
  if (adminPin.length() == 0 || code.length() < 6) {
    Serial.println("Usage: SC-PAIR <adminPin> <6-digit pairing code>");
    return;
  }
  String payload = String("{\"adminPin\":\"") + adminPin + "\",\"pairingCode\":\"" + code + "\"}";
  String response;
  int httpCode = -1;
  if (!httpPostJson("/api/device/admin/pair", payload, response, httpCode, false) || httpCode != 200) {
    Serial.printf("Pairing failed: HTTP %d %s\n", httpCode, response.c_str());
    return;
  }
  String newId = extractJsonString(response, "deviceId");
  bool validId = newId.length() > 0 && newId.length() < sizeof(deviceId);
  for (size_t i = 0; i < newId.length(); i++) {
    if (newId[i] < '0' || newId[i] > '9') validId = false;
  }
  if (!extractJsonBool(response, "ok", false) || !validId) {
    Serial.println("Pairing response was invalid.");
    return;
  }
  if (!saveDeviceId(newId)) {
    Serial.println("Pairing failed: device ID was not saved.");
    return;
  }
  Serial.printf("Paired as device %s. Provision the enrollment key next.\n", deviceId);
}

void printStatus() {
  Serial.printf("firmware=%s (registration device)\n", FIRMWARE_VERSION);
  Serial.printf("WiFi=%s", WiFi.status() == WL_CONNECTED ? "connected" : "down");
  if (WiFi.status() == WL_CONNECTED) {
    Serial.print(" IP=");
    Serial.print(WiFi.localIP());
  }
  Serial.println();
  Serial.printf("baseUrl=%s deviceId=%s\n", baseUrl, isDevicePaired() ? deviceId : "(unpaired)");
  Serial.printf("server=%s\n", serverOnline ? "online" : "offline");
  uint8_t key[EnrollmentAuth::KeySize] = {};
  bool haveKey = loadEnrollKey(key, sizeof(key));
  mbedtls_platform_zeroize(key, sizeof(key));
  Serial.printf("enrollKey=%s journal=%s\n", haveKey ? "provisioned" : "missing",
                enrollmentJournalIsClear() ? "clear" : "PENDING");
  SensorTransport transport;
  SensorClock clock;
  EnrollmentSensor::CheckedSensor<SensorTransport, SensorClock> sensor(transport, clock);
  uint16_t capacity = 0, count = 0;
  if (sensor.verifyPassword() == EnrollmentSensor::Ok &&
      sensor.getParameters(capacity) == EnrollmentSensor::Ok &&
      sensor.getTemplateCount(count) == EnrollmentSensor::Ok)
    Serial.printf("sensor=OK capacity=%u templates=%u\n", capacity, count);
  else
    Serial.println("sensor=NOT RESPONDING (check wiring/power)");
}

void retireOrphanDevice(const String& expectedId) {
  String actualId = retirementBlocked ? retirementDeviceId : String(deviceId);
  bool validId = expectedId.length() > 0 && expectedId.length() < sizeof(deviceId);
  for (size_t i = 0; i < expectedId.length(); ++i)
    if (expectedId[i] < '0' || expectedId[i] > '9') validId = false;
  EnrollmentJournalStorage journal;
  EnrollmentJournal::Record record{};
  if (!validId || expectedId != actualId || provisioningKey ||
      journal.read(record) != EnrollmentJournal::ReadStatus::Empty) {
    Serial.println("SC-RETIRE-ERROR identity, provisioning, or write journal blocks retirement");
    return;
  }
  if (!devicePrefs.begin("smartclass", false)) {
    Serial.println("SC-RETIRE-ERROR storage unavailable");
    return;
  }
  bool marked = devicePrefs.putString("retireId", expectedId) == expectedId.length() &&
                devicePrefs.getString("retireId", "") == expectedId;
  devicePrefs.end();
  // Even an uncertain marker write blocks this boot.
  retirementBlocked = true;
  retirementDeviceId = expectedId;
  ledSteady = LedSteady::Off;
  if (!marked) {
    Serial.println("SC-RETIRE-ERROR retirement marker could not be verified; restart and investigate");
    return;
  }
  SensorTransport transport;
  SensorClock clock;
  EnrollmentSensor::CheckedSensor<SensorTransport, SensorClock> checked(transport, clock);
  bool cleared = checked.clearAndVerifyEmpty() == EnrollmentSensor::Ok;
  if (!cleared) {
    Serial.println("SC-RETIRE-ERROR sensor clear or empty verification uncertain; marker retained");
    return;
  }
  if (!devicePrefs.begin("smartclass", false)) {
    Serial.println("SC-RETIRE-ERROR sensor empty but storage unavailable; marker retained");
    return;
  }
  bool keyRemoved = !devicePrefs.isKey("enrollKey") || devicePrefs.remove("enrollKey");
  keyRemoved = keyRemoved && !devicePrefs.isKey("enrollKey");
  bool idRemoved = keyRemoved && (!devicePrefs.isKey("deviceId") || devicePrefs.remove("deviceId"));
  idRemoved = idRemoved && !devicePrefs.isKey("deviceId");
  bool done = idRemoved && devicePrefs.remove("retireId") && !devicePrefs.isKey("retireId");
  devicePrefs.end();
  if (!done) {
    Serial.println("SC-RETIRE-ERROR sensor empty; identity removal incomplete; resume retirement");
    return;
  }
  memset(deviceId, 0, sizeof(deviceId));
  // Keep this boot locked; only a reboot may start pairing with fresh state.
  Serial.printf("SC-RETIRE-OK 1 %s reboot-required\n", expectedId.c_str());
}

void handleSerialCommand(const String& line) {
  if (line.startsWith("SC-UPLOAD-RETRY ")) {
    String slotText = line.substring(sizeof("SC-UPLOAD-RETRY ") - 1);
    unsigned long slot = 0;
    for (size_t i = 0; i < slotText.length(); ++i) {
      char digit = slotText[i];
      if (digit < '0' || digit > '9' || slot > UINT16_MAX / 10) {
        Serial.println("Usage: SC-UPLOAD-RETRY <slot>");
        return;
      }
      slot = slot * 10 + (digit - '0');
    }
    if (slot == 0 || slot > UINT16_MAX) {
      Serial.println("Usage: SC-UPLOAD-RETRY <slot>");
      return;
    }
    if (!isDevicePaired() || !serverOnline || !enrollmentJournalIsClear()) {
      Serial.println("Template upload retry requires a paired, online scanner with a clear enrollment journal.");
      return;
    }
    uploadEnrolledTemplate(static_cast<uint16_t>(slot));
    return;
  }
  if (line.equals("SC-RETIRE-INFO")) {
    String id = retirementBlocked ? retirementDeviceId : String(deviceId);
    Serial.printf("SC-RETIRE-INFO 1 %s %s\n", id.length() > 0 ? id.c_str() : "unpaired", baseUrl);
    return;
  }
  if (line.startsWith("SC-RETIRE-ERASE ")) {
    retireOrphanDevice(line.substring(16));
    return;
  }
  if (line.equals("SC-KEY-INFO")) {
    Serial.printf("SC-KEY-INFO 1 %s\n", isDevicePaired() ? deviceId : "unpaired");
    return;
  }
  if (line.equals("SC-KEY-BEGIN")) {
    if (!isDevicePaired()) {
      Serial.println("SC-KEY-ERROR");
      return;
    }
    provisioningLength = 0;
    provisioningStarted = millis();
    provisioningKey = true;
    Serial.println("SC-KEY-READY");
    return;
  }
  if (line.startsWith("SC-PAIR ")) {
    pairWithCode(line.substring(8));
    return;
  }
  if (line.equalsIgnoreCase("STATUS")) {
    printStatus();
    return;
  }
  if (line.equalsIgnoreCase("HELP")) {
    Serial.printf("SmartClass registration device %s\n", FIRMWARE_VERSION);
    Serial.println("Commands: STATUS | SC-PAIR <adminPin> <code> | HELP");
    Serial.println("Retry failed template uploads: SC-UPLOAD-RETRY <slot>");
    Serial.println("Key provisioning: run scripts\\provision-enrollment-key.ps1 (SC-KEY protocol).");
    Serial.println("Enrollment starts automatically when the portal authorizes one.");
    return;
  }
  if (line.length() >= 3) Serial.printf("Unknown command '%s'. Type HELP\n", line.c_str());
}

void pollSerial() {
  if (provisioningKey && millis() - provisioningStarted > 10000) {
    provisioningKey = false;
    provisioningLength = 0;
    mbedtls_platform_zeroize(provisioningBuffer, sizeof(provisioningBuffer));
    while (Serial.available() > 0) Serial.read();
    Serial.println("SC-KEY-TIMEOUT reboot required");
  }
  while (Serial.available() > 0) {
    if (provisioningKey) {
      provisioningBuffer[provisioningLength++] = static_cast<uint8_t>(Serial.read());
      if (provisioningLength == sizeof(provisioningBuffer)) {
        provisioningKey = false;
        uint8_t existing[EnrollmentAuth::KeySize] = {};
        uint8_t tag[EnrollmentAuth::TagSize] = {};
        bool ok = devicePrefs.begin("smartclass", false);
        if (ok) {
          size_t existingLength = devicePrefs.getBytesLength("enrollKey");
          if (existingLength == 0 && !devicePrefs.isKey("enrollKey")) {
            ok = devicePrefs.putBytes("enrollKey", provisioningBuffer, EnrollmentAuth::KeySize) == EnrollmentAuth::KeySize;
          } else {
            ok = existingLength == sizeof(existing) &&
                 devicePrefs.getBytes("enrollKey", existing, sizeof(existing)) == sizeof(existing);
            uint8_t diff = 0;
            if (ok) {
              for (size_t i = 0; i < sizeof(existing); ++i) diff |= existing[i] ^ provisioningBuffer[i];
              ok = diff == 0;
            }
          }
          if (ok) {
            ok = devicePrefs.getBytes("enrollKey", existing, sizeof(existing)) == sizeof(existing) &&
                 EnrollmentAuth::computeTag(existing, sizeof(existing), true, deviceId, "provision",
                    provisioningBuffer + EnrollmentAuth::KeySize, EnrollmentAuth::ChallengeSize,
                    nullptr, 0, tag);
          }
          devicePrefs.end();
        }
        if (ok) {
          char hex[EnrollmentAuth::TagSize * 2 + 1];
          EnrollmentAuth::toHex(tag, sizeof(tag), hex);
          Serial.printf("SC-KEY-OK %s\n", hex);
          mbedtls_platform_zeroize(hex, sizeof(hex));
        } else {
          Serial.println("SC-KEY-ERROR");
        }
        mbedtls_platform_zeroize(existing, sizeof(existing));
        mbedtls_platform_zeroize(tag, sizeof(tag));
        mbedtls_platform_zeroize(provisioningBuffer, sizeof(provisioningBuffer));
        provisioningLength = 0;
      }
      continue;
    }
    char value = (char)Serial.read();
    if (value == '\r') continue;
    if (value == '\n') {
      if (serialLineLen == 0) continue;
      serialLineBuf[serialLineLen] = '\0';
      String line = String(serialLineBuf);
      serialLineLen = 0;
      line.trim();
      if (line.length() > 0) handleSerialCommand(line);
      continue;
    }
    if (value < 32 || value > 126) continue;
    if (serialLineLen + 1 < sizeof(serialLineBuf)) serialLineBuf[serialLineLen++] = value;
    else serialLineLen = 0;
  }
}

// --------------------------- setup & loop ------------------------------------

void setup() {
  Serial.begin(SERIAL_BAUD);
  delay(300);
  pinMode(STATUS_LED_PIN, OUTPUT);
  pinMode(OPERATION_LED_PIN, OUTPUT);
  setLed(false);
  xTaskCreate(ledTask, "led", 2048, nullptr, 1, nullptr);
  Serial.printf("SmartClass registration device %s\n", FIRMWARE_VERSION);

  sensorSerial.begin(FINGERPRINT_BAUD, SERIAL_8N1, FINGERPRINT_RX_PIN, FINGERPRINT_TX_PIN);
  delay(200);
  loadDeviceId();
  Serial.printf("deviceId=%s\n", isDevicePaired() ? deviceId : "(unpaired — use SC-PAIR)");

  SensorTransport transport;
  SensorClock clock;
  EnrollmentSensor::CheckedSensor<SensorTransport, SensorClock> sensor(transport, clock);
  Serial.println(sensor.verifyPassword() == EnrollmentSensor::Ok
                 ? "Fingerprint sensor OK." : "Fingerprint sensor NOT responding.");

  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid, password);
  Serial.printf("Connecting to WiFi '%s'...\n", ssid);
  uint32_t started = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - started < 20000) delay(250);
  Serial.println(WiFi.status() == WL_CONNECTED
                 ? "WiFi connected." : "WiFi unavailable; will keep retrying.");
  checkServerHealth();
  Serial.println("Ready. Type HELP for commands.");
}

void loop() {
  pollSerial();

  if (WiFi.status() != WL_CONNECTED) {
    static unsigned long lastReconnect = 0;
    if (millis() - lastReconnect > 15000) {
      lastReconnect = millis();
      WiFi.disconnect();
      WiFi.begin(ssid, password);
    }
    ledSteady = LedSteady::Off;
    delay(50);
    return;
  }

  if (millis() - lastHealthCheck > HEALTH_POLL_MS) checkServerHealth();

  if (serverOnline && isDevicePaired() && !provisioningKey &&
      millis() - lastInventoryAttempt >= INVENTORY_INTERVAL_MS) {
    lastInventoryAttempt = millis();
    reportSensorInventory();
  }

  if (serverOnline && isDevicePaired() && !provisioningKey &&
      millis() - lastTemplateInstallAttempt >= templateInstallIntervalMs) {
    lastTemplateInstallAttempt = millis();
    runTemplateInstallCycle();
  }

  if (serverOnline && isDevicePaired() && !provisioningKey &&
      millis() - lastOperationPoll >= OPERATION_POLL_MS) {
    lastOperationPoll = millis();
    pollEnrollment();
  }

  // The LED task renders this state even while HTTP calls block the loop.
  ledSteady = serverOnline && isDevicePaired() ? LedSteady::Heartbeat : LedSteady::Off;
  delay(20);
}
