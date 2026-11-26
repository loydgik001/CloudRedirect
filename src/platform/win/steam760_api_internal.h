#pragma once

#include <cstdint>
#include <filesystem>

namespace Steam760Jobs {

// The process adapter accepts its executable explicitly. Production resolves
// the host supplies its bundled helper path; offline tests use a fixture.
int32_t Start(const std::filesystem::path& helper, const char* steamPath,
              const char* requestJson, uint32_t requestLen,
              uint64_t* operationId, uint32_t timeoutMs = 120000);
void Shutdown();

} // namespace Steam760Jobs
