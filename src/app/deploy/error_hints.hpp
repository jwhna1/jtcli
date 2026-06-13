#pragma once

// 部署失败时的错误诊断 — 扫描 stdout/stderr 的关键特征,返回对应的
// i18n hint key,UI 在 Failed summary 下方渲染翻译后文本。让用户不用
// 翻日志就知道大致原因 + 建议命令。
//
// Author: 曾能混 <jwhna1@gmail.com>
//
// 设计:纯 header,inline 函数,无副作用。匹配规则按"特征强度 + 可操作性"
// 排序,优先返回最具体的 hint。匹配不到返回 ""(UI 此时不画 hint 行,
// 让出空间给 step list)。
//
// 特征覆盖范围(2026-05-12):
//   fsync_eio   — dpkg fsync 失败 / Input/output error,远端磁盘抖动
//   apt_lists   — /var/lib/apt/lists 文件损坏读不出
//   dpkg_lock   — 锁被占用(unattended-upgrades 等)
//   dpkg_state  — dpkg 中断 / Sub-process error / unmet deps
//   disk_full   — No space left
//   dns_fail    — 名字解析失败
//   curl_fail   — 网络下载失败
// 没识别到的失败仍由通用"失败请查日志"承担。

#include <string_view>

namespace jtcli::deploy {

inline const char* infer_error_hint_key(std::string_view stderr_buf,
                                          std::string_view stdout_buf) {
    auto has = [&](std::string_view needle) -> bool {
        return stderr_buf.find(needle) != std::string_view::npos
            || stdout_buf.find(needle) != std::string_view::npos;
    };

    // 1) fsync EIO — 最强信号,直接拍板(VPS 磁盘抖动 / 虚拟磁盘故障)。
    //    特征同时含 "Input/output error" 和 "fsync"/"dpkg" 才算,避免
    //    跟普通的 "I/O error" 网络读写误判。
    if (has("Input/output error")
        && (has("fsync") || has("/var/lib/dpkg"))) {
        return "deploy.error_hint.fsync_eio";
    }

    // 2) apt 列表文件损坏 — 通常是上次 EIO 写坏 InRelease 留下的残留。
    if (has("Could not read from /var/lib/apt/lists/")
        || has("The package lists or status file could not be parsed or opened")) {
        return "deploy.error_hint.apt_lists";
    }

    // 3) dpkg / apt 锁被占用 — 后台 unattended-upgrades 等任务。
    if (has("Could not get lock /var/lib/dpkg/lock")
        || has("Could not get lock /var/lib/apt/lists/lock")
        || has("Unable to acquire the dpkg frontend lock")) {
        return "deploy.error_hint.dpkg_lock";
    }

    // 4) 磁盘空间满 — 区分于 fsync EIO,前者是 ENOSPC 明确报错。
    if (has("No space left on device") || has("disk full")) {
        return "deploy.error_hint.disk_full";
    }

    // 5) DNS 解析失败 — 远端网络 / 代理问题。
    if (has("Temporary failure resolving")
        || has("Could not resolve host")
        || has("Name or service not known")) {
        return "deploy.error_hint.dns_fail";
    }

    // 6) curl 下载失败 — NodeSource setup / uv installer 等网络步骤常见。
    if (has("curl: (")
        || has("Failed to connect to")
        || has("Could not connect to server")) {
        return "deploy.error_hint.curl_fail";
    }

    // 7) dpkg 状态残留 — 兜底匹配 (Sub-process 错误,通常前面几条更精确
    //    的特征都不命中时才会到这里)。
    if (has("dpkg was interrupted")
        || has("Sub-process /usr/bin/dpkg returned an error code")
        || has("unmet dependencies")) {
        return "deploy.error_hint.dpkg_state";
    }

    return "";
}

}  // namespace jtcli::deploy
