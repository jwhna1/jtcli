#include "app/transfer_state.hpp"

#include <cstdio>
#include <future>
#include <thread>
#include <unordered_set>
#include <utility>

#include "app/i18n.hpp"
#include "app/log.hpp"
#include "app/name_conflict_dialog_state.hpp"
#include "app/session.hpp"
#include "app/ssh/session.hpp"

namespace jtcli {

namespace {

std::mutex g_mu {};
std::shared_ptr<TransferHandle> g_current {};
jtui::Signal<> g_signal {};

// Extract the leaf name from a path. Used to populate display_name for
// the progress chip — "/etc/hosts" → "hosts".
std::string leaf_of(const std::string& path) {
    if (path.empty()) return path;
    const auto slash = path.find_last_of("/\\");
    if (slash == std::string::npos) return path;
    if (slash + 1 >= path.size()) return path;
    return path.substr(slash + 1);
}

}  // namespace

std::shared_ptr<TransferHandle> TransferState::current() noexcept {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_current;
}

jtui::Signal<>& TransferState::on_changed() noexcept {
    return g_signal;
}

void TransferState::clear() {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_current) return;
        g_current.reset();
    }
    g_signal.emit();
}

bool TransferState::start_download(std::shared_ptr<Session> session,
                                     std::string remote_path,
                                     std::string local_path) {
    if (!session) return false;
    auto h = std::make_shared<TransferHandle>();
    h->kind = TransferHandle::Kind::Download;
    h->remote_path = remote_path;
    h->local_path = local_path;
    h->display_name = leaf_of(remote_path);

    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_current && g_current->status.load() == TransferHandle::Status::Running) {
            return false;  // single-slot — caller should wait or ignore
        }
        g_current = h;
    }
    g_signal.emit();

    // Detached worker — captures shared_ptrs so it can outlive the
    // owning Session if the user closes the tab mid-transfer (libssh2
    // calls inside SshSession will fail cleanly once teardown runs).
    std::thread worker([session, h]() {
        const bool ok = session->ssh().sftp_download(
            h->remote_path, h->local_path,
            [h](std::uint64_t done, std::uint64_t total) {
                h->transferred.store(done, std::memory_order_relaxed);
                h->total_bytes.store(total, std::memory_order_relaxed);
            });
        if (ok) {
            h->status.store(TransferHandle::Status::Done,
                            std::memory_order_release);
        } else {
            {
                std::lock_guard<std::mutex> lk(h->error_mu);
                h->error = "transfer failed";
            }
            h->status.store(TransferHandle::Status::Failed,
                            std::memory_order_release);
        }
        // NB: deliberately NOT emitting g_signal here. Signal slots run
        // synchronously on the emitting thread, and jtui::Signal isn't
        // thread-safe. The chip widget already polls atomic status in
        // its tick(); when it sees Done/Failed it auto-dismisses 2.5 s
        // later and calls TransferState::clear() (UI thread) which is
        // where the signal-driven unmount happens. Emitting from a
        // worker risks racing the UI thread on the slot vector.
    });
    worker.detach();
    return true;
}

bool TransferState::start_upload(std::shared_ptr<Session> session,
                                   std::string local_path,
                                   std::string remote_path) {
    if (!session) return false;
    auto h = std::make_shared<TransferHandle>();
    h->kind = TransferHandle::Kind::Upload;
    h->remote_path = remote_path;
    h->local_path = local_path;
    h->display_name = leaf_of(local_path);

    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_current && g_current->status.load() == TransferHandle::Status::Running) {
            return false;
        }
        g_current = h;
    }
    g_signal.emit();

    LOG_INFO(std::string{"upload start: "} + h->local_path
              + " -> " + h->remote_path);

    std::thread worker([session, h]() {
        LOG_INFO(std::string{"upload worker entered: "} + h->display_name);
        const bool ok = session->ssh().sftp_upload(
            h->local_path, h->remote_path,
            [h](std::uint64_t done, std::uint64_t total) {
                h->transferred.store(done, std::memory_order_relaxed);
                h->total_bytes.store(total, std::memory_order_relaxed);
            });
        char buf[64];
        std::snprintf(buf, sizeof(buf), "upload returned ok=%d transferred=%llu",
                      ok ? 1 : 0,
                      static_cast<unsigned long long>(
                          h->transferred.load(std::memory_order_relaxed)));
        LOG_INFO(buf);
        if (ok) {
            // Drop parent's cached listing so the next FileBrowser
            // rebuild reads the freshly-uploaded file. Captured Session
            // shared_ptr keeps it alive for the cache call.
            const auto slash = h->remote_path.find_last_of('/');
            const std::string parent = (slash == std::string::npos)
                ? std::string{"/"}
                : (slash == 0 ? std::string{"/"}
                              : h->remote_path.substr(0, slash));
            session->file_browser_clear_dir_cache(parent);
            h->status.store(TransferHandle::Status::Done,
                            std::memory_order_release);
        } else {
            {
                std::lock_guard<std::mutex> lk(h->error_mu);
                h->error = "transfer failed";
            }
            h->status.store(TransferHandle::Status::Failed,
                            std::memory_order_release);
        }
        LOG_INFO("upload worker exiting");
        // NB: deliberately NOT emitting g_signal here. Signal slots run
        // synchronously on the emitting thread, and jtui::Signal isn't
        // thread-safe. The chip widget already polls atomic status in
        // its tick(); when it sees Done/Failed it auto-dismisses 2.5 s
        // later and calls TransferState::clear() (UI thread) which is
        // where the signal-driven unmount happens. Emitting from a
        // worker risks racing the UI thread on the slot vector.
    });
    worker.detach();
    return true;
}

bool TransferState::start_batch_upload(std::shared_ptr<Session> session,
                                         std::vector<UploadItem> items,
                                         ConflictPolicy initial_policy) {
    if (!session || items.empty()) return false;
    auto h = std::make_shared<TransferHandle>();
    h->kind = TransferHandle::Kind::BatchUpload;
    h->batch_total.store(items.size(), std::memory_order_relaxed);
    h->batch_current_idx.store(0, std::memory_order_relaxed);
    // chip 启动那帧还没切到第一个文件,先放个占位 leaf 给视觉。
    {
        std::lock_guard<std::mutex> lk(h->batch_name_mu);
        h->batch_current_name = leaf_of(items.front().local_path);
    }

    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_current && g_current->status.load() == TransferHandle::Status::Running) {
            return false;
        }
        g_current = h;
    }
    g_signal.emit();

    LOG_INFO(std::string{"batch_upload start: items="}
              + std::to_string(items.size()));

    std::thread worker([session, h,
                          items = std::move(items),
                          policy_init = initial_policy]() mutable {
        ConflictPolicy policy = policy_init;
        std::size_t failures = 0;
        bool user_cancelled = false;
        // 记录所有 batch 触及的远端父目录,完事后一次性 clear cache,让
        // FileBrowser 下次 tick 重新拉(避免分散 clear 各父目录的开销)。
        std::unordered_set<std::string> parents_to_clear;

        auto record_parent = [&parents_to_clear](const std::string& p) {
            const auto slash = p.find_last_of('/');
            if (slash == std::string::npos) return;
            const std::string parent = (slash == 0)
                ? std::string{"/"} : p.substr(0, slash);
            parents_to_clear.insert(parent);
        };

        for (std::size_t i = 0; i < items.size(); ++i) {
            if (user_cancelled) break;
            const UploadItem& item = items[i];

            h->batch_current_idx.store(i + 1, std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> lk(h->batch_name_mu);
                h->batch_current_name = leaf_of(item.local_path);
            }
            // 每个 item 重置 transferred/total — chip 显示的是当前文件进度,
            // 不是整批累计。整批进度看 (idx/total) 离散计数。
            h->transferred.store(0, std::memory_order_relaxed);
            h->total_bytes.store(0, std::memory_order_relaxed);

            if (item.is_dir) {
                // 目录:存在就跳过 mkdir(不弹冲突 — 目录"冲突"语义上是
                // benign 的,UI 不打扰用户)。不存在就 sftp_mkdir。
                if (!session->ssh().sftp_path_exists(item.remote_path)) {
                    if (!session->ssh().sftp_mkdir(item.remote_path, 0755)) {
                        // 父目录可能也不在 — 给 worker 一个机会建链。简单
                        // 做法:再 sftp_path_exists 一次看是不是其它路径
                        // 抢先建好了(race);否则记一次失败,继续后面 items
                        // (一个目录失败不应整批 abort)。
                        if (!session->ssh().sftp_path_exists(item.remote_path)) {
                            ++failures;
                            LOG_ERROR(std::string{"batch_upload mkdir failed: "}
                                       + item.remote_path);
                        }
                    }
                }
                record_parent(item.remote_path);
                continue;
            }

            // 文件:先检测冲突
            bool do_upload = true;
            if (session->ssh().sftp_path_exists(item.remote_path)) {
                NameConflictDialogState::Choice choice =
                    NameConflictDialogState::Choice::Overwrite;
                if (policy == ConflictPolicy::OverwriteAll) {
                    choice = NameConflictDialogState::Choice::Overwrite;
                } else if (policy == ConflictPolicy::SkipAll) {
                    choice = NameConflictDialogState::Choice::Skip;
                } else {
                    // Ask — promise / future 同步等 UI 线程弹窗回执。worker
                    // 阻塞期间 SSH 副 transport 自然空闲,不饿主连接。
                    auto* app = jtui::Application::instance();
                    if (app == nullptr) {
                        // 没法弹窗,保守起见跳过本次,记 skip。
                        h->batch_skipped.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }
                    std::promise<NameConflictDialogState::Choice> prom;
                    auto fut = prom.get_future();
                    // tr() 在 worker thread 调读 const map,locale 不在 batch
                    // 期间切换是约定(批传持续秒级 / 分钟级,人不会同时切语言)。
                    std::string title = tr("dialog.conflict.title");
                    std::string msg = tr("dialog.conflict.message_prefix")
                        + item.remote_path
                        + tr("dialog.conflict.message_suffix");
                    std::string l_ow = tr("dialog.conflict.overwrite");
                    std::string l_sk = tr("dialog.conflict.skip");
                    std::string l_owa = tr("dialog.conflict.overwrite_all");
                    std::string l_ska = tr("dialog.conflict.skip_all");
                    std::string l_cn = tr("dialog.cancel");
                    // promise_ptr by value — 指向 worker 栈上的 prom,worker
                    // fut.wait() 期间栈对象活着;callback 完成后 worker 才
                    // 继续 → prom 一直有效。
                    auto* prom_ptr = &prom;
                    app->post([prom_ptr,
                                title = std::move(title),
                                msg = std::move(msg),
                                l_ow = std::move(l_ow),
                                l_sk = std::move(l_sk),
                                l_owa = std::move(l_owa),
                                l_ska = std::move(l_ska),
                                l_cn = std::move(l_cn)]() mutable {
                        NameConflictDialogState::open(
                            std::move(title), std::move(msg),
                            std::move(l_ow), std::move(l_sk),
                            std::move(l_owa), std::move(l_ska),
                            std::move(l_cn),
                            [prom_ptr](NameConflictDialogState::Choice c) {
                                prom_ptr->set_value(c);
                            });
                    });
                    choice = fut.get();  // 阻塞 worker
                }

                switch (choice) {
                case NameConflictDialogState::Choice::Overwrite:
                    do_upload = true;
                    break;
                case NameConflictDialogState::Choice::Skip:
                    do_upload = false;
                    h->batch_skipped.fetch_add(1, std::memory_order_relaxed);
                    break;
                case NameConflictDialogState::Choice::OverwriteAll:
                    do_upload = true;
                    policy = ConflictPolicy::OverwriteAll;
                    break;
                case NameConflictDialogState::Choice::SkipAll:
                    do_upload = false;
                    policy = ConflictPolicy::SkipAll;
                    h->batch_skipped.fetch_add(1, std::memory_order_relaxed);
                    break;
                case NameConflictDialogState::Choice::Cancel:
                    user_cancelled = true;
                    do_upload = false;
                    break;
                }
            }

            if (!do_upload) continue;

            const bool ok = session->ssh().sftp_upload(
                item.local_path, item.remote_path,
                [h](std::uint64_t done, std::uint64_t total) {
                    h->transferred.store(done, std::memory_order_relaxed);
                    h->total_bytes.store(total, std::memory_order_relaxed);
                });
            if (!ok) {
                ++failures;
                LOG_ERROR(std::string{"batch_upload sftp_upload failed: "}
                           + item.local_path);
            }
            record_parent(item.remote_path);
        }

        // 整批后 cache 清理 — 跨多个父目录一次性 clear,FileBrowser tick
        // 见 dir_gen 变化重新拉。
        for (const auto& p : parents_to_clear) {
            session->file_browser_clear_dir_cache(p);
        }

        if (user_cancelled || failures > 0) {
            {
                std::lock_guard<std::mutex> lk(h->error_mu);
                h->error = user_cancelled
                    ? std::string{"user cancelled"}
                    : (std::string{"failures="} + std::to_string(failures));
            }
            h->status.store(TransferHandle::Status::Failed,
                             std::memory_order_release);
        } else {
            h->status.store(TransferHandle::Status::Done,
                             std::memory_order_release);
        }
        LOG_INFO(std::string{"batch_upload worker exit: failures="}
                  + std::to_string(failures)
                  + " cancelled=" + (user_cancelled ? "1" : "0")
                  + " skipped=" + std::to_string(
                      h->batch_skipped.load(std::memory_order_relaxed)));
        // 不 emit g_signal,跟其它 worker 一致 — chip 自己 poll 状态。
    });
    worker.detach();
    return true;
}

bool TransferState::start_pack_download(std::shared_ptr<Session> session,
                                          std::string remote_path,
                                          std::string local_path) {
    if (!session) return false;
    auto h = std::make_shared<TransferHandle>();
    h->kind = TransferHandle::Kind::PackDownload;
    h->remote_path = remote_path;
    h->local_path = local_path;
    // 显示名带 .tar.gz 后缀,让用户知道是打包下载。
    h->display_name = leaf_of(remote_path) + ".tar.gz";

    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_current && g_current->status.load() == TransferHandle::Status::Running) {
            return false;
        }
        g_current = h;
    }
    g_signal.emit();

    std::thread worker([session, h]() {
        const bool ok = session->ssh().pack_download(
            h->remote_path, h->local_path,
            [h](std::uint64_t done, std::uint64_t total) {
                h->transferred.store(done, std::memory_order_relaxed);
                h->total_bytes.store(total, std::memory_order_relaxed);
            });
        if (ok) {
            h->status.store(TransferHandle::Status::Done,
                            std::memory_order_release);
        } else {
            {
                std::lock_guard<std::mutex> lk(h->error_mu);
                h->error = "pack download failed";
            }
            h->status.store(TransferHandle::Status::Failed,
                            std::memory_order_release);
        }
    });
    worker.detach();
    return true;
}

}  // namespace jtcli
