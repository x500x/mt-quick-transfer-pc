#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace mtqt {

uint32_t crc32_ieee(const uint8_t* data, size_t len);

// Standard RFC 1952 GZIP compression & decompression (interoperable with Java GZIPInputStream / Python gzip)
bool gzip_compress(const uint8_t* data, size_t len, std::vector<uint8_t>& out);
bool gzip_decompress(const uint8_t* gz, size_t len, std::vector<uint8_t>& out, size_t max_out_size = 64 * 1024 * 1024);

} // namespace mtqt
