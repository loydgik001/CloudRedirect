#define CR_API_EXPORTS
#include "cr_api.h"
#include "steam760_api_internal.h"
#include "json.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace {

int checks = 0;

void Check(bool condition, const char* description) {
    ++checks;
    if (!condition) throw std::runtime_error(description);
}

std::string Utf8(std::wstring_view value) {
    const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
        value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0) throw std::runtime_error("cannot encode UTF-8 test path");
    std::string result(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
        static_cast<int>(value.size()), result.data(), size, nullptr, nullptr);
    return result;
}

std::wstring Environment(const wchar_t* name) {
    const DWORD size = GetEnvironmentVariableW(name, nullptr, 0);
    if (!size) return {};
    std::wstring result(size, L'\0');
    const DWORD written = GetEnvironmentVariableW(name, result.data(), size);
    result.resize(written);
    return result;
}

struct Sandbox {
    fs::path directory;
    std::wstring originalTemp = Environment(L"TEMP");
    std::wstring originalTmp = Environment(L"TMP");

    Sandbox() {
        directory = fs::temp_directory_path() /
            (L"CloudRedirect760 API 测试 " + std::to_wstring(GetCurrentProcessId()) +
             L"-" + std::to_wstring(GetTickCount64()));
        Check(CreateDirectoryW(directory.c_str(), nullptr) != FALSE,
              "create an isolated operation-file sandbox");
        Check(SetEnvironmentVariableW(L"TEMP", directory.c_str()) != FALSE &&
              SetEnvironmentVariableW(L"TMP", directory.c_str()) != FALSE,
              "redirect operation files into the test sandbox");
    }

    ~Sandbox() {
        Steam760Jobs::Shutdown();
        SetEnvironmentVariableW(L"TEMP", originalTemp.empty() ? nullptr : originalTemp.c_str());
        SetEnvironmentVariableW(L"TMP", originalTmp.empty() ? nullptr : originalTmp.c_str());
        // Every operation removes its own two files and directory. Never
        // recursively delete a computed temp path, including after a failure.
        RemoveDirectoryW(directory.c_str());
    }
};

struct ProcessHandle {
    HANDLE value = nullptr;
    explicit ProcessHandle(HANDLE handle) : value(handle) {}
    ProcessHandle(ProcessHandle&& other) noexcept : value(std::exchange(other.value, nullptr)) {}
    ProcessHandle& operator=(ProcessHandle&&) = delete;
    ProcessHandle(const ProcessHandle&) = delete;
    ~ProcessHandle() { if (value) CloseHandle(value); }
};

fs::path Self() {
    std::wstring path(32768, L'\0');
    const DWORD size = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    Check(size != 0 && size < path.size(), "locate the fixture helper executable");
    path.resize(size);
    return fs::path(path);
}

std::string Read(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input), {});
}

void Write(const fs::path& path, const std::string& body) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(body.data(), static_cast<std::streamsize>(body.size()));
    output.close();
    if (!output) throw std::runtime_error("fixture could not write its dedicated result file");
}

// Child fixture: the real process adapter starts this same executable, using
// the production helper's argv contract. It never loads Steam or deletes data.
int Fixture(int argc, wchar_t** argv) {
    if (argc != 7 || std::wstring_view(argv[1]) != L"--steam-path" ||
        std::wstring_view(argv[3]) != L"--request-file" ||
        std::wstring_view(argv[5]) != L"--result-file") return 2;

    const std::string requestText = Read(fs::path(argv[4]));
    const auto request = Json::Parse(requestText);
    const auto operation = request["operation"].str();
    if (operation.empty()) {
        Write(fs::path(argv[6]), "{\"ok\":false,\"app_id\":760,\"error\":\"invalid_request\"}");
        return 0;
    }

    std::puts("STEAM RUNTIME DIAGNOSTIC: stdout is deliberately not JSON");
    std::fflush(stdout);

    const fs::path resultFile(argv[6]);
    if (operation == "delete") {
        if (request["files"][size_t(0)].str() == "fixture-missing-result") return 0;
        if (request["files"][size_t(0)].str() == "fixture-empty-result") {
            Write(resultFile, {});
            return 0;
        }
        if (request["files"][size_t(0)].str() == "fixture-nul-result") {
            Write(resultFile, std::string("{}\0{}", 5));
            return 0;
        }
    }

    const std::string result = "{\"ok\":true,\"app_id\":760,\"pid\":" +
        std::to_string(GetCurrentProcessId()) + ",\"steam_path\":" +
        Json::Stringify(Json::String(Utf8(argv[2]))) + ",\"request\":" +
        Json::Stringify(Json::String(requestText)) + "}";
    Write(resultFile, result);

    if (operation == "list") return 9;
    if (operation == "clear-all") Sleep(30000);
    if (operation == "clear-game") Sleep(1000);
    return 0;
}

uint64_t Start(const fs::path& helper, const std::string& steamPath,
               const std::string& request, uint32_t timeoutMs = 120000) {
    uint64_t id = 0;
    Check(Steam760Jobs::Start(helper, steamPath.c_str(), request.data(),
        static_cast<uint32_t>(request.size()), &id, timeoutMs) == CR_STEAM760_PENDING,
        "valid native request starts the real helper process asynchronously");
    Check(id != 0, "started operation has a nonzero identifier");
    return id;
}

uint32_t Await(uint64_t id) {
    const ULONGLONG deadline = GetTickCount64() + 5000;
    uint32_t required = 0;
    for (;;) {
        const int32_t status = CR_Steam760Poll(id, nullptr, 0, &required);
        if (status != CR_STEAM760_PENDING) {
            Check(status == CR_STEAM760_BUFFER_TOO_SMALL && required > 1,
                  "completed operation exposes the full result-buffer size");
            return required;
        }
        Check(required == 0, "pending poll reports no completed result bytes");
        Check(GetTickCount64() < deadline, "fixture process completes within the test deadline");
        Sleep(5);
    }
}

std::string Result(uint64_t id) {
    const uint32_t size = Await(id);
    std::string buffer(size, '#');
    uint32_t required = 0;
    Check(CR_Steam760Poll(id, buffer.data(), size, &required) == CR_STEAM760_READY,
          "completed result can be copied into a caller-owned buffer");
    Check(required == size && buffer.back() == '\0',
          "reported buffer size includes exactly one terminating NUL");
    buffer.pop_back();
    return buffer;
}

void CheckNoOperationFiles(const fs::path& directory) {
    Check(fs::is_empty(directory), "released operations leave no request/result directories behind");
}

std::vector<ProcessHandle> AwaitRunningChildren(const fs::path& directory, size_t expected) {
    const ULONGLONG deadline = GetTickCount64() + 5000;
    for (;;) {
        std::vector<ProcessHandle> children;
        for (const auto& item : fs::directory_iterator(directory)) {
            const std::string text = Read(item.path() / L"result.json");
            if (text.empty() || text.back() != '}') continue;
            const auto result = Json::Parse(text);
            const auto pid = static_cast<DWORD>(result["pid"].integer());
            if (!pid) continue;
            HANDLE handle = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                                        FALSE, pid);
            if (handle) children.emplace_back(handle);
        }
        if (children.size() == expected) {
            for (const auto& child : children)
                Check(WaitForSingleObject(child.value, 0) == WAIT_TIMEOUT,
                      "cancellation fixture is still executing before termination");
            return children;
        }
        Check(GetTickCount64() < deadline, "fixture reports its actual PID before cancellation");
        Sleep(5);
    }
}

void ArgumentBoundary(const fs::path& helper, const std::string& steamPath,
                      const fs::path& sandbox) {
    const std::string quota = "{\"operation\":\"quota\"}";
    uint64_t id = 99;
    Check(CR_Steam760GetApiVersion() == 2, "public ABI version is exactly two");
    const uint64_t invalid = Start(helper, steamPath, "{}");
    Check(Json::Parse(Result(invalid))["error"].str() == "invalid_request",
          "invalid business request is returned by the helper result");
    Check(CR_Steam760Release(invalid), "business request failure can be released");
    Check(Steam760Jobs::Start(helper, steamPath.c_str(), quota.data(), 0, &id) ==
          CR_STEAM760_INVALID_ARGUMENT && id == 0, "empty transport request is rejected");
    Check(Steam760Jobs::Start(helper, steamPath.c_str(), quota.data(), 4 * 1024 * 1024 + 1, &id) ==
          CR_STEAM760_INVALID_ARGUMENT && id == 0, "oversized transport request is rejected before reading bytes");
    id = 99;
    Check(Steam760Jobs::Start(helper, steamPath.c_str(), quota.c_str(),
          static_cast<uint32_t>(quota.size() + 1), &id) == CR_STEAM760_INVALID_ARGUMENT && id == 0,
          "request length includes bytes exactly and rejects an embedded terminator");
    Check(Steam760Jobs::Start(helper, steamPath.c_str(), quota.data(),
          static_cast<uint32_t>(quota.size()), nullptr) == CR_STEAM760_INVALID_ARGUMENT,
          "operation output pointer is required");
    Check(Steam760Jobs::Start(helper, nullptr, quota.data(),
          static_cast<uint32_t>(quota.size()), &id) == CR_STEAM760_INVALID_ARGUMENT && id == 0,
          "null Steam path is rejected at the API boundary");
    Check(Steam760Jobs::Start(helper, steamPath.c_str(), nullptr, 0, &id) ==
          CR_STEAM760_INVALID_ARGUMENT && id == 0, "null JSON bytes are rejected");
    const std::string invalidUtf8 = "D:\\bad-\xc0\xaf";
    Check(Steam760Jobs::Start(helper, invalidUtf8.c_str(), quota.data(),
          static_cast<uint32_t>(quota.size()), &id) == CR_STEAM760_INVALID_ARGUMENT && id == 0,
          "invalid UTF-8 directory bytes cannot become process arguments");
    Check(Steam760Jobs::Start(helper, "relative\\Steam", quota.data(),
          static_cast<uint32_t>(quota.size()), &id) == CR_STEAM760_INVALID_ARGUMENT && id == 0,
          "relative Steam installation paths are rejected");
    Check(Steam760Jobs::Start(sandbox / L"missing helper.exe", steamPath.c_str(),
          quota.data(), static_cast<uint32_t>(quota.size()), &id) == CR_STEAM760_START_FAILED && id == 0,
          "missing helper cannot produce a live operation identifier");
    Check(CR_Steam760Start(nullptr, Utf8(helper.native()).c_str(), quota.data(), static_cast<uint32_t>(quota.size()), &id) ==
          CR_STEAM760_INVALID_ARGUMENT && id == 0, "public start uses the same argument boundary");
    Check(CR_Steam760Start(steamPath.c_str(), nullptr, quota.data(), static_cast<uint32_t>(quota.size()), &id) ==
          CR_STEAM760_INVALID_ARGUMENT && id == 0, "explicit helper path is mandatory");
    Check(CR_Steam760Start(steamPath.c_str(), "relative.exe", quota.data(), static_cast<uint32_t>(quota.size()), &id) ==
          CR_STEAM760_INVALID_ARGUMENT && id == 0, "relative explicit helper path is rejected");
    Check(CR_Steam760Start(steamPath.c_str(), invalidUtf8.c_str(), quota.data(), static_cast<uint32_t>(quota.size()), &id) ==
          CR_STEAM760_INVALID_ARGUMENT && id == 0, "invalid UTF-8 helper path is rejected");
    uint32_t required = 99;
    Check(CR_Steam760Poll(0, nullptr, 0, &required) == CR_STEAM760_NOT_FOUND && required == 0,
          "unknown identifier has no result");
    Check(!CR_Steam760Release(0), "releasing an unknown identifier returns false");
    CheckNoOperationFiles(sandbox);
}

void BufferAndArgv(const fs::path& helper, const std::string& steamPath,
                   const fs::path& sandbox) {
    const std::string request = "{\"operation\":\"quota\"}";
    uint64_t id = 0;
    const auto helperPath = Utf8(helper.native());
    Check(CR_Steam760Start(steamPath.c_str(), helperPath.c_str(), request.data(),
          static_cast<uint32_t>(request.size()), &id) == CR_STEAM760_PENDING && id != 0,
          "public v2 start launches the explicitly supplied executable");
    const uint32_t size = Await(id);
    std::vector<char> buffer(size + 8, '#');
    uint32_t required = 0;
    Check(CR_Steam760Poll(id, buffer.data(), size - 1, &required) ==
          CR_STEAM760_BUFFER_TOO_SMALL && required == size,
          "insufficient caller buffer reports the exact required capacity");
    Check(std::all_of(buffer.begin(), buffer.end(), [](char c) { return c == '#'; }),
          "insufficient buffer is left completely untouched");
    Check(CR_Steam760Poll(id, nullptr, size, &required) == CR_STEAM760_INVALID_ARGUMENT &&
          required == 0, "null result buffer with positive capacity is invalid");
    Check(CR_Steam760Poll(id, buffer.data(), size, nullptr) == CR_STEAM760_INVALID_ARGUMENT,
          "required-size output is mandatory");
    const std::string first = Result(id);
    const auto result = Json::Parse(first);
    Check(result["ok"].boolean() && result["app_id"].integer() == 760,
          "JSON is read from the dedicated result file despite non-JSON stdout");
    Check(result["steam_path"].str() == steamPath,
          "Unicode, spaces and a trailing backslash survive Windows process argument quoting");
    Check(result["request"].str() == request, "request file preserves the exact supplied byte range");
    Check(Result(id) == first, "repeated polls preserve the completed result until release");
    Check(CR_Steam760Release(id), "completed operation can be released once");
    Check(!CR_Steam760Release(id), "second release cannot affect another operation");
    Check(CR_Steam760Poll(id, nullptr, 0, &required) == CR_STEAM760_NOT_FOUND,
          "released operation result is no longer visible");
    CheckNoOperationFiles(sandbox);

    const std::string unicodeRequest = "{\"operation\":\"delete\",\"files\":[\"st/12/中文 存档.sav\"]}";
    const uint64_t unicodeId = Start(helper, steamPath, unicodeRequest);
    Check(Json::Parse(Result(unicodeId))["request"].str() == unicodeRequest,
          "UTF-8 filenames cross the actual process-file seam unchanged");
    Check(CR_Steam760Release(unicodeId), "Unicode request operation is released");
    CheckNoOperationFiles(sandbox);
}

void ChildFailureResults(const fs::path& helper, const std::string& steamPath,
                         const fs::path& sandbox) {
    const uint64_t failed = Start(helper, steamPath, "{\"operation\":\"list\"}");
    Check(Json::Parse(Result(failed))["error"].str() == "helper_failed",
          "nonzero helper exit rejects a success-shaped result file");
    Check(CR_Steam760Release(failed), "failed helper operation is released");

    struct Case { const char* filename; const char* error; };
    const Case cases[] = {
        {"fixture-missing-result", "helper_result_unreadable"},
        {"fixture-empty-result", "helper_result_invalid"},
        {"fixture-nul-result", "helper_result_invalid"},
    };
    for (const auto& item : cases) {
        const std::string request = "{\"operation\":\"delete\",\"files\":[\"" +
            std::string(item.filename) + "\"]}";
        const uint64_t id = Start(helper, steamPath, request);
        Check(Json::Parse(Result(id))["error"].str() == item.error,
              "unreadable, empty or embedded-NUL helper result is an explicit operation failure");
        Check(CR_Steam760Release(id), "invalid-result operation is released");
    }
    CheckNoOperationFiles(sandbox);
}

void ReleaseRunning(const fs::path& helper, const std::string& steamPath,
                    const fs::path& sandbox) {
    const ULONGLONG started = GetTickCount64();
    const uint64_t id = Start(helper, steamPath, "{\"operation\":\"clear-all\"}");
    Check(GetTickCount64() - started < 5000, "start does not wait for a 30-second helper");
    auto children = AwaitRunningChildren(sandbox, 1);
    uint32_t required = 99;
    Check(CR_Steam760Poll(id, nullptr, 0, &required) == CR_STEAM760_PENDING && required == 0,
          "a result written by a still-running process is not exposed prematurely");
    Check(CR_Steam760Release(id), "release cancels a running operation");
    Check(WaitForSingleObject(children.front().value, 1500) == WAIT_OBJECT_0,
          "release really terminates the helper process rather than only forgetting its ID");
    CheckNoOperationFiles(sandbox);
}

void Timeout(const fs::path& helper, const std::string& steamPath,
             const fs::path& sandbox) {
    const uint64_t id = Start(helper, steamPath,
        "{\"operation\":\"clear-game\",\"game_app_id\":12}", 20);
    Sleep(50);
    const auto result = Json::Parse(Result(id));
    Check(!result["ok"].boolean() && result["app_id"].integer() == 760 &&
          result["error"].str() == "helper_timeout",
          "poll turns a timed-out live helper into a stable failure result");
    Check(CR_Steam760Release(id), "timed-out operation can be released");
    CheckNoOperationFiles(sandbox);
}

void ShutdownRunning(const fs::path& helper, const std::string& steamPath,
                     const fs::path& sandbox) {
    const std::string request = "{\"operation\":\"clear-all\"}";
    const uint64_t first = Start(helper, steamPath, request);
    const uint64_t second = Start(helper, steamPath, request);
    Check(first != second, "concurrent operations have distinct identifiers");
    auto children = AwaitRunningChildren(sandbox, 2);
    const ULONGLONG shutdownStarted = GetTickCount64();
    Steam760Jobs::Shutdown();
    Check(GetTickCount64() - shutdownStarted < 1500,
          "concurrent shutdown reaps helpers within one shared teardown deadline");
    for (const auto& child : children)
        Check(WaitForSingleObject(child.value, 1500) == WAIT_OBJECT_0,
              "shutdown terminates every running helper process");
    uint32_t required = 0;
    Check(CR_Steam760Poll(first, nullptr, 0, &required) == CR_STEAM760_NOT_FOUND &&
          CR_Steam760Poll(second, nullptr, 0, &required) == CR_STEAM760_NOT_FOUND,
          "shutdown reclaims every outstanding operation identifier");
    CheckNoOperationFiles(sandbox);
    Steam760Jobs::Shutdown();
    CheckNoOperationFiles(sandbox);
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    try {
        if (argc > 1) return Fixture(argc, argv);
        Sandbox sandbox;
        const fs::path helper = Self();
        const std::string steamPath = Utf8(L"D:\\Steam 测试目录\\带 空格\\");
        ArgumentBoundary(helper, steamPath, sandbox.directory);
        BufferAndArgv(helper, steamPath, sandbox.directory);
        ChildFailureResults(helper, steamPath, sandbox.directory);
        ReleaseRunning(helper, steamPath, sandbox.directory);
        Timeout(helper, steamPath, sandbox.directory);
        ShutdownRunning(helper, steamPath, sandbox.directory);
        std::printf("Steam760 native API: %d checks passed\n", checks);
        return 0;
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "FAILED: %s\n", ex.what());
        return 1;
    }
}
