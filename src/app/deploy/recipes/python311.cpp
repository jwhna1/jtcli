// recipe: Python 3.11 — Ubuntu 走 deadsnakes ppa,RHEL 走系统模块。
#include "app/deploy/recipe.hpp"

namespace jtcli::deploy {

namespace internal {
void register_recipe(DeployRecipe r);
}

void register_python311() {
    DeployRecipe r;
    r.id = "python311";
    r.name_zh = "Python 3.11";
    r.name_en = "Python 3.11";
    r.description_zh = "Python 3.11 + venv + pip";
    r.description_en = "Python 3.11 with venv + pip";
    r.category = "runtime";
    r.version_label = "Python 3.11";
    r.requires_sudo = true;
    r.supported_distros = {"ubuntu", "debian", "rhel", "centos", "rocky",
                             "almalinux", "fedora"};

    DeployStep p_sudo;
    p_sudo.name_zh = "检查 sudo";
    p_sudo.name_en = "Check sudo";
    // command 体只写 true,sudo 包装交给 orchestrator —— 空 sudo_password
    // 走 `sudo -n true`(探测 NOPASSWD),非空走 `sudo -S -p '' true`
    // (用 stdin 透传的密码 verify)。recipe 不再硬编码 sudo,统一走 wrapper。
    p_sudo.command = "true";
    p_sudo.needs_sudo = true;
    p_sudo.timeout_sec = 10;
    r.preflight.push_back(p_sudo);

    DeployStep s_apt_deadsnakes;
    s_apt_deadsnakes.name_zh = "添加 deadsnakes PPA(Ubuntu/Debian)";
    s_apt_deadsnakes.name_en = "Add deadsnakes PPA (Ubuntu/Debian)";
    s_apt_deadsnakes.needs_sudo = true;
    s_apt_deadsnakes.command_per_distro["apt"] =
        "DEBIAN_FRONTEND=noninteractive apt-get update -qq && "
        "DEBIAN_FRONTEND=noninteractive apt-get install -y software-properties-common && "
        "add-apt-repository -y ppa:deadsnakes/ppa || true && "
        "DEBIAN_FRONTEND=noninteractive apt-get update -qq";
    // detect:deadsnakes PPA 已添加。命中跳过 apt-get update,避免该源
    // InRelease 文件历史损坏触发 EIO。
    s_apt_deadsnakes.detect_per_distro["apt"] =
        "ls /etc/apt/sources.list.d/*deadsnakes*.list >/dev/null 2>&1 || "
        "ls /etc/apt/sources.list.d/*deadsnakes*.sources >/dev/null 2>&1";
    r.steps.push_back(s_apt_deadsnakes);

    DeployStep s_install;
    s_install.name_zh = "安装 python3.11";
    s_install.name_en = "Install python3.11";
    s_install.needs_sudo = true;
    s_install.command_per_distro["apt"] =
        "DEBIAN_FRONTEND=noninteractive apt-get install -y "
        "python3.11 python3.11-venv python3.11-dev python3-pip";
    s_install.command_per_distro["dnf"] =
        "dnf install -y python3.11 python3.11-pip python3.11-devel";
    s_install.command_per_distro["yum"] =
        "yum install -y python3.11 python3.11-pip";
    s_install.detect = "command -v python3.11 >/dev/null 2>&1";
    s_install.timeout_sec = 600;
    r.steps.push_back(s_install);

    DeployStep v;
    v.name_zh = "校验 python3.11 版本";
    v.name_en = "Verify python3.11";
    v.command = "python3.11 --version";
    v.timeout_sec = 30;
    r.verify.push_back(v);

    DeployStep d;
    d.name_zh = "检测 python3.11";
    d.name_en = "Detect python3.11";
    d.command = "command -v python3.11 >/dev/null 2>&1";
    d.timeout_sec = 10;
    r.detect.push_back(d);

    DeployStep u;
    u.name_zh = "purge python3.11 + 清依赖";
    u.name_en = "Purge python3.11 + clean deps";
    u.needs_sudo = true;
    u.command_per_distro["apt"] =
        "DEBIAN_FRONTEND=noninteractive apt-get purge -y "
        "'python3.11' 'python3.11-venv' 'python3.11-dev' "
        "'python3.11-minimal' 2>/dev/null || true; "
        "DEBIAN_FRONTEND=noninteractive apt-get autoremove -y --purge 2>/dev/null || true";
    u.command_per_distro["dnf"] =
        "dnf remove -y python3.11 python3.11-pip python3.11-devel || true; "
        "dnf autoremove -y || true";
    u.command_per_distro["yum"] =
        "yum remove -y python3.11 python3.11-pip || true; "
        "yum autoremove -y || true";
    u.timeout_sec = 300;
    r.uninstall.push_back(u);

    // 可选清理项:pip 缓存目录。
    DeployInput cleanup_pip_cache;
    cleanup_pip_cache.key = "cleanup_pip_cache";
    cleanup_pip_cache.label_zh = "删除 ~/.cache/pip 缓存";
    cleanup_pip_cache.label_en = "Remove ~/.cache/pip";
    cleanup_pip_cache.type = DeployInputType::Bool;
    cleanup_pip_cache.default_value = "false";
    r.uninstall_inputs.push_back(cleanup_pip_cache);

    DeployStep u_pip_cache;
    u_pip_cache.name_zh = "删除 pip 缓存";
    u_pip_cache.name_en = "Remove pip cache";
    u_pip_cache.when = "input.cleanup_pip_cache=true";
    u_pip_cache.command = "rm -rf $HOME/.cache/pip 2>/dev/null || true";
    u_pip_cache.timeout_sec = 60;
    r.uninstall.push_back(u_pip_cache);

    r.uninstall_warn_zh = "卸载 python3.11 解释器和 venv 模块。系统 python3 (默认 3.10/3.12 等) 不受影响。~/.cache/pip 默认保留";
    r.uninstall_warn_en = "Removes python3.11 + venv module. System python3 (3.10/3.12) is untouched. ~/.cache/pip kept by default";

    internal::register_recipe(std::move(r));
}

}  // namespace jtcli::deploy
