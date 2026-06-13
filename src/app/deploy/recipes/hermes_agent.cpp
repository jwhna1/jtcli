// recipe: hermes-agent — Nous Research 出品的自学习 AI Agent。
// 依赖 Python 3.11 + uv;互斥 openclaw。
#include "app/deploy/recipe.hpp"

namespace jtcli::deploy {

namespace internal {
void register_recipe(DeployRecipe r);
}

void register_hermes_agent() {
    DeployRecipe r;
    r.id = "hermes-agent";
    r.name_zh = "hermes-agent";
    r.name_en = "hermes-agent";
    r.description_zh = "Nous Research 出品的自学习 AI Agent (openclaw 继任版本)";
    r.description_en = "Nous Research's self-learning AI agent (openclaw successor)";
    r.category = "ai-agent";
    r.version_label = "hermes-agent main";
    r.requires_sudo = true;
    r.supported_distros = {"ubuntu", "debian", "rhel", "centos", "rocky",
                             "almalinux", "fedora"};
    r.conflicts_with = {"openclaw"};

    DeployInput install_dir;
    install_dir.key = "install_dir";
    install_dir.label_zh = "安装目录";
    install_dir.label_en = "Install directory";
    install_dir.type = DeployInputType::Text;
    install_dir.default_value = "/opt/hermes-agent";
    r.inputs.push_back(install_dir);

    DeployInput sysd;
    sysd.key = "use_systemd";
    sysd.label_zh = "注册 systemd 服务";
    sysd.label_en = "Register systemd service";
    sysd.type = DeployInputType::Bool;
    sysd.default_value = "false";
    sysd.help_zh = "勾选后写 /etc/systemd/system/hermes-agent.service。"
                  "首次跑必须先 hermes setup 配 provider key,服务化前请确认这一步";
    sysd.help_en = "Run hermes setup first to configure provider keys before enabling";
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
    p_conflict.name_zh = "检查 openclaw 未安装";
    p_conflict.name_en = "Check openclaw absent";
    p_conflict.command =
        "(! command -v openclaw >/dev/null 2>&1)";
    r.preflight.push_back(p_conflict);

    // ---- steps ----
    DeployStep s_apt_deps;
    s_apt_deps.name_zh = "安装系统依赖 + Python 3.11(Debian/Ubuntu)";
    s_apt_deps.name_en = "Install system deps + Python 3.11 (Debian/Ubuntu)";
    s_apt_deps.needs_sudo = true;
    s_apt_deps.command_per_distro["apt"] =
        "DEBIAN_FRONTEND=noninteractive apt-get update -qq && "
        "DEBIAN_FRONTEND=noninteractive apt-get install -y "
        "software-properties-common && "
        "add-apt-repository -y ppa:deadsnakes/ppa || true && "
        "DEBIAN_FRONTEND=noninteractive apt-get update -qq && "
        "DEBIAN_FRONTEND=noninteractive apt-get install -y "
        "git curl python3.11 python3.11-venv python3.11-dev "
        "build-essential ca-certificates";
    // detect:python3.11 + git + curl 都在 PATH。deadsnakes 源是否已添加
    // 不查 — 已装 python3.11 等于源(或其它来源)已就绪。
    s_apt_deps.detect_per_distro["apt"] =
        "command -v python3.11 >/dev/null 2>&1 && "
        "command -v git >/dev/null 2>&1 && "
        "command -v curl >/dev/null 2>&1";
    s_apt_deps.timeout_sec = 900;
    r.steps.push_back(s_apt_deps);

    DeployStep s_dnf_deps;
    s_dnf_deps.name_zh = "安装系统依赖 + Python 3.11(RHEL 系)";
    s_dnf_deps.name_en = "Install system deps + Python 3.11 (RHEL family)";
    s_dnf_deps.needs_sudo = true;
    s_dnf_deps.command_per_distro["dnf"] =
        "dnf install -y git curl python3.11 python3.11-pip "
        "make gcc gcc-c++ ca-certificates";
    s_dnf_deps.command_per_distro["yum"] =
        "yum install -y git curl python3.11 python3.11-pip make gcc gcc-c++ ca-certificates";
    // detect 跟 apt 同款 — 三件套在 PATH 即视作就绪。
    s_dnf_deps.detect_per_distro["dnf"] =
        "command -v python3.11 >/dev/null 2>&1 && "
        "command -v git >/dev/null 2>&1 && "
        "command -v curl >/dev/null 2>&1";
    s_dnf_deps.detect_per_distro["yum"] =
        "command -v python3.11 >/dev/null 2>&1 && "
        "command -v git >/dev/null 2>&1 && "
        "command -v curl >/dev/null 2>&1";
    s_dnf_deps.timeout_sec = 900;
    r.steps.push_back(s_dnf_deps);

    DeployStep s_clone;
    s_clone.name_zh = "git clone hermes-agent";
    s_clone.name_en = "git clone hermes-agent";
    s_clone.needs_sudo = true;
    s_clone.command =
        "if [ -d ${install_dir}/.git ]; then "
        "  cd ${install_dir} && git pull --ff-only; "
        "else "
        "  rm -rf ${install_dir} && "
        "  git clone https://github.com/NousResearch/hermes-agent.git ${install_dir}; "
        "fi";
    // 不加 detect:命令本体是 idempotent(已有就 git pull,没有就 clone),
    // 跳过反而损失"自动拉取最新代码"的语义。每次部署都让用户拿到主线最新。
    s_clone.timeout_sec = 600;
    r.steps.push_back(s_clone);

    DeployStep s_uv;
    s_uv.name_zh = "安装 uv (astral.sh) + 创建 venv";
    s_uv.name_en = "Install uv + create venv";
    s_uv.needs_sudo = true;
    // 以 root 身份装 uv 到 /usr/local/bin,然后用它建仓内 venv
    s_uv.command =
        "curl -LsSf https://astral.sh/uv/install.sh | "
        "env UV_INSTALL_DIR=/usr/local/bin sh && "
        "cd ${install_dir} && "
        "uv venv venv --python 3.11 && "
        ". venv/bin/activate && "
        "uv pip install -e \".[all]\"";
    // 不加 detect:venv 路径依赖 ${install_dir}(用户可改),detect 不展开
    // input vars 没法精确判定。每次部署重新创建 venv + uv pip install -e
    // 也只是把代码改动重新装一遍,代价可接受。
    s_uv.timeout_sec = 1800;
    r.steps.push_back(s_uv);

    DeployStep s_unit;
    s_unit.name_zh = "写 systemd unit";
    s_unit.name_en = "Write systemd unit";
    s_unit.needs_sudo = true;
    s_unit.when = "input.use_systemd=true";
    s_unit.command =
        "tee /etc/systemd/system/hermes-agent.service >/dev/null <<'EOF'\n"
        "[Unit]\n"
        "Description=Hermes Agent Gateway\n"
        "After=network-online.target\n"
        "Wants=network-online.target\n"
        "[Service]\n"
        "Type=simple\n"
        "WorkingDirectory=${install_dir|raw}\n"
        "ExecStart=${install_dir|raw}/venv/bin/hermes gateway start\n"
        "Restart=on-failure\n"
        "[Install]\n"
        "WantedBy=multi-user.target\n"
        "EOF\n"
        "systemctl daemon-reload";
    // detect:unit 文件存在(daemon-reload 是 noop 重复跑也无害,但 systemd
    // 写 unit 这步本身是幂等的,detect 命中可省一次 tee/EOF)。
    s_unit.detect = "test -f /etc/systemd/system/hermes-agent.service";
    r.steps.push_back(s_unit);

    // ---- verify ----
    DeployStep v_bin;
    v_bin.name_zh = "hermes 二进制可执行";
    v_bin.name_en = "hermes binary runs";
    v_bin.command = "${install_dir}/venv/bin/hermes --version || ${install_dir}/venv/bin/hermes -h | head -1";
    r.verify.push_back(v_bin);

    // ---- detect ----
    // 探测多个候选位置(默认安装目录 / ~/.local/bin)。先探 hermes 命令存在 PATH,
    // 兜底再探 /opt/hermes-agent。这样用户改了安装目录或者用 install.sh 一键脚本
    // 装到 ~/.local/bin 都能识别。
    DeployStep d;
    d.name_zh = "检测 hermes-agent";
    d.name_en = "Detect hermes-agent";
    d.command =
        "command -v hermes >/dev/null 2>&1 || "
        "test -x /opt/hermes-agent/venv/bin/hermes || "
        "test -x \"$HOME/.local/bin/hermes\"";
    d.timeout_sec = 10;
    r.detect.push_back(d);

    // ---- uninstall (保留 ~/.hermes 数据,删 /opt/hermes-agent 仓库) ----
    DeployStep u_svc;
    u_svc.name_zh = "停止并禁用 hermes-agent 服务";
    u_svc.name_en = "Stop and disable hermes-agent service";
    u_svc.needs_sudo = true;
    u_svc.command =
        "systemctl disable --now hermes-agent.service 2>/dev/null || true; "
        "rm -f /etc/systemd/system/hermes-agent.service 2>/dev/null || true; "
        "systemctl daemon-reload 2>/dev/null || true";
    u_svc.timeout_sec = 60;
    r.uninstall.push_back(u_svc);

    DeployStep u_dir;
    u_dir.name_zh = "删除 /opt/hermes-agent 仓库 + venv";
    u_dir.name_en = "Remove /opt/hermes-agent repo + venv";
    u_dir.needs_sudo = true;
    // 严格匹配 hermes-agent 路径,避免误删
    u_dir.command =
        "if [ -d /opt/hermes-agent/.git ]; then rm -rf /opt/hermes-agent; "
        "else echo 'skip: /opt/hermes-agent not a git checkout, leaving alone'; fi";
    u_dir.timeout_sec = 60;
    r.uninstall.push_back(u_dir);

    // 卸载可选项 — 删除 ~/.hermes (配置 / memory / skills)。
    DeployInput cleanup_home;
    cleanup_home.key = "cleanup_home";
    cleanup_home.label_zh = "删除 ~/.hermes (配置 / memory / skills)";
    cleanup_home.label_en = "Remove ~/.hermes (config / memory / skills)";
    cleanup_home.type = DeployInputType::Bool;
    cleanup_home.default_value = "false";
    cleanup_home.help_zh = "包含 provider key 配置、对话 memory、自定义 skills,删除后不可恢复";
    cleanup_home.help_en = "Includes provider keys, conversation memory, custom skills";
    r.uninstall_inputs.push_back(cleanup_home);

    DeployStep u_home;
    u_home.name_zh = "删除 ~/.hermes";
    u_home.name_en = "Remove ~/.hermes";
    u_home.needs_sudo = true;
    u_home.when = "input.cleanup_home=true";
    // 跟 openclaw 一样删 root 家 + /var/lib/hermes-agent 兜底(如果未来加 service User)。
    u_home.command =
        "rm -rf $HOME/.hermes /var/lib/hermes-agent 2>/dev/null || true";
    u_home.timeout_sec = 60;
    r.uninstall.push_back(u_home);

    r.uninstall_warn_zh = "停止 systemd + 删 /opt/hermes-agent 仓库。~/.hermes (配置 / memory / skills) 默认保留,可在下一步勾选一并删除";
    r.uninstall_warn_en = "Stops systemd + removes /opt/hermes-agent repo. ~/.hermes kept by default; tick option on next step to also remove";

    internal::register_recipe(std::move(r));
}

}  // namespace jtcli::deploy
