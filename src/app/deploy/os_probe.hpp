#pragma once

// 一键部署 — 远端 OS 探测。
// 部署前必须知道目标主机是 debian-like / rhel-like 才能选 apt vs dnf,
// 知道 arch 才能拒掉 ARM 上跑 x86 包源等坑。
//
// 设计:解析逻辑(parse_os_release)放 header inline,这样 tests/ 单测直接
// 链就能用,不必把 SshSession 依赖一起拖进测试。SSH IO 走 probe(),它
// 才需要 ssh/session.hpp。
//
// Author: 曾能混 <jwhna1@gmail.com>

#include <cstddef>
#include <string>
#include <string_view>

namespace jtcli {

class SshSession;

namespace deploy {

struct DistroInfo {
    // /etc/os-release ID 字段,小写。"ubuntu" / "debian" / "rhel" / "centos"
    // / "rocky" / "almalinux" / "fedora" / ...。未解析出 → 空字符串。
    std::string id;
    // ID_LIKE 字段(空格分隔),给 pkg_mgr 推断兜底:rocky 的 ID_LIKE 是
    // "rhel centos fedora",ID 单看是 "rocky" 不在我们硬编码列表里。
    std::string id_like;
    // VERSION_ID 字段,例如 "22.04" / "12" / "9"。可能带小数版本。
    std::string version_id;
    // PRETTY_NAME — UI 显示用,例如 "Ubuntu 22.04.3 LTS"。
    std::string pretty_name;
    // uname -m,例如 "x86_64" / "aarch64" / "armv7l"。
    std::string arch;
    // 包管理器:"apt" / "dnf" / "yum" / 空(未识别 distro)。
    // dnf vs yum:RHEL 8+ / Rocky 8+ / CentOS 8+ 默认 dnf;EL7 只有 yum。
    // 当前不专门做 EL7 区分,统一发 dnf;recipe 内可用 `command -v dnf
    // || command -v yum` 兜底。
    std::string pkg_mgr;

    [[nodiscard]] bool valid() const noexcept {
        return !id.empty() && !pkg_mgr.empty();
    }
    [[nodiscard]] bool is_debian_like() const noexcept {
        return pkg_mgr == "apt";
    }
    [[nodiscard]] bool is_rhel_like() const noexcept {
        return pkg_mgr == "dnf" || pkg_mgr == "yum";
    }
};

namespace detail {

// 去掉两端的双引号(/etc/os-release 的 VALUE 可能 quoted: PRETTY_NAME="Ubuntu …")
inline std::string unquote(std::string_view v) {
    if (v.size() >= 2 && v.front() == '"' && v.back() == '"') {
        return std::string{v.substr(1, v.size() - 2)};
    }
    return std::string{v};
}

inline std::string_view trim_ws(std::string_view v) {
    while (!v.empty() && (v.front() == ' ' || v.front() == '\t'
                            || v.front() == '\n' || v.front() == '\r')) {
        v.remove_prefix(1);
    }
    while (!v.empty() && (v.back() == ' ' || v.back() == '\t'
                            || v.back() == '\n' || v.back() == '\r')) {
        v.remove_suffix(1);
    }
    return v;
}

// candidates 形如 "rhel centos fedora" 空格分隔,want 单 token,
// case-sensitive 严格相等(/etc/os-release ID 都是小写规范)。
inline bool token_in(std::string_view candidates, std::string_view want) {
    if (want.empty()) return false;
    std::size_t i = 0;
    while (i < candidates.size()) {
        std::size_t j = candidates.find(' ', i);
        if (j == std::string_view::npos) j = candidates.size();
        if (candidates.substr(i, j - i) == want) return true;
        i = j + 1;
    }
    return false;
}

}  // namespace detail

// 纯解析函数 — 单元测试入口。os_release_text 是整段
// /etc/os-release 内容,uname_m 单独一行(或带换行也接受)。
inline DistroInfo parse_os_release(std::string_view os_release_text,
                                     std::string_view uname_m = "") {
    DistroInfo d;
    d.arch = std::string{detail::trim_ws(uname_m)};

    std::size_t pos = 0;
    while (pos < os_release_text.size()) {
        std::size_t eol = os_release_text.find('\n', pos);
        if (eol == std::string_view::npos) eol = os_release_text.size();
        std::string_view line = os_release_text.substr(pos, eol - pos);
        pos = eol + 1;

        // strip trailing \r (CRLF) — 不该有但兜一下
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty() || line.front() == '#') continue;

        const std::size_t eq = line.find('=');
        if (eq == std::string_view::npos) continue;
        const std::string_view key = line.substr(0, eq);
        const std::string_view val = line.substr(eq + 1);

        if (key == "ID")              d.id = detail::unquote(val);
        else if (key == "ID_LIKE")    d.id_like = detail::unquote(val);
        else if (key == "VERSION_ID") d.version_id = detail::unquote(val);
        else if (key == "PRETTY_NAME") d.pretty_name = detail::unquote(val);
    }

    // pkg_mgr 推断:ID 命中优先,ID_LIKE 兜底。
    auto match = [&](std::string_view want) {
        if (d.id == want) return true;
        return detail::token_in(d.id_like, want);
    };

    if (match("debian") || match("ubuntu")) {
        d.pkg_mgr = "apt";
    } else if (match("rhel") || match("centos") || match("fedora")
                || match("rocky") || match("almalinux")
                || match("ol")     // Oracle Linux ID 是 "ol"
                || match("amzn")) { // Amazon Linux
        d.pkg_mgr = "dnf";
    }

    return d;
}

// 走 SSH session 跑探测命令,返回解析后的 DistroInfo。session 必须
// 已经 Connected(否则 run_command 返回空,DistroInfo.valid() == false)。
// 同步阻塞调用 — 调用方应当从 worker 线程发起。
DistroInfo probe(SshSession& session);

}  // namespace deploy
}  // namespace jtcli
