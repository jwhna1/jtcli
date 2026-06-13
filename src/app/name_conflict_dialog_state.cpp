#include "app/name_conflict_dialog_state.hpp"

#include <utility>

namespace jtcli {

namespace {

bool g_open {false};
std::string g_title {};
std::string g_message {};
std::string g_overwrite_label {};
std::string g_skip_label {};
std::string g_overwrite_all_label {};
std::string g_skip_all_label {};
std::string g_cancel_label {};
NameConflictDialogState::ChoiceCallback g_on_choice {};
jtui::Signal<> g_signal {};

}  // namespace

bool NameConflictDialogState::is_open() noexcept { return g_open; }
const std::string& NameConflictDialogState::title() noexcept { return g_title; }
const std::string& NameConflictDialogState::message() noexcept { return g_message; }
const std::string& NameConflictDialogState::overwrite_label() noexcept { return g_overwrite_label; }
const std::string& NameConflictDialogState::skip_label() noexcept { return g_skip_label; }
const std::string& NameConflictDialogState::overwrite_all_label() noexcept {
    return g_overwrite_all_label;
}
const std::string& NameConflictDialogState::skip_all_label() noexcept { return g_skip_all_label; }
const std::string& NameConflictDialogState::cancel_label() noexcept { return g_cancel_label; }
const NameConflictDialogState::ChoiceCallback&
NameConflictDialogState::on_choice_callback() noexcept { return g_on_choice; }

void NameConflictDialogState::open(std::string title,
                                     std::string message,
                                     std::string overwrite_label,
                                     std::string skip_label,
                                     std::string overwrite_all_label,
                                     std::string skip_all_label,
                                     std::string cancel_label,
                                     ChoiceCallback on_choice) {
    g_open = true;
    g_title = std::move(title);
    g_message = std::move(message);
    g_overwrite_label = std::move(overwrite_label);
    g_skip_label = std::move(skip_label);
    g_overwrite_all_label = std::move(overwrite_all_label);
    g_skip_all_label = std::move(skip_all_label);
    g_cancel_label = std::move(cancel_label);
    g_on_choice = std::move(on_choice);
    g_signal.emit();
}

void NameConflictDialogState::dismiss(Choice choice) {
    if (!g_open) return;  // idempotent — 用户连点 / Esc 后重复 dismiss 都 noop
    g_open = false;
    // 先抓 callback,再清状态;callback 内可能再次开新 dialog(下一个文件冲突),
    // 那时 g_* 已清掉,新 open 干净。
    ChoiceCallback cb = std::move(g_on_choice);
    g_on_choice = nullptr;
    g_title.clear();
    g_message.clear();
    g_overwrite_label.clear();
    g_skip_label.clear();
    g_overwrite_all_label.clear();
    g_skip_all_label.clear();
    g_cancel_label.clear();
    if (cb) cb(choice);
    g_signal.emit();
}

jtui::Signal<>& NameConflictDialogState::on_changed() noexcept { return g_signal; }

}  // namespace jtcli
