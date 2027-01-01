#include "cloud_rpc_backend.h"
#include "steam760_runtime.h"

#include <cstdio>
#include <stdexcept>
#include <string>
#include <thread>

namespace {
using CloudRpc::Bytes;
constexpr uint32_t Game = 4459590;
int checks = 0;
int configured = 0, activeCalls = 0, validations = 0, finished = 0, shutdowns = 0;
uint32_t activeApp = 0, activeAccount = 0, completionAccount = 0;
int32_t validationResult = 1, activeResult = 1;
std::string activeMethod;
Bytes activeBody;
void* unreadableObject = nullptr;
CloudRpc::Context configuredContext;

void Check(bool value, const char* message) {
    ++checks;
    if (!value) throw std::runtime_error(message);
}

Bytes CopyFields(const std::vector<PB::Field>& fields) {
    PB::Writer writer;
    for (const auto& field : fields) {
        switch (field.wireType) {
        case PB::Varint: writer.WriteVarint(field.fieldNum, field.varintVal); break;
        case PB::Fixed64: writer.WriteFixed64(field.fieldNum, field.varintVal); break;
        case PB::Fixed32: writer.WriteFixed32(field.fieldNum, static_cast<uint32_t>(field.varintVal)); break;
        case PB::LengthDelimited: writer.WriteBytes(field.fieldNum, field.data, field.dataLen); break;
        }
    }
    return writer.Data();
}

uint64_t Number(const Bytes& bytes, uint32_t number) {
    const auto fields = PB::Parse(bytes.data(), bytes.size());
    const auto* field = PB::FindField(fields, number);
    return field ? field->varintVal : 0;
}

bool Read(void* object, Bytes& bytes) {
    if (object == unreadableObject) return false;
    bytes = *static_cast<Bytes*>(object);
    return true;
}

bool Write(void* object, const Bytes& bytes) {
    *static_cast<Bytes*>(object) = bytes;
    return true;
}

std::optional<int32_t> Result(void* header, int* flags) {
    if (header) return static_cast<int32_t>(Number(*static_cast<Bytes*>(header), 13));
    return flags ? std::optional<int32_t>(flags[3]) : std::nullopt;
}

bool WriteResponse(const CloudIntercept::RpcResult& result, void* body,
                   void* header, int* flags, bool wrapper) {
    if (!body) return false;
    Write(body, result.body.Data());
    if (header) {
        PB::Writer reply;
        reply.WriteVarint(13, result.eresult);
        Write(header, reply.Data());
    }
    if (flags) {
        flags[2] = wrapper ? 0 : 1;
        flags[3] = result.eresult;
        if (!wrapper) flags[4] = 0;
    }
    return true;
}

const CloudRpc::NativeAccess access{Read, Write, Result, WriteResponse};

CloudRpc::Context Context(uint32_t& account, uint32_t& managedGame) {
    return {"fixture-steam", [&] { return account; },
        [&](uint32_t observed) { account = observed; },
        [&](uint32_t app) { return app == managedGame; }};
}

PB::Writer AppRequest(uint32_t app) {
    PB::Writer request;
    request.WriteVarint(1, app);
    return request;
}

PB::Writer Changelist() {
    PB::Writer response, own, other;
    response.WriteVarint(1, 77);
    own.WriteString(1, "st/4459590/slot.sav");
    own.WriteVarint(3, 1700000123);
    own.WriteVarint(4, 42);
    response.WriteSubmessage(2, own);
    other.WriteString(1, "st/999/other.sav");
    response.WriteSubmessage(2, other);
    return response;
}

void FactoryAndContext() {
    uint32_t account = 123, managed = Game;
    const int before = configured;
    for (const auto* provider : {"folder", "webdav", "s3", "gdrive", "unknown"})
        Check(!CloudRpc::CreateBackend(provider, Context(account, managed)),
              "repository providers retain the core's existing RPC handlers");
    Check(configured == before, "repository selection never configures the 760 runtime");
    const auto backend = CloudRpc::CreateBackend("steam760", Context(account, managed));
    Check(backend && configured == before + 1 && configuredContext.steamPath == "fixture-steam",
          "760 selection configures its runtime with the host context");
    Check(backend->IsReservedApp(760) && !backend->IsReservedApp(Game),
          "the native storage AppID is excluded by the selected adapter");
    Check(configuredContext.isManagedApp(Game), "capturing host predicate is retained");
    managed = 999;
    Check(configuredContext.isManagedApp(999) && !configuredContext.isManagedApp(Game),
          "host game-list changes remain visible through the injected predicate");
    backend->Shutdown();
    Check(shutdowns == 1, "selected adapter closes its runtime");
}

void DirectAndWrapperQueries() {
    uint32_t account = 123, managed = Game;
    const auto backend = CloudRpc::CreateBackend("steam760", Context(account, managed));
    for (const bool wrapper : {false, true}) {
        auto request = AppRequest(Game);
        PB::Writer routing;
        routing.WriteFixed64(1, 0x11000010000007bULL);
        routing.WriteVarint(3, Game);
        routing.WriteFixed64(11, 987654321);
        Bytes body = request.Data(), header = routing.Data(), response, responseHeader;
        int flags[] = {static_cast<int>(Game), 17, 18, 19, 20};
        const auto caller = std::this_thread::get_id();
        const int activeBefore = activeCalls;
        int originalCalls = 0;
        CloudRpc::NativeCall call{"Cloud.GetAppFileChangelist#1", &body, &response,
            wrapper ? &header : nullptr, wrapper ? &responseHeader : nullptr,
            wrapper ? nullptr : flags, wrapper};
        Check(backend->Request(call, access, [&](int* queryFlags) {
            ++originalCalls;
            Check(std::this_thread::get_id() == caller,
                  "query original transport remains on its caller thread");
            Check(Number(body, 1) == 760, "query is scoped to native storage");
            if (wrapper) {
                Check(Number(header, 3) == 760 && Number(header, 11) == 987654321,
                      "wrapper routing changes without losing job correlation");
                PB::Writer reply;
                reply.WriteVarint(3, 760);
                reply.WriteVarint(13, 1);
                reply.WriteFixed64(11, 987654321);
                responseHeader = reply.Data();
            } else {
                Check(queryFlags == flags && flags[0] == 760,
                      "direct query uses the caller's routing and result flags");
                queryFlags[2] = 1;
                queryFlags[3] = 1;
            }
            response = Changelist().Data();
            return true;
        }), "native query succeeds through the adapter");
        Check(originalCalls == 1 && activeCalls == activeBefore,
              "queries never create a second active Steam call");
        Check(body == request.Data() && header == routing.Data() && flags[0] == static_cast<int>(Game),
              "query caller input and routing are restored");
        const auto fields = PB::Parse(response.data(), response.size());
        int ownFiles = 0;
        for (const auto& field : fields) {
            if (field.fieldNum != 2) continue;
            ++ownFiles;
            Check(PB::GetString(PB::Parse(field.data, field.dataLen), 1) == "slot.sav",
                  "adapter returns only the original game's relative filename");
        }
        Check(ownFiles == 1 && Number(response, 1) == 77,
              "query filtering retains the server change number");
        if (wrapper)
            Check(Number(responseHeader, 3) == Game && Number(responseHeader, 13) == 1,
                  "wrapper response routing returns to the game");
        else
            Check(flags[2] == 1 && flags[3] == 1 && flags[1] == 17 && flags[4] == 20,
                  "restoration preserves native query result fields");
    }
}

void NullFlagsAndPassthrough() {
    uint32_t account = 123, managed = Game;
    const auto backend = CloudRpc::CreateBackend("steam760", Context(account, managed));
    Bytes body = AppRequest(Game).Data(), response;
    Check(backend->Request({"Cloud.ClientGetAppQuotaUsage#1", &body, &response}, access,
        [&](int* flags) {
            Check(flags != nullptr && flags[0] == 760,
                  "null-flags direct query receives temporary result storage");
            flags[3] = 1;
            response = AppRequest(55).Data();
            return true;
        }), "null-flags query still observes server success");

    for (const auto* method : {"Cloud.Unrecognized#1", "Cloud.ClientBeginFileUpload#1"}) {
        body = AppRequest(999).Data();
        const auto before = body;
        Check(backend->Request({method, &body, &response}, access, [&](int* flags) {
            Check(!flags && body == before, "active/unmanaged passthrough retains original null flags");
            return false;
        }) == false, "passthrough retains the original transport's failure");
    }

    auto ugcAccess = access;
    ugcAccess.serialize = [](void*, Bytes&) -> bool {
        throw std::runtime_error("Workshop passthrough must not read caller protobufs");
    };
    Check(backend->Request({"Cloud.GetFileDetails#2", nullptr}, ugcAccess,
        [](int*) { return true; }), "Workshop file details retain native routing and transport");
}

void ServerQueryErrorsSurvive() {
    uint32_t account = 123, managed = Game;
    const auto backend = CloudRpc::CreateBackend("steam760", Context(account, managed));
    Bytes body = AppRequest(Game).Data(), response = Changelist().Data();
    int flags[] = {static_cast<int>(Game), 0, 0, 0, 0};
    const auto untouched = response;
    Check(backend->Request({"Cloud.GetAppFileChangelist#1", &body, &response,
            nullptr, nullptr, flags}, access, [&](int*) {
        flags[2] = 7;
        flags[3] = 15;
        return true;
    }), "a successful transport with a server error is forwarded as received");
    Check(flags[0] == static_cast<int>(Game) && flags[2] == 7 && flags[3] == 15 &&
              response == untouched,
          "server failure is not converted into a successful filtered inventory");
}

void ActiveDispatchAndHeaderAccount() {
    uint32_t account = 123, managed = Game;
    const auto backend = CloudRpc::CreateBackend("steam760", Context(account, managed));
    PB::Writer request, routing;
    request.WriteVarint(1, Game);
    request.WriteString(6, "slot.sav");
    routing.WriteFixed64(1, 0x1100001000001c8ULL); // AccountID 456.
    Bytes body = request.Data(), header = routing.Data(), response, responseHeader;
    int flags[] = {static_cast<int>(Game), 0, 0, 0, 0};
    const int before = activeCalls;
    Check(backend->ExtractAppId("Cloud.ClientBeginFileUpload#1", body) == Game,
          "wrapper probing uses the adapter's request schema");
    Check(backend->Request({"Cloud.ClientBeginFileUpload#1", &body, &response,
            &header, &responseHeader, flags, true}, access,
        [](int*) -> bool { throw std::runtime_error("active upload must not send the game request"); }),
        "active transfer writes the selected runtime's response");
    Check(activeCalls == before + 1 && activeApp == Game && activeAccount == 456 &&
              activeBody == request.Data() && body == request.Data() && header == routing.Data(),
          "active runtime receives the original payload and wrapper account without mutation");
    Check(activeMethod == "Cloud.ClientBeginFileUpload#1" && flags[2] == 0 && flags[3] == 1 &&
              Number(responseHeader, 13) == 1,
          "wrapper response completion follows the platform response contract");

    unreadableObject = &header;
    const int after = activeCalls;
    Check(backend->Request({"Cloud.ClientBeginFileUpload#1", &body, &response,
            &header, &responseHeader, flags, true}, access,
        [](int*) -> bool { throw std::runtime_error("unreadable header cannot fall through"); }) &&
              flags[3] == 2 && activeCalls == after,
          "failed wrapper-header serialization returns failure without running a transfer");
    unreadableObject = nullptr;
}

void FailedUploadReplies() {
    uint32_t account = 123, managed = Game;
    const auto backend = CloudRpc::CreateBackend("steam760", Context(account, managed));
    PB::Writer commit, batch = AppRequest(Game);
    commit.WriteVarint(1, 1);
    commit.WriteVarint(2, Game);
    commit.WriteString(3, std::string(20, 's'));
    commit.WriteString(4, "slot.sav");
    batch.WriteVarint(2, 77);
    batch.WriteVarint(3, 1);
    const auto unexpectedForward = [](int*) -> bool {
        throw std::runtime_error("private upload failures must not fall through");
    };
    for (const auto* method : {CloudIntercept::RPC_COMMIT_UPLOAD, CloudIntercept::RPC_COMPLETE_BATCH}) {
        const bool file = std::string_view(method) == CloudIntercept::RPC_COMMIT_UPLOAD;
        Bytes request = file ? commit.Data() : batch.Data();
        const Bytes failureBody = file ? Bytes{0x08, 0x00} : Bytes{};
        activeResult = file ? 5 : 2;
        Bytes response, header;
        int flags[] = {static_cast<int>(Game), 0, 0, 1, 0};
        Check(backend->Request({method, &request, &response, nullptr, nullptr, flags}, access,
                               unexpectedForward) && flags[3] == activeResult && response == failureBody,
              "direct response carries the failed upload result in flags");
        Check(backend->Request({method, &request, &response, nullptr, &header, nullptr, true},
                               access, unexpectedForward) && Number(header, 13) == activeResult &&
              response == failureBody, "wrapper response carries the failed upload result in its header");

        response = {0x08, 0x01};
        const bool sent = backend->Request({method, &request, &response}, access, unexpectedForward);
        Check(response == failureBody, "a failed direct upload replaces any stale success body");
        Check(sent == file, "a failed empty batch response without status flags must signal failure");
    }
    activeResult = 1;
}

void NonblockingCompletionAndRetry() {
    uint32_t account = 123, managed = Game;
    const auto backend = CloudRpc::CreateBackend("steam760", Context(account, managed));
    PB::Writer request, routing;
    request.WriteVarint(1, Game);
    request.WriteVarint(2, 77);
    request.WriteVarint(3, 1);
    routing.WriteVarint(3, Game);
    Bytes body = request.Data(), header = routing.Data();
    int flags[] = {static_cast<int>(Game), 0, 0, 0, 0};
    const auto caller = std::this_thread::get_id();
    int sent = 0;
    const int activeBefore = activeCalls, finishBefore = finished;
    bool accepted = false;
    const auto dispatch = [&] {
        return backend->Notification({"Cloud.CompleteAppUploadBatch#1", &body, nullptr,
                &header, nullptr, flags, true}, access, [&] {
            ++sent;
            Check(std::this_thread::get_id() == caller && Number(body, 1) == 760 &&
                      Number(header, 3) == 760 && flags[0] == 760,
                  "completion uses the current thread's original notification transport");
            return accepted;
        });
    };
    validationResult = 2;
    Check(!dispatch() && sent == 0 && finished == finishBefore && flags[3] == 2,
          "local batch failure prevents send and preserves retry state");
    validationResult = 1;
    Check(!dispatch() && sent == 1 && finished == finishBefore,
          "rejected native send retains pending batch state");
    accepted = true;
    Check(dispatch() && sent == 2 && finished == finishBefore + 1 && completionAccount == account,
          "accepted notification clears batch state using the injected account");
    Check(activeCalls == activeBefore && body == request.Data() && header == routing.Data() &&
              flags[0] == static_cast<int>(Game),
          "completion never waits for active IPC and restores caller state on every path");
}

void DirectNotificationAndNestedQuery() {
    uint32_t account = 123, managed = Game;
    const auto backend = CloudRpc::CreateBackend("steam760", Context(account, managed));
    PB::Writer conflict;
    conflict.WriteVarint(1, Game);
    conflict.WriteVarint(2, 1);
    Bytes body = conflict.Data();
    int flags[] = {static_cast<int>(Game), 0, 0, 0, 0};
    const int before = activeCalls;
    const auto caller = std::this_thread::get_id();
    Check(backend->Notification({"Cloud.ClientConflictResolution#1", &body, nullptr,
            nullptr, nullptr, flags}, access, [&] {
        Check(std::this_thread::get_id() == caller && Number(body, 1) == 760 &&
                  Number(body, 2) == 1 && flags[0] == 760,
              "direct conflict preserves the choice and uses original caller transport");
        return true;
    }) && activeCalls == before && body == conflict.Data() && flags[0] == static_cast<int>(Game),
        "direct notification avoids active IPC and restores caller input");

    PB::Writer routing;
    routing.WriteVarint(3, Game);
    body = AppRequest(Game).Data();
    const auto originalBody = body;
    Bytes header = routing.Data(), response, responseHeader;
    int sends = 0;
    Check(backend->Request({"Cloud.GetAppFileChangelist#1", &body, &response,
            &header, &responseHeader, nullptr, true}, access, [&](int*) {
        int innerFlags[] = {760, 0, 0, 0, 0};
        const bool sent = backend->Request({"Cloud.GetAppFileChangelist#1", &body, &response,
                nullptr, nullptr, innerFlags}, access, [&](int*) {
            ++sends;
            response = Changelist().Data();
            innerFlags[3] = 1;
            return true;
        });
        Check(response == Changelist().Data(), "nested direct call leaves 760 inventory for its wrapper");
        PB::Writer reply;
        reply.WriteVarint(3, 760);
        reply.WriteVarint(13, 1);
        responseHeader = reply.Data();
        return sent;
    }) && sends == 1 && activeCalls == before && body == originalBody && header == routing.Data(),
        "nested wrapper/direct hook sends once and restores original input");
}
} // namespace

namespace Steam760Runtime {
void Configure(CloudRpc::Context context) {
    ++configured;
    configuredContext = std::move(context);
}

std::optional<CloudIntercept::RpcResult> Handle(const char* method, uint32_t app,
    uint32_t account, const std::vector<PB::Field>& fields) {
    ++activeCalls;
    activeMethod = method;
    activeApp = app;
    activeAccount = account;
    activeBody = CopyFields(fields);
    if (activeResult != CloudIntercept::kEResultOK) return FailureResponse(method, activeResult);
    PB::Writer response;
    response.WriteVarint(1, 1);
    return CloudIntercept::RpcResult(std::move(response), activeResult);
}

int32_t ValidateCompletion(uint32_t, uint32_t account, const std::vector<PB::Field>& fields) {
    ++validations;
    completionAccount = account;
    Check(Number(CopyFields(fields), 2) == 77, "completion receives original server batch ID");
    return validationResult;
}

void FinishCompletion(uint32_t, uint32_t account, const std::vector<PB::Field>&) {
    ++finished;
    completionAccount = account;
}

void Shutdown() { ++shutdowns; }
} // namespace Steam760Runtime

int main() {
    try {
        FactoryAndContext();
        DirectAndWrapperQueries();
        NullFlagsAndPassthrough();
        ServerQueryErrorsSurvive();
        ActiveDispatchAndHeaderAccount();
        FailedUploadReplies();
        NonblockingCompletionAndRetry();
        DirectNotificationAndNestedQuery();
        std::printf("Cloud RPC backend passed (%d checks).\n", checks);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAILED: %s\n", error.what());
        return 1;
    }
}
