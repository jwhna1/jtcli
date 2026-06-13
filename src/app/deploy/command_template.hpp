#pragma once

// 命令模板展开 + shell 转义。纯函数,单测覆盖。
// Author: 曾能混 <jwhna1@gmail.com>
//
// 模板语法故意做得简单(不引入 mustache):
//   ${var}        → 变量替换。值已经 shell-escape 后插入。
//   ${var|raw}    → raw 替换,不转义(只给整数 / 选择白名单这类已校验值用)
//
// when 条件表达式语法(更严):
//   distro=ubuntu
//   distro!=alpine
//   distro in [debian,ubuntu]
//   input.use_systemd=true
//   input.proxy
//
// 只支持单条 atom,不做 AND/OR(当前部署场景已经够用)。

#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace jtcli::deploy {

// 把单引号包裹的 shell 参数:'foo'\''bar' 这种经典写法,能塞任何字符。
// 接受 string_view,不依赖 trailing null。
inline std::string shell_escape(std::string_view raw) {
    std::string out;
    out.reserve(raw.size() + 2);
    out.push_back('\'');
    for (char ch : raw) {
        if (ch == '\'') {
            out += "'\\''";
        } else {
            out.push_back(ch);
        }
    }
    out.push_back('\'');
    return out;
}

namespace detail {

// 在 vars 里找 key,找不到返回空字符串(模板里 ${unknown} 默认空)。
inline std::string lookup(
        const std::map<std::string, std::string>& vars,
        std::string_view key) {
    auto it = vars.find(std::string{key});
    if (it == vars.end()) return {};
    return it->second;
}

}  // namespace detail

// 主模板展开。template_str 内的 ${key} 替换为 vars[key],默认 shell_escape。
// ${key|raw} 不转义。未识别 key → 空串。
inline std::string expand_template(
        std::string_view template_str,
        const std::map<std::string, std::string>& vars) {
    std::string out;
    out.reserve(template_str.size());
    std::size_t i = 0;
    while (i < template_str.size()) {
        const char c = template_str[i];
        if (c == '$' && i + 1 < template_str.size() && template_str[i + 1] == '{') {
            const std::size_t end = template_str.find('}', i + 2);
            if (end == std::string_view::npos) {
                // 没闭合 → 当成普通字符
                out.push_back(c);
                ++i;
                continue;
            }
            std::string_view body = template_str.substr(i + 2, end - (i + 2));
            // 解析 modifier
            bool raw = false;
            std::string_view key = body;
            const std::size_t bar = body.find('|');
            if (bar != std::string_view::npos) {
                key = body.substr(0, bar);
                if (body.substr(bar + 1) == "raw") raw = true;
            }
            const std::string val = detail::lookup(vars, key);
            if (raw) {
                out += val;
            } else {
                out += shell_escape(val);
            }
            i = end + 1;
        } else {
            out.push_back(c);
            ++i;
        }
    }
    return out;
}

// when 条件求值。返回 true → 这一步执行。empty when 视作 true。
//
// 实现支持:
//   distro=<id>
//   distro!=<id>
//   distro in [a,b,c]
//   input.<key>=<literal>
//   input.<key>          (单变量真值,bool true / 非空字符串均算 true)
//   !input.<key>         (取反)
//
// vars 里:distro 走 key="distro";input.<k> 走 key="input."+<k>。
inline bool eval_when(std::string_view expr,
                       const std::map<std::string, std::string>& vars) {
    // trim
    while (!expr.empty() && (expr.front() == ' ' || expr.front() == '\t')) expr.remove_prefix(1);
    while (!expr.empty() && (expr.back() == ' ' || expr.back() == '\t')) expr.remove_suffix(1);
    if (expr.empty()) return true;

    bool negate = false;
    if (expr.front() == '!') {
        negate = true;
        expr.remove_prefix(1);
        while (!expr.empty() && expr.front() == ' ') expr.remove_prefix(1);
    }

    auto truthy = [](const std::string& v) {
        if (v.empty()) return false;
        if (v == "0" || v == "false" || v == "no") return false;
        return true;
    };

    // distro in [a,b,c]
    {
        const std::size_t in_pos = expr.find(" in ");
        if (in_pos != std::string_view::npos) {
            std::string_view lhs = expr.substr(0, in_pos);
            std::string_view rhs = expr.substr(in_pos + 4);
            // strip [ ]
            while (!rhs.empty() && (rhs.front() == ' ')) rhs.remove_prefix(1);
            if (!rhs.empty() && rhs.front() == '[') rhs.remove_prefix(1);
            if (!rhs.empty() && rhs.back() == ']') rhs.remove_suffix(1);
            const std::string val = detail::lookup(vars, lhs);
            // split by comma
            std::size_t s = 0;
            bool hit = false;
            while (s <= rhs.size()) {
                std::size_t e = rhs.find(',', s);
                if (e == std::string_view::npos) e = rhs.size();
                std::string_view tok = rhs.substr(s, e - s);
                while (!tok.empty() && (tok.front() == ' ')) tok.remove_prefix(1);
                while (!tok.empty() && (tok.back() == ' ')) tok.remove_suffix(1);
                if (tok == val) { hit = true; break; }
                if (e == rhs.size()) break;
                s = e + 1;
            }
            return negate ? !hit : hit;
        }
    }

    // != / =
    {
        const std::size_t neq = expr.find("!=");
        if (neq != std::string_view::npos) {
            std::string_view lhs = expr.substr(0, neq);
            std::string_view rhs = expr.substr(neq + 2);
            const bool eq = (detail::lookup(vars, lhs) == std::string{rhs});
            return negate ? eq : !eq;
        }
        const std::size_t eq = expr.find('=');
        if (eq != std::string_view::npos) {
            std::string_view lhs = expr.substr(0, eq);
            std::string_view rhs = expr.substr(eq + 1);
            const bool match = (detail::lookup(vars, lhs) == std::string{rhs});
            return negate ? !match : match;
        }
    }

    // 单变量真值
    const bool t = truthy(detail::lookup(vars, expr));
    return negate ? !t : t;
}

}  // namespace jtcli::deploy
