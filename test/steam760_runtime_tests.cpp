#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <bcrypt.h>
#include <winhttp.h>

#include "steam760_runtime.h"
#include "cloud_intercept.h"
#include "cloud_storage.h"
#include "http_server.h"
#include "steam760_client.h"
#include "steam760_notifications.h"

#include <cstdio>
#include <cstdarg>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;
namespace {
std::string steamPath;
uint32_t account = 123;
int checks = 0;
constexpr uint64_t SaveTimestamp = 1698765432;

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

CloudIntercept::RpcResult Call(const char* method, const PB::Writer& request) {
    const auto& bytes = request.Data();
    auto result = Steam760Runtime::Handle(method, 12, 123, PB::Parse(bytes.data(), bytes.size()));
    Check(result.has_value(), "game RPC is actively handled");
    return std::move(*result);
}

uint64_t Number(const PB::Writer& body, uint32_t number) {
    const auto& bytes = body.Data();
    const auto fields = PB::Parse(bytes.data(), bytes.size());
    const auto* field = PB::FindField(fields, number);
    return field ? field->varintVal : 0;
}

std::vector<uint8_t> Http(const wchar_t* method, const std::string& host,
                          const std::string& path, const std::vector<uint8_t>& body = {}) {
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
    Check(WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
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

uint64_t BeginBatch(const std::string& name) {
    PB::Writer request;
    request.WriteVarint(1, 12);
    request.WriteString(2, "runtime-test");
    request.WriteString(3, name);
    const auto result = Call(CloudIntercept::RPC_BEGIN_BATCH, request);
    Check(result.eresult == 1, "server batch begins");
    const auto id = Number(result.body, 1);
    Check(id != 0, "server supplies batch ID");
    return id;
}

CloudIntercept::RpcResult Upload(const std::string& name, const std::vector<uint8_t>& bytes,
                                  uint64_t batchId, bool corrupt = false) {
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
    return Call(CloudIntercept::RPC_COMMIT_UPLOAD, commit);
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
            CloudIntercept::IsNamespaceApp,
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
} // namespace

namespace CloudIntercept {
const std::string& GetSteamPath() { return steamPath; }
uint32_t GetAccountId() { return account; }
void SetAccountId(uint32_t value) { account = value; }
bool IsNamespaceApp(uint32_t appId) { return appId == 12; }
} // namespace CloudIntercept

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
    try {
        const auto remote = Environment(L"FL_CLOUD760_STORAGE_ROOT");
        const std::string name = "存档 空格/slot.sav";
        const auto destination = remote / L"st/12/存档 空格/slot.sav";
        const std::vector<uint8_t> bytes{0, 1, 2, 3, 0xff, 0, 42};
        const auto batch = BeginBatch(name);
        auto result = Upload(name, bytes, batch);
        Check(result.eresult == 1 && Number(result.body, 1) == 1, "core confirms successful remote file commit");
        Check(!fs::exists(destination), "server batch hides file until completion");
        Control("fail_method.txt", CloudIntercept::RPC_COMPLETE_BATCH);
        Check(Complete(batch).eresult != 1, "server completion failure reaches game");
        Check(!fs::exists(destination), "failed completion leaves remote unpublished");
        Control("fail_method.txt", "");
        Check(!NotifyComplete(batch, false), "rejected notification retains batch state");
        Check(NotifyComplete(batch), "completion notification sends through existing transport");
        Check(!NotifyComplete(batch), "accepted completion clears local batch state");
        Check(Read(destination) == bytes, "completed batch publishes exact raw save bytes");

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
        Check(result.eresult != 1 || Number(result.body, 1) == 0,
              "server rejected commit cannot report successful game upload");
        Check(Complete(failedBatch).eresult != 1, "failed upload prevents successful completion");
        Check(!NotifyComplete(failedBatch), "failed upload also prevents completion notification");
        Control("commit_false.txt", "");
        result = Upload(name, bytes, failedBatch);
        Check(result.eresult == 1 && Number(result.body, 1) == 1, "failed file can be retried");
        Check(Complete(failedBatch).eresult == 1, "retry completes original server batch");

        const auto corruptBatch = BeginBatch(name);
        result = Upload(name, bytes, corruptBatch, true);
        Check(result.eresult != 1, "raw size and SHA mismatch blocks upload");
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
        Check(!NotifyComplete(pendingBatch), "pending upload blocks successful completion notification");
        Check(NotifyComplete(pendingBatch, true, 2), "explicit abort notification clears pending upload");
        const auto afterNotificationAbort = BeginBatch(name);
        Check(Upload(name, bytes, afterNotificationAbort).eresult == 1 &&
              Complete(afterNotificationAbort).eresult == 1,
              "new upload works after notification abort cleanup");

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

        Steam760Runtime::Shutdown();
        HttpServer::Stop();
        FreeLibrary(fixture);
        std::printf("Steam760 active runtime passed (%d checks).\n", checks);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAILED: %s\n", error.what());
        Steam760Runtime::Shutdown();
        HttpServer::Stop();
        FreeLibrary(fixture);
        return 1;
    }
}
