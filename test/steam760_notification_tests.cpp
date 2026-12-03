#include "steam760_notifications.h"
#include "protobuf.h"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <stdexcept>

namespace {
using Bytes = std::vector<uint8_t>;
constexpr uint32_t Game = 4459590;
int checks = 0;

void Check(bool value, const char* message) {
    ++checks;
    if (!value) throw std::runtime_error(message);
}

bool Read(void* object, Bytes& bytes) {
    bytes = *static_cast<Bytes*>(object);
    return true;
}
bool Write(void* object, const Bytes& bytes) {
    *static_cast<Bytes*>(object) = bytes;
    return true;
}
bool Managed(uint32_t app) { return app == Game; }
uint64_t Number(const Bytes& bytes, uint32_t field) {
    const auto parsed = PB::Parse(bytes.data(), bytes.size());
    const auto* value = PB::FindField(parsed, field);
    return value ? value->varintVal : 0;
}

void NonYieldingConflictNotification() {
    PB::Writer request;
    request.WriteVarint(1, Game);
    request.WriteVarint(2, 1); // User selected local files.
    Bytes body = request.Data();
    int flags[] = {static_cast<int>(Game), 17, 18, 19, 20};
    bool sent = false, dispatcherReturned = false, blocked = false;
    std::mutex mutex;
    std::condition_variable dispatcher;
    const auto result = Steam760::DispatchNotification(
        "Cloud.ClientConflictResolution#1", &body, nullptr, flags,
        {Read, Write, Managed},
        [&] {
            sent = true;
            Check(Number(body, 1) == 760, "notification routes to 760");
            Check(Number(body, 2) == 1, "local conflict choice is preserved");
            Check(flags[0] == 760, "direct routing flag uses 760");
            return true;
        },
        [&]() -> std::optional<int32_t> {
            // Steam cannot service a new pipe until this non-yielding
            // notification callback returns to its dispatcher.
            std::unique_lock lock(mutex);
            blocked = !dispatcher.wait_for(lock, std::chrono::milliseconds(50),
                                            [&] { return dispatcherReturned; });
            return 2;
        });
    dispatcherReturned = true;
    dispatcher.notify_all();
    Check(!blocked, "conflict notification must not wait for Steam IPC on its own dispatcher");
    Check(result && sent, "conflict choice is sent by the original nonblocking notification");
    Check(body == request.Data() && flags[0] == static_cast<int>(Game),
          "caller's body and routing flag are restored");
}

void WrapperExitAndNestedDirectNotification() {
    PB::Writer request, routing;
    request.WriteVarint(1, Game);
    request.WriteVarint(2, 123456); // Existing client session.
    request.WriteVarint(3, 1); // Upload completed.
    routing.WriteVarint(3, Game);
    routing.WriteVarint(10, 987654321);
    Bytes body = request.Data(), header = routing.Data();
    int directCalls = 0, activeCalls = 0;
    const auto result = Steam760::DispatchNotification(
        "Cloud.SignalAppExitSyncDone#1", &body, &header, nullptr,
        {Read, Write, Managed},
        [&] {
            Check(Number(header, 3) == 760 && Number(header, 10) == 987654321,
                  "wrapper rewrites only app routing and preserves job correlation");
            return Steam760::DispatchNotification(
                "Cloud.SignalAppExitSyncDone#1", &body, nullptr, nullptr,
                {Read, Write, Managed},
                [&] {
                    ++directCalls;
                    Check(Number(body, 1) == 760 && Number(body, 2) == 123456 &&
                          Number(body, 3) == 1, "nested direct send preserves exit state");
                    return false; // The transport's rejection must reach Steam.
                },
                [&]() -> std::optional<int32_t> { ++activeCalls; return 1; });
        },
        [&]() -> std::optional<int32_t> { ++activeCalls; return 1; });
    Check(!result && directCalls == 1 && activeCalls == 0,
          "nested wrapper/direct notification sends once without active IPC and preserves failure");
    Check(body == request.Data() && header == routing.Data(),
          "wrapper input is restored after a failed original send");
}

void NonYieldingCompletionNotification() {
    PB::Writer request;
    request.WriteVarint(1, Game);
    request.WriteVarint(2, 77);
    request.WriteVarint(3, 1);
    Bytes body = request.Data();
    int flags[] = {static_cast<int>(Game), 0, 0, 0, 0};
    bool dispatcherReturned = false, blocked = false;
    std::mutex mutex;
    std::condition_variable dispatcher;
    int activeCalls = 0, originalCalls = 0, validations = 0, finished = 0;
    const auto result = Steam760::DispatchNotification(
        "Cloud.CompleteAppUploadBatch#1", &body, nullptr, flags,
        {Read, Write, Managed,
            [&](uint32_t app, const Bytes& value) {
                ++validations;
                Check(app == Game && Number(value, 2) == 77,
                      "completion validates the original game's batch locally");
                return 1;
            },
            [&](uint32_t app, const Bytes& value) {
                ++finished;
                Check(app == Game && Number(value, 2) == 77 && originalCalls == 1,
                      "completion clears local state only after accepted send");
            }},
        [&] {
            ++originalCalls;
            Check(Number(body, 1) == 760 && Number(body, 2) == 77,
                  "completion retains server batch ID under 760");
            return true;
        },
        [&]() -> std::optional<int32_t> {
            ++activeCalls;
            std::unique_lock lock(mutex);
            blocked = !dispatcher.wait_for(lock, std::chrono::milliseconds(50),
                                            [&] { return dispatcherReturned; });
            return 2;
        });
    dispatcherReturned = true;
    dispatcher.notify_all();
    Check(!blocked, "batch completion notification must not wait for Steam IPC on its own dispatcher");
    Check(result && activeCalls == 0 && originalCalls == 1 && validations == 1 && finished == 1,
          "completion notification uses the original nonblocking send");
}

void RejectedCompletionPreservesState() {
    PB::Writer request;
    request.WriteVarint(1, Game);
    request.WriteVarint(2, 77);
    request.WriteVarint(3, 1);
    Bytes body = request.Data();
    int flags[] = {static_cast<int>(Game), 0, 0, 0, 0};
    int sent = 0, finished = 0, active = 0;
    int validation = 2;
    const auto dispatch = [&] {
        return Steam760::DispatchNotification(
            "Cloud.CompleteAppUploadBatch#1", &body, nullptr, flags,
            {Read, Write, Managed,
                [&](uint32_t, const Bytes&) { return validation; },
                [&](uint32_t, const Bytes&) { ++finished; }},
            [&] { ++sent; return false; },
            [&]() -> std::optional<int32_t> { ++active; return 1; });
    };
    Check(!dispatch() && !sent && !finished && !active && flags[3] == 2,
          "incomplete local batch is rejected without sending or clearing state");
    validation = 1;
    Check(!dispatch() && sent == 1 && !finished && !active,
          "rejected native send preserves batch for retry");
    Check(body == request.Data() && flags[0] == static_cast<int>(Game),
          "completion restores caller state after rejected send");
}

void UnmanagedPassesThrough() {
    PB::Writer request;
    request.WriteVarint(1, 123);
    request.WriteVarint(2, 1);
    Bytes body = request.Data();
    int activeCalls = 0;
    const auto result = Steam760::DispatchNotification(
        "Cloud.ClientConflictResolution#1", &body, nullptr, nullptr,
        {Read, Write, Managed},
        [&] { return body == request.Data(); },
        [&]() -> std::optional<int32_t> { ++activeCalls; return 2; });
    Check(result && activeCalls == 0, "unmanaged game's notification stays untouched");
}
}

int main() {
    try {
        NonYieldingConflictNotification();
        WrapperExitAndNestedDirectNotification();
        NonYieldingCompletionNotification();
        RejectedCompletionPreservesState();
        UnmanagedPassesThrough();
        std::printf("Steam760 notifications passed (%d checks).\n", checks);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAILED: %s\n", error.what());
        return 1;
    }
}
