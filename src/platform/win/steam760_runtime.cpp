#include "steam760_runtime.h"

#include "cloud_intercept.h"
#include "coop_yield.h"
#include <Windows.h>
#include <bcrypt.h>
#include "http_server.h"
#include "http_util.h"
#include "log.h"
#include "steam760_client.h"
#include "steam760_rpc.h"

#include <atomic>
#include <algorithm>
#include <chrono>
#include <future>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <tuple>

namespace Steam760Runtime {
namespace {

using CloudIntercept::RpcResult;
using Bytes = std::vector<uint8_t>;
using FileKey = std::tuple<uint32_t, uint32_t, std::string>;
using AppKey = std::pair<uint32_t, uint32_t>;

struct PendingUpload {
    std::string localName;
    Bytes sha;
    uint64_t rawSize = 0;
    uint64_t batchId = 0;
    uint64_t timestamp = 0;
    uint32_t platforms = 0xffffffff;
    bool committing = false;
};

struct UploadBatch {
    uint64_t id = 0;
    std::set<std::string> failures;
};

std::mutex stateMutex;
std::map<FileKey, PendingUpload> uploads;
std::map<AppKey, UploadBatch> batches;
std::set<FileKey> downloads;
std::atomic<uint64_t> sequence{0};
std::atomic<uint64_t> generation{0};

Bytes Sha1(const Bytes& bytes) {
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA1_ALGORITHM, nullptr, 0) < 0)
        throw Steam760Native::Error("cloud_hash_failed");
    Bytes result(20);
    const auto status = BCryptHash(algorithm, nullptr, 0,
        bytes.empty() ? nullptr : const_cast<uint8_t*>(bytes.data()),
        static_cast<ULONG>(bytes.size()), result.data(), static_cast<ULONG>(result.size()));
    BCryptCloseAlgorithmProvider(algorithm, 0);
    if (status < 0) throw Steam760Native::Error("cloud_hash_failed");
    return result;
}

PB::Writer CopyFields(const std::vector<PB::Field>& fields) {
    PB::Writer writer;
    for (const auto& field : fields) {
        switch (field.wireType) {
        case PB::Varint: writer.WriteVarint(field.fieldNum, field.varintVal); break;
        case PB::Fixed64: writer.WriteFixed64(field.fieldNum, field.varintVal); break;
        case PB::Fixed32: writer.WriteFixed32(field.fieldNum, static_cast<uint32_t>(field.varintVal)); break;
        case PB::LengthDelimited: writer.WriteBytes(field.fieldNum, field.data, field.dataLen); break;
        }
    }
    return writer;
}

uint64_t Number(const std::vector<PB::Field>& fields, uint32_t number, uint64_t missing = 0) {
    const auto* field = PB::FindField(fields, number);
    if (!field) return missing;
    if (field->wireType != PB::Varint)
        throw Steam760Native::Error("invalid_cloud_number", 8);
    return field->varintVal;
}

Bytes Binary(const std::vector<PB::Field>& fields, uint32_t number) {
    const auto* field = PB::FindField(fields, number);
    if (!field) return {};
    if (field->wireType != PB::LengthDelimited)
        throw Steam760Native::Error("invalid_cloud_bytes", 8);
    return {field->data, field->data + field->dataLen};
}

std::string Filename(const std::vector<PB::Field>& fields, uint32_t number) {
    const auto bytes = Binary(fields, number);
    const std::string filename(bytes.begin(), bytes.end());
    if (filename.empty() || filename.front() == '/' || filename.find('\0') != filename.npos)
        throw Steam760Native::Error("invalid_cloud_filename", 8);
    return filename;
}

std::string NativeName(uint32_t appId, const std::string& name) {
    return "st/" + std::to_string(appId) + "/" + name;
}

std::string Hex(const Bytes& bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string text;
    text.reserve(bytes.size() * 2);
    for (const auto byte : bytes) {
        text.push_back(digits[byte >> 4]);
        text.push_back(digits[byte & 15]);
    }
    return text;
}

void CheckGeneration(uint64_t current) {
    if (generation.load(std::memory_order_acquire) != current)
        throw Steam760Native::Error("steam760_runtime_closed");
}

uint64_t BatchId(const AppKey& key, uint64_t requested = 0) {
    std::lock_guard lock(stateMutex);
    const auto found = batches.find(key);
    const auto active = found == batches.end() ? 0 : found->second.id;
    if (requested && requested != active)
        throw Steam760Native::Error("steam760_batch_mismatch", 8);
    return active;
}

void RecordFileOutcome(const AppKey& key, uint64_t id, const std::string& name, bool succeeded) {
    if (!id) return;
    std::lock_guard lock(stateMutex);
    const auto found = batches.find(key);
    if (found == batches.end() || found->second.id != id) return;
    if (succeeded) found->second.failures.erase(name);
    else found->second.failures.insert(name);
}

void ValidateBatchCompletion(const AppKey& key, const std::vector<PB::Field>& fields) {
    const auto requested = Number(fields, 2);
    std::lock_guard lock(stateMutex);
    const auto found = batches.find(key);
    if (!requested || found == batches.end() || found->second.id != requested)
        throw Steam760Native::Error("steam760_batch_mismatch", 8);
    const bool pending = std::any_of(uploads.begin(), uploads.end(), [&](const auto& entry) {
        return std::get<0>(entry.first) == key.first && std::get<1>(entry.first) == key.second;
    });
    if (Number(fields, 3, 1) == 1 && (!found->second.failures.empty() || pending))
        throw Steam760Native::Error("cloud_batch_incomplete");
}

void FinishBatch(const AppKey& key, uint64_t batchId) {
    std::vector<std::string> cleanup;
    {
        std::lock_guard lock(stateMutex);
        const auto found = batches.find(key);
        if (found != batches.end() && found->second.id == batchId) batches.erase(found);
        for (auto it = uploads.begin(); it != uploads.end();) {
            if (std::get<0>(it->first) == key.first && std::get<1>(it->first) == key.second &&
                it->second.batchId == batchId) {
                cleanup.push_back(it->second.localName);
                it = uploads.erase(it);
            } else ++it;
        }
    }
    for (const auto& localName : cleanup)
        HttpServer::DeleteBlob(key.first, key.second, localName);
}

RpcResult BeginUpload(uint32_t account, uint32_t appId,
                      const std::vector<PB::Field>& fields, uint64_t current) {
    const auto name = Filename(fields, 6);
    const auto sha = Binary(fields, 4);
    const auto wireSize = Number(fields, 2);
    const auto rawSize = Number(fields, 3, wireSize);
    const auto timestamp = Number(fields, 5);
    const auto platforms = Number(fields, 7, 0xffffffff);
    if (sha.size() != 20 || wireSize > 64 * 1024 * 1024 || rawSize > 64 * 1024 * 1024)
        throw Steam760Native::Error("invalid_cloud_upload", 8);
    if (platforms > 0xffffffff) throw Steam760Native::Error("invalid_cloud_upload", 8);
    const auto port = HttpServer::GetPort();
    if (!port) throw Steam760Native::Error("cloud_http_server_unavailable");
    const auto batch = BatchId({account, appId}, Number(fields, 13));
    const FileKey key{account, appId, name};
    const auto localName = "__steam760/upload-" + std::to_string(++sequence);
    {
        std::lock_guard lock(stateMutex);
        CheckGeneration(current);
        if (uploads.contains(key)) throw Steam760Native::Error("cloud_upload_in_progress", 10);
        uploads.emplace(key, PendingUpload{localName, sha, rawSize, batch, timestamp,
                                           static_cast<uint32_t>(platforms)});
    }
    PB::Writer block;
    block.WriteString(1, "127.0.0.1:" + std::to_string(port));
    block.WriteString(2, "/upload/" + std::to_string(account) + "/" + std::to_string(appId) +
                         "/" + HttpUtil::UrlEncode(localName, true) +
                         (wireSize == rawSize ? "" : "?decompress=1"));
    block.WriteVarint(3, 0);
    block.WriteVarint(4, 4);
    block.WriteVarint(6, 0);
    block.WriteVarint(7, wireSize);
    PB::Writer response;
    response.WriteVarint(1, 0);
    response.WriteSubmessage(2, block);
    return response;
}

RpcResult CommitUpload(Steam760Native::Client& client, uint32_t account, uint32_t appId,
                       const std::vector<PB::Field>& fields, uint64_t current) {
    const auto name = Filename(fields, 4);
    const FileKey key{account, appId, name};
    PendingUpload pending;
    {
        std::lock_guard lock(stateMutex);
        const auto found = uploads.find(key);
        if (found == uploads.end()) throw Steam760Native::Error("cloud_upload_not_started", 8);
        if (found->second.committing)
            throw Steam760Native::Error("cloud_upload_in_progress", 10);
        found->second.committing = true;
        pending = found->second;
    }
    struct Cleanup {
        uint32_t account, app;
        std::string name, filename;
        ~Cleanup() {
            HttpServer::DeleteBlob(account, app, name);
            std::lock_guard lock(stateMutex);
            uploads.erase({account, app, filename});
        }
    } cleanup{account, appId, pending.localName, name};
    bool committed = false;
    try {
        if (!Number(fields, 1) || Binary(fields, 3) != pending.sha ||
            !HttpServer::HasBlob(account, appId, pending.localName))
            throw Steam760Native::Error("cloud_upload_transfer_failed");
        const auto bytes = HttpServer::ReadBlob(account, appId, pending.localName);
        if (bytes.size() != pending.rawSize || Sha1(bytes) != pending.sha)
            throw Steam760Native::Error("cloud_upload_verification_failed");
        CheckGeneration(current);
        committed = client.WriteGame(NativeName(appId, name), bytes, pending.timestamp,
                                     pending.platforms, pending.batchId);
    } catch (...) {
        RecordFileOutcome({account, appId}, pending.batchId, name, false);
        throw;
    }
    RecordFileOutcome({account, appId}, pending.batchId, name, committed);
    PB::Writer response;
    response.WriteVarint(1, committed);
    return response;
}

RpcResult Download(Steam760Native::Client& client, uint32_t account, uint32_t appId,
                   const std::vector<PB::Field>& fields, uint64_t current) {
    const auto name = Filename(fields, 2);
    Bytes bytes;
    Steam760Native::File metadata;
    if (!client.Read(NativeName(appId, name), bytes, &metadata))
        throw Steam760Native::Error("cloud_download_failed");
    CheckGeneration(current);
    const auto sha = metadata.sha;
    if (sha.size() != 20) throw Steam760Native::Error("cloud_hash_failed");
    const auto localName = "__steam760/download-" + Hex(sha);
    const auto port = HttpServer::GetPort();
    if (!port || !HttpServer::WriteBlob(account, appId, localName, bytes))
        throw Steam760Native::Error("cloud_download_cache_failed");
    {
        std::lock_guard lock(stateMutex);
        CheckGeneration(current);
        downloads.emplace(account, appId, localName);
    }
    PB::Writer response;
    response.WriteVarint(1, appId);
    response.WriteVarint(2, bytes.size());
    response.WriteVarint(3, bytes.size());
    response.WriteBytes(4, sha.data(), sha.size());
    response.WriteVarint(5, metadata.timestamp);
    response.WriteVarint(6, 0);
    response.WriteString(7, "127.0.0.1:" + std::to_string(port));
    response.WriteString(8, "/download/" + std::to_string(account) + "/" + std::to_string(appId) +
                            "/" + HttpUtil::UrlEncode(localName, true));
    response.WriteVarint(9, 0);
    response.WriteVarint(11, 0);
    return response;
}

RpcResult Run(const std::string& method, uint32_t appId, uint32_t expectedAccount,
              const Bytes& request, uint64_t current) {
    Steam760Native::Client client(CloudIntercept::GetSteamPath());
    const auto account = client.AccountId();
    if (!account || (expectedAccount && expectedAccount != account))
        throw Steam760Native::Error("steam_account_mismatch", 5);
    if (!expectedAccount) {
        CloudIntercept::SetAccountId(account);
        HttpServer::SetAccountId(account);
    }
    CheckGeneration(current);
    const auto fields = PB::Parse(request.data(), request.size());
    if (method == CloudIntercept::RPC_BEGIN_UPLOAD) return BeginUpload(account, appId, fields, current);
    if (method == CloudIntercept::RPC_COMMIT_UPLOAD) return CommitUpload(client, account, appId, fields, current);
    if (method == CloudIntercept::RPC_FILE_DOWNLOAD) return Download(client, account, appId, fields, current);
    if (method == CloudIntercept::RPC_DELETE_FILE) {
        const auto name = Filename(fields, 2);
        const auto batch = BatchId({account, appId}, Number(fields, 4));
        bool removed = false;
        try {
            removed = client.Delete(NativeName(appId, name), batch);
        } catch (...) {
            RecordFileOutcome({account, appId}, batch, name, false);
            throw;
        }
        RecordFileOutcome({account, appId}, batch, name, removed);
        if (!removed) throw Steam760Native::Error("cloud_delete_failed");
        return PB::Writer();
    }

    const auto rewritten = Steam760::RewriteRequest(method, request);
    if (rewritten.status != Steam760::RewriteStatus::Rewritten)
        throw Steam760Native::Error("invalid_cloud_request", 8);
    const AppKey key{account, appId};
    const bool beginBatch = method == CloudIntercept::RPC_BEGIN_BATCH;
    const bool completeBatch = method == CloudIntercept::RPC_COMPLETE_BATCH ||
                               method == "Cloud.CompleteAppUploadBatch#1";
    if (completeBatch) ValidateBatchCompletion(key, fields);
    if (method == CloudIntercept::RPC_EXIT_SYNC || method == CloudIntercept::RPC_CONFLICT ||
        method == CloudIntercept::RPC_TRANSFER_REPORT) {
        if (!client.Notify(method.c_str(), rewritten.body))
            throw Steam760Native::Error("cloud_notification_failed");
        return PB::Writer();
    }
    const char* serverMethod = completeBatch ? CloudIntercept::RPC_COMPLETE_BATCH : method.c_str();
    const auto response = client.Call(serverMethod, rewritten.body);
    CheckGeneration(current);
    if (beginBatch) {
        const auto responseFields = PB::Parse(response.data(), response.size());
        const auto id = Number(responseFields, 1);
        if (!id) throw Steam760Native::Error("invalid_cloud_batch");
        std::lock_guard lock(stateMutex);
        batches[key] = UploadBatch{id, {}};
    } else if (completeBatch) FinishBatch(key, Number(fields, 2));
    Bytes restored;
    if (!Steam760::RewriteResponse(method, appId, response, restored))
        throw Steam760Native::Error("invalid_cloud_response");
    return CopyFields(PB::Parse(restored.data(), restored.size()));
}

} // namespace

int32_t ValidateCompletion(uint32_t appId, uint32_t accountId,
                          const std::vector<PB::Field>& fields) {
    try {
        ValidateBatchCompletion({accountId, appId}, fields);
        return CloudIntercept::kEResultOK;
    } catch (const Steam760Native::Error& error) {
        LOG("[Steam760] Completion notification app=%u rejected: %s", appId, error.what());
        return error.result;
    }
}

void FinishCompletion(uint32_t appId, uint32_t accountId,
                      const std::vector<PB::Field>& fields) {
    FinishBatch({accountId, appId}, Number(fields, 2));
}

std::optional<RpcResult> Handle(const char* method, uint32_t appId, uint32_t accountId,
                              const std::vector<PB::Field>& fields) {
    if (appId == 0 || appId == Steam760::kAppId || !CloudIntercept::IsNamespaceApp(appId))
        return std::nullopt;
    const auto request = CopyFields(fields).Data();
    const auto candidate = Steam760::RewriteRequest(method, request);
    if (candidate.status == Steam760::RewriteStatus::PassThrough) return std::nullopt;
    if (candidate.status == Steam760::RewriteStatus::Invalid)
        return RpcResult(PB::Writer(), 8);
    const auto current = generation.load(std::memory_order_acquire);
    const std::string name(method);
    // A yielding Steam hook must keep its network thread available while HTTP
    // and UnifiedMessages requests run on this operation's own worker.
    auto future = std::make_shared<std::future<RpcResult>>(std::async(std::launch::async,
        [name, appId, accountId, request, current]() {
            try {
                return Run(name, appId, accountId, request, current);
            } catch (const Steam760Native::Error& error) {
                LOG("[Steam760] Active %s app=%u failed: %s", name.c_str(), appId, error.what());
                return RpcResult(PB::Writer(), error.result);
            } catch (const std::exception& error) {
                LOG("[Steam760] Active %s app=%u failed: %s", name.c_str(), appId, error.what());
                return RpcResult(PB::Writer(), CloudIntercept::kEResultFail);
            }
        }));
    CoopYield::PumpUntil([future] {
        return future->wait_for(std::chrono::milliseconds(0)) == std::future_status::ready;
    });
    return future->get();
}

void Shutdown() {
    generation.fetch_add(1, std::memory_order_acq_rel);
    std::lock_guard lock(stateMutex);
    for (const auto& [key, pending] : uploads)
        HttpServer::DeleteBlob(std::get<0>(key), std::get<1>(key), pending.localName);
    for (const auto& key : downloads)
        HttpServer::DeleteBlob(std::get<0>(key), std::get<1>(key), std::get<2>(key));
    uploads.clear();
    downloads.clear();
    batches.clear();
}

} // namespace Steam760Runtime
