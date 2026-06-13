#pragma once

#include <optional>
#include <string>

#include "app/proxy_store.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

// 「新建/编辑代理服务器」子对话框状态。小型模态对话框 —— 弹在
// NewConnectionDialog 之上 (z-order 后挂),scrim 只盖父对话框区域之上。
//
// 模式区分:editing_id() 空 = 新建, 非空 = 编辑该 ProxyServer.id (close 前
// 不可变,跟 g_editing 同款 snapshot)。confirm 时写回 ProxyStore::add 或
// update,触发 ProxyStore::on_changed → NewConnectionDialog 的 ProxyTable
// 下次 paint 自动读到新数据。
class ProxyEditDialogState {
public:
    [[nodiscard]] static bool is_open() noexcept;

    // 新建模式: editing_id 空, 弹窗字段默认值。
    static void open();

    // 编辑模式: 弹窗字段从 ProxyStore::find(id) 预填。id 找不到则等同 open()。
    static void open_for_edit(std::string proxy_id);

    static void close();

    // editing 模式下的目标 id, 新建模式返回空 optional。confirm handler 用
    // 它分派 ProxyStore::add vs update。
    [[nodiscard]] static const std::string& editing_id() noexcept;

    [[nodiscard]] static jtui::Signal<>& on_changed() noexcept;

    ProxyEditDialogState() = delete;
};

}  // namespace jtcli
