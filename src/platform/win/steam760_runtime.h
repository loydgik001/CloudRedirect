#pragma once

#include "rpc_handlers.h"

#include <optional>

// Game-facing RPC adapter. Transfers execute in CloudRedirect and use the
// signed-in Steam client's raw UnifiedMessages transport.
namespace Steam760Runtime {

std::optional<CloudIntercept::RpcResult> Handle(
    const char* method, uint32_t appId, uint32_t accountId,
    const std::vector<PB::Field>& fields);

void Shutdown();

} // namespace Steam760Runtime
