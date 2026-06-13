// recipe: SQLite 嵌入式数据库 — 装个 sqlite3 CLI 兼库,无服务化无密码。
#include "app/deploy/recipe.hpp"

namespace jtcli::deploy {

namespace internal {
void register_recipe(DeployRecipe r);
}

void register_sqlite() {
    DeployRecipe r;
    r.id = "sqlite";
    r.name_zh = "SQLite";
    r.name_en = "SQLite";
    r.description_zh = "嵌入式 SQL 数据库 — 单文件,零运维";
    r.description_en = "Embedded SQL database — single file, zero ops";
    r.category = "database";
    r.version_label = "SQLite 3";
    r.requires_sudo = true;
    r.supported_distros = {"ubuntu", "debian", "rhel", "centos", "rocky",
                             "almalinux", "fedora", "amzn"};

    DeployStep s_install;
    s_install.name_zh = "安装 sqlite3";
    s_install.name_en = "Install sqlite3";
    s_install.needs_sudo = true;
    s_install.command_per_distro["apt"] =
        "DEBIAN_FRONTEND=noninteractive apt-get update -qq && "
        "DEBIAN_FRONTEND=noninteractive apt-get install -y sqlite3";
    s_install.command_per_distro["dnf"] =
        "dnf install -y sqlite";
    s_install.command_per_distro["yum"] =
        "yum install -y sqlite";
    s_install.detect = "command -v sqlite3 >/dev/null 2>&1";
    s_install.timeout_sec = 300;
    r.steps.push_back(s_install);

    DeployStep v;
    v.name_zh = "校验版本";
    v.name_en = "Verify version";
    v.command = "sqlite3 --version";
    v.timeout_sec = 30;
    r.verify.push_back(v);

    DeployStep d;
    d.name_zh = "检测 sqlite3";
    d.name_en = "Detect sqlite3";
    d.command = "command -v sqlite3 >/dev/null 2>&1";
    d.timeout_sec = 10;
    r.detect.push_back(d);

    DeployStep u;
    u.name_zh = "purge sqlite3 + 清依赖";
    u.name_en = "Purge sqlite3 + clean deps";
    u.needs_sudo = true;
    u.command_per_distro["apt"] =
        "DEBIAN_FRONTEND=noninteractive apt-get purge -y sqlite3 2>/dev/null || true; "
        "DEBIAN_FRONTEND=noninteractive apt-get autoremove -y --purge 2>/dev/null || true";
    u.command_per_distro["dnf"] =
        "dnf remove -y sqlite || true; dnf autoremove -y || true";
    u.command_per_distro["yum"] =
        "yum remove -y sqlite || true; yum autoremove -y || true";
    u.timeout_sec = 300;
    r.uninstall.push_back(u);
    r.uninstall_warn_zh = "仅卸载 sqlite3 命令工具,任何已存在的 .db 文件会保留";
    r.uninstall_warn_en = "Removes the sqlite3 CLI tool only; existing .db files stay untouched";

    internal::register_recipe(std::move(r));
}

}  // namespace jtcli::deploy
