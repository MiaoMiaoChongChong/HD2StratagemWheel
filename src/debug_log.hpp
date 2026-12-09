#pragma once

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>

namespace hd2 {

// Optional runtime file logger. Disabled by default: when off, zero file handles
// are opened and HD2_DLOG skips evaluating its message expression completely.
class DebugLogger {
public:
    DebugLogger() = default;
    ~DebugLogger() { Shutdown(); }

    DebugLogger(const DebugLogger&) = delete;
    DebugLogger& operator=(const DebugLogger&) = delete;

    bool Enabled() const noexcept {
        return enabled_.load(std::memory_order_relaxed);
    }

    void Configure(bool enable, const std::filesystem::path& path) {
        std::lock_guard<std::mutex> lk(mtx_);
        if (!enable) {
            enabled_.store(false, std::memory_order_release);
            if (ofs_.is_open()) {
                WriteUnlocked("LOG", "Debug logging disabled");
                ofs_.flush();
                ofs_.close();
            }
            return;
        }

        if (!path.empty()) {
            log_path_ = path;
        }
        if (log_path_.empty()) {
            enabled_.store(false, std::memory_order_release);
            return;
        }

        if (ofs_.is_open() && enabled_.load(std::memory_order_relaxed)) {
            return;
        }

        OpenUnlocked();
        if (ofs_.is_open()) {
            enabled_.store(true, std::memory_order_release);
            WriteUnlocked("LOG", "=== Debug logging enabled ===");
            ofs_.flush();
        } else {
            enabled_.store(false, std::memory_order_release);
        }
    }

    void Write(const char* tag, std::string_view msg) {
        if (!enabled_.load(std::memory_order_acquire)) return;
        std::lock_guard<std::mutex> lk(mtx_);
        if (!enabled_.load(std::memory_order_relaxed) || !ofs_.is_open()) return;
        if (approx_bytes_ >= kMaxLogBytes) {
            RotateUnlocked();
        }
        if (!ofs_.is_open()) return;
        WriteUnlocked(tag ? tag : "APP", msg);
        ofs_.flush();
    }

    void Shutdown() {
        Configure(false, {});
    }

private:
    static constexpr uint64_t kMaxLogBytes = 4u * 1024u * 1024u;

    void OpenUnlocked() {
        if (ofs_.is_open()) ofs_.close();
        std::error_code ec;
        if (log_path_.has_parent_path()) {
            std::filesystem::create_directories(log_path_.parent_path(), ec);
        }
        const auto existing_sz = std::filesystem::file_size(log_path_, ec);
        if (!ec && existing_sz >= kMaxLogBytes) {
            RotateFilesOnlyUnlocked();
        }
        ofs_.open(log_path_, std::ios::binary | std::ios::app);
        const auto cur_sz = std::filesystem::file_size(log_path_, ec);
        approx_bytes_ = ec ? 0 : cur_sz;
    }

    void RotateFilesOnlyUnlocked() {
        std::error_code ec;
        auto prev_path = log_path_;
        prev_path += L".prev";
        std::filesystem::remove(prev_path, ec);
        std::filesystem::rename(log_path_, prev_path, ec);
        if (ec) {
            std::filesystem::remove(log_path_, ec);
        }
    }

    void RotateUnlocked() {
        if (ofs_.is_open()) {
            ofs_.flush();
            ofs_.close();
        }
        RotateFilesOnlyUnlocked();
        ofs_.open(log_path_, std::ios::binary | std::ios::trunc);
        approx_bytes_ = 0;
        if (ofs_.is_open()) {
            WriteUnlocked("LOG", "=== Log rotated (exceeded 4MB limit) ===");
        }
    }

    void WriteUnlocked(const char* tag, std::string_view msg) {
        SYSTEMTIME st{};
        GetLocalTime(&st);
        const DWORD tid = GetCurrentThreadId();
        char prefix[64];
        const int n = std::snprintf(
            prefix, sizeof(prefix),
            "[%04u-%02u-%02u %02u:%02u:%02u.%03u] [T%05lu] [%s] ",
            st.wYear, st.wMonth, st.wDay,
            st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
            static_cast<unsigned long>(tid), tag);
        if (n > 0) {
            ofs_.write(prefix, n);
            approx_bytes_ += static_cast<uint64_t>(n);
        }
        if (!msg.empty()) {
            ofs_.write(msg.data(), static_cast<std::streamsize>(msg.size()));
            approx_bytes_ += msg.size();
        }
        ofs_.put('\n');
        approx_bytes_ += 1;
    }

    std::atomic<bool> enabled_{false};
    std::mutex mtx_;
    std::filesystem::path log_path_;
    std::ofstream ofs_;
    uint64_t approx_bytes_ = 0;
};

inline DebugLogger& DebugLog() {
    static DebugLogger instance;
    return instance;
}

}  // namespace hd2

#define HD2_DLOG(tag, msg_expr)                                       \
    do {                                                              \
        if (::hd2::DebugLog().Enabled()) {                            \
            ::hd2::DebugLog().Write((tag), (msg_expr));               \
        }                                                             \
    } while (false)
