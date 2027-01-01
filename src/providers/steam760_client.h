// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace Steam760Native {

struct File {
    std::string name;
    uint64_t size = 0;
    uint64_t timestamp = 0;
    std::vector<uint8_t> sha;
};

struct QuotaUsage {
    uint64_t usedFiles = 0;
    uint64_t usedBytes = 0;
    uint64_t maxFiles = 0;
    uint64_t maxBytes = 0;
};

struct GameUploadProgress {
    const char* stage = "local";
    int retries = 0;
};

class Error : public std::runtime_error {
public:
    explicit Error(const std::string& message, int32_t result = 2, bool retryable = false)
        : std::runtime_error(message), result(result), retryable(retryable) {}
    int32_t result;
    bool retryable;
};

// Every instance owns its Steam pipe. AppID 760 is explicit in Cloud messages.
class Client final {
public:
    explicit Client(const std::string& steamPath);
    ~Client();
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    uint32_t AccountId() const;
    std::vector<uint8_t> Call(const char* method, const std::vector<uint8_t>& request);
    bool Notify(const char* method, const std::vector<uint8_t>& request);
    bool List(std::vector<File>& files);
    QuotaUsage QueryQuota();
    bool Read(const std::string& name, std::vector<uint8_t>& bytes,
              File* metadata = nullptr);
    bool Write(const std::string& name, const uint8_t* data, size_t length,
               uint64_t batchId = 0);
    bool WriteGame(const std::string& name, const std::vector<uint8_t>& bytes,
                   uint64_t timestamp, uint32_t platforms, uint64_t batchId,
                   GameUploadProgress& progress);
    bool Delete(const std::string& name, uint64_t batchId = 0);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace Steam760Native
