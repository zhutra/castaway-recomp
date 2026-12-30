#pragma once

#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

class CacheBlob {
public:
    ~CacheBlob() { stop(); }

    void load(std::FILE *blob) {
        clear();
        if (!blob || std::fseek(blob, 0, SEEK_END) != 0) return;
        const long size = std::ftell(blob);
        if (size <= 0 || std::fseek(blob, 0, SEEK_SET) != 0) return;
        bytes_.resize(static_cast<std::size_t>(size));
        bytes_.resize(std::fread(bytes_.data(), 1, bytes_.size(), blob));
        std::fseek(blob, 0, SEEK_END);
    }

    void clear() {
        drain();
        bytes_.clear();
        failed_ = false;
    }

    std::uint32_t size() const { return static_cast<std::uint32_t>(bytes_.size()); }

    bool read(std::uint32_t offset, void *out, std::uint32_t size) const {
        if (offset > bytes_.size() || size > bytes_.size() - offset) return false;
        std::memcpy(out, bytes_.data() + offset, size);
        return true;
    }

    template <typename Entry>
    void add(std::FILE *blob, std::FILE *index, const void *data, std::uint32_t size, const Entry &entry) {
        const auto *from = static_cast<const std::uint8_t *>(data);
        const auto *key = reinterpret_cast<const std::uint8_t *>(&entry);
        bytes_.insert(bytes_.end(), from, from + size);
        std::lock_guard<std::mutex> hold(m_);
        if (failed_ || !blob || !index) return;
        if (!thread_.joinable()) thread_ = std::thread([this] { loop(); });
        jobs_.push_back(Job{blob, index, {from, from + size}, {key, key + sizeof(Entry)}});
        wake_.notify_one();
    }

    void drain() {
        std::unique_lock<std::mutex> hold(m_);
        idle_.wait(hold, [this] { return jobs_.empty() && !busy_; });
    }

private:
    struct Job {
        std::FILE *blob;
        std::FILE *index;
        std::vector<std::uint8_t> data;
        std::vector<std::uint8_t> entry;
    };

    static bool put(std::FILE *file, const std::vector<std::uint8_t> &data) {
        return std::fwrite(data.data(), 1, data.size(), file) == data.size() && std::fflush(file) == 0;
    }

    void loop() {
        std::unique_lock<std::mutex> hold(m_);
        for (;;) {
            wake_.wait(hold, [this] { return stop_ || !jobs_.empty(); });
            if (jobs_.empty()) return;
            const Job job = std::move(jobs_.front());
            jobs_.pop_front();
            busy_ = true;
            const bool skip = failed_;
            hold.unlock();
            const bool ok = skip || (put(job.blob, job.data) && put(job.index, job.entry));
            hold.lock();
            failed_ = failed_ || !ok;
            busy_ = false;
            idle_.notify_all();
        }
    }

    void stop() {
        {
            std::lock_guard<std::mutex> hold(m_);
            stop_ = true;
            wake_.notify_all();
        }
        if (thread_.joinable()) thread_.join();
    }

    std::vector<std::uint8_t> bytes_;
    std::mutex m_;
    std::condition_variable wake_, idle_;
    std::deque<Job> jobs_;
    std::thread thread_;
    bool busy_ = false, stop_ = false, failed_ = false;
};
