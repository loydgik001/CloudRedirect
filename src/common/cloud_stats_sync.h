#pragma once

#include "stats_store.h"

namespace CloudStatsSync {

// Shared transport selection; providers retain ownership of physical paths.
bool Pull(uint32_t accountId, const std::vector<uint32_t>& appIds,
          StatsStore::CloudStats& output);
bool Push(uint32_t accountId, const StatsStore::CloudStats& snapshot,
          const std::unordered_set<uint32_t>& resetApps = {});
void Install(bool includeLegacy = true);

} // namespace CloudStatsSync
