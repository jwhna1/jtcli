#pragma once

#include <memory>
#include <string>

namespace jtcli {

class Session;

// 本地 temp 文件保存监听器:用户通过 "系统默认编辑器" 路径打开远端文件后,
// 文件被下载到 %TEMP%\jtcli\<leaf>。register_file 把 (session, remote_path,
// local_path) 三元组登记到后台轮询线程,线程每 1s 读一次本地文件 mtime+size,
// 发现变化就走 sftp_upload 静默回传覆盖远端。
//
// 不持有 session 的 shared_ptr (避免 watcher 延长 Session 生命周期),
// 用 weak_ptr 弱引用 + worker 内 lock();拿不到就 GC 掉条目。
//
// 关闭某 session 时主动 unregister_session 加速 GC。进程退出前调一次
// shutdown 通知 worker 退出 + join。worker 是 lazy 启动 — 没有 register
// 过的话不起任何线程。
class FileWatcher {
public:
    static void register_file(std::shared_ptr<Session> session,
                              std::string remote_path,
                              std::string local_path);

    static void unregister_session(const std::string& conn_id);

    static void shutdown();

    FileWatcher() = delete;
};

}  // namespace jtcli
