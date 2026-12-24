#pragma once

#include <cstddef>
#include <cstdint>

namespace esphome {
namespace guardian_rfid {

// ISO/IEC 14443-3 CRC_A (preset 0x6363, reflected polynomial 0x8408), in
// transmission order: low byte first.
//
// Computed here rather than on the MFRC522. The chip's CRC coprocessor costs a
// FIFO load, a command, a poll and two register reads per frame - six I2C
// transactions and up to a millisecond of waiting - and every card read needs
// two of them. In a header of its own so it can be tested on a PC.
inline void crc_a(const uint8_t *data, size_t len, uint8_t out2[2]) {
  uint16_t crc = 0x6363;
  for (size_t i = 0; i < len; i++) {
    uint8_t b = (uint8_t) (data[i] ^ (uint8_t) (crc & 0xFF));
    b = (uint8_t) (b ^ (uint8_t) (b << 4));
    crc = (uint16_t) ((crc >> 8) ^ ((uint16_t) b << 8) ^ ((uint16_t) b << 3) ^ (b >> 4));
  }
  out2[0] = (uint8_t) (crc & 0xFF);
  out2[1] = (uint8_t) (crc >> 8);
}

}  // namespace guardian_rfid
}  // namespace esphome
