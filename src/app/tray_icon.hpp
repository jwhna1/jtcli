#pragma once

namespace jtcli {

// Shell_NotifyIcon 系统托盘图标(任务栏右下通知区)。
//   init  : run() 进入消息泵之后调一次,创建 message-only HWND + 注册图标。
//           HWND 创建必须在 GUI 线程,走 app.post([] { init_tray_icon(); })。
//   destroy: app.run() 返回后调一次,把托盘图标 NIM_DELETE 掉,否则系统会
//           留一个"幽灵图标",鼠标划过才消失。
//   show_main_window: 把当前 jtUI.Window 拉到前台 + restore minimized 状态。
//           菜单 / 单击托盘图标都用这个。
//
// 全部静默失败:Shell_NotifyIcon / RegisterClass 出错只是没有托盘图标,
// 不影响主程序运行。
void init_tray_icon();
void destroy_tray_icon();
void show_main_window();

}  // namespace jtcli
