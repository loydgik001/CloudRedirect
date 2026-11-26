#pragma once

#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

// Steam Cloud RPC wire adaptation. This layer does not send requests, manufacture
// successes, or alter the quota returned by Steam. The native caller retains the
// original request/response objects and its normal job/coroutine association.
namespace Steam760 {

inline constexpr uint32_t kAppId = 760;

enum class RewriteStatus { PassThrough, Rewritten, Invalid };

struct RequestRewrite {
    RewriteStatus status = RewriteStatus::PassThrough;
    uint32_t originalAppId = 0;
    std::vector<uint8_t> body;
};

// Namespace files as st/<originalAppId>/<originalName>. Unknown methods and an
// already-760 request pass through. Malformed messages are rejected as a whole.
// EnumerateUserFiles is rejected: its server pagination cannot be scoped by a
// filename prefix. Normal client synchronization uses GetAppFileChangelist.
RequestRewrite RewriteRequest(std::string_view method, std::span<const uint8_t> body);

// Call only for a successful original Steam RPC. Unknown metadata, change
// numbers, tombstones, URLs, upload instructions, and server quotas are retained.
// A file detail belonging to another namespace is rejected, not returned empty.
bool RewriteResponse(std::string_view method, uint32_t originalAppId,
                     std::span<const uint8_t> body, std::vector<uint8_t>& out);

// Replace an existing CMsgProtoBufHeader.routing_appid (field 3). Leave an absent
// routing field absent; preserve user, session, job, method, and result fields.
bool RewriteRoutingHeader(std::span<const uint8_t> header, uint32_t appId,
                          std::vector<uint8_t>& out);

} // namespace Steam760
