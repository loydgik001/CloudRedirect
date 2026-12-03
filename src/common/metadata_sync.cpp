#include "metadata_sync.h"
#include "json.h"
#include "log.h"

namespace MetadataSync {

std::atomic<bool> steamToolsPresent{false};
std::atomic<bool> syncLuas{false};
// Default OFF: WIP opt-in features; the user enables them.
std::atomic<bool> syncAchievements{false};
std::atomic<bool> syncPlaytime{false};
std::atomic<AchievementSyncMode> achievementSyncMode{AchievementSyncMode::Json};

bool ConfigureAchievementSyncMode(const Json::Value& config) {
    achievementSyncMode.store(AchievementSyncMode::Json, std::memory_order_relaxed);
    if (!config.has("achievement_sync_mode")) return true;
    const auto& mode = config["achievement_sync_mode"];
    if (mode.type == Json::Type::String && mode.str() == "json") return true;
    if (mode.type == Json::Type::String && mode.str() == "binary") {
        achievementSyncMode.store(AchievementSyncMode::Binary, std::memory_order_relaxed);
        return true;
    }
    syncAchievements.store(false, std::memory_order_relaxed);
    LOG("[Stats] Invalid achievement_sync_mode; expected json or binary, disabling achievement synchronization");
    return false;
}
// Retired: schema fetching conflicted with non-SteamTools unlock clients. Kept as a
// no-op flag so config parsing and gate checks compile; SchemaFetchEnabled() is always false.
std::atomic<bool> schemaFetch{false};

}
