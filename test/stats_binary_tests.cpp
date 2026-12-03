#include "stats_binary.h"

#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {

using Bytes = std::vector<uint8_t>;
constexpr uint32_t App = 264710;
int checks = 0;

void Check(bool condition, const char* message) {
    ++checks;
    if (!condition) {
        std::fprintf(stderr, "FAILED: %s\n", message);
        std::exit(1);
    }
}

void Number(Bytes& bytes, size_t offset, uint32_t value) {
    for (unsigned shift = 0; shift < 32; shift += 8)
        bytes[offset++] = static_cast<uint8_t>(value >> shift);
}

StatsStore::AppStats Snapshot() {
    StatsStore::AppStats result{};
    result.crcStats = 0x78563412;
    result.stats = {{7, 0x80000001, StatsStore::StatMerge::BitwiseOr},
                    {8, 0xffffffff, StatsStore::StatMerge::MaxInt},
                    {9, 0x3f800000, StatsStore::StatMerge::MaxFloat},
                    {10, 42, StatsStore::StatMerge::Overwrite}};
    StatsStore::AchievementBlock block{};
    block.statId = 7;
    block.bits = 0x80000001;
    block.unlockTimes[0] = 1700000000;
    block.unlockTimes[31] = 1700000300;
    block.names[0] = "First achievement";
    block.names[31] = "成就 🌟";
    result.achievements.push_back(block);
    result.schema = {0, 1, 2, 0xff, 0, 42};
    result.playtime.minutesForever = 1000;
    result.playtime.minutesLastTwoWeeks = 12;
    result.playtime.lastPlayedTime = 1700000300;
    result.playtime.perDevice["test-device"].windows = 1000;
    return result;
}

void Reject(const Bytes& bytes, uint32_t app = App) {
    auto output = Snapshot();
    Bytes before, after;
    Check(StatsBinary::Encode(App, output, before), "sentinel snapshot encodes");
    Check(!StatsBinary::Decode(app, bytes, output), "invalid binary snapshot is rejected");
    Check(StatsBinary::Encode(App, output, after) && before == after &&
          output.playtime.minutesForever == 1000 && output.playtime.perDevice.size() == 1,
          "failed decode preserves the entire caller snapshot");
}

void RoundTrip() {
    const auto source = Snapshot();
    Bytes bytes;
    Check(StatsBinary::Encode(App, source, bytes), "snapshot with schema encodes");
    Check(bytes[0] == 'C' && bytes[1] == 'R' && bytes[2] == 'A' && bytes[3] == 'S' &&
          bytes[4] == 1 && bytes[5] == 0 && bytes[12] == 0x12 && bytes[15] == 0x78,
          "header uses version one and explicit little-endian integers");
    StatsStore::AppStats output{};
    Check(StatsBinary::Decode(App, bytes, output), "snapshot with schema decodes");
    Check(output.crcStats == source.crcStats && output.stats.size() == source.stats.size() &&
          output.schema == source.schema && output.achievements.size() == 1,
          "CRC, counts and exact schema survive round trip");
    for (size_t i = 0; i < source.stats.size(); ++i)
        Check(output.stats[i].statId == source.stats[i].statId &&
              output.stats[i].value == source.stats[i].value &&
              output.stats[i].merge == source.stats[i].merge,
              "stat identity, binary value and merge rule survive round trip");
    const auto& block = output.achievements.front();
    Check(block.statId == 7 && block.bits == 0x80000001 &&
          block.unlockTimes[0] == 1700000000 && block.unlockTimes[31] == 1700000300 &&
          block.names[0] == source.achievements[0].names[0] &&
          block.names[31] == source.achievements[0].names[31],
          "achievement edge bits, unlock times and UTF-8 names survive round trip");
    Check(output.playtime.minutesForever == 0 && output.playtime.minutesLastTwoWeeks == 0 &&
          output.playtime.lastPlayedTime == 0 && output.playtime.perDevice.empty(),
          "binary achievement snapshot does not carry playtime");
    Bytes reencoded;
    Check(StatsBinary::Encode(App, output, reencoded) && reencoded == bytes,
          "binary snapshot serialization is deterministic");

    Reject(bytes, App + 1);
    Reject(bytes, 0);
    for (size_t length = 0; length < bytes.size(); ++length)
        Reject(Bytes(bytes.begin(), bytes.begin() + length));
    auto invalid = bytes;
    invalid.push_back(0);
    Reject(invalid);
    invalid = bytes;
    invalid[0] = 'X';
    Reject(invalid);
    invalid = bytes;
    Number(invalid, 4, 2);
    Reject(invalid);
    for (const size_t countOffset : {16, 20, 24}) {
        invalid = bytes;
        Number(invalid, countOffset, 0xffffffff);
        Reject(invalid);
    }
    invalid = bytes;
    invalid[28 + 8] = 4;
    Reject(invalid);
    invalid = bytes;
    Number(invalid, 28 + source.stats.size() * 9 + 8 + 32 * 4, 0xffffffff);
    Reject(invalid);
}

void EmptyAndLimits() {
    StatsStore::AppStats empty{};
    Bytes bytes;
    Check(StatsBinary::Encode(App, empty, bytes) && bytes.size() == 28,
          "empty achievement snapshot has a complete header");
    auto output = Snapshot();
    Check(StatsBinary::Decode(App, bytes, output) && output.stats.empty() &&
          output.achievements.empty() && output.schema.empty() && output.crcStats == 0,
          "empty achievement snapshot decodes without invented data");
    empty.schema = {0, 0xff, 0};
    Check(StatsBinary::Encode(App, empty, bytes) && StatsBinary::Decode(App, bytes, output) &&
          output.schema == empty.schema && output.achievements.empty(),
          "schema-only snapshot is valid before any achievement unlock");
    const Bytes sentinel{1, 2, 3};
    bytes = sentinel;
    Check(!StatsBinary::Encode(0, empty, bytes) && bytes == sentinel,
          "invalid app ID does not replace encoded output");
    auto invalid = Snapshot();
    invalid.stats[0].merge = static_cast<StatsStore::StatMerge>(255);
    Check(!StatsBinary::Encode(App, invalid, bytes) && bytes == sentinel,
          "invalid merge rule does not replace encoded output");
    empty.schema.resize(StatsBinary::MaxBytes);
    Check(!StatsBinary::Encode(App, empty, bytes) && bytes == sentinel,
          "encoder includes header and payload in the 64 MiB limit");
    Bytes oversized(StatsBinary::MaxBytes + 1);
    Reject(oversized);
}

} // namespace

int main() {
    RoundTrip();
    EmptyAndLimits();
    std::printf("Stats binary codec passed (%d checks).\n", checks);
    return 0;
}
