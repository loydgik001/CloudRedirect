#pragma once
#include "cloud_rpc_types.h"
#include "cloud_rpc_utils.h"
#include "protobuf.h"
#include "batch_merge.h"
#include <vector>

namespace CloudIntercept {

// ExtractAppId, BuildBeginBatchResponseBody, ParseCompleteBatchRequest,
// and CompleteBatchRequestInfo have moved to cloud_rpc_utils.h (namespace CloudRpcUtils).
// Use CloudRpcUtils::ExtractAppId(...) etc.

RpcResult HandleGetChangelist(uint32_t appId, const std::vector<PB::Field>& reqBody);
RpcResult HandleLaunchIntent(uint32_t appId, const std::vector<PB::Field>& reqBody);
RpcResult HandleSuspendSession(uint32_t appId, const std::vector<PB::Field>& reqBody);
RpcResult HandleResumeSession(uint32_t appId, const std::vector<PB::Field>& reqBody);
RpcResult HandleQuotaUsage(uint32_t appId, const std::vector<PB::Field>& reqBody);
RpcResult HandleBeginBatch(uint32_t appId, const std::vector<PB::Field>& reqBody);
RpcResult HandleBeginFileUpload(uint32_t appId, const std::vector<PB::Field>& reqBody);
RpcResult HandleCommitFileUpload(uint32_t appId, const std::vector<PB::Field>& reqBody);
RpcResult HandleCompleteBatch(uint32_t appId, const std::vector<PB::Field>& reqBody);
RpcResult HandleFileDownload(uint32_t appId, const std::vector<PB::Field>& reqBody);
RpcResult HandleDeleteFile(uint32_t appId, const std::vector<PB::Field>& reqBody);

void ShutdownRpcHandlers();

void RecordConflictResolution(uint32_t appId, bool choseLocal);
bool ConsumeConflictLocalChoice(uint32_t appId);

// Flush pending sync icon states to registry.vdf (Linux, called from OnUnload).
void FlushPendingSyncStates();

} // namespace CloudIntercept
