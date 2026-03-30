#pragma once
#include <string>
#include <cstdint>
#include <unordered_map>

namespace sysfs {
    std::string read_file(const std::string& path);
    int64_t read_int(const std::string& path, int64_t fallback = 0);
    bool exists(const std::string& path);

    // Cached FD reader: keeps file descriptors open, uses lseek+read
    // instead of open+read+close on every call
    class CachedReader {
    public:
        ~CachedReader();
        CachedReader() = default;
        CachedReader(const CachedReader&) = delete;
        CachedReader& operator=(const CachedReader&) = delete;

        int64_t read_int(const std::string& path, int64_t fallback = 0);
        void invalidate(); // close all cached FDs (call on re-detect)

    private:
        std::unordered_map<std::string, int> fds_;
        int get_fd(const std::string& path);
    };
}
