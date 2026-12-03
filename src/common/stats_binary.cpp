#include "stats_binary.h"

#include <array>
#include <utility>

namespace StatsBinary {
namespace {

constexpr std::array<uint8_t, 4> Magic{'C', 'R', 'A', 'S'};
constexpr uint32_t Version = 1;
constexpr size_t HeaderBytes = 28;
constexpr size_t StatBytes = 9;
constexpr size_t AchievementBytes = 8 + 32 * (4 + 4);

bool AddSize(size_t amount, size_t& total) {
    if (amount > MaxBytes - total) return false;
    total += amount;
    return true;
}

void Write32(std::vector<uint8_t>& bytes, uint32_t value) {
    for (unsigned shift = 0; shift < 32; shift += 8)
        bytes.push_back(static_cast<uint8_t>(value >> shift));
}

class Reader {
public:
    explicit Reader(std::span<const uint8_t> bytes) : bytes_(bytes) {}

    size_t Remaining() const { return bytes_.size() - position_; }

    bool Byte(uint8_t& value) {
        if (!Remaining()) return false;
        value = bytes_[position_++];
        return true;
    }

    bool Number(uint32_t& value) {
        if (Remaining() < 4) return false;
        value = 0;
        for (unsigned shift = 0; shift < 32; shift += 8)
            value |= uint32_t(bytes_[position_++]) << shift;
        return true;
    }

    bool Bytes(size_t length, std::span<const uint8_t>& value) {
        if (length > Remaining()) return false;
        value = bytes_.subspan(position_, length);
        position_ += length;
        return true;
    }

private:
    std::span<const uint8_t> bytes_;
    size_t position_ = 0;
};

} // namespace

bool Encode(uint32_t appId, const StatsStore::AppStats& stats,
            std::vector<uint8_t>& output) {
    if (!appId || stats.stats.size() > MaxBytes / StatBytes ||
        stats.achievements.size() > MaxBytes / AchievementBytes)
        return false;
    size_t size = HeaderBytes;
    if (!AddSize(stats.schema.size(), size) ||
        !AddSize(stats.stats.size() * StatBytes, size) ||
        !AddSize(stats.achievements.size() * AchievementBytes, size))
        return false;
    for (const auto& stat : stats.stats)
        if (static_cast<uint8_t>(stat.merge) > static_cast<uint8_t>(StatsStore::StatMerge::MaxFloat))
            return false;
    for (const auto& block : stats.achievements)
        for (const auto& name : block.names)
            if (!AddSize(name.size(), size)) return false;

    std::vector<uint8_t> bytes;
    bytes.reserve(size);
    bytes.insert(bytes.end(), Magic.begin(), Magic.end());
    Write32(bytes, Version);
    Write32(bytes, appId);
    Write32(bytes, stats.crcStats);
    Write32(bytes, static_cast<uint32_t>(stats.stats.size()));
    Write32(bytes, static_cast<uint32_t>(stats.achievements.size()));
    Write32(bytes, static_cast<uint32_t>(stats.schema.size()));
    for (const auto& stat : stats.stats) {
        Write32(bytes, stat.statId);
        Write32(bytes, stat.value);
        bytes.push_back(static_cast<uint8_t>(stat.merge));
    }
    for (const auto& block : stats.achievements) {
        Write32(bytes, block.statId);
        Write32(bytes, block.bits);
        for (const auto time : block.unlockTimes) Write32(bytes, time);
        for (const auto& name : block.names) {
            Write32(bytes, static_cast<uint32_t>(name.size()));
            bytes.insert(bytes.end(), name.begin(), name.end());
        }
    }
    bytes.insert(bytes.end(), stats.schema.begin(), stats.schema.end());
    output = std::move(bytes);
    return true;
}

bool Decode(uint32_t expectedAppId, std::span<const uint8_t> input,
            StatsStore::AppStats& output) {
    if (!expectedAppId || input.size() < HeaderBytes || input.size() > MaxBytes)
        return false;
    Reader reader(input);
    for (const auto expected : Magic) {
        uint8_t actual = 0;
        if (!reader.Byte(actual) || actual != expected) return false;
    }
    uint32_t version = 0, appId = 0, statCount = 0, achievementCount = 0, schemaSize = 0;
    StatsStore::AppStats decoded{};
    if (!reader.Number(version) || version != Version ||
        !reader.Number(appId) || appId != expectedAppId ||
        !reader.Number(decoded.crcStats) || !reader.Number(statCount) ||
        !reader.Number(achievementCount) || !reader.Number(schemaSize))
        return false;

    // Bound allocations by the complete wire payload before allocating arrays.
    if (schemaSize > reader.Remaining()) return false;
    size_t available = reader.Remaining() - schemaSize;
    if (statCount > available / StatBytes) return false;
    available -= size_t(statCount) * StatBytes;
    if (achievementCount > available / AchievementBytes) return false;

    decoded.stats.reserve(statCount);
    for (uint32_t i = 0; i < statCount; ++i) {
        StatsStore::StatEntry stat{};
        uint8_t merge = 0;
        if (!reader.Number(stat.statId) || !reader.Number(stat.value) ||
            !reader.Byte(merge) || merge > static_cast<uint8_t>(StatsStore::StatMerge::MaxFloat))
            return false;
        stat.merge = static_cast<StatsStore::StatMerge>(merge);
        decoded.stats.push_back(stat);
    }
    decoded.achievements.reserve(achievementCount);
    for (uint32_t i = 0; i < achievementCount; ++i) {
        StatsStore::AchievementBlock block{};
        if (!reader.Number(block.statId) || !reader.Number(block.bits)) return false;
        for (auto& time : block.unlockTimes)
            if (!reader.Number(time)) return false;
        for (auto& name : block.names) {
            uint32_t length = 0;
            std::span<const uint8_t> text;
            if (!reader.Number(length) || !reader.Bytes(length, text)) return false;
            name.assign(reinterpret_cast<const char*>(text.data()), text.size());
        }
        decoded.achievements.push_back(std::move(block));
    }
    std::span<const uint8_t> schema;
    if (!reader.Bytes(schemaSize, schema) || reader.Remaining()) return false;
    decoded.schema.assign(schema.begin(), schema.end());
    output = std::move(decoded);
    return true;
}

} // namespace StatsBinary
