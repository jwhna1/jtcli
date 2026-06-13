#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace jtcli {

class Session;

// OLE 虚拟文件拖出 — 远端 SFTP 文件 / 目录(预扫展开为扁平文件列表)
// 通过 Win32 OLE 拖放协议给 shell。shell 看到 CFSTR_FILEDESCRIPTORW 数组
// 后,按需 GetData(CFSTR_FILECONTENTS, lindex=i) 拿第 i 个文件的 IStream;
// IStream::Read 真正触发 SftpReadHandle 字节拉取(B1 chunk API,真正延迟
// 拉取)。
//
// 用户拖放到目标后,shell 一边 Read IStream 一边 CreateFile 落地,带相对
// 路径的文件 shell 自动建中间子目录(用户拖整个 proj 出来还原成 proj\src\
// main.cpp 这种树形)。空目录不会被传输(P2 期限制 — 没有对应 FILEDESCRIPTORW
// 入口给空目录;未来需要再加 FD_ATTRIBUTES + FILE_ATTRIBUTE_DIRECTORY 显式
// 入口)。
struct VirtualFileSpec {
    // shell 端见到的相对路径,UTF-8。RemoteDragSession 预扫时填:顶层 leaf
    // 是 "leaf",目录里的子文件填 "leaf\\sub\\file.txt"(反斜杠分隔,跟
    // Win 路径风格一致;cpp 内会转 UTF-16 给 FILEDESCRIPTORW)。
    std::string display_path_utf8;

    // 远端绝对路径,UTF-8。给 SftpReadHandle 用。
    std::string remote_path_utf8;

    // 文件大小。0 = 未知(不影响 stream 工作,但 shell 进度条没法估算)。
    std::uint64_t size {0};
};

// 触发 OLE DoDragDrop。同步调用,DoDragDrop 内部跑 modal message loop 直到
// 用户松手 → shell 在那期间通过 IDataObject 拉数据(GetData FILECONTENTS
// → IStream::Read → SftpReadHandle::read → 副 SSH 连接拉字节)。
//
// 返回 true 表示 OLE 拖放成功完成(用户落到合法目标);false 表示用户取消
// 或失败。调用方在主线程上跑(Win32 OLE 规约 — DoDragDrop 必须在调
// OleInitialize 的线程)。
//
// session 走 shared_ptr by value:IStream 实例可能在 DoDragDrop 返回之后
// 仍被 shell 持有(shell 端"延迟"读取场景),持仓保活到 stream 析构。
bool start_drag_out_virtual_files(std::shared_ptr<Session> session,
                                    std::vector<VirtualFileSpec> files);

}  // namespace jtcli
