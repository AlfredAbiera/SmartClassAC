#pragma once

#include <stddef.h>
#include <stdint.h>

namespace EnrollmentSensor {
constexpr uint8_t Ok = 0;
constexpr uint8_t ProtocolError = 0xfe;
constexpr uint8_t Timeout = 0xff;
constexpr uint32_t TimeoutMs = 5000;
constexpr uint32_t DownCharAckGraceMs = 1000;
constexpr uint32_t DownCharSettleMs = 200;
constexpr size_t DataPacketBytes = 128;

// Transport provides available(), read(), and write(byte); clock provides
// now() and pause(ms). A protocol fault permanently poisons this session.
template <typename Transport, typename Clock>
class CheckedSensor {
 public:
  CheckedSensor(Transport& transport, Clock& clock) : transport_(transport), clock_(clock) {}

  uint8_t verifyPassword() {
    const uint8_t cmd[] = {0x13, 0, 0, 0, 0};
    uint8_t reply[1];
    return command(cmd, sizeof(cmd), reply, sizeof(reply));
  }

  uint8_t getParameters(uint16_t& capacity) {
    capacity = 0;
    const uint8_t cmd[] = {0x0f};
    uint8_t reply[17];
    uint8_t result = command(cmd, sizeof(cmd), reply, sizeof(reply));
    if (result != Ok) return result;
    uint16_t value = (static_cast<uint16_t>(reply[5]) << 8) | reply[6];
    if (value == 0) return fault();
    capacity = value;
    return Ok;
  }

  uint8_t readIndex(uint8_t page, uint8_t (&bitmap)[32]) {
    const uint8_t cmd[] = {0x1f, page};
    uint8_t reply[33];
    uint8_t result = command(cmd, sizeof(cmd), reply, sizeof(reply));
    if (result != Ok) return result;
    for (size_t i = 0; i < sizeof(bitmap); ++i) bitmap[i] = reply[i + 1];
    return Ok;
  }

  // Reports the sensor's index bit only; callers must separately obtain
  // explicit overwrite authorization and prevent concurrent sensor changes.
  uint8_t inspectSlot(uint16_t slot, bool& occupied) {
    uint16_t capacity = 0;
    uint8_t result = getParameters(capacity);
    if (result != Ok) return result;
    if (slot == 0 || slot >= capacity || slot / 256 > 255) return ProtocolError;
    uint8_t bitmap[32];
    result = readIndex(static_cast<uint8_t>(slot / 256), bitmap);
    if (result != Ok) return result;
    occupied = (bitmap[(slot % 256) / 8] & (1u << (slot % 8))) != 0;
    return Ok;
  }

  uint8_t getImage() {
    const uint8_t cmd[] = {0x01};
    uint8_t reply[1];
    return command(cmd, sizeof(cmd), reply, sizeof(reply));
  }

  uint8_t image2Tz(uint8_t buffer) {
    if (buffer != 1 && buffer != 2) return ProtocolError;
    const uint8_t cmd[] = {0x02, buffer};
    uint8_t reply[1];
    return command(cmd, sizeof(cmd), reply, sizeof(reply));
  }

  uint8_t createModel() {
    const uint8_t cmd[] = {0x05};
    uint8_t reply[1];
    return command(cmd, sizeof(cmd), reply, sizeof(reply));
  }

  uint8_t storeModel(uint16_t slot) {
    if (slot == 0) return ProtocolError;
    const uint8_t cmd[] = {0x06, 0x01, static_cast<uint8_t>(slot >> 8), static_cast<uint8_t>(slot)};
    uint8_t reply[1];
    return command(cmd, sizeof(cmd), reply, sizeof(reply));
  }

  uint8_t loadModel(uint16_t slot) {
    if (slot == 0) return ProtocolError;
    const uint8_t cmd[] = {0x07, 0x01, static_cast<uint8_t>(slot >> 8), static_cast<uint8_t>(slot)};
    uint8_t reply[1];
    return command(cmd, sizeof(cmd), reply, sizeof(reply));
  }

  // Uploads the char-buffer template to the host, validating every data
  // packet checksum. Reports the exact byte count; callers must not assume
  // a fixed template size (observed hardware emits 768 bytes).
  uint8_t upChar(uint8_t buffer, uint8_t* output, size_t capacity, size_t& length) {
    length = 0;
    if (buffer != 1 && buffer != 2) return ProtocolError;
    const uint8_t cmd[] = {0x08, buffer};
    uint8_t reply[1];
    uint8_t result = command(cmd, sizeof(cmd), reply, sizeof(reply));
    if (result != Ok) return result;
    return receiveData(output, capacity, length);
  }

  // Downloads a template into a char buffer as 128-byte data packets. The
  // DownChar acknowledgement is intermittent on this hardware family (bench
  // verified): total silence is tolerated before and after the data stream,
  // but any bytes that do arrive must form a valid acknowledgement. Callers
  // must treat the following checked Store as the authoritative result.
  uint8_t downChar(uint8_t buffer, const uint8_t* data, size_t length) {
    if (buffer != 1 && buffer != 2) return ProtocolError;
    if (data == nullptr || length == 0) return ProtocolError;
    if (poisoned_ || transport_.available()) return fault();
    const uint8_t cmd[] = {0x09, buffer};
    if (!sendFrame(0x01, cmd, sizeof(cmd))) return fault();
    uint32_t started = clock_.now();
    while (static_cast<uint32_t>(clock_.now() - started) < DownCharAckGraceMs) {
      if (transport_.available()) {
        uint8_t reply[1];
        uint8_t result = receiveAck(reply, sizeof(reply), started);
        if (result != Ok) return result;
        break;
      }
      clock_.pause(1);
    }
    for (size_t offset = 0; offset < length; offset += DataPacketBytes) {
      size_t take = length - offset < DataPacketBytes ? length - offset : DataPacketBytes;
      bool last = offset + take >= length;
      if (!sendFrame(last ? 0x08 : 0x02, data + offset, take)) return fault();
    }
    // A late acknowledgement after the data stream must be consumed and
    // validated so the next command starts on a clean wire.
    clock_.pause(DownCharSettleMs);
    if (transport_.available()) {
      uint8_t reply[1];
      uint8_t result = receiveAck(reply, sizeof(reply), clock_.now());
      if (result != Ok) return result;
    }
    return Ok;
  }

  uint8_t deleteModel(uint16_t slot) {
    if (slot == 0) return ProtocolError;
    const uint8_t cmd[] = {0x0c, static_cast<uint8_t>(slot >> 8), static_cast<uint8_t>(slot), 0x00, 0x01};
    uint8_t reply[1];
    return command(cmd, sizeof(cmd), reply, sizeof(reply));
  }

  uint8_t emptyDatabase() {
    const uint8_t cmd[] = {0x0d};
    uint8_t reply[1];
    return command(cmd, sizeof(cmd), reply, sizeof(reply));
  }

  uint8_t getTemplateCount(uint16_t& count) {
    count = 0;
    const uint8_t cmd[] = {0x1d};
    uint8_t reply[3];
    uint8_t result = command(cmd, sizeof(cmd), reply, sizeof(reply));
    if (result == Ok) count = (static_cast<uint16_t>(reply[1]) << 8) | reply[2];
    return result;
  }

  uint8_t clearAndVerifyEmpty() {
    uint16_t capacity = 0, count = 0;
    uint8_t result = verifyPassword();
    if (result != Ok) return result;
    result = getParameters(capacity);
    if (result != Ok) return result;
    if (capacity > 2048) return ProtocolError;
    result = emptyDatabase();
    if (result != Ok) return result;
    result = getTemplateCount(count);
    if (result != Ok) return result;
    if (count != 0) return ProtocolError;
    uint8_t bitmap[32];
    for (uint16_t page = 0; page < (capacity + 255u) / 256u; ++page) {
      result = readIndex(static_cast<uint8_t>(page), bitmap);
      if (result != Ok) return result;
      for (uint8_t value : bitmap) if (value != 0) return ProtocolError;
    }
    return Ok;
  }

 private:
  Transport& transport_;
  Clock& clock_;
  bool poisoned_ = false;

  uint8_t fault() {
    poisoned_ = true;
    return ProtocolError;
  }

  uint8_t command(const uint8_t* cmd, size_t commandLength, uint8_t* reply, size_t successLength) {
    if (poisoned_ || transport_.available()) return fault();
    if (!sendFrame(0x01, cmd, commandLength)) return fault();
    return receiveAck(reply, successLength, clock_.now());
  }

  bool sendFrame(uint8_t pid, const uint8_t* payload, size_t payloadLength) {
    const uint16_t wireLength = static_cast<uint16_t>(payloadLength + 2);
    const uint8_t header[] = {0xef, 0x01, 0xff, 0xff, 0xff, 0xff, pid,
                              static_cast<uint8_t>(wireLength >> 8), static_cast<uint8_t>(wireLength)};
    uint16_t sum = pid + wireLength;
    for (uint8_t b : header) if (transport_.write(b) != 1) return false;
    for (size_t i = 0; i < payloadLength; ++i) {
      if (transport_.write(payload[i]) != 1) return false;
      sum += payload[i];
    }
    return transport_.write(static_cast<uint8_t>(sum >> 8)) == 1 &&
           transport_.write(static_cast<uint8_t>(sum)) == 1;
  }

  uint8_t receiveAck(uint8_t* reply, size_t successLength, uint32_t started) {
    uint8_t packetHeader[9];
    for (uint8_t& b : packetHeader) if (!readByte(b, started)) return timeout();
    if (packetHeader[0] != 0xef || packetHeader[1] != 0x01 ||
        packetHeader[2] != 0xff || packetHeader[3] != 0xff ||
        packetHeader[4] != 0xff || packetHeader[5] != 0xff ||
        packetHeader[6] != 0x07) return fault();
    uint16_t length = (static_cast<uint16_t>(packetHeader[7]) << 8) | packetHeader[8];
    if (length < 3 || length > successLength + 2) return fault();
    const size_t payloadLength = length - 2;
    uint16_t sum = 0x07 + packetHeader[7] + packetHeader[8];
    for (size_t i = 0; i < payloadLength; ++i) {
      if (!readByte(reply[i], started)) return timeout();
      sum += reply[i];
    }
    uint8_t high, low;
    if (!readByte(high, started) || !readByte(low, started)) return timeout();
    if (sum != ((static_cast<uint16_t>(high) << 8) | low)) return fault();
    if ((reply[0] == Ok && payloadLength != successLength) ||
        (reply[0] != Ok && payloadLength != 1)) return fault();
    return reply[0];
  }

  // Reads the data-packet stream that follows an acknowledged UpChar:
  // continuation packets (0x02) then one final packet (0x08), each with a
  // validated header and checksum. Any fault poisons the session.
  uint8_t receiveData(uint8_t* output, size_t capacity, size_t& length) {
    length = 0;
    uint32_t started = clock_.now();
    while (true) {
      uint8_t header[9];
      for (uint8_t& b : header) if (!readByte(b, started)) return timeout();
      if (header[0] != 0xef || header[1] != 0x01 ||
          header[2] != 0xff || header[3] != 0xff ||
          header[4] != 0xff || header[5] != 0xff ||
          (header[6] != 0x02 && header[6] != 0x08)) return fault();
      uint16_t wireLength = (static_cast<uint16_t>(header[7]) << 8) | header[8];
      if (wireLength < 3) return fault();
      const size_t payloadLength = wireLength - 2;
      if (payloadLength > capacity - length) return fault();
      uint16_t sum = header[6] + header[7] + header[8];
      for (size_t i = 0; i < payloadLength; ++i) {
        if (!readByte(output[length + i], started)) return timeout();
        sum += output[length + i];
      }
      uint8_t high, low;
      if (!readByte(high, started) || !readByte(low, started)) return timeout();
      if (sum != ((static_cast<uint16_t>(high) << 8) | low)) return fault();
      length += payloadLength;
      if (header[6] == 0x08) return Ok;
    }
  }

  bool readByte(uint8_t& value, uint32_t started) {
    while (static_cast<uint32_t>(clock_.now() - started) < TimeoutMs) {
      if (transport_.available()) {
        int next = transport_.read();
        if (next < 0 || next > 255) return false;
        value = static_cast<uint8_t>(next);
        return true;
      }
      clock_.pause(1);
    }
    return false;
  }

  uint8_t timeout() {
    poisoned_ = true;
    return Timeout;
  }
};
}
