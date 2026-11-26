#define CR_API_EXPORTS
#include "cr_api.h"
#include "steam760_api_internal.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <objbase.h>

#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

namespace fs = std::filesystem;

namespace {

constexpr uint32_t MaxRequestBytes = 4 * 1024 * 1024;
constexpr uint64_t MaxResultBytes = 64 * 1024 * 1024;

std::string Failure(const char* code) {
    return std::string("{\"ok\":false,\"app_id\":760,\"error\":\"") + code + "\"}";
}

bool DecodePath(const char* utf8, fs::path& path) {
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                          utf8, -1, nullptr, 0);
    if (length <= 1) return false;
    std::wstring wide(static_cast<size_t>(length), L'\0');
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1,
                             wide.data(), length)) return false;
    wide.pop_back();
    path = std::move(wide);
    return path.is_absolute();
}

// CommandLineToArgvW / MSVC argv escaping, including trailing backslashes.
std::wstring QuoteArgument(const fs::path& path) {
    std::wstring out = L"\"";
    size_t slashes = 0;
    for (const wchar_t c : path.native()) {
        if (c == L'\\') {
            ++slashes;
        } else {
            out.append(slashes * (c == L'"' ? 2 : 1), L'\\');
            slashes = 0;
            if (c == L'"') out += L'\\';
            out += c;
        }
    }
    out.append(slashes * 2, L'\\');
    out += L'"';
    return out;
}

struct Operation {
    HANDLE process = nullptr;
    HANDLE job = nullptr;
    fs::path directory;
    ULONGLONG started = 0;
    uint32_t timeoutMs = 0;
    std::string result;

    fs::path RequestFile() const { return directory / L"request.json"; }
    fs::path ResultFile() const { return directory / L"result.json"; }

    void RequestTermination() {
        if (!process || WaitForSingleObject(process, 0) == WAIT_OBJECT_0) return;
        // Terminate first: this wait is only OS teardown, never Steam IPC.
        if (!job || !TerminateJobObject(job, ERROR_CANCELLED))
            TerminateProcess(process, ERROR_CANCELLED);
    }

    void CloseProcess(DWORD waitBudgetMs = 1000) {
        RequestTermination();
        if (job) CloseHandle(job);
        job = nullptr;
        if (process && waitBudgetMs > 0) {
            WaitForSingleObject(process, waitBudgetMs);
        }
        if (process) CloseHandle(process);
        process = nullptr;
    }

    ~Operation() {
        CloseProcess();
        if (!directory.empty()) {
            // These are the three exact paths created for this operation.
            // Do not recursively remove a computed or caller-owned path.
            DeleteFileW(RequestFile().c_str());
            DeleteFileW(ResultFile().c_str());
            RemoveDirectoryW(directory.c_str());
        }
    }
};

struct Operations {
    std::mutex mutex;
    uint64_t nextId = 1;
    std::unordered_map<uint64_t, std::unique_ptr<Operation>> items;
};

Operations& State() {
    // No worker threads or callbacks can outlive this module.
    static Operations state;
    return state;
}

fs::path CreateOperationDirectory() {
    GUID guid{};
    if (FAILED(CoCreateGuid(&guid))) return {};
    wchar_t name[64]{};
    swprintf_s(name, L"CloudRedirect760-%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
               guid.Data1, guid.Data2, guid.Data3, guid.Data4[0], guid.Data4[1],
               guid.Data4[2], guid.Data4[3], guid.Data4[4], guid.Data4[5],
               guid.Data4[6], guid.Data4[7]);
    const fs::path directory = fs::temp_directory_path() / name;
    if (!CreateDirectoryW(directory.c_str(), nullptr)) return {};
    return directory;
}

std::string ReadResult(const fs::path& file) {
    std::ifstream input(file, std::ios::binary | std::ios::ate);
    if (!input) return Failure("helper_result_unreadable");
    const auto length = input.tellg();
    if (length <= 0 || static_cast<uint64_t>(length) > MaxResultBytes)
        return Failure("helper_result_invalid");
    std::string result(static_cast<size_t>(length), '\0');
    input.seekg(0);
    input.read(result.data(), static_cast<std::streamsize>(result.size()));
    if (!input || result.find('\0') != std::string::npos)
        return Failure("helper_result_invalid");
    // The dedicated file is written by our helper, never inferred from stdout.
    return result;
}

int32_t Poll(uint64_t id, char* buffer, uint32_t capacity, uint32_t* required) {
    if (!required) return CR_STEAM760_INVALID_ARGUMENT;
    *required = 0;
    if (!buffer && capacity != 0) return CR_STEAM760_INVALID_ARGUMENT;

    auto& state = State();
    std::lock_guard lock(state.mutex);
    const auto it = state.items.find(id);
    if (it == state.items.end()) return CR_STEAM760_NOT_FOUND;
    auto& operation = *it->second;

    if (operation.result.empty()) {
        const DWORD wait = WaitForSingleObject(operation.process, 0);
        if (wait == WAIT_TIMEOUT) {
            if (GetTickCount64() - operation.started < operation.timeoutMs)
                return CR_STEAM760_PENDING;
            operation.CloseProcess();
            operation.result = Failure("helper_timeout");
        } else {
            DWORD code = 0;
            if (wait != WAIT_OBJECT_0 ||
                !GetExitCodeProcess(operation.process, &code) || code != 0) {
                operation.result = Failure("helper_failed");
            } else {
                operation.result = ReadResult(operation.ResultFile());
            }
            operation.CloseProcess();
        }
    }

    *required = static_cast<uint32_t>(operation.result.size() + 1);
    if (capacity < *required) return CR_STEAM760_BUFFER_TOO_SMALL;
    std::memcpy(buffer, operation.result.c_str(), *required);
    return CR_STEAM760_READY;
}


} // namespace

namespace Steam760Jobs {

int32_t Start(const fs::path& helper, const char* steamPath,
              const char* requestJson, uint32_t requestLen,
              uint64_t* operationId, uint32_t timeoutMs) {
    if (!operationId) return CR_STEAM760_INVALID_ARGUMENT;
    *operationId = 0;
    if (!steamPath || !requestJson) return CR_STEAM760_INVALID_ARGUMENT;

    try {
        if (requestLen == 0 || requestLen > MaxRequestBytes ||
            std::memchr(requestJson, '\0', requestLen) ||
            MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, requestJson,
                                static_cast<int>(requestLen), nullptr, 0) == 0)
            return CR_STEAM760_INVALID_ARGUMENT;
        fs::path steamDirectory;
        if (!DecodePath(steamPath, steamDirectory))
            return CR_STEAM760_INVALID_ARGUMENT;
        if (!helper.is_absolute()) return CR_STEAM760_INVALID_ARGUMENT;
        if (!fs::is_regular_file(helper)) return CR_STEAM760_START_FAILED;

        auto& state = State();
        std::lock_guard lock(state.mutex);
        auto operation = std::make_unique<Operation>();
        operation->directory = CreateOperationDirectory();
        if (operation->directory.empty()) return CR_STEAM760_START_FAILED;
        {
            std::ofstream output(operation->RequestFile(),
                                 std::ios::binary | std::ios::trunc);
            output.write(requestJson, requestLen);
            output.close();
            if (!output) return CR_STEAM760_START_FAILED;
        }

        operation->job = CreateJobObjectW(nullptr, nullptr);
        if (!operation->job) return CR_STEAM760_START_FAILED;
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(operation->job, JobObjectExtendedLimitInformation,
                                      &limits, sizeof(limits)))
            return CR_STEAM760_START_FAILED;

        std::wstring command = QuoteArgument(helper) + L" --steam-path " +
            QuoteArgument(steamDirectory) + L" --request-file " +
            QuoteArgument(operation->RequestFile()) + L" --result-file " +
            QuoteArgument(operation->ResultFile());
        STARTUPINFOW startup{sizeof(startup)};
        PROCESS_INFORMATION child{};
        if (!CreateProcessW(helper.c_str(), command.data(), nullptr, nullptr,
                            FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED,
                            nullptr, helper.parent_path().c_str(), &startup, &child))
            return CR_STEAM760_START_FAILED;
        operation->process = child.hProcess;
        if (!AssignProcessToJobObject(operation->job, child.hProcess)) {
            TerminateProcess(child.hProcess, ERROR_CANCELLED);
            CloseHandle(child.hThread);
            return CR_STEAM760_START_FAILED;
        }
        if (ResumeThread(child.hThread) == static_cast<DWORD>(-1)) {
            CloseHandle(child.hThread);
            return CR_STEAM760_START_FAILED;
        }
        CloseHandle(child.hThread);
        operation->started = GetTickCount64();
        operation->timeoutMs = timeoutMs;

        const uint64_t id = state.nextId++;
        state.items.emplace(id, std::move(operation));
        *operationId = id;
        return CR_STEAM760_PENDING;
    } catch (const std::exception&) {
        return CR_STEAM760_START_FAILED;
    }
}

void Shutdown() {
    auto& state = State();
    std::lock_guard lock(state.mutex);
    // Signal all helpers before reaping any of them.
    for (const auto& [id, operation] : state.items) {
        operation->RequestTermination();
    }
    const ULONGLONG deadline = GetTickCount64() + 1000;
    for (const auto& [id, operation] : state.items) {
        const auto now = GetTickCount64();
        const auto remaining = now < deadline
            ? static_cast<DWORD>(deadline - now) : 0;
        operation->CloseProcess(remaining);
    }
    state.items.clear();
}

} // namespace Steam760Jobs

uint32_t CR_Steam760GetApiVersion() {
    return 2;
}

int32_t CR_Steam760Start(const char* steamPath, const char* helperPath,
                        const char* requestJson, uint32_t requestLen,
                        uint64_t* operationId) {
    if (operationId) *operationId = 0;
    if (!helperPath) return CR_STEAM760_INVALID_ARGUMENT;
    try {
        fs::path helper;
        if (!DecodePath(helperPath, helper)) return CR_STEAM760_INVALID_ARGUMENT;
        return Steam760Jobs::Start(helper, steamPath, requestJson,
                                   requestLen, operationId);
    } catch (const std::exception&) {
        return CR_STEAM760_START_FAILED;
    }
}

int32_t CR_Steam760Poll(uint64_t operationId, char* resultJson,
                       uint32_t capacity, uint32_t* required) {
    try {
        return Poll(operationId, resultJson, capacity, required);
    } catch (const std::exception&) {
        if (required) *required = 0;
        return CR_STEAM760_START_FAILED;
    }
}

bool CR_Steam760Release(uint64_t operationId) {
    auto& state = State();
    std::lock_guard lock(state.mutex);
    return state.items.erase(operationId) != 0;
}
