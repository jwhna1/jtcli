#pragma once

// 纯函数 — 把 connection_store.cpp 内匿名命名空间里的 JSON 字段解析 / 转义
// helpers 抽到头文件,便于单元测试 include。这些函数没有外部依赖、没有 I/O,
// 改动慎之又慎(JSON 序列化兼容性,旧版 connections.json 必须能继续读)。
//
// 使用模式:connection_store.cpp 通过 detail:: 调用,tests/ 也通过 detail::
// 调用。anonymous namespace 内的拷贝已删除,单一来源避免行为漂移。

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

#include "app/connection_store.hpp"

namespace jtcli::detail {

// `"key": "value"` 形式的字符串字段。缺失返回空。
inline std::string find_string(std::string_view s, std::string_view key) {
    std::string needle;
    needle.reserve(key.size() + 2);
    needle.push_back('"');
    needle.append(key);
    needle.push_back('"');

    auto pos = s.find(needle);
    if (pos == std::string_view::npos) return {};
    pos = s.find(':', pos + needle.size());
    if (pos == std::string_view::npos) return {};
    pos = s.find('"', pos + 1);
    if (pos == std::string_view::npos) return {};
    const auto end = s.find('"', pos + 1);
    if (end == std::string_view::npos) return {};
    return std::string{s.substr(pos + 1, end - pos - 1)};
}

// `"key": 22` 形式的整数字段。缺失 / 非数字 → 返回 fallback。
inline int find_int(std::string_view s, std::string_view key, int fallback) {
    std::string needle;
    needle.reserve(key.size() + 2);
    needle.push_back('"');
    needle.append(key);
    needle.push_back('"');

    auto pos = s.find(needle);
    if (pos == std::string_view::npos) return fallback;
    pos = s.find(':', pos + needle.size());
    if (pos == std::string_view::npos) return fallback;
    ++pos;
    while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t')) ++pos;

    int sign = 1;
    if (pos < s.size() && s[pos] == '-') {
        sign = -1;
        ++pos;
    }
    int value = 0;
    bool any = false;
    while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
        value = value * 10 + (s[pos] - '0');
        any = true;
        ++pos;
    }
    return any ? value * sign : fallback;
}

// 极简 JSON 字符串转义。仅处理 `"` `\` 和换行三件套;UTF-8 多字节字符直接
// 透传(JSON 标准接受 raw UTF-8)。控制字符 \\u 转义没做,因为 v1 用户输入
// 路径不会包含 0x00-0x1F。如果将来引入富文本备注再补。
inline std::string json_escape(std::string_view in) {
    std::string out;
    out.reserve(in.size() + 4);
    for (char ch : in) {
        switch (ch) {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n";  break;
        case '\r': out += "\\r";  break;
        case '\t': out += "\\t";  break;
        default:   out += ch;     break;
        }
    }
    return out;
}

inline const char* auth_to_string(AuthMethod m) noexcept {
    switch (m) {
    case AuthMethod::PublicKey:           return "publickey";
    case AuthMethod::KeyboardInteractive: return "keyboard_interactive";
    case AuthMethod::Password:            return "password";
    }
    return "password";
}

inline AuthMethod auth_from_string(std::string_view s) noexcept {
    if (s == "publickey") return AuthMethod::PublicKey;
    if (s == "keyboard_interactive") return AuthMethod::KeyboardInteractive;
    return AuthMethod::Password;
}

}  // namespace jtcli::detail
