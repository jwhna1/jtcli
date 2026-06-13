// recipe: PostgreSQL 17 + post_install_init 收 postgres 密码做初始化。
#include "app/deploy/recipe.hpp"

namespace jtcli::deploy {

namespace internal {
void register_recipe(DeployRecipe r);
}

void register_postgresql() {
    DeployRecipe r;
    r.id = "postgresql";
    r.name_zh = "PostgreSQL 17";
    r.name_en = "PostgreSQL 17";
    r.description_zh = "PostgreSQL 17 服务 + 初始化 superuser";
    r.description_en = "PostgreSQL 17 server + superuser init";
    r.category = "database";
    r.version_label = "PostgreSQL 17";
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
    r.preflight.push_back(p_sudo);

    DeployStep p_port;
    p_port.name_zh = "检查 5432 端口未占用";
    p_port.name_en = "Check 5432 free";
    p_port.command =
        "(! ss -tlnp 2>/dev/null | grep -q ':5432 ') && "
        "(! netstat -tlnp 2>/dev/null | grep -q ':5432 ')";
    r.preflight.push_back(p_port);

    // 走 PGDG 官方源,版本 17
    DeployStep s_apt_repo;
    s_apt_repo.name_zh = "添加 PGDG 源(Debian/Ubuntu)";
    s_apt_repo.name_en = "Add PGDG repo (Debian/Ubuntu)";
    s_apt_repo.needs_sudo = true;
    s_apt_repo.command_per_distro["apt"] =
        "DEBIAN_FRONTEND=noninteractive apt-get install -y postgresql-common && "
        "yes '' | /usr/share/postgresql-common/pgdg/apt.postgresql.org.sh -y || true";
    // detect:PGDG 源已添加(典型 list/sources 文件)。命中跳过 apt-get install
    // postgresql-common + 重新跑 apt.postgresql.org.sh(后者会 apt-get update,
    // 损坏 apt lists 时会炸)。
    s_apt_repo.detect_per_distro["apt"] =
        "ls /etc/apt/sources.list.d/pgdg*.list >/dev/null 2>&1 || "
        "ls /etc/apt/sources.list.d/pgdg*.sources >/dev/null 2>&1";
    r.steps.push_back(s_apt_repo);

    DeployStep s_install;
    s_install.name_zh = "安装 postgresql 17";
    s_install.name_en = "Install postgresql 17";
    s_install.needs_sudo = true;
    s_install.command_per_distro["apt"] =
        "DEBIAN_FRONTEND=noninteractive apt-get install -y postgresql-17";
    s_install.command_per_distro["dnf"] =
        "dnf module reset postgresql -y || true; "
        "dnf module enable postgresql:17 -y && "
        "dnf install -y postgresql-server postgresql-contrib && "
        "postgresql-setup --initdb || true";
    s_install.command_per_distro["yum"] =
        "yum install -y postgresql-server && "
        "postgresql-setup initdb || true";
    // detect:只认 PostgreSQL 17 server 二进制。不能用 `command -v psql`:
    // Ubuntu/Debian 的 postgresql-client-common 会留下 /usr/bin/psql 包装器,
    // 即使 server 已卸载也会误判"已安装",导致重装时跳过 apt install。
    s_install.detect =
        "ls /usr/lib/postgresql/17/bin/postgres >/dev/null 2>&1 || "
        "test -x /usr/pgsql-17/bin/postgres";
    s_install.timeout_sec = 900;
    r.steps.push_back(s_install);

    DeployStep s_enable;
    s_enable.name_zh = "启动并 enable postgresql";
    s_enable.name_en = "Enable and start postgresql";
    s_enable.needs_sudo = true;
    s_enable.command =
        "systemctl enable --now postgresql 2>/dev/null || "
        "systemctl enable --now postgresql-17";
    // detect:服务已 active 跳过 enable+start。
    s_enable.detect =
        "systemctl is-active --quiet postgresql 2>/dev/null || "
        "systemctl is-active --quiet postgresql-17 2>/dev/null";
    r.steps.push_back(s_enable);

    DeployStep v;
    v.name_zh = "服务运行中";
    v.name_en = "Service active";
    v.command =
        "systemctl is-active --quiet postgresql || "
        "systemctl is-active --quiet postgresql-17";
    r.verify.push_back(v);

    // ---- post_install_init ----
    DeployRecipe::PostInstallInit post;
    post.title_zh = "初始化 PostgreSQL postgres 用户";
    post.title_en = "Initialize PostgreSQL postgres user";

    DeployInput pwd;
    pwd.key = "postgres_password";
    pwd.label_zh = "postgres 用户密码";
    pwd.label_en = "postgres user password";
    pwd.type = DeployInputType::Password;
    post.inputs.push_back(pwd);

    DeployInput pwd2;
    pwd2.key = "postgres_password_confirm";
    pwd2.label_zh = "确认密码";
    pwd2.label_en = "Confirm password";
    pwd2.type = DeployInputType::Password;
    post.inputs.push_back(pwd2);

    DeployInput db;
    db.key = "default_db";
    db.label_zh = "默认数据库 (可选)";
    db.label_en = "Default database (optional)";
    db.type = DeployInputType::Text;
    db.optional = true;
    post.inputs.push_back(db);

    DeployInput user;
    user.key = "default_user";
    user.label_zh = "默认用户 (可选)";
    user.label_en = "Default user (optional)";
    user.type = DeployInputType::Text;
    user.optional = true;
    post.inputs.push_back(user);

    DeployInput user_pwd;
    user_pwd.key = "default_user_pwd";
    user_pwd.label_zh = "默认用户密码 (可选)";
    user_pwd.label_en = "Default user password (optional)";
    user_pwd.type = DeployInputType::Password;
    user_pwd.optional = true;
    post.inputs.push_back(user_pwd);

    DeployStep init;
    init.name_zh = "执行 SQL 初始化";
    init.name_en = "Run SQL init";
    init.needs_sudo = true;
    init.stdin_secret = true;
    init.command = "sudo -u postgres psql -v ON_ERROR_STOP=0";
    init.stdin_template =
        "ALTER USER postgres WITH PASSWORD '${postgres_password|raw}';\n"
        "CREATE DATABASE \"${default_db|raw}\";\n"
        "CREATE USER \"${default_user|raw}\" WITH PASSWORD '${default_user_pwd|raw}';\n"
        "GRANT ALL ON DATABASE \"${default_db|raw}\" TO \"${default_user|raw}\";\n"
        "\\q\n";
    init.timeout_sec = 60;
    post.steps.push_back(init);

    r.post_install_init = std::move(post);

    // ---- detect ----
    // 只判断「真实的 PostgreSQL 17 server 痕迹」:17 server 二进制存在。
    // 移除 systemctl list-unit-files 这条:remove 后 unit 文件可能由 dpkg
    // 配置文件残留方式留下,会让卸载完仍误判已装。
    // 也不能用 `command -v psql`,postgresql-client-common 的 wrapper 会造成
    // 卸载后重连仍提示已安装。
    DeployStep d;
    d.name_zh = "检测 PostgreSQL 服务";
    d.name_en = "Detect PostgreSQL";
    d.command =
        "ls /usr/lib/postgresql/17/bin/postgres >/dev/null 2>&1 || "
        "test -x /usr/pgsql-17/bin/postgres";
    d.timeout_sec = 15;
    r.detect.push_back(d);

    // ---- uninstall (保留 cluster 数据 /var/lib/postgresql) ----
    // 设计:apt 用 purge 删配置 + autoremove --purge 清依赖 + 显式删 systemd
    // unit 文件并 daemon-reload。数据目录 /var/lib/postgresql 不动。
    DeployStep u_stop;
    u_stop.name_zh = "停止并 disable postgresql 服务";
    u_stop.name_en = "Stop and disable postgresql service";
    u_stop.needs_sudo = true;
    u_stop.command =
        "systemctl stop postgresql 2>/dev/null || true; "
        "systemctl stop postgresql-17 2>/dev/null || true; "
        "systemctl disable postgresql 2>/dev/null || true; "
        "systemctl disable postgresql-17 2>/dev/null || true";
    u_stop.timeout_sec = 60;
    r.uninstall.push_back(u_stop);

    DeployStep u_pkg;
    u_pkg.name_zh = "卸载并 purge postgresql 包";
    u_pkg.name_en = "Purge postgresql packages";
    u_pkg.needs_sudo = true;
    u_pkg.command_per_distro["apt"] =
        "set -e; "
        "pkgs=$(dpkg-query -W 2>/dev/null | awk '{print $1}' | "
        "grep -E '^(postgresql-17($|-)|postgresql-client-17($|-)|postgresql-contrib-17$|postgresql-server-dev-17$|postgresql-common$|postgresql-client-common$)' || true); "
        "if [ -n \"$pkgs\" ]; then DEBIAN_FRONTEND=noninteractive apt-get purge -y $pkgs; fi; "
        "DEBIAN_FRONTEND=noninteractive apt-get autoremove -y --purge";
    u_pkg.command_per_distro["dnf"] =
        "dnf remove -y postgresql-server postgresql-contrib postgresql || true; "
        "dnf autoremove -y || true";
    u_pkg.command_per_distro["yum"] =
        "yum remove -y postgresql-server postgresql || true; "
        "yum autoremove -y || true";
    u_pkg.timeout_sec = 600;
    r.uninstall.push_back(u_pkg);

    DeployStep u_units;
    u_units.name_zh = "清理 systemd unit 文件";
    u_units.name_en = "Clean systemd unit files";
    u_units.needs_sudo = true;
    u_units.command =
        "rm -f /lib/systemd/system/postgresql.service "
        "/lib/systemd/system/postgresql-17.service "
        "/lib/systemd/system/postgresql@.service "
        "/etc/systemd/system/postgresql.service "
        "/etc/systemd/system/postgresql-17.service 2>/dev/null || true; "
        "systemctl daemon-reload 2>/dev/null || true; "
        "systemctl reset-failed 2>/dev/null || true";
    u_units.timeout_sec = 30;
    r.uninstall.push_back(u_units);

    // 可选清理项:删除集群数据目录(高危,所有库/表/角色不可恢复)。
    DeployInput wipe_cluster;
    wipe_cluster.key = "wipe_cluster_data";
    wipe_cluster.label_zh = "删除 /var/lib/postgresql 集群数据";
    wipe_cluster.label_en = "Wipe /var/lib/postgresql cluster data";
    wipe_cluster.type = DeployInputType::Bool;
    wipe_cluster.default_value = "false";
    wipe_cluster.danger = true;
    wipe_cluster.help_zh = "高危:整个 PostgreSQL 集群 (所有库 / 表 / 角色 / WAL) 删除,不可恢复";
    wipe_cluster.help_en = "DANGER: whole PostgreSQL cluster (databases / tables / roles / WAL) destroyed, NOT recoverable";
    r.uninstall_inputs.push_back(wipe_cluster);

    DeployStep u_cluster;
    u_cluster.name_zh = "删除 PostgreSQL 集群数据";
    u_cluster.name_en = "Wipe PostgreSQL cluster data";
    u_cluster.needs_sudo = true;
    u_cluster.when = "input.wipe_cluster_data=true";
    u_cluster.command =
        "rm -rf /var/lib/postgresql /var/log/postgresql 2>/dev/null || true";
    u_cluster.timeout_sec = 60;
    r.uninstall.push_back(u_cluster);

    DeployStep u_verify;
    u_verify.name_zh = "确认 PostgreSQL 17 已卸载";
    u_verify.name_en = "Verify PostgreSQL 17 removed";
    u_verify.command =
        "! ( ls /usr/lib/postgresql/17/bin/postgres >/dev/null 2>&1 || "
        "test -x /usr/pgsql-17/bin/postgres )";
    u_verify.timeout_sec = 15;
    r.uninstall.push_back(u_verify);

    r.uninstall_warn_zh = "purge postgresql 软件包并清 systemd unit。/var/lib/postgresql 默认保留;若要一并删除请在下一步勾选「删除集群数据」(不可恢复)";
    r.uninstall_warn_en = "Purges postgresql packages and systemd units. /var/lib/postgresql kept by default; tick the option on next step to wipe cluster data (irreversible)";

    internal::register_recipe(std::move(r));
}

}  // namespace jtcli::deploy
