#include "app/editor_state.hpp"

#include <atomic>
#include <mutex>
#include <thread>
#include <utility>

#include "app/session.hpp"
#include "app/ssh/session.hpp"

namespace jtcli {

namespace {

std::mutex g_mu;
bool g_open {false};
std::atomic<bool> g_loading {false};
std::atomic<bool> g_save_in_flight {false};
std::atomic<bool> g_dirty {false};
std::string g_path;
std::string g_content;
std::string g_error;
std::string g_info;
std::shared_ptr<Session> g_session;
jtui::Signal<> g_signal;

}  // namespace

bool EditorState::is_open() noexcept { return g_open; }
bool EditorState::loading() noexcept { return g_loading.load(); }
bool EditorState::save_in_flight() noexcept { return g_save_in_flight.load(); }
bool EditorState::dirty() noexcept { return g_dirty.load(); }
const std::string& EditorState::path() noexcept { return g_path; }
const std::string& EditorState::content() noexcept { return g_content; }
const std::string& EditorState::error() noexcept { return g_error; }
const std::string& EditorState::info() noexcept { return g_info; }
std::shared_ptr<Session> EditorState::session() noexcept {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_session;
}

jtui::Signal<>& EditorState::on_changed() noexcept { return g_signal; }

void EditorState::open(std::shared_ptr<Session> session, std::string remote_path) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_open = true;
        g_path = std::move(remote_path);
        g_session = std::move(session);
        g_content.clear();
        g_error.clear();
        g_info.clear();
        g_dirty.store(false);
        g_loading.store(true);
        g_save_in_flight.store(false);
    }
    g_signal.emit();

    // 异步读 — worker thread,UI 不阻塞。Path/Session 在 lock 里 snapshot
    // 出来传 worker 避免 worker 持锁。
    std::shared_ptr<Session> sess;
    std::string path;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        sess = g_session;
        path = g_path;
    }
    if (!sess) {
        g_loading.store(false);
        set_error("(no session)");
        return;
    }
    std::thread([sess, path]() {
        auto opt = sess->ssh().sftp_read_file(path);
        // 回 UI 线程写 buffer + emit (Signal 不是线程安全)。
        if (auto* app = jtui::Application::instance()) {
            app->post([opt = std::move(opt), path]() {
                {
                    std::lock_guard<std::mutex> lk(g_mu);
                    if (!g_open || g_path != path) return;  // 用户已切别的文件 / 关掉
                    if (opt) {
                        g_content = std::move(*opt);
                        g_error.clear();
                    } else {
                        g_error = "load failed";
                    }
                    g_loading.store(false);
                    g_dirty.store(false);
                }
                g_signal.emit();
            });
        }
    }).detach();
}

void EditorState::close() {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_open) return;
        g_open = false;
        g_path.clear();
        g_content.clear();
        g_error.clear();
        g_info.clear();
        g_session.reset();
        g_dirty.store(false);
        g_loading.store(false);
        g_save_in_flight.store(false);
    }
    g_signal.emit();
}

void EditorState::set_content(std::string content) {
    // 高频写 — 不 emit signal (§3.2 持续高频数据禁 rebuild)。EditorView
    // 自己 mark_dirty 即可;dirty flag 是 atomic,UI 其它地方靠 dirty()
    // 直接读不需要 signal 通知。其它 setter (open/close/save_async/error)
    // 是低频结构变更,继续 emit 触发 rebuild 没问题。
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_content == content) return;
    g_content = std::move(content);
    g_dirty.store(true);
    g_info.clear();
}

void EditorState::set_error(std::string err) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_error == err) return;
        g_error = std::move(err);
    }
    g_signal.emit();
}

void EditorState::set_info(std::string info) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_info == info) return;
        g_info = std::move(info);
    }
    g_signal.emit();
}

void EditorState::save_async() {
    if (g_save_in_flight.exchange(true)) return;  // 已经在保存
    std::shared_ptr<Session> sess;
    std::string path;
    std::string content;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        sess = g_session;
        path = g_path;
        content = g_content;
    }
    g_signal.emit();
    if (!sess) {
        g_save_in_flight.store(false);
        set_error("(no session)");
        return;
    }
    std::thread([sess, path, content]() {
        const bool ok = sess->ssh().sftp_write_file(path, content);
        if (auto* app = jtui::Application::instance()) {
            app->post([ok, path]() {
                {
                    std::lock_guard<std::mutex> lk(g_mu);
                    if (!g_open || g_path != path) {
                        g_save_in_flight.store(false);
                        g_signal.emit();
                        return;
                    }
                    if (ok) {
                        g_dirty.store(false);
                        g_error.clear();
                        g_info = "saved";
                        // 清父目录缓存让 FileBrowser 看到新 mtime / size。
                        if (g_session) {
                            std::string parent = "/";
                            const auto slash = g_path.find_last_of('/');
                            if (slash != std::string::npos && slash > 0) {
                                parent = g_path.substr(0, slash);
                            }
                            g_session->file_browser_clear_dir_cache(parent);
                        }
                    } else {
                        g_error = "save failed";
                    }
                    g_save_in_flight.store(false);
                }
                g_signal.emit();
            });
        }
    }).detach();
}

}  // namespace jtcli
