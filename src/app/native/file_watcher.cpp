#include "app/native/file_watcher.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "app/auto_upload.hpp"
#include "app/i18n.hpp"
#include "app/log.hpp"
#include "app/session.hpp"
#include "app/toast_state.hpp"

#include "jtui/jtui.hpp"

namespace jtcli {

namespace {

struct Entry {
    std::weak_ptr<Session> session;
    std::string conn_id;
    std::string remote_path;
    std::string local_path;
    // baseline = 第一次 stat 成功时的 mtime/size。fresh 注册时是 0/0,
    // 第一轮 stat 命中再写 baseline,避免把"刚注册时已经存在的 mtime"
    // 当成改动触发误上传。
    std::int64_t last_mtime_ns {0};
    std::uint64_t last_size {0};
    bool baseline_set {false};
    bool uploading {false};
};

class State {
public:
    static State& instance() {
        static State s;
        return s;
    }

    void register_file(std::shared_ptr<Session> session,
                       std::string remote_path,
                       std::string local_path);
    void unregister_session(const std::string& conn_id);
    void shutdown();

    // worker_loop 内部上传完成回调,公开给 detached 上传线程写回 baseline。
    void on_upload_done(const std::string& conn_id,
                        const std::string& local_path,
                        bool ok,
                        std::int64_t mtime_ns,
                        std::uint64_t size);

private:
    State() = default;
    ~State() = default;

    void ensure_worker_locked();
    void worker_loop();

    [[nodiscard]] static bool stat_local(const std::string& path,
                                          std::int64_t& mtime_ns,
                                          std::uint64_t& size);

    std::mutex mu_;
    std::condition_variable cv_;
    std::vector<Entry> entries_;
    std::thread worker_;
    bool started_ {false};
    std::atomic<bool> stop_ {false};
};

bool State::stat_local(const std::string& path,
                        std::int64_t& mtime_ns, std::uint64_t& size) {
    std::error_code ec;
    auto stat = std::filesystem::status(path, ec);
    if (ec || !std::filesystem::is_regular_file(stat)) {
        return false;
    }
    const auto fsize = std::filesystem::file_size(path, ec);
    if (ec) return false;
    const auto fmtime = std::filesystem::last_write_time(path, ec);
    if (ec) return false;
    mtime_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                   fmtime.time_since_epoch()).count();
    size = static_cast<std::uint64_t>(fsize);
    return true;
}

void State::register_file(std::shared_ptr<Session> session,
                          std::string remote_path,
                          std::string local_path) {
    if (!session) return;

    std::int64_t mtime_ns = 0;
    std::uint64_t size = 0;
    const bool have = stat_local(local_path, mtime_ns, size);

    std::lock_guard<std::mutex> lk(mu_);
    // 同一 local_path 已存在则刷新 baseline(用户连续用同一编辑器再开同名)。
    for (auto& e : entries_) {
        if (e.local_path == local_path) {
            e.session = session;
            e.conn_id = session->conn_id();
            e.remote_path = std::move(remote_path);
            e.last_mtime_ns = have ? mtime_ns : 0;
            e.last_size = have ? size : 0;
            e.baseline_set = have;
            e.uploading = false;
            return;
        }
    }
    Entry e{};
    e.session = session;
    e.conn_id = session->conn_id();
    e.remote_path = std::move(remote_path);
    e.local_path = std::move(local_path);
    e.last_mtime_ns = have ? mtime_ns : 0;
    e.last_size = have ? size : 0;
    e.baseline_set = have;
    entries_.push_back(std::move(e));
    ensure_worker_locked();
}

void State::unregister_session(const std::string& conn_id) {
    std::lock_guard<std::mutex> lk(mu_);
    entries_.erase(
        std::remove_if(entries_.begin(), entries_.end(),
            [&](const Entry& e) { return e.conn_id == conn_id; }),
        entries_.end());
}

void State::shutdown() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        stop_.store(true, std::memory_order_release);
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

void State::ensure_worker_locked() {
    if (started_) return;
    started_ = true;
    stop_.store(false, std::memory_order_release);
    worker_ = std::thread([this]() { worker_loop(); });
}

void State::on_upload_done(const std::string& conn_id,
                            const std::string& local_path,
                            bool ok,
                            std::int64_t mtime_ns,
                            std::uint64_t size) {
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& live : entries_) {
        if (live.local_path == local_path && live.conn_id == conn_id) {
            live.uploading = false;
            if (ok) {
                live.last_mtime_ns = mtime_ns;
                live.last_size = size;
                live.baseline_set = true;
            }
            return;
        }
    }
}

void State::worker_loop() {
    using namespace std::chrono_literals;
    while (!stop_.load(std::memory_order_acquire)) {
        std::vector<Entry> snapshot;
        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait_for(lk, 1s, [this]() {
                return stop_.load(std::memory_order_acquire);
            });
            if (stop_.load(std::memory_order_acquire)) break;
            // GC 失效 session
            entries_.erase(
                std::remove_if(entries_.begin(), entries_.end(),
                    [](const Entry& e) { return e.session.expired(); }),
                entries_.end());
            snapshot = entries_;
        }

        for (auto& e : snapshot) {
            if (e.uploading) continue;

            // 用户关了自动回传则跳过 — 但条目还留着,允许中途切回开启。
            if (!AutoUploadManager::current()) continue;

            auto session = e.session.lock();
            if (!session) continue;

            std::int64_t mtime_ns = 0;
            std::uint64_t size = 0;
            if (!stat_local(e.local_path, mtime_ns, size)) {
                continue;  // 文件还没下载完 / 被删
            }

            // 首次拿到 stat,只写 baseline 不触发上传
            if (!e.baseline_set) {
                std::lock_guard<std::mutex> lk(mu_);
                for (auto& live : entries_) {
                    if (live.local_path == e.local_path && live.conn_id == e.conn_id) {
                        live.last_mtime_ns = mtime_ns;
                        live.last_size = size;
                        live.baseline_set = true;
                        break;
                    }
                }
                continue;
            }

            if (mtime_ns == e.last_mtime_ns && size == e.last_size) continue;

            {
                std::lock_guard<std::mutex> lk(mu_);
                for (auto& live : entries_) {
                    if (live.local_path == e.local_path && live.conn_id == e.conn_id) {
                        live.uploading = true;
                        break;
                    }
                }
            }

            const std::string local_path = e.local_path;
            const std::string remote_path = e.remote_path;
            const std::string conn_id = e.conn_id;
            std::weak_ptr<Session> weak = session;
            std::thread([weak, local_path, remote_path, conn_id, mtime_ns, size]() {
                auto s = weak.lock();
                if (!s) {
                    State::instance().on_upload_done(
                        conn_id, local_path, false, mtime_ns, size);
                    return;
                }
                LOG_INFO(std::string{"file_watcher: upload "} + local_path
                         + " -> " + remote_path);
                const bool ok = s->ssh().sftp_upload(local_path, remote_path, nullptr);
                State::instance().on_upload_done(
                    conn_id, local_path, ok, mtime_ns, size);

                if (auto* app = jtui::Application::instance()) {
                    app->post([ok, remote_path]() {
                        if (ok) {
                            ToastState::show(
                                ToastHandle::Tone::Success,
                                tr("filewatch.upload_ok") + " " + remote_path);
                        } else {
                            ToastState::show(
                                ToastHandle::Tone::Danger,
                                tr("filewatch.upload_failed") + " " + remote_path);
                        }
                    });
                }
            }).detach();
        }
    }
}

}  // namespace

void FileWatcher::register_file(std::shared_ptr<Session> session,
                                 std::string remote_path,
                                 std::string local_path) {
    State::instance().register_file(std::move(session),
                                     std::move(remote_path),
                                     std::move(local_path));
}

void FileWatcher::unregister_session(const std::string& conn_id) {
    State::instance().unregister_session(conn_id);
}

void FileWatcher::shutdown() {
    State::instance().shutdown();
}

}  // namespace jtcli
