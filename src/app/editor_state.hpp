#pragma once

#include <functional>
#include <memory>
#include <string>

#include "jtui/jtui.hpp"

namespace jtcli {

class Session;

// In-app 文件编辑器进程级状态。一次只编辑一个文件 (单 buffer);打开新
// 文件前若 dirty 应弹 confirm 让用户决定保存/丢弃。
//
// 设计:跟 PromptDialog/ConfirmDialog 同款 process-singleton + signal,
// EditorView widget 在 main_window 末尾被 mount 当 modal。
//
// 加载流程异步 (worker thread sftp_read_file) 避免阻塞 UI;读期间
// loading=true,EditorView paint 显示「加载中…」。读完成后回 UI 线程
// (app->post) 写 buffer + emit signal 触发 rebuild。
//
// 保存流程同样异步 worker;save_in_flight=true 时禁用编辑(防 race)。
class EditorState {
public:
    [[nodiscard]] static bool is_open() noexcept;
    [[nodiscard]] static bool loading() noexcept;
    [[nodiscard]] static bool save_in_flight() noexcept;
    [[nodiscard]] static bool dirty() noexcept;
    [[nodiscard]] static const std::string& path() noexcept;
    [[nodiscard]] static const std::string& content() noexcept;
    [[nodiscard]] static const std::string& error() noexcept;
    [[nodiscard]] static const std::string& info() noexcept;
    [[nodiscard]] static std::shared_ptr<Session> session() noexcept;

    // 异步打开远端文件 — 起 worker thread 调 sftp_read_file,完成后
    // post 回 UI 线程写 buffer。失败 set_error 留 modal。
    static void open(std::shared_ptr<Session> session, std::string remote_path);

    static void close();

    // 直接设置 buffer (EditorView 在用户 keystroke 时调)。会 set dirty=true。
    static void set_content(std::string content);
    static void set_error(std::string err);
    static void set_info(std::string info);

    // 异步保存 — worker thread sftp_write_file;成功 dirty=false。
    static void save_async();

    [[nodiscard]] static jtui::Signal<>& on_changed() noexcept;

    EditorState() = delete;
};

}  // namespace jtcli
