#pragma once

// Orchestrator — 跑一份 Recipe 的执行器。
// Author: 曾能混 <jwhna1@gmail.com>
//
// 同步执行,一次跑一个 Recipe,worker 线程内调用。逐步进度 / 输出
// 通过 Listener 回调推给 UI(UI 那边需要把回调里收到的数据拷贝到自己
// 的状态里 + 在 UI 线程里做 rebuild)。
//
// 失败处理:任何 preflight / step / verify 失败 → 立即停;不自动回滚,
// 把后续步骤标记 Skipped 报给 UI。

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "app/deploy/recipe.hpp"

namespace jtcli {

class SshSession;

namespace deploy {

enum class StepPhase : std::uint8_t { Preflight, Step, Verify, PostInit };

enum class StepStatus : std::uint8_t {
    Pending,
    Running,
    Succeeded,
    Failed,
    Skipped,      // 由于前置失败 / when=false / 跨 distro 无命令
    AlreadyDone,  // step.detect 命中,代表的工作已完成,本次不执行
    Canceled,     // 用户取消
};

struct StepReport {
    StepPhase phase {StepPhase::Step};
    std::size_t index {0};   // 在所属 phase 列表里的序号
    std::string name_zh;
    std::string name_en;
    // expanded_command:已经展开了 ${var} 的最终 shell 命令,UI 阶段 3
    // 「确认」展示给用户。stdin_secret 步骤 expanded_stdin 不暴露,UI
    // 显示 "<sensitive input>"。
    std::string expanded_command;
    bool needs_sudo {false};
    bool stdin_secret {false};
    StepStatus status {StepStatus::Pending};
    int exit_code {-1};
    std::string error;
    // 累计 stdout / stderr(供 UI 在结束后回看;实时输出走 Listener)
    std::string stdout_buf;
    std::string stderr_buf;
};

// Orchestrator 跑过程中的事件回调。所有回调都在 worker 线程,UI 端要么
// 用 Application::post 投回 UI 线程,要么用线程安全的状态。
class Listener {
public:
    virtual ~Listener() = default;
    // 一份 ExecPlan 准备好(命令展开完成),UI 阶段 3「确认」用这个。
    virtual void on_plan_ready(const std::vector<StepReport>& /*plan*/) {}
    // 每个 step 开始 / 结束。
    virtual void on_step_started(const StepReport& /*step*/) {}
    virtual void on_step_finished(const StepReport& /*step*/) {}
    virtual void on_stdout(const StepReport& /*step*/, std::string_view /*chunk*/) {}
    virtual void on_stderr(const StepReport& /*step*/, std::string_view /*chunk*/) {}
    // 整个 recipe 跑完(成功或失败)
    virtual void on_finished(bool /*success*/) {}
};

// 用户表单填写的输入。Password 类型的值放 secrets,其它 Text/Int/Bool/Choice
// 的值放 inputs(string 化)。展开 stdin_template 时 secrets 也会被注入,
// 但绝不写日志 / on_stdout / on_stderr 回调。
struct DeployInputs {
    std::map<std::string, std::string> values;     // 非敏感
    std::map<std::string, SecretString> secrets;   // 仅 stdin_template 注入

    // 远端账号的 sudo 密码(可选)。非空时,orchestrator 把 needs_sudo
    // 的命令包成 `sudo -S -p '' -- sh -c <cmd>` 通过 stdin 透传密码,
    // 走交互模式;空则维持 `sudo -n` 非交互(需远端 NOPASSWD 配置)。
    // 仅本次部署 worker 内存存活,worker 结束即销毁,绝不写日志 /
    // 不持久化到 ConnectionStore。
    SecretString sudo_password;
};

// 跑 Recipe 主入口。同步,worker thread。
//
// 先跑 preflight(任一失败 → 整体失败),然后渲染 plan(所有 step 的
// expanded_command),回调 Listener::on_plan_ready 让 UI 阶段 3 显示
// 给用户审。注意:UI 想做"用户审过才执行"的话,自己在 on_plan_ready
// 之后阻塞用户决策(set 一个 atomic await flag),Orchestrator 的接口
// 简化版本默认拿到 plan 直接跑 — 更安全的做法是把 preflight + plan
// 与 steps + verify 切成两个 API。当前实现走"两段式":
//   plan_recipe(recipe, inputs, distro, session) -> Plan
//   execute_plan(plan, listener)
//
// UI 这样调:
//   1. 阶段 1 准备:plan_recipe → 看 preflight 结果 + plan
//   2. 用户审完 → 阶段 4:execute_plan
struct Plan {
    bool preflight_ok {false};
    std::string preflight_error;
    std::vector<StepReport> all_steps;  // preflight + steps + verify 全顺序
    // 内部用,execute_plan 解码:
    struct InternalStep;
    std::shared_ptr<std::vector<InternalStep>> internal;
};

Plan plan_recipe(const DeployRecipe& recipe,
                  const DeployInputs& inputs,
                  const std::string& distro_id,    // os_probe 拿到的 ID
                  bool current_user_is_root,
                  SshSession& session);

// 卸载 plan — 跑 recipe.uninstall 步骤(+ 隐式的"预检查 sudo")。不跑 preflight
// 也不跑 verify(verify 在卸载语义下应当 fail)。
Plan plan_uninstall(const DeployRecipe& recipe,
                     const DeployInputs& inputs,
                     const std::string& distro_id,
                     bool current_user_is_root);

// 仅 verify plan — 已装时用户选「仅校验」走这条;只翻译 recipe.verify,
// preflight 跳过(已经装好的环境通常已满足 preflight)。
Plan plan_verify_only(const DeployRecipe& recipe,
                       const DeployInputs& inputs,
                       const std::string& distro_id,
                       bool current_user_is_root);

// 探测一个 recipe 是否已装(同步阻塞,worker thread 调用)。
// 跑 recipe.detect 任一命令 exit=0 → 已装。command_per_distro 选分支。
// 失败 / detect 列表为空 / session 未连 → 未装。
bool detect_recipe_installed(const DeployRecipe& recipe,
                              const std::string& distro_id,
                              SshSession& session);

// 跑出 plan。listener 回调在 worker 线程触发。should_cancel 立即取消。
// 返回值:全部 step 都 Succeeded → true。
bool execute_plan(Plan& plan,
                   SshSession& session,
                   Listener& listener,
                   const DeployInputs& inputs,
                   std::function<bool()> should_cancel);

// post_install_init 走单独的 plan + execute(因为表单是用户在阶段 5
// 才填的,跟主 plan 不同步)。
Plan plan_post_init(const DeployRecipe::PostInstallInit& post,
                      const DeployInputs& inputs,
                      const std::string& distro_id,
                      bool current_user_is_root);

// 探测当前 SSH 用户是否是 root(`id -u` == 0)。
bool probe_is_root(SshSession& session);

}  // namespace deploy
}  // namespace jtcli
