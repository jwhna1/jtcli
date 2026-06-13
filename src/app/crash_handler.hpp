#pragma once

namespace jtcli {

// 安装全套崩溃捕获:SEH 异常 / abort() / 未捕获 C++ 异常 / CRT 非法参数。
// 触发时:
//   1. 落地一份 .dmp 到 <config_dir>/logs/jtcli-crash-YYYYMMDD-HHMMSS.dmp
//      (Visual Studio 直接打开就能看完整调用栈 + 局部变量,前提是 .pdb 在
//      原构建路径或 _NT_SYMBOL_PATH 上)。
//   2. 把符号化的栈帧逐条写进当天的 .log,方便不开 VS 也能粗略定位。
//   3. _exit(3) 立即退出 — 不走 atexit / dtor,避免再次塌房放大事故。
// Debug build 顺便把 _CrtSetReport 的对话框模式重定向到 stderr,不再弹
// 那个三按钮 "Debug Error! abort() has been called" 模态。
//
// 进程内只该调一次,放在 main 一开头 log_init 之后立即调用。
void install_crash_handlers();

}  // namespace jtcli
