#pragma once

#include <cstddef>
#include <cstdint>

namespace mokz::storage {

// 外部依存ゼロの CRC32C（Castagnoli: 0x82F63B78）
inline uint32_t computeCrc32c(const void* data, size_t size, uint32_t seed = 0u) noexcept {
    if (data == nullptr || size == 0u) {
        return seed;
    }
    const auto* bytes = static_cast<const uint8_t*>(data);
    uint32_t crc = ~seed;
    for (size_t i = 0; i < size; ++i) {
        crc ^= static_cast<uint32_t>(bytes[i]);
        for (int b = 0; b < 8; ++b) {
            const uint32_t mask = static_cast<uint32_t>(-static_cast<int32_t>(crc & 1u));
            crc = (crc >> 1u) ^ (0x82F63B78u & mask);
        }
    }
    return ~crc;
}

inline uint64_t hashBytesFnv1a64(const void* data, size_t size, uint64_t seed) noexcept {
    uint64_t h = 14695981039346656037ULL ^ seed;
    if (data != nullptr) {
        const auto* bytes = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < size; ++i) {
            h ^= static_cast<uint64_t>(bytes[i]);
            h *= 1099511628211ULL;
        }
    }
    return h;
}

inline uint64_t alignUp64(uint64_t value) noexcept {
    return (value + 63ULL) & ~63ULL;
}

} // namespace mokz::storage
