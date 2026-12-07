#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <winhttp.h>

#include "cloud_storage.h"
#include "http_server.h"
#include "miniz.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
namespace {
using Bytes = std::vector<uint8_t>;
std::atomic<int> checks{0};
std::atomic<int> cloudReads{0};

void Check(bool value, const char* description) {
    ++checks;
    if (!value) throw std::runtime_error(description);
}

std::string Utf8(const fs::path& path) {
    const auto value = path.u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

void Seed(const fs::path& path, std::chrono::minutes age = std::chrono::minutes(0)) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary | std::ios::trunc) << "cached fixture";
    fs::last_write_time(path, fs::file_time_type::clock::now() - age);
}

Bytes Request(uint16_t port, const wchar_t* method, const std::string& path,
              const Bytes& body = {}, DWORD expectedStatus = 200) {
    const std::wstring target(path.begin(), path.end());
    const auto session = WinHttpOpen(L"CloudRedirect-download-cache-test", WINHTTP_ACCESS_TYPE_NO_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    const auto connection = WinHttpConnect(session, L"127.0.0.1", port, 0);
    const auto request = WinHttpOpenRequest(connection, method, target.c_str(), nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
    Check(session && connection && request, "local cache HTTP request opens");
    WinHttpSetTimeouts(request, 3000, 3000, 5000, 5000);
    const bool sent = WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
        body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<uint8_t*>(body.data()),
        static_cast<DWORD>(body.size()), static_cast<DWORD>(body.size()), 0) &&
        WinHttpReceiveResponse(request, nullptr);
    DWORD status = 0, length = sizeof(status);
    if (sent) WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX, &status, &length, WINHTTP_NO_HEADER_INDEX);
    Bytes bytes;
    bool readOk = sent;
    while (readOk) {
        uint8_t buffer[4096];
        DWORD read = 0;
        readOk = WinHttpReadData(request, buffer, sizeof(buffer), &read) != FALSE;
        if (!readOk || !read) break;
        bytes.insert(bytes.end(), buffer, buffer + read);
    }
    WinHttpCloseHandle(request);
    WinHttpCloseHandle(connection);
    WinHttpCloseHandle(session);
    Check(sent && readOk && status == expectedStatus, "local transfer request returns complete expected response");
    return bytes;
}

fs::path PayloadPath(const fs::path& root, const HttpServer::Transfer& transfer) {
    return root / ".transfers" / fs::path(transfer.handle);
}

void CacheLifetime(const fs::path& root) {
    Check(HttpServer::Start(Utf8(root), 123), "local HTTP server starts");
    const auto expiredTransfer = HttpServer::PublishDownload("expired fixture", {1}, std::chrono::minutes(15));
    const auto freshTransfer = HttpServer::PublishDownload("fresh fixture", {2}, std::chrono::minutes(15));
    Check(expiredTransfer && freshTransfer, "download lifetimes are persisted");
    const auto expired = PayloadPath(root, *expiredTransfer);
    const auto fresh = PayloadPath(root, *freshTransfer);
    fs::last_write_time(expired, fs::file_time_type::clock::now() - std::chrono::minutes(60));
    const std::vector<fs::path> preserved{
        root / "123/12/remote/save.sav",
        root / ".transfers/uploads/stale.payload",
        root / ".transfers/downloads/900/not-hex.payload",
        root / ".transfers/downloads/900/abcdef.payload.txt",
        root / ".transfers/downloads/not-a-lifetime/abcdef.payload",
    };
    for (const auto& path : preserved) Seed(path, std::chrono::minutes(60));
    const auto linkTarget = root / "link-target.sav";
    const auto link = fresh.parent_path() / "abcd.payload";
    Seed(linkTarget, std::chrono::minutes(60));
    std::error_code linkError;
    fs::create_symlink(linkTarget, link, linkError);

    const auto linkedDirectory = root / ".transfers/downloads/100";
    const auto linkedDirectoryTarget = root / "linked-cache-target";
    const auto linkedPayload = linkedDirectoryTarget / "abcd.payload";
    Seed(linkedPayload, std::chrono::minutes(60));
    std::error_code directoryLinkError;
    fs::create_directory_symlink(linkedDirectoryTarget, linkedDirectory, directoryLinkError);

    HttpServer::Stop();
    Check(HttpServer::Start(Utf8(root), 123), "local HTTP server restarts with persisted downloads");
    Check(!fs::exists(expired), "startup reclaims expired download left by an interrupted process");
    Check(fs::is_regular_file(fresh), "startup retains download inside retry window");
    for (const auto& path : preserved)
        Check(fs::is_regular_file(path), "cleanup preserves real saves, uploads and unrelated paths");
    Check(fs::is_regular_file(linkTarget), "cleanup leaves link target intact");
    if (!linkError) Check(fs::is_symlink(link), "cleanup skips symbolic links with matching download names");
    Check(fs::is_regular_file(linkedPayload), "cleanup leaves linked cache directories untouched");
    if (!directoryLinkError) Check(fs::is_symlink(linkedDirectory), "cleanup preserves directory links");
    Check(Request(HttpServer::GetPort(), L"GET", freshTransfer->path) == Bytes{2},
        "download remains available after a server restart");

    const Bytes first{0, 1, 2, 0xff, 3};
    const Bytes second{4, 5, 0, 6};
    const auto previous = HttpServer::PublishDownload("previous fixture", first, std::chrono::minutes(15));
    Check(previous.has_value(), "first downloaded version is cached");
    const auto previousPath = PayloadPath(root, *previous);
    fs::last_write_time(previousPath, fs::file_time_type::clock::now() - std::chrono::minutes(60));
    const auto next = HttpServer::PublishDownload("next fixture", second, std::chrono::minutes(15));
    Check(next.has_value(), "next downloaded version is cached");
    Check(!fs::exists(previousPath), "new download reclaims expired earlier versions while server runs");
    Check(Request(HttpServer::GetPort(), L"GET", next->path) == second,
        "cleanup preserves the exact new download contents");

    const auto retryPath = PayloadPath(root, *next);
    fs::last_write_time(retryPath, fs::file_time_type::clock::now() - std::chrono::minutes(10));
    Check(Request(HttpServer::GetPort(), L"GET", next->path) == second, "game reads download through local HTTP");
    Check(Request(HttpServer::GetPort(), L"GET", next->path) == second,
        "game retries the same HTTP URL without a new download RPC");
    Check(fs::file_time_type::clock::now() - fs::last_write_time(retryPath) < std::chrono::minutes(1),
        "successful HTTP reads refresh the download retry window");

    fs::last_write_time(retryPath, fs::file_time_type::clock::now() - std::chrono::minutes(60));
    const auto rewritten = HttpServer::PublishDownload("next fixture", first, std::chrono::minutes(15));
    Check(rewritten && rewritten->handle == next->handle && rewritten->path == next->path,
        "the same opaque key reuses its payload and retry URL");
    Check(Request(HttpServer::GetPort(), L"GET", next->path) == first &&
        fs::file_time_type::clock::now() - fs::last_write_time(retryPath) < std::chrono::minutes(1),
        "rewriting a cache entry refreshes its lifetime and retains new bytes");

    std::atomic<bool> concurrentReads{true};
    std::vector<std::thread> readers;
    for (int i = 0; i < 3; ++i) {
        readers.emplace_back([&] {
            try {
                for (int j = 0; j < 4; ++j) {
                    const auto bytes = Request(HttpServer::GetPort(), L"GET", next->path);
                    if (bytes != first && bytes != second) concurrentReads.store(false);
                }
            } catch (const std::exception&) {
                concurrentReads.store(false);
            }
        });
    }
    for (int i = 0; i < 4; ++i)
        if (!HttpServer::PublishDownload("next fixture", i % 2 ? first : second, std::chrono::minutes(15)))
            concurrentReads.store(false);
    for (auto& reader : readers) reader.join();
    Check(concurrentReads.load(), "concurrent retries and cache rewrites return complete payloads");

    const auto empty = HttpServer::PublishDownload("empty fixture", {}, std::chrono::minutes(15));
    Check(empty && Request(HttpServer::GetPort(), L"GET", empty->path).empty(),
        "an empty download returns successful HTTP rather than a cache miss");
    Request(HttpServer::GetPort(), L"PUT", next->path, {7}, 404);
    Check(Request(HttpServer::GetPort(), L"GET", next->path) == first,
        "PUT cannot overwrite a published download");
    Request(HttpServer::GetPort(), L"GET", "/transfer/downloads/900/abcd1234.payload", {}, 404);
    Request(HttpServer::GetPort(), L"GET", "/transfer/downloads/900/../../remote/save.sav", {}, 404);
    Check(cloudReads.load() == 0, "missing and invalid temporary downloads never read the remote provider");
    Check(HttpServer::ReleaseTransfer(empty->handle), "a published download can be released explicitly");
    Request(HttpServer::GetPort(), L"GET", empty->path, {}, 404);
}

Bytes Zip(const Bytes& bytes) {
    mz_zip_archive archive{};
    Check(mz_zip_writer_init_heap(&archive, 0, 0), "compressed upload fixture opens");
    Check(mz_zip_writer_add_mem(&archive, "z", bytes.data(), bytes.size(), MZ_DEFAULT_COMPRESSION),
        "compressed upload fixture stores its payload");
    void* data = nullptr;
    size_t size = 0;
    Check(mz_zip_writer_finalize_heap_archive(&archive, &data, &size), "compressed upload fixture finalizes");
    const auto begin = static_cast<const uint8_t*>(data);
    Bytes zipped(begin, begin + size);
    mz_free(data);
    mz_zip_writer_end(&archive);
    return zipped;
}

void Uploads() {
    const Bytes raw{1, 2, 3, 0, 0xff};
    const auto zipped = Zip(raw);
    const auto binary = HttpServer::PrepareUpload(false);
    Check(binary.has_value(), "raw upload is registered explicitly");
    Bytes bytes{8};
    Check(!HttpServer::ReadUpload(binary->handle, bytes) && bytes.empty(),
        "a pending upload is not a completed empty payload");
    Request(HttpServer::GetPort(), L"PUT", binary->path, zipped);
    Check(HttpServer::ReadUpload(binary->handle, bytes) && bytes == zipped,
        "a raw upload preserves ZIP bytes as save content");
    Request(HttpServer::GetPort(), L"GET", binary->path, {}, 404);
    Check(HttpServer::ReleaseTransfer(binary->handle), "completed upload releases its local payload");
    Check(!HttpServer::ReadUpload(binary->handle, bytes), "released upload is no longer readable");
    Request(HttpServer::GetPort(), L"PUT", binary->path, raw, 404);

    const auto compressed = HttpServer::PrepareUpload(true);
    Check(compressed.has_value(), "compressed upload is registered explicitly");
    Request(HttpServer::GetPort(), L"PUT", compressed->path, zipped);
    Check(HttpServer::ReadUpload(compressed->handle, bytes) && bytes == raw,
        "a selected ZIP upload is decompressed before commit");
    HttpServer::ReleaseTransfer(compressed->handle);

    const auto empty = HttpServer::PrepareUpload(false);
    Check(empty.has_value(), "empty upload is registered");
    Request(HttpServer::GetPort(), L"PUT", empty->path);
    Check(HttpServer::ReadUpload(empty->handle, bytes) && bytes.empty(),
        "a completed zero-byte upload remains distinct from a missing upload");
    HttpServer::ReleaseTransfer(empty->handle);

    Request(HttpServer::GetPort(), L"PUT", "/upload/123/12/ordinary.sav", zipped);
    Check(HttpServer::ReadBlob(123, 12, "ordinary.sav") == raw,
        "ordinary blob uploads retain their existing decompression behavior");
    Check(Request(HttpServer::GetPort(), L"GET", "/download/123/12/ordinary.sav") == raw && cloudReads == 1,
        "ordinary downloads still resolve through cloud storage");
}
} // namespace

namespace CloudStorage {
std::vector<uint8_t> RetrieveBlob(uint32_t account, uint32_t app, const std::string& name,
                                  bool* found, const std::string&) {
    ++cloudReads;
    *found = HttpServer::HasBlob(account, app, name);
    return *found ? HttpServer::ReadBlob(account, app, name) : Bytes{};
}
} // namespace CloudStorage

namespace Log {
void Write(const char*, ...) {}
} // namespace Log

int main() {
    const auto root = fs::temp_directory_path() /
        ("CR-local-transfers-" + std::to_string(GetCurrentProcessId()));
    try {
        CacheLifetime(root);
        Uploads();
        HttpServer::Stop();
        fs::remove_all(root);
        std::printf("Local HTTP transfers passed (%d checks).\n", checks.load());
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAILED: %s\n", error.what());
        HttpServer::Stop();
        fs::remove_all(root);
        return 1;
    }
}
