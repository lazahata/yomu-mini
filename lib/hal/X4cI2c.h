#pragma once

#include <cstdint>

namespace x4ci2c {

void ensureBus();
bool writeReg(uint8_t addr, uint8_t reg, uint8_t value);
bool writeRegs(uint8_t addr, uint8_t reg, const uint8_t* src, uint8_t len);
bool readRegs(uint8_t addr, uint8_t reg, uint8_t* dst, uint8_t len);
bool readReg8(uint8_t addr, uint8_t reg, uint8_t& out);
bool readReg16LE(uint8_t addr, uint8_t reg, uint16_t& out);

}  // namespace x4ci2c
