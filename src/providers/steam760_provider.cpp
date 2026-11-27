#define CR_API_EXPORTS
#include "steam760_provider.h"
#include "cr_api.h"
#include "log.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <objbase.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <charconv>
#include <cmath>
#include <string_view>

namespace fs = std::filesystem;

namespace {
constexpr size_t kMaxFileBytes = 64 * 1024 * 1024;

std::string Utf8(const fs::path& path) {
    const auto value = path.u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

fs::path Path(const std::string& value) {
    return fs::path(std::u8string(value.begin(), value.end()));
}

// Separate binary transfers keep JSON below the API's 4 MiB request limit.
struct TransferFile {
    fs::path directory, payload;
    TransferFile() {
        GUID guid{};
        if (FAILED(CoCreateGuid(&guid))) return;
        wchar_t name[64]{};
        StringFromGUID2(guid, name, static_cast<int>(std::size(name)));
        std::error_code error;
        directory = fs::temp_directory_path(error) / (std::wstring(L"CR760-data-") + name);
        if (error || !CreateDirectoryW(directory.c_str(), nullptr)) {
            directory.clear();
            return;
        }
        payload = directory / L"payload.bin";
    }
    ~TransferFile() {
        if (directory.empty()) return;
        DeleteFileW(payload.c_str());
        RemoveDirectoryW(directory.c_str());
    }
};

Json::Value Request(const char* operation, const std::string& path) {
    auto value = Json::Object();
    value.objVal["operation"] = Json::String(operation);
    value.objVal["path"] = Json::String(path);
    return value;
}

bool Id(std::string_view text, uint32_t& value) {
    if (text.empty() || text.front() < '1' || text.front() > '9') return false;
    const auto converted = std::from_chars(text.data(), text.data() + text.size(), value);
    return converted.ec == std::errc{} && converted.ptr == text.data() + text.size();
}

// This is the adapter's logical path contract, not a caller-side Steam rule.
// List prefixes may stop at account/game or end in a directory separator.
bool FilePath(std::string_view path, bool prefix, uint32_t& account,
              std::string* nativeName = nullptr) {
    if (prefix && path.empty()) {
        account = 0;
        return true;
    }
    if (path.empty() || path.find_first_of("\\:") != std::string_view::npos ||
        path.find('\0') != std::string_view::npos) return false;
    if (prefix && path.ends_with('/')) path.remove_suffix(1);
    const auto accountEnd = path.find('/');
    if (!Id(path.substr(0, accountEnd), account)) return false;
    if (accountEnd == std::string_view::npos) return prefix;
    const auto appEnd = path.find('/', accountEnd + 1);
    uint32_t app = 0;
    if (!Id(path.substr(accountEnd + 1, appEnd == std::string_view::npos
            ? path.size() - accountEnd - 1 : appEnd - accountEnd - 1), app) || app == 760)
        return false;
    if (appEnd == std::string_view::npos) return prefix;
    const auto relative = path.substr(appEnd + 1);
    if (relative.empty()) return false;
    for (size_t begin = 0; begin < relative.size();) {
        const auto end = relative.find('/', begin);
        const auto segment = relative.substr(begin, end == std::string_view::npos
            ? relative.size() - begin : end - begin);
        if (segment.empty() || segment == "." || segment == "..") return false;
        if (end == std::string_view::npos) break;
        begin = end + 1;
        if (begin == relative.size()) return false;
    }
    if (nativeName) *nativeName = "st/" + std::to_string(app) + "/" + std::string(relative);
    return true;
}

bool FileRequest(const char* operation, const std::string& path, Json::Value& out) {
    uint32_t account = 0;
    std::string name;
    if (!FilePath(path, false, account, &name)) return false;
    out = Json::Object();
    out.objVal["operation"] = Json::String(operation);
    out.objVal["account_id"] = Json::Number(account);
    out.objVal["name"] = Json::String(name);
    return true;
}

bool FileNumber(const Json::Value& value, uint64_t& out) {
    if (value.type != Json::Type::Number || !std::isfinite(value.numVal) ||
        value.numVal < 0 || value.numVal > 0xffffffff || std::floor(value.numVal) != value.numVal)
        return false;
    out = static_cast<uint64_t>(value.numVal);
    return true;
}

bool InPrefix(const std::string& path, const std::string& prefix) {
    if (prefix.empty()) return true;
    if (prefix.ends_with('/')) return path.starts_with(prefix);
    return path == prefix || path.starts_with(prefix + "/");
}
} // namespace

bool Steam760Provider::Init(const std::string& configPath) {
    try {
        std::ifstream input(Path(configPath), std::ios::binary);
        if (!input) return false;
        const auto config = Json::Parse(std::string(std::istreambuf_iterator<char>(input), {}));
        steamPath_ = config["steam_path"].str();
        helperPath_ = config["steam760_helper_path"].str();
        const auto steam = Path(steamPath_);
        const auto helper = Path(helperPath_);
        if (!steam.is_absolute() || !helper.is_absolute() ||
            !fs::is_regular_file(steam / L"steamclient64.dll") ||
            !fs::is_regular_file(helper)) return false;
        initialized_.store(true);
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

void Steam760Provider::Shutdown() {
    std::lock_guard lock(mutex_);
    initialized_.store(false);
    account_.store(0);
    for (const auto id : operations_) CR_Steam760Release(id);
    operations_.clear();
}

bool Steam760Provider::Run(Json::Value request, Json::Value& result) {
    const auto json = Json::Stringify(request);
    uint64_t id = 0;
    {
        std::lock_guard lock(mutex_);
        if (!initialized_.load() ||
            CR_Steam760Start(steamPath_.c_str(), helperPath_.c_str(), json.data(),
                             static_cast<uint32_t>(json.size()), &id) != CR_STEAM760_PENDING)
            return false;
        operations_.insert(id);
    }
    struct Release {
        Steam760Provider& owner;
        uint64_t id;
        ~Release() {
            std::lock_guard lock(owner.mutex_);
            owner.operations_.erase(id);
            CR_Steam760Release(id);
        }
    } release{*this, id};

    std::vector<char> buffer;
    for (;;) {
        uint32_t required = 0;
        const auto status = CR_Steam760Poll(id, buffer.empty() ? nullptr : buffer.data(),
                                           static_cast<uint32_t>(buffer.size()), &required);
        if (status == CR_STEAM760_PENDING) {
            Sleep(20);
            continue;
        }
        if (status == CR_STEAM760_BUFFER_TOO_SMALL) {
            if (required == 0 || required > 64 * 1024 * 1024) return false;
            buffer.resize(required);
            continue;
        }
        if (status != CR_STEAM760_READY || required == 0 || required > buffer.size())
            return false;
        result = Json::Parse(std::string(buffer.data(), required - 1));
        if (result["app_id"].integer() != 760 || !result["ok"].boolean()) {
            LOG("[Steam760Provider] %s failed: %s", request["operation"].str().c_str(),
                result["error"].str().c_str());
            return false;
        }
        if (view_ == CloudProviderView::Files) {
            if (result["operation"].type != Json::Type::String ||
                result["operation"].str() != request["operation"].str()) return false;
            if (request["account_id"].type == Json::Type::Number &&
                result["account_id"].str() != std::to_string(request["account_id"].integer()))
                return false;
        }
        return true;
    }
}

bool Steam760Provider::Upload(const std::string& path, const uint8_t* data, size_t len) {
    if (len > kMaxFileBytes) return false;
    Json::Value request;
    if (view_ == CloudProviderView::Files) {
        if (!FileRequest("file-write", path, request)) return false;
    } else request = Request("storage-write", path);
    TransferFile transfer;
    if (transfer.payload.empty()) return false;
    std::ofstream output(transfer.payload, std::ios::binary | std::ios::trunc);
    if (len) output.write(reinterpret_cast<const char*>(data), len);
    output.close();
    if (!output) return false;
    request.objVal["local_file"] = Json::String(Utf8(transfer.payload));
    Json::Value result;
    return Run(std::move(request), result) &&
        (view_ == CloudProviderView::Repository ||
         (result["size"].type == Json::Type::Number &&
          result["size"].integer() == static_cast<int64_t>(len)));
}

bool Steam760Provider::Download(const std::string& path, std::vector<uint8_t>& outData) {
    outData.clear();
    Json::Value request;
    if (view_ == CloudProviderView::Files) {
        if (!FileRequest("file-read", path, request)) return false;
    } else request = Request("storage-read", path);
    TransferFile transfer;
    if (transfer.payload.empty()) return false;
    request.objVal["local_file"] = Json::String(Utf8(transfer.payload));
    Json::Value result;
    if (!Run(std::move(request), result) || result["size"].type != Json::Type::Number)
        return false;
    std::ifstream input(transfer.payload, std::ios::binary | std::ios::ate);
    if (!input || input.tellg() < 0 || static_cast<uint64_t>(input.tellg()) > kMaxFileBytes)
        return false;
    std::vector<uint8_t> bytes(static_cast<size_t>(input.tellg()));
    input.seekg(0);
    if (!bytes.empty()) input.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
    if (!input || result["size"].integer() != static_cast<int64_t>(bytes.size())) return false;
    outData = std::move(bytes);
    return true;
}

bool Steam760Provider::Remove(const std::string& path) {
    Json::Value request;
    if (view_ == CloudProviderView::Files) {
        if (!FileRequest("file-delete", path, request)) {
            // A flat store has virtual account/game directories. After callers
            // remove their files, accepting the empty directory needs no native
            // FileDelete, but still verifies the current account and inventory.
            uint32_t account = 0;
            if (path.empty() || path.ends_with('/') || !FilePath(path, true, account))
                return false;
            std::vector<FileInfo> files;
            return ListFiles(path, files, nullptr) && files.empty();
        }
    } else request = Request("storage-delete", path);
    Json::Value result;
    return Run(std::move(request), result) &&
        (view_ == CloudProviderView::Repository ||
         (result["accepted"].type == Json::Type::Bool && result["accepted"].boolean()));
}

ICloudProvider::ExistsStatus Steam760Provider::CheckExists(const std::string& path) {
    if (view_ == CloudProviderView::Files) {
        uint32_t account = 0;
        if (!FilePath(path, false, account)) return ExistsStatus::Error;
        std::vector<FileInfo> files;
        if (!ListFiles(path, files, nullptr)) return ExistsStatus::Error;
        return std::any_of(files.begin(), files.end(), [&](const auto& file) {
            return file.path == path;
        }) ? ExistsStatus::Exists : ExistsStatus::Missing;
    }
    Json::Value result;
    if (!Run(Request("storage-exists", path), result) || result["exists"].type != Json::Type::Bool)
        return ExistsStatus::Error;
    return result["exists"].boolean() ? ExistsStatus::Exists : ExistsStatus::Missing;
}

std::vector<ICloudProvider::FileInfo> Steam760Provider::List(const std::string& prefix) {
    std::vector<FileInfo> files;
    ListChecked(prefix, files);
    return files;
}

bool Steam760Provider::ListChecked(const std::string& prefix, std::vector<FileInfo>& outFiles,
                                  bool* outComplete) {
    outFiles.clear();
    if (outComplete) *outComplete = false;
    if (view_ == CloudProviderView::Files) return ListFiles(prefix, outFiles, outComplete);
    Json::Value result;
    if (!Run(Request("storage-list", prefix), result) ||
        result["files"].type != Json::Type::Array) return false;
    std::vector<FileInfo> files;
    for (const auto& value : result["files"].arrVal) {
        if (value["path"].type != Json::Type::String || value["size"].type != Json::Type::Number ||
            value["size"].integer() < 0 || value["timestamp"].integer() < 0 ||
            !value["path"].str().starts_with(prefix)) return false;
        FileInfo file;
        file.path = value["path"].str();
        file.size = static_cast<uint64_t>(value["size"].integer());
        file.modifiedTime = static_cast<uint64_t>(value["timestamp"].integer());
        files.push_back(std::move(file));
    }
    outFiles = std::move(files);
    if (outComplete) *outComplete = true;
    return true;
}

bool Steam760Provider::ListFiles(const std::string& prefix, std::vector<FileInfo>& outFiles,
                                bool* outComplete) {
    account_.store(0);
    outFiles.clear();
    if (outComplete) *outComplete = false;
    uint32_t expectedAccount = 0;
    if (!FilePath(prefix, true, expectedAccount)) return false;
    auto request = Json::Object();
    request.objVal["operation"] = Json::String("list");
    Json::Value result;
    if (!Run(std::move(request), result) ||
        result["inventory"].str() != "steam_known_files" ||
        result["account_id"].type != Json::Type::String ||
        result["files"].type != Json::Type::Array) return false;
    const auto accountText = result["account_id"].str();
    uint32_t account = 0;
    if (!Id(accountText, account) || (expectedAccount && expectedAccount != account)) return false;
    std::vector<FileInfo> files;
    std::unordered_set<std::string> seen;
    for (const auto& value : result["files"].arrVal) {
        if (value["name"].type != Json::Type::String) return false;
        const auto name = value["name"].str();
        if (name.starts_with("st\\")) return false;
        if (!name.starts_with("st/")) continue;
        const auto logical = accountText + "/" + name.substr(3);
        uint32_t fileAccount = 0;
        uint64_t size = 0, timestamp = 0;
        if (!FilePath(logical, false, fileAccount) ||
            !FileNumber(value["size"], size) || !FileNumber(value["timestamp"], timestamp) ||
            value["persisted"].type != Json::Type::Bool || !seen.insert(logical).second)
            return false;
        if (!InPrefix(logical, prefix)) continue;
        FileInfo file;
        file.path = logical;
        file.size = size;
        file.modifiedTime = timestamp;
        files.push_back(std::move(file));
    }
    std::sort(files.begin(), files.end(), [](const auto& left, const auto& right) {
        return left.path < right.path;
    });
    outFiles = std::move(files);
    account_.store(account);
    if (outComplete) *outComplete = true;
    return true;
}
