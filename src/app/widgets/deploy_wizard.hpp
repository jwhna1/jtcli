#pragma once

// 部署向导 modal — 5 阶段(+ post_init 3 子阶段)的 全屏对话框。
// Author: 曾能混 <jwhna1@gmail.com>
//
// 当前实现:
//   - 表单字段:每个 DeployInput 一个 TextInput(Password 走 set_password,
//     Bool 用 "true"/"false" 文本,Choice 用 prefix 逗号分隔显示提示用户填一个)
//   - Review 阶段只显示展开后的命令列表 + 一个"开始部署"按钮(不做 checkbox
//     强制确认,文档要求的"我已阅读"勾选简化掉,文字强调即可)
//   - Running 阶段实时显示步骤状态 + 当前步骤的最后 600 字节 stdout/stderr
//
// 不做花哨动画 / spinner;够用即可。

#include <cstddef>
#include <string>
#include <vector>

#include "app/deploy_state.hpp"
#include "app/i18n.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

class DeployWizardDialog : public jtui::Widget {
public:
    DeployWizardDialog(float window_w, float window_h);

    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "DeployWizardDialog";
    }

    void on_click(jtui::PointF p) override;
    bool on_event(jtui::Event& ev) override;
    void paint(jtui::PaintContext& ctx) const override;

private:
    void layout_();
    void rebuild_form_inputs_();
    void rebuild_post_init_inputs_();

    // 静态布局点 — paint / hit-test 用。
    [[nodiscard]] jtui::RectF primary_btn_() const noexcept;
    [[nodiscard]] jtui::RectF secondary_btn_() const noexcept;
    // 第三个按钮(AlreadyInstalled 阶段的「卸载」),在 secondary 左边。
    [[nodiscard]] jtui::RectF tertiary_btn_() const noexcept;
    // 第四个按钮(AlreadyInstalled 阶段的「取消」),在 tertiary 左边。
    [[nodiscard]] jtui::RectF quaternary_btn_() const noexcept;

    float window_w_;
    float window_h_;
    jtui::RectF card_rect_ {};

    // 当前 phase 渲染的 input 控件;rebuild 一次,后续 phase 切换可能需要重建。
    // 用 raw 指针记忆,生命周期由 children 持有。
    std::vector<std::pair<std::string, jtui::TextInput*>> form_inputs_;
    std::vector<std::pair<std::string, jtui::TextInput*>> post_init_form_inputs_;

    // sudo 密码输入框 — 仅 !is_root 时 rebuild_form_inputs_ 创建,放在
    // recipe inputs 列表最下方,跟主表单一起提交。不在 form_inputs_ 里
    // (避免被当成 recipe input key 写到 state.inputs)。
    jtui::TextInput* sudo_password_input_ {nullptr};

    // Bool 类型字段自绘 checkbox 状态 — 不走 TextInput / jtui::Widget,paint
    // 时直接画 + on_click 时按 rect hit-test toggle state.inputs。这是为了
    // 卸载流程的可选清理项体验:让用户敲 "true"/"false" 反人类。
    struct BoolCheckbox {
        std::string key;
        bool danger {false};
        jtui::RectF hit_rect {};   // 含 checkbox 方框 + label 的点击区域
        jtui::RectF box_rect {};   // 仅方框,paint 用
    };
    std::vector<BoolCheckbox> bool_checkboxes_;

    // form 渲染过的 phase 标记 — 切到不同 phase 时重建对应 inputs。
    DeployWizardState::Phase last_built_phase_ {DeployWizardState::Phase::Closed};
};

}  // namespace jtcli
