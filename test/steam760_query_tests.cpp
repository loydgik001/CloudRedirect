#include "steam760_queries.h"
#include "protobuf.h"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>

namespace {
using Bytes = std::vector<uint8_t>;
constexpr uint32_t Game = 4459590;
constexpr uint32_t Barotrauma = 602960;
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

bool Managed(uint32_t app) { return app == Game || app == Barotrauma; }

uint64_t Number(const Bytes& bytes, uint32_t number) {
    const auto fields = PB::Parse(bytes.data(), bytes.size());
    const auto* field = PB::FindField(fields, number);
    return field ? field->varintVal : 0;
}

int32_t Result(void* responseHeader, int* flags) {
    return responseHeader ? static_cast<int32_t>(Number(*static_cast<Bytes*>(responseHeader), 13))
                          : flags[3];
}

const Steam760::QueryAccess access{Read, Write, Managed, Result};

PB::Writer File(std::string_view name, uint32_t prefix, uint32_t persist = 0) {
    PB::Writer file;
    file.WriteString(1, name);
    file.WriteString(2, "twenty-byte-sha1-hash");
    file.WriteVarint(3, 1700000123);
    file.WriteVarint(4, 4096);
    file.WriteVarint(5, persist);
    file.WriteVarint(7, prefix);
    return file;
}

PB::Writer MixedChangelist() {
    PB::Writer reply;
    reply.WriteVarint(1, 9001);
    reply.WriteSubmessage(2, File("save.sav", 0));
    reply.WriteSubmessage(2, File("removed.sav", 0, 2));
    reply.WriteSubmessage(2, File("other.sav", 1));
    reply.WriteSubmessage(2, File("760/screenshots/image.jpg", 2));
    reply.WriteSubmessage(2, File("st/44595900/lookalike.sav", 2));
    reply.WriteString(4, "st/4459590/%WinMyDocuments%/Game/");
    reply.WriteString(4, "st/123/");
    reply.WriteString(4, "");
    reply.WriteFixed32(90, 0x12345678);
    return reply;
}

void CheckChangelist(const Bytes& response) {
    const auto fields = PB::Parse(response.data(), response.size());
    int files = 0, tombstones = 0;
    for (const auto& field : fields) {
        if (field.fieldNum == 2) {
            ++files;
            const auto entry = PB::Parse(field.data, field.dataLen);
            const auto name = PB::GetString(entry, 1);
            Check(name == "save.sav" || name == "removed.sav",
                  "other games, screenshots and prefix lookalikes are excluded");
            if (const auto* persist = PB::FindField(entry, 5); persist && persist->varintVal == 2)
                ++tombstones;
        }
        if (field.fieldNum == 4)
            Check(std::string_view(reinterpret_cast<const char*>(field.data), field.dataLen) ==
                      "%WinMyDocuments%/Game/", "game path prefix is restored");
    }
    Check(files == 2 && tombstones == 1, "own files and tombstones remain in the query result");
    Check(Number(response, 1) == 9001 && Number(response, 90) == 0x12345678,
          "server change number and unknown metadata remain intact");
}

void WorkshopFileDetailsStayNative() {
    for (const bool wrapper : {false, true}) {
        PB::Writer request, routing, details, reply, replyHeader;
        request.WriteVarint(1, 1234567890123456789ULL);
        request.WriteVarint(2, Barotrauma);
        routing.WriteVarint(3, Barotrauma);
        routing.WriteFixed64(10, 987654321);
        details.WriteVarint(1, Barotrauma);
        details.WriteVarint(2, 1234567890123456789ULL);
        details.WriteString(3, "Enhanced Mod List.zip");
        details.WriteVarint(5, 123456);
        details.WriteString(6, "https://workshop.example.invalid/content.zip");
        reply.WriteSubmessage(1, details);
        reply.WriteString(2, "rangecheck.example.invalid");
        replyHeader.WriteVarint(3, Barotrauma);
        replyHeader.WriteVarint(13, 1);

        Bytes body = request.Data(), header = routing.Data(), response, responseHeader;
        int flags[] = {static_cast<int>(Barotrauma), 17, 18, 19, 20};
        int calls = 0;
        const auto result = Steam760::DispatchQuery("Cloud.GetFileDetails#1",
            &body, &response, wrapper ? &header : nullptr,
            wrapper ? &responseHeader : nullptr, wrapper ? nullptr : flags, access, [&] {
                ++calls;
                Check(body == request.Data() && header == routing.Data() &&
                          flags[0] == static_cast<int>(Barotrauma),
                      "workshop UGC lookup keeps its original game AppID and routing");
                response = reply.Data();
                responseHeader = replyHeader.Data();
                flags[2] = 1;
                flags[3] = 1;
                return true;
            });
        Check(result && *result && calls == 1,
              "workshop UGC lookup succeeds through the native transport once");
        Check(response == reply.Data() && responseHeader == replyHeader.Data(),
              "workshop file size and download URL reach Steam unchanged");
        Check(body == request.Data() && header == routing.Data() && flags[3] == 1,
              "workshop lookup preserves caller input and native result");
    }
}

void NativeUgcTransportResults() {
    auto nativeAccess = access;
    nativeAccess.serialize = [](void*, Bytes&) -> bool {
        throw std::runtime_error("UGC passthrough must not serialize caller objects");
    };
    for (const auto* method : {"Cloud.GetFileDetails", "Cloud.GetFileDetails#1",
                               "Cloud.GetFileDetails#2"}) {
        for (const bool sent : {false, true}) {
            int flags[] = {static_cast<int>(Barotrauma), 0, 0, 0};
            int calls = 0;
            const auto result = Steam760::DispatchQuery(method, nullptr, nullptr,
                nullptr, nullptr, flags, nativeAccess, [&] {
                    ++calls;
                    flags[2] = 7;
                    flags[3] = 15;
                    return sent;
                });
            Check(result && *result == sent && calls == 1,
                  "native UGC transport success or failure is preserved for every method version");
            Check(flags[0] == static_cast<int>(Barotrauma) && flags[2] == 7 && flags[3] == 15,
                  "native UGC routing and server errors remain unchanged");
        }
    }
}

void NonYieldingLoginQuery() {
    PB::Writer request;
    request.WriteVarint(1, Game);
    Bytes body = request.Data(), response;
    int flags[] = {static_cast<int>(Game), 17, 18, 19, 20};
    int nativeCalls = 0, activeCalls = 0;
    bool dispatcherReturned = false, blocked = false;
    std::mutex mutex;
    std::condition_variable dispatcher;
    const auto caller = std::this_thread::get_id();

    const auto result = Steam760::DispatchQuery(
        "Cloud.GetAppFileChangelist#1", &body, &response, nullptr, nullptr, flags, access,
        [&] {
            ++nativeCalls;
            Check(std::this_thread::get_id() == caller, "query retains the calling Steam transport");
            Check(Number(body, 1) == 760 && flags[0] == 760, "query uses AppID 760 routing");
            response = MixedChangelist().Data();
            flags[2] = 1;
            flags[3] = 1;
            return true;
        });
    if (!result) {
        ++activeCalls;
        // A new public Steam pipe cannot finish until this dispatcher returns.
        std::unique_lock lock(mutex);
        blocked = !dispatcher.wait_for(lock, std::chrono::milliseconds(50),
                                      [&] { return dispatcherReturned; });
    }
    dispatcherReturned = true;
    dispatcher.notify_all();
    Check(result && *result && nativeCalls == 1 && activeCalls == 0 && !blocked,
          "login query returns through the original transport without waiting for another IPC pipe");
    Check(body == request.Data() && flags[0] == static_cast<int>(Game),
          "query restores caller body and routing");
    Check(flags[2] == 1 && flags[3] == 1 && flags[1] == 17 && flags[4] == 20,
          "native result fields survive request restoration");
    CheckChangelist(response);
}

void WrapperAndNestedDirectQuery() {
    PB::Writer request, routing;
    request.WriteVarint(1, Game);
    routing.WriteVarint(3, Game);
    routing.WriteFixed64(1, 123456789);
    routing.WriteFixed64(11, 987654321);
    Bytes body = request.Data(), header = routing.Data(), response, responseHeader;
    int directCalls = 0;
    const auto result = Steam760::DispatchQuery(
        "Cloud.GetAppFileChangelist#1", &body, &response, &header, &responseHeader,
        nullptr, access, [&] {
            Check(Number(header, 3) == 760 && Number(header, 1) == 123456789 &&
                      Number(header, 11) == 987654321,
                  "wrapper changes routing while keeping account and job correlation");
            int directFlags[] = {760, 0, 0, 0, 0};
            const auto inner = Steam760::DispatchQuery(
                "Cloud.GetAppFileChangelist#1", &body, &response, nullptr, nullptr,
                directFlags, access, [&] {
                    ++directCalls;
                    Check(Number(body, 1) == 760, "nested direct query is already scoped");
                    response = MixedChangelist().Data();
                    directFlags[2] = 1;
                    directFlags[3] = 1;
                    return true;
                });
            Check(inner && *inner, "nested direct query passes through once");
            Check(response == MixedChangelist().Data(), "nested 760 response is not filtered twice");
            PB::Writer replyHeader;
            replyHeader.WriteVarint(3, 760);
            replyHeader.WriteVarint(13, 1);
            replyHeader.WriteFixed64(11, 987654321);
            responseHeader = replyHeader.Data();
            return true;
        });
    Check(result && *result && directCalls == 1, "wrapper uses one original send with null flags");
    Check(body == request.Data() && header == routing.Data(), "wrapper input bytes are restored");
    Check(Number(responseHeader, 3) == Game && Number(responseHeader, 13) == 1 &&
              Number(responseHeader, 11) == 987654321,
          "response routing returns to the game while result and job remain native");
    CheckChangelist(response);
}

void QueryWhitelist() {
    for (const auto* method : {"Cloud.ClientGetAppQuotaUsage#1", "Cloud.GetUploadServerInfo#1"}) {
        PB::Writer request, reply;
        request.WriteVarint(1, Game);
        reply.WriteVarint(1, 12345);
        reply.WriteFixed64(90, 987654321);
        Bytes body = request.Data(), response;
        int flags[] = {static_cast<int>(Game), 0, 0, 0};
        int calls = 0;
        const auto result = Steam760::DispatchQuery(method, &body, &response, nullptr, nullptr,
            flags, access, [&] {
                ++calls;
                Check(Number(body, 1) == 760, "query whitelist rewrites its AppID field");
                response = reply.Data();
                flags[3] = 1;
                return true;
            });
        Check(result && *result && calls == 1 && response == reply.Data(),
              "quota and upload-server metadata use the original response unchanged");
        Check(body == request.Data(), "query whitelist restores request");
    }
}

void NativeFailuresRemainFailures() {
    for (const bool wrapper : {false, true}) {
        for (const bool sent : {false, true}) {
            PB::Writer request, routing, failure;
            request.WriteVarint(1, Game);
            routing.WriteVarint(3, Game);
            failure.WriteVarint(3, 760);
            failure.WriteVarint(13, 5);
            Bytes body = request.Data(), header = routing.Data();
            Bytes response{0xff}, responseHeader;
            int flags[] = {static_cast<int>(Game), 17, 18, 19, 20};
            const auto result = Steam760::DispatchQuery("Cloud.GetAppFileChangelist#1",
                &body, &response, wrapper ? &header : nullptr,
                wrapper ? &responseHeader : nullptr, wrapper ? nullptr : flags,
                access, [&] {
                    flags[2] = 7;
                    flags[3] = 5;
                    responseHeader = failure.Data();
                    return sent;
                });
            Check(result && *result == sent, "native transport and server error retain their result");
            Check(response == Bytes{0xff} && responseHeader == failure.Data(),
                  "error response is not parsed or rewritten as successful data");
            Check(flags[2] == 7 && flags[3] == 5 && flags[0] == static_cast<int>(Game),
                  "native error flags are retained while input routing is restored");
            Check(body == request.Data() && header == routing.Data(),
                  "failure restores original body and header");
        }
    }
}

void PassThroughAndActiveMethods() {
    for (const uint32_t app : {uint32_t(760), uint32_t(123)}) {
        PB::Writer request;
        request.WriteVarint(1, app);
        Bytes body = request.Data(), response{0xff};
        int calls = 0;
        const auto result = Steam760::DispatchQuery("Cloud.GetAppFileChangelist#1",
            &body, &response, nullptr, nullptr, nullptr, access, [&] {
                ++calls;
                return true;
            });
        Check(result && *result && calls == 1 && body == request.Data() && response == Bytes{0xff},
              "760 and unmanaged queries retain native transport without parsing its output");
    }
    for (const auto* method : {
             "Cloud.ClientBeginFileUpload#1", "Cloud.ClientCommitFileUpload#1",
             "Cloud.ClientFileDownload#1", "Cloud.ClientDeleteFile#1",
             "Cloud.BeginAppUploadBatch#1", "Cloud.CompleteAppUploadBatchBlocking#1",
             "Cloud.BeginHTTPUpload#1", "Cloud.CommitHTTPUpload#1", "Cloud.Delete#1",
             "Cloud.SignalAppLaunchIntent#1", "Cloud.SuspendAppSession#1",
             "Cloud.ResumeAppSession#1", "Cloud.EnumerateUserFiles#1",
             "Cloud.Unknown#1", "Player.GetUserStats#1"}) {
        int calls = 0;
        const auto result = Steam760::DispatchQuery(method, nullptr, nullptr, nullptr,
            nullptr, nullptr, access, [&] { ++calls; return true; });
        Check(!result && calls == 0, "non-query methods remain owned by the existing runtime");
    }
}

void InvalidAndExceptionPaths() {
    PB::Writer request, routing;
    request.WriteVarint(1, Game);
    routing.WriteVarint(3, Game);
    Bytes body{0xff}, header = routing.Data(), response;
    int flags[] = {static_cast<int>(Game), 0, 0, 0};
    int calls = 0;
    auto result = Steam760::DispatchQuery("Cloud.GetAppFileChangelist#1", &body, &response,
        &header, nullptr, flags, access, [&] { ++calls; return true; });
    Check(result && !*result && calls == 0, "malformed query is rejected before sending");

    body = request.Data();
    result = Steam760::DispatchQuery("Cloud.GetAppFileChangelist#1", &body, &response,
        &header, nullptr, flags, access, [&] {
            response = {0xff};
            flags[3] = 1;
            return true;
        });
    Check(result && !*result && body == request.Data() && header == routing.Data(),
          "malformed successful response fails while restoring caller input");

    auto unknownResult = access;
    unknownResult.result = [](void*, int*) -> std::optional<int32_t> { return std::nullopt; };
    result = Steam760::DispatchQuery("Cloud.GetAppFileChangelist#1", &body, &response,
        &header, nullptr, flags, unknownResult, [&] {
            response = MixedChangelist().Data();
            return true;
        });
    Check(result && !*result && body == request.Data() && header == routing.Data(),
          "unknown native result cannot expose an unfiltered 760 response as successful");

    unknownResult.result = [](void*, int*) -> std::optional<int32_t> { return 0; };
    result = Steam760::DispatchQuery("Cloud.GetAppFileChangelist#1", &body, &response,
        &header, nullptr, flags, unknownResult, [&] {
            response = MixedChangelist().Data();
            return true;
        });
    Check(result && !*result && body == request.Data() && header == routing.Data(),
          "an unwritten zero result cannot expose an unfiltered 760 response");

    bool threw = false;
    try {
        Steam760::DispatchQuery("Cloud.GetAppFileChangelist#1", &body, &response,
            &header, nullptr, flags, access, [&]() -> bool {
                Check(Number(body, 1) == 760 && Number(header, 3) == 760,
                      "throwing transport sees rewritten request");
                throw std::runtime_error("native fixture failure");
            });
    } catch (const std::runtime_error&) {
        threw = true;
    }
    Check(threw && body == request.Data() && header == routing.Data() &&
              flags[0] == static_cast<int>(Game),
          "exception unwinding restores request bytes and routing");
}
} // namespace

int main() {
    try {
        WorkshopFileDetailsStayNative();
        NativeUgcTransportResults();
        NonYieldingLoginQuery();
        WrapperAndNestedDirectQuery();
        QueryWhitelist();
        NativeFailuresRemainFailures();
        PassThroughAndActiveMethods();
        InvalidAndExceptionPaths();
        std::printf("steam760 query tests: %d checks passed\n", checks);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAILED: %s\n", error.what());
        return 1;
    }
}
