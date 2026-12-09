#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>

inline std::string hdup_format_byte_size_compact(uint64_t bytes) {
    const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    double value = static_cast<double>(bytes);
    size_t unit = 0;
    while (value >= 1024.0 && unit + 1 < sizeof(units) / sizeof(units[0])) {
        value /= 1024.0;
        ++unit;
    }
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(unit == 0 ? 0 : 2) << value << " " << units[unit];
    return oss.str();
}

inline std::string hdup_truncate_path_for_progress(const std::string& path, size_t max_len = 48) {
    if (path.size() <= max_len) {
        return path;
    }
    return "..." + path.substr(path.size() - (max_len - 3));
}

class HdupProgress {
public:
    HdupProgress(std::string label, size_t total_files = 0, std::string detail_label = "processed")
        : label_(std::move(label)), detail_label_(std::move(detail_label)),
          total_files_(total_files) {}

    ~HdupProgress() { stop(); }

    HdupProgress(const HdupProgress&) = delete;
    HdupProgress& operator=(const HdupProgress&) = delete;

    void start() {
        if (running_.exchange(true)) {
            return;
        }
        reporter_ = std::thread([this]() {
            while (running_.load(std::memory_order_relaxed)) {
                render();
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
        });
    }

    void stop() {
        if (!running_.exchange(false)) {
            return;
        }
        if (reporter_.joinable()) {
            reporter_.join();
        }
        render(true);
        std::cout << "\n";
    }

    void note(uint64_t bytes, const std::string& path = {}) {
        files_done_.fetch_add(1, std::memory_order_relaxed);
        bytes_done_.fetch_add(bytes, std::memory_order_relaxed);
        if (!path.empty()) {
            std::lock_guard<std::mutex> lock(path_mutex_);
            latest_path_ = path;
            latest_size_ = bytes;
        }
    }

    void update(size_t done, size_t total, const std::string& path = {}, uint64_t bytes = 0) {
        if (total > 0) {
            total_files_.store(total, std::memory_order_relaxed);
        }
        files_done_.store(done, std::memory_order_relaxed);
        if (bytes > 0) {
            bytes_done_.store(bytes, std::memory_order_relaxed);
        }
        if (!path.empty()) {
            std::lock_guard<std::mutex> lock(path_mutex_);
            latest_path_ = path;
            latest_size_ = bytes;
        }
    }

    size_t files_done() const { return files_done_.load(std::memory_order_relaxed); }
    uint64_t bytes_done() const { return bytes_done_.load(std::memory_order_relaxed); }

private:
    void render(bool /*final_line*/ = false) {
        const size_t files = files_done_.load(std::memory_order_relaxed);
        const size_t total = total_files_.load(std::memory_order_relaxed);
        const uint64_t bytes = bytes_done_.load(std::memory_order_relaxed);

        std::string path;
        uint64_t path_size = 0;
        {
            std::lock_guard<std::mutex> lock(path_mutex_);
            path = latest_path_;
            path_size = latest_size_;
        }

        std::lock_guard<std::mutex> lock(render_mutex_);
        std::ostringstream line;
        line << label_ << ": ";

        if (total > 0) {
            const double progress = static_cast<double>(files) / static_cast<double>(total);
            constexpr int bar_width = 40;
            const int pos = static_cast<int>(bar_width * progress);
            line << "[";
            for (int i = 0; i < bar_width; ++i) {
                if (i < pos) {
                    line << "\033[42m \033[0m";
                } else {
                    line << "\033[100m \033[0m";
                }
            }
            line << "] " << std::fixed << std::setprecision(1) << (progress * 100.0) << "% ";
            line << files << "/" << total << " files";
        } else {
            line << files << " files";
        }

        if (bytes > 0) {
            line << ", " << hdup_format_byte_size_compact(bytes) << " " << detail_label_;
        }

        if (!path.empty()) {
            line << " (latest: " << hdup_truncate_path_for_progress(path);
            if (path_size > 0) {
                line << ", " << hdup_format_byte_size_compact(path_size);
            }
            line << ")";
        }

        const std::string rendered = line.str();
        std::cout << "\r\033[K" << rendered << std::flush;
    }

    std::string label_;
    std::string detail_label_;
    std::atomic<size_t> total_files_{0};
    std::atomic<size_t> files_done_{0};
    std::atomic<uint64_t> bytes_done_{0};
    std::atomic<bool> running_{false};
    std::mutex path_mutex_;
    std::mutex render_mutex_;
    std::string latest_path_;
    uint64_t latest_size_ = 0;
    std::thread reporter_;
};
