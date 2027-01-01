#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <bcrypt.h>
#include <winhttp.h>

#include "steam760_runtime.h"
#include "cloud_storage.h"
#include "http_server.h"
#include "steam760_client.h"
#include "steam760_notifications.h"

#include <cstdio>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;
namespace {
std::string steamPath;
std::atomic<uint32_t> account{123};
std::atomic<int> checks{0};
constexpr uint64_t SaveTimestamp = 1698765432;

bool IsManagedApp(uint32_t appId) { return appId == 12; }

void Check(bool value, const char* description) {
    ++checks;
    if (!value) throw std::runtime_error(description);
}

std::string Utf8(const std::wstring& wide) {
    const int count = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                                         nullptr, 0, nullptr, nullptr);
    std::string result(count, '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                        result.data(), count, nullptr, nullptr);
    return result;
}

std::wstring Wide(const std::string& utf8) {
    const int count = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    std::wstring result(count, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), result.data(), count);
    return result;
}

fs::path Environment(const wchar_t* name) {
    const DWORD length = GetEnvironmentVariableW(name, nullptr, 0);
    std::wstring value(length, L'\0');
    if (length) value.resize(GetEnvironmentVariableW(name, value.data(), length));
    return value;
}

std::vector<uint8_t> Sha1(const std::vector<uint8_t>& bytes) {
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    Check(BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA1_ALGORITHM, nullptr, 0) >= 0, "SHA-1 opens");
    std::vector<uint8_t> result(20);
    const auto status = BCryptHash(algorithm, nullptr, 0,
        bytes.empty() ? nullptr : const_cast<uint8_t*>(bytes.data()),
        static_cast<ULONG>(bytes.size()), result.data(), static_cast<ULONG>(result.size()));
    BCryptCloseAlgorithmProvider(algorithm, 0);
    Check(status >= 0, "SHA-1 hashes");
    return result;
}

void Control(const char* name, const std::string& text) {
    const auto path = Environment(L"FL_CLOUD760_CONTROL_ROOT") / name;
    if (text.empty()) fs::remove(path);
    else std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
}

std::vector<uint8_t> Read(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}

size_t Occurrences(const std::string& text, const std::string& needle) {
    size_t count = 0, offset = 0;
    while ((offset = text.find(needle, offset)) != std::string::npos) {
        ++count;
        offset += needle.size();
    }
    return count;
}
size_t Occurrences(const std::vector<uint8_t>& bytes, const std::string& needle) {
    return Occurrences(std::string(bytes.begin(), bytes.end()), needle);
}

std::optional<CloudIntercept::RpcResult> Dispatch(const char* method, const PB::Writer& request) {
    const auto& bytes = request.Data();
    return Steam760Runtime::Handle(method, 12, 123, PB::Parse(bytes.data(), bytes.size()));
}

CloudIntercept::RpcResult Call(const char* method, const PB::Writer& request) {
    auto result = Dispatch(method, request);
    const auto description = std::string("game RPC is actively handled: ") + method;
    Check(result.has_value(), description.c_str());
    return std::move(*result);
}

uint64_t Number(const PB::Writer& body, uint32_t number) {
    const auto& bytes = body.Data();
    const auto fields = PB::Parse(bytes.data(), bytes.size());
    const auto* field = PB::FindField(fields, number);
    return field ? field->varintVal : 0;
}

std::vector<uint8_t> Http(const wchar_t* method, const std::string& host,
                          const std::string& path, const std::vector<uint8_t>& body = {},
                          const wchar_t* headers = WINHTTP_NO_ADDITIONAL_HEADERS) {
    const auto separator = host.find(':');
    const auto hostname = Wide(host.substr(0, separator));
    const auto port = static_cast<INTERNET_PORT>(std::stoi(host.substr(separator + 1)));
    const auto target = Wide(path);
    const auto session = WinHttpOpen(L"CloudRedirect-runtime-test", WINHTTP_ACCESS_TYPE_NO_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    const auto connection = WinHttpConnect(session, hostname.c_str(), port, 0);
    const auto request = WinHttpOpenRequest(connection, method, target.c_str(), nullptr,
                                          WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
    Check(session && connection && request, "game opens local HTTP transfer");
    WinHttpSetTimeouts(request, 3000, 3000, 5000, 5000);
    Check(WinHttpSendRequest(request, headers, headers ? static_cast<DWORD>(-1) : 0,
        body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<uint8_t*>(body.data()),
        static_cast<DWORD>(body.size()), static_cast<DWORD>(body.size()), 0) &&
        WinHttpReceiveResponse(request, nullptr), "game completes local HTTP transfer");
    DWORD status = 0, size = sizeof(status);
    WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX);
    Check(status == 200, "local HTTP returns success");
    std::vector<uint8_t> bytes;
    for (;;) {
        uint8_t buffer[4096];
        DWORD read = 0;
        Check(WinHttpReadData(request, buffer, sizeof(buffer), &read), "local HTTP reads body");
        if (!read) break;
        bytes.insert(bytes.end(), buffer, buffer + read);
    }
    WinHttpCloseHandle(request);
    WinHttpCloseHandle(connection);
    WinHttpCloseHandle(session);
    return bytes;
}

uint64_t BeginBatch(const std::string& name, const std::string& secondFile = {}) {
    PB::Writer request;
    request.WriteVarint(1, 12);
    request.WriteString(2, "runtime-test");
    request.WriteString(3, name);
    if (!secondFile.empty()) request.WriteString(3, secondFile);
    const auto result = Call(CloudIntercept::RPC_BEGIN_BATCH, request);
    Check(result.eresult == 1, "server batch begins");
    const auto id = Number(result.body, 1);
    Check(id != 0, "server supplies batch ID");
    return id;
}

PB::Writer BeginUploadRequest(const std::string& name, const std::vector<uint8_t>& bytes,
                              uint64_t batchId) {
    const auto sha = Sha1(bytes);
    PB::Writer begin;
    begin.WriteVarint(1, 12);
    begin.WriteVarint(2, bytes.size());
    begin.WriteVarint(3, bytes.size());
    begin.WriteBytes(4, sha.data(), sha.size());
    begin.WriteVarint(5, SaveTimestamp);
    begin.WriteVarint(7, 1); // The game's Windows platform mask.
    begin.WriteString(6, name);
    begin.WriteVarint(13, batchId);
    return begin;
}

PB::Writer StageUpload(const std::string& name, const std::vector<uint8_t>& bytes,
                       uint64_t batchId, bool corrupt = false) {
    const auto sha = Sha1(bytes);
    const auto begin = BeginUploadRequest(name, bytes, batchId);
    const auto result = Call(CloudIntercept::RPC_BEGIN_UPLOAD, begin);
    Check(result.eresult == 1, "game upload begins");
    const auto& data = result.body.Data();
    const auto fields = PB::Parse(data.data(), data.size());
    const auto* blockField = PB::FindField(fields, 2);
    Check(blockField && blockField->wireType == PB::LengthDelimited, "game receives local upload block");
    const auto block = PB::Parse(blockField->data, blockField->dataLen);
    const auto host = std::string(PB::GetString(block, 1));
    const auto path = std::string(PB::GetString(block, 2));
    Check(host.starts_with("127.0.0.1:"), "game uploads to core's local server");
    auto payload = bytes;
    if (corrupt) payload.push_back(0xff);
    Http(L"PUT", host, path, payload);
    PB::Writer commit;
    commit.WriteVarint(1, 1);
    commit.WriteVarint(2, 12);
    commit.WriteBytes(3, sha.data(), sha.size());
    commit.WriteString(4, name);
    return commit;
}

CloudIntercept::RpcResult Upload(const std::string& name, const std::vector<uint8_t>& bytes,
                                  uint64_t batchId, bool corrupt = false) {
    return Call(CloudIntercept::RPC_COMMIT_UPLOAD, StageUpload(name, bytes, batchId, corrupt));
}

CloudIntercept::RpcResult Complete(uint64_t batchId, const char* method = CloudIntercept::RPC_COMPLETE_BATCH,
                                    uint32_t result = 1) {
    PB::Writer complete;
    complete.WriteVarint(1, 12);
    complete.WriteVarint(2, batchId);
    complete.WriteVarint(3, result);
    return Call(method, complete);
}

bool NotifyComplete(uint64_t batchId, bool accept = true, uint32_t result = 1) {
    PB::Writer request;
    request.WriteVarint(1, 12);
    request.WriteVarint(2, batchId);
    request.WriteVarint(3, result);
    auto bytes = request.Data();
    Steam760Native::Client client(steamPath); // Existing transport owned by the caller.
    const auto sent = Steam760::DispatchNotification(
        "Cloud.CompleteAppUploadBatch#1", &bytes, nullptr, nullptr,
        {
            [](void* object, std::vector<uint8_t>& data) {
                data = *static_cast<std::vector<uint8_t>*>(object);
                return true;
            },
            [](void* object, const std::vector<uint8_t>& data) {
                *static_cast<std::vector<uint8_t>*>(object) = data;
                return true;
            },
            IsManagedApp,
            [](uint32_t app, const std::vector<uint8_t>& data) {
                return Steam760Runtime::ValidateCompletion(app, 123, PB::Parse(data.data(), data.size()));
            },
            [](uint32_t app, const std::vector<uint8_t>& data) {
                Steam760Runtime::FinishCompletion(app, 123, PB::Parse(data.data(), data.size()));
            }
        },
        [&] { return accept && client.Notify("Cloud.CompleteAppUploadBatch#1", bytes); },
        []() -> std::optional<int32_t> {
            throw std::runtime_error("completion notification must not start active IPC");
        });
    Check(bytes == request.Data(), "completion notification restores its request");
    return sent;
}

void SharedClientUploadAndSaveUseTheirOwnRoutes() {
    const std::string name = "shared-client.sav";
    const std::vector<uint8_t> payload{2, 3, 5};
    const auto batch = BeginBatch(name);
    const auto commit = StageUpload(name, payload, batch);

    PB::Writer shared;
    const auto sha = Sha1(payload);
    shared.WriteVarint(1, 12);
    shared.WriteVarint(2, payload.size());
    shared.WriteVarint(3, payload.size());
    shared.WriteBytes(4, sha.data(), sha.size());
    shared.WriteString(6, name);
    shared.WriteVarint(11, 1);
    Check(!Dispatch(CloudIntercept::RPC_BEGIN_UPLOAD, shared),
          "shared client upload begins on the native Steam transport");
    Check(!Dispatch(CloudIntercept::RPC_COMMIT_UPLOAD, commit),
          "shared client upload keeps native routing even with a matching staged save");

    Check(Complete(batch, CloudIntercept::RPC_COMPLETE_BATCH, 2).eresult == 1,
          "the outstanding save batch can be cancelled");
    const auto newBatch = BeginBatch(name);
    const auto saved = Upload(name, payload, newBatch);
    Check(saved.eresult == 1 && Number(saved.body, 1) == 1 && Complete(newBatch).eresult == 1,
          "a fresh save begin reclaims its own commit after the shared upload");
}

void PublicHttpUploadAndSaveUseTheirOwnRoutes() {
    const std::string name = "public-http.sav";
    const std::vector<uint8_t> payload{'a', 'b', 'c'};
    const std::string sha = "a9993e364706816aba3e25717850c26c9cd0d89d";
    PB::Writer begin, commit;
    begin.WriteVarint(1, 12);
    begin.WriteVarint(2, payload.size());
    begin.WriteString(3, name);
    begin.WriteString(4, sha);
    begin.WriteString(6, "all");
    commit.WriteVarint(1, 1);
    commit.WriteVarint(2, 12);
    commit.WriteString(3, sha);
    commit.WriteString(4, name);
    auto publicBegin = begin;
    publicBegin.WriteVarint(5, 1);
    Check(!Dispatch("Cloud.BeginHTTPUpload#1", publicBegin) &&
          !Dispatch("Cloud.CommitHTTPUpload#1", commit),
          "public HTTP begin and commit both retain native Steam routing");

    const auto upload = Call("Cloud.BeginHTTPUpload#1", begin);
    Check(upload.eresult == 1, "private HTTP upload gets a storage slot");
    const auto& body = upload.body.Data();
    const auto info = PB::Parse(body.data(), body.size());
    Http(L"PUT", std::string(PB::GetString(info, 3)), std::string(PB::GetString(info, 4)),
         payload, L"X-Cloud760-Token: fixture-upload\r\n");
    const auto saved = Call("Cloud.CommitHTTPUpload#1", commit);
    Check(saved.eresult == 1 && Number(saved.body, 1) == 1 &&
          Read(Environment(L"FL_CLOUD760_STORAGE_ROOT") / L"st/12/public-http.sav") == payload,
          "private HTTP upload commits in the game namespace after a public upload");
}

void CancelDuringCommitKeepsNewUpload() {
    const std::string name = "cancel-race.sav";
    const std::vector<uint8_t> oldBytes{1, 2, 3}, newBytes{4, 5, 6, 7};
    const auto oldBatch = BeginBatch(name);
    const auto oldCommit = StageUpload(name, oldBytes, oldBatch);
    Control("hold_commit_response.txt", "1");
    auto pending = std::async(std::launch::async, [&] {
        return Call(CloudIntercept::RPC_COMMIT_UPLOAD, oldCommit);
    });
    struct ReleaseResponse {
        ~ReleaseResponse() {
            Control("hold_commit_response.txt", "");
            Control("commit_response_waiting.txt", "");
        }
    } release;
    const auto waiting = Environment(L"FL_CLOUD760_CONTROL_ROOT") / L"commit_response_waiting.txt";
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!fs::exists(waiting) && std::chrono::steady_clock::now() < deadline) Sleep(1);
    Check(fs::exists(waiting), "old upload is waiting for its network commit response");
    Check(NotifyComplete(oldBatch, true, 2), "old upload batch is cancelled while commit waits");
    const auto nextBatch = BeginBatch(name);
    const auto nextCommit = StageUpload(name, newBytes, nextBatch);
    Control("hold_commit_response.txt", "");
    Check(pending.get().eresult == 1, "old commit response completes after its batch was cancelled");
    const auto result = Call(CloudIntercept::RPC_COMMIT_UPLOAD, nextCommit);
    Check(result.eresult == 1 && Number(result.body, 1) == 1,
          "old commit cleanup must not erase a new upload with the same filename");
    Check(Complete(nextBatch).eresult == 1, "new upload batch completes after old commit cleanup");
    Check(Read(Environment(L"FL_CLOUD760_STORAGE_ROOT") / L"st/12/cancel-race.sav") == newBytes,
          "new upload publishes its own payload after the cancelled commit returns");
}

void CheckFailedCommit(const CloudIntercept::RpcResult& result, int32_t expectedError) {
    Check(result.eresult == expectedError, "failed commit preserves its original EResult");
    const auto& bytes = result.body.Data();
    const auto fields = PB::Parse(bytes.data(), bytes.size());
    const auto* committed = PB::FindField(fields, 1);
    Check(committed && committed->wireType == PB::Varint && committed->varintVal == 0,
          "failed commit explicitly returns file_committed=false");
}

void FailedCommitKeepsBatchUnpublished() {
    const std::string name = "slot.sav";
    const auto remote = Environment(L"FL_CLOUD760_STORAGE_ROOT") / L"st/12";
    const auto trace = Environment(L"FL_CLOUD760_CONTROL_ROOT") / L"trace.txt";
    const std::vector<uint8_t> oldSave{1, 2, 3}, newSave{4, 5, 6};
    const auto first = BeginBatch(name);
    Check(Upload(name, oldSave, first).eresult == 1 && Complete(first).eresult == 1,
          "previous save is published");

    const auto batch = BeginBatch(name, "settings.ini");
    Check(Upload("settings.ini", {7}, batch).eresult == 1, "another file commits in the same batch");
    const auto commit = StageUpload(name, newSave, batch);
    Control("fail_method.txt", CloudIntercept::RPC_BEGIN_UPLOAD);
    CheckFailedCommit(Call(CloudIntercept::RPC_COMMIT_UPLOAD, commit), 2);
    Control("fail_method.txt", "");
    Control("http_put_status_once.txt", "503");
    CheckFailedCommit(Call(CloudIntercept::RPC_COMMIT_UPLOAD, commit), 2);

    const auto before = Read(trace);
    Control("fail_method.txt", CloudIntercept::RPC_COMMIT_UPLOAD);
    const auto result = Call(CloudIntercept::RPC_COMMIT_UPLOAD, commit);
    Control("fail_method.txt", "");
    const auto after = Read(trace);
    Check(Occurrences(after, "Cloud.ClientCommitFileUpload#1\n") -
              Occurrences(before, "Cloud.ClientCommitFileUpload#1\n") == 3 &&
          Occurrences(after, "HTTP PUT ") - Occurrences(before, "HTTP PUT ") == 1,
          "persistent failure exhausts commit retries without resending the payload");
    CheckFailedCommit(result, 2);
    Check(Complete(batch).eresult != 1 && !NotifyComplete(batch),
          "one failed save blocks both completion paths for the whole batch");
    Check(Read(remote / name) == oldSave && !fs::exists(remote / "settings.ini"),
          "a failed batch cannot publish partial changes");
    Check(Call(CloudIntercept::RPC_COMMIT_UPLOAD, commit).eresult == 1 && Complete(batch).eresult == 1 &&
          Read(remote / name) == newSave && Read(remote / "settings.ini") == std::vector<uint8_t>{7},
          "retry of the failed file publishes the complete batch");
}

void BlockingCompletionWaitsForFailedCommit() {
    const std::string name = "blocking-failed-commit.sav";
    const std::vector<uint8_t> bytes{4, 5, 6};
    const auto batch = BeginBatch(name);
    const auto commit = StageUpload(name, bytes, batch);
    std::future<CloudIntercept::RpcResult> committing, completing;
    struct ReleaseResponse {
        ~ReleaseResponse() {
            Control("hold_commit_response.txt", "");
            Control("commit_response_waiting.txt", "");
            Control("commit_fail_once.txt", "");
        }
    } release;
    Control("hold_commit_response.txt", "1");
    Control("commit_fail_once.txt", "5");
    committing = std::async(std::launch::async, [&] {
        return Call(CloudIntercept::RPC_COMMIT_UPLOAD, commit);
    });
    const auto control = Environment(L"FL_CLOUD760_CONTROL_ROOT");
    const auto waiting = control / L"commit_response_waiting.txt";
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!fs::exists(waiting) && std::chrono::steady_clock::now() < deadline) Sleep(1);
    Check(fs::exists(waiting), "failed commit is still awaiting its native response");
    const auto before = Read(control / L"trace.txt");
    completing = std::async(std::launch::async, [&] { return Complete(batch); });
    const auto early = completing.wait_for(std::chrono::milliseconds(200));
    const auto during = Read(control / L"trace.txt");
    Control("hold_commit_response.txt", "");
    Check(early == std::future_status::timeout &&
          Occurrences(during, "Cloud.CompleteAppUploadBatchBlocking#1\n") ==
              Occurrences(before, "Cloud.CompleteAppUploadBatchBlocking#1\n"),
          "blocking completion must settle local commits before sending a successful server barrier");
    Check(committing.wait_for(std::chrono::seconds(5)) == std::future_status::ready &&
          committing.get().eresult != 1,
          "a failed remote file commit reaches the game");
    Check(completing.wait_for(std::chrono::seconds(5)) == std::future_status::ready &&
          completing.get().eresult != 1,
          "a file failure unblocks batch completion with an explicit error");
    Complete(batch, CloudIntercept::RPC_COMPLETE_BATCH, 2);
    Check(!Steam760Runtime::HasActiveGameBatch(), "failed completion can release its batch slots");
}
} // namespace

namespace CloudStorage {
std::vector<uint8_t> RetrieveBlob(uint32_t, uint32_t, const std::string&, bool*, const std::string&) {
    throw std::runtime_error("active downloads must not use CloudStorage's repository");
}
} // namespace CloudStorage

namespace Log {
void Write(const char* message, ...) {
    va_list args;
    va_start(args, message);
    std::vfprintf(stderr, message, args);
    std::fputc('\n', stderr);
    va_end(args);
}
} // namespace Log

int wmain(int argc, wchar_t** argv) {
    if (argc != 3) return 2;
    steamPath = Utf8(argv[2]);
    const auto fixture = LoadLibraryW((fs::path(argv[2]) / L"steamclient64.dll").c_str());
    if (!fixture) return 3;
    const auto local = fs::path(argv[2]) / L"runtime-http";
    fs::create_directories(local);
    auto localRoot = Utf8(local.wstring()) + "\\";
    if (!HttpServer::Start(localRoot, 123)) return 3;
    const auto oldCache = local / L"123/12/__steam760";
    fs::create_directories(oldCache);
    const auto oldDownload = oldCache / ("download-" + std::string(40, 'a'));
    const std::vector<fs::path> preservedFiles{
        oldCache / L"upload-123",
        oldCache / L"download-not-a-sha",
        local / L"123/12/slot.sav",
    };
    std::ofstream(oldDownload, std::ios::binary) << "old download";
    for (const auto& path : preservedFiles) std::ofstream(path, std::ios::binary) << "preserve";
    std::atomic<int> observations{0};
    Steam760Runtime::Configure({
        steamPath,
        [] { return account.load(); },
        [&observations](uint32_t value) {
            account.store(value);
            ++observations;
            HttpServer::SetAccountId(value);
        },
        IsManagedApp,
        localRoot,
    });
    try {
        Check(!fs::exists(oldDownload), "provider configuration reclaims its previous download cache");
        for (const auto& path : preservedFiles)
            Check(fs::exists(path), "provider cache cleanup preserves uploads and game saves");
        account.store(0);
        PB::Writer quota;
        quota.WriteVarint(1, 12);
        const auto& quotaBytes = quota.Data();
        auto observed = Steam760Runtime::Handle(CloudIntercept::RPC_QUOTA_USAGE, 12, 0,
            PB::Parse(quotaBytes.data(), quotaBytes.size()));
        Check(observed && observed->eresult == 1, "configured context resolves an unknown account");
        Check(account.load() == 123 && observations.load() == 1,
              "runtime reports the observed Steam account through its configured context");
        const auto unavailableBatch = BeginBatch("unavailable-http.sav");
        HttpServer::Stop();
        auto unavailable = Call(CloudIntercept::RPC_BEGIN_UPLOAD,
            BeginUploadRequest("unavailable-http.sav", {7, 8, 9}, unavailableBatch));
        Check(unavailable.eresult != 1, "an unavailable local HTTP transfer rejects upload registration");
        Check(HttpServer::Start(localRoot, 123), "local HTTP transfer service restarts");
        Check(Upload("unavailable-http.sav", {7, 8, 9}, unavailableBatch).eresult == 1 &&
              Complete(unavailableBatch).eresult == 1,
              "failed transfer registration leaves the same upload available for retry");
        CancelDuringCommitKeepsNewUpload();
        SharedClientUploadAndSaveUseTheirOwnRoutes();
        PublicHttpUploadAndSaveUseTheirOwnRoutes();
        const auto remote = Environment(L"FL_CLOUD760_STORAGE_ROOT");
        const std::string name = "存档 空格/slot.sav";
        const auto destination = remote / L"st/12/存档 空格/slot.sav";
        const std::vector<uint8_t> bytes{0, 1, 2, 3, 0xff, 0, 42};
        const auto batch = BeginBatch(name);
        Check(Steam760Runtime::HasActiveGameBatch(), "beginning a server batch marks it active");
        auto result = Upload(name, bytes, batch);
        Check(result.eresult == 1 && Number(result.body, 1) == 1, "core confirms successful remote file commit");
        Check(!fs::exists(destination), "server batch hides file until completion");
        Control("fail_method.txt", CloudIntercept::RPC_COMPLETE_BATCH);
        Check(Complete(batch).eresult == 2, "server completion failure reaches game with original EResult");
        Check(!fs::exists(destination), "failed completion leaves remote unpublished");
        Control("fail_method.txt", "");
        Check(!NotifyComplete(batch, false), "rejected notification retains batch state");
        Check(NotifyComplete(batch), "completion notification sends through existing transport");
        Check(!NotifyComplete(batch), "accepted completion clears local batch state");
        Check(Read(destination) == bytes, "completed batch publishes exact raw save bytes");
        Check(!Steam760Runtime::HasActiveGameBatch(), "completed batch releases its active marker");

        const auto retryBatch = BeginBatch("retry-commit.sav");
        const auto traceBeforeRetry =
            Read(Environment(L"FL_CLOUD760_CONTROL_ROOT") / L"trace.txt");
        Control("commit_fail_once.txt", "2");
        result = Upload("retry-commit.sav", bytes, retryBatch);
        const auto traceAfterRetry =
            Read(Environment(L"FL_CLOUD760_CONTROL_ROOT") / L"trace.txt");
        Check(result.eresult == 1 && Number(result.body, 1) == 1 &&
              Occurrences(traceAfterRetry, "Cloud.ClientCommitFileUpload#1\n") -
                      Occurrences(traceBeforeRetry, "Cloud.ClientCommitFileUpload#1\n") == 2 &&
              Complete(retryBatch).eresult == 1 &&
              Read(remote / L"st/12/retry-commit.sav") == bytes,
              "transient commit failure is retried and publishes the original save");

        const auto duplicateBatch = BeginBatch("duplicate-commit.sav");
        Control("commit_duplicate_once.txt", "29");
        result = Upload("duplicate-commit.sav", bytes, duplicateBatch);
        Check(result.eresult == 1 && Number(result.body, 1) == 1 &&
              Complete(duplicateBatch).eresult == 1 &&
              Read(remote / L"st/12/duplicate-commit.sav") == bytes,
              "duplicate commit acknowledgement is treated as success");

        const auto repeatedCommitBatch = BeginBatch("same-commit-retry.sav");
        const auto repeatedCommit = StageUpload("same-commit-retry.sav", bytes, repeatedCommitBatch);
        Control("commit_fail_once.txt", "5");
        CheckFailedCommit(Call(CloudIntercept::RPC_COMMIT_UPLOAD, repeatedCommit), 5);
        Check(!fs::exists(remote / L"st/12/same-commit-retry.sav"),
              "failed private commit leaves its payload unpublished");
        const auto retriedCommit = Dispatch(CloudIntercept::RPC_COMMIT_UPLOAD, repeatedCommit);
        Check(retriedCommit.has_value() && retriedCommit->eresult == 1 &&
              Number(retriedCommit->body, 1) == 1,
              "retrying the same commit without another begin retains private routing and payload");
        Check(Complete(repeatedCommitBatch).eresult == 1 &&
              Read(remote / L"st/12/same-commit-retry.sav") == bytes &&
              !Steam760Runtime::HasActiveGameBatch(),
              "successful commit retry clears the batch failure and publishes the original payload");

        PB::Writer changelist;
        changelist.WriteVarint(1, 12);
        changelist.WriteVarint(2, 0);
        result = Call("Cloud.GetAppFileChangelist#1", changelist);
        const auto& changelistBytes = result.body.Data();
        const auto changelistFields = PB::Parse(changelistBytes.data(), changelistBytes.size());
        const auto* fileInfo = PB::FindField(changelistFields, 2);
        Check(fileInfo != nullptr, "uploaded file appears in game's server changelist");
        const auto info = PB::Parse(fileInfo->data, fileInfo->dataLen);
        const auto* timestamp = PB::FindField(info, 3);
        const auto* platforms = PB::FindField(info, 6);
        Check(timestamp && timestamp->varintVal == SaveTimestamp,
              "server changelist retains original save timestamp");
        Check(platforms && platforms->varintVal == 1,
              "server changelist retains game's Windows platform mask");

        PB::Writer download;
        download.WriteVarint(1, 12);
        download.WriteString(2, name);
        result = Call(CloudIntercept::RPC_FILE_DOWNLOAD, download);
        Check(result.eresult == 1, "core downloads remote save");
        Check(Number(result.body, 5) == SaveTimestamp,
              "game upload retains original save timestamp through the remote server");
        const auto& downloadedBody = result.body.Data();
        const auto downloadFields = PB::Parse(downloadedBody.data(), downloadedBody.size());
        Check(Http(L"GET", std::string(PB::GetString(downloadFields, 7)),
                    std::string(PB::GetString(downloadFields, 8))) == bytes,
              "game receives downloaded bytes through local server");

        const auto emptyBatch = BeginBatch("empty.sav");
        result = Upload("empty.sav", {}, emptyBatch);
        Check(result.eresult == 1 && Number(result.body, 1) == 1 && Complete(emptyBatch).eresult == 1,
              "a completed empty upload remains distinct from a missing transfer");
        Check(fs::exists(remote / L"st/12/empty.sav") && fs::file_size(remote / L"st/12/empty.sav") == 0,
              "an empty upload publishes an empty remote save");
        PB::Writer emptyDownload;
        emptyDownload.WriteVarint(1, 12);
        emptyDownload.WriteString(2, "empty.sav");
        result = Call(CloudIntercept::RPC_FILE_DOWNLOAD, emptyDownload);
        Check(result.eresult == 1, "an empty remote save can be downloaded");
        const auto& emptyBody = result.body.Data();
        const auto emptyFields = PB::Parse(emptyBody.data(), emptyBody.size());
        Check(Http(L"GET", std::string(PB::GetString(emptyFields, 7)),
                    std::string(PB::GetString(emptyFields, 8))).empty(),
              "the published download returns a successful empty payload");

        Control("upload_blocks.txt", "multiple");
        const auto multiBatch = BeginBatch(name);
        const std::vector<uint8_t> multiBytes{42, 0, 0xff, 1, 5, 9, 2, 4, 10};
        result = Upload(name, multiBytes, multiBatch);
        Check(result.eresult == 1 && Complete(multiBatch).eresult == 1,
              "server-directed file blocks and explicit POST body complete before commit");
        Check(Read(destination) == multiBytes,
              "multiple HTTP blocks retain exact bytes and offsets");
        Control("upload_blocks.txt", "");

        const auto failedBatch = BeginBatch(name);
        Control("commit_false.txt", "1");
        result = Upload(name, bytes, failedBatch);
        CheckFailedCommit(result, 2);
        Check(Complete(failedBatch).eresult != 1, "failed upload prevents successful completion");
        Check(!NotifyComplete(failedBatch), "failed upload also prevents completion notification");
        Control("commit_false.txt", "");
        result = Upload(name, bytes, failedBatch);
        Check(result.eresult == 1 && Number(result.body, 1) == 1, "failed file can be retried");
        Check(Complete(failedBatch).eresult == 1, "retry completes original server batch");

        const auto corruptBatch = BeginBatch(name);
        result = Upload(name, bytes, corruptBatch, true);
        CheckFailedCommit(result, 2);
        Check(Complete(corruptBatch).eresult != 1, "corrupt upload blocks completion");
        result = Upload(name, bytes, corruptBatch);
        Check(result.eresult == 1, "corrupt local payload can be retried");
        Check(Complete(corruptBatch).eresult == 1, "corrected payload completes batch");

        const auto abortedBatch = BeginBatch(name);
        result = Upload(name, bytes, abortedBatch, true);
        Check(result.eresult != 1, "failed upload is retained until explicit abort");
        Check(Complete(abortedBatch, CloudIntercept::RPC_COMPLETE_BATCH, 2).eresult == 1,
              "failed game batch can abort its server batch");
        const auto afterAbort = BeginBatch(name);
        Check(Upload(name, bytes, afterAbort).eresult == 1 && Complete(afterAbort).eresult == 1,
              "new batch works after abort cleanup");

        const auto pendingBatch = BeginBatch(name);
        PB::Writer pending;
        const auto pendingSha = Sha1(bytes);
        pending.WriteVarint(1, 12);
        pending.WriteVarint(2, bytes.size());
        pending.WriteVarint(3, bytes.size());
        pending.WriteBytes(4, pendingSha.data(), pendingSha.size());
        pending.WriteVarint(5, SaveTimestamp);
        pending.WriteString(6, name);
        pending.WriteVarint(13, pendingBatch);
        Check(Call(CloudIntercept::RPC_BEGIN_UPLOAD, pending).eresult == 1,
              "upload can remain pending before its local transfer");
        Check(Steam760Runtime::HasActiveGameBatch(), "pending upload retains its active batch");
        Check(!NotifyComplete(pendingBatch), "pending upload blocks successful completion notification");
        Check(NotifyComplete(pendingBatch, true, 2), "explicit abort notification clears pending upload");
        Check(!Steam760Runtime::HasActiveGameBatch(), "notification abort releases its active marker");
        const auto afterNotificationAbort = BeginBatch(name);
        Check(Upload(name, bytes, afterNotificationAbort).eresult == 1 &&
              Complete(afterNotificationAbort).eresult == 1,
              "new upload works after notification abort cleanup");

        FailedCommitKeepsBatchUnpublished();
        BlockingCompletionWaitsForFailedCommit();

        Control("account.txt", "124");
        result = Call(CloudIntercept::RPC_FILE_DOWNLOAD, download);
        Check(result.eresult != 1, "account switch rejects original account's operation");
        Control("account.txt", "123");

        PB::Writer direct;
        direct.WriteVarint(1, 760);
        const auto& directBytes = direct.Data();
        Check(!Steam760Runtime::Handle(CloudIntercept::RPC_QUOTA_USAGE, 760, 123,
                    PB::Parse(directBytes.data(), directBytes.size())), "native 760 requests pass through");
        Check(!Steam760Runtime::Handle(CloudIntercept::RPC_QUOTA_USAGE, 13, 123,
                    PB::Parse(directBytes.data(), directBytes.size())), "unmanaged applications pass through");

        Steam760Runtime::ActiveGameBatchCount().store(1);
        Steam760Runtime::Shutdown();
        Check(!Steam760Runtime::HasActiveGameBatch(), "runtime shutdown clears active batch state");
        Check(!Steam760Runtime::Handle(CloudIntercept::RPC_QUOTA_USAGE, 12, 123,
                    PB::Parse(directBytes.data(), directBytes.size())),
              "shutdown leaves Steam 760 requests to pass through");
        HttpServer::Stop();
        FreeLibrary(fixture);
        std::printf("Steam760 active runtime passed (%d checks).\n", checks.load());
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAILED: %s\n", error.what());
        Steam760Runtime::Shutdown();
        HttpServer::Stop();
        FreeLibrary(fixture);
        return 1;
    }
}
