#include "jtui/jtui.hpp"

#include <atomic>
#include <memory>

#if defined(_WIN32)
// NOMINMAX before windows.h so the `max` / `min` function-style macros
// don't clobber std::max / std::min later in this TU. Headers we include
// further down (context_menu, etc.) call std::max(a, b) and would
// otherwise bind to the macro and fail to compile under MSVC.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "app/clipboard.hpp"
#include "app/confirm_dialog_state.hpp"
#include "app/name_conflict_dialog_state.hpp"
#include "app/connection_store.hpp"
#include "app/proxy_store.hpp"
#include "app/crash_handler.hpp"
#include "app/auto_upload.hpp"
#include "app/dialogs/new_connection_dialog.hpp"
#include "app/proxy_edit_dialog_state.hpp"
#include "app/default_open_mode.hpp"
#include "app/native/file_watcher.hpp"
#include "app/i18n.hpp"
#include "app/main_window.hpp"
#include "app/opened_sessions.hpp"
#include "app/settings.hpp"
#include "app/system_monitor.hpp"
#include "app/workspace_layout.hpp"
#include "app/context_menu_state.hpp"
#include "app/about_dialog_state.hpp"
#include "app/settings_dialog_state.hpp"
#include "app/deploy_catalog_state.hpp"
#include "app/deploy_state.hpp"
#include "app/editor_state.hpp"
#include "app/host_key_dialog_state.hpp"
#include "app/permission_dialog_state.hpp"
#include "app/prompt_dialog_state.hpp"
#include "app/transfer_state.hpp"
#include "app/toast_state.hpp"
#include "app/log.hpp"
#include "app/terminal_find_state.hpp"
#include "app/tray_icon.hpp"
#include "app/widgets/editor_view.hpp"

namespace {

constexpr float kWindowWidth = 1440.0F;
constexpr float kWindowHeight = 900.0F;

#if defined(_WIN32)
// 给应用主线程上的所有 jtUI 窗口塞 HICON,让任务栏 / Alt+Tab 显示正确
// 图标。资源 id=1 = jtcli.rc 里的 IDI_APPICON。
//
// 关键:WS_POPUP frameless 窗口下,任务栏 / Alt+Tab 取图标的优先级是
//   1. WNDCLASSEX::hIconSm / hIcon (类级别)
//   2. SendMessage(WM_SETICON, ICON_SMALL/BIG)
// jtUI 的 WNDCLASS 两个 hIcon 都是 nullptr,Windows 会回退到 IDI_APPLICATION
// 系统默认图(就是用户截图里那个白纸蓝条 Explorer 占位)。仅 WM_SETICON
// 在 WS_POPUP 上 Win10/11 任务栏 GroupBy 经常忽略 — 必须把图钉到
// WNDCLASS 上才稳。SetClassLongPtrW(GCLP_HICON*) 等价于 retroactively
// 修类的 hIcon,所有该类的窗口都立刻生效。
BOOL CALLBACK jtcli_apply_icon(HWND hwnd, LPARAM lparam) {
    wchar_t cls[64] = {};
    GetClassNameW(hwnd, cls, 64);
    if (wcscmp(cls, L"jtUI.Window") != 0) return TRUE;

    const HICON* icons = reinterpret_cast<const HICON*>(lparam);
    if (icons[0] != nullptr) {
        SetClassLongPtrW(hwnd, GCLP_HICON,
                          reinterpret_cast<LONG_PTR>(icons[0]));
        SendMessageW(hwnd, WM_SETICON, ICON_BIG,
                      reinterpret_cast<LPARAM>(icons[0]));
    }
    if (icons[1] != nullptr) {
        SetClassLongPtrW(hwnd, GCLP_HICONSM,
                          reinterpret_cast<LONG_PTR>(icons[1]));
        SendMessageW(hwnd, WM_SETICON, ICON_SMALL,
                      reinterpret_cast<LPARAM>(icons[1]));
    }
    return TRUE;
}

void jtcli_set_window_icons() {
    HMODULE mod = GetModuleHandleW(nullptr);
    // big 走 SM_CXICON (32px, Alt+Tab / 任务栏分组缩略图),
    // small 走 SM_CXSMICON (16px, 任务栏窗口缩略图角标 / 标题栏)。
    // LoadImage 直接拿对应尺寸,Win 内部不再降采样。
    HICON icons[2] = {};
    icons[0] = reinterpret_cast<HICON>(LoadImageW(
        mod, MAKEINTRESOURCEW(1), IMAGE_ICON,
        GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON),
        LR_DEFAULTCOLOR | LR_SHARED));
    icons[1] = reinterpret_cast<HICON>(LoadImageW(
        mod, MAKEINTRESOURCEW(1), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
        LR_DEFAULTCOLOR | LR_SHARED));
    EnumThreadWindows(GetCurrentThreadId(), jtcli_apply_icon,
                       reinterpret_cast<LPARAM>(icons));
    // LR_SHARED 让 Win 自己缓存 / 释放 — 不调 DestroyIcon。
}

// (Crash handling has moved to app/crash_handler.cpp — SEH / SIGABRT /
// terminate / CRT invalid-param 全套现在统一从那里挂钩,触发时落地
// .dmp + 符号化栈到日志。)
#endif

int run_jtcli() {
    jtcli::log_init();
    LOG_INFO("jtcli starting");
    // 装崩溃捕获 — SEH / abort / terminate / CRT invalid-param 任一触发
    // 都落 .dmp + 符号化栈到 <config_dir>/logs/。必须在 log_init 之后调,
    // 否则栈写不进文件。
    jtcli::install_crash_handlers();

    const jtcli::Settings persisted = jtcli::load_settings();
    jtui::theme::Theme::set(persisted.theme);
    jtcli::LocaleManager::set(persisted.locale);
    jtcli::DefaultOpenModeManager::set(persisted.default_open_mode);
    jtcli::AutoUploadManager::set(persisted.auto_upload_after_save);
    jtcli::ConnectionStore::load();
    jtcli::ProxyStore::load();

    jtui::Application app;
    jtcli::OpenedSessions::attach(app);

    // 注入 jtUI TextInput 的剪贴板 writer 与右键 handler。jtUI 框架自身
    // 不引 Win32,所有平台依赖留在 jtcli。一次性注入,生命周期与 Application
    // 同长 —— 进程级 static,不要后续切换。
    //
    // 设计要点:
    //   - Ctrl+C 在 TextInput::on_event 内处理(非全局 shortcut)—— 全局
    //     shortcut 会吞掉事件,破坏终端 Ctrl+C 的 SIGINT 语义。
    //   - 密码字段拒绝复制(明文外泄风险),由 TextInput 端 + 这边 can_copy
    //     双重把关。
    //   - 右键菜单 snapshot 选区文本进 lambda by value,菜单关闭前对话框
    //     rebuild 会销毁 TextInput,持引用就 dangle 同 §3.11。
    jtui::TextInput::set_clipboard_writer(
        [](const std::string& text) { jtcli::write_clipboard_text(text); });

    jtui::TextInput::set_right_click_handler(
        [](jtui::TextInput& ti, jtui::PointF p) {
            const bool can_copy = ti.has_selection() && !ti.password();
            std::string snapshot = can_copy ? ti.selected_text() : std::string{};

            std::vector<jtcli::MenuItem> items;
            items.push_back(jtcli::MenuItem{
                jtcli::tr("menu.copy"), {},
                [snapshot]() {
                    if (!snapshot.empty()) jtcli::write_clipboard_text(snapshot);
                },
                can_copy, false});

            // 粘贴 — 不 capture TextInput& (菜单关闭前主窗 rebuild 会销毁
            // widget,见 §3.11)。callback 触发时通过 Application 找当前
            // focused TextInput,把剪贴板内容塞进去。过滤换行/Tab 跟 Ctrl+V
            // 全局 shortcut 同款。密码字段也允许粘贴(用户从密码管理器复制
            // 进来是合理场景;复制出去才禁,见 can_copy)。
            items.push_back(jtcli::MenuItem{
                jtcli::tr("menu.paste"), {},
                []() {
                    auto* app = jtui::Application::instance();
                    if (app == nullptr || app->windows().empty()) return;
                    const auto& win = app->windows().front();
                    if (win == nullptr || win->content() == nullptr) return;
                    // 递归找 focused widget。菜单关闭后焦点会回到弹菜单
                    // 时的 widget(jtUI 焦点跟键盘绑定,不受 ContextMenu
                    // 影响)。找不到就静默 no-op,不弹错误。
                    struct Walker {
                        jtui::Widget* result{nullptr};
                        void operator()(jtui::Widget* w) {
                            if (result != nullptr || w == nullptr) return;
                            if (w->focused()) { result = w; return; }
                            for (const auto& child : w->children()) {
                                if (auto* cw = dynamic_cast<jtui::Widget*>(child.get())) {
                                    (*this)(cw);
                                    if (result != nullptr) return;
                                }
                            }
                        }
                    };
                    Walker walker;
                    walker(win->content());
                    if (walker.result == nullptr) return;
                    if (walker.result->type_name() != "TextInput") return;
                    auto* target = static_cast<jtui::TextInput*>(walker.result);
                    const std::string text = jtcli::read_clipboard_text();
                    for (char ch : text) {
                        if (ch == '\r' || ch == '\n' || ch == '\t') continue;
                        target->append_char(ch);
                    }
                },
                true, false});

            jtcli::ContextMenuState::open(p, std::move(items));
        });

    jtui::WindowOptions options{};
    options.title = "JTcli";
    options.frameless = true;
    options.size = {kWindowWidth, kWindowHeight};
    options.center_on_screen = true;
    jtui::Window& window = app.create_window(options);

#if defined(_WIN32)
    // create_window 只入队 Window 对象,真正的 HWND 是 app.run() 进消息
    // 泵后第一帧 tick 时由 jtUI 调 CreateWindowExW 才出来。所以图标注入
    // 和系统托盘初始化都必须 post 进 application 队列,run() 内
    // drain_pending_callbacks 时执行 — 那时 EnumThreadWindows 才能枚举
    // 到我们的 jtUI.Window,Shell_NotifyIcon 也才有合法 owner HWND。
    app.post([]() {
        jtcli_set_window_icons();
        jtcli::init_tray_icon();
    });
#endif

    // The widget tree is built procedurally with absolute coords (no
    // dynamic layout), so any window resize requires a full rebuild at
    // the new dimensions. We track the latest known size and let signals
    // / WM_SIZE both rebuild against it.
    auto current_size = std::make_shared<jtui::SizeF>(
        jtui::SizeF{kWindowWidth, kWindowHeight});

    window.set_content(jtcli::build_main_window(
        current_size->width, current_size->height));

    auto* app_ptr = &app;
    auto* window_ptr = &window;

    // 关闭确认 — 有活跃 SSH session 时弹 ConfirmDialog 二次确认,避免误触
    // 关窗丢失正在跑的连接。无连接(全是 empty landing tab)则直接放行关闭。
    //
    // 重入语义:返回 false 阻止本次 WM_CLOSE;ConfirmDialog OK 回调里调
    // window.confirm_close() 设 force flag,然后 window.request_close()
    // 重触发 WM_CLOSE — handler 看见 force consume 后 return true 放行。
    //
    // callback 必须 capture by value(§3.11/§3.15)— window_ptr 是 raw
    // pointer 但 Window 生命周期 = 整个程序,本质安全。
    window.set_close_handler([window_ptr]() -> bool {
        int active = 0;
        for (const auto& tab : jtcli::OpenedSessions::tabs()) {
            if (tab.session != nullptr) ++active;
        }
        if (active == 0) return true;  // 无连接,直接关

        std::string msg = (active > 1)
            ? jtcli::tr("app.close_confirm.message_with_sessions")
            : jtcli::tr("app.close_confirm.message_single");
        if (active > 1) {
            const std::size_t pos = msg.find("{n}");
            if (pos != std::string::npos) {
                msg.replace(pos, 3, std::to_string(active));
            }
        }
        jtcli::ConfirmDialogState::open(
            jtcli::tr("app.close_confirm.title"),
            std::move(msg),
            jtcli::tr("app.close_confirm.yes"),
            jtcli::tr("app.close_confirm.cancel"),
            /*dangerous=*/false,
            [window_ptr]() {
                window_ptr->confirm_close();
                window_ptr->request_close();
            });
        return false;  // 本次 WM_CLOSE 拒绝,等 confirm 回路
    });

    // set_content() destroys the existing widget tree, including whichever
    // Button/Dropdown is currently dispatching the click that triggered this
    // signal — calling it inline UAFs (see Application::post comments). Defer
    // the rebuild until the event-dispatch stack has unwound.
    //
    // **Coalescing**(2026-05-18):连接发起 / 远端状态切换瞬间,多个 state 源
    // (NewConnectionDialog / ConnectionStore / OpenedSessions / Toast / SSH
    // on_state_changed ...)同时 emit on_changed 各 emit 一次 rebuild,
    // message pump 串联 N 次 set_content,UI 线程被全树重建 hold ~50-200ms
    // 用户感知为「连接好那一瞬卡顿」。这里用一个 atomic flag 把同帧内的
    // 多次请求 coalesce 到一次实际 set_content (trailing-edge):第一次
    // 调用 set true 拿到旧值 false → post 一次任务;后续调用拿到 true →
    // 直接返回。任务执行入口先 store(false),给 set_content 期间又发起的
    // 新 rebuild 留窗口排下一次。set_content 是同步占 UI 线程,期间不会有
    // 别的代码触发 rebuild,所以 trailing-edge 已足够。
    auto rebuild_pending = std::make_shared<std::atomic<bool>>(false);
    auto rebuild = [app_ptr, window_ptr, current_size, rebuild_pending]() {
        if (rebuild_pending->exchange(true)) return;  // 已 pending,合并掉
        app_ptr->post([window_ptr, current_size, rebuild_pending]() {
            rebuild_pending->store(false);
            window_ptr->set_content(jtcli::build_main_window(
                current_size->width, current_size->height));
        });
    };

    // WM_SIZE fires this signal — record the new logical size and rebuild
    // against it so the widget tree fills maximized / dragged windows
    // instead of staying pinned at the initial 1440×900.
    window.on_resized().connect([rebuild, current_size](jtui::SizeF s) {
        if (s.width <= 0.0F || s.height <= 0.0F) return;
        if (s.width == current_size->width && s.height == current_size->height) {
            // 重复 WM_SIZE 在状态切换时常见,不当 bug
            return;
        }
        *current_size = s;
        rebuild();
    });

    jtui::theme::Theme::on_changed().connect([rebuild](jtui::theme::ThemeMode mode) {
        jtcli::save_settings({mode, jtcli::LocaleManager::current(),
                              jtcli::DefaultOpenModeManager::current(),
                              jtcli::AutoUploadManager::current()});
        rebuild();
    });

    jtcli::LocaleManager::on_changed().connect([rebuild](jtcli::Locale loc) {
        jtcli::save_settings({jtui::theme::Theme::mode(), loc,
                              jtcli::DefaultOpenModeManager::current(),
                              jtcli::AutoUploadManager::current()});
        rebuild();
    });

    // 双击默认打开方式切换:持久化 + rebuild。rebuild 是因为 SettingsDialog
    // 当模态打开时 segmented 按钮的 active 染色需要立刻跟手;FileBrowser
    // 不依赖这个值渲染所以 rebuild 对它无负担(jtui_rebuild_coalescing 兜底)。
    jtcli::DefaultOpenModeManager::on_changed().connect(
        [rebuild](jtcli::DefaultOpenMode mode) {
            jtcli::save_settings({jtui::theme::Theme::mode(),
                                  jtcli::LocaleManager::current(), mode,
                                  jtcli::AutoUploadManager::current()});
            rebuild();
        });

    // 自动回传开关切换:持久化 + rebuild,理由同上 — SettingsDialog 的
    // 段位 active state 实时跟手。FileWatcher 每轮 tick 现读 current(),
    // 不依赖 rebuild。
    jtcli::AutoUploadManager::on_changed().connect(
        [rebuild](bool enabled) {
            jtcli::save_settings({jtui::theme::Theme::mode(),
                                  jtcli::LocaleManager::current(),
                                  jtcli::DefaultOpenModeManager::current(),
                                  enabled});
            rebuild();
        });

    jtcli::ConnectionStore::on_changed().connect([rebuild]() {
        rebuild();
    });

    jtcli::NewConnectionDialogState::on_changed().connect([rebuild]() {
        rebuild();
    });

    // 代理子对话框 open/close + ProxyStore 增删都要 rebuild — ProxyTable
    // 自绘 paint 实时读 ProxyStore::all(),但 widget 树不动就只 mark_dirty
    // 还不够 (代理表格自己 rebuild 不会被外部触发)。统一走 rebuild 简单。
    jtcli::ProxyEditDialogState::on_changed().connect([rebuild]() {
        rebuild();
    });
    jtcli::ProxyStore::on_changed().connect([rebuild]() {
        rebuild();
    });

    // Walks the tree under `root` and returns the first widget whose
    // type_name() matches `want`. Used after an overlay (right-click menu
    // / find bar) closes to find the freshly-rebuilt TerminalView so we
    // can hand focus back — without it the user has to click the terminal
    // again to type after pasting via context menu, which is the opposite
    // of the CLI convention "paste keeps you typing".
    auto find_widget_by_type =
        [](jtui::Widget* root, std::string_view want) -> jtui::Widget* {
        if (root == nullptr) return nullptr;
        struct Walker {
            jtui::Widget* result {nullptr};
            std::string_view want;
            void operator()(jtui::Widget* w) {
                if (result != nullptr || w == nullptr) return;
                if (w->type_name() == want) { result = w; return; }
                for (const auto& child : w->children()) {
                    if (auto* cw = dynamic_cast<jtui::Widget*>(child.get())) {
                        (*this)(cw);
                        if (result != nullptr) return;
                    }
                }
            }
        };
        Walker walker;
        walker.want = want;
        walker(root);
        return walker.result;
    };

    // After an overlay close-rebuild settles, snap focus back to the
    // active TerminalView so the user can resume typing without an extra
    // click. Posted (not called inline) so it runs AFTER the rebuild's
    // own posted set_content task has mounted the new widget tree —
    // pending_callbacks_ drains FIFO, so this hops in right behind it.
    auto refocus_terminal_after_rebuild =
        [app_ptr, window_ptr, find_widget_by_type]() {
            app_ptr->post([window_ptr, find_widget_by_type]() {
                if (auto* term = find_widget_by_type(
                        window_ptr->content(), "TerminalView");
                    term != nullptr) {
                    window_ptr->set_focused_widget(term);
                }
            });
        };

    jtcli::ContextMenuState::on_changed().connect(
        [rebuild, refocus_terminal_after_rebuild]() {
            rebuild();
            // Only on close: when opening the menu, focus null is fine
            // (mouse-driven, no typing) and stealing focus to terminal
            // mid-open could fight a click in flight. On close we always
            // want focus back on the terminal regardless of which item
            // was clicked (paste / copy / zoom / clear all benefit).
            if (!jtcli::ContextMenuState::is_open()) {
                refocus_terminal_after_rebuild();
            }
        });

    // Find-bar mount/unmount is the only state change that needs a window
    // rebuild (so the FindBar widget tree appears/disappears). Query /
    // case / current-match changes inside the open bar are handled via
    // generation polling in TerminalView::tick + FindBar::tick — they
    // only mark Paint dirty, never tear down the TextInput's focus.
    //
    // Esc while find is open: register a global shortcut just for the
    // duration of the open state. Without this, Window::set_content (used
    // by rebuild) clears the focused widget to null, so the FindBar's
    // own on_event (Capture / Bubble) Esc handler never fires until the
    // user clicks somewhere — and from inside the TextInput, Vim users
    // would expect Esc to bail without having to click anything first.
    // We can't claim Esc unconditionally because the terminal forwards it
    // to the remote shell (vim insert→normal mode etc.).
    auto esc_id = std::make_shared<jtui::ShortcutId>(0);
    jtcli::TerminalFindState::on_open_changed().connect(
        [rebuild, app_ptr, esc_id, refocus_terminal_after_rebuild]() {
            rebuild();
            const bool open = jtcli::TerminalFindState::is_open();
            if (open && *esc_id == 0) {
                *esc_id = app_ptr->register_shortcut(jtui::Shortcut{
                    .key_code = 0x1B,  // VK_ESCAPE
                    .ctrl = false, .shift = false, .alt = false,
                    .callback = []() { jtcli::TerminalFindState::close(); },
                });
            } else if (!open && *esc_id != 0) {
                app_ptr->remove_shortcut(*esc_id);
                *esc_id = 0;
                // Esc / × closed the bar — same paste-style refocus so
                // the user is right back to typing into the shell.
                refocus_terminal_after_rebuild();
            }
        });

    // Prompt dialog (新建文件夹 / 重命名 etc.) mount/unmount + error band
    // updates all flow through a window rebuild — same pattern as the
    // context menu / find bar. PromptDialog widget reads state on paint;
    // open / set_error / close all emit on_changed.
    jtcli::PromptDialogState::on_changed().connect([rebuild]() {
        rebuild();
    });

    // Confirm modal mount/unmount 走 rebuild;同 PromptDialog 模式。
    jtcli::ConfirmDialogState::on_changed().connect([rebuild]() {
        rebuild();
    });

    // Name-conflict modal — 批量上传遇到远端同名走这里。worker 在 promise
    // 上等用户决议,signal emit 在 UI 线程(NameConflictDialogState::open
    // 由 Application::post 排到 UI 线程才会触发),rebuild 直接挂。
    jtcli::NameConflictDialogState::on_changed().connect([rebuild]() {
        rebuild();
    });

    // Host key 校验弹窗 — open_and_wait 在 worker thread 上 emit 是经
    // Application::post 排到 UI 线程的 (host_key_dialog_state.cpp 自己
    // 处理),所以这里 connect 的 slot 仍然在 UI 线程跑。
    jtcli::HostKeyDialogState::on_changed().connect([rebuild]() {
        rebuild();
    });

    // Permission(chmod) modal — open/close/set_mode/set_error 都 emit。
    jtcli::PermissionDialogState::on_changed().connect([rebuild]() {
        rebuild();
    });

    // About 模态 — 简单 open/close 双态。
    jtcli::AboutDialogState::on_changed().connect([rebuild]() {
        rebuild();
    });

    // Settings 模态 — open/close 整窗 rebuild, dialog 内 segmented 按钮
    // 切换会触发 Theme/Locale/DefaultOpenMode/AutoUpload 各自 on_changed,
    // 其中 Theme/Locale 已经 connect rebuild,DefaultOpenMode/AutoUpload
    // 只持久化不 rebuild。模态本体 open/close 必须 rebuild 让 dialog 挂/卸。
    jtcli::SettingsDialogState::on_changed().connect([rebuild]() {
        rebuild();
    });

    // 部署向导 — phase 切换 / 步骤进度更新都要 rebuild。注意 worker 线程
    // 内 emit,rebuild() 走 application.post 是线程安全的(post 自身有锁)。
    jtcli::DeployWizardState::on_changed().connect([rebuild]() {
        rebuild();
    });

    // 「全部部署项」catalog modal — 简单 open/close,跟 About 同模式。
    jtcli::DeployCatalogState::on_changed().connect([rebuild]() {
        rebuild();
    });

    // sidebar detect worker 探测完成后通知 — 让按钮文案/颜色刷新。
    // worker 运行在 detached 后台线程,emit 是同步的;rebuild 走 app.post
    // 是线程安全的(post 内部加锁)。
    jtcli::deploy_detect_changed_signal().connect([rebuild]() {
        rebuild();
    });

    // In-app editor — open/close/load 完成 emit,set_content 不 emit
    // (§3.2 高频写禁 rebuild)。rebuild 后必须显式把 focus 设到 EditorView,
    // 否则 jtUI 默认 focused widget 是空 — keystroke / TextInput event 全部
    // 走丢,用户键盘根本输不进去 (跟 terminal refocus 同款机制)。
    jtcli::EditorState::on_changed().connect(
        [rebuild, app_ptr, window_ptr, find_widget_by_type]() {
        rebuild();
        if (jtcli::EditorState::is_open()) {
            // post 在 rebuild 的 set_content post 之后跑 — 此时新 EditorView
            // 已经挂上,find 能找到。
            app_ptr->post([window_ptr, find_widget_by_type]() {
                if (auto* ev = find_widget_by_type(
                        window_ptr->content(), "EditorView");
                    ev != nullptr) {
                    window_ptr->set_focused_widget(ev);
                }
            });
        }
    });

    // Transfer overlay mount/unmount. The overlay widget itself polls
    // TransferState's atomic counters in tick() for progress repaints
    // (high-frequency, doesn't go through rebuild) — the signal here is
    // only for start/clear (the chip appears/disappears). Worker threads
    // emit from non-UI threads, but Signal<>::emit just runs synchronous
    // callbacks; rebuild() goes through app.post() which IS thread-safe.
    jtcli::TransferState::on_changed().connect([rebuild]() {
        rebuild();
    });

    // Toast overlay 同 TransferState 一样,start/clear 触发 rebuild 挂卸
    // chip widget。toast 内的 expire_at 倒计时由 ToastOverlay tick 轮询
    // 主动 ToastState::clear(),clear 又走这条信号路径下来,链路收口。
    jtcli::ToastState::on_changed().connect([rebuild]() {
        rebuild();
    });

    // Splitter 拖拽 → WorkspaceLayout 写入新分割位置 → emit → 这里 rebuild。
    // 60Hz mouse-move 期间靠 rebuild_pending atomic flag coalesce 到最多一帧
    // 一次 set_content,拖拽体验 ≈ 60fps。
    jtcli::WorkspaceLayout::on_changed().connect([rebuild]() {
        rebuild();
    });

    jtcli::OpenedSessions::on_changed().connect(
        [rebuild, app_ptr, window_ptr, find_widget_by_type]() {
        // Per-tab Session model: the reconciler is gone. Each Session
        // owns its own SshSession + TerminalState + RemoteMonitor and
        // self-manages on construction / destruction. This slot just
        // rebuilds the window so the new tab list (and any per-session
        // state-change forwarded through OpenedSessions::on_changed)
        // re-renders.
        rebuild();
        // 断线 / 重连场景:build_terminal_pane 会继续挂 TerminalView 保留
        // 终端历史。Window::set_content 把 focused_widget 清成 nullptr,
        // 所以这里 post 一次 refocus,让断开提示里的 Enter 重连立即可用。
        // Connecting 占位没有 TerminalView,不会抢 sidebar 焦点。
        app_ptr->post([window_ptr, find_widget_by_type]() {
            if (auto* term = find_widget_by_type(
                    window_ptr->content(), "TerminalView");
                term != nullptr) {
                window_ptr->set_focused_widget(term);
            }
        });
    });

    // Local CPU / memory polling intentionally NOT wired:
    //   - The sidebar info panel is meant to show the *remote* host's stats,
    //     not the local machine.
    //   - The 1-Hz rebuild from local polling clobbered TextInputs mid-typing
    //     and tore widgets out from under in-flight clicks.
    // SystemMonitor module is kept for future repurposing into a transport
    // for remote stats once SSH channels land in M3.
    //   jtcli::SystemMonitor::on_changed().connect([rebuild]() { rebuild(); });
    //   jtcli::SystemMonitor::start(app);

    // Ctrl+V → paste clipboard into the focused TextInput (if any).
    // jtUI's WM_KEYDOWN runs Application::try_invoke_shortcut before the
    // widget dispatch chain, so registering here intercepts paste cleanly.
    // Right-click paste would also be nice but jtUI doesn't dispatch
    // RBUTTON events yet — adding that requires a framework change.
    auto find_focused = [](jtui::Widget* root) -> jtui::Widget* {
        if (root == nullptr) return nullptr;
        if (root->focused()) return root;
        // BFS-ish recursive walk; only ever one widget is focused at a time
        // so the cost is negligible.
        struct Walker {
            jtui::Widget* result {nullptr};
            void operator()(jtui::Widget* w) {
                if (result != nullptr || w == nullptr) return;
                if (w->focused()) { result = w; return; }
                for (const auto& child : w->children()) {
                    if (auto* cw = dynamic_cast<jtui::Widget*>(child.get())) {
                        (*this)(cw);
                        if (result != nullptr) return;
                    }
                }
            }
        };
        Walker walker;
        walker(root);
        return walker.result;
    };

    app.register_shortcut(jtui::Shortcut{
        .key_code = static_cast<std::int32_t>('V'),
        .ctrl = true,
        .shift = false,
        .alt = false,
        .callback = [window_ptr, find_focused]() {
            jtui::Widget* focused = find_focused(window_ptr->content());
            if (focused == nullptr) return;
            // EditorView 自管富文本粘贴(多行 / 选区替换),走它的 public API。
            // jtUI 的 try_invoke_shortcut 一旦 match 就吞掉事件,widget 的
            // on_event 收不到 KeyEvent — 必须在 shortcut callback 内分发。
            if (focused->type_name() == "EditorView") {
                static_cast<jtcli::EditorView*>(focused)->external_paste_clipboard();
                return;
            }
            if (focused->type_name() != "TextInput") return;
            auto* ti = static_cast<jtui::TextInput*>(focused);

            const std::string text = jtcli::read_clipboard_text();
            for (char ch : text) {
                if (ch == '\r' || ch == '\n' || ch == '\t') continue;
                ti->append_char(ch);
            }
        },
    });

    const int rc = app.run();
#if defined(_WIN32)
    // run() 返回(WM_QUIT 收到 / 主窗口关闭)后清托盘 — 否则 Win 留个
    // 幽灵图标,鼠标划过通知区才会刷新掉。
    jtcli::destroy_tray_icon();
#endif
    // FileWatcher 后台线程退出 — 必须在 log_shutdown 前, watcher 可能正在
    // LOG_INFO,log 已 shutdown 再来一条会丢/崩。
    jtcli::FileWatcher::shutdown();
    LOG_INFO("jtcli exiting cleanly");
    jtcli::log_shutdown();
    return rc;
}

}  // namespace

#if defined(_WIN32)
int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    return run_jtcli();
}
#else
int main() {
    return run_jtcli();
}
#endif
