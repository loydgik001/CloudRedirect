#include "cloud_provider.h"
#include "cloud_provider_base.h"
#include "cloud_storage.h"
#include "file_util.h"
#include "json.h"
#include "log.h"
#include "local_disk_provider.h"
#include "google_drive_provider.h"
#include "onedrive_provider.h"
#include "s3_provider.h"
#include "r2_provider.h"
#include "webdav_provider.h"
#ifdef _WIN32
#include "steam760_provider.h"
#endif

#include <cctype>
#include <filesystem>
#include <fstream>

// Factory implementation (declared in cloud_provider.h)
std::unique_ptr<ICloudProvider> CreateCloudProvider(const std::string& name,
                                                 CloudProviderView view) {
    // case-insensitive compare
    std::string lower = name;
    for (auto& c : lower) c = (char)tolower((unsigned char)c);

    if (lower == "local" || lower == "folder") {
        return std::make_unique<LocalDiskProvider>();
    }
#ifdef _WIN32
    if (lower == "steam760") return std::make_unique<Steam760Provider>(view);
#endif
    // R2 and generic S3 use static access-key credentials with per-request
    // SigV4 signing, not OAuth token refresh, so they need no auth-failure
    // callback. R2 is the Cloudflare-specialized subclass of S3Provider.
    if (lower == "r2") {
        return std::make_unique<R2Provider>();
    }
    if (lower == "s3") {
        return std::make_unique<S3Provider>();
    }
    // WebDAV 用配置文件里的 URL + 账号密码直连，不涉及 OAuth 刷新回调。
    if (lower == "webdav" || lower == "dav") {
        return std::make_unique<WebDavProvider>();
    }
    // Wire the auth-failure callback at construction so CloudProviderBase
    // doesn't reverse-depend on CloudStorage.
    auto wireAuthCallback = [](std::unique_ptr<CloudProviderBase> p)
        -> std::unique_ptr<ICloudProvider> {
        p->SetAuthFailureCallback(&CloudStorage::NotifyAuthFailure);
        return p;
    };
    if (lower == "gdrive") {
        return wireAuthCallback(std::make_unique<GoogleDriveProvider>());
    }
    if (lower == "onedrive") {
        return wireAuthCallback(std::make_unique<OneDriveProvider>());
    }
    LOG("[CloudStorage] CreateCloudProvider: unknown provider '%s'", name.c_str());
    return nullptr;
}

// 约定文件名：配置里没有显式登记该 provider 的路径时按此落点，和 UI 写入的默认名一致
static std::string ConventionTokenFile(const std::string& providerKey) {
    if (providerKey == "r2")     return "r2_credentials.json";
    if (providerKey == "s3")     return "s3_credentials.json";
    if (providerKey == "webdav" || providerKey == "dav")
        return "webdav_credentials.json";
#ifdef _WIN32
    if (providerKey == "gdrive")   return "google_tokens.json";
    if (providerKey == "onedrive") return "onedrive_tokens.json";
#endif
    return "tokens_" + providerKey + ".json";
}

// 凭据文件是否可用：既要是普通文件，也得真的能打开来读。
// 只判断存在性不够，权限受限时后面 Init 一样会失败，这里提前判掉好走回退。
static bool IsReadableFile(const std::string& path) {
    if (path.empty()) return false;
    const auto fsPath = FileUtil::Utf8ToPath(path);
    std::error_code ec;
    if (!std::filesystem::is_regular_file(fsPath, ec) || ec) return false;
    std::ifstream probe(fsPath, std::ios::binary);
    return probe.good();
}

std::string ResolveProviderTokenPath(const std::string& configDir,
                                     const std::string& configJson,
                                     const std::string& provider) {
    // Provider 名按大小写不敏感处理：CLI/宿主可能传 "WebDAV"，
    // 而配置文件里的 provider 与 token_paths 键统一写小写。
    std::string p = provider;
    for (auto& c : p) c = (char)tolower((unsigned char)c);

    // Steam760 uses the logged-in Steam user rather than a credential file.
    if (p == "steam760") return configDir + "config.json";

    const std::string conventionPath = configDir + ConventionTokenFile(p);

    // 配置里登记的可能是上一台机器或另一个 Windows 账号的绝对路径，
    // 换环境后该文件就不存在了。若直接采信，后面 Init 必然失败并退回纯本地模式，
    // 用户看到的现象是云存档一直传不上去。所以这里只认真正能读到的路径，
    // 其余一律回到当前用户的配置目录。
    auto pickRegistered = [&](const std::string& candidate, const char* source) -> bool {
        if (IsReadableFile(candidate)) return true;
        LOG("[CloudStorage] Ignoring stale token path from %s (%s); falling back to %s",
            source, candidate.c_str(), conventionPath.c_str());
        return false;
    };

    if (!configJson.empty()) {
        Json::Value root = Json::Parse(configJson);
        if (root.type == Json::Type::Object) {
            // 1) Per-provider registry (survives provider switches).
            // 键可能写成原样或小写，两种都查一遍。
            const Json::Value& paths = root["token_paths"];
            if (root.has("token_paths") && paths.type == Json::Type::Object) {
                for (const std::string& key : {provider, p}) {
                    if (!paths.has(key) || paths[key].type != Json::Type::String ||
                        paths[key].str().empty())
                        continue;
                    // 命中即定论：能用就返回，不能用也直接走约定落点，
                    // 不再往下比较 token_path，避免两个键指向不同旧路径时反复横跳。
                    const std::string candidate = paths[key].str();
                    return pickRegistered(candidate, "token_paths") ? candidate : conventionPath;
                }
            }
            // 2) Active provider's token_path (legacy / single-provider path).
            std::string active = root["provider"].str();
            for (auto& c : active) c = (char)tolower((unsigned char)c);
            if (root.has("provider") && active == p &&
                root.has("token_path") && root["token_path"].type == Json::Type::String &&
                !root["token_path"].str().empty()) {
                const std::string candidate = root["token_path"].str();
                return pickRegistered(candidate, "token_path") ? candidate : conventionPath;
            }
        }
    }

    // 3) Convention-based fallback. Must match the exact default filenames the
    //    UI writes so a first run works before Settings has persisted an
    //    explicit token_paths entry. Windows and Linux use different names.
    return conventionPath;
}
