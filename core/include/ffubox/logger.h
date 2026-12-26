#pragma once

#include "ffubox/types.h"

#include <cstdint>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

namespace ffubox {

class Logger {
public:
    static Logger& Instance();

    void Configure(const std::string& log_file_path,
                   size_t max_ring_entries = 4096,
                   uint64_t max_file_bytes = 16ULL * 1024ULL * 1024ULL,
                   bool mirror_to_stderr = true);

    void SetTagFilter(uint32_t enabled_tag_mask);
    void Log(LogTag tag, const std::string& message);

    // Exact required diagnostic format:
    // [PROFILE][PID:TID] UNIMPL SSN=0xXXXX Name=<resolved> GuestPC=0x... Caller=<mod+rva> R0..R3=(...)
    void LogUnimplementedSyscall(const std::string& profile,
                                 uint32_t pid,
                                 uint32_t tid,
                                 uint32_t ssn,
                                 const std::string& resolved_name,
                                 GuestAddr guest_pc,
                                 const std::string& caller,
                                 uint32_t r0,
                                 uint32_t r1,
                                 uint32_t r2,
                                 uint32_t r3);

    std::vector<std::string> GetRecentLines() const;
    void ClearRingBuffer();
    void Flush();

private:
    Logger() = default;
    void RotateIfNeededLocked();

    mutable std::mutex mutex_;
    std::string log_path_;
    std::ofstream file_;
    uint64_t max_file_bytes_ = 16ULL * 1024ULL * 1024ULL;
    uint64_t current_file_bytes_ = 0;
    size_t max_ring_entries_ = 4096;
    size_t ring_head_ = 0;
    std::vector<std::string> ring_;
    uint32_t tag_mask_ = 0xFFFFFFFFu;
    bool mirror_to_stderr_ = true;
};

} // namespace ffubox
