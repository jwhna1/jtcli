#include "app/deploy/orchestrator.hpp"

#include "app/deploy/command_template.hpp"
#include "app/log.hpp"
#include "app/ssh/session.hpp"

#include <algorithm>
#include <chrono>

namespace jtcli::deploy {

struct Plan::InternalStep {
    StepPhase phase;
    std::size_t index;
    std::string command;       // 真正发到 shell 的命令(已展开 + 可能加 sudo 前缀)
    std::string stdin_data;    // stdin_secret=true 时的 payload (已展开)
    bool needs_sudo {false};
    bool stdin_secret {false};
    int timeout_sec {300};
};

namespace {

// 把 DeployInputs.values + (distro / sudo 元) 合并成模板展开 vars。
// secrets 单独走 expand_with_secrets,只给 stdin_template 用。
std::map<std::string, std::string> build_template_vars(
        const DeployInputs& inputs,
        const std::string& distro_id) {
    std::map<std::string, std::string> v;
    v["distro"] = distro_id;
    for (const auto& [k, val] : inputs.values) {
        v[k] = val;                // 兼容直接 ${key}
        v["input." + k] = val;     // 兼容 ${input.key}(when 表达式喜欢这个)
    }
    return v;
}

// 给 stdin_template 用 — 把 secrets 也注入。注意 expand_template 会做
// shell_escape — 但 stdin 不需要 shell escape(它直接进进程 stdin),
// 所以 stdin_template 应当全部用 ${key|raw}。
std::string expand_stdin(const std::string& tmpl,
                          const DeployInputs& inputs,
                          const std::string& distro_id) {
    auto v = build_template_vars(inputs, distro_id);
    for (const auto& [k, sec] : inputs.secrets) {
        v[k] = sec.reveal();
        v["input." + k] = sec.reveal();
    }
    return expand_template(tmpl, v);
}

// 选 distro 命中分支的命令模板。优先 command_per_distro[pkg_mgr_or_id],
// 没命中走 step.command。
std::string select_command(const DeployStep& step,
                            const std::string& distro_id,
                            const std::string& pkg_mgr) {
    if (!step.command_per_distro.empty()) {
        // 先按 distro_id 精确匹配
        auto it = step.command_per_distro.find(distro_id);
        if (it != step.command_per_distro.end()) return it->second;
        // 再按 pkg_mgr (apt / dnf / yum) fallback
        it = step.command_per_distro.find(pkg_mgr);
        if (it != step.command_per_distro.end()) return it->second;
    }
    return step.command;
}

// 选 step.detect 分支。规则同 select_command,只是字段来自 detect_per_distro / detect。
std::string select_detect(const DeployStep& step,
                           const std::string& distro_id,
                           const std::string& pkg_mgr) {
    if (!step.detect_per_distro.empty()) {
        auto it = step.detect_per_distro.find(distro_id);
        if (it != step.detect_per_distro.end()) return it->second;
        it = step.detect_per_distro.find(pkg_mgr);
        if (it != step.detect_per_distro.end()) return it->second;
    }
    return step.detect;
}

// 跑 step.detect 命令。session 为 nullptr / detect 为空 → 返回 false(未完成,继续装)。
// detect 跑法跟整 recipe 的 detect_recipe_installed 一致:wrap 一层
// `( cmd ) && printf 'JTCLI_DET_OK' || printf 'JTCLI_DET_NO'`,然后看
// stdout 里有没有 OK 标记。SSH channel 异常 / 命令解析错 → 没 OK 也没 NO →
// 兜底 false(未完成),避免漏装。
bool step_detect_says_done(const DeployStep& step,
                            const std::string& distro_id,
                            const std::string& pkg_mgr,
                            SshSession* session) {
    if (session == nullptr) return false;
    const std::string tmpl = select_detect(step, distro_id, pkg_mgr);
    if (tmpl.empty()) return false;
    // detect 命令只展开 ${distro},不依赖 ${input.*}(detect 必须能在表单
    // 还没填的情况下跑),避免未填字段被替换成空串后误判。
    const std::map<std::string, std::string> dvars{{"distro", distro_id}};
    const std::string expanded = expand_template(tmpl, dvars);
    const std::string wrapped =
        "( " + expanded + " ) && printf 'JTCLI_DET_OK' || printf 'JTCLI_DET_NO'";
    const std::string out = session->run_command(wrapped);
    return out.find("JTCLI_DET_OK") != std::string::npos;
}

void translate_phase(const std::vector<DeployStep>& src,
                      StepPhase phase,
                      const std::string& distro_id,
                      const std::string& pkg_mgr,
                      bool current_user_is_root,
                      const DeployInputs& inputs,
                      std::vector<StepReport>& out_reports,
                      std::vector<Plan::InternalStep>& out_internal,
                      SshSession* session_for_detect) {
    const auto template_vars = build_template_vars(inputs, distro_id);
    for (std::size_t i = 0; i < src.size(); ++i) {
        const auto& s = src[i];
        StepReport rep;
        rep.phase = phase;
        rep.index = i;
        rep.name_zh = s.name_zh;
        rep.name_en = s.name_en;
        rep.needs_sudo = s.needs_sudo;
        rep.stdin_secret = s.stdin_secret;
        rep.status = StepStatus::Pending;

        // when 不通过 → Skipped,不入 internal 队列
        if (!eval_when(s.when, template_vars)) {
            rep.status = StepStatus::Skipped;
            out_reports.push_back(std::move(rep));
            continue;
        }

        const std::string cmd_tmpl = select_command(s, distro_id, pkg_mgr);
        // 跨 distro 没匹配 → 命令为空。把这条 step 标记 Skipped 不入 internal,
        // 否则 execute_plan 会跑空命令(exit=0)让 UI 误以为"装了一堆没用的"。
        // nodejs / pgsql 这类多 distro recipe 受益:Ubuntu 上只显示 apt 路径,
        // RHEL 上只显示 dnf 路径。
        if (cmd_tmpl.empty()) {
            rep.status = StepStatus::Skipped;
            out_reports.push_back(std::move(rep));
            continue;
        }

        // step 级 detect:如果 step 有 detect 命令且命中(exit=0),代表此步
        // 工作已完成,标 AlreadyDone 跳过(不入 internal,本次不执行远端命令)。
        // 用途:重试部署时跳过"早就装好"的步骤,避免触发 apt-get install 反复
        // 接触损坏的 apt lists / dpkg 状态,把单次失败放大成连环失败。
        // detect 失败兜底"未完成",见 step_detect_says_done 注释。
        if (step_detect_says_done(s, distro_id, pkg_mgr, session_for_detect)) {
            rep.status = StepStatus::AlreadyDone;
            // expanded_command 留空(本次不会跑,review 阶段也不显示命令体)
            out_reports.push_back(std::move(rep));
            continue;
        }

        std::string expanded = expand_template(cmd_tmpl, template_vars);

        // apt 系统自愈双闸 — 前后都跑 sync + dpkg --configure -a +
        // apt-get install -f,确保 step 之间不会带"半成品 dpkg 状态"。
        //
        // 设计原因(2026-05-12 加 sync,起因 hermes-agent step 1 fsync EIO):
        //   1. 前置自愈:上一 step 残留状态先清干净再开始
        //   2. sync 让 OS page cache 的 dirty pages 主动刷到磁盘 — 一次
        //      sync 多次小压力,胜过累积大压力时一次 fsync 大冲击触发
        //      底层磁盘 EIO(VPS virtio-blk 抖动场景常见)
        //   3. subshell ( ... ) 包原命令 + 保留 RC=$?,保证收尾命令的
        //      exit code 不污染本 step 的真实退出码
        //   4. 后置自愈:本 step 内部任何 dpkg 中断也补完,下一 step 起步
        //      时面对干净状态
        //
        // 命令链都 idempotent + 无副作用,系统正常时立刻返回不卡时间。
        //
        // 加在 sudo 包装之前,sudo 一并把整段包起来,免得需要两次提权。
        // verify 等 step 通常只用 step.command(无 command_per_distro),
        // 不会触发此前置。
        const bool is_apt_step = (pkg_mgr == "apt"
            && s.command_per_distro.count("apt") > 0);
        if (is_apt_step) {
            expanded =
                // ---- 前闸 ----
                "sync 2>/dev/null || true; "
                "DEBIAN_FRONTEND=noninteractive dpkg --configure -a 2>/dev/null || true; "
                "DEBIAN_FRONTEND=noninteractive apt-get install -f -y 2>/dev/null || true; "
                "sync 2>/dev/null || true; "
                // ---- 原 step (subshell 保护内部 && / ; 链不受 RC 抓取影响) ----
                "( " + expanded + " ); RC=$?; "
                // ---- 后闸 ----
                "sync 2>/dev/null || true; "
                "DEBIAN_FRONTEND=noninteractive dpkg --configure -a 2>/dev/null || true; "
                "DEBIAN_FRONTEND=noninteractive apt-get install -f -y 2>/dev/null || true; "
                "sync 2>/dev/null || true; "
                // 保留原 step 的退出码作为本 shell 退出码
                "exit $RC";
        }

        // sudo wrapper —— 两条路径:
        //   A. 用户配过 NOPASSWD / inputs.sudo_password 空:走 sudo -n,
        //      需要密码就立即失败(不 hang)。
        //   B. inputs.sudo_password 非空:用 sudo -S -p '',从 stdin 第一
        //      行读密码;后续 step 的 stdin_secret 数据接在密码 \n 之后,
        //      sudo 透传给 child。-p '' 抑制 prompt 字符串避免污染 stderr。
        // 同时把 step 标 stdin_secret=true(force) —— 把密码写进 stdin_data,
        // deploy_state 日志层会 redact 输出。
        const bool sudo_with_password =
            s.needs_sudo && !current_user_is_root && !inputs.sudo_password.empty();
        if (s.needs_sudo && !current_user_is_root) {
            if (sudo_with_password) {
                expanded = "sudo -S -p '' -- sh -c " + shell_escape(expanded);
            } else {
                expanded = "sudo -n -- sh -c " + shell_escape(expanded);
            }
        }

        rep.expanded_command = expanded;

        Plan::InternalStep is;
        is.phase = phase;
        is.index = i;
        is.command = expanded;
        is.needs_sudo = s.needs_sudo;
        is.stdin_secret = s.stdin_secret || sudo_with_password;
        is.timeout_sec = s.timeout_sec;
        if (sudo_with_password) {
            // 密码 + '\n' 给 sudo -S;step 自己的 stdin_data 接在后面 (sudo
            // 读完密码会把剩余 stdin 透传给 child 进程)。
            is.stdin_data = inputs.sudo_password.reveal();
            is.stdin_data.push_back('\n');
            if (s.stdin_secret) {
                is.stdin_data += expand_stdin(s.stdin_template, inputs, distro_id);
            }
        } else if (s.stdin_secret) {
            is.stdin_data = expand_stdin(s.stdin_template, inputs, distro_id);
        }
        out_internal.push_back(std::move(is));
        out_reports.push_back(std::move(rep));
    }
}

// 跑一组 preflight 步骤,任一失败即返回 false 并填充 error。
// preflight 的 stdout/stderr 不要回调给 UI(UI 阶段 1 不展示日志),
// 只看 exit code。
bool run_preflight(const std::vector<DeployStep>& preflight,
                    const std::string& distro_id,
                    const std::string& pkg_mgr,
                    bool current_user_is_root,
                    const DeployInputs& inputs,
                    SshSession& session,
                    std::string& out_error) {
    auto template_vars = build_template_vars(inputs, distro_id);
    LOG_INFO(std::string{"deploy: run_preflight inputs.sudo_password.empty="}
             + (inputs.sudo_password.empty() ? "yes" : "no")
             + " is_root=" + (current_user_is_root ? "yes" : "no"));
    for (std::size_t i = 0; i < preflight.size(); ++i) {
        const auto& s = preflight[i];
        if (!eval_when(s.when, template_vars)) continue;

        std::string cmd_tmpl = select_command(s, distro_id, pkg_mgr);
        std::string cmd = expand_template(cmd_tmpl, template_vars);
        // sudo wrapper — 跟 translate_phase 同套逻辑(NOPASSWD/-n vs -S+stdin)。
        // 同一套 sudo 策略要在 preflight 和正式 step 都生效,否则用户输了密码
        // 后 preflight 还报"需要密码"。
        const bool sudo_with_password =
            s.needs_sudo && !current_user_is_root && !inputs.sudo_password.empty();
        LOG_INFO(std::string{"deploy: preflight step ["} + s.name_zh
                 + "] needs_sudo=" + (s.needs_sudo ? "yes" : "no")
                 + " sudo_with_password=" + (sudo_with_password ? "yes" : "no"));
        if (s.needs_sudo && !current_user_is_root) {
            if (sudo_with_password) {
                cmd = "sudo -S -p '' -- sh -c " + shell_escape(cmd);
            } else {
                cmd = "sudo -n -- sh -c " + shell_escape(cmd);
            }
        }
        std::string stdin_data;
        if (sudo_with_password) {
            stdin_data = inputs.sudo_password.reveal();
            stdin_data.push_back('\n');
        }
        std::string err_buf;
        const auto rc = session.exec_command_streaming(
            cmd, stdin_data, /*on_stdout*/{},
            [&err_buf](std::string_view chunk) {
                err_buf.append(chunk);
            },
            s.timeout_sec, [] { return false; });
        if (!rc.started) {
            out_error = "preflight 通信失败: " + rc.error;
            return false;
        }
        if (rc.exit_code != 0) {
            out_error = std::string{"preflight 步骤「"} + s.name_zh
                + "」失败 (exit="
                + std::to_string(rc.exit_code) + ")";
            if (!err_buf.empty()) {
                // 只取最后 200 字节,避免日志暴洪
                if (err_buf.size() > 200) err_buf = err_buf.substr(err_buf.size() - 200);
                out_error += ": " + err_buf;
            }
            return false;
        }
    }
    return true;
}

// 探测远端 pkg_mgr (orchestrator 内重新拿一次,避免依赖 caller 传入)。
// 当前让 caller 传 distro_id;pkg_mgr 走 os_probe::DistroInfo。
// 这里简单从 distro_id 反推。
std::string pkg_mgr_for(const std::string& distro_id) {
    if (distro_id == "ubuntu" || distro_id == "debian") return "apt";
    if (distro_id == "rhel" || distro_id == "centos" || distro_id == "rocky"
        || distro_id == "almalinux" || distro_id == "fedora"
        || distro_id == "ol" || distro_id == "amzn") {
        return "dnf";
    }
    return {};
}

}  // namespace

bool probe_is_root(SshSession& session) {
    const std::string out = session.run_command("id -u 2>/dev/null");
    // 输出可能带换行 / 空格
    std::string trimmed;
    for (char c : out) {
        if (c >= '0' && c <= '9') trimmed.push_back(c);
        else if (!trimmed.empty()) break;
    }
    return trimmed == "0";
}

Plan plan_recipe(const DeployRecipe& recipe,
                  const DeployInputs& inputs,
                  const std::string& distro_id,
                  bool current_user_is_root,
                  SshSession& session) {
    Plan plan;
    plan.internal = std::make_shared<std::vector<Plan::InternalStep>>();
    const std::string pkg_mgr = pkg_mgr_for(distro_id);

    // ---- preflight ----
    std::string preflight_error;
    plan.preflight_ok = run_preflight(
        recipe.preflight, distro_id, pkg_mgr,
        current_user_is_root, inputs, session, preflight_error);
    plan.preflight_error = std::move(preflight_error);
    if (!plan.preflight_ok) {
        return plan;
    }

    // ---- steps ----
    // session 传进去,translate_phase 会按 step.detect 命中情况标 AlreadyDone。
    translate_phase(recipe.steps, StepPhase::Step,
                     distro_id, pkg_mgr,
                     current_user_is_root, inputs,
                     plan.all_steps, *plan.internal, &session);

    // ---- verify ----
    // verify 步骤本身就是"装完体检",通常是 --version / is-active 之类的快查,
    // 没必要再 detect 跳过(verify detect 命中跟 verify 本体命中 90% 重叠,
    // 引入额外复杂度还遮盖了真实校验结果)。传 nullptr。
    translate_phase(recipe.verify, StepPhase::Verify,
                     distro_id, pkg_mgr,
                     current_user_is_root, inputs,
                     plan.all_steps, *plan.internal, nullptr);

    return plan;
}

Plan plan_uninstall(const DeployRecipe& recipe,
                      const DeployInputs& inputs,
                      const std::string& distro_id,
                      bool current_user_is_root) {
    Plan plan;
    plan.internal = std::make_shared<std::vector<Plan::InternalStep>>();
    plan.preflight_ok = true;  // 卸载不跑 preflight,直接进 steps

    const std::string pkg_mgr = pkg_mgr_for(distro_id);
    // uninstall 步骤跳过 detect:卸载的 detect 语义是"还在不在",一旦命中
    // 等于"装着的"=> 应该卸,而不是跳过。所以根本不该跑 step.detect 来决定
    // 跳卸载步骤。传 nullptr 关掉。
    translate_phase(recipe.uninstall, StepPhase::Step,
                     distro_id, pkg_mgr,
                     current_user_is_root, inputs,
                     plan.all_steps, *plan.internal, nullptr);
    return plan;
}

Plan plan_verify_only(const DeployRecipe& recipe,
                       const DeployInputs& inputs,
                       const std::string& distro_id,
                       bool current_user_is_root) {
    Plan plan;
    plan.internal = std::make_shared<std::vector<Plan::InternalStep>>();
    plan.preflight_ok = true;  // 仅校验路径跳过 preflight

    const std::string pkg_mgr = pkg_mgr_for(distro_id);
    translate_phase(recipe.verify, StepPhase::Verify,
                     distro_id, pkg_mgr,
                     current_user_is_root, inputs,
                     plan.all_steps, *plan.internal, nullptr);
    return plan;
}

bool detect_recipe_installed(const DeployRecipe& recipe,
                              const std::string& distro_id,
                              SshSession& session) {
    if (recipe.detect.empty()) return false;
    const std::string pkg_mgr = pkg_mgr_for(distro_id);
    const std::map<std::string, std::string> empty_vars{
        {"distro", distro_id},
    };
    // 用 run_command 比 exec_command_streaming 更稳:run_command 是已
    // 验证过的探测路径(RemoteMonitor 在用),而 streaming 在并发时偶尔
    // channel open 失败。detect 命令短促,合并 stdout/stderr 不影响判断 —
    // 我们改用 run_command 在命令末尾追加 `&& echo OK || echo NOPE`
    // 把 exit code 化成 stdout 字符串。
    for (const auto& s : recipe.detect) {
        const std::string cmd_tmpl = select_command(s, distro_id, pkg_mgr);
        const std::string base = expand_template(cmd_tmpl, empty_vars);
        const std::string wrapped =
            "( " + base + " ) && printf 'JTCLI_DET_OK' || printf 'JTCLI_DET_NO'";
        const std::string out = session.run_command(wrapped);
        if (out.find("JTCLI_DET_OK") != std::string::npos) return true;
        // 没找到 OK 也没找到 NO → 命令根本没跑(channel 失败 / 超时)
        // 这种状态宁可报"未装"以免无限挂着,但记录到 stdout 用户可在
        // log 里追溯。
    }
    return false;
}

Plan plan_post_init(const DeployRecipe::PostInstallInit& post,
                      const DeployInputs& inputs,
                      const std::string& distro_id,
                      bool current_user_is_root) {
    Plan plan;
    plan.internal = std::make_shared<std::vector<Plan::InternalStep>>();
    plan.preflight_ok = true;
    const std::string pkg_mgr = pkg_mgr_for(distro_id);
    // post_init 是用户提交了表单(密码 / 库名等)后才跑的初始化 SQL,
    // 每次都是新一轮、要带最新密码进去。step.detect 跳过没意义。
    translate_phase(post.steps, StepPhase::PostInit,
                     distro_id, pkg_mgr,
                     current_user_is_root, inputs,
                     plan.all_steps, *plan.internal, nullptr);
    return plan;
}

bool execute_plan(Plan& plan,
                   SshSession& session,
                   Listener& listener,
                   const DeployInputs& /*inputs*/,
                   std::function<bool()> should_cancel) {
    if (!plan.preflight_ok) {
        listener.on_finished(false);
        return false;
    }
    listener.on_plan_ready(plan.all_steps);

    bool overall_ok = true;
    auto& internals = *plan.internal;

    // all_steps 包含 Skipped 的占位;internal 是要真跑的子集。
    // 用 (phase, index) 索引找到对应 StepReport 写状态。
    auto find_report = [&](StepPhase ph, std::size_t idx) -> StepReport* {
        for (auto& r : plan.all_steps) {
            if (r.phase == ph && r.index == idx) return &r;
        }
        return nullptr;
    };

    for (std::size_t k = 0; k < internals.size(); ++k) {
        const auto& is = internals[k];
        auto* rep = find_report(is.phase, is.index);
        if (rep == nullptr) continue;

        if (should_cancel && should_cancel()) {
            rep->status = StepStatus::Canceled;
            overall_ok = false;
            listener.on_step_finished(*rep);
            // 后续未跑的 internal step,把对应 report 标 Skipped
            for (std::size_t j = k + 1; j < internals.size(); ++j) {
                if (auto* r = find_report(internals[j].phase, internals[j].index)) {
                    r->status = StepStatus::Skipped;
                    listener.on_step_finished(*r);
                }
            }
            break;
        }

        rep->status = StepStatus::Running;
        listener.on_step_started(*rep);

        // 流式回调 — 在累计到 stdout_buf 的同时推 listener
        StepReport* rep_ptr = rep;
        auto on_out = [rep_ptr, &listener](std::string_view chunk) {
            rep_ptr->stdout_buf.append(chunk);
            listener.on_stdout(*rep_ptr, chunk);
        };
        auto on_err = [rep_ptr, &listener](std::string_view chunk) {
            rep_ptr->stderr_buf.append(chunk);
            listener.on_stderr(*rep_ptr, chunk);
        };

        const auto rc = session.exec_command_streaming(
            is.command, is.stdin_data,
            on_out, on_err,
            is.timeout_sec,
            should_cancel ? should_cancel : std::function<bool()>{});

        rep->exit_code = rc.exit_code;
        if (!rc.started) {
            rep->status = StepStatus::Failed;
            rep->error = rc.error;
            overall_ok = false;
        } else if (rc.canceled) {
            rep->status = StepStatus::Canceled;
            overall_ok = false;
        } else if (rc.timed_out) {
            rep->status = StepStatus::Failed;
            rep->error = "超时(" + std::to_string(is.timeout_sec) + "s)";
            overall_ok = false;
        } else if (rc.exit_code != 0) {
            rep->status = StepStatus::Failed;
            rep->error = "exit=" + std::to_string(rc.exit_code);
            overall_ok = false;
        } else {
            rep->status = StepStatus::Succeeded;
        }
        listener.on_step_finished(*rep);

        if (!overall_ok) {
            // 失败 → 后续未跑的标 Skipped
            for (std::size_t j = k + 1; j < internals.size(); ++j) {
                if (auto* r = find_report(internals[j].phase, internals[j].index)) {
                    r->status = StepStatus::Skipped;
                    listener.on_step_finished(*r);
                }
            }
            break;
        }
    }

    listener.on_finished(overall_ok);
    return overall_ok;
}

}  // namespace jtcli::deploy
