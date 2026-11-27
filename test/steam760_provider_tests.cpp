#include "steam760_provider.h"
#include "stats_store.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>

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
fs::path Path(const std::string& value) {
    return fs::path(std::u8string(value.begin(), value.end()));
}
std::string Read(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), {}};
}
void Write(const fs::path& path, const std::string& data) {
    fs::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(data.data(), data.size());
}
int Helper(int argc, wchar_t** argv) {
    fs::path steam, requestFile, resultFile;
    for (int index = 1; index + 1 < argc; index += 2) {
        const std::wstring option = argv[index];
        if (option == L"--steam-path") steam = argv[index + 1];
        else if (option == L"--request-file") requestFile = argv[index + 1];
        else if (option == L"--result-file") resultFile = argv[index + 1];
    }
    const auto request = Json::Parse(Read(requestFile));
    const auto operation = request["operation"].str();
    const auto path = request["path"].str();
    const auto remote = steam / L"remote";
    const auto metadata = remote / L"cr";
    const auto file = metadata / Path(path);
    {
        std::ofstream calls(steam / L"calls.txt", std::ios::binary | std::ios::app);
        calls << operation << '\n';
    }
    auto result = Json::Parse("{\"ok\":true,\"app_id\":760}");
    if (operation == "list") {
        if (fs::exists(steam / L"inventory.json")) {
            Write(resultFile, Read(steam / L"inventory.json"));
            return 0;
        }
        auto files = Json::Array();
        for (const auto& item : fs::recursive_directory_iterator(remote)) {
            if (!item.is_regular_file()) continue;
            auto name = Utf8(fs::relative(item.path(), remote));
            for (auto& c : name) if (c == '\\') c = '/';
            auto value = Json::Object();
            value.objVal["name"] = Json::String(name);
            value.objVal["size"] = Json::Number(static_cast<double>(item.file_size()));
            value.objVal["timestamp"] = Json::Number(200);
            value.objVal["persisted"] = Json::Parse("true");
            files.arrVal.push_back(std::move(value));
        }
        result.objVal["operation"] = Json::String(operation);
        result.objVal["account_id"] = Json::String(
            fs::exists(steam / L"account.txt") ? Read(steam / L"account.txt") : "123");
        result.objVal["inventory"] = Json::String("steam_known_files");
        result.objVal["files"] = std::move(files);
    } else if (operation.starts_with("file-")) {
        const auto account = fs::exists(steam / L"account.txt")
            ? Read(steam / L"account.txt") : "123";
        result.objVal["operation"] = Json::String(operation);
        result.objVal["account_id"] = Json::String(std::to_string(request["account_id"].integer()));
        const auto target = remote / Path(request["name"].str());
        if (std::to_string(request["account_id"].integer()) != account) {
            result.objVal["ok"] = Json::Parse("false");
            result.objVal["error"] = Json::String("account_mismatch");
        } else if (operation == "file-write") {
            const auto bytes = Read(Path(request["local_file"].str()));
            Write(target, bytes);
            result.objVal["size"] = Json::Number(static_cast<double>(bytes.size()));
        } else if (operation == "file-read") {
            if (!fs::exists(target)) {
                result.objVal["ok"] = Json::Parse("false");
                result.objVal["error"] = Json::String("file_not_found");
            } else {
                const auto bytes = Read(target);
                Write(Path(request["local_file"].str()), bytes);
                result.objVal["size"] = Json::Number(static_cast<double>(bytes.size()));
            }
        } else if (operation == "file-delete") {
            fs::remove(target);
            result.objVal["accepted"] = Json::Parse("true");
        }
    } else if (path.ends_with("rejected.json")) {
        result = Json::Parse("{\"ok\":false,\"app_id\":760,\"error\":\"fixture_write_failed\"}");
    } else if (operation == "storage-write") {
        Write(file, Read(Path(request["local_file"].str())));
    } else if (operation == "storage-read") {
        if (fs::exists(file)) {
            const auto data = Read(file);
            Write(Path(request["local_file"].str()), data);
            result.objVal["size"] = Json::Number(static_cast<double>(data.size()));
        } else result = Json::Parse("{\"ok\":false,\"app_id\":760,\"error\":\"file_not_found\"}");
    } else if (operation == "storage-exists") {
        result.objVal["exists"] = Json::Parse(fs::exists(file) ? "true" : "false");
    } else if (operation == "storage-delete") {
        fs::remove(file);
    } else if (operation == "storage-list") {
        auto files = Json::Array();
        for (const auto& item : fs::recursive_directory_iterator(metadata)) {
            if (!item.is_regular_file()) continue;
            const auto relative = Utf8(fs::relative(item.path(), metadata));
            std::string normalized = relative;
            for (auto& c : normalized) if (c == '\\') c = '/';
            if (!normalized.starts_with(path)) continue;
            auto value = Json::Object();
            value.objVal["path"] = Json::String(normalized);
            value.objVal["size"] = Json::Number(static_cast<double>(item.file_size()));
            value.objVal["timestamp"] = Json::Number(100);
            files.arrVal.push_back(std::move(value));
        }
        result.objVal["files"] = std::move(files);
    }
    Write(resultFile, Json::Stringify(result));
    return 0;
}

void Run() {
    const auto temp = fs::temp_directory_path();
    const auto root = temp / (L"CR760 provider 中文 " + std::to_wstring(GetCurrentProcessId()));
    Check(!fs::exists(root), "fixture owns a fresh storage directory");
    fs::create_directory(root);
    struct Cleanup {
        fs::path root, temp;
        ~Cleanup() {
            // Remove only the exact fresh fixture directory under system temp.
            if (root.parent_path() == temp && root.filename().native().starts_with(L"CR760 provider ")) {
                std::error_code error;
                fs::remove_all(root, error);
            }
        }
    } cleanup{root, temp};
    wchar_t executable[32768]{};
    Check(GetModuleFileNameW(nullptr, executable, 32768) != 0, "locate helper fixture");
    const auto steam = root / L"Steam 安装", configPath = root / L"配置" / L"config.json";
    Write(steam / L"steamclient64.dll", "fixture");
    fs::create_directory(steam / L"remote");
    auto config = Json::Object();
    config.objVal["steam_path"] = Json::String(Utf8(steam));
    config.objVal["steam760_helper_path"] = Json::String(Utf8(fs::path(executable)));
    Write(configPath, Json::Stringify(config));

    Steam760Provider first, second;
    Check(first.Init(Utf8(configPath)) && second.Init(Utf8(configPath)), "independent providers use explicit host paths");
    const std::string a = R"({"stats":[{"id":9,"value":1,"merge":1}],"achievements":[{"stat_id":9,"bits":1,"unlock_times":[100]}],"playtime":{"per_device":{"PC-A":{"windows":10}}}})";
    const std::string b = R"({"stats":[{"id":9,"value":2,"merge":1}],"achievements":[{"stat_id":9,"bits":2,"unlock_times":[0,200]}],"playtime":{"per_device":{"PC-B":{"windows":20}}}})";
    const std::string path = "123/0/stats.json";
    Check(first.Upload(path, reinterpret_cast<const uint8_t*>(a.data()), a.size()), "first device publishes metadata");
    std::vector<uint8_t> bytes;
    Check(second.Download(path, bytes) && std::string(bytes.begin(), bytes.end()) == a, "second device reads the same metadata blob");
    const auto merged = StatsStore::MergeAppStatsJson(std::string(bytes.begin(), bytes.end()), b);
    const auto stats = Json::Parse(merged);
    Check(stats["achievements"][size_t{0}]["bits"].integer() == 3 &&
          stats["achievements"][size_t{0}]["unlock_times"][size_t{0}].integer() == 100 &&
          stats["achievements"][size_t{0}]["unlock_times"][size_t{1}].integer() == 200,
          "actual native merge retains both devices' achievements");
    Check(stats["playtime"]["minutes_forever"].integer() == 30,
          "actual native merge unions per-device playtime contributions");
    Check(second.Upload(path, reinterpret_cast<const uint8_t*>(merged.data()), merged.size()) &&
          first.Download(path, bytes) && std::string(bytes.begin(), bytes.end()) == merged,
          "merged metadata survives a fresh helper round trip");
    const auto again = StatsStore::MergeAppStatsJson(merged, b);
    Check(Json::Parse(again)["playtime"]["minutes_forever"].integer() == 30,
          "retried device data does not double-count playtime");
    const std::vector<uint8_t> large(5 * 1024 * 1024, 0xa5);
    Check(first.Upload("123/0/large.bin", large.data(), large.size()) &&
          second.Download("123/0/large.bin", bytes) && bytes == large,
          "binary payloads exceeding request JSON limit round trip exactly");
    Check(first.CheckExists(path) == ICloudProvider::ExistsStatus::Exists &&
          first.CheckExists("123/0/absent.json") == ICloudProvider::ExistsStatus::Missing,
          "provider distinguishes missing keys from existing ones");
    Check(!first.Upload("123/0/rejected.json", large.data(), 1) &&
          first.CheckExists("123/0/rejected.json") == ICloudProvider::ExistsStatus::Error,
          "helper errors propagate through cloud provider methods");
    std::vector<ICloudProvider::FileInfo> files;
    bool complete = false;
    Check(first.ListChecked("123/0/", files, &complete) && complete && files.size() == 2,
          "provider listings retain logical cloud paths and completeness");
    Check(first.Remove("123/0/large.bin") &&
          second.CheckExists("123/0/large.bin") == ICloudProvider::ExistsStatus::Missing,
          "provider removal is visible to other sessions");

    Steam760Provider gameFiles(CloudProviderView::Files);
    Check(gameFiles.Init(Utf8(configPath)) && gameFiles.RequiresSteamSession() &&
          std::string(gameFiles.FileLayout()) == "files" &&
          std::string(first.FileLayout()) == "repository",
          "native provider exposes its session requirement and selected view");
    const std::vector<uint8_t> binary{0, 255, 1, 128, 0, 10};
    const std::string gamePath = "123/12/中文 空格/slot.sav";
    Check(gameFiles.Upload(gamePath, binary.data(), binary.size()) &&
          gameFiles.Download(gamePath, bytes) && bytes == binary,
          "file view round trips binary data through the generic provider methods");
    Check(Read(steam / L"remote" / L"st" / L"12" / L"中文 空格" / L"slot.sav") ==
          std::string(binary.begin(), binary.end()) &&
          !fs::exists(steam / L"remote" / L"cr" / L"123" / L"12"),
          "logical account paths map to the SteamTools st namespace");
    Check(gameFiles.Upload("123/123/keep.sav", binary.data(), binary.size()) &&
          gameFiles.Upload("123/12/empty.sav", nullptr, 0) &&
          gameFiles.Download("123/12/empty.sav", bytes) && bytes.empty(),
          "file view retains empty files and adjacent AppIDs");
    Write(steam / L"remote" / L"screenshots" / L"keep.png", "screenshot");
    Write(steam / L"remote" / L"cr" / L"124" / L"0" / L"stats.json", "other account");
    Write(steam / L"remote" / L"legacy-name", "legacy");
    complete = false;
    Check(gameFiles.ListChecked("", files, &complete) && complete && files.size() == 3 &&
          files[0].path.starts_with("123/") && files[1].path.starts_with("123/") &&
          files[2].path.starts_with("123/"),
          "file inventory isolates game files from metadata screenshots and other names");
    Check(gameFiles.ListChecked("123/12", files, &complete) && complete && files.size() == 2 &&
          std::all_of(files.begin(), files.end(), [](const auto& file) {
              return file.path.starts_with("123/12/");
          }), "game prefix 12 never enumerates AppID 123");
    Check(gameFiles.ListSubfolders("123/") == std::vector<std::string>({"12", "123"}),
          "the shared subfolder interface sees logical account game directories");
    Check(gameFiles.CheckExists(gamePath) == ICloudProvider::ExistsStatus::Exists &&
          gameFiles.CheckExists("123/12/missing.sav") == ICloudProvider::ExistsStatus::Missing,
          "file existence uses the bound native inventory");
    Check(gameFiles.Upload("123/12/large.bin", large.data(), large.size()) &&
          gameFiles.Download("123/12/large.bin", bytes) && bytes == large,
          "file payloads also exceed the JSON request limit without base64 transport");
    Check(!gameFiles.Upload("123/12/too-large.bin", binary.data(), 64 * 1024 * 1024 + 1),
          "oversized uploads stop before reading the supplied pointer or starting a helper");

    const auto callsBeforeInvalid = Read(steam / L"calls.txt");
    for (const auto& invalid : std::vector<std::string>{
        "", "123/0/a", "123/760/a", "123/012/a", "0123/12/a",
        "123/4294967296/a", "/123/12/a", "123/12/../a", "123/12/./a",
        "123/12/a/", "123/12//a", "123/12/a\\b", "123/12/a:b",
        "123/12/" + std::string("a\0b", 3),
    }) {
        Check(!gameFiles.Upload(invalid, binary.data(), binary.size()) &&
              !gameFiles.Download(invalid, bytes) && !gameFiles.Remove(invalid) &&
              gameFiles.CheckExists(invalid) == ICloudProvider::ExistsStatus::Error,
              "invalid logical paths are rejected by the provider adapter");
    }
    Check(Read(steam / L"calls.txt") == callsBeforeInvalid,
          "invalid paths never start the helper");
    Check(!gameFiles.Remove("123/12") && !gameFiles.Remove("123"),
          "virtual account and game directories cannot hide remaining files");
    Check(gameFiles.Remove("123/999") && !gameFiles.Remove("124/999"),
          "empty virtual directories are accepted only for the current account");
    Write(steam / L"account.txt", "124");
    complete = true;
    Check(!gameFiles.ListChecked("123/12/", files, &complete) && !complete && files.empty() &&
          gameFiles.CheckExists(gamePath) == ICloudProvider::ExistsStatus::Error &&
          !gameFiles.Upload(gamePath, binary.data(), binary.size()) &&
          !gameFiles.Download(gamePath, bytes) && !gameFiles.Remove(gamePath),
          "Steam account changes cannot list read replace or delete the captured target");
    Check(fs::exists(steam / L"remote" / L"st" / L"12" / L"中文 空格" / L"slot.sav"),
          "an account change leaves the original game file intact");
    Write(steam / L"account.txt", "123");
    Check(gameFiles.Remove(gamePath) && gameFiles.Remove(gamePath) &&
          gameFiles.CheckExists(gamePath) == ICloudProvider::ExistsStatus::Missing &&
          fs::exists(steam / L"remote" / L"st" / L"123" / L"keep.sav") &&
          fs::exists(steam / L"remote" / L"screenshots" / L"keep.png") &&
          first.Download(path, bytes) && std::string(bytes.begin(), bytes.end()) == merged,
          "file deletes are idempotently accepted and preserve neighboring namespaces");

    Write(steam / L"inventory.json", R"({"ok":true,"app_id":760,"operation":"list","account_id":"123","inventory":"steam_known_files","files":[]})");
    Check(gameFiles.ListChecked("", files, &complete) && complete && files.empty() &&
          gameFiles.StorageIdentity() == "123",
          "an empty complete inventory still identifies the bound account");
    for (const auto& invalidInventory : {
        R"({"ok":true,"app_id":760,"operation":"list","account_id":"0","inventory":"steam_known_files","files":[]})",
        R"({"ok":true,"app_id":760,"operation":"list","account_id":"123","inventory":"partial","files":[]})",
        R"({"ok":false,"app_id":760,"operation":"list","error":"list_failed"})",
        R"({"ok":true,"app_id":760,"operation":"list","account_id":"123","inventory":"steam_known_files","files":[{"name":"st/12/../escape","size":0,"timestamp":0,"persisted":true}]})",
        R"({"ok":true,"app_id":760,"operation":"list","account_id":"123","inventory":"steam_known_files","files":[{"name":"st/12/a","size":0,"timestamp":0,"persisted":true},{"name":"st/12/a","size":0,"timestamp":0,"persisted":true}]})",
    }) {
        Write(steam / L"inventory.json", invalidInventory);
        complete = true;
        Check(!gameFiles.ListChecked("", files, &complete) && !complete && files.empty() &&
              gameFiles.StorageIdentity().empty(),
              "failed malformed and duplicate inventories never report successful completeness");
    }
    fs::remove(steam / L"inventory.json");
    gameFiles.Shutdown();
    Check(gameFiles.StorageIdentity().empty(), "shutdown forgets the session identity");
    first.Shutdown();
    Check(!first.Download(path, bytes) && !first.IsAuthenticated(), "closed provider refuses further work");
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    try {
        if (argc > 1) return Helper(argc, argv);
        Run();
        std::printf("Steam760 provider views: %d checks passed\n", checks);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAILED: %s\n", error.what());
        return 1;
    }
}
