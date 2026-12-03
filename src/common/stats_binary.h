#pragma once

#include "stats_store.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace StatsBinary {

inline constexpr size_t MaxBytes = 64 * 1024 * 1024;

// Version 1 stores CRC, stat values/merge rules, achievement blocks and schema.
// Playtime is excluded. Integers and lengths are explicitly little-endian.
// Both functions leave output unchanged on invalid input or an exceeded limit.
bool Encode(uint32_t appId, const StatsStore::AppStats& stats,
            std::vector<uint8_t>& output);
bool Decode(uint32_t expectedAppId, std::span<const uint8_t> input,
            StatsStore::AppStats& output);

} // namespace StatsBinary
