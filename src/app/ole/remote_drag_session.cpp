#include "app/ole/remote_drag_session.hpp"

#include <utility>
#include <vector>

#include "app/i18n.hpp"
#include "app/log.hpp"
#include "app/ole/drag_source.hpp"
#include "app/session.hpp"
#include "app/ssh/session.hpp"
#include "app/ssh/sftp_entry.hpp"
#include "app/toast_state.hpp"
#include "app/transfer_state.hpp"

namespace jtcli {

namespace {

// 递归 sftp_list 把目录树展开成扁平 VirtualFileSpec。display_prefix 是
// 相对路径(顶层目录的 leaf,如 "proj"),后面每层递归追加 "\\subdir"。
//
// 跳过 "." / ".." / 符号链接(类型 not supported in P2)。空目录不入列
// (shell 不会创建 — P2 期已知限制,文档化)。
void expand_dir_recursive(SshSession& ssh,
                            const std::string& remote_dir_abs,
                            const std::string& display_prefix,
                            std::vector<VirtualFileSpec>& out) {
    auto entries = ssh.sftp_list(remote_dir_abs);
    for (const SftpEntry& e : entries) {
        if (e.name == "." || e.name == "..") continue;
        const std::string sub_abs = (remote_dir_abs == "/")
            ? (std::string{"/"} + e.name)
            : (remote_dir_abs + "/" + e.name);
        const std::string sub_disp = display_prefix.empty()
            ? e.name : (display_prefix + "\\" + e.name);
        if (e.is_directory) {
            expand_dir_recursive(ssh, sub_abs, sub_disp, out);
        } else {
            // 普通文件 — 入列。链接 / 块设备 / 套接字 SftpEntry 当前没
            // 区分是否 regular,只看 is_directory。非目录都按 file 处理,
            // libssh2 open RDONLY 在符号链接上会 follow,行为符合用户预期。
            out.push_back(VirtualFileSpec{sub_disp, sub_abs, e.size});
        }
    }
}

// 从绝对路径取 leaf 名(不含尾随分隔符)。"/home/jz/proj" → "proj",
// "/" → ""。
std::string leaf_of_abs(const std::string& abs) {
    if (abs.empty() || abs == "/") return {};
    const auto slash = abs.find_last_of('/');
    if (slash == std::string::npos) return abs;
    return abs.substr(slash + 1);
}

}  // namespace

void start_drag_out(std::shared_ptr<Session> session,
                     std::string remote_path,
                     bool is_dir) {
    if (!session) {
        ToastState::error(tr("toast.drag_out.no_session"));
        return;
    }
    if (remote_path.empty() || remote_path == "/") {
        ToastState::error(tr("toast.drag_out.empty"));
        return;
    }
    // 单 slot 模型 — 跟 P1 上传一致,撞着拒绝。
    if (auto cur = TransferState::current(); cur
            && cur->status.load() == TransferHandle::Status::Running) {
        ToastState::info(tr("toast.drag_out.busy"));
        return;
    }

    const std::string leaf = leaf_of_abs(remote_path);
    if (leaf.empty()) {
        ToastState::error(tr("toast.drag_out.empty"));
        return;
    }

    std::vector<VirtualFileSpec> specs;

    if (is_dir) {
        // 预扫提示 — 同步阻塞 UI,深目录可能 1-2s,toast 给用户一个"正在
        // 扫描"的视觉信号,过期前 DoDragDrop 已开始 shell 端会顶掉 toast。
        ToastState::info(tr("toast.drag_out.scanning"), 1500);
        expand_dir_recursive(session->ssh(), remote_path, leaf, specs);
        LOG_INFO(std::string{"drag_out: expanded dir "} + remote_path
                  + " → " + std::to_string(specs.size()) + " files");
    } else {
        // 单文件 — 直接构造 1 个 spec。size 走 sftp_get_mode 同款 stat 链路,
        // 这里偷个懒不 stat;IStream::Stat 拿到的 size 来自 SftpReadHandle::size()
        // (open 时 fstat),足够 shell 端进度条估算。
        specs.push_back(VirtualFileSpec{leaf, remote_path, 0});
    }

    if (specs.empty()) {
        ToastState::error(tr("toast.drag_out.empty"));
        return;
    }

    // 入 OLE — DoDragDrop 阻塞直到用户松手 / Esc。
    const bool ok = start_drag_out_virtual_files(
        std::move(session), std::move(specs));
    if (!ok) {
        // DoDragDrop 失败 / 用户取消都走这条。取消不是错误,不弹 error;
        // 只在 hr 异常时记 log(start_drag_out_virtual_files 自己 LOG_INFO 了)。
        return;
    }
}

}  // namespace jtcli
