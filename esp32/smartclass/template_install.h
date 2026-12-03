#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mbedtls/base64.h>
#include <mbedtls/platform_util.h>
#include "enrollment_auth.h"
#include "enrollment_sensor.h"

// One pass of the template distribution install path: discover one pending
// template for this scanner (sync), download it inside a signed response
// (fetch), write it to the sensor with a checked DownChar + Store, and only
// then confirm. Every step is idempotent server-side: a lost confirmation is
// re-offered by the next sync and the store may safely repeat.
namespace TemplateInstall {
constexpr size_t MinTemplateBytes = 32;
constexpr size_t MaxTemplateBytes = 2048;
constexpr size_t EncodedCapacity = ((MaxTemplateBytes + 2) / 3) * 4 + 1;
constexpr size_t NonceHexLength = 64;
constexpr size_t MaxIdDigits = 19;

enum class Result : uint8_t {
  Installed,       // one template stored, verified occupied, and confirmed
  Removed,         // one queued removal cleared from the sensor and confirmed
  NothingPending,  // the server reported no pending install or removal
  Disabled,        // the server reports the distribution feature is off
  SensorFailure,   // DownChar, Store, delete, or occupancy verification failed
  DecodeFailure,   // a response was signed correctly but malformed
  AuthFailure,     // challenge, nonce, or local signing unavailable
  ServerFailure,   // transport failure or non-success response
  VerifyFailure    // a response tag or receipt did not verify
};

// Template bytes are biometric data; the workspace zeroizes them when it
// leaves scope. Declare it static in the caller to keep it off the stack.
struct Workspace {
  uint8_t templateData[MaxTemplateBytes];
  char body[160];
  uint8_t response[EncodedCapacity + 160];
  ~Workspace() {
    mbedtls_platform_zeroize(templateData, sizeof(templateData));
    mbedtls_platform_zeroize(response, sizeof(response));
  }
};

struct Pending {
  char templateId[MaxIdDigits + 1];
  uint16_t slot;
  bool removal;
};

inline bool readDigits(const char*& cursor, const char* end, char* out, size_t maxDigits) {
  size_t count = 0;
  while (cursor < end && *cursor >= '0' && *cursor <= '9') {
    if (count >= maxDigits) return false;
    out[count++] = *cursor++;
  }
  out[count] = '\0';
  return count > 0;
}

inline bool readLiteral(const char*& cursor, const char* end, const char* literal) {
  size_t length = strlen(literal);
  if (static_cast<size_t>(end - cursor) < length || memcmp(cursor, literal, length) != 0) return false;
  cursor += length;
  return true;
}

// Sync response: "{nonce}\nnone\n", "{nonce}\n{templateId}\n{slot}\npending\n"
// (install), or "{nonce}\n{slot}\nremove\n" (queued sensor-slot removal).
inline bool parseSync(const uint8_t* body, size_t length, const char* nonce, bool& pending, Pending& item) {
  pending = false;
  item.removal = false;
  const char* cursor = reinterpret_cast<const char*>(body);
  const char* end = cursor + length;
  if (!readLiteral(cursor, end, nonce) || !readLiteral(cursor, end, "\n")) return false;
  if (readLiteral(cursor, end, "none\n")) return cursor == end;
  if (!readDigits(cursor, end, item.templateId, MaxIdDigits)) return false;
  if (readLiteral(cursor, end, "\nremove\n")) {
    if (cursor != end) return false;
    unsigned long slot = strtoul(item.templateId, nullptr, 10);
    if (slot == 0 || slot > 65535) return false;
    item.slot = static_cast<uint16_t>(slot);
    item.templateId[0] = '0';
    item.templateId[1] = '\0';
    item.removal = true;
    pending = true;
    return true;
  }
  if (!readLiteral(cursor, end, "\n")) return false;
  char slotText[6];
  if (!readDigits(cursor, end, slotText, 5) || !readLiteral(cursor, end, "\npending\n") || cursor != end) return false;
  unsigned long slot = strtoul(slotText, nullptr, 10);
  if (slot == 0 || slot > 65535) return false;
  item.slot = static_cast<uint16_t>(slot);
  pending = true;
  return true;
}

// Fetch response: "{templateId}\n{slot}\n{base64}\n{nonce}\ntemplate\n".
inline bool parseFetch(const uint8_t* body, size_t length, const Pending& item, const char* nonce,
                       uint8_t* templateData, size_t capacity, size_t& templateLength) {
  templateLength = 0;
  const char* cursor = reinterpret_cast<const char*>(body);
  const char* end = cursor + length;
  char prefix[MaxIdDigits + 8];
  int prefixLength = snprintf(prefix, sizeof(prefix), "%s\n%u\n", item.templateId, static_cast<unsigned>(item.slot));
  if (prefixLength <= 0 || static_cast<size_t>(prefixLength) >= sizeof(prefix)) return false;
  if (!readLiteral(cursor, end, prefix)) return false;
  const char* encoded = cursor;
  while (cursor < end && *cursor != '\n') {
    char value = *cursor;
    if (!((value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z') ||
          (value >= '0' && value <= '9') || value == '+' || value == '/' || value == '=')) return false;
    ++cursor;
  }
  size_t encodedLength = static_cast<size_t>(cursor - encoded);
  if (encodedLength < 4 || encodedLength % 4 != 0) return false;
  if (!readLiteral(cursor, end, "\n") || !readLiteral(cursor, end, nonce) ||
      !readLiteral(cursor, end, "\ntemplate\n") || cursor != end) return false;
  if (mbedtls_base64_decode(templateData, capacity, &templateLength,
                            reinterpret_cast<const unsigned char*>(encoded), encodedLength) != 0)
    return false;
  return templateLength >= MinTemplateBytes && templateLength <= MaxTemplateBytes;
}

// Confirm response: "{templateId}\n{slot}\n{nonce}\ninstalled\n".
inline bool parseConfirm(const uint8_t* body, size_t length, const Pending& item, const char* nonce) {
  char expected[MaxIdDigits + NonceHexLength + 32];
  int expectedLength = snprintf(expected, sizeof(expected), "%s\n%u\n%s\ninstalled\n",
                                item.templateId, static_cast<unsigned>(item.slot), nonce);
  if (expectedLength <= 0 || static_cast<size_t>(expectedLength) >= sizeof(expected)) return false;
  return length == static_cast<size_t>(expectedLength) && memcmp(body, expected, length) == 0;
}

// Runs one authenticated exchange for `action` over the body already staged
// in work.body. Returns Installed on success (the shared success sentinel).
// The adapter omits template identifiers when item is null (sync).
template <typename Adapter>
Result step(Adapter& adapter, const char* action, const Pending* item,
            Workspace& work, size_t& responseLength, const char* nonce) {
  uint8_t challenge[EnrollmentAuth::ChallengeSize];
  if (!adapter.getChallenge(action, challenge)) return Result::AuthFailure;
  uint8_t tag[EnrollmentAuth::TagSize];
  if (!adapter.sign(action, challenge, reinterpret_cast<const uint8_t*>(work.body),
                    strlen(work.body), tag))
    return Result::AuthFailure;
  uint8_t responseTag[EnrollmentAuth::TagSize];
  if (!adapter.exchange(action, item ? item->templateId : nullptr, item ? item->slot : 0, nonce,
                        challenge, tag, work.response, sizeof(work.response), responseLength, responseTag))
    return Result::ServerFailure;
  if (!adapter.verify(action, challenge, work.response, responseLength, responseTag))
    return Result::VerifyFailure;
  return Result::Installed;
}

template <typename Sensor, typename Adapter>
Result runOnce(Sensor& sensor, Adapter& adapter, Workspace& work, Pending* installed = nullptr) {
  char nonce[NonceHexLength + 1];
  size_t responseLength = 0;

  // sync: discover at most one pending install.
  if (!adapter.makeNonce(nonce)) return Result::AuthFailure;
  int written = snprintf(work.body, sizeof(work.body), "%s\n", nonce);
  if (written <= 0 || static_cast<size_t>(written) >= sizeof(work.body)) return Result::AuthFailure;
  Result outcome = step(adapter, "sync", nullptr, work, responseLength, nonce);
  if (outcome != Result::Installed) return adapter.disabled ? Result::Disabled : outcome;
  bool pending = false;
  Pending item{};
  if (!parseSync(work.response, responseLength, nonce, pending, item)) return Result::DecodeFailure;
  if (!pending) return Result::NothingPending;

  if (item.removal) {
    // Queued removal: clear the sensor slot (tolerating an already-empty
    // slot), verify it reads empty, then confirm so the server can release
    // the slot once every holder has cleared it.
    bool occupied = false;
    if (sensor.inspectSlot(item.slot, occupied) != EnrollmentSensor::Ok) return Result::SensorFailure;
    if (occupied) {
      if (sensor.deleteModel(item.slot) != EnrollmentSensor::Ok) return Result::SensorFailure;
      if (sensor.inspectSlot(item.slot, occupied) != EnrollmentSensor::Ok || occupied) return Result::SensorFailure;
    }
    if (!adapter.makeNonce(nonce)) return Result::AuthFailure;
    written = snprintf(work.body, sizeof(work.body), "%u\n%s\nremoved\n",
                       static_cast<unsigned>(item.slot), nonce);
    if (written <= 0 || static_cast<size_t>(written) >= sizeof(work.body)) return Result::AuthFailure;
    outcome = step(adapter, "clear", &item, work, responseLength, nonce);
    if (outcome != Result::Installed) return adapter.disabled ? Result::Disabled : outcome;
    char expected[96];
    int expectedLength = snprintf(expected, sizeof(expected), "%u\n%s\ncleared\n",
                                  static_cast<unsigned>(item.slot), nonce);
    if (expectedLength <= 0 || static_cast<size_t>(expectedLength) >= sizeof(expected) ||
        responseLength != static_cast<size_t>(expectedLength) ||
        memcmp(work.response, expected, responseLength) != 0)
      return Result::VerifyFailure;
    if (installed != nullptr) *installed = item;
    return Result::Removed;
  }

  // fetch: download and decode the template inside the signed response.
  if (!adapter.makeNonce(nonce)) return Result::AuthFailure;
  written = snprintf(work.body, sizeof(work.body), "%s\n%u\n%s\nfetch\n",
                     item.templateId, static_cast<unsigned>(item.slot), nonce);
  if (written <= 0 || static_cast<size_t>(written) >= sizeof(work.body)) return Result::AuthFailure;
  outcome = step(adapter, "fetch", &item, work, responseLength, nonce);
  if (outcome != Result::Installed) return adapter.disabled ? Result::Disabled : outcome;
  size_t templateLength = 0;
  if (!parseFetch(work.response, responseLength, item, nonce,
                  work.templateData, sizeof(work.templateData), templateLength))
    return Result::DecodeFailure;

  // store: checked DownChar + Store, then verify the slot reads occupied.
  if (sensor.downChar(1, work.templateData, templateLength) != EnrollmentSensor::Ok)
    return Result::SensorFailure;
  if (sensor.storeModel(item.slot) != EnrollmentSensor::Ok) return Result::SensorFailure;
  bool occupied = false;
  if (sensor.inspectSlot(item.slot, occupied) != EnrollmentSensor::Ok || !occupied)
    return Result::SensorFailure;

  // confirm: record the install; the server inserts the scan binding.
  if (!adapter.makeNonce(nonce)) return Result::AuthFailure;
  written = snprintf(work.body, sizeof(work.body), "%s\n%u\n%s\nconfirmed\n",
                     item.templateId, static_cast<unsigned>(item.slot), nonce);
  if (written <= 0 || static_cast<size_t>(written) >= sizeof(work.body)) return Result::AuthFailure;
  outcome = step(adapter, "confirm", &item, work, responseLength, nonce);
  if (outcome != Result::Installed) return adapter.disabled ? Result::Disabled : outcome;
  if (!parseConfirm(work.response, responseLength, item, nonce)) return Result::VerifyFailure;
  if (installed != nullptr) *installed = item;
  return Result::Installed;
}
}
