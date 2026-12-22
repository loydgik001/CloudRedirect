#pragma once

#include "cloud_rpc_backend.h"

#include <atomic>
#include <optional>

// Game-facing RPC adapter. Transfers execute in CloudRedirect and use the
// signed-in Steam client's raw UnifiedMessages transport.
namespace Steam760Runtime {

void Configure(CloudRpc::Context context);

std::optional<CloudIntercept::RpcResult> Handle(
    const char* method, uint32_t appId, uint32_t accountId,
    const std::vector<PB::Field>& fields);

// Notification hooks cannot wait for Steam IPC. Validate their local batch
// first, then release its state only after the original send accepts it.
int32_t ValidateCompletion(uint32_t appId, uint32_t accountId,
                          const std::vector<PB::Field>& fields);
void FinishCompletion(uint32_t appId, uint32_t accountId,
                      const std::vector<PB::Field>& fields);

void Shutdown();

// A game exit batch can occupy the same account's AppID 760 upload slots.
// Account metadata such as stats receives EResult TooManyPending until the batch
// clears, so expose its state for provider-level retries.
inline std::atomic<int>& ActiveGameBatchCount() {
    static std::atomic<int> count{0};
    return count;
}
inline bool HasActiveGameBatch() {
    return ActiveGameBatchCount().load(std::memory_order_acquire) > 0;
}

} // namespace Steam760Runtime
