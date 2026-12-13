#pragma once

#include <cstdarg>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>

#ifdef _WIN32
#include <windows.h>
#endif

namespace fm::log {

class Logger {
public:
    static Logger& instance() {
        static Logger g;
        return g;
    }

    // Must NEVER be called under DllMain Loader Lock.
    void initialize(const std::filesystem::path& log_dir, int level, const std::wstring& log_filename = L"fluxmotion.log") {
        std::lock_guard<std::mutex> lk(mu_);
        level_ = level;
        if (level_ <= 0) return;

        std::error_code ec;
        std::filesystem::create_directories(log_dir, ec);
        const auto path = log_dir / log_filename;
        if (fp_) {
            std::fclose(fp_);
            fp_ = nullptr;
        }
#ifdef _WIN32
        _wfopen_s(&fp_, path.c_str(), L"wb");
#else
        fp_ = std::fopen(path.c_str(), "wb");
#endif
        if (fp_) {
            // UTF-8 BOM for clean Notepad / Windows Chinese display
            static constexpr unsigned char bom[3] = {0xEF, 0xBB, 0xBF};
            std::fwrite(bom, 1, 3, fp_);
            std::fflush(fp_);
        }
    }

    void write(int msg_level, const char* fmt, ...) {
        if (msg_level > level_ || level_ <= 0) return;
        std::lock_guard<std::mutex> lk(mu_);
        if (!fp_) return;

        char msg[2048]{};
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(msg, sizeof(msg), fmt, ap);
        va_end(ap);

#ifdef _WIN32
        SYSTEMTIME st{};
        GetLocalTime(&st);
        const char* tag = (msg_level <= 1) ? "ERR" : (msg_level == 2 ? "INF" : "DBG");
        std::fprintf(fp_, "[%02u:%02u:%02u.%03u][%s][T:%lu] %s\n",
                     st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                     tag, GetCurrentThreadId(), msg);
#else
        std::fprintf(fp_, "[L%d] %s\n", msg_level, msg);
#endif
        std::fflush(fp_);
    }

    void shutdown() {
        std::lock_guard<std::mutex> lk(mu_);
        if (fp_) {
            std::fflush(fp_);
            std::fclose(fp_);
            fp_ = nullptr;
        }
    }

    int level() const noexcept { return level_; }

private:
    std::mutex mu_;
    FILE* fp_ = nullptr;
    int level_ = 2;
};

#define FM_LOG_ERR(fmt, ...) ::fm::log::Logger::instance().write(1, fmt, ##__VA_ARGS__)
#define FM_LOG_INF(fmt, ...) ::fm::log::Logger::instance().write(2, fmt, ##__VA_ARGS__)
#define FM_LOG_DBG(fmt, ...) ::fm::log::Logger::instance().write(3, fmt, ##__VA_ARGS__)

} // namespace fm::log
