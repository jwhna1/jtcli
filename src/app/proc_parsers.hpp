#pragma once

// 纯函数 — RemoteMonitor 用来从远端 /proc 文件 stdout 里抽数值的小工具
// (parse_kb_field 等)。从 remote_monitor.cpp 匿名命名空间挪到头里供单测
// 引用。改动须保留对真实 /proc 输出格式的兼容(见 §4.4 测试)。

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace jtcli::detail {

// 从 /proc/meminfo 风格文本里取 "Key:" 后的整数(单位 kB,但函数本身不
// 关心单位 — 调用方按需缩放)。缺失或不可解析返回 0。
//
// 例: parse_kb_field("MemTotal:    16384 kB\n", "MemTotal") -> 16384
inline std::uint64_t parse_kb_field(std::string_view text, std::string_view key) {
    const auto pos = text.find(key);
    if (pos == std::string_view::npos) return 0;
    std::size_t i = pos + key.size();
    while (i < text.size() && (text[i] == ' ' || text[i] == ':' || text[i] == '\t')) ++i;
    std::uint64_t v = 0;
    while (i < text.size() && text[i] >= '0' && text[i] <= '9') {
        v = v * 10ULL + static_cast<std::uint64_t>(text[i] - '0');
        ++i;
    }
    return v;
}

}  // namespace jtcli::detail
