#include "cloud_stats_sync.h"
#include "cloud_storage.h"
#include "metadata_sync.h"
#include "stats_binary.h"
#include "json.h"

#include <chrono>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <set>
#include <stdexcept>
#include <tuple>

namespace {
using Bytes = std::vector<uint8_t>;
using Key = std::tuple<uint32_t, uint32_t, std::string>;
std::map<Key, Bytes> remote;
std::set<Key> missingCache;
std::vector<Key> writes;
int reads = 0, forced = 0, legacyReads = 0, checks = 0;
bool failBinary = false, failAccount = false;
constexpr uint32_t Account = 123, App = 440;

void Check(bool value, const char* message) {
    ++checks;
    if (!value) throw std::runtime_error(message);
}

StatsStore::AppStats Sample(uint32_t bit, uint32_t minutes, const char* device) {
    StatsStore::AppStats stats{};
    stats.stats.push_back({9, 1u << bit, StatsStore::StatMerge::BitwiseOr});
    StatsStore::AchievementBlock achievement{};
    achievement.statId = 9;
    achievement.bits = 1u << bit;
    achievement.unlockTimes[bit] = 1700000000 + bit;
    achievement.names[bit] = bit ? "second" : "first";
    stats.achievements.push_back(achievement);
    stats.schema = {0, 's', 'c', 'h', 'e', 'm', 'a', 0, 8};
    stats.playtime.perDevice[device].windows = minutes;
    stats.playtime.minutesForever = stats.playtime.playtimeWindows = minutes;
    return stats;
}

void PutBinary(uint32_t app, const StatsStore::AppStats& stats) {
    Bytes bytes;
    Check(StatsBinary::Encode(app, stats, bytes), "fixture binary encodes");
    remote[{Account, App, "stats.bin"}] = std::move(bytes);
}

StatsStore::AppStats GetBinary() {
    StatsStore::AppStats stats{};
    Check(StatsBinary::Decode(App, remote.at({Account, App, "stats.bin"}), stats),
          "uploaded binary decodes");
    return stats;
}

void PutAccount(const StatsStore::AppStats& stats, const char* mode = nullptr) {
    Json::Value account = Json::Object();
    account.objVal[std::to_string(App)] = Json::Parse(StatsStore::BuildAppStatsJson(stats));
    if (mode) account.objVal[std::to_string(App)].objVal["achievement_sync_mode"] = Json::String(mode);
    const auto text = Json::Stringify(account);
    remote[{Account, 0, "stats.json"}] = {text.begin(), text.end()};
}

Json::Value AccountJson() {
    const auto& bytes = remote.at({Account, 0, "stats.json"});
    return Json::Parse({bytes.begin(), bytes.end()});
}

void Configure(const char* mode, bool achievements, bool playtime) {
    Json::Value config = Json::Object();
    if (mode) config.objVal["achievement_sync_mode"] = Json::String(mode);
    Check(MetadataSync::ConfigureAchievementSyncMode(config), "valid mode accepted");
    MetadataSync::syncAchievements = achievements;
    MetadataSync::syncPlaytime = playtime;
}

void ColdDevice(const std::filesystem::path& path, const std::string& steam = "") {
    Check(StatsStore::WaitForCloudPushesForTesting(3000), "previous device publications completed");
    StatsStore::ResetForTesting();
    StatsStore::SetAccountIdProvider([] { return Account; });
    StatsStore::SetNamespacePredicate([](uint32_t app) { return app == App; });
    StatsStore::SetSchemaMissingCallback(nullptr);
    CloudStatsSync::Install();
    StatsStore::Init(path.string(), steam);
    StatsStore::ResetForAccountSwitch(Account);
}
}

namespace Log { void Write(const char*, ...) {} }
namespace CloudStorage {
InflightSyncScope::InflightSyncScope() { entered = true; }
InflightSyncScope::~InflightSyncScope() = default;
MetadataFetch FetchCloudMetadataStatus(uint32_t account, uint32_t app, const char* name,
                                      Bytes& bytes, bool forceRefresh) {
    ++reads;
    if (forceRefresh) ++forced;
    const Key key{account, app, name};
    if (!forceRefresh && missingCache.contains(key)) return MetadataFetch::Missing;
    const auto found = remote.find(key);
    if (found == remote.end()) {
        missingCache.insert(key);
        return MetadataFetch::Missing;
    }
    bytes = found->second;
    missingCache.erase(key);
    return MetadataFetch::Ok;
}
bool UploadCloudMetadataBytes(uint32_t account, uint32_t app, const char* name, const Bytes& bytes) {
    if (failBinary) return false;
    writes.emplace_back(account, app, name);
    remote[{account, app, name}] = bytes;
    return true;
}
bool UploadCloudMetadataText(uint32_t account, uint32_t app, const char* name,
                            const std::string& text) {
    if (failAccount) return false;
    writes.emplace_back(account, app, name);
    remote[{account, app, name}] = {text.begin(), text.end()};
    return true;
}
bool DownloadCloudMetadataWithLegacyFallback(uint32_t, uint32_t, const char*, const char*,
                                            Bytes&, bool*) { ++legacyReads; return false; }
MetadataFetch DownloadLegacyPlaytimeBlob(uint32_t, uint32_t, Bytes&) {
    ++legacyReads;
    return MetadataFetch::Missing;
}
}

int main() {
    const auto unique = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const auto root = std::filesystem::temp_directory_path() / ("cloud-stats-sync-" + unique);
    try {
        Configure(nullptr, true, true);
        Check(MetadataSync::achievementSyncMode.load() == MetadataSync::AchievementSyncMode::Json,
              "absent setting defaults to JSON");
        for (const auto& value : {Json::String("unknown"), Json::Number(1), Json::Value{}}) {
            Json::Value config = Json::Object();
            config.objVal["achievement_sync_mode"] = value;
            Check(!MetadataSync::ConfigureAchievementSyncMode(config) &&
                  MetadataSync::achievementSyncMode.load() == MetadataSync::AchievementSyncMode::Json &&
                  !MetadataSync::syncAchievements.load() && MetadataSync::syncPlaytime.load(),
                  "invalid mode is rejected at configuration boundary");
        }
        const auto first = Sample(0, 20, "device-a");
        const auto second = Sample(1, 30, "device-b");
        Configure("binary", true, true);
        for (const auto* damaged : {"{invalid", "[]", "null"}) {
            const std::string bytes(damaged);
            remote[{Account, 0, "stats.json"}] = {bytes.begin(), bytes.end()};
            StatsStore::CloudStats fetched{{999, first}};
            writes.clear();
            Check(CloudStatsSync::Pull(Account, {App}, fetched) && fetched.empty(),
                  "damaged account index is read as an empty object");
            Check(CloudStatsSync::Push(Account, {{App, second}}),
                  "damaged account index does not prevent the current upload");
            const auto rebuilt = AccountJson();
            Check(rebuilt.size() == 1 && rebuilt[std::to_string(App)]["achievement_sync_mode"].str() == "binary",
                  "current upload rebuilds only its game's index entry");
            Check(writes.size() == 2 && std::get<2>(writes[0]) == "stats.bin" &&
                  std::get<2>(writes[1]) == "stats.json",
                  "index reconstruction follows confirmed binary upload");
        }
        Configure("json", true, true);
        PutAccount(first, "binary");
        PutBinary(App, first);
        ColdDevice(root / "fresh-device");
        StatsStore::SeedApps({App});
        auto loaded = StatsStore::Snapshot(App);
        Check(loaded.schema == first.schema && loaded.achievements.at(0).bits == 1 &&
              loaded.playtime.minutesForever == 20, "JSON upload selection still restores remote binary on a fresh device");
        ColdDevice(root / "fresh-device");
        loaded = StatsStore::Snapshot(App);
        Check(loaded.schema == first.schema, "downloaded schema persists across local restart");

        Configure("binary", true, true);
        PutAccount(first); // Existing unmarked entries are JSON.
        writes.clear();
        Check(CloudStatsSync::Push(Account, {{App, second}}), "binary upload succeeds");
        auto merged = GetBinary();
        Check(merged.achievements.at(0).bits == 3 && merged.stats.at(0).value == 3,
              "format switch merges progress from the remote entry's selected format");
        auto entry = AccountJson()[std::to_string(App)];
        Check(entry["achievement_sync_mode"].str() == "binary" && !entry.has("stats") &&
              !entry.has("achievements") && !entry.has("crc_stats"),
              "binary upload marks the game and removes only its JSON achievement payload");
        Check(merged.playtime.minutesForever == 0 && entry["playtime"]["minutes_forever"].integer() == 50,
              "binary excludes playtime while account JSON preserves per-device merge");
        Check(writes.size() == 2 && std::get<2>(writes[0]) == "stats.bin" &&
              std::get<2>(writes[1]) == "stats.json", "binary is confirmed before account marker is written");

        Configure("json", true, false);
        const auto playtimeBefore = AccountJson()[std::to_string(App)]["playtime"];
        Check(CloudStatsSync::Push(Account, {{App, first}}), "JSON upload succeeds over a binary remote entry");
        entry = AccountJson()[std::to_string(App)];
        Check(entry["achievement_sync_mode"].str() == "json" &&
              entry["achievements"][size_t(0)]["bits"].integer() == 3 &&
              Json::DeepEqual(entry["playtime"], playtimeBefore),
              "JSON conversion preserves union progress and unchanged playtime when disabled");
        const auto binaryBefore = remote.at({Account, App, "stats.bin"});
        Configure("binary", false, true);
        Check(CloudStatsSync::Push(Account, {{App, second}}) &&
              remote.at({Account, App, "stats.bin"}) == binaryBefore &&
              AccountJson()[std::to_string(App)]["achievement_sync_mode"].str() == "json",
              "playtime-only push preserves the game's existing achievement format");

        Configure("binary", true, false);
        remote.erase({Account, 0, "stats.json"});
        StatsStore::CloudStats fetched;
        Check(CloudStatsSync::Pull(Account, {App}, fetched) && fetched.empty(), "missing account metadata is an empty snapshot");
        PutAccount(second, "binary");
        PutBinary(App, second);
        StatsStore::RefreshFromCloud({App});
        Check(StatsStore::Snapshot(App).achievements.at(0).bits == 3,
              "achievement-only refresh discovers account metadata created after cached missing");
        Check(reads == forced, "all cloud reads refresh previously missing metadata");

        for (const bool wrongApp : {false, true}) {
            if (wrongApp) PutBinary(App + 1, second);
            else remote[{Account, App, "stats.bin"}] = {1, 2, 3};
            const auto corrupted = remote.at({Account, App, "stats.bin"});
            const auto indexBefore = remote.at({Account, 0, "stats.json"});
            writes.clear();
            fetched = {{999, first}};
            Check(!CloudStatsSync::Pull(Account, {App}, fetched) && fetched.contains(999),
                  "invalid or wrong-game binary cannot replace the caller's snapshot");
            StatsStore::RefreshFromCloud({App});
            Check(StatsStore::Snapshot(App).achievements.at(0).bits == 3,
                  "invalid binary leaves local progress intact");
            Check(!CloudStatsSync::Push(Account, {{App, second}}) && writes.empty() &&
                  remote.at({Account, App, "stats.bin"}) == corrupted &&
                  remote.at({Account, 0, "stats.json"}) == indexBefore,
                  "invalid remote binary cannot be overwritten or change the format marker");
        }
        PutAccount(first);
        PutBinary(App, first);
        const auto originalIndex = remote.at({Account, 0, "stats.json"});
        failBinary = true;
        Check(!CloudStatsSync::Push(Account, {{App, second}}) &&
              remote.at({Account, 0, "stats.json"}) == originalIndex,
              "failed binary upload leaves account format unchanged");
        failBinary = false;
        failAccount = true;
        Check(!CloudStatsSync::Push(Account, {{App, second}}) &&
              remote.at({Account, 0, "stats.json"}) == originalIndex,
              "failed marker upload reports failure without changing advertised format");
        failAccount = false;
        Check(CloudStatsSync::Push(Account, {{App, second}}), "failed marker operation can be retried");
        StatsStore::AppStats reset{};
        reset.schema = first.schema;
        Check(CloudStatsSync::Push(Account, {{App, reset}}, {App}) && GetBinary().achievements.empty(),
              "explicit reset replaces binary achievements");

        Configure("json", true, true);
        StatsStore::AppStats schemaOnly{};
        schemaOnly.schema = first.schema;
        PutAccount(first, "binary");
        PutBinary(App, schemaOnly);
        const auto fakeSteam = root / "steam-fixture";
        ColdDevice(root / "schema-only", fakeSteam.string());
        StatsStore::SeedApps({App});
        std::ifstream schemaFile(fakeSteam / "appcache/stats/UserGameStatsSchema_440.bin", std::ios::binary);
        const Bytes restoredSchema{std::istreambuf_iterator<char>(schemaFile), {}};
        Check(restoredSchema == schemaOnly.schema, "schema-only binary reaches the native schema cache");
        schemaFile.close();

        // Seeding and selecting another upload mode must not rewrite remote entries.
        PutAccount(first);
        auto account = AccountJson();
        account.objVal[std::to_string(App)].objVal["custom"] = Json::String("keep");
        account.objVal["441"] = Json::Object();
        account.objVal["441"].objVal["achievement_sync_mode"] = Json::String("binary");
        Bytes otherBytes;
        Check(StatsBinary::Encode(441, second, otherBytes), "second game's binary encodes");
        remote[{Account, 441, "stats.bin"}] = otherBytes;
        const auto accountText = Json::Stringify(account);
        remote[{Account, 0, "stats.json"}] = {accountText.begin(), accountText.end()};
        Configure("binary", true, false);
        ColdDevice(root / "dirty-only");
        StatsStore::SetNamespacePredicate([](uint32_t app) { return app == App || app == 441; });
        writes.clear();
        StatsStore::SeedApps({App, 441});
        Check(StatsStore::WaitForCloudPushesForTesting(3000), "seeding publications finished");
        Check(writes.empty(), "seeding with another upload mode does not convert cached games");
        Check(StatsStore::Snapshot(App).achievements.at(0).bits == 1 &&
              StatsStore::Snapshot(441).achievements.at(0).bits == 2 &&
              StatsStore::Snapshot(441).schema == second.schema,
              "mixed JSON and binary games restore independently of local upload selection");
        std::promise<StatsStore::CloudStats> pending;
        auto publication = pending.get_future();
        StatsStore::SetCloudProvider(CloudStatsSync::Pull,
            [&](uint32_t accountId, const StatsStore::CloudStats& all,
                const std::unordered_set<uint32_t>&) {
                Check(accountId == Account, "dirty publication carries its snapshot account");
                pending.set_value(all);
                return true;
            });
        StatsStore::SetAchievement(App, 9, 2, 1700000002);
        StatsStore::FlushAll();
        Check(publication.wait_for(std::chrono::seconds(3)) == std::future_status::ready,
              "local achievement change publishes");
        const auto changed = publication.get();
        Check(StatsStore::WaitForCloudPushesForTesting(3000), "dirty publication finished");
        Check(changed.size() == 1 && changed.contains(App), "cloud snapshot contains only locally dirty games");
        Check(CloudStatsSync::Push(Account, changed), "dirty game uploads in selected binary format");
        entry = AccountJson();
        Check(entry[std::to_string(App)]["achievement_sync_mode"].str() == "binary" &&
              entry[std::to_string(App)]["custom"].str() == "keep" &&
              Json::DeepEqual(entry[std::to_string(App)]["playtime"], account[std::to_string(App)]["playtime"]) &&
              Json::DeepEqual(entry["441"], account["441"]),
              "upload changes only the dirty game's format");

        // A failed index write must keep both the dirty app and its reset intent.
        PutAccount(second, "json");
        CloudStatsSync::Install();
        StatsStore::ResetStats(App);
        failAccount = true;
        StatsStore::FlushAll();
        Check(StatsStore::WaitForCloudPushesForTesting(3000), "failed publication completed");
        failAccount = false;
        PutBinary(App, second); // Another device's old progress is present at retry.
        StatsStore::FlushAll();
        Check(StatsStore::WaitForCloudPushesForTesting(3000), "retained dirty publication retries");
        Check(GetBinary().achievements.empty(), "failed marker write retains reset intent through retry");

        std::promise<void> firstStarted, releaseFirst;
        auto started = firstStarted.get_future();
        auto release = releaseFirst.get_future();
        std::atomic<int> pushes{0};
        StatsStore::SetCloudProvider(CloudStatsSync::Pull,
            [&](uint32_t, const StatsStore::CloudStats&, const std::unordered_set<uint32_t>&) {
                if (++pushes == 1) {
                    firstStarted.set_value();
                    release.wait();
                    return false;
                }
                return true;
            });
        StatsStore::SetStat(App, 20, 1);
        StatsStore::FlushAll();
        Check(started.wait_for(std::chrono::seconds(3)) == std::future_status::ready,
              "first publication reaches its controlled failure point");
        StatsStore::SetStat(App, 20, 2);
        StatsStore::FlushAll();
        releaseFirst.set_value();
        Check(StatsStore::WaitForCloudPushesForTesting(3000), "overlapping local updates finish publishing");
        StatsStore::FlushAll();
        Check(StatsStore::WaitForCloudPushesForTesting(3000) && pushes == 2,
              "failed older snapshot cannot requeue stale data after a newer successful publication");

        std::printf("Cloud stats sync passed (%d checks).\n", checks);
        std::filesystem::remove_all(root);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAILED: %s\n", error.what());
        std::filesystem::remove_all(root);
        return 1;
    }
}
