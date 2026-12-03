// ---------------------------------------------------------------------------
// AS608 template transfer proof-of-concept (bench test only, NOT production).
//
// Goal: prove a fingerprint template enrolled on module A can be uploaded to
// the ESP32 (UpChar 0x08), downloaded into module B (DownChar 0x09), stored,
// and then matched with the same finger on module B.
//
// Wiring (TWO_MODULES == 1):
//   Module A (enrollment source) — same wiring as the production scanner:
//     A TX -> GPIO16 (ESP RX2),  A RX -> GPIO17 (ESP TX2)
//   Module B (transfer target):
//     B TX -> GPIO25 (ESP RX1),  B RX -> GPIO26 (ESP TX1)
//   Both modules: 3.3V + GND shared with the ESP32.
//
// Wiring (TWO_MODULES == 0): single UART on GPIO16/17. Enroll + upload with
// module A attached, power down, swap in module B, then download + verify.
// The template stays in ESP32 RAM between swaps, so do not reset the board.
//
// Serial console: 115200 baud. Send one-letter commands (newline optional):
//   a  handshake module A          b  handshake module B
//   e  enroll finger on A (capture x2 + RegModel; nothing stored on A)
//   u  UpChar: A char buffer -> ESP32 RAM
//   d  DownChar: ESP32 RAM -> B char buffer, then Store into POC_SLOT
//   v  verify: capture finger on B and Search the library
//   x  delete POC_SLOT on B        X  empty module B database
//   c  template counts on A and B
//
// Expected PoC pass: e, u (reports ~512 bytes), d, then v matches the same
// finger at POC_SLOT with a sane score. If v fails repeatedly the modules'
// template formats are not interchangeable (different firmware family).
// ---------------------------------------------------------------------------

#include <Arduino.h>

#define TWO_MODULES 1

#define POC_BAUD 57600
#define POC_SLOT 1  // target page id on module B

#define MODULE_A_RX_PIN 16  // ESP RX <- module A TX
#define MODULE_A_TX_PIN 17  // ESP TX -> module A RX
#define MODULE_B_RX_PIN 25  // ESP RX <- module B TX
#define MODULE_B_TX_PIN 26  // ESP TX -> module B RX

// Generous: AS608 models are 512 bytes, some clones emit 768 or 1536.
constexpr size_t TemplateCapacity = 2048;
constexpr uint32_t ByteTimeoutMs = 2000;

constexpr uint8_t PidCommand = 0x01;
constexpr uint8_t PidData = 0x02;
constexpr uint8_t PidAck = 0x07;
constexpr uint8_t PidDataEnd = 0x08;

constexpr uint8_t Ok = 0x00;
constexpr uint8_t NoFinger = 0x02;
constexpr uint8_t ErrTimeout = 0xff;
constexpr uint8_t ErrProtocol = 0xfe;

HardwareSerial serialA(2);
#if TWO_MODULES
HardwareSerial serialB(1);
#else
HardwareSerial& serialB = serialA;
#endif

uint8_t templateBuffer[TemplateCapacity];
size_t templateLength = 0;

// Debug trace of the most recent exchange, to tell "module silent" apart
// from "module answered garbage" when something fails.
uint8_t rxTrace[16];
size_t rxTraceLength = 0;
size_t rxCount = 0;

// --------------------------- raw protocol helpers ---------------------------

bool readByte(HardwareSerial& port, uint8_t& value, uint32_t timeoutMs = ByteTimeoutMs) {
  uint32_t started = millis();
  while (millis() - started < timeoutMs) {
    if (port.available()) {
      int next = port.read();
      if (next < 0) return false;
      value = static_cast<uint8_t>(next);
      if (rxTraceLength < sizeof(rxTrace)) rxTrace[rxTraceLength++] = value;
      ++rxCount;
      return true;
    }
    delay(1);
  }
  return false;
}

void drain(HardwareSerial& port) {
  while (port.available()) port.read();
}

void sendPacket(HardwareSerial& port, uint8_t pid, const uint8_t* payload, uint16_t payloadLength) {
  const uint16_t wireLength = payloadLength + 2;  // payload + checksum
  const uint8_t header[] = {0xef, 0x01, 0xff, 0xff, 0xff, 0xff, pid,
                            static_cast<uint8_t>(wireLength >> 8), static_cast<uint8_t>(wireLength)};
  uint16_t sum = pid + wireLength;
  port.write(header, sizeof(header));
  for (uint16_t i = 0; i < payloadLength; ++i) sum += payload[i];
  port.write(payload, payloadLength);
  port.write(static_cast<uint8_t>(sum >> 8));
  port.write(static_cast<uint8_t>(sum));
}

// Reads one packet, validating header, length bounds, and checksum.
uint8_t receivePacket(HardwareSerial& port, uint8_t& pid, uint8_t* payload, size_t maxPayload,
                      size_t& payloadLength, uint32_t timeoutMs = ByteTimeoutMs) {
  uint8_t header[9];
  for (uint8_t& b : header) if (!readByte(port, b, timeoutMs)) return ErrTimeout;
  if (header[0] != 0xef || header[1] != 0x01 ||
      header[2] != 0xff || header[3] != 0xff || header[4] != 0xff || header[5] != 0xff) return ErrProtocol;
  pid = header[6];
  uint16_t length = (static_cast<uint16_t>(header[7]) << 8) | header[8];
  if (length < 2 || static_cast<size_t>(length - 2) > maxPayload) return ErrProtocol;
  payloadLength = length - 2;
  uint16_t sum = pid + header[7] + header[8];
  for (size_t i = 0; i < payloadLength; ++i) {
    if (!readByte(port, payload[i])) return ErrTimeout;
    sum += payload[i];
  }
  uint8_t high, low;
  if (!readByte(port, high) || !readByte(port, low)) return ErrTimeout;
  if (sum != ((static_cast<uint16_t>(high) << 8) | low)) return ErrProtocol;
  return Ok;
}

// Sends a command and returns the ack confirmation code (reply[0]).
uint8_t command(HardwareSerial& port, const uint8_t* cmd, uint16_t commandLength,
                uint8_t* reply = nullptr, size_t replyCapacity = 0, size_t* replyLength = nullptr) {
  drain(port);
  rxTraceLength = 0;
  rxCount = 0;
  sendPacket(port, PidCommand, cmd, commandLength);
  uint8_t pid = 0;
  uint8_t payload[48];
  size_t payloadLength = 0;
  uint8_t result = receivePacket(port, pid, payload, sizeof(payload), payloadLength);
  if (result != Ok) return result;
  if (pid != PidAck || payloadLength < 1) return ErrProtocol;
  if (reply != nullptr && replyLength != nullptr) {
    size_t copy = payloadLength - 1;
    if (copy > replyCapacity) copy = replyCapacity;
    memcpy(reply, payload + 1, copy);
    *replyLength = copy;
  }
  return payload[0];
}

const char* errorName(uint8_t code) {
  switch (code) {
    case Ok: return "OK";
    case 0x01: return "packet receive error";
    case NoFinger: return "no finger";
    case 0x03: return "imaging failed";
    case 0x06: return "image too messy";
    case 0x07: return "too few features";
    case 0x08: return "no match";
    case 0x09: return "not found in library";
    case 0x0a: return "captures did not combine (different fingers?)";
    case 0x0b: return "page id out of range";
    case 0x0d: return "command failed";
    case 0x0e: return "module refused data stream";
    case 0x13: return "wrong password";
    case 0x18: return "flash write error";
    case ErrProtocol: return "protocol/checksum error";
    case ErrTimeout: return "timeout";
    default: return "unknown error";
  }
}

bool report(const char* step, uint8_t code) {
  Serial.printf("  %s: %s (0x%02x)\n", step, errorName(code), code);
  if (code == ErrTimeout || code == ErrProtocol) {
    if (rxCount == 0) {
      Serial.println("  [debug] module sent 0 bytes — check power, GND, and TX/RX wiring");
    } else {
      Serial.printf("  [debug] module sent %u bytes:", static_cast<unsigned>(rxCount));
      for (size_t i = 0; i < rxTraceLength; ++i) Serial.printf(" %02x", rxTrace[i]);
      Serial.println(rxTrace[0] == 0xef ? " (framing looks right)" : " (garbage — baud/noise?)");
    }
  }
  return code == Ok;
}

// ------------------------------ sensor actions ------------------------------

bool handshake(HardwareSerial& port, const char* label) {
  const uint8_t verify[] = {0x13, 0x00, 0x00, 0x00, 0x00};
  uint8_t result = command(port, verify, sizeof(verify));
  if (result != Ok) {
    Serial.printf("Module %s handshake FAILED: %s\n", label, errorName(result));
    return false;
  }
  const uint8_t readParams[] = {0x0f};
  uint8_t params[16];
  size_t paramsLength = 0;
  result = command(port, readParams, sizeof(readParams), params, sizeof(params), &paramsLength);
  if (result != Ok || paramsLength < 16) {
    Serial.printf("Module %s: ReadSysPara failed: %s\n", label, errorName(result));
    return false;
  }
  uint16_t capacity = (static_cast<uint16_t>(params[4]) << 8) | params[5];
  uint16_t packetCode = (static_cast<uint16_t>(params[12]) << 8) | params[13];
  Serial.printf("Module %s OK — capacity %u, packet size %u bytes\n",
                label, capacity, 32u << (packetCode & 0x03));
  return true;
}

uint8_t waitForFinger(HardwareSerial& port) {
  Serial.println("  Place finger...");
  while (true) {
    const uint8_t genImg[] = {0x01};
    uint8_t result = command(port, genImg, sizeof(genImg));
    if (result == NoFinger) { delay(100); continue; }
    return result;
  }
}

void waitForRemoval(HardwareSerial& port) {
  Serial.println("  Remove finger...");
  while (true) {
    const uint8_t genImg[] = {0x01};
    if (command(port, genImg, sizeof(genImg)) == NoFinger) return;
    delay(100);
  }
}

// Enrolls into module A's char buffers only; nothing is written to A's flash.
bool enrollOnA() {
  Serial.println("Enrolling on module A (template stays in its char buffer):");
  if (!report("capture 1", waitForFinger(serialA))) return false;
  const uint8_t tz1[] = {0x02, 0x01};
  if (!report("extract 1", command(serialA, tz1, sizeof(tz1)))) return false;
  waitForRemoval(serialA);
  if (!report("capture 2", waitForFinger(serialA))) return false;
  const uint8_t tz2[] = {0x02, 0x02};
  if (!report("extract 2", command(serialA, tz2, sizeof(tz2)))) return false;
  const uint8_t regModel[] = {0x05};
  if (!report("combine (RegModel)", command(serialA, regModel, sizeof(regModel)))) return false;
  Serial.println("Enroll OK. Next: 'u' to upload the template to the ESP32.");
  return true;
}

bool uploadFromA() {
  Serial.println("UpChar: module A char buffer 1 -> ESP32 RAM:");
  const uint8_t upChar[] = {0x08, 0x01};
  if (!report("UpChar ack", command(serialA, upChar, sizeof(upChar)))) return false;
  templateLength = 0;
  while (true) {
    uint8_t pid = 0;
    uint8_t payload[300];
    size_t payloadLength = 0;
    uint8_t result = receivePacket(serialA, pid, payload, sizeof(payload), payloadLength);
    if (result != Ok) return report("data packet", result);
    if (pid != PidData && pid != PidDataEnd) return report("data packet", ErrProtocol);
    if (templateLength + payloadLength > TemplateCapacity) return report("data packet", ErrProtocol);
    memcpy(templateBuffer + templateLength, payload, payloadLength);
    templateLength += payloadLength;
    if (pid == PidDataEnd) break;
  }
  Serial.printf("Received %u template bytes. First 16:", static_cast<unsigned>(templateLength));
  for (size_t i = 0; i < 16 && i < templateLength; ++i) Serial.printf(" %02x", templateBuffer[i]);
  Serial.println();
#if TWO_MODULES
  Serial.println("Next: 'd' to download into module B.");
#else
  Serial.println("Power down, swap in module B, then 'b' to handshake and 'd' to download.");
#endif
  return true;
}

bool downloadToB() {
  if (templateLength == 0) {
    Serial.println("No template in RAM yet — run 'e' then 'u' first.");
    return false;
  }
  Serial.printf("DownChar: ESP32 RAM (%u bytes) -> module B, store slot %u:\n",
                static_cast<unsigned>(templateLength), POC_SLOT);
  // Some AS608-family firmware (e.g. R308-style, 768-byte templates) never
  // acks DownChar — it silently waits for the data stream. Treat the ack as
  // optional: wait briefly, and if the module stays completely silent,
  // proceed; the Store result below is the authoritative check.
  const uint8_t downChar[] = {0x09, 0x01};
  drain(serialB);
  rxTraceLength = 0;
  rxCount = 0;
  sendPacket(serialB, PidCommand, downChar, sizeof(downChar));
  uint8_t pid = 0;
  uint8_t ackPayload[8];
  size_t ackLength = 0;
  uint8_t ack = receivePacket(serialB, pid, ackPayload, sizeof(ackPayload), ackLength, 1000);
  if (ack == ErrTimeout && rxCount == 0) {
    Serial.println("  DownChar ack: none (known quirk on some modules) — sending data anyway");
  } else if (ack == Ok && pid == PidAck && ackLength >= 1 && ackPayload[0] == Ok) {
    report("DownChar ack", Ok);
  } else {
    return report("DownChar ack", ack == Ok ? (ackLength >= 1 ? ackPayload[0] : ErrProtocol) : ack);
  }
  const size_t chunk = 128;  // must not exceed the module's configured packet size
  for (size_t offset = 0; offset < templateLength; offset += chunk) {
    size_t remaining = templateLength - offset;
    size_t take = remaining < chunk ? remaining : chunk;
    bool last = offset + take >= templateLength;
    sendPacket(serialB, last ? PidDataEnd : PidData, templateBuffer + offset, take);
  }
  serialB.flush();
  delay(100);  // let the module digest the stream; DownChar sends no data ack
  const uint8_t store[] = {0x06, 0x01, static_cast<uint8_t>(POC_SLOT >> 8), static_cast<uint8_t>(POC_SLOT & 0xff)};
  if (!report("Store", command(serialB, store, sizeof(store)))) return false;
  Serial.println("Stored on module B. Next: 'v' to verify with the same finger.");
  return true;
}

bool verifyOnB() {
  Serial.println("Verify on module B:");
  if (!report("capture", waitForFinger(serialB))) return false;
  const uint8_t tz1[] = {0x02, 0x01};
  if (!report("extract", command(serialB, tz1, sizeof(tz1)))) return false;
  const uint8_t search[] = {0x04, 0x01, 0x00, 0x00, 0x03, 0xe8};  // search pages 0..1000
  uint8_t reply[4];
  size_t replyLength = 0;
  uint8_t result = command(serialB, search, sizeof(search), reply, sizeof(reply), &replyLength);
  if (result != Ok || replyLength < 4) return report("search", result);
  uint16_t page = (static_cast<uint16_t>(reply[0]) << 8) | reply[1];
  uint16_t score = (static_cast<uint16_t>(reply[2]) << 8) | reply[3];
  Serial.printf("  MATCH at slot %u, score %u %s\n", page, score,
                page == POC_SLOT ? "— PoC PASS: cross-module transfer works!" : "(unexpected slot)");
  return true;
}

void printCounts() {
  const uint8_t countCmd[] = {0x1d};
  uint8_t reply[2];
  size_t replyLength = 0;
  uint8_t result = command(serialA, countCmd, sizeof(countCmd), reply, sizeof(reply), &replyLength);
  if (result == Ok && replyLength >= 2)
    Serial.printf("Module A templates: %u\n", (static_cast<uint16_t>(reply[0]) << 8) | reply[1]);
  else
    Serial.printf("Module A count failed: %s\n", errorName(result));
#if TWO_MODULES
  result = command(serialB, countCmd, sizeof(countCmd), reply, sizeof(reply), &replyLength);
  if (result == Ok && replyLength >= 2)
    Serial.printf("Module B templates: %u\n", (static_cast<uint16_t>(reply[0]) << 8) | reply[1]);
  else
    Serial.printf("Module B count failed: %s\n", errorName(result));
#endif
}

// --------------------------------- console ----------------------------------

void printMenu() {
  Serial.println();
  Serial.println("=== AS608 template transfer PoC ===");
  Serial.println("a: handshake A   b: handshake B   c: template counts");
  Serial.println("e: enroll on A   u: upload A->RAM  d: download RAM->B + store");
  Serial.println("v: verify finger on B   x: delete PoC slot on B   X: empty B");
}

void setup() {
  Serial.begin(115200);
  delay(300);
  serialA.begin(POC_BAUD, SERIAL_8N1, MODULE_A_RX_PIN, MODULE_A_TX_PIN);
#if TWO_MODULES
  serialB.begin(POC_BAUD, SERIAL_8N1, MODULE_B_RX_PIN, MODULE_B_TX_PIN);
#endif
  delay(200);
  printMenu();
  handshake(serialA, "A");
#if TWO_MODULES
  handshake(serialB, "B");
#endif
}

void loop() {
  if (!Serial.available()) { delay(20); return; }
  char choice = static_cast<char>(Serial.read());
  if (choice == '\r' || choice == '\n' || choice == ' ') return;
  switch (choice) {
    case 'a': handshake(serialA, "A"); break;
    case 'b': handshake(serialB, "B"); break;
    case 'c': printCounts(); break;
    case 'e': enrollOnA(); break;
    case 'u': uploadFromA(); break;
    case 'd': downloadToB(); break;
    case 'v': verifyOnB(); break;
    case 'x': {
      const uint8_t del[] = {0x0c, static_cast<uint8_t>(POC_SLOT >> 8),
                             static_cast<uint8_t>(POC_SLOT & 0xff), 0x00, 0x01};
      report("delete slot on B", command(serialB, del, sizeof(del)));
      break;
    }
    case 'X': {
      const uint8_t empty[] = {0x0d};
      report("empty module B", command(serialB, empty, sizeof(empty)));
      break;
    }
    default: printMenu(); break;
  }
}
