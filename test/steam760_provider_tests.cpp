#include "steam760_provider.h"
#include "steam760_runtime.h"
#include "stats_store.h"
#include "json.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>

#include <cstdio>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string_view>
#include <thread>

namespace fs = std::filesystem;
namespace {
int checks = 0;
void Check(bool condition, const char* message) {
    ++checks;
    if (!condition) throw std::runtime_error(message);
}
std::string Utf8(const fs::path& path) {
    const auto value = path.u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}
std::string Read(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), {}};
}
size_t Count(const std::string& text, std::string_view value) {
    size_t count = 0;
    for (size_t offset = 0; (offset = text.find(value, offset)) != text.npos; offset += value.size())
        ++count;
    return count;
}
void Write(const fs::path& path, const std::string& data) {
    fs::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(data.data(), data.size());
}
std::wstring Environment(const wchar_t* name) {
    const DWORD length = GetEnvironmentVariableW(name, nullptr, 0);
    std::wstring value(length, L'\0');
    if (length) value.resize(GetEnvironmentVariableW(name, value.data(), length));
    return value;
}

void Run(const fs::path& fixture, const fs::path& steam) {
    const auto remote = fs::path(Environment(L"FL_CLOUD760_STORAGE_ROOT"));
    const auto control = fs::path(Environment(L"FL_CLOUD760_CONTROL_ROOT"));
    Check(!remote.empty() && !control.empty() && fs::is_directory(remote) &&
          fs::is_directory(control), "native protocol harness owns explicit isolated storage");
    Check(Read(fixture) == Read(steam / L"steamclient64.dll"), "native fixture is the only loaded Steam module");
    const auto configPath = steam / L"配置" / L"config.json";
    auto config = Json::Object();
    config.objVal["steam_path"] = Json::String(Utf8(steam));
    Write(configPath, Json::Stringify(config));
    const auto originalAppId = Environment(L"SteamAppId");
    const auto originalGameId = Environment(L"SteamGameId");
    Write(control / L"account.txt", "123");

    Steam760Provider first, second;
    Check(first.Init(Utf8(configPath)) && second.Init(Utf8(configPath)),
          "native providers initialize without any helper configuration");
    std::atomic<bool> connectionsOk{true};
    std::vector<std::thread> connections;
    for (int worker = 0; worker < 8; ++worker) {
        connections.emplace_back([&] {
            try {
                for (int iteration = 0; iteration < 4; ++iteration) {
                    Steam760Native::Client client(Utf8(steam));
                    if (client.AccountId() != 123) connectionsOk.store(false);
                }
            } catch (const std::exception&) {
                connectionsOk.store(false);
            }
        });
    }
    for (auto& connection : connections) connection.join();
    Check(connectionsOk.load() && !fs::exists(control / L"lifecycle_overlap.txt"),
          "concurrent connections serialize Steam pipe lifecycle calls");
    Steam760Native::Client quotaClient(Utf8(steam));
    const auto quota = quotaClient.QueryQuota();
    Check(quota.usedFiles > 0 && quota.usedBytes > 0 &&
          quota.maxFiles == 10000 && quota.maxBytes == 20'000'000'000ULL,
          "Steam provider quota reports server usage and limits");
    const std::string a = R"({"stats":[{"id":9,"value":1,"merge":1}],"achievements":[{"stat_id":9,"bits":1,"unlock_times":[100]}],"playtime":{"per_device":{"PC-A":{"windows":10}}}})";
    const std::string b = R"({"stats":[{"id":9,"value":2,"merge":1}],"achievements":[{"stat_id":9,"bits":2,"unlock_times":[0,200]}],"playtime":{"per_device":{"PC-B":{"windows":20}}}})";
    const std::string path = "123/0/stats.json";
    Check(first.Upload(path, reinterpret_cast<const uint8_t*>(a.data()), a.size()),
          "first device actively publishes metadata");
    Write(control / L"upload_fail_once.txt", "29");
    Check(first.Upload(path, reinterpret_cast<const uint8_t*>(a.data()), a.size()),
          "duplicate HTTP begin succeeds only after verifying the existing remote metadata");
    Write(control / L"upload_fail_once.txt", "29");
    Check(!first.Upload(path, reinterpret_cast<const uint8_t*>(b.data()), b.size()) &&
          Read(remote / L"cr/123/0/stats.json") == a,
          "duplicate HTTP begin cannot confirm different remote metadata");
    Write(control / L"http_commit_duplicate_once.txt", "29");
    Check(first.Upload(path, reinterpret_cast<const uint8_t*>(a.data()), a.size()),
          "duplicate HTTP commit confirms the exact bytes already published by the server");
    Write(control / L"http_commit_fail_once.txt", "29");
    Check(!first.Upload(path, reinterpret_cast<const uint8_t*>(b.data()), b.size()) &&
          Read(remote / L"cr/123/0/stats.json") == a,
          "duplicate HTTP commit without publication cannot report upload success");
    std::vector<uint8_t> bytes;
    Check(second.Download(path, bytes) && std::string(bytes.begin(), bytes.end()) == a,
          "second independent connection reads the server metadata");
    const auto merged = StatsStore::MergeAppStatsJson(std::string(bytes.begin(), bytes.end()), b);
    const auto stats = Json::Parse(merged);
    Check(stats["achievements"][size_t{0}]["bits"].integer() == 3 &&
          stats["achievements"][size_t{0}]["unlock_times"][size_t{0}].integer() == 100 &&
          stats["achievements"][size_t{0}]["unlock_times"][size_t{1}].integer() == 200,
          "native merge retains both devices' achievements");
    Check(stats["playtime"]["minutes_forever"].integer() == 30,
          "native merge unions per-device playtime contributions");
    Check(second.Upload(path, reinterpret_cast<const uint8_t*>(merged.data()), merged.size()) &&
          first.Download(path, bytes) && std::string(bytes.begin(), bytes.end()) == merged,
          "merged metadata survives independent direct Cloud transfers");
    Check(Json::Parse(StatsStore::MergeAppStatsJson(merged, b))["playtime"]["minutes_forever"].integer() == 30,
          "repeated device data does not double-count playtime");
    const std::vector<uint8_t> large(5 * 1024 * 1024, 0xa5);
    Check(first.Upload("123/0/large.bin", large.data(), large.size()) &&
          second.Download("123/0/large.bin", bytes) && bytes == large,
          "five MiB metadata transfers in memory without payload files");
    Check(first.CheckExists(path) == ICloudProvider::ExistsStatus::Exists &&
          first.CheckExists("123/0/absent.json") == ICloudProvider::ExistsStatus::Missing,
          "provider distinguishes absent keys from existing keys");
    bytes.assign(1, 0xff);
    Check(first.DownloadWithStatus("123/0/absent.json", bytes) ==
              ICloudProvider::DownloadStatus::Missing && bytes.empty(),
          "FileNotFound is reported as a definite missing object");
    std::vector<ICloudProvider::FileInfo> files;
    bool complete = false;
    Check(first.ListChecked("123/0/", files, &complete) && complete && files.size() == 2,
          "repository listing retains logical metadata paths");
    Check(first.Remove("123/0/large.bin") &&
          second.CheckExists("123/0/large.bin") == ICloudProvider::ExistsStatus::Missing,
          "metadata removal is confirmed on the server");

    Steam760Provider gameFiles(CloudProviderView::Files);
    Check(gameFiles.Init(Utf8(configPath)) && gameFiles.RequiresSteamSession() &&
          std::string(gameFiles.FileLayout()) == "files" && std::string(first.FileLayout()) == "repository",
          "provider exposes selected view and session requirement");
    const std::vector<uint8_t> binary{0, 255, 1, 128, 0, 10};
    const std::string gamePath = "123/12/中文 空格/slot.sav";
    Check(gameFiles.Upload(gamePath, binary.data(), binary.size()) &&
          gameFiles.Download(gamePath, bytes) && bytes == binary,
          "game files actively round trip binary and Unicode paths");
    const auto downloadCalls = [&] {
        return Count(Read(control / L"trace.txt"), "Cloud.ClientFileDownload#1\n");
    };
    for (const auto* failure : {L"http_get_status_once.txt", L"http_get_disconnect_once.txt"}) {
        const auto before = downloadCalls();
        Write(control / failure, std::wstring_view(failure) == L"http_get_status_once.txt" ? "503" : "1");
        Check(gameFiles.Download(gamePath, bytes) && bytes == binary && downloadCalls() == before + 2,
              "temporary HTTP failure renews the download ticket and returns only verified bytes");
    }
    for (const auto code : {403, 503}) {
        const auto before = downloadCalls();
        Write(control / L"http_get_status.txt", std::to_string(code));
        bytes.assign(1, 0xff);
        Check(!gameFiles.Download(gamePath, bytes) && bytes.empty() &&
              downloadCalls() == before + (code == 503 ? 3 : 1),
              "permanent HTTP failure stays bounded and never exposes a partial download");
        fs::remove(control / L"http_get_status.txt");
    }
    Write(control / L"download_fail_once.txt", "29");
    const auto beforeDuplicateDownload = downloadCalls();
    Check(!gameFiles.Download(gamePath, bytes) && bytes.empty() &&
          downloadCalls() == beforeDuplicateDownload + 1,
          "DuplicateRequest on a download is not a successful or retryable file response");
    {
        struct ActiveBatchReset {
            ~ActiveBatchReset() { Steam760Runtime::ActiveGameBatchCount().store(0); }
        } reset;
        Steam760Runtime::ActiveGameBatchCount().store(1);
        Write(control / L"download_fail_once.txt", "10");
        const auto started = std::chrono::steady_clock::now();
        Check(gameFiles.Download(gamePath, bytes) && bytes == binary &&
              std::chrono::steady_clock::now() - started >= std::chrono::milliseconds(150),
              "provider download waits for an active game batch and retries Busy");
        Write(control / L"upload_fail_once.txt", "108");
        const auto uploadStarted = std::chrono::steady_clock::now();
        Check(gameFiles.Upload(gamePath, binary.data(), binary.size()) &&
              std::chrono::steady_clock::now() - uploadStarted >= std::chrono::milliseconds(150),
              "provider upload waits for an active game batch and retries TooManyPending");
    }
    Check(Read(remote / L"st/12/中文 空格/slot.sav") == std::string(binary.begin(), binary.end()) &&
          !fs::exists(remote / L"cr/123/12"), "file view maps to exact st namespace");
    Check(gameFiles.Upload("123/123/keep.sav", binary.data(), binary.size()) &&
          gameFiles.Upload("123/12/empty.sav", nullptr, 0) &&
          gameFiles.Download("123/12/empty.sav", bytes) && bytes.empty(),
          "empty files and adjacent AppIDs remain independent");
    Write(remote / L"screenshots/keep.png", "screenshot");
    Write(remote / L"cr/124/0/stats.json", "other account");
    Write(remote / L"legacy-name", "legacy");
    complete = false;
    Check(gameFiles.ListChecked("", files, &complete) && complete && files.size() == 3 &&
          gameFiles.StorageIdentity() == "123", "file view includes only signed-in account game files");
    Check(gameFiles.ListChecked("123/12", files, &complete) && complete && files.size() == 2 &&
          std::all_of(files.begin(), files.end(), [](const auto& file) { return file.path.starts_with("123/12/"); }),
          "game prefix 12 never includes 123");
    Check(gameFiles.ListSubfolders("123/") == std::vector<std::string>({"12", "123"}),
          "shared interface lists virtual game directories");
    const auto prefixControl = control / L"inventory_prefix.txt";
    Write(prefixControl, "st/12/");
    Check(gameFiles.ListChecked("123/12", files, &complete) && complete && files.size() == 2 &&
          files[0].path == "123/12/empty.sav" && files[1].path == gamePath,
          "unindexed root and metadata files stay outside the first game prefix");
    Write(prefixControl, "cr/123/0/");
    Check(first.ListChecked("123/0/", files, &complete) && complete && files.size() == 1 &&
          files[0].path == path, "only indexed metadata uses the first account prefix");
    fs::remove(prefixControl);
    Check(gameFiles.Upload("123/12/large.bin", large.data(), large.size()) &&
          gameFiles.Download("123/12/large.bin", bytes) && bytes == large,
          "file payloads larger than former JSON limit use direct Cloud transport");
    Check(!gameFiles.Upload("123/12/too-large.bin", binary.data(), 64 * 1024 * 1024 + 1),
          "oversized payloads fail before accessing the supplied pointer");

    const auto callsBeforeInvalid = Read(control / L"trace.txt");
    for (const auto& invalid : std::vector<std::string>{
        "", "123/0/a", "123/760/a", "123/012/a", "0123/12/a", "123/4294967296/a",
        "/123/12/a", "123/12/../a", "123/12/./a", "123/12/a/", "123/12//a",
        "123/12/a\\b", "123/12/a:b", "123/12/" + std::string("a\0b", 3),
    }) {
        Check(!gameFiles.Upload(invalid, binary.data(), binary.size()) &&
              !gameFiles.Download(invalid, bytes) && !gameFiles.Remove(invalid) &&
              gameFiles.CheckExists(invalid) == ICloudProvider::ExistsStatus::Error,
              "invalid logical paths stop at provider boundary");
    }
    Check(Read(control / L"trace.txt") == callsBeforeInvalid, "invalid paths send no Cloud requests");
    Check(!gameFiles.Remove("123/12") && !gameFiles.Remove("123"),
          "virtual directories with remaining files reject removal");
    Check(gameFiles.Remove("123/999") && !gameFiles.Remove("124/999"),
          "empty virtual directories are accepted for the observed account");
    Write(control / L"account.txt", "124");
    const auto callsBeforeSwitch = Read(control / L"trace.txt");
    complete = true;
    Check(!gameFiles.ListChecked("123/12/", files, &complete) && !complete && files.empty() &&
          gameFiles.CheckExists(gamePath) == ICloudProvider::ExistsStatus::Error &&
          !gameFiles.Upload(gamePath, binary.data(), binary.size()) &&
          !gameFiles.Download(gamePath, bytes) && !gameFiles.Remove(gamePath),
          "account switches reject list read write and delete");
    Check(Read(control / L"trace.txt") == callsBeforeSwitch && fs::exists(remote / L"st/12/中文 空格/slot.sav"),
          "account mismatch sends no Cloud request and retains files");
    Write(control / L"account.txt", "123");

    const auto callsBeforeDisabled = Read(control / L"trace.txt");
    Write(control / L"disabled.txt", "1");
    Check(!gameFiles.Upload(gamePath, large.data(), 1) &&
          !gameFiles.Download(gamePath, bytes) && !gameFiles.Remove(gamePath),
          "account-wide Cloud disable rejects transfers and deletion");
    Check(Read(control / L"trace.txt") == callsBeforeDisabled &&
          fs::exists(remote / L"st/12/中文 空格/slot.sav"),
          "Cloud disable sends no Cloud request and retains server files");
    fs::remove(control / L"disabled.txt");

    const auto original = Read(remote / L"st/12/中文 空格/slot.sav");
    Write(control / L"commit_false.txt", "1");
    Check(!gameFiles.Upload(gamePath, large.data(), 1) && Read(remote / L"st/12/中文 空格/slot.sav") == original,
          "uncommitted uploads never report success or replace remote data");
    fs::remove(control / L"commit_false.txt");
    Write(control / L"http_put_status.txt", "503");
    Check(!gameFiles.Upload(gamePath, large.data(), 1) && Read(remote / L"st/12/中文 空格/slot.sav") == original,
          "failed HTTP PUT leaves committed remote bytes intact");
    Write(control / L"http_abort_fail_once.txt", "29");
    bool transferErrorPreserved = false;
    try {
        Steam760Native::Client client(Utf8(steam));
        client.Write("st/12/中文 空格/slot.sav", large.data(), 1);
    } catch (const Steam760Native::Error& error) {
        transferErrorPreserved = std::string(error.what()).find("cloud_http_status_failed") == 0 &&
            std::string(error.what()).find("503") != std::string::npos;
    }
    Check(transferErrorPreserved && Read(remote / L"st/12/中文 空格/slot.sav") == original,
          "abort failure preserves the original HTTP status without reporting an upload success");
    fs::remove(control / L"http_put_status.txt");
    Write(control / L"bad_hash.txt", "1");
    const auto beforeInvalidHash = downloadCalls();
    Check(!gameFiles.Download(gamePath, bytes) && bytes.empty() && downloadCalls() == beforeInvalidHash + 1,
          "download hash mismatch is not retried and cannot expose corrupt bytes");
    fs::remove(control / L"bad_hash.txt");
    Write(control / L"fail_method.txt", "Cloud.GetAppFileChangelist#1");
    complete = true;
    Check(!gameFiles.ListChecked("", files, &complete) && !complete && files.empty() && gameFiles.StorageIdentity().empty(),
          "server listing failure never reports a complete empty result");
    bool listFailed = false, foldersFailed = false;
    try { gameFiles.List("123/12/"); }
    catch (const std::runtime_error& error) { listFailed = std::string(error.what()) == "cloud_request_eresult_2"; }
    try { gameFiles.ListSubfolders("123/"); }
    catch (const std::runtime_error& error) { foldersFailed = std::string(error.what()) == "cloud_request_eresult_2"; }
    Check(listFailed && foldersFailed,
          "legacy file and folder listing propagate server failure instead of successful emptiness");
    fs::remove(control / L"fail_method.txt");
    Check(gameFiles.List("123/999/").empty() && gameFiles.ListSubfolders("123/999/").empty(),
          "confirmed empty file and folder listings remain successful");
    Write(control / L"delete_duplicate_once.txt", "29");
    Check(gameFiles.Remove(gamePath) && gameFiles.Remove(gamePath) &&
          gameFiles.CheckExists(gamePath) == ICloudProvider::ExistsStatus::Missing &&
          fs::exists(remote / L"st/123/keep.sav") && fs::exists(remote / L"screenshots/keep.png") &&
          first.Download(path, bytes) && std::string(bytes.begin(), bytes.end()) == merged,
          "duplicate and repeated file deletion are idempotent and preserve neighboring namespaces");
    Check(originalAppId == Environment(L"SteamAppId") && originalGameId == Environment(L"SteamGameId"),
          "native provider never alters process-wide Steam AppID or GameID");
    gameFiles.Shutdown();
    Check(gameFiles.StorageIdentity().empty(), "shutdown forgets observed account");
    first.Shutdown();
    Check(!first.Download(path, bytes) && !first.IsAuthenticated(), "closed provider refuses new operations");
}

void RunCompressionDownloads(const fs::path& steam) {
    const auto remote = fs::path(Environment(L"FL_CLOUD760_STORAGE_ROOT"));
    Steam760Native::Client client(Utf8(steam));
    for (const auto* name : {"deflated", "stored", "empty", "native-zip"}) {
        const std::string path = std::string("compression/") + name;
        const auto original = Read(remote / path);
        std::vector<uint8_t> bytes;
        Steam760Native::File metadata;
        Check(client.Read(path, bytes, &metadata) &&
              std::string(bytes.begin(), bytes.end()) == original &&
              metadata.size == original.size() && metadata.sha.size() == 20,
              "Steam compression downloads return verified original bytes, including native ZIP saves");
    }
    for (const auto* name : {"not-zip", "truncated", "name", "multiple", "size", "hash", "crc", "encrypted", "oversized"}) {
        const std::string path = std::string("compression/invalid-") + name;
        const std::vector<uint8_t> untouched{1, 2, 3};
        auto bytes = untouched;
        Steam760Native::File metadata{"untouched", 3, 1, untouched};
        bool rejected = false;
        try {
            client.Read(path, bytes, &metadata);
        } catch (const Steam760Native::Error&) {
            rejected = true;
        }
        Check(rejected && bytes == untouched && metadata.name == "untouched" && metadata.sha == untouched,
              "invalid Steam compression cannot expose bytes or replace verified metadata");
    }
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    try {
        if (argc != 3) throw std::runtime_error("Run through steam760_native_protocol_test.py with an isolated fixture");
        Run(fs::absolute(argv[1]), fs::absolute(argv[2]));
        RunCompressionDownloads(fs::absolute(argv[2]));
        std::printf("Steam760 direct native provider: %d checks passed\n", checks);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAILED: %s\n", error.what());
        return 1;
    }
}
