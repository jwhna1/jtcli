#pragma once

#include <memory>
#include <string>

#include "app/i18n.hpp"
#include "app/proxy_edit_dialog_state.hpp"
#include "app/proxy_store.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

// 「新建/编辑代理服务器」子对话框 widget。截图风格:小卡片 (420x360),
// 标题 + 关闭 X + 6 行表单 (名称 / 类型 / 主机 / 端口 / 用户名 / 密码) +
// 底部确定 / 取消。Esc 取消, Enter 确定。
//
// build_into() 函数式接口:外部 (main_window.cpp) 跟 NewConnectionDialog
// 一样调一次 build_into(root, win_w, win_h) — z-order 上 ProxyEdit 永远
// append 在 NewConnectionDialog 之后, 保证它的 widget paint 在最上层。
//
// confirm:读 widget 字段值 → 构造 ProxyServer → ProxyStore::add 或 update
//          (按 editing_id() 分派) → close()。同步会触发 ProxyStore::on_changed,
//          上游 NewConnectionDialog 的 ProxyTable 下次 paint 自动刷新。
void append_proxy_edit_modal(jtui::Panel& root, float win_w, float win_h);

}  // namespace jtcli
