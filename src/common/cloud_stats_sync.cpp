#include "cloud_stats_sync.h"

#include "cloud_storage.h"
#include "json.h"
#include "log.h"
#include "metadata_sync.h"
#include "stats_binary.h"

#include <string>

namespace CloudStatsSync {
namespace {
using Stats = StatsStore::AppStats;
using Snapshot = StatsStore::CloudStats;
using Fetch = CloudStorage::MetadataFetch;

bool BinaryMode() {
    return MetadataSync::achievementSyncMode.load(std::memory_order_relaxed) ==
        MetadataSync::AchievementSyncMode::Binary;
}

bool ReadAccount(uint32_t account, Json::Value& root) {
    std::vector<uint8_t> bytes;
    const auto status = CloudStorage::FetchCloudMetadataStatus(account, 0, "stats.json", bytes, true);
    if (status == Fetch::Error) return false;
    if (status == Fetch::Missing) {
        root = Json::Object();
        return true;
    }
    root = Json::Parse(std::string(bytes.begin(), bytes.end()));
    if (root.type != Json::Type::Object) root = Json::Object();
    return true;
}

void SelectFeatures(Stats& stats, bool achievements, bool playtime) {
    if (!achievements) {
        stats.crcStats = 0;
        stats.stats.clear();
        stats.achievements.clear();
        stats.schema.clear();
    }
    if (!playtime) stats.playtime = {};
}
} // namespace

bool RemoteBinary(const Json::Value& entry, bool& binary) {
    binary = false;
    if (!entry.has("achievement_sync_mode")) return true;
    const auto& mode = entry["achievement_sync_mode"];
    if (mode.type != Json::Type::String || (mode.str() != "json" && mode.str() != "binary"))
        return false;
    binary = mode.str() == "binary";
    return true;
}

bool ReadEntry(uint32_t account, uint32_t app, const Json::Value& entry,
               bool achievements, bool playtime, Stats& stats) {
    bool binary = false;
    if (!RemoteBinary(entry, binary) ||
        !StatsStore::ParseAppStatsJson(Json::Stringify(entry), stats)) return false;
    if (binary && achievements) {
        std::vector<uint8_t> bytes;
        const auto status = CloudStorage::FetchCloudMetadataStatus(account, app, "stats.bin", bytes, true);
        Stats decoded{};
        if (status != Fetch::Ok || !StatsBinary::Decode(app, bytes, decoded)) return false;
        decoded.playtime = std::move(stats.playtime);
        stats = std::move(decoded);
    }
    SelectFeatures(stats, achievements, playtime);
    return true;
}

bool Pull(uint32_t account, const std::vector<uint32_t>& appIds, Snapshot& output) {
    CloudStorage::InflightSyncScope scope;
    if (!scope.entered || !account) return false;
    const bool achievements = MetadataSync::syncAchievements.load(std::memory_order_relaxed);
    const bool playtime = MetadataSync::syncPlaytime.load(std::memory_order_relaxed);
    Json::Value root;
    if (!ReadAccount(account, root)) return false;
    Snapshot fetched;
    for (const auto app : appIds) {
        const auto key = std::to_string(app);
        if (!root.has(key)) continue;
        Stats stats{};
        if (!ReadEntry(account, app, root.objVal.at(key), achievements, playtime, stats)) {
            LOG("[Stats] Invalid cloud progress app=%u; preserving existing state", app);
            return false;
        }
        fetched.emplace(app, std::move(stats));
    }
    output = std::move(fetched);
    return true;
}

bool Push(uint32_t account, const Snapshot& snapshot, const std::unordered_set<uint32_t>& resets) {
    CloudStorage::InflightSyncScope scope;
    if (!scope.entered || !account) return false;
    if (snapshot.empty()) return true;
    const bool achievements = MetadataSync::syncAchievements.load(std::memory_order_relaxed);
    const bool playtime = MetadataSync::syncPlaytime.load(std::memory_order_relaxed);
    if (!achievements && !playtime) return true;
    const bool binary = BinaryMode();
    Json::Value root;
    if (!ReadAccount(account, root)) return false;
    Snapshot remote;
    for (const auto& [app, local] : snapshot) {
        const auto key = std::to_string(app);
        if (root.has(key) && !ReadEntry(account, app, root.objVal.at(key),
                                       achievements, playtime, remote[app])) {
            LOG("[Stats] Invalid cloud merge base app=%u; preserving remote data", app);
            return false;
        }
    }
    bool accountChanged = false;
    bool succeeded = true;
    for (const auto& [app, local] : snapshot) {
        const auto key = std::to_string(app);
        Json::Value current = root.has(key) ? root.objVal.at(key) : Json::Object();
        Stats merged = remote[app];
        Stats incoming = local;
        SelectFeatures(incoming, achievements, playtime);
        if (achievements && resets.count(app)) {
            merged.stats.clear();
            merged.achievements.clear();
        }
        StatsStore::MergeAppStats(merged, incoming);
        const auto serialized = Json::Parse(StatsStore::BuildAppStatsJson(merged));
        if (achievements) {
            if (binary) {
                std::vector<uint8_t> encoded;
                if (!StatsBinary::Encode(app, merged, encoded)) {
                    LOG("[Stats] Cannot encode binary cloud data app=%u", app);
                    succeeded = false;
                    continue;
                }
                if (!CloudStorage::UploadCloudMetadataBytes(account, app, "stats.bin", encoded)) {
                    succeeded = false;
                    continue;
                }
                current.objVal.erase("crc_stats");
                current.objVal.erase("stats");
                current.objVal.erase("achievements");
            } else {
                for (const auto* field : {"crc_stats", "stats", "achievements"})
                    current.objVal[field] = serialized[field];
            }
            current.objVal["achievement_sync_mode"] = Json::String(binary ? "binary" : "json");
        }
        if (playtime) current.objVal["playtime"] = serialized["playtime"];
        if (!root.has(key) || !Json::DeepEqual(root.objVal.at(key), current)) {
            root.objVal[key] = std::move(current);
            accountChanged = true;
        }
    }
    if (accountChanged && !CloudStorage::UploadCloudMetadataText(account, 0, "stats.json", Json::Stringify(root)))
        return false;
    return succeeded;
}

void Install(bool includeLegacy) {
    if (!includeLegacy) {
        StatsStore::SetCloudProvider(Pull, Push);
        return;
    }
    StatsStore::SetCloudProvider(
        Pull, Push,
        [](uint32_t app) -> std::string {
            CloudStorage::InflightSyncScope scope;
            const auto account = StatsStore::GetDiskAccountId();
            if (!scope.entered || !account) return {};
            std::vector<uint8_t> bytes;
            if (!CloudStorage::DownloadCloudMetadataWithLegacyFallback(
                    account, app, "stats.json", nullptr, bytes)) return {};
            return {bytes.begin(), bytes.end()};
        },
        [](uint32_t app, bool* definitiveMissing) -> std::string {
            if (definitiveMissing) *definitiveMissing = false;
            CloudStorage::InflightSyncScope scope;
            const auto account = StatsStore::GetDiskAccountId();
            if (!scope.entered || !account) return {};
            std::vector<uint8_t> bytes;
            const auto fetched =
                CloudStorage::DownloadLegacyPlaytimeBlob(account, app, bytes);
            if (definitiveMissing)
                *definitiveMissing = fetched == Fetch::Missing;
            if (fetched != Fetch::Ok || bytes.empty()) return {};
            return {bytes.begin(), bytes.end()};
        });
}

} // namespace CloudStatsSync
