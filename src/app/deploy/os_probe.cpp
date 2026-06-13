#include "app/deploy/os_probe.hpp"

#include "app/ssh/session.hpp"

namespace jtcli::deploy {

DistroInfo probe(SshSession& session) {
    // 一条命令拿两段输出,避免开两次 channel(handshake 成本不低)。
    // 分隔标记选一个肯定不会出现在 /etc/os-release 或 uname 输出里的串。
    // printf 而不是 echo 因为部分 sh 的 echo 不识别 \n。
    constexpr const char* kCmd =
        "cat /etc/os-release 2>/dev/null; "
        "printf '\\n---JTCLI_PROBE_SEP---\\n'; "
        "uname -m 2>/dev/null";
    constexpr std::string_view kSep = "---JTCLI_PROBE_SEP---";

    const std::string out = session.run_command(kCmd);
    const std::size_t sep = out.find(kSep);
    if (sep == std::string::npos) {
        // SSH 没连上 / 命令失败 / 输出残缺 — parse_os_release 处理空串
        // 时返回 valid()==false 的对象,让上层走"未识别 distro"分支。
        return parse_os_release(out, "");
    }
    const std::string_view os_part =
        std::string_view{out}.substr(0, sep);
    const std::string_view tail =
        std::string_view{out}.substr(sep + kSep.size());
    return parse_os_release(os_part, detail::trim_ws(tail));
}

}  // namespace jtcli::deploy
