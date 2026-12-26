#include "ffubox/logger.h"

#include <cstdio>
#include <filesystem>
#include <iomanip>
#include <sstream>

#ifdef __ANDROID__
#include <android/log.h>
#endif

namespace ffubox {

Logger& Logger::Instance() {
    static Logger instance;
    return instance;
}

void Logger::Configure(const std::string& log_file_path,
                       size_t max_ring_entries,
                       uint64_t max_file_bytes,
                       bool mirror_to_stderr) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (file_.is_open()) {
        file_.flush();
        file_.close();
    }
    log_path_ = log_file_path;
    max_ring_entries_ = max_ring_entries > 0 ? max_ring_entries : 1;
    max_file_bytes_ = max_file_bytes;
    mirror_to_stderr_ = mirror_to_stderr;
    current_file_bytes_ = 0;

    if (!log_path_.empty()) {
        std::filesystem::path p(log_path_);
        if (p.has_parent_path()) {
            std::error_code ec;
            std::filesystem::create_directories(p.parent_path(), ec);
        }
        file_.open(log_path_, std::ios::out | std::ios::app);
        if (file_.is_open()) {
            file_.seekp(0, std::ios::end);
            const auto pos = file_.tellp();
            if (pos > 0) {
                current_file_bytes_ = static_cast<uint64_t>(pos);
            }
        }
    }
}

void Logger::SetTagFilter(uint32_t enabled_tag_mask) {
    std::lock_guard<std::mutex> lock(mutex_);
    tag_mask_ = enabled_tag_mask;
}

void Logger::RotateIfNeededLocked() {
    if (log_path_.empty() || !file_.is_open() || max_file_bytes_ == 0) {
        return;
    }
    if (current_file_bytes_ < max_file_bytes_) {
        return;
    }
    file_.close();
    std::error_code ec;
    const std::string backup = log_path_ + ".1";
    std::filesystem::remove(backup, ec);
    std::filesystem::rename(log_path_, backup, ec);
    file_.open(log_path_, std::ios::out | std::ios::trunc);
    current_file_bytes_ = 0;
}

void Logger::Log(LogTag tag, const std::string& message) {
    std::lock_guard<std::mutex> lock(mutex_);
    const uint32_t bit = 1u << static_cast<uint32_t>(tag);
    if ((tag_mask_ & bit) == 0) {
        return;
    }

    std::ostringstream oss;
    oss << "[" << LogTagName(tag) << "] " << message;
    const std::string line = oss.str();

    if (ring_.size() < max_ring_entries_) {
        ring_.push_back(line);
    } else {
        ring_[ring_head_] = line;
        ring_head_ = (ring_head_ + 1) % max_ring_entries_;
    }

    if (file_.is_open()) {
        RotateIfNeededLocked();
        file_ << line << '\n';
        current_file_bytes_ += line.size() + 1;
    }

#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_INFO, "FFUBox", "%s", line.c_str());
#else
    if (mirror_to_stderr_) {
        std::fprintf(stderr, "%s\n", line.c_str());
    }
#endif
}

void Logger::LogUnimplementedSyscall(const std::string& profile,
                                     uint32_t pid,
                                     uint32_t tid,
                                     uint32_t ssn,
                                     const std::string& resolved_name,
                                     GuestAddr guest_pc,
                                     const std::string& caller,
                                     uint32_t r0,
                                     uint32_t r1,
                                     uint32_t r2,
                                     uint32_t r3) {
    std::ostringstream oss;
    oss << "[" << profile << "][" << pid << ":" << tid << "] "
        << "UNIMPL SSN=0x" << std::uppercase << std::hex << std::setw(4) << std::setfill('0') << ssn
        << " Name=" << (resolved_name.empty() ? "<unknown>" : resolved_name)
        << " GuestPC=0x" << std::setw(8) << guest_pc
        << " Caller=" << (caller.empty() ? "<unknown>" : caller)
        << " R0..R3=(0x" << std::setw(8) << r0
        << ", 0x" << std::setw(8) << r1
        << ", 0x" << std::setw(8) << r2
        << ", 0x" << std::setw(8) << r3 << ")";
    Log(LogTag::UNIMPL, oss.str());
}

std::vector<std::string> Logger::GetRecentLines() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> out;
    out.reserve(ring_.size());
    if (ring_.size() < max_ring_entries_) {
        return ring_;
    }
    for (size_t i = 0; i < ring_.size(); ++i) {
        out.push_back(ring_[(ring_head_ + i) % ring_.size()]);
    }
    return out;
}

void Logger::ClearRingBuffer() {
    std::lock_guard<std::mutex> lock(mutex_);
    ring_.clear();
    ring_head_ = 0;
}

void Logger::Flush() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (file_.is_open()) {
        file_.flush();
    }
}

} // namespace ffubox
