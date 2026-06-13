#pragma once

// 部署向导的全局状态 — 跟其它 *DialogState 一样 singleton 模式,
// on_changed() emit 触发主窗口 rebuild。
//
// 5 阶段(+ post-init 形式上的第 6 阶段):
//   Closed (无 modal)
//   Probe       探测 distro / preflight 跑中
//   Form        渲染 inputs 表单等用户填
//   Review      把 plan 给用户审命令
//   Running     执行 + 流式输出
//   Done        显示摘要 + (有 post_init 的话)弹二级表单
//   PostInitForm
//   PostInitRunning
//   PostInitDone
//
// Author: 曾能混 <jwhna1@gmail.com>

#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "app/deploy/orchestrator.hpp"
#include "app/deploy/recipe.hpp"
#include "app/deploy/secret_string.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

class Session;

// 全局信号 — sidebar 上的 detect worker 探测完成后 emit,main.cpp 连这
// 个 signal 触发主窗 rebuild,sidebar 卡片按钮文案/颜色随之刷新。
jtui::Signal<>& deploy_detect_changed_signal() noexcept;

class DeployWizardState {
public:
    enum class Phase {
        Closed,
        Probing,        // 阶段 1
        AlreadyInstalled,    // Probing 后复检发现已装(Install 模式),用户三选一
        NotInstalledFound,   // Probing 后复检发现未装(Uninstall 模式),提示关闭
        FillingForm,    // 阶段 2
        Reviewing,      // 阶段 3
        Running,        // 阶段 4
        Done,           // 阶段 5(主流程结束)
        PostInitForm,   // 第二个表单
        PostInitRunning,
        PostInitDone,
    };

    enum class Mode {
        Install,
        Uninstall,
        VerifyOnly,   // AlreadyInstalled 阶段用户选「仅校验」后切到这个 mode
    };

    [[nodiscard]] static bool is_open() noexcept;
    [[nodiscard]] static Phase phase() noexcept;
    [[nodiscard]] static Mode mode() noexcept;
    [[nodiscard]] static const deploy::DeployRecipe* recipe() noexcept;

    // 用 recipe id + 当前 active session 触发部署。session 必须已连接。
    static void open(const std::string& recipe_id,
                       std::shared_ptr<Session> session);
    // 卸载入口 — UI 须在调这个之前先弹 ConfirmDialog 二次确认。
    static void open_uninstall(const std::string& recipe_id,
                                  std::shared_ptr<Session> session);
    static void close();   // 关 modal,如果在 Running 中先取消执行

    // 阶段流转 — UI 按钮触发。
    static void advance_to_form();        // Probing → FillingForm(自动,probe 完)
    static void advance_to_review();      // Form → Review(下一步按钮)
    static void start_execute();          // Review → Running(确认按钮)
    static void cancel_execute();         // Running → Done(失败状态)
    static void advance_to_post_init();   // Done → PostInitForm(若有)
    static void start_post_init();        // PostInitForm → PostInitRunning
    static void post_init_finished();     // PostInitRunning → PostInitDone

    // 复检发现已装时的两个分支(AlreadyInstalled 阶段):
    //   redeploy:  用户坚持重装 → 走原 Install 流程(FillingForm)
    //   verify_only: 仅跑 verify 步骤校验已装版本/服务状态 → 直接进 Running
    static void proceed_with_redeploy();
    static void proceed_with_verify_only();
    // 第三个分支:就地切到卸载流程,不需要先关弹窗再回 sidebar 点卸载。
    // 复用 open_uninstall:重置 state,phase 回 Probing,mode = Uninstall。
    static void switch_to_uninstall();

    // 表单字段读写。secrets 单独存。
    static void set_input(const std::string& key, const std::string& value);
    static void set_secret(const std::string& key, std::string value);
    [[nodiscard]] static const std::map<std::string, std::string>& inputs();

    // sudo 密码 — 仅 !is_root 时 UI 渲染。非空 worker 会把所有 needs_sudo
    // step 包成 `sudo -S` 透传;空回退 `sudo -n` 走 NOPASSWD。setter 用
    // string by-value,内部转 SecretString;不暴露 getter(避免 UI 误把
    // 密码拷贝到非 secret 容器)。
    static void set_sudo_password(std::string value);
    [[nodiscard]] static bool has_sudo_password() noexcept;
    // 注意:secrets 不暴露读取接口给 UI(UI 渲染 password 字段时用 set + 占位符)
    // post_init 类似走 set_post_init_input / set_post_init_secret
    static void set_post_init_input(const std::string& key, const std::string& value);
    static void set_post_init_secret(const std::string& key, std::string value);
    [[nodiscard]] static const std::map<std::string, std::string>& post_init_inputs();

    // 探测结果(distro id / pretty name / arch / 是否 root)。Probing 阶段填。
    [[nodiscard]] static const std::string& distro_id();
    [[nodiscard]] static const std::string& distro_pretty();
    [[nodiscard]] static bool current_user_is_root();
    [[nodiscard]] static const std::string& probe_error();  // 非空 → 探测失败
    [[nodiscard]] static const std::string& preflight_error();  // 非空 → preflight 失败

    // Plan + StepReports — UI 阶段 3/4 渲染。Plan 不 expose internal,
    // 只给 UI 看 all_steps(包含 expanded_command,sensitive 步骤 stdin 已脱敏)。
    //
    // 注意:返回拷贝(snapshot),不返回引用。worker thread 持锁更新 stdout_buf
    // (apt-get install 等长命令流式追加),UI paint 时遍历 vector 必须拿一份
    // 静止快照,否则 MSVC Debug STL checked iterator 会触发 abort。
    [[nodiscard]] static std::vector<deploy::StepReport> step_reports();
    [[nodiscard]] static std::vector<deploy::StepReport> post_init_step_reports();
    [[nodiscard]] static bool overall_success();

    // 全局信号 — UI 监听重新 build。
    [[nodiscard]] static jtui::Signal<>& on_changed() noexcept;

    DeployWizardState() = delete;
};

}  // namespace jtcli
