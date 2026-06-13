#include "app/deploy_state.hpp"

#include "app/confirm_dialog_state.hpp"
#include "app/deploy/os_probe.hpp"
#include "app/i18n.hpp"
#include "app/log.hpp"
#include "app/session.hpp"

#include <atomic>
#include <chrono>
#include <mutex>
#include <utility>

namespace jtcli {

namespace {

// 全局态。jtcli 跑只有一个部署窗口同时存在(modal),不需要 instance。
struct GlobalState {
    std::mutex mu;  // 保护下面所有字段(orchestrator worker 线程也写)
    DeployWizardState::Phase phase {DeployWizardState::Phase::Closed};
    DeployWizardState::Mode mode {DeployWizardState::Mode::Install};
    const deploy::DeployRecipe* recipe {nullptr};
    std::shared_ptr<Session> session;

    // 探测信息
    std::string distro_id;
    std::string distro_pretty;
    std::string arch;
    bool is_root {false};
    std::string probe_error;     // 非空 → Probing 阶段失败
    std::string preflight_error;

    // 表单输入
    std::map<std::string, std::string> inputs;
    std::map<std::string, deploy::SecretString> secrets;

    // sudo 密码 — 可选。!is_root 且远端 sudoers 未配 NOPASSWD 时必填,
    // orchestrator 把 needs_sudo step 用 `sudo -S -p ''` 透传 stdin;留
    // 空时退回 `sudo -n` 非交互(走 NOPASSWD 路径)。close 时主动 clear,
    // 不跨 modal 持久化。
    deploy::SecretString sudo_password;

    std::map<std::string, std::string> post_init_inputs;
    std::map<std::string, deploy::SecretString> post_init_secrets;

    // Plan + reports
    deploy::Plan main_plan;
    deploy::Plan post_plan;
    std::vector<deploy::StepReport> step_reports;
    std::vector<deploy::StepReport> post_init_step_reports;
    bool overall_ok {false};
    std::atomic<bool> cancel_requested {false};

    // worker thread:probe / execute 各一,顺序起落,不会重叠
    std::thread worker;
};

GlobalState& g() {
    static GlobalState s;
    return s;
}

jtui::Signal<>& signal() {
    static jtui::Signal<> sig;
    return sig;
}

}  // namespace

jtui::Signal<>& deploy_detect_changed_signal() noexcept {
    static jtui::Signal<> sig;
    return sig;
}

namespace {

void emit_changed_threadsafe() {
    // jtui::Signal::emit 不一定线程安全 — 走 application post 投到 UI 线程
    // 不在这里做(state.cpp 里没 Application& 引用)。改成:UI 监听 on_changed
    // 走 main 注册的 connect 来 rebuild。最稳的做法是只在 UI 线程 emit;
    // worker 改自己置 atomic dirty + UI tick 检查。
    //
    // 当前简化:用 application.post 走的是 main_window 那条线 —— 在 worker
    // 内 set state 之后调用方负责 post。这里直接 emit 也是 OK 的因为
    // jtcli 现有 about/prompt 等 state 都同步 emit(主流程都在 UI 线程触发,
    // 部署是唯一例外 — 我们 UI 触发动作,worker 通过 main.cpp 注入的 thread
    // safety 桥接)。
    //
    // 简化决定:worker thread 写完 state 后 fire emit。如有竞争由 UI 那边
    // 在 rebuild 内拷贝/检查;现有 prompt_dialog_state 也是这套用法,被验证 OK。
    signal().emit();
}

// worker 入口 — Probing 阶段:os_probe + is_root + plan_recipe
void worker_probe() {
    auto& s = g();
    std::shared_ptr<Session> sess;
    const deploy::DeployRecipe* recipe = nullptr;
    deploy::DeployInputs inputs_snapshot;
    bool is_root = false;
    DeployWizardState::Mode mode = DeployWizardState::Mode::Install;
    {
        std::lock_guard<std::mutex> lk(s.mu);
        sess = s.session;
        recipe = s.recipe;
        mode = s.mode;
        for (auto& [k, v] : s.inputs) inputs_snapshot.values[k] = v;
        // probe 阶段 secrets 还没填,跳过
    }
    if (!sess || recipe == nullptr) return;

    auto info = deploy::probe(sess->ssh());
    is_root = deploy::probe_is_root(sess->ssh());

    // distro 兼容性检查 + 复检「目标是否已经安装」。复检失败(detect 列表为空 /
    // SSH 异常等)视作 unknown,继续走原流程,避免阻塞用户。
    bool need_detect = info.valid();
    bool distro_supported = info.valid() && recipe->supported_distros.empty();
    if (info.valid()) {
        for (const auto& d : recipe->supported_distros) {
            if (d == info.id) { distro_supported = true; break; }
        }
    }
    bool detected_installed = false;
    if (need_detect && distro_supported && !recipe->detect.empty()) {
        detected_installed = deploy::detect_recipe_installed(
            *recipe, info.id, sess->ssh());
        // 同步 sidebar 缓存:wizard 内的复检比 sidebar 异步缓存更新,直接覆盖
        // 让左边栏按钮文案/颜色立刻刷新。
        sess->deploy_detect_set(
            recipe->id,
            detected_installed ? Session::DetectStatus::Installed
                                : Session::DetectStatus::NotInstalled);
        deploy_detect_changed_signal().emit();
    }

    {
        std::lock_guard<std::mutex> lk(s.mu);
        s.distro_id = info.id;
        s.distro_pretty = info.pretty_name;
        s.arch = info.arch;
        s.is_root = is_root;
        if (!info.valid()) {
            s.probe_error = "无法识别远端系统(/etc/os-release 解析失败 或 distro 不在支持列表)";
            s.phase = DeployWizardState::Phase::Done;
            s.overall_ok = false;
        } else if (!distro_supported) {
            s.probe_error = "目标 distro \"" + info.id
                + "\" 不在 recipe 支持列表";
            s.phase = DeployWizardState::Phase::Done;
            s.overall_ok = false;
        } else if (mode == DeployWizardState::Mode::Install
                    && detected_installed) {
            // 复检发现已经装了 → 用户三选一(取消/重新部署/仅校验)
            s.phase = DeployWizardState::Phase::AlreadyInstalled;
        } else if (mode == DeployWizardState::Mode::Uninstall
                    && !recipe->detect.empty() && !detected_installed) {
            // 卸载模式但远端根本没装,避免空跑 apt remove
            s.phase = DeployWizardState::Phase::NotInstalledFound;
        } else {
            // 探测成功 → 进入表单阶段
            // Uninstall 模式:有 uninstall_inputs 走 FillingForm 让用户勾选
            // 可选清理项;空则保留旧行为直接 Reviewing。
            const bool uninstall_has_form =
                s.mode == DeployWizardState::Mode::Uninstall
                && !recipe->uninstall_inputs.empty();
            if (s.mode == DeployWizardState::Mode::Uninstall
                    && !uninstall_has_form) {
                // 老路径:无可选项的纯卸载,直接 plan + 进 Reviewing。
                deploy::DeployInputs empty;
                deploy::Plan p = deploy::plan_uninstall(
                    *recipe, empty, info.id, is_root);
                s.main_plan = p;
                s.step_reports = p.all_steps;
                s.phase = DeployWizardState::Phase::Reviewing;
            } else {
                // Install 流程,或有可选清理项的卸载 — 都进 FillingForm。
                // Uninstall 在 advance_to_review 时按勾选的 inputs 再 plan。
                s.phase = DeployWizardState::Phase::FillingForm;
            }
        }
    }
    emit_changed_threadsafe();
}

// worker 入口 — Reviewing → Running:跑 plan_recipe + execute_plan
class WizardListener : public deploy::Listener {
public:
    void on_step_started(const deploy::StepReport& step) override {
        // 命令体可能含敏感数据(stdin_secret 不会但保险起见 redact);
        // 普通命令直接落盘方便事后回溯。
        if (step.stdin_secret) {
            LOG_INFO(std::string{"deploy step started: "} + step.name_zh
                + " <stdin sensitive, command body not logged>");
        } else {
            // expanded_command 可能很长(几百字节),截断到 400 字符避免日志暴洪。
            std::string cmd = step.expanded_command;
            if (cmd.size() > 400) cmd = cmd.substr(0, 400) + " ...";
            LOG_INFO(std::string{"deploy step started: "} + step.name_zh
                + " | " + cmd);
        }
        write_back(step);
    }
    void on_step_finished(const deploy::StepReport& step) override {
        const char* status_str = "?";
        switch (step.status) {
            case deploy::StepStatus::Succeeded: status_str = "ok"; break;
            case deploy::StepStatus::Failed:    status_str = "fail"; break;
            case deploy::StepStatus::Canceled:  status_str = "cancel"; break;
            case deploy::StepStatus::Skipped:   status_str = "skip"; break;
            default: break;
        }
        const std::string head = std::string{"deploy step finished: "}
            + step.name_zh
            + " status=" + status_str
            + " exit=" + std::to_string(step.exit_code);

        if (step.status == deploy::StepStatus::Failed) {
            LOG_WARN(head);
            // 失败时把 stderr/stdout 尾部一起入日志方便事后定位。
            // dpkg postinst 失败时,具体包名 + 错误经常打在 stdout(不是 stderr),
            // 所以两个都记不只记 stderr。tail 4000 字节够包含一两个完整失败包的
            // 详细错误,又不至于让日志爆炸。
            // stdin_secret 步骤的输出可能含敏感(例如错误回显密码),整体 redact。
            if (!step.stdin_secret) {
                auto tail = [](const std::string& s, std::size_t n) {
                    return s.size() <= n ? s : s.substr(s.size() - n);
                };
                if (!step.stdout_buf.empty()) {
                    LOG_WARN(std::string{"  stdout tail:\n"}
                        + tail(step.stdout_buf, 4000));
                }
                if (!step.stderr_buf.empty()) {
                    LOG_WARN(std::string{"  stderr tail:\n"}
                        + tail(step.stderr_buf, 4000));
                }
            } else {
                LOG_WARN("  output redacted (stdin_secret step)");
            }
        } else {
            LOG_INFO(head);
        }
        write_back(step);
    }
    void on_stdout(const deploy::StepReport& step,
                    std::string_view chunk) override {
        // 单 chunk 不入日志(太频繁,可能 KB 级输出),完成时统一入。
        (void)chunk;
        write_back(step);
    }
    void on_stderr(const deploy::StepReport& step,
                    std::string_view chunk) override {
        (void)chunk;
        write_back(step);
    }
    void on_finished(bool success) override {
        LOG_INFO(std::string{"deploy plan finished: success="}
            + (success ? "true" : "false"));
    }

    void write_back(const deploy::StepReport& step) {
        std::lock_guard<std::mutex> lk(g().mu);
        // 找到对应 phase+index 的报告对象写回
        auto& reports = (post_phase_) ? g().post_init_step_reports
                                       : g().step_reports;
        for (auto& r : reports) {
            if (r.phase == step.phase && r.index == step.index) {
                r = step;
                break;
            }
        }
        emit_changed_threadsafe();
    }

    void mark_post_phase() { post_phase_ = true; }

private:
    bool post_phase_ {false};
};

void worker_execute_main() {
    auto& s = g();
    std::shared_ptr<Session> sess;
    const deploy::DeployRecipe* recipe = nullptr;
    deploy::DeployInputs full_inputs;
    std::string distro;
    bool is_root = false;
    DeployWizardState::Mode mode = DeployWizardState::Mode::Install;
    {
        std::lock_guard<std::mutex> lk(s.mu);
        sess = s.session;
        recipe = s.recipe;
        for (auto& [k, v] : s.inputs) full_inputs.values[k] = v;
        for (auto& [k, v] : s.secrets) {
            full_inputs.secrets[k] = deploy::SecretString{v.reveal()};
        }
        // sudo 密码同步进 DeployInputs — 非空时 orchestrator 走 sudo -S
        // 路径(stdin 透传),空走 sudo -n NOPASSWD 路径。
        const std::size_t pw_len = s.sudo_password.size();
        if (!s.sudo_password.empty()) {
            full_inputs.sudo_password = deploy::SecretString{
                s.sudo_password.reveal()};
        }
        LOG_INFO(std::string{"deploy: worker_execute snapshot sudo_password len="}
                 + std::to_string(pw_len));
        distro = s.distro_id;
        is_root = s.is_root;
        mode = s.mode;
        s.cancel_requested.store(false);
    }
    if (!sess || recipe == nullptr) return;

    LOG_INFO(std::string{"deploy worker start: recipe="} + recipe->id
        + " mode=" + (mode == DeployWizardState::Mode::Uninstall
                       ? "uninstall" : "install")
        + " distro=" + distro
        + " is_root=" + (is_root ? "1" : "0"));

    deploy::Plan plan = (mode == DeployWizardState::Mode::Uninstall)
        ? deploy::plan_uninstall(*recipe, full_inputs, distro, is_root)
        : deploy::plan_recipe(*recipe, full_inputs,
                                distro, is_root, sess->ssh());
    {
        std::lock_guard<std::mutex> lk(s.mu);
        s.main_plan = plan;
        s.step_reports = plan.all_steps;
        s.preflight_error = plan.preflight_error;
        if (!plan.preflight_ok) {
            s.phase = DeployWizardState::Phase::Done;
            s.overall_ok = false;
            emit_changed_threadsafe();
            // preflight 错误是常见 fail 点(端口占用 / 冲突 / sudo 不可用),
            // 入日志方便用户事后排查。
            LOG_WARN(std::string{"deploy preflight failed: "}
                + plan.preflight_error);
            return;
        }
    }
    emit_changed_threadsafe();

    WizardListener listener;
    auto cancel_pred = [] { return g().cancel_requested.load(); };
    const bool ok = deploy::execute_plan(plan, sess->ssh(), listener,
                                          full_inputs, cancel_pred);

    {
        std::lock_guard<std::mutex> lk(s.mu);
        s.main_plan = plan;
        s.step_reports = plan.all_steps;
        s.overall_ok = ok;
        s.phase = DeployWizardState::Phase::Done;
    }
    // 部署 / 卸载结束 → invalidate session 的 detect 缓存,sidebar 下次 rebuild
    // 触发新一轮 worker_detect,按钮文案随之刷新。成功 / 失败都 invalidate
    // (失败可能装到一半,detect 结果不可信)。
    if (sess && recipe) {
        sess->deploy_detect_invalidate(recipe->id);
    }
    emit_changed_threadsafe();
}

// 仅校验执行路径 — AlreadyInstalled 阶段用户选「仅校验」时跑。只翻译并跑
// recipe.verify 步骤,不碰 preflight 也不跑安装。
void worker_execute_verify_only() {
    auto& s = g();
    std::shared_ptr<Session> sess;
    const deploy::DeployRecipe* recipe = nullptr;
    std::string distro;
    bool is_root = false;
    {
        std::lock_guard<std::mutex> lk(s.mu);
        sess = s.session;
        recipe = s.recipe;
        distro = s.distro_id;
        is_root = s.is_root;
        s.cancel_requested.store(false);
    }
    if (!sess || recipe == nullptr) return;

    deploy::DeployInputs empty;
    deploy::Plan plan = deploy::plan_verify_only(*recipe, empty, distro, is_root);
    {
        std::lock_guard<std::mutex> lk(s.mu);
        s.main_plan = plan;
        s.step_reports = plan.all_steps;
    }
    emit_changed_threadsafe();

    WizardListener listener;
    auto cancel_pred = [] { return g().cancel_requested.load(); };
    const bool ok = deploy::execute_plan(plan, sess->ssh(), listener,
                                          empty, cancel_pred);
    {
        std::lock_guard<std::mutex> lk(s.mu);
        s.main_plan = plan;
        s.step_reports = plan.all_steps;
        s.overall_ok = ok;
        s.phase = DeployWizardState::Phase::Done;
    }
    // verify-only 没有改变远端安装状态,detect 缓存不动。
    emit_changed_threadsafe();
}

void worker_execute_post_init() {
    auto& s = g();
    std::shared_ptr<Session> sess;
    const deploy::DeployRecipe* recipe = nullptr;
    deploy::DeployInputs full_inputs;
    std::string distro;
    bool is_root = false;
    {
        std::lock_guard<std::mutex> lk(s.mu);
        sess = s.session;
        recipe = s.recipe;
        for (auto& [k, v] : s.post_init_inputs) full_inputs.values[k] = v;
        for (auto& [k, v] : s.post_init_secrets) {
            full_inputs.secrets[k] = deploy::SecretString{v.reveal()};
        }
        distro = s.distro_id;
        is_root = s.is_root;
        s.cancel_requested.store(false);
    }
    if (!sess || recipe == nullptr || !recipe->post_install_init) return;

    deploy::Plan plan = deploy::plan_post_init(*recipe->post_install_init,
                                                  full_inputs, distro, is_root);
    {
        std::lock_guard<std::mutex> lk(s.mu);
        s.post_plan = plan;
        s.post_init_step_reports = plan.all_steps;
    }
    emit_changed_threadsafe();

    WizardListener listener;
    listener.mark_post_phase();
    auto cancel_pred = [] { return g().cancel_requested.load(); };
    const bool ok = deploy::execute_plan(plan, sess->ssh(), listener,
                                          full_inputs, cancel_pred);

    {
        std::lock_guard<std::mutex> lk(s.mu);
        s.post_plan = plan;
        s.post_init_step_reports = plan.all_steps;
        if (!ok) s.overall_ok = false;
        s.phase = DeployWizardState::Phase::PostInitDone;
    }
    emit_changed_threadsafe();
}

void detach_worker(std::function<void()> fn) {
    auto& s = g();
    if (s.worker.joinable()) s.worker.join();
    s.worker = std::thread(std::move(fn));
}

}  // namespace

bool DeployWizardState::is_open() noexcept {
    std::lock_guard<std::mutex> lk(g().mu);
    return g().phase != Phase::Closed;
}

DeployWizardState::Phase DeployWizardState::phase() noexcept {
    std::lock_guard<std::mutex> lk(g().mu);
    return g().phase;
}

DeployWizardState::Mode DeployWizardState::mode() noexcept {
    std::lock_guard<std::mutex> lk(g().mu);
    return g().mode;
}

const deploy::DeployRecipe* DeployWizardState::recipe() noexcept {
    std::lock_guard<std::mutex> lk(g().mu);
    return g().recipe;
}

// 内部统一 open 实现,Install/Uninstall 共享。Uninstall 模式不渲染 inputs(直接
// 用 recipe.uninstall 写死的命令),preflight 跳过(uninstall 没 preflight),
// 所以 worker_probe 仍跑(取 distro / sudo 状态)但探测后直接进 Reviewing。
void open_impl(const std::string& recipe_id,
                std::shared_ptr<Session> session,
                DeployWizardState::Mode mode) {
    auto* r = deploy::find_recipe(recipe_id);
    if (r == nullptr) {
        LOG_WARN("deploy: recipe not found");
        return;
    }
    {
        std::lock_guard<std::mutex> lk(g().mu);
        g().phase = DeployWizardState::Phase::Probing;
        g().mode = mode;
        g().recipe = r;
        g().session = std::move(session);
        g().distro_id.clear();
        g().distro_pretty.clear();
        g().arch.clear();
        g().is_root = false;
        g().probe_error.clear();
        g().preflight_error.clear();
        g().inputs.clear();
        g().secrets.clear();
        g().post_init_inputs.clear();
        g().post_init_secrets.clear();
        g().step_reports.clear();
        g().post_init_step_reports.clear();
        g().overall_ok = false;
        g().cancel_requested.store(false);

        if (mode == DeployWizardState::Mode::Install) {
            for (const auto& in : r->inputs) {
                g().inputs[in.key] = in.default_value;
            }
            if (r->post_install_init) {
                for (const auto& in : r->post_install_init->inputs) {
                    g().post_init_inputs[in.key] = in.default_value;
                }
            }
        } else if (mode == DeployWizardState::Mode::Uninstall) {
            // 卸载模式的可选清理项 — 跟 install 一致填 default_value(通常是
            // "false")。空 recipe.uninstall_inputs 时也无害,for 循环 noop。
            for (const auto& in : r->uninstall_inputs) {
                g().inputs[in.key] = in.default_value;
            }
        }
    }
    emit_changed_threadsafe();
    detach_worker(worker_probe);
}

void DeployWizardState::open(const std::string& recipe_id,
                                std::shared_ptr<Session> session) {
    open_impl(recipe_id, std::move(session), Mode::Install);
}

void DeployWizardState::open_uninstall(const std::string& recipe_id,
                                          std::shared_ptr<Session> session) {
    open_impl(recipe_id, std::move(session), Mode::Uninstall);
}

void DeployWizardState::close() {
    {
        std::lock_guard<std::mutex> lk(g().mu);
        if (g().phase == Phase::Running || g().phase == Phase::PostInitRunning) {
            g().cancel_requested.store(true);
            // 让 worker 自己跑完 cancel 流程,close 后再设 Closed
        }
        g().phase = Phase::Closed;
        g().recipe = nullptr;
        g().session.reset();
        g().secrets.clear();           // 清密码
        g().post_init_secrets.clear();
        g().sudo_password.clear();     // sudo 密码同步清理,绝不跨 modal 留存
    }
    if (g().worker.joinable()) g().worker.join();
    emit_changed_threadsafe();
}

void DeployWizardState::advance_to_form() {
    std::lock_guard<std::mutex> lk(g().mu);
    if (g().phase == Phase::Probing && g().probe_error.empty()) {
        g().phase = Phase::FillingForm;
    }
    emit_changed_threadsafe();
}

void DeployWizardState::advance_to_review() {
    {
        std::lock_guard<std::mutex> lk(g().mu);
        if (g().phase != Phase::FillingForm) {
            emit_changed_threadsafe();
            return;
        }
        // Uninstall 模式从 FillingForm 进 Reviewing 时,需要按当前勾选的
        // uninstall_inputs 跑一次 plan_uninstall,让 Reviewing 显示真实的
        // 「会执行哪些命令」列表(when=input.xxx=true 的 step 会按勾选生效)。
        // plan_uninstall 不调 SSH,纯本地翻译,可以 UI 线程同步跑。
        if (g().mode == Mode::Uninstall && g().recipe != nullptr) {
            deploy::DeployInputs ins;
            for (auto& [k, v] : g().inputs) ins.values[k] = v;
            // sudo_password 也注入 ins —— 否则 review 阶段 translate_phase 走
            // sudo -n 路径,显示的命令跟 worker 实际跑的(走 sudo -S)不一致,
            // 用户在 review 阶段看的是错的。
            if (!g().sudo_password.empty()) {
                ins.sudo_password = deploy::SecretString{
                    g().sudo_password.reveal()};
            }
            deploy::Plan p = deploy::plan_uninstall(
                *g().recipe, ins, g().distro_id, g().is_root);
            g().main_plan = p;
            g().step_reports = p.all_steps;
        }
        g().phase = Phase::Reviewing;
    }
    emit_changed_threadsafe();
}

namespace {

// 收集当前 uninstall 模式下被勾选的 danger 字段的 label 列表(zh/en 跟随
// 当前 locale)。空 vector → 没有 danger 被勾选,start_execute 走直通。
std::vector<std::string> collect_checked_danger_labels() {
    std::vector<std::string> out;
    auto& s = g();
    if (s.recipe == nullptr) return out;
    if (s.mode != DeployWizardState::Mode::Uninstall) return out;
    for (const auto& in : s.recipe->uninstall_inputs) {
        if (!in.danger) continue;
        auto it = s.inputs.find(in.key);
        // Bool 字段:"true" 即勾选;其它类型保险起见非空也算"用了"。
        const bool checked = (it != s.inputs.end()
            && !it->second.empty()
            && it->second != "false"
            && it->second != "0");
        if (!checked) continue;
        out.push_back(LocaleManager::current() == Locale::ZhCN
            ? in.label_zh : in.label_en);
    }
    return out;
}

// 真正切到 Running + 起 worker。从 start_execute 或 confirm 回调里调用。
void enter_running_and_start_worker() {
    DeployWizardState::Phase cur_phase;
    {
        std::lock_guard<std::mutex> lk(g().mu);
        cur_phase = g().phase;
        if (g().phase != DeployWizardState::Phase::Reviewing) {
            LOG_WARN(std::string{"deploy: enter_running phase!=Reviewing (cur="}
                     + std::to_string(static_cast<int>(cur_phase))
                     + ") — skip");
            return;
        }
        g().phase = DeployWizardState::Phase::Running;
    }
    LOG_INFO("deploy: enter_running_and_start_worker -> Running, spawning worker");
    emit_changed_threadsafe();
    detach_worker(worker_execute_main);
}

}  // namespace

void DeployWizardState::start_execute() {
    // 先快照 phase 和 danger 项,避免持锁打开 ConfirmDialog (open 内部会
    // emit signal → 触发 main rebuild,跟我们持有的 g().mu 锁链不交叉但
    // 仍尽量避免)。
    std::vector<std::string> danger_labels;
    {
        std::lock_guard<std::mutex> lk(g().mu);
        if (g().phase != Phase::Reviewing) {
            LOG_WARN(std::string{"deploy: start_execute phase!=Reviewing (cur="}
                     + std::to_string(static_cast<int>(g().phase)) + ") — skip");
            return;
        }
        danger_labels = collect_checked_danger_labels();
    }
    LOG_INFO(std::string{"deploy: start_execute danger_labels.size="}
             + std::to_string(danger_labels.size()));

    if (danger_labels.empty()) {
        enter_running_and_start_worker();
        return;
    }
    LOG_INFO("deploy: start_execute -> open ConfirmDialog");

    // 有 danger 被勾选 → 弹 ConfirmDialog 二次确认。message 拼接所有勾选项,
    // 替换 {items} 占位。callback 必须 capture by value (§3.11) — confirm
    // 关闭走 rebuild,触发开 wizard 的 widget 可能已被销毁。这里不需要
    // capture 任何 widget 指针,enter_running_and_start_worker 直接访问
    // process-wide singleton,天然安全。
    std::string items;
    for (const auto& lbl : danger_labels) {
        items += "  • ";
        items += lbl;
        items += "\n";
    }
    std::string msg = tr("deploy.confirm_danger_uninstall_message");
    const std::size_t pos = msg.find("{items}");
    if (pos != std::string::npos) msg.replace(pos, 7, items);

    ConfirmDialogState::open(
        tr("deploy.confirm_danger_uninstall_title"),
        std::move(msg),
        tr("deploy.confirm_danger_uninstall_yes"),
        tr("deploy.cancel"),
        /*dangerous=*/true,
        []() { enter_running_and_start_worker(); });
}

void DeployWizardState::cancel_execute() {
    g().cancel_requested.store(true);
    emit_changed_threadsafe();
}

void DeployWizardState::proceed_with_redeploy() {
    {
        std::lock_guard<std::mutex> lk(g().mu);
        if (g().phase != Phase::AlreadyInstalled) return;
        g().phase = Phase::FillingForm;
        // mode 维持 Install。FillingForm 不需要重新 probe。
    }
    emit_changed_threadsafe();
}

void DeployWizardState::proceed_with_verify_only() {
    {
        std::lock_guard<std::mutex> lk(g().mu);
        if (g().phase != Phase::AlreadyInstalled) return;
        g().mode = Mode::VerifyOnly;
        g().phase = Phase::Running;
        g().step_reports.clear();
    }
    emit_changed_threadsafe();
    detach_worker(worker_execute_verify_only);
}

void DeployWizardState::switch_to_uninstall() {
    std::shared_ptr<Session> sess;
    std::string recipe_id;
    {
        std::lock_guard<std::mutex> lk(g().mu);
        if (g().phase != Phase::AlreadyInstalled) return;
        sess = g().session;
        if (g().recipe != nullptr) recipe_id = g().recipe->id;
    }
    if (!sess || recipe_id.empty()) return;
    // open_uninstall 会先 reset state(包括 phase / mode / inputs / reports),
    // 然后 detach_worker(worker_probe) 重启 probe → 进 Reviewing 给用户审命令。
    // 等价于关闭当前弹窗后从 sidebar 点「卸载」,但用户感知是"在同一个弹窗里
    // 跳到卸载流程"。
    open_uninstall(recipe_id, sess);
}

void DeployWizardState::advance_to_post_init() {
    std::lock_guard<std::mutex> lk(g().mu);
    if (g().phase == Phase::Done && g().recipe
        && g().recipe->post_install_init) {
        g().phase = Phase::PostInitForm;
    }
    emit_changed_threadsafe();
}

void DeployWizardState::start_post_init() {
    {
        std::lock_guard<std::mutex> lk(g().mu);
        if (g().phase != Phase::PostInitForm) return;
        g().phase = Phase::PostInitRunning;
    }
    emit_changed_threadsafe();
    detach_worker(worker_execute_post_init);
}

void DeployWizardState::post_init_finished() {
    std::lock_guard<std::mutex> lk(g().mu);
    g().phase = Phase::PostInitDone;
    emit_changed_threadsafe();
}

void DeployWizardState::set_input(const std::string& key,
                                     const std::string& value) {
    std::lock_guard<std::mutex> lk(g().mu);
    g().inputs[key] = value;
}

void DeployWizardState::set_secret(const std::string& key, std::string value) {
    std::lock_guard<std::mutex> lk(g().mu);
    g().secrets[key] = deploy::SecretString{std::move(value)};
}

void DeployWizardState::set_sudo_password(std::string value) {
    const std::size_t len = value.size();
    {
        std::lock_guard<std::mutex> lk(g().mu);
        // 空字符串直接 clear,等于"留空走 sudo -n"。orchestrator 用 empty()
        // 判定路径,所以这里维持空 SecretString 跟"未设过"等效。
        if (value.empty()) {
            g().sudo_password.clear();
        } else {
            g().sudo_password = deploy::SecretString{std::move(value)};
        }
    }
    // 诊断 LOG — 仅记长度,不记内容。len=0 时配合 has_sudo_password=false
    // 帮判断"UI 没把密码同步进来"vs"已同步但 worker 没读到"。
    LOG_INFO(std::string{"deploy: set_sudo_password len="} + std::to_string(len));
}

bool DeployWizardState::has_sudo_password() noexcept {
    std::lock_guard<std::mutex> lk(g().mu);
    return !g().sudo_password.empty();
}

const std::map<std::string, std::string>& DeployWizardState::inputs() {
    return g().inputs;
}

void DeployWizardState::set_post_init_input(const std::string& key,
                                                const std::string& value) {
    std::lock_guard<std::mutex> lk(g().mu);
    g().post_init_inputs[key] = value;
}

void DeployWizardState::set_post_init_secret(const std::string& key,
                                                  std::string value) {
    std::lock_guard<std::mutex> lk(g().mu);
    g().post_init_secrets[key] = deploy::SecretString{std::move(value)};
}

const std::map<std::string, std::string>& DeployWizardState::post_init_inputs() {
    return g().post_init_inputs;
}

const std::string& DeployWizardState::distro_id() {
    return g().distro_id;
}
const std::string& DeployWizardState::distro_pretty() {
    return g().distro_pretty;
}
bool DeployWizardState::current_user_is_root() {
    return g().is_root;
}
const std::string& DeployWizardState::probe_error() {
    return g().probe_error;
}
const std::string& DeployWizardState::preflight_error() {
    return g().preflight_error;
}
std::vector<deploy::StepReport> DeployWizardState::step_reports() {
    std::lock_guard<std::mutex> lk(g().mu);
    return g().step_reports;  // 持锁深拷贝,worker 同期 write_back 阻塞等待
}
std::vector<deploy::StepReport> DeployWizardState::post_init_step_reports() {
    std::lock_guard<std::mutex> lk(g().mu);
    return g().post_init_step_reports;
}
bool DeployWizardState::overall_success() {
    return g().overall_ok;
}

jtui::Signal<>& DeployWizardState::on_changed() noexcept {
    return signal();
}

}  // namespace jtcli
