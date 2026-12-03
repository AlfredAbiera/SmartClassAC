#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <mbedtls/base64.h>
#include <mbedtls/platform_util.h>
#include "enrollment_auth.h"
#include "enrollment_sensor.h"

// After a confirmed new enrollment, reads the stored template back from the
// sensor flash slot (LoadChar + UpChar) and uploads it for distribution to
// other scanners. The enrollment itself is already complete: a failed upload
// changes nothing server-side, and the server accepts a retried upload from
// the same bound scanner at any time.
namespace TemplateUpload {
constexpr size_t MinTemplateBytes = 32;
constexpr size_t MaxTemplateBytes = 2048;
constexpr size_t EncodedCapacity = ((MaxTemplateBytes + 2) / 3) * 4 + 1;
constexpr size_t BodyCapacity = EncodedCapacity + 96;
constexpr size_t NonceHexLength = 64;

enum class Result : uint8_t {
  Uploaded, SensorFailure, EncodeFailure, AuthFailure, ServerFailure, VerifyFailure
};

// Template bytes are biometric data; the workspace zeroizes them when it
// leaves scope. Declare it static in the caller to keep it off the stack.
struct Workspace {
  uint8_t templateData[MaxTemplateBytes];
  char encoded[EncodedCapacity];
  char body[BodyCapacity];
  uint8_t response[256];
  ~Workspace() {
    mbedtls_platform_zeroize(templateData, sizeof(templateData));
    mbedtls_platform_zeroize(encoded, sizeof(encoded));
    mbedtls_platform_zeroize(body, sizeof(body));
  }
};

// The signed receipt must be exactly "{templateId}\n{slot}\n{nonce}\nstored\n".
inline bool matchesReceipt(const uint8_t* body, size_t length, uint16_t slot, const char* nonce) {
  char suffix[96];
  int suffixLength = snprintf(suffix, sizeof(suffix), "\n%u\n%s\nstored\n",
                              static_cast<unsigned>(slot), nonce);
  if (suffixLength <= 0 || static_cast<size_t>(suffixLength) >= sizeof(suffix)) return false;
  if (length <= static_cast<size_t>(suffixLength)) return false;
  const size_t idLength = length - static_cast<size_t>(suffixLength);
  if (idLength > 19) return false;
  for (size_t i = 0; i < idLength; ++i)
    if (body[i] < '0' || body[i] > '9') return false;
  return memcmp(body + idLength, suffix, static_cast<size_t>(suffixLength)) == 0;
}

// Adapter supplies getChallenge, makeNonce, sign, exchange and verify over
// the template_upload challenge/HMAC protocol. Sensor is the checked sensor.
template <typename Sensor, typename Adapter>
Result runOnce(Sensor& sensor, Adapter& adapter, uint16_t slot, Workspace& work) {
  if (slot == 0) return Result::SensorFailure;
  // Loading from flash guarantees the uploaded bytes match what was stored,
  // regardless of what the char buffers held after capture.
  if (sensor.loadModel(slot) != EnrollmentSensor::Ok) return Result::SensorFailure;
  size_t length = 0;
  if (sensor.upChar(1, work.templateData, sizeof(work.templateData), length) != EnrollmentSensor::Ok ||
      length < MinTemplateBytes || length > MaxTemplateBytes)
    return Result::SensorFailure;

  size_t encodedLength = 0;
  if (mbedtls_base64_encode(reinterpret_cast<unsigned char*>(work.encoded), sizeof(work.encoded) - 1,
                            &encodedLength, work.templateData, length) != 0)
    return Result::EncodeFailure;
  work.encoded[encodedLength] = '\0';

  uint8_t challenge[EnrollmentAuth::ChallengeSize];
  char nonce[NonceHexLength + 1];
  if (!adapter.getChallenge(challenge) || !adapter.makeNonce(nonce)) return Result::AuthFailure;

  int bodyLength = snprintf(work.body, sizeof(work.body), "%u\n%s\n%s\nupload\n",
                            static_cast<unsigned>(slot), work.encoded, nonce);
  if (bodyLength <= 0 || static_cast<size_t>(bodyLength) >= sizeof(work.body))
    return Result::EncodeFailure;

  uint8_t tag[EnrollmentAuth::TagSize];
  if (!adapter.sign(challenge, reinterpret_cast<const uint8_t*>(work.body),
                    static_cast<size_t>(bodyLength), tag))
    return Result::AuthFailure;

  size_t responseLength = 0;
  uint8_t responseTag[EnrollmentAuth::TagSize];
  if (!adapter.exchange(slot, work.encoded, nonce, challenge, tag,
                        work.response, sizeof(work.response), responseLength, responseTag))
    return Result::ServerFailure;
  if (!adapter.verify(challenge, work.response, responseLength, responseTag))
    return Result::VerifyFailure;
  return matchesReceipt(work.response, responseLength, slot, nonce)
      ? Result::Uploaded : Result::VerifyFailure;
}
}
