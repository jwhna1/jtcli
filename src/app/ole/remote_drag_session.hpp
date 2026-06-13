#pragma once

#include <memory>
#include <string>

namespace jtcli {

class Session;

// 远端 → 桌面拖出下载的高层入口。FileBrowser 检测到右栏文件 / 目录上的
// drag-out 手势(MouseDown 命中 + 移动距离超 SM_CXDRAG)后调本函数。
//
// 流程:
//   1. 预检 — session 未连接 / TransferState 正在跑 / 路径为空 → toast 拒绝
//   2. is_dir 时同步递归 sftp_list 把目录树展开成扁平 VirtualFileSpec 列表
//      (display_path 带相对子路径,FILEDESCRIPTORW 让 shell 重建本地目录树)
//      — 这里阻塞 UI 几十 ms ~ 几百 ms,深目录可能更长;后续可异步化
//   3. 构造 IDataObject + IDropSource,调 DoDragDrop 阻塞 UI 线程
//   4. shell 端按需 GetData 拉每个文件的 IStream → SftpReadHandle::read
//
// 必须在 UI 线程调(DoDragDrop 规约 — OleInitialize 同线程)。同步返回,
// 调用方不需要 wait。
//
// remote_path 是远端绝对 UTF-8 路径(单文件 / 单目录)。is_dir 指示是
// 否需要展开。
void start_drag_out(std::shared_ptr<Session> session,
                     std::string remote_path,
                     bool is_dir);

}  // namespace jtcli
