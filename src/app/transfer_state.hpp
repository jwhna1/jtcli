#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "jtui/jtui.hpp"

namespace jtcli {

class Session;

// 批量上传中单个条目。is_dir 时 worker 仅 sftp_mkdir 不走 sftp_upload
// (含空目录,这是 P1 的设计决定 — 保结构完整)。local_path / remote_path
// 都是绝对 UTF-8 路径,FileBrowser 拖入后展开 std::filesystem::recursive_
// directory_iterator 一次性算好交给 worker。
struct UploadItem {
    std::string local_path;
    std::string remote_path;
    bool is_dir {false};
};

// 同名冲突的初始策略。Ask 时每次冲突都弹 NameConflictDialog;OverwriteAll /
// SkipAll 跳过弹窗一路到底。worker 内部还会动态升级 policy:用户在弹窗里
// 点"全部覆盖" → worker 把 policy 改成 OverwriteAll,后续冲突自动覆盖不再
// 弹窗。
enum class ConflictPolicy : std::uint8_t {
    Ask,
    OverwriteAll,
    SkipAll,
};

// One in-flight (or just-finished) SFTP transfer. The worker thread
// holds a shared_ptr so it stays alive even if TransferState::clear() is
// called while it's mid-flight; the UI thread polls the atomic fields
// each tick to render progress.
//
// This is intentionally a single-transfer-at-a-time model. Multiple
// concurrent transfers serialise on the same SshSession::resource_mu
// anyway (one channel, one mutex — see §3.6) so a queue would only add
// UI complexity without throughput.
struct TransferHandle {
    enum class Kind { Download, Upload, PackDownload, BatchUpload };
    enum class Status { Running, Done, Failed };

    Kind kind {Kind::Download};
    std::string remote_path;
    std::string local_path;
    std::string display_name;  // leaf name shown in the progress chip

    std::atomic<std::uint64_t> total_bytes {0};
    std::atomic<std::uint64_t> transferred {0};
    std::atomic<Status> status {Status::Running};

    // Set under error_mu before status flips to Failed. UI reads under
    // the same mutex so it doesn't see a partial string.
    mutable std::mutex error_mu;
    std::string error;

    // 仅 BatchUpload 用。已开始的第几个 item(1-based,0 = 尚未开始)+ 总
    // item 数(含目录;读条件式弹的统计也用这个分母)。current_name 是
    // 当前传输文件的 leaf,worker 切下一个 item 时改写一次,需要锁保护
    // (UI 渲染 chip 每帧读)。
    std::atomic<std::size_t> batch_current_idx {0};
    std::atomic<std::size_t> batch_total {0};
    std::atomic<std::size_t> batch_skipped {0};   // 用户选 Skip 累计
    mutable std::mutex batch_name_mu;
    std::string batch_current_name;

    // Worker is detached on construction (see start_*). We don't join —
    // the worker captures shared_ptr<TransferHandle> + shared_ptr<Session>
    // and outlives the handle's owner if necessary. After Done/Failed
    // the worker exits and its shared_ptr ref drops; the handle dies
    // when TransferState::clear() drops its ref too.
};

// Process-wide state holding zero or one in-flight transfer + a signal
// that fires on start / completion / clear so a window rebuild can mount
// or unmount the TransferOverlay widget.
class TransferState {
public:
    [[nodiscard]] static std::shared_ptr<TransferHandle> current() noexcept;

    // Kicks off an SFTP download on a worker thread. Returns false if a
    // transfer is already in flight (single-slot model). On success the
    // current handle is set, the worker is started, and on_changed
    // emits so the UI mounts the overlay.
    static bool start_download(std::shared_ptr<Session> session,
                                std::string remote_path,
                                std::string local_path);

    static bool start_upload(std::shared_ptr<Session> session,
                              std::string local_path,
                              std::string remote_path);

    // 「打包传输」: 远端 tar czf - <remote> 流式写本地 .tar.gz。同 download
    // 单 slot 模型。total 未知 → 进度只显示已传字节,不显示百分比。
    static bool start_pack_download(std::shared_ptr<Session> session,
                                      std::string remote_path,
                                      std::string local_path);

    // 批量上传(系统拖放进 FileBrowser 触发)。items 已展开:每个 UploadItem
    // 要么是要上传的文件,要么是要先 sftp_mkdir 的目录(含空目录)。
    // initial_policy:
    //   - Ask          → 每次远端已存在都弹 NameConflictDialog,promise 同步等
    //   - OverwriteAll → 始终覆盖,不弹
    //   - SkipAll      → 始终跳过(目录已存在仍按"已存在"略过 mkdir,文件不传)
    // worker 内部按用户在弹窗里点的 "全部覆盖" / "全部跳过" 动态升级 policy,
    // 之后该批次内不再弹窗。"取消"按钮 / Esc 让 worker 立即 abort 剩余 items
    // (已传完的不撤,SFTP 没事务)。
    //
    // 单 slot 模型同上:已有 transfer 在跑直接返回 false,FileBrowser 调用方
    // 应弹 toast 提示"请等当前传输完成"。
    static bool start_batch_upload(std::shared_ptr<Session> session,
                                     std::vector<UploadItem> items,
                                     ConflictPolicy initial_policy
                                         = ConflictPolicy::Ask);

    // Drop the current handle (typically after the user dismisses a
    // completed/failed transfer). No-op if no current handle. Triggers
    // on_changed so the overlay unmounts.
    static void clear();

    [[nodiscard]] static jtui::Signal<>& on_changed() noexcept;

    TransferState() = delete;
};

}  // namespace jtcli
