#include "hpack_progress.hh"

#include "zip_writer.hh"

#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>

namespace {

std::streambuf* g_console_buf = nullptr;

std::string truncate_path(const std::string& path, size_t max_len = 48) {
    if (path.size() <= max_len) {
        return path;
    }
    return "..." + path.substr(path.size() - (max_len - 3));
}

void write_progress_prefix(std::ostream& out) {
    out << "\r\033[2K";
}

}  // namespace

std::string format_compact_bytes(uint64_t bytes) {
    if (bytes < 1024) {
        return std::to_string(bytes) + " B";
    }
    const char* units[] = {"KiB", "MiB", "GiB", "TiB"};
    double size = static_cast<double>(bytes);
    int unit = -1;
    do {
        size /= 1024.0;
        ++unit;
    } while (size >= 1024.0 && unit < 3);
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(size >= 100 ? 0 : (size >= 10 ? 1 : 2)) << size << " "
        << units[unit];
    return oss.str();
}

void hpack_progress_set_console(std::streambuf* console_buf) {
    g_console_buf = console_buf;
}

void print_progress_bar(const std::string& title, size_t done, size_t total, uint64_t bytes_done,
                        uint64_t bytes_total, bool silent) {
    if (silent || g_console_buf == nullptr) {
        return;
    }

    std::ostream console_out(g_console_buf);

    double progress;
    if (bytes_total > 0) {
        progress = static_cast<double>(bytes_done) / bytes_total;
    } else {
        progress = (total == 0) ? 1.0 : static_cast<double>(done) / total;
    }
    if (progress > 1.0) {
        progress = 1.0;
    }
    constexpr int bar_width = 40;
    const int pos = static_cast<int>(bar_width * progress);

    std::lock_guard<std::recursive_mutex> lock(cout_mutex);

    write_progress_prefix(console_out);
    console_out << title << ": [";
    for (int i = 0; i < bar_width; ++i) {
        if (i < pos) {
            console_out << "\033[42m \033[0m";
        } else {
            console_out << "\033[100m \033[0m";
        }
    }
    console_out << "] ";
    console_out << std::fixed << std::setprecision(1) << (progress * 100.0) << "% ";
    console_out << done << "/" << total << " files";
    if (bytes_total > 0) {
        console_out << "  " << format_compact_bytes(bytes_done) << " / "
                    << format_compact_bytes(bytes_total);
    }
    console_out << "   " << std::flush;
}

void print_package_progress(size_t entries, size_t files, size_t dirs,
                            const std::string& current_path, uint64_t zip_bytes_done, bool silent) {
    if (silent || g_console_buf == nullptr) {
        return;
    }

    std::ostream console_out(g_console_buf);

    std::lock_guard<std::recursive_mutex> lock(cout_mutex);

    write_progress_prefix(console_out);
    constexpr int bar_width = 12;
    const int pos = static_cast<int>(entries % (bar_width + 1));
    console_out << "Package: [";
    for (int i = 0; i < bar_width; ++i) {
        if (i < pos) {
            console_out << "\033[42m \033[0m";
        } else {
            console_out << "\033[100m \033[0m";
        }
    }
    console_out << "] " << entries << " entries (" << files << " files";
    if (dirs > 0) {
        console_out << ", " << dirs << " dirs";
    }
    console_out << ")";
    if (zip_bytes_done > 0) {
        console_out << "  " << format_compact_bytes(zip_bytes_done) << " → ZIP";
    }
    if (!current_path.empty()) {
        console_out << "  " << truncate_path(current_path);
    }
    console_out << "   " << std::flush;
}

void hpack_progress_newline(bool silent) {
    if (silent || g_console_buf == nullptr) {
        return;
    }
    std::ostream console_out(g_console_buf);
    std::lock_guard<std::recursive_mutex> lock(cout_mutex);
    write_progress_prefix(console_out);
    console_out << '\n' << std::flush;
}
