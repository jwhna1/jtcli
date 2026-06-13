#pragma once

// 一键部署的核心数据模型。
// Author: 曾能混 <jwhna1@gmail.com>
//
// Recipe 是描述一个项目如何部署的不可变结构,纯硬编码在
// recipes/*.cpp 里。Orchestrator 拿一份
// Recipe + 用户表单输入跑出 ExecPlan,逐步执行。
//
// 设计原则:
//   - 所有字符串模板里的变量统一用 ${var_key} 占位,模板展开走
//     command_template.hpp 的纯函数,可单测
//   - command_per_distro 优先于 command,Orchestrator 选 distro 命中
//     的那条;都没命中走通用 command;都为空 → 错误
//   - inputs 收集成 std::map<key, value>,Password 类型的值用
//     SecretString 单独装,绝不混进通用 map

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "app/deploy/secret_string.hpp"

namespace jtcli::deploy {

// 一份步骤的执行身份 — 决定 stdin 是否注入 secret、是否进日志、
// 是否需要 sudo 包装、命令本身展示给用户时怎么显示。
struct DeployStep {
    std::string name_zh;          // UI 阶段栏的步骤名
    std::string name_en;
    // 命令模板。${var} 替换。command_per_distro 命中时它被忽略。
    std::string command;
    // 跨 distro 分支:key=pkg_mgr ("apt"/"dnf"/"yum"),value=该分支的命令模板。
    // 优先级高于 command。
    std::map<std::string, std::string> command_per_distro;
    // 这一步要不要包 sudo 前缀。Orchestrator 在用户当前不是 root 时才前置 sudo;
    // 已经是 root 直接跑。
    bool needs_sudo {false};
    // true 表示命令本身不携带敏感数据,但 stdin 注入 secret_template
    // (经 input 替换后)。命令本身和最终 stdin payload 都不进日志的明文部分,
    // 日志显示 "<sensitive input>"。
    bool stdin_secret {false};
    std::string stdin_template;   // 仅 stdin_secret=true 用,${var} 替换
    int timeout_sec {300};
    // 仅当此 when 表达式为真时执行。空字符串 = 永远执行。
    // 简单语法:"distro=ubuntu", "distro!=alpine", "input.use_systemd=true"。
    // 详见 condition.hpp。
    std::string when;

    // 本 step 的「已完成」探测命令(可选)。translate_phase 在 expand 命令
    // 后、入 internal 队列前,如有 detect 就在 SSH 上跑一次:exit=0 视为
    // 此 step 代表的工作已完成,标记 AlreadyDone 并不入 internal 队列,
    // 整步真实命令不会被远端执行。detect 命令本身失败 / channel 异常 →
    // 兜底为「未完成」继续装,避免漏装(同整 recipe 的 detect 兜底语义)。
    //
    // detect 命令体不展开 ${var}(避免依赖用户输入,失败重试时表单还没填),
    // 只有 ${distro} 一个固定 var 可用。命令体 *不* 包 sudo:detect 应该
    // 是纯探测、不写状态,普通用户也能跑(用 test / command -v 等)。
    //
    // 选分支规则同主命令:detect_per_distro[pkg_mgr 或 distro_id] 优先,
    // 否则走 detect。
    std::string detect;
    std::map<std::string, std::string> detect_per_distro;
};

enum class DeployInputType : std::uint8_t {
    Int,
    Text,
    Password,
    Bool,
    Choice,
};

struct DeployInput {
    std::string key;              // ${key} 在模板里
    std::string label_zh;
    std::string label_en;
    DeployInputType type {DeployInputType::Text};
    std::string default_value;    // Bool: "true"/"false"; Choice: 必须在 choices 里
    std::vector<std::string> choices;        // Choice 用
    std::string placeholder_zh;
    std::string placeholder_en;
    std::string help_zh;
    std::string help_en;
    bool optional {false};        // Text/Password 允许空值
    // 标记此字段为危险(不可逆)操作。专给 uninstall_inputs 用 — 删数据库 /
    // 删用户家目录等。UI 渲染:label 红字 + 警告前缀;start_execute 时,
    // 任何 danger 字段当前值视为"真"(Bool 类型为 "true",其它非空)就弹
    // ConfirmDialog 二次确认。install 流程的 inputs 不该用 danger,因为
    // 安装行为本身是建设性的,不存在"不可恢复"语义。
    bool danger {false};
};

struct DeployRecipe {
    std::string id;               // "openclaw" / "mysql" ... — 全局唯一
    std::string name_zh;
    std::string name_en;
    std::string description_zh;   // 一行描述,Sidebar 卡片显示
    std::string description_en;
    std::string category;         // "ai-agent" / "runtime" / "database"
    std::string version_label;    // "Node.js 24 LTS" 一类显示标签

    bool requires_sudo {true};
    // 支持的 distro id:["ubuntu","debian","rhel","centos","rocky","fedora","almalinux","amzn"]
    // 命中其一才允许部署;没命中弹"不支持的 distro"
    std::vector<std::string> supported_distros;
    // 互斥项:此 recipe 部署前先探测下面这些是否已装,装了就提示用户。
    std::vector<std::string> conflicts_with;
    // 依赖的 recipe id;Orchestrator 在跑 steps 之前先 verify 依赖的 verify
    // 是否通过,通不过自动级联跑依赖的 steps 再回来。仅一层深,不递归。
    std::vector<std::string> depends_on;

    std::vector<DeployInput> inputs;
    std::vector<DeployStep> preflight;     // 失败 → 阶段 1 准备就停
    std::vector<DeployStep> steps;         // 主流程
    std::vector<DeployStep> verify;        // 装完体检

    // 「已安装」探测命令 — 只判 *存在性*(不判版本)。会在 sidebar 卡片刚渲染
    // 时由 Session 跑一次,exit=0 视作已装,sidebar 按钮变成"卸载"。
    // 跨 distro 用 command_per_distro 选择;命令本身不写日志,失败兜底"未装"。
    // 缓存在 Session 上,部署 / 卸载成功后 invalidate 重新探测。
    std::vector<DeployStep> detect;        // 通常只一条命令

    // 卸载步骤(轻量) — 停服务 + 删二进制 / 包,**默认保留数据目录**。
    // UI 上必须先 ConfirmDialog 二次确认才进 wizard。
    std::vector<DeployStep> uninstall;
    // 卸载模式的可选项 — 通常是几个 Bool 表示"是否同时删除 X"。
    // 跟 inputs(install-only)分开,语义清晰:
    //   - 非空时,卸载流程也走 FillingForm 阶段让用户勾选
    //   - uninstall steps 用 when="input.<key>=true" 选择性执行
    //   - 任何 danger=true 字段被勾选 → start_execute 前弹二次 ConfirmDialog
    std::vector<DeployInput> uninstall_inputs;
    // 给用户看的"会保留什么"提示,zh/en。例:"数据库文件保留在 /var/lib/mysql"。
    // 空 → ConfirmDialog 只有标准"确定卸载?"。
    std::string uninstall_warn_zh;
    std::string uninstall_warn_en;

    // post_install_init:数据库类装完后弹的二级表单 — 收 root 密码等
    // 然后跑一段 stdin 注入命令初始化。Optional;空 → 阶段 5 直接显示完成。
    struct PostInstallInit {
        std::string title_zh;
        std::string title_en;
        std::vector<DeployInput> inputs;
        std::vector<DeployStep> steps;
    };
    std::optional<PostInstallInit> post_install_init;
};

// 全部内置 recipe 的工厂集合 — 由 recipes/*.cpp 各自 register 进来,
// catalog.cpp 启动时一次拉齐。
const std::vector<DeployRecipe>& all_recipes();

// 找一个 recipe;不存在返回 nullptr。给依赖级联用。
const DeployRecipe* find_recipe(std::string_view id);

}  // namespace jtcli::deploy
