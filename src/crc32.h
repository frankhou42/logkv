#pragma once

#include <cstddef>
#include <cstdint>

namespace logkv {

// CRC-32 (IEEE 802.3, reflected polynomial 0xEDB88320). Pass a previous
// result as `crc` to extend a checksum over multiple buffers.
uint32_t Crc32(const void* data, size_t n, uint32_t crc = 0);

}  // namespace logkv
