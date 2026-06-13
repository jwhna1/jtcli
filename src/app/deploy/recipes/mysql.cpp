// recipe: MySQL 8 + post_install_init 收 root 密码做安全初始化。
#include "app/deploy/recipe.hpp"

namespace jtcli::deploy {

namespace internal {
void register_recipe(DeployRecipe r);
}

void register_mysql() {
    DeployRecipe r;
    r.id = "mysql";
    r.name_zh = "MySQL 8";
    r.name_en = "MySQL 8";
    r.description_zh = "MySQL 8 服务 + 初始化 root 密码";
    r.description_en = "MySQL 8 server + root password init";
    r.category = "database";
    r.version_label = "MySQL 8";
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
    p_port.name_zh = "检查 3306 端口未占用";
    p_port.name_en = "Check 3306 free";
    p_port.command =
        "(! ss -tlnp 2>/dev/null | grep -q ':3306 ') && "
        "(! netstat -tlnp 2>/dev/null | grep -q ':3306 ')";
    r.preflight.push_back(p_port);

    DeployStep s_install;
    s_install.name_zh = "安装 mysql-server";
    s_install.name_en = "Install mysql-server";
    s_install.needs_sudo = true;
    s_install.command_per_distro["apt"] =
        "DEBIAN_FRONTEND=noninteractive apt-get update -qq && "
        "DEBIAN_FRONTEND=noninteractive apt-get install -y mysql-server";
    s_install.command_per_distro["dnf"] =
        "dnf install -y mysql-server";
    s_install.command_per_distro["yum"] =
        "yum install -y mysql-server";
    // detect 跟整 recipe 的 detect 类似 — mysqld 二进制存在 或 unit 已注册。
    // 不查 active(active 由下一步 s_enable 的 detect 负责)。
    s_install.detect =
        "command -v mysqld >/dev/null 2>&1 || "
        "test -x /usr/sbin/mysqld || "
        "test -x /usr/local/mysql/bin/mysqld || "
        "systemctl list-unit-files 2>/dev/null | grep -qE '^mysql(d)?\\.service'";
    s_install.timeout_sec = 900;
    r.steps.push_back(s_install);

    DeployStep s_enable;
    s_enable.name_zh = "启动并 enable mysqld";
    s_enable.name_en = "Enable and start mysqld";
    s_enable.needs_sudo = true;
    s_enable.command =
        "systemctl enable --now mysql 2>/dev/null || "
        "systemctl enable --now mysqld";
    // detect:服务已经在跑(active)就跳过 enable+start。enable 是幂等的,
    // 但 enable --now 隐含 start,服务已 active 时再 start 会触发 reload 行为。
    s_enable.detect =
        "systemctl is-active --quiet mysql 2>/dev/null || "
        "systemctl is-active --quiet mysqld 2>/dev/null";
    r.steps.push_back(s_enable);

    DeployStep v;
    v.name_zh = "服务运行中";
    v.name_en = "Service active";
    v.command =
        "systemctl is-active --quiet mysql || "
        "systemctl is-active --quiet mysqld";
    r.verify.push_back(v);

    // ---- post_install_init:收 root 密码,初始化 ----
    DeployRecipe::PostInstallInit post;
    post.title_zh = "初始化 MySQL root 与默认数据库";
    post.title_en = "Initialize MySQL root + default database";

    DeployInput pwd;
    pwd.key = "root_password";
    pwd.label_zh = "root 密码";
    pwd.label_en = "root password";
    pwd.type = DeployInputType::Password;
    pwd.help_zh = "MySQL 8 默认 caching_sha2_password,8 位以上";
    pwd.help_en = "MySQL 8 caching_sha2_password, 8+ chars";
    post.inputs.push_back(pwd);

    DeployInput pwd2;
    pwd2.key = "root_password_confirm";
    pwd2.label_zh = "确认密码";
    pwd2.label_en = "Confirm password";
    pwd2.type = DeployInputType::Password;
    post.inputs.push_back(pwd2);

    DeployInput db;
    db.key = "default_db";
    db.label_zh = "默认数据库名 (可选)";
    db.label_en = "Default database (optional)";
    db.type = DeployInputType::Text;
    db.placeholder_zh = "myapp";
    db.placeholder_en = "myapp";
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

    // 初始化命令 — 命令本身不带密码,密码走 stdin。
    DeployStep init;
    init.name_zh = "执行 SQL 初始化";
    init.name_en = "Run SQL init";
    init.needs_sudo = true;
    init.stdin_secret = true;
    // 用 sudo mysql -uroot;Ubuntu 默认 root 走 unix_socket,sudo + 无密码即可。
    init.command = "mysql -uroot";
    init.stdin_template =
        "ALTER USER 'root'@'localhost' IDENTIFIED WITH "
        "caching_sha2_password BY '${root_password|raw}';\n"
        "CREATE DATABASE IF NOT EXISTS `${default_db|raw}`;\n"
        "CREATE USER IF NOT EXISTS '${default_user|raw}'@'%' "
        "IDENTIFIED BY '${default_user_pwd|raw}';\n"
        "GRANT ALL ON `${default_db|raw}`.* TO '${default_user|raw}'@'%';\n"
        "FLUSH PRIVILEGES;\n"
        "EXIT\n";
    init.timeout_sec = 60;
    post.steps.push_back(init);

    r.post_install_init = std::move(post);

    // ---- detect ----
    // 普通用户 PATH 一般不带 /usr/sbin,command -v mysqld 经常误报"未装"。
    // 宽容点:测 sbin 路径 + systemctl unit 存在 + 服务 active 任一。
    DeployStep d;
    d.name_zh = "检测 MySQL 服务";
    d.name_en = "Detect MySQL";
    d.command =
        "command -v mysqld >/dev/null 2>&1 || "
        "test -x /usr/sbin/mysqld || "
        "test -x /usr/local/mysql/bin/mysqld || "
        "systemctl list-unit-files mysql.service 2>/dev/null | grep -q '^mysql\\.service' || "
        "systemctl list-unit-files mysqld.service 2>/dev/null | grep -q '^mysqld\\.service' || "
        "systemctl is-active --quiet mysql 2>/dev/null || "
        "systemctl is-active --quiet mysqld 2>/dev/null";
    d.timeout_sec = 15;
    r.detect.push_back(d);

    // ---- uninstall (轻卸载,保留 /var/lib/mysql) ----
    DeployStep u_stop;
    u_stop.name_zh = "停止 mysql 服务";
    u_stop.name_en = "Stop mysql service";
    u_stop.needs_sudo = true;
    u_stop.command =
        "systemctl stop mysql 2>/dev/null || systemctl stop mysqld 2>/dev/null || true";
    u_stop.timeout_sec = 60;
    r.uninstall.push_back(u_stop);

    DeployStep u_pkg;
    u_pkg.name_zh = "purge mysql 包 + 清依赖";
    u_pkg.name_en = "Purge mysql + clean deps";
    u_pkg.needs_sudo = true;
    u_pkg.command_per_distro["apt"] =
        "DEBIAN_FRONTEND=noninteractive apt-get purge -y "
        "'mysql-server*' 'mysql-client*' 'mysql-common*' "
        "'mysql-community*' 2>/dev/null || true; "
        "DEBIAN_FRONTEND=noninteractive apt-get autoremove -y --purge 2>/dev/null || true";
    u_pkg.command_per_distro["dnf"] =
        "dnf remove -y mysql-server mysql || true; "
        "dnf autoremove -y || true";
    u_pkg.command_per_distro["yum"] =
        "yum remove -y mysql-server mysql || true; "
        "yum autoremove -y || true";
    u_pkg.timeout_sec = 600;
    r.uninstall.push_back(u_pkg);

    // 可选清理项:删除数据库数据目录(高危,所有库不可恢复)。
    DeployInput wipe_data;
    wipe_data.key = "wipe_data_dir";
    wipe_data.label_zh = "删除 /var/lib/mysql 数据库数据";
    wipe_data.label_en = "Wipe /var/lib/mysql data";
    wipe_data.type = DeployInputType::Bool;
    wipe_data.default_value = "false";
    wipe_data.danger = true;
    wipe_data.help_zh = "高危:所有数据库 (表 / 数据 / 用户 / 权限) 全部删除,无法恢复";
    wipe_data.help_en = "DANGER: all databases (tables / data / users / grants) destroyed, NOT recoverable";
    r.uninstall_inputs.push_back(wipe_data);

    DeployStep u_data;
    u_data.name_zh = "删除 MySQL 数据目录";
    u_data.name_en = "Wipe MySQL data directory";
    u_data.needs_sudo = true;
    u_data.when = "input.wipe_data_dir=true";
    u_data.command =
        "rm -rf /var/lib/mysql /var/log/mysql 2>/dev/null || true";
    u_data.timeout_sec = 60;
    r.uninstall.push_back(u_data);

    r.uninstall_warn_zh = "停止并卸载 mysql-server 包。/var/lib/mysql 数据默认保留;若要一并删除请在下一步勾选「删除数据库数据」(不可恢复)";
    r.uninstall_warn_en = "Stops and removes mysql-server. /var/lib/mysql kept by default; tick the option on next step to wipe data (irreversible)";

    internal::register_recipe(std::move(r));
}

}  // namespace jtcli::deploy
