// recipe: Node.js 24 LTS — NodeSource 官方源 / 系统源二选一。
#include "app/deploy/recipe.hpp"

namespace jtcli::deploy {

namespace internal {
void register_recipe(DeployRecipe r);
}

void register_nodejs() {
    DeployRecipe r;
    r.id = "nodejs";
    r.name_zh = "Node.js 24 LTS";
    r.name_en = "Node.js 24 LTS";
    r.description_zh = "JavaScript 运行时 — 含 npm";
    r.description_en = "JavaScript runtime + npm";
    r.category = "runtime";
    r.version_label = "Node.js 24";
    r.requires_sudo = true;
    r.supported_distros = {"ubuntu", "debian", "rhel", "centos", "rocky",
                             "almalinux", "fedora", "amzn"};

    DeployInput src;
    src.key = "src";
    src.label_zh = "包源";
    src.label_en = "Package source";
    src.type = DeployInputType::Choice;
    src.choices = {"nodesource", "system"};
    src.default_value = "nodesource";
    src.help_zh = "NodeSource 官方源(推荐,版本新)/ 系统源(发行版自带,版本旧)";
    src.help_en = "NodeSource official (recommended) / system repo (older)";
    r.inputs.push_back(src);

    DeployInput proxy;
    proxy.key = "http_proxy";
    proxy.label_zh = "HTTP 代理 (可选)";
    proxy.label_en = "HTTP proxy (optional)";
    proxy.type = DeployInputType::Text;
    proxy.placeholder_zh = "http://10.0.0.1:7890";
    proxy.placeholder_en = "http://10.0.0.1:7890";
    proxy.help_zh = "国内访问 NodeSource 慢可填代理;留空 = 直连";
    proxy.help_en = "Optional outbound HTTP proxy for slow networks";
    proxy.optional = true;
    r.inputs.push_back(proxy);

    // ---- preflight ----
    DeployStep p_sudo;
    p_sudo.name_zh = "检查 sudo 可用";
    p_sudo.name_en = "Check sudo";
    // command 体只写 true,sudo 包装交给 orchestrator —— 空 sudo_password
    // 走 `sudo -n true`(探测 NOPASSWD),非空走 `sudo -S -p '' true`
    // (用 stdin 透传的密码 verify)。recipe 不再硬编码 sudo,统一走 wrapper。
    p_sudo.command = "true";
    p_sudo.needs_sudo = true;
    p_sudo.timeout_sec = 10;
    r.preflight.push_back(p_sudo);

    // ---- steps ----
    // 设计:NodeSource 走 setup_24.x 脚本 + 显式 install;system 走发行版包(版本较旧)。
    // proxy 处理用 shell `if [ -n ... ]` 内联,避免模板引擎不支持的 `${var:+...}`。
    // ${http_proxy} 默认 shell-escape,空值展开为 '',[ -n '' ] 为 false 跳过 export,
    // 有值展开为 'http://...',[ -n 'http://...' ] 为 true 触发 export。
    DeployStep s_apt_ns;
    s_apt_ns.name_zh = "添加 NodeSource 24.x 源(Debian/Ubuntu)";
    s_apt_ns.name_en = "Add NodeSource 24.x repo (Debian/Ubuntu)";
    s_apt_ns.needs_sudo = true;
    s_apt_ns.when = "input.src=nodesource";
    s_apt_ns.command_per_distro["apt"] =
        "if [ -n ${http_proxy} ]; then "
        "export https_proxy=${http_proxy} http_proxy=${http_proxy}; fi; "
        "curl -fsSL https://deb.nodesource.com/setup_24.x | bash -";
    // detect:NodeSource 源已添加。跳过可避免 setup_24.x 重新 apt-get update
    // (apt lists 损坏时该命令会炸)。
    s_apt_ns.detect_per_distro["apt"] =
        "ls /etc/apt/sources.list.d/nodesource.list >/dev/null 2>&1 || "
        "grep -lq nodesource /etc/apt/sources.list.d/*.list 2>/dev/null";
    s_apt_ns.timeout_sec = 300;
    r.steps.push_back(s_apt_ns);

    DeployStep s_apt_install;
    s_apt_install.name_zh = "apt-get install nodejs(Debian/Ubuntu)";
    s_apt_install.name_en = "apt-get install nodejs (Debian/Ubuntu)";
    s_apt_install.needs_sudo = true;
    // 必须限定 nodesource 模式,否则 src=system 下会跟 s_sys_apt 重复装。
    s_apt_install.when = "input.src=nodesource";
    s_apt_install.command_per_distro["apt"] =
        "DEBIAN_FRONTEND=noninteractive apt-get install -y nodejs";
    // detect:跟整 recipe 的 detect 一致 — 只判 node 存在,不卡版本。
    // 任何已装版本跳过(避免和已有 v18/v20 起冲突)。
    s_apt_install.detect = "command -v node >/dev/null 2>&1";
    s_apt_install.timeout_sec = 300;
    r.steps.push_back(s_apt_install);

    DeployStep s_dnf;
    s_dnf.name_zh = "添加 NodeSource 24.x 源 + 安装(RHEL 系)";
    s_dnf.name_en = "Add NodeSource 24.x + install (RHEL family)";
    s_dnf.needs_sudo = true;
    s_dnf.when = "input.src=nodesource";
    s_dnf.command_per_distro["dnf"] =
        "if [ -n ${http_proxy} ]; then "
        "export https_proxy=${http_proxy} http_proxy=${http_proxy}; fi; "
        "curl -fsSL https://rpm.nodesource.com/setup_24.x | bash - && "
        "dnf install -y nodejs";
    s_dnf.command_per_distro["yum"] =
        "if [ -n ${http_proxy} ]; then "
        "export https_proxy=${http_proxy} http_proxy=${http_proxy}; fi; "
        "curl -fsSL https://rpm.nodesource.com/setup_24.x | bash - && "
        "yum install -y nodejs";
    s_dnf.detect = "command -v node >/dev/null 2>&1";
    s_dnf.timeout_sec = 600;
    r.steps.push_back(s_dnf);

    DeployStep s_sys_apt;
    s_sys_apt.name_zh = "系统源安装 nodejs";
    s_sys_apt.name_en = "System repo install";
    s_sys_apt.needs_sudo = true;
    s_sys_apt.when = "input.src=system";
    s_sys_apt.command_per_distro["apt"] =
        "DEBIAN_FRONTEND=noninteractive apt-get update -qq && "
        "DEBIAN_FRONTEND=noninteractive apt-get install -y nodejs npm";
    s_sys_apt.command_per_distro["dnf"] = "dnf install -y nodejs npm";
    s_sys_apt.command_per_distro["yum"] = "yum install -y nodejs npm";
    s_sys_apt.detect = "command -v node >/dev/null 2>&1";
    r.steps.push_back(s_sys_apt);

    // ---- verify ----
    DeployStep v_node;
    v_node.name_zh = "node --version";
    v_node.name_en = "node --version";
    v_node.command = "node --version";
    r.verify.push_back(v_node);

    DeployStep v_npm;
    v_npm.name_zh = "npm --version";
    v_npm.name_en = "npm --version";
    v_npm.command = "npm --version";
    r.verify.push_back(v_npm);

    // ---- detect ----
    // 只判 node 存在,不判版本(任何版本已装就当"已装",避免和既有
    // v18 / v20 环境冲突)
    DeployStep d;
    d.name_zh = "检测 node";
    d.name_en = "Detect node";
    d.command = "command -v node >/dev/null 2>&1";
    d.timeout_sec = 10;
    r.detect.push_back(d);

    // ---- uninstall ----
    // 用 purge + autoremove --purge:remove 不删配置和孤儿依赖,nodejs 包链
    // 较大(libnode-dev 等),不彻底清理下次重装时 apt 会报 Unmet dependencies。
    DeployStep u_pkg;
    u_pkg.name_zh = "purge nodejs / npm + 清依赖";
    u_pkg.name_en = "Purge nodejs / npm + clean deps";
    u_pkg.needs_sudo = true;
    u_pkg.command_per_distro["apt"] =
        "DEBIAN_FRONTEND=noninteractive apt-get purge -y "
        "'nodejs*' 'npm*' 'libnode*' 2>/dev/null || true; "
        "DEBIAN_FRONTEND=noninteractive apt-get autoremove -y --purge 2>/dev/null || true";
    u_pkg.command_per_distro["dnf"] =
        "dnf remove -y nodejs npm || true; "
        "dnf autoremove -y || true";
    u_pkg.command_per_distro["yum"] =
        "yum remove -y nodejs npm || true; "
        "yum autoremove -y || true";
    u_pkg.timeout_sec = 300;
    r.uninstall.push_back(u_pkg);

    DeployStep u_repo;
    u_repo.name_zh = "移除 NodeSource 软件源";
    u_repo.name_en = "Remove NodeSource repo";
    u_repo.needs_sudo = true;
    u_repo.command_per_distro["apt"] =
        "rm -f /etc/apt/sources.list.d/nodesource.list "
        "/etc/apt/keyrings/nodesource.gpg 2>/dev/null || true";
    u_repo.command_per_distro["dnf"] =
        "rm -f /etc/yum.repos.d/nodesource-*.repo 2>/dev/null || true";
    u_repo.command_per_distro["yum"] =
        "rm -f /etc/yum.repos.d/nodesource-*.repo 2>/dev/null || true";
    u_repo.timeout_sec = 30;
    r.uninstall.push_back(u_repo);

    // 卸载可选项 — npm 缓存 / 全局包。全局包标 danger(可能涉及用户装的工具,
    // 不可恢复)。
    DeployInput cleanup_npm_cache;
    cleanup_npm_cache.key = "cleanup_npm_cache";
    cleanup_npm_cache.label_zh = "删除 ~/.npm 缓存";
    cleanup_npm_cache.label_en = "Remove ~/.npm cache";
    cleanup_npm_cache.type = DeployInputType::Bool;
    cleanup_npm_cache.default_value = "false";
    r.uninstall_inputs.push_back(cleanup_npm_cache);

    DeployInput cleanup_globals;
    cleanup_globals.key = "cleanup_globals";
    cleanup_globals.label_zh = "删除全局 npm 包目录 (/usr/lib/node_modules)";
    cleanup_globals.label_en = "Remove global node_modules";
    cleanup_globals.type = DeployInputType::Bool;
    cleanup_globals.default_value = "false";
    cleanup_globals.danger = true;
    cleanup_globals.help_zh = "高危:你可能用 npm install -g 装过其它工具(如 pm2/yarn/tsc),全删除后这些也一起没了";
    cleanup_globals.help_en = "DANGER: other globally-installed tools (pm2/yarn/tsc...) will also be wiped";
    r.uninstall_inputs.push_back(cleanup_globals);

    DeployStep u_npm_cache;
    u_npm_cache.name_zh = "删除 ~/.npm 缓存";
    u_npm_cache.name_en = "Remove ~/.npm cache";
    u_npm_cache.when = "input.cleanup_npm_cache=true";
    u_npm_cache.command = "rm -rf $HOME/.npm 2>/dev/null || true";
    u_npm_cache.timeout_sec = 60;
    r.uninstall.push_back(u_npm_cache);

    DeployStep u_globals;
    u_globals.name_zh = "删除全局 npm 包目录";
    u_globals.name_en = "Remove global node_modules";
    u_globals.needs_sudo = true;
    u_globals.when = "input.cleanup_globals=true";
    u_globals.command =
        "rm -rf /usr/lib/node_modules /usr/local/lib/node_modules 2>/dev/null || true";
    u_globals.timeout_sec = 60;
    r.uninstall.push_back(u_globals);

    r.uninstall_warn_zh = "卸载 Node.js / npm 二进制 + NodeSource 源,~/.npm 和全局 npm 包默认保留(可在下一步勾选删除)";
    r.uninstall_warn_en = "Removes Node.js + npm binaries and NodeSource repo; ~/.npm and global packages kept by default";

    internal::register_recipe(std::move(r));
}

}  // namespace jtcli::deploy
