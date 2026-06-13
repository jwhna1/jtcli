// recipe: openclaw — AI 助手网关。依赖 Node.js 24,部署里 inline 装。
// 互斥:hermes-agent 已装时给提示走 migrate,我们让 UI 检测,recipe 这里
// 做兜底 preflight。
#include "app/deploy/recipe.hpp"

namespace jtcli::deploy {

namespace internal {
void register_recipe(DeployRecipe r);
}

void register_openclaw() {
    DeployRecipe r;
    r.id = "openclaw";
    r.name_zh = "openclaw";
    r.name_en = "openclaw";
    r.description_zh = "自托管 AI 助手网关 — 接 Telegram/Slack 等多通道";
    r.description_en = "Self-hosted AI assistant gateway — multi-channel";
    r.category = "ai-agent";
    r.version_label = "openclaw latest";
    r.requires_sudo = true;
    r.supported_distros = {"ubuntu", "debian", "rhel", "centos", "rocky",
                             "almalinux", "fedora"};
    r.conflicts_with = {"hermes-agent"};

    DeployInput sysd;
    sysd.key = "use_systemd";
    sysd.label_zh = "注册 systemd 服务";
    sysd.label_en = "Register systemd service";
    sysd.type = DeployInputType::Bool;
    sysd.default_value = "true";
    sysd.help_zh = "勾选后写 /etc/systemd/system/openclaw.service 并 enable";
    sysd.help_en = "Write /etc/systemd/system/openclaw.service and enable";
    r.inputs.push_back(sysd);

    DeployInput proxy;
    proxy.key = "http_proxy";
    proxy.label_zh = "HTTP 代理 (可选)";
    proxy.label_en = "HTTP proxy (optional)";
    proxy.type = DeployInputType::Text;
    proxy.placeholder_zh = "http://10.0.0.1:7890";
    proxy.placeholder_en = "http://10.0.0.1:7890";
    proxy.optional = true;
    r.inputs.push_back(proxy);

    // ---- preflight ----
    DeployStep p_sudo;
    p_sudo.name_zh = "检查 sudo";
    p_sudo.name_en = "Check sudo";
    // command 体只写 true,sudo 包装交给 orchestrator —— 空 sudo_password
    // 走 `sudo -n true`(探测 NOPASSWD),非空走 `sudo -S -p '' true`
    // (用 stdin 透传的密码 verify)。recipe 不再硬编码 sudo,统一走 wrapper。
    p_sudo.command = "true";
    p_sudo.needs_sudo = true;
    r.preflight.push_back(p_sudo);

    DeployStep p_conflict;
    p_conflict.name_zh = "检查 hermes-agent 未安装";
    p_conflict.name_en = "Check hermes-agent absent";
    p_conflict.command =
        "(! command -v hermes >/dev/null 2>&1)";
    r.preflight.push_back(p_conflict);

    DeployStep p_port;
    p_port.name_zh = "检查 18789 端口未占用";
    p_port.name_en = "Check 18789 free";
    p_port.command =
        "(! ss -tlnp 2>/dev/null | grep -q ':18789 ') && "
        "(! netstat -tlnp 2>/dev/null | grep -q ':18789 ')";
    r.preflight.push_back(p_port);

    // ---- steps ----
    // 拆分原则:NodeSource 源添加 / nodejs 安装 / 系统依赖安装 各一 step,失败
    // 定位更精确(stdout/stderr 范围小),且每个 step 都能独立跑 dpkg/apt 自愈
    // 前缀。
    DeployStep s_node_repo;
    s_node_repo.name_zh = "添加 NodeSource 24.x 源";
    s_node_repo.name_en = "Add NodeSource 24.x repo";
    s_node_repo.needs_sudo = true;
    s_node_repo.command_per_distro["apt"] =
        "curl -fsSL https://deb.nodesource.com/setup_24.x | bash -";
    s_node_repo.command_per_distro["dnf"] =
        "curl -fsSL https://rpm.nodesource.com/setup_24.x | bash -";
    s_node_repo.command_per_distro["yum"] =
        "curl -fsSL https://rpm.nodesource.com/setup_24.x | bash -";
    // detect:apt 看 nodesource.list 是否已存在;dnf/yum 看 .repo 文件。
    // 命中 → 跳过 setup_24.x(脚本会跑 apt-get update,有损坏源会炸)。
    s_node_repo.detect_per_distro["apt"] =
        "ls /etc/apt/sources.list.d/nodesource.list >/dev/null 2>&1 || "
        "grep -lq nodesource /etc/apt/sources.list.d/*.list 2>/dev/null";
    s_node_repo.detect_per_distro["dnf"] =
        "ls /etc/yum.repos.d/nodesource-*.repo >/dev/null 2>&1";
    s_node_repo.detect_per_distro["yum"] =
        "ls /etc/yum.repos.d/nodesource-*.repo >/dev/null 2>&1";
    s_node_repo.timeout_sec = 300;
    r.steps.push_back(s_node_repo);

    DeployStep s_node_install;
    s_node_install.name_zh = "安装 Node.js 24";
    s_node_install.name_en = "Install Node.js 24";
    s_node_install.needs_sudo = true;
    s_node_install.command_per_distro["apt"] =
        "DEBIAN_FRONTEND=noninteractive apt-get install -y nodejs";
    s_node_install.command_per_distro["dnf"] = "dnf install -y nodejs";
    s_node_install.command_per_distro["yum"] = "yum install -y nodejs";
    // detect:node 命令存在并且是 v24 系列。openclaw 严格要求 v24,所以
    // v18/v20 不算"已装"。第二次部署如果 node 装好了,这步不再调 apt(避开
    // PPA 文件损坏导致 apt-get 启动失败)。
    s_node_install.detect =
        "command -v node >/dev/null 2>&1 && "
        "node -v 2>/dev/null | grep -qE '^v24\\.'";
    s_node_install.timeout_sec = 900;
    r.steps.push_back(s_node_install);

    DeployStep s_sys_deps;
    s_sys_deps.name_zh = "安装系统依赖(git/python3/ffmpeg 等)";
    s_sys_deps.name_en = "Install system deps (git/python3/ffmpeg/...)";
    s_sys_deps.needs_sudo = true;
    s_sys_deps.command_per_distro["apt"] =
        "DEBIAN_FRONTEND=noninteractive apt-get install -y "
        "git build-essential python3 ffmpeg ca-certificates";
    s_sys_deps.command_per_distro["dnf"] =
        "dnf install -y git make gcc-c++ python3 ffmpeg ca-certificates";
    s_sys_deps.command_per_distro["yum"] =
        "yum install -y git make gcc-c++ python3 ffmpeg ca-certificates";
    // detect:三件套都在 PATH 里。build-essential / make / gcc-c++ 不查
    // (即便缺也是 openclaw npm install 时具体报哪个缺什么,留给 npm 报错)。
    s_sys_deps.detect =
        "command -v git >/dev/null 2>&1 && "
        "command -v python3 >/dev/null 2>&1 && "
        "command -v ffmpeg >/dev/null 2>&1";
    s_sys_deps.timeout_sec = 900;
    r.steps.push_back(s_sys_deps);

    DeployStep s_npm;
    s_npm.name_zh = "全局安装 openclaw";
    s_npm.name_en = "npm install -g openclaw";
    s_npm.needs_sudo = true;
    s_npm.command = "npm install -g openclaw@latest";
    // detect:openclaw 命令在 PATH 里就当装了(不查版本,@latest 也允许已装
    // 任何版本视为完成,后续可单独"更新"动作来覆盖)。
    s_npm.detect = "command -v openclaw >/dev/null 2>&1";
    s_npm.timeout_sec = 1800;
    r.steps.push_back(s_npm);

    // systemd unit (system-level,而非 user-level — Linux server 部署最实用)
    DeployStep s_unit;
    s_unit.name_zh = "写 systemd unit + enable + start";
    s_unit.name_en = "Write systemd unit + enable + start";
    s_unit.needs_sudo = true;
    s_unit.when = "input.use_systemd=true";
    s_unit.command =
        "id -u openclaw >/dev/null 2>&1 || useradd -r -m -d /var/lib/openclaw -s /bin/bash openclaw; "
        "tee /etc/systemd/system/openclaw.service >/dev/null <<'EOF'\n"
        "[Unit]\n"
        "Description=OpenClaw Gateway\n"
        "After=network-online.target\n"
        "Wants=network-online.target\n"
        "[Service]\n"
        "Type=simple\n"
        "User=openclaw\n"
        "ExecStart=/usr/bin/env openclaw gateway --port 18789\n"
        "Restart=on-failure\n"
        "[Install]\n"
        "WantedBy=multi-user.target\n"
        "EOF\n"
        "systemctl daemon-reload && "
        "systemctl enable --now openclaw.service";
    // detect:unit 已被 enable(此时也意味着 service 文件已存在 + daemon-reload
    // 过)。已 enable 但未 active 也视为"完成",启动失败属于运维问题不该重写
    // unit 文件 — 留给 verify 步骤报。
    s_unit.detect = "systemctl is-enabled openclaw.service >/dev/null 2>&1";
    r.steps.push_back(s_unit);

    // ---- verify ----
    DeployStep v_bin;
    v_bin.name_zh = "openclaw 命令可用";
    v_bin.name_en = "openclaw available";
    v_bin.command = "command -v openclaw";
    r.verify.push_back(v_bin);

    DeployStep v_svc;
    v_svc.name_zh = "服务 active(若 systemd 选了)";
    v_svc.name_en = "Service active (if systemd was selected)";
    v_svc.command = "systemctl is-active --quiet openclaw.service";
    v_svc.when = "input.use_systemd=true";
    r.verify.push_back(v_svc);

    // ---- detect ----
    DeployStep d;
    d.name_zh = "检测 openclaw";
    d.name_en = "Detect openclaw";
    d.command = "command -v openclaw >/dev/null 2>&1";
    d.timeout_sec = 10;
    r.detect.push_back(d);

    // ---- uninstall (保留 ~/.openclaw 工作区) ----
    DeployStep u_svc;
    u_svc.name_zh = "停止并禁用 openclaw 服务";
    u_svc.name_en = "Stop and disable openclaw service";
    u_svc.needs_sudo = true;
    u_svc.command =
        "systemctl disable --now openclaw.service 2>/dev/null || true; "
        "rm -f /etc/systemd/system/openclaw.service 2>/dev/null || true; "
        "systemctl daemon-reload 2>/dev/null || true";
    u_svc.timeout_sec = 60;
    r.uninstall.push_back(u_svc);

    DeployStep u_npm;
    u_npm.name_zh = "卸载 openclaw npm 包";
    u_npm.name_en = "Uninstall openclaw npm package";
    u_npm.needs_sudo = true;
    u_npm.command = "npm uninstall -g openclaw || true";
    u_npm.timeout_sec = 600;
    r.uninstall.push_back(u_npm);

    // 卸载可选项 — 删除 openclaw 系统用户 + 工作目录。useradd -r -m 创建的
    // /var/lib/openclaw 是 systemd User=openclaw 的家目录,装完跑 service 后
    // 会写 ~/.openclaw 在那里。补充清当前 SSH 用户家目录下的 ~/.openclaw,
    // 兼容用户手动 root 跑过 openclaw 的场景。
    DeployInput cleanup_ws;
    cleanup_ws.key = "cleanup_workspace";
    cleanup_ws.label_zh = "删除 openclaw 工作目录 (含聊天历史)";
    cleanup_ws.label_en = "Remove openclaw workspace (chat history)";
    cleanup_ws.type = DeployInputType::Bool;
    cleanup_ws.default_value = "false";
    cleanup_ws.help_zh = "删除 /var/lib/openclaw 系统用户家目录和当前用户 ~/.openclaw";
    cleanup_ws.help_en = "Removes /var/lib/openclaw and current user's ~/.openclaw";
    r.uninstall_inputs.push_back(cleanup_ws);

    DeployStep u_ws;
    u_ws.name_zh = "删除 openclaw 工作目录";
    u_ws.name_en = "Remove openclaw workspace";
    u_ws.needs_sudo = true;
    u_ws.when = "input.cleanup_workspace=true";
    // userdel -r 删用户 + 家目录(/var/lib/openclaw)。$HOME 字面写,sh -c
    // 包装层会自然展开 — sudo 切 root 后 $HOME=/root,所以删的是 /root/.openclaw。
    u_ws.command =
        "userdel -r openclaw 2>/dev/null || true; "
        "rm -rf /var/lib/openclaw $HOME/.openclaw 2>/dev/null || true";
    u_ws.timeout_sec = 60;
    r.uninstall.push_back(u_ws);

    r.uninstall_warn_zh = "停止 systemd + 删 npm 包。默认保留 ~/.openclaw 工作目录(含历史对话),可在下一步勾选一并删除";
    r.uninstall_warn_en = "Stops systemd + removes npm package. Workspace ~/.openclaw kept by default; tick the option on next step to also remove it";

    internal::register_recipe(std::move(r));
}

}  // namespace jtcli::deploy
