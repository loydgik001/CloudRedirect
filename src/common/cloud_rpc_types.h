#pragma once

#include "protobuf.h"

#include <utility>

namespace CloudIntercept {

inline constexpr const char* RPC_GET_CHANGELIST = "Cloud.GetAppFileChangelist#1";
inline constexpr const char* RPC_BEGIN_UPLOAD = "Cloud.ClientBeginFileUpload#1";
inline constexpr const char* RPC_COMMIT_UPLOAD = "Cloud.ClientCommitFileUpload#1";
inline constexpr const char* RPC_FILE_DOWNLOAD = "Cloud.ClientFileDownload#1";
inline constexpr const char* RPC_DELETE_FILE = "Cloud.ClientDeleteFile#1";
inline constexpr const char* RPC_BEGIN_BATCH = "Cloud.BeginAppUploadBatch#1";
inline constexpr const char* RPC_COMPLETE_BATCH = "Cloud.CompleteAppUploadBatchBlocking#1";
inline constexpr const char* RPC_QUOTA_USAGE = "Cloud.ClientGetAppQuotaUsage#1";
inline constexpr const char* RPC_LAUNCH_INTENT = "Cloud.SignalAppLaunchIntent#1";
inline constexpr const char* RPC_SUSPEND_SESSION = "Cloud.SuspendAppSession#1";
inline constexpr const char* RPC_RESUME_SESSION = "Cloud.ResumeAppSession#1";
inline constexpr const char* RPC_EXIT_SYNC = "Cloud.SignalAppExitSyncDone#1";
inline constexpr const char* RPC_CONFLICT = "Cloud.ClientConflictResolution#1";
inline constexpr const char* RPC_SYNC_STATS = "ClientMetrics.ClientCloudAppSyncStats#1";
inline constexpr const char* RPC_TRANSFER_REPORT = "Cloud.ExternalStorageTransferReport#1";

inline constexpr int32_t kEResultOK = 1;
inline constexpr int32_t kEResultFail = 2;
inline constexpr int32_t kEResultDisabled = 108;

struct RpcResult {
    PB::Writer body;
    int32_t eresult = kEResultOK;

    RpcResult() = default;
    RpcResult(PB::Writer b) : body(std::move(b)) {}
    RpcResult(PB::Writer b, int32_t er) : body(std::move(b)), eresult(er) {}
};

} // namespace CloudIntercept
