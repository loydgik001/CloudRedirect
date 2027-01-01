#include "steam760_rpc.h"
#include "protobuf.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using Bytes = std::vector<uint8_t>;
constexpr uint32_t kGame = 264710;
int checks = 0;

void Check(bool condition, const char* description) {
    ++checks;
    if (!condition) {
        std::fprintf(stderr, "FAILED: %s\n", description);
        std::exit(1);
    }
}

std::vector<PB::Field> Parse(const Bytes& bytes) {
    return PB::Parse(bytes.data(), bytes.size());
}

uint64_t Integer(const std::vector<PB::Field>& fields, uint32_t number) {
    const auto* field = PB::FindField(fields, number);
    Check(field != nullptr, "expected integer field is present");
    return field->varintVal;
}

std::string Text(const std::vector<PB::Field>& fields, uint32_t number) {
    return std::string(PB::GetString(fields, number));
}

size_t Count(const std::vector<PB::Field>& fields, uint32_t number) {
    return static_cast<size_t>(std::count_if(fields.begin(), fields.end(),
        [number](const auto& field) { return field.fieldNum == number; }));
}

void RequestMethods() {
    struct RequestCase { const char* method; uint32_t app; uint32_t filename; };
    const RequestCase cases[] = {
        {"Cloud.GetAppFileChangelist#1", 1, 0},
        {"Cloud.ClientGetAppQuotaUsage#1", 1, 0},
        {"Cloud.BeginHTTPUpload#1", 1, 3},
        {"Cloud.ClientFileDownload#1", 1, 2},
        {"Cloud.ClientBeginFileUpload#1", 1, 6},
        {"Cloud.GetUploadServerInfo#1", 1, 0},
        {"Cloud.CommitHTTPUpload#1", 2, 4},
        {"Cloud.ClientCommitFileUpload#1", 2, 4},
        {"Cloud.ClientDeleteFile#1", 1, 2},
        {"Cloud.Delete#1", 2, 1},
        {"Cloud.CompleteAppUploadBatch#1", 1, 0},
        {"Cloud.CompleteAppUploadBatchBlocking#1", 1, 0},
        {"Cloud.SignalAppLaunchIntent#1", 1, 0},
        {"Cloud.SuspendAppSession#1", 1, 0},
        {"Cloud.ResumeAppSession#1", 1, 0},
        {"Cloud.SignalAppExitSyncDone#1", 1, 0},
        {"Cloud.ClientConflictResolution#1", 1, 0},
    };
    for (const auto& item : cases) {
        PB::Writer request;
        request.WriteVarint(item.app, kGame);
        if (item.filename) request.WriteString(item.filename, "dir/存档 1.sav");
        const auto result = Steam760::RewriteRequest(item.method, request.Data());
        Check(result.status == Steam760::RewriteStatus::Rewritten, item.method);
        Check(result.originalAppId == kGame, "original AppID retained for this call");
        const auto fields = Parse(result.body);
        Check(Integer(fields, item.app) == 760, "request routes to AppID 760");
        if (item.filename)
            Check(Text(fields, item.filename) == "st/264710/dir/存档 1.sav",
                  "request filename belongs to the original game's namespace");
        Check(Steam760::RewriteRequest(item.method, result.body).status ==
              Steam760::RewriteStatus::PassThrough, "nested original call does not re-prefix 760");
    }
}

void BatchAndOpaqueFields() {
    PB::Writer request;
    request.WriteVarint(1, kGame);
    request.WriteString(2, "desktop");
    request.WriteString(3, "%WinMyDocuments%/Game/save.bin");
    request.WriteString(3, "st/264710/name-is-really-this.sav");
    request.WriteString(4, "obsolete.sav");
    request.WriteVarint(5, 987654321);
    request.WriteVarint(6, 123456);
    PB::Writer unknown;
    unknown.WriteFixed32(90, 0x12345678);
    unknown.WriteFixed64(91, 0x1020304050607080ULL);
    const uint8_t opaque[] = {0, 0xff, 0x0b, 0x80};
    unknown.WriteBytes(92, opaque, sizeof(opaque));
    Bytes original = request.Data();
    original.insert(original.end(), unknown.Data().begin(), unknown.Data().end());
    // Unknown field 100 uses non-canonical, valid tag and value varints.
    const Bytes nonCanonical{0xa0, 0x86, 0x00, 0x81, 0x00};
    original.insert(original.end(), nonCanonical.begin(), nonCanonical.end());
    const auto before = original;
    const auto result = Steam760::RewriteRequest("Cloud.BeginAppUploadBatch#1", original);
    Check(result.status == Steam760::RewriteStatus::Rewritten, "batch rewrites");
    Check(original == before, "rewrite leaves source request bytes untouched");
    const auto fields = Parse(result.body);
    std::vector<std::string> uploads;
    for (const auto& field : fields)
        if (field.fieldNum == 3)
            uploads.emplace_back(reinterpret_cast<const char*>(field.data), field.dataLen);
    Check(uploads == std::vector<std::string>{
        "st/264710/%WinMyDocuments%/Game/save.bin",
        "st/264710/st/264710/name-is-really-this.sav"},
        "batch prefixes all names; a name resembling a namespace is still a name");
    Check(Text(fields, 4) == "st/264710/obsolete.sav", "batch deletion is scoped");
    Check(Integer(fields, 5) == 987654321 && Integer(fields, 6) == 123456,
          "batch client/build metadata retained");
    Bytes suffix = unknown.Data();
    suffix.insert(suffix.end(), nonCanonical.begin(), nonCanonical.end());
    Check(result.body.size() >= suffix.size() &&
          std::equal(suffix.rbegin(), suffix.rend(), result.body.rbegin()),
          "all unknown wire types and encodings retained byte-for-byte");
}

void PassThroughAndUnsupportedPagination() {
    PB::Writer request;
    request.WriteVarint(1, kGame);
    Check(Steam760::RewriteRequest("Player.StoreUserStats#1", request.Data()).status ==
          Steam760::RewriteStatus::PassThrough, "unrelated service passes through");
    PB::Writer report;
    report.WriteString(1, "cdn.example.invalid");
    Check(Steam760::RewriteRequest("Cloud.ExternalStorageTransferReport#1", report.Data()).status ==
          Steam760::RewriteStatus::PassThrough, "transfer report field 1 is host, not AppID");
    request.WriteVarint(3, 100);
    request.WriteVarint(4, 200);
    const auto paged = Steam760::RewriteRequest("Cloud.EnumerateUserFiles#1", request.Data());
    Check(paged.status == Steam760::RewriteStatus::Invalid && paged.body.empty(),
          "legacy enumeration rejected instead of returning an inaccurate per-game page");
    Check(Steam760::RewriteRequest("Cloud.ClientFileDownload#1", {}).status ==
          Steam760::RewriteStatus::PassThrough, "absent AppID does not invent a game");
}

void SharedUploadsStayNative() {
    struct UploadCase { const char* method; uint32_t filename, shared; };
    for (const auto& item : {
             UploadCase{"Cloud.BeginHTTPUpload#1", 3, 5},
             UploadCase{"Cloud.ClientBeginFileUpload#1", 6, 11}}) {
        for (const bool shared : {true, false}) {
            PB::Writer request;
            request.WriteVarint(1, kGame);
            request.WriteString(item.filename, "Workshop/content.zip");
            request.WriteVarint(item.shared, shared);
            const auto before = request.Data();
            const auto result = Steam760::RewriteRequest(item.method, before);
            Check(result.status == (shared ? Steam760::RewriteStatus::PassThrough :
                                             Steam760::RewriteStatus::Rewritten),
                  shared ? "public/shared uploads keep native Steam ownership" :
                           "private save uploads retain Steam760 redirection");
            Check(request.Data() == before, "upload routing does not mutate caller input");
            if (shared) {
                Check(result.body.empty(), "native shared upload has no rewritten request");
            } else {
                const auto fields = Parse(result.body);
                Check(Integer(fields, 1) == 760 &&
                          Text(fields, item.filename) == "st/264710/Workshop/content.zip" &&
                          Integer(fields, item.shared) == 0,
                      "private save retains its explicit false sharing flag");
            }
        }
        for (const bool last : {false, true}) {
            PB::Writer request;
            request.WriteVarint(1, kGame);
            request.WriteString(item.filename, "content.zip");
            request.WriteVarint(item.shared, !last);
            request.WriteVarint(item.shared, last);
            Check(Steam760::RewriteRequest(item.method, request.Data()).status ==
                      (last ? Steam760::RewriteStatus::PassThrough : Steam760::RewriteStatus::Rewritten),
                  "upload sharing follows protobuf last-one-wins semantics");
        }
        PB::Writer malformed;
        malformed.WriteVarint(1, kGame);
        malformed.WriteString(item.filename, "content.zip");
        malformed.WriteString(item.shared, "true");
        Check(Steam760::RewriteRequest(item.method, malformed.Data()).status ==
                  Steam760::RewriteStatus::Invalid,
              "malformed sharing flag is rejected at the protobuf boundary");
    }
}

void SingularAppIdUsesLastValue() {
    PB::Writer request;
    request.WriteVarint(1, 111);
    request.WriteVarint(1, kGame);
    request.WriteString(2, "slot.sav");
    const auto result = Steam760::RewriteRequest("Cloud.ClientFileDownload#1", request.Data());
    Check(result.status == Steam760::RewriteStatus::Rewritten && result.originalAppId == kGame,
          "duplicate singular AppID follows protobuf last-one-wins semantics");
    const auto fields = Parse(result.body);
    for (const auto& field : fields)
        if (field.fieldNum == 1) Check(field.varintVal == 760, "all duplicate routing values rewritten");
    Check(Text(fields, 2) == "st/264710/slot.sav", "last AppID chooses the filename namespace");
}

PB::Writer File(std::string_view name, std::optional<uint32_t> prefixIndex, uint32_t persist = 0) {
    PB::Writer file;
    file.WriteString(1, name);
    file.WriteString(2, "twenty-byte-sha1-hash");
    file.WriteVarint(3, 1700000123);
    file.WriteVarint(4, 4096);
    file.WriteVarint(5, persist);
    file.WriteVarint(6, 0xffffffff);
    if (prefixIndex) file.WriteVarint(7, *prefixIndex);
    file.WriteVarint(8, 0);
    file.WriteFixed32(90, 0xaabbccdd);
    return file;
}

void ChangelistNamespacesAndRootTokens() {
    PB::Writer reply;
    reply.WriteVarint(1, 9001);
    reply.WriteSubmessage(2, File("slot1.sav", 0, 2)); // tombstone
    reply.WriteSubmessage(2, File("slot1.sav", 1)); // another game's same leaf
    reply.WriteSubmessage(2, File("st/264710/%WinAppDataLocal%/Game/profile.bin", 2));
    reply.WriteSubmessage(2, File("264710/remote/third.sav", 3)); // split namespace
    reply.WriteSubmessage(2, File("st/2647100/remote/sibling.sav", 2));
    reply.WriteSubmessage(2, File("760/screenshots/image.jpg", 2));
    reply.WriteSubmessage(2, File("legacy-unscoped.sav", 2));
    reply.WriteSubmessage(2, File("INSIDE.sav", std::nullopt));
    reply.WriteSubmessage(2, File("savegame.txt", std::nullopt));
    reply.WriteSubmessage(2, File("cr/123/0/stats.json", std::nullopt));
    reply.WriteSubmessage(2, File("st/999/other.sav", std::nullopt));
    reply.WriteSubmessage(2, File("st/264710/remote/removed.sav", std::nullopt, 2));
    reply.WriteVarint(3, 1);
    reply.WriteString(4, "st/264710/%WinMyDocuments%/Subnautica/");
    reply.WriteString(4, "st/999/");
    reply.WriteString(4, "");
    reply.WriteString(4, "st/");
    reply.WriteString(5, "desktop");
    reply.WriteVarint(6, 600);
    reply.WriteFixed64(91, 0x1122334455667788ULL);

    Bytes out;
    Check(Steam760::RewriteResponse("Cloud.GetAppFileChangelist#1", kGame, reply.Data(), out),
          "namespace changelist adapts");
    const auto fields = Parse(out);
    Check(Count(fields, 2) == 4, "unindexed files cannot inherit the first game's directory");
    Check(Integer(fields, 1) == 9001 && Integer(fields, 3) == 1 && Integer(fields, 6) == 600,
          "shared change number, delta and build high water mark retained");
    Check(Text(fields, 5) == "desktop" && Integer(fields, 91) == 0x1122334455667788ULL,
          "machine table and unknown metadata retained");
    std::vector<std::string> prefixes;
    std::vector<std::vector<PB::Field>> files;
    for (const auto& field : fields) {
        if (field.fieldNum == 4)
            prefixes.emplace_back(reinterpret_cast<const char*>(field.data), field.dataLen);
        if (field.fieldNum == 2) files.push_back(PB::Parse(field.data, field.dataLen));
    }
    Check(prefixes == std::vector<std::string>{
        "%WinMyDocuments%/Subnautica/", "%WinAppDataLocal%/Game/", "remote/"},
        "prefix table preserves AutoCloud roots and contains only this game's paths");
    Check(Text(files[0], 1) == "slot1.sav" && Integer(files[0], 7) == 0,
          "first leaf and prefix index restored");
    Check(Integer(files[0], 5) == 2 && Integer(files[0], 90) == 0xaabbccdd,
          "tombstone and unknown per-file metadata retained");
    Check(Text(files[1], 1) == "profile.bin" && Integer(files[1], 7) == 1,
          "full filename is split into matching prefix/leaf");
    Check(Text(files[2], 1) == "third.sav" && Integer(files[2], 7) == 2,
          "namespace split across original prefix/leaf is handled");
    Check(Text(files[3], 1) == "removed.sav" && Integer(files[3], 7) == 2 && Integer(files[3], 5) == 2,
          "an unindexed full path keeps its own directory and deletion marker");

    Bytes second;
    Check(Steam760::RewriteResponse("Cloud.GetAppFileChangelist#1", 999, reply.Data(), second) &&
          Count(Parse(second), 2) == 2,
          "a separate game can consume the same server response without sharing files");
    Bytes empty;
    Check(Steam760::RewriteResponse("Cloud.GetAppFileChangelist#1", 888, reply.Data(), empty) &&
          Count(Parse(empty), 2) == 0 && Integer(Parse(empty), 1) == 9001,
          "a genuinely empty namespace preserves its server cursor");
}

void DownloadsAndQuotas() {
    PB::Writer download;
    download.WriteVarint(1, 760);
    download.WriteVarint(2, 4096);
    download.WriteString(4, "sha1");
    download.WriteString(7, "cloud.example.invalid");
    download.WriteString(8, "/opaque/path?signature=fixture");
    download.WriteVarint(9, 1);
    PB::Writer header;
    header.WriteString(1, "Content-Type");
    header.WriteString(2, "application/octet-stream");
    download.WriteSubmessage(10, header);
    PB::Writer expected;
    expected.WriteVarint(1, kGame);
    Bytes expectedDownload = expected.Data();
    const Bytes identity = {0x08, 0xf8, 0x05}; // appid=760
    expectedDownload.insert(expectedDownload.end(), download.Data().begin() + identity.size(), download.Data().end());
    Bytes out;
    Check(Steam760::RewriteResponse("Cloud.ClientFileDownload#1", kGame, download.Data(), out) &&
          out == expectedDownload, "download AppID restored while URL, SHA and HTTP headers retained exactly");

    PB::Writer quota;
    quota.WriteVarint(1, 500);
    quota.WriteVarint(2, 18000000);
    quota.WriteVarint(3, 10000);
    quota.WriteVarint(4, 200000000);
    Check(Steam760::RewriteResponse("Cloud.ClientGetAppQuotaUsage#1", kGame, quota.Data(), out) &&
          out == quota.Data(), "actual shared 760 quota passed through without invented capacity");
    PB::Writer commit;
    commit.WriteVarint(1, 0);
    Check(Steam760::RewriteResponse("Cloud.CommitHTTPUpload#1", kGame, commit.Data(), out) &&
          out == commit.Data(), "negative commit result never rewritten to success");
}

void UgcDetailsStayNative() {
    for (const auto* method : {"Cloud.GetFileDetails", "Cloud.GetFileDetails#1",
                               "Cloud.GetFileDetails#2"}) {
        for (const uint32_t app : {uint32_t(0), kGame, uint32_t(760)}) {
            PB::Writer request, detail, response;
            request.WriteVarint(1, 1234567890123456789ULL);
            if (app) request.WriteVarint(2, app);
            const auto result = Steam760::RewriteRequest(method, request.Data());
            Check(result.status == Steam760::RewriteStatus::PassThrough &&
                      result.originalAppId == 0 && result.body.empty(),
                  "UGC details are never claimed by the active save runtime");

            detail.WriteVarint(1, app);
            detail.WriteVarint(2, 1234567890123456789ULL);
            detail.WriteString(3, "Workshop/content.zip");
            detail.WriteVarint(5, 123456);
            detail.WriteString(6, "https://workshop.example.invalid/content.zip");
            response.WriteSubmessage(1, detail);
            response.WriteString(2, "rangecheck.example.invalid");
            Bytes out;
            Check(Steam760::RewriteResponse(method, kGame, response.Data(), out) &&
                      out == response.Data(),
                  "UGC detail replies retain game, handle, filename, nonzero size and download URL");
        }
    }
}

void RoutingHeader() {
    PB::Writer header;
    header.WriteFixed64(1, 76561198000000000ULL);
    header.WriteVarint(2, 1234);
    header.WriteVarint(3, kGame);
    header.WriteFixed64(10, 777);
    header.WriteFixed64(11, 888);
    header.WriteString(12, "Cloud.GetAppFileChangelist#1");
    header.WriteVarint(13, 15);
    header.WriteFixed32(90, 123);
    Bytes out;
    Check(Steam760::RewriteRoutingHeader(header.Data(), 760, out), "routing header rewrites");
    const auto fields = Parse(out);
    Check(Integer(fields, 3) == 760 && Integer(fields, 10) == 777 &&
          Integer(fields, 11) == 888 && Integer(fields, 13) == 15 && Integer(fields, 90) == 123,
          "header changes only routing; jobs, actual result and unknown fields retained");
    Bytes restored;
    Check(Steam760::RewriteRoutingHeader(out, kGame, restored) && restored == header.Data(),
          "routing header can be restored after original call");
    PB::Writer noRouting;
    noRouting.WriteFixed64(10, 777);
    Check(Steam760::RewriteRoutingHeader(noRouting.Data(), 760, out) && out == noRouting.Data(),
          "absent routing field remains absent");
    Check(Steam760::RewriteRoutingHeader({}, 760, out) && out.empty(), "empty header remains empty");
}

void MalformedPacketsAreAtomic() {
    PB::Writer valid;
    valid.WriteVarint(1, kGame);
    valid.WriteString(2, "slot.sav");
    const Bytes badTails[] = {
        {0x00}, // invalid field zero
        {0x48, 0x80}, // truncated varint
        {0x4a, 0x05, 0x00}, // length runs past packet
        {0x49, 0x00}, // truncated fixed64
        {0x4d, 0x00}, // truncated fixed32
        {0x4b, 0x4c}, // unsupported groups must not silently truncate
        {0x48, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x02}, // uint64 overflow
        {0x80, 0x80, 0x80, 0x80, 0x10, 0x00}, // field number exceeds protobuf limit
    };
    for (const auto& tail : badTails) {
        Bytes body = valid.Data();
        body.insert(body.end(), tail.begin(), tail.end());
        const auto result = Steam760::RewriteRequest("Cloud.ClientFileDownload#1", body);
        Check(result.status == Steam760::RewriteStatus::Invalid && result.body.empty(),
              "invalid request does not produce a partially rewritten packet");
        Bytes out{1, 2, 3};
        Check(!Steam760::RewriteResponse("Cloud.ClientFileDownload#1", kGame, body, out) &&
              out == Bytes({1, 2, 3}), "invalid response leaves caller's output untouched");
    }
    PB::Writer wrongType;
    wrongType.WriteString(1, "264710");
    wrongType.WriteString(2, "slot.sav");
    Check(Steam760::RewriteRequest("Cloud.ClientFileDownload#1", wrongType.Data()).status ==
          Steam760::RewriteStatus::Invalid, "wrong AppID wire type rejected");
    PB::Writer emptyName;
    emptyName.WriteVarint(1, kGame);
    emptyName.WriteString(2, "");
    Check(Steam760::RewriteRequest("Cloud.ClientFileDownload#1", emptyName.Data()).status ==
          Steam760::RewriteStatus::Invalid, "empty filename is not turned into a namespace directory");
    PB::Writer badIndex;
    badIndex.WriteSubmessage(2, File("slot.sav", 9));
    badIndex.WriteString(4, "st/264710/");
    Bytes out{1, 2, 3};
    Check(!Steam760::RewriteResponse("Cloud.GetAppFileChangelist#1", kGame, badIndex.Data(), out) &&
          out == Bytes({1, 2, 3}), "invalid prefix index cannot produce an authoritative partial manifest");
}

} // namespace

int main() {
    SharedUploadsStayNative();
    RequestMethods();
    BatchAndOpaqueFields();
    PassThroughAndUnsupportedPagination();
    SingularAppIdUsesLastValue();
    ChangelistNamespacesAndRootTokens();
    DownloadsAndQuotas();
    UgcDetailsStayNative();
    RoutingHeader();
    MalformedPacketsAreAtomic();
    std::printf("Steam760 RPC tests passed (%d checks).\n", checks);
    return 0;
}
