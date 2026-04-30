#pragma once
#include <atomic>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdexcept>
#include <string>

// Shared-memory bridge between the C++ hot path and the Python VPIN sidecar.
// Single producer (Python) → single consumer (C++ strategy).
// Seqlock so the reader never blocks; tearing is detected by re-reading.

namespace vpin {

struct VpinBlock {
    std::atomic<std::uint64_t> seq;     // even = stable, odd = writer in progress
    std::atomic<std::uint64_t> ts_ns;
    std::atomic<double>        vpin;    // [0, 1]
    std::atomic<std::uint64_t> bucket_idx;
};

class VpinReader {
public:
    explicit VpinReader(const std::string& path = "/vpin_shm") : path_(path) {
        fd_ = ::shm_open(path_.c_str(), O_CREAT | O_RDWR, 0644);
        if (fd_ < 0) throw std::runtime_error("shm_open failed");
        if (::ftruncate(fd_, sizeof(VpinBlock)) != 0) {
            ::close(fd_);
            throw std::runtime_error("ftruncate failed");
        }
        void* p = ::mmap(nullptr, sizeof(VpinBlock), PROT_READ | PROT_WRITE,
                         MAP_SHARED, fd_, 0);
        if (p == MAP_FAILED) {
            ::close(fd_);
            throw std::runtime_error("mmap failed");
        }
        block_ = static_cast<VpinBlock*>(p);
    }

    ~VpinReader() {
        if (block_) ::munmap(block_, sizeof(VpinBlock));
        if (fd_ >= 0) ::close(fd_);
    }

    // Returns last published VPIN; out-param ts_ns receives publish timestamp.
    // Returns NaN if never written.
    double read(std::uint64_t* ts_ns = nullptr) const noexcept {
        for (int attempt = 0; attempt < 8; ++attempt) {
            const auto s1 = block_->seq.load(std::memory_order_acquire);
            if (s1 & 1) continue;
            const double v = block_->vpin.load(std::memory_order_relaxed);
            const auto t  = block_->ts_ns.load(std::memory_order_relaxed);
            const auto s2 = block_->seq.load(std::memory_order_acquire);
            if (s1 == s2) {
                if (ts_ns) *ts_ns = t;
                return v;
            }
        }
        if (ts_ns) *ts_ns = 0;
        return std::numeric_limits<double>::quiet_NaN();
    }

private:
    std::string path_;
    int fd_{-1};
    VpinBlock* block_{nullptr};
};

} // namespace vpin
