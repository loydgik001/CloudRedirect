#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>

#include "sc_resolver.h"

#include <array>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <stdexcept>

namespace Log {
void Write(const char*, ...) {}
}

namespace {
void Check(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

struct Image {
    unsigned char* bytes = nullptr;
    HMODULE module = nullptr;
    ~Image() {
        if (module) FreeLibrary(module);
        else if (bytes) VirtualFree(bytes, 0, MEM_RELEASE);
    }
};

void Put32(unsigned char* destination, int32_t value) {
    std::memcpy(destination, &value, sizeof(value));
}

void SyntheticImage(Image& image) {
    constexpr size_t imageSize = 0x6000;
    image.bytes = static_cast<unsigned char*>(VirtualAlloc(
        nullptr, imageSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    Check(image.bytes != nullptr, "allocate isolated PE image");
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(image.bytes);
    dos->e_magic = IMAGE_DOS_SIGNATURE;
    dos->e_lfanew = 0x100;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(image.bytes + dos->e_lfanew);
    nt->Signature = IMAGE_NT_SIGNATURE;
    nt->FileHeader.Machine = IMAGE_FILE_MACHINE_AMD64;
    nt->FileHeader.NumberOfSections = 3;
    nt->FileHeader.SizeOfOptionalHeader = sizeof(IMAGE_OPTIONAL_HEADER64);
    nt->OptionalHeader.Magic = IMAGE_NT_OPTIONAL_HDR64_MAGIC;
    nt->OptionalHeader.SizeOfImage = imageSize;
    auto* sections = IMAGE_FIRST_SECTION(nt);
    const std::array<const char*, 3> names{".text", ".rdata", ".data"};
    const std::array<DWORD, 3> addresses{0x1000, 0x4000, 0x5000};
    for (size_t i = 0; i < names.size(); ++i) {
        std::memcpy(sections[i].Name, names[i], std::strlen(names[i]));
        sections[i].VirtualAddress = addresses[i];
        sections[i].Misc.VirtualSize = i == 0 ? 0x2000 : 0x1000;
    }

    // The shortened lookup prefix also occurs inside an unrelated function.
    constexpr unsigned char shortened[]{
        0x44, 0x8B, 0x41, 0x28, 0x44, 0x8B, 0xCA, 0x41, 0x83, 0xF8, 0xFF,
        0xC3};
    constexpr unsigned char lookup[]{
        0x44, 0x8B, 0x41, 0x28, 0x44, 0x8B, 0xCA, 0x41, 0x83, 0xF8, 0xFF,
        0x74, 0x4E, 0x4C, 0x8B, 0x59, 0x40, 0xC3};
    std::memcpy(image.bytes + 0x1080, shortened, sizeof(shortened));
    std::memcpy(image.bytes + 0x1180, lookup, sizeof(lookup));

    for (int32_t i = 0; i < 12; ++i) {
        const int32_t rva = 0x1400 + i * 32;
        unsigned char* callsite = image.bytes + rva;
        constexpr unsigned char load[]{0x48, 0x8B, 0x1D};
        constexpr unsigned char cache[]{0x48, 0x8D, 0x8B};
        std::memcpy(callsite, load, sizeof(load));
        Put32(callsite + 3, 0x5080 - (rva + 7));
        std::memcpy(callsite + 7, cache, sizeof(cache));
        Put32(callsite + 10, 0x1368);
        callsite[14] = 0xE8;
        Put32(callsite + 15, 0x1180 - (rva + 19));
        callsite[19] = 0xC3;
    }
}
}

int wmain(int argc, wchar_t** argv) {
    try {
        Image image;
        if (argc == 3 && std::wcscmp(argv[1], L"--module") == 0) {
            // Map code and relocations without executing Steam's initialization.
            image.module = LoadLibraryExW(argv[2], nullptr, DONT_RESOLVE_DLL_REFERENCES);
            Check(image.module != nullptr, "map Steam module without initialization");
            image.bytes = reinterpret_cast<unsigned char*>(image.module);
        } else {
            Check(argc == 1, "expected no arguments or --module <dll>");
            SyntheticImage(image);
        }
        const auto base = reinterpret_cast<uintptr_t>(image.bytes);
        const auto resolved = ScResolver::Resolve(base);
        Check(resolved.getAppInfo != 0, "resolve the current AppInfo lookup");
        Check(resolved.engineOffAppInfoCache != 0, "derive cache offset from lookup callers");
        Check(resolved.globalEngine != 0, "resolve engine global from the derived cache offset");
        if (!image.module) {
            Check(resolved.getAppInfo == base + 0x1180, "ignore an unrelated shortened lookup prefix");
            Check(resolved.engineOffAppInfoCache == 0x1368, "derive the new engine cache layout");
            Check(resolved.globalEngine == base + 0x5080, "resolve the callers' engine global");
        }
        std::printf("GetAppInfo=0x%llX cache=0x%X GlobalEngine=0x%llX\n",
            static_cast<unsigned long long>(resolved.getAppInfo - base),
            resolved.engineOffAppInfoCache,
            static_cast<unsigned long long>(resolved.globalEngine - base));
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAIL: %s\n", error.what());
        return 1;
    }
}
