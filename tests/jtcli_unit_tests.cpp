// jtcli 单元测试 — 纯函数兜底层。沿用 jtUI tests/unit_tests.cpp 的
// hand-rolled EXPECT_TRUE / EXPECT_EQ 风格,不引入 GoogleTest 依赖。
// 失败计数累计写到 stderr,exit code 反映通过/失败。

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <map>
#include <string>
#include <string_view>
#include <utility>

#include "app/connection_parsers.hpp"
#include "app/deploy/command_template.hpp"
#include "app/deploy/os_probe.hpp"
#include "app/deploy/secret_string.hpp"
#include "app/proc_parsers.hpp"

namespace {

int failures = 0;

void expect_true(bool condition, const char* expression, const char* file, int line) {
    if (condition) return;
    ++failures;
    std::cerr << file << ':' << line << ": expected true: " << expression << '\n';
}

template <typename A, typename B>
void expect_equal(const A& a, const B& b,
                   const char* a_expr, const char* b_expr,
                   const char* file, int line) {
    if (a == b) return;
    ++failures;
    std::cerr << file << ':' << line << ": expected " << a_expr
              << " == " << b_expr << " but got " << a << " and " << b << '\n';
}

#define EXPECT_TRUE(expr) expect_true((expr), #expr, __FILE__, __LINE__)
#define EXPECT_EQ(a, b) expect_equal((a), (b), #a, #b, __FILE__, __LINE__)

// ---- connection_parsers ---------------------------------------------------

void test_find_string_basic() {
    using jtcli::detail::find_string;
    EXPECT_EQ(find_string(R"({"host":"10.0.0.1"})", "host"),
              std::string{"10.0.0.1"});
    EXPECT_EQ(find_string(R"({"name":"Prod","host":"x"})", "name"),
              std::string{"Prod"});
    // 缺失键 → 空。
    EXPECT_EQ(find_string(R"({"name":"x"})", "host"), std::string{});
    // 数字字段(非字符串)调用 find_string → 找不到结尾的引号,空。
    EXPECT_EQ(find_string(R"({"port":22})", "port"), std::string{});
}

void test_find_string_handles_spaces() {
    using jtcli::detail::find_string;
    // : 周围允许空格。
    EXPECT_EQ(find_string(R"({"name" :  "Prod"})", "name"),
              std::string{"Prod"});
}

void test_find_string_supports_utf8_passthrough() {
    using jtcli::detail::find_string;
    // 中文 host 名是合法 UTF-8;find_string 按字节处理引号,UTF-8 多字节
    // 不含 0x22 (") 所以透传无误。
    EXPECT_EQ(find_string(R"({"name":"生产环境"})", "name"),
              std::string{"生产环境"});
}

void test_find_int_basic() {
    using jtcli::detail::find_int;
    EXPECT_EQ(find_int(R"({"port":22})", "port", 0), 22);
    EXPECT_EQ(find_int(R"({"port":2222})", "port", 0), 2222);
    EXPECT_EQ(find_int(R"({"port":-1})", "port", 0), -1);
}

void test_find_int_fallback_on_missing() {
    using jtcli::detail::find_int;
    EXPECT_EQ(find_int(R"({"name":"x"})", "port", 22), 22);
    EXPECT_EQ(find_int(R"({"port":})",     "port", 22), 22);
}

void test_find_int_tolerates_whitespace() {
    using jtcli::detail::find_int;
    EXPECT_EQ(find_int(R"({"port" :  443})", "port", 0), 443);
    EXPECT_EQ(find_int("{\"port\" :\t8080}", "port", 0), 8080);
}

void test_json_escape_specials() {
    using jtcli::detail::json_escape;
    EXPECT_EQ(json_escape(R"(say "hi")"), std::string{R"(say \"hi\")"});
    EXPECT_EQ(json_escape("a\\b"),         std::string{R"(a\\b)"});
    EXPECT_EQ(json_escape("a\nb"),         std::string{R"(a\nb)"});
    EXPECT_EQ(json_escape("a\tb"),         std::string{R"(a\tb)"});
    EXPECT_EQ(json_escape("a\rb"),         std::string{R"(a\rb)"});
}

void test_json_escape_passes_utf8_through() {
    using jtcli::detail::json_escape;
    // UTF-8 多字节(中文)直接透传 — JSON 标准允许 raw UTF-8。
    EXPECT_EQ(json_escape("中文备注"), std::string{"中文备注"});
}

void test_auth_roundtrip() {
    using jtcli::detail::auth_from_string;
    using jtcli::detail::auth_to_string;
    using jtcli::AuthMethod;

    EXPECT_TRUE(auth_from_string("password") == AuthMethod::Password);
    EXPECT_TRUE(auth_from_string("publickey") == AuthMethod::PublicKey);
    EXPECT_TRUE(auth_from_string("keyboard_interactive")
                == AuthMethod::KeyboardInteractive);
    // 兼容 fallback — 旧版本 / 手写 bug → 当 Password 处理。
    EXPECT_TRUE(auth_from_string("garbage") == AuthMethod::Password);
    EXPECT_TRUE(auth_from_string("") == AuthMethod::Password);

    // 序列化 round-trip。
    EXPECT_EQ(std::string{auth_to_string(AuthMethod::Password)},          std::string{"password"});
    EXPECT_EQ(std::string{auth_to_string(AuthMethod::PublicKey)},         std::string{"publickey"});
    EXPECT_EQ(std::string{auth_to_string(AuthMethod::KeyboardInteractive)}, std::string{"keyboard_interactive"});
}

// ---- proc_parsers ---------------------------------------------------------

void test_parse_kb_field_basic() {
    using jtcli::detail::parse_kb_field;
    constexpr std::string_view sample =
        "MemTotal:       16384 kB\n"
        "MemFree:         1024 kB\n"
        "MemAvailable:    8192 kB\n"
        "SwapTotal:       4096 kB\n"
        "SwapFree:        2048 kB\n";

    EXPECT_EQ(parse_kb_field(sample, "MemTotal"),     std::uint64_t{16384});
    EXPECT_EQ(parse_kb_field(sample, "MemAvailable"), std::uint64_t{8192});
    EXPECT_EQ(parse_kb_field(sample, "SwapTotal"),    std::uint64_t{4096});
    EXPECT_EQ(parse_kb_field(sample, "SwapFree"),     std::uint64_t{2048});
}

void test_parse_kb_field_missing() {
    using jtcli::detail::parse_kb_field;
    constexpr std::string_view sample = "MemTotal: 16384 kB\n";
    // 缺失键 → 0。
    EXPECT_EQ(parse_kb_field(sample, "Buffers"), std::uint64_t{0});
}

void test_parse_kb_field_handles_no_unit() {
    using jtcli::detail::parse_kb_field;
    // 不带 kB 单位也能正常解析(parse_kb_field 不要求单位)。
    EXPECT_EQ(parse_kb_field("MemTotal: 99\n", "MemTotal"), std::uint64_t{99});
    // 紧贴冒号 / tab 分隔 / 多空格混合都接受。
    EXPECT_EQ(parse_kb_field("MemTotal:   99\n", "MemTotal"), std::uint64_t{99});
    EXPECT_EQ(parse_kb_field("MemTotal:\t99\n", "MemTotal"), std::uint64_t{99});
}

void test_parse_kb_field_stops_at_non_digit() {
    using jtcli::detail::parse_kb_field;
    // 大数字之后跟单位或字母,只取数字部分。
    EXPECT_EQ(parse_kb_field("MemTotal: 12345 kB", "MemTotal"),
              std::uint64_t{12345});
}

void test_parse_kb_field_zero_when_no_digits() {
    using jtcli::detail::parse_kb_field;
    // Key 后面没数字直接返回 0(而非崩溃)。
    EXPECT_EQ(parse_kb_field("MemTotal: kB\n", "MemTotal"), std::uint64_t{0});
}

// ---- deploy::os_probe -----------------------------------------------------

void test_os_probe_ubuntu_2204() {
    constexpr const char* kOsRelease =
        "NAME=\"Ubuntu\"\n"
        "VERSION=\"22.04.3 LTS (Jammy Jellyfish)\"\n"
        "ID=ubuntu\n"
        "ID_LIKE=debian\n"
        "PRETTY_NAME=\"Ubuntu 22.04.3 LTS\"\n"
        "VERSION_ID=\"22.04\"\n"
        "HOME_URL=\"https://www.ubuntu.com/\"\n";
    const auto d = jtcli::deploy::parse_os_release(kOsRelease, "x86_64");
    EXPECT_EQ(d.id, std::string{"ubuntu"});
    EXPECT_EQ(d.id_like, std::string{"debian"});
    EXPECT_EQ(d.version_id, std::string{"22.04"});
    EXPECT_EQ(d.pretty_name, std::string{"Ubuntu 22.04.3 LTS"});
    EXPECT_EQ(d.arch, std::string{"x86_64"});
    EXPECT_EQ(d.pkg_mgr, std::string{"apt"});
    EXPECT_TRUE(d.valid());
    EXPECT_TRUE(d.is_debian_like());
    EXPECT_TRUE(!d.is_rhel_like());
}

void test_os_probe_debian_12() {
    constexpr const char* kOsRelease =
        "PRETTY_NAME=\"Debian GNU/Linux 12 (bookworm)\"\n"
        "NAME=\"Debian GNU/Linux\"\n"
        "VERSION_ID=\"12\"\n"
        "VERSION=\"12 (bookworm)\"\n"
        "ID=debian\n";
    const auto d = jtcli::deploy::parse_os_release(kOsRelease, "aarch64\n");
    EXPECT_EQ(d.id, std::string{"debian"});
    EXPECT_EQ(d.version_id, std::string{"12"});
    EXPECT_EQ(d.pkg_mgr, std::string{"apt"});
    // 注意 trim_ws 应当吃掉 uname 输出末尾的换行
    EXPECT_EQ(d.arch, std::string{"aarch64"});
}

void test_os_probe_rocky_via_id_like() {
    // Rocky 的 ID 是 "rocky" 不在硬列表,要靠 ID_LIKE 命中 rhel
    constexpr const char* kOsRelease =
        "NAME=\"Rocky Linux\"\n"
        "VERSION=\"9.3 (Blue Onyx)\"\n"
        "ID=\"rocky\"\n"
        "ID_LIKE=\"rhel centos fedora\"\n"
        "VERSION_ID=\"9.3\"\n";
    const auto d = jtcli::deploy::parse_os_release(kOsRelease, "x86_64");
    EXPECT_EQ(d.id, std::string{"rocky"});
    EXPECT_EQ(d.pkg_mgr, std::string{"dnf"});
    EXPECT_TRUE(d.is_rhel_like());
    EXPECT_TRUE(!d.is_debian_like());
}

void test_os_probe_centos_8() {
    constexpr const char* kOsRelease =
        "NAME=\"CentOS Stream\"\n"
        "ID=\"centos\"\n"
        "ID_LIKE=\"rhel fedora\"\n"
        "VERSION_ID=\"8\"\n";
    const auto d = jtcli::deploy::parse_os_release(kOsRelease, "x86_64");
    EXPECT_EQ(d.pkg_mgr, std::string{"dnf"});
}

void test_os_probe_fedora_no_quotes() {
    // Fedora 的 os-release 字段不带引号,要确认 unquote 不会瞎吃单字符
    constexpr const char* kOsRelease =
        "NAME=Fedora Linux\n"
        "VERSION=39 (Workstation Edition)\n"
        "ID=fedora\n"
        "VERSION_ID=39\n";
    const auto d = jtcli::deploy::parse_os_release(kOsRelease, "x86_64");
    EXPECT_EQ(d.id, std::string{"fedora"});
    EXPECT_EQ(d.version_id, std::string{"39"});
    EXPECT_EQ(d.pkg_mgr, std::string{"dnf"});
}

void test_os_probe_amazon_linux() {
    // amzn 在 dnf 阵营
    constexpr const char* kOsRelease =
        "NAME=\"Amazon Linux\"\n"
        "ID=\"amzn\"\n"
        "VERSION_ID=\"2023\"\n";
    const auto d = jtcli::deploy::parse_os_release(kOsRelease, "x86_64");
    EXPECT_EQ(d.pkg_mgr, std::string{"dnf"});
}

void test_os_probe_unknown_distro() {
    // /etc/os-release 缺失或者是没听过的发行版 → valid()==false
    const auto d1 = jtcli::deploy::parse_os_release("", "x86_64");
    EXPECT_TRUE(!d1.valid());
    EXPECT_TRUE(d1.id.empty());
    EXPECT_TRUE(d1.pkg_mgr.empty());

    constexpr const char* kAlpine =
        "NAME=\"Alpine Linux\"\n"
        "ID=alpine\n"
        "VERSION_ID=3.19.0\n";
    const auto d2 = jtcli::deploy::parse_os_release(kAlpine, "x86_64");
    // Alpine 用 apk,当前部署器不支持 → pkg_mgr 空 → invalid
    EXPECT_TRUE(!d2.valid());
    EXPECT_EQ(d2.id, std::string{"alpine"});
    EXPECT_TRUE(d2.pkg_mgr.empty());
}

void test_os_probe_handles_crlf_and_comments() {
    // 兜底:一些 distro 把 os-release 输出 CRLF;还有 # 注释行要忽略
    constexpr const char* kOsRelease =
        "# comment line should be ignored\r\n"
        "ID=ubuntu\r\n"
        "VERSION_ID=\"22.04\"\r\n"
        "\r\n"
        "ID_LIKE=debian\r\n";
    const auto d = jtcli::deploy::parse_os_release(kOsRelease, " x86_64 \n");
    EXPECT_EQ(d.id, std::string{"ubuntu"});
    EXPECT_EQ(d.pkg_mgr, std::string{"apt"});
    EXPECT_EQ(d.arch, std::string{"x86_64"});  // trim_ws 吃掉两端空白
}

// ---- deploy::command_template ---------------------------------------------

void test_shell_escape_basic() {
    using jtcli::deploy::shell_escape;
    EXPECT_EQ(shell_escape("hello"), std::string{"'hello'"});
    EXPECT_EQ(shell_escape(""), std::string{"''"});
    EXPECT_EQ(shell_escape("with space"), std::string{"'with space'"});
    // 单引号要变成 '\''
    EXPECT_EQ(shell_escape("it's"), std::string{"'it'\\''s'"});
    // 多个特殊字符
    EXPECT_EQ(shell_escape("$VAR `cmd`"), std::string{"'$VAR `cmd`'"});
}

void test_expand_template_basic() {
    using jtcli::deploy::expand_template;
    std::map<std::string, std::string> vars = {
        {"port", "8080"},
        {"name", "my app"},
    };
    EXPECT_EQ(expand_template("--port ${port}", vars),
              std::string{"--port '8080'"});
    EXPECT_EQ(expand_template("name=${name}", vars),
              std::string{"name='my app'"});
    // 未知 key → 空 quoted
    EXPECT_EQ(expand_template("x=${unknown}", vars), std::string{"x=''"});
    // raw 不转义
    EXPECT_EQ(expand_template("--port ${port|raw}", vars),
              std::string{"--port 8080"});
    // 没闭合
    EXPECT_EQ(expand_template("${incomplete", vars),
              std::string{"${incomplete"});
}

void test_expand_template_injection_safe() {
    using jtcli::deploy::expand_template;
    std::map<std::string, std::string> vars = {
        {"pwd", "p$$ ; rm -rf / && #"},
    };
    const std::string out = expand_template("mysql -u root -p${pwd}", vars);
    // 整个 pwd 应当被单引号包住,内嵌特殊字符不会逃出
    EXPECT_EQ(out, std::string{"mysql -u root -p'p$$ ; rm -rf / && #'"});
}

void test_eval_when_distro() {
    using jtcli::deploy::eval_when;
    std::map<std::string, std::string> vars = {{"distro", "ubuntu"}};
    EXPECT_TRUE(eval_when("", vars));
    EXPECT_TRUE(eval_when("distro=ubuntu", vars));
    EXPECT_TRUE(!eval_when("distro=debian", vars));
    EXPECT_TRUE(eval_when("distro!=alpine", vars));
    EXPECT_TRUE(!eval_when("distro!=ubuntu", vars));
    EXPECT_TRUE(eval_when("distro in [debian,ubuntu]", vars));
    EXPECT_TRUE(!eval_when("distro in [rhel,centos]", vars));
    EXPECT_TRUE(eval_when("distro in [ debian , ubuntu ]", vars));  // 空格容忍
}

void test_eval_when_input_truthy() {
    using jtcli::deploy::eval_when;
    std::map<std::string, std::string> vars = {
        {"input.use_systemd", "true"},
        {"input.skip_init", "false"},
        {"input.path", "/opt/foo"},
        {"input.empty", ""},
    };
    EXPECT_TRUE(eval_when("input.use_systemd", vars));
    EXPECT_TRUE(!eval_when("input.skip_init", vars));
    EXPECT_TRUE(eval_when("input.path", vars));
    EXPECT_TRUE(!eval_when("input.empty", vars));
    EXPECT_TRUE(!eval_when("input.missing", vars));
    EXPECT_TRUE(eval_when("!input.skip_init", vars));
    EXPECT_TRUE(!eval_when("!input.use_systemd", vars));
    EXPECT_TRUE(eval_when("input.use_systemd=true", vars));
    EXPECT_TRUE(!eval_when("input.use_systemd=false", vars));
}

// ---- deploy::SecretString -------------------------------------------------

void test_secret_string_basic() {
    using jtcli::deploy::SecretString;
    SecretString s{std::string{"hunter2"}};
    EXPECT_TRUE(!s.empty());
    EXPECT_EQ(s.size(), std::size_t{7});
    EXPECT_EQ(s.reveal(), std::string{"hunter2"});
    s.clear();
    EXPECT_TRUE(s.empty());
    EXPECT_EQ(s.size(), std::size_t{0});
}

void test_secret_string_move_zeros_source() {
    using jtcli::deploy::SecretString;
    SecretString a{std::string{"abc"}};
    SecretString b{std::move(a)};
    EXPECT_EQ(b.reveal(), std::string{"abc"});
    EXPECT_TRUE(a.empty());  // moved-from 必须被清空
}

void test_os_probe_token_in_helper() {
    using jtcli::deploy::detail::token_in;
    EXPECT_TRUE(token_in("rhel centos fedora", "rhel"));
    EXPECT_TRUE(token_in("rhel centos fedora", "centos"));
    EXPECT_TRUE(token_in("rhel centos fedora", "fedora"));
    EXPECT_TRUE(!token_in("rhel centos fedora", "rocky"));
    EXPECT_TRUE(!token_in("rhel centos fedora", ""));
    EXPECT_TRUE(!token_in("", "rhel"));
    // 单 token 也要工作(没空格)
    EXPECT_TRUE(token_in("debian", "debian"));
    // 子串不应该误命中:"red" 不应该匹配 "redhat" 或 "redhat-foo"
    EXPECT_TRUE(!token_in("redhat", "red"));
}

}  // namespace

int main() {
    test_find_string_basic();
    test_find_string_handles_spaces();
    test_find_string_supports_utf8_passthrough();
    test_find_int_basic();
    test_find_int_fallback_on_missing();
    test_find_int_tolerates_whitespace();
    test_json_escape_specials();
    test_json_escape_passes_utf8_through();
    test_auth_roundtrip();
    test_parse_kb_field_basic();
    test_parse_kb_field_missing();
    test_parse_kb_field_handles_no_unit();
    test_parse_kb_field_stops_at_non_digit();
    test_parse_kb_field_zero_when_no_digits();
    test_os_probe_ubuntu_2204();
    test_os_probe_debian_12();
    test_os_probe_rocky_via_id_like();
    test_os_probe_centos_8();
    test_os_probe_fedora_no_quotes();
    test_os_probe_amazon_linux();
    test_os_probe_unknown_distro();
    test_os_probe_handles_crlf_and_comments();
    test_os_probe_token_in_helper();
    test_shell_escape_basic();
    test_expand_template_basic();
    test_expand_template_injection_safe();
    test_eval_when_distro();
    test_eval_when_input_truthy();
    test_secret_string_basic();
    test_secret_string_move_zeros_source();

    if (failures == 0) {
        std::cout << "[jtcli] all unit tests passed.\n";
        return EXIT_SUCCESS;
    }
    std::cerr << "[jtcli] " << failures << " test failure(s).\n";
    return EXIT_FAILURE;
}
