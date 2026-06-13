#include "app/prompt_dialog_state.hpp"

#include <utility>

namespace jtcli {

namespace {

bool g_open {false};
std::string g_title {};
std::string g_label {};
std::string g_initial {};
std::string g_error {};
bool g_password {false};
PromptDialogState::ConfirmCallback g_on_confirm {};
jtui::Signal<> g_signal {};

}  // namespace

bool PromptDialogState::is_open() noexcept { return g_open; }
const std::string& PromptDialogState::title() noexcept { return g_title; }
const std::string& PromptDialogState::label() noexcept { return g_label; }
const std::string& PromptDialogState::initial_value() noexcept { return g_initial; }
const std::string& PromptDialogState::error() noexcept { return g_error; }
bool PromptDialogState::is_password() noexcept { return g_password; }
const PromptDialogState::ConfirmCallback&
PromptDialogState::on_confirm_callback() noexcept { return g_on_confirm; }

void PromptDialogState::open(std::string title, std::string label,
                              std::string initial,
                              ConfirmCallback on_confirm) {
    g_open = true;
    g_title = std::move(title);
    g_label = std::move(label);
    g_initial = std::move(initial);
    g_error.clear();
    g_password = false;
    g_on_confirm = std::move(on_confirm);
    g_signal.emit();
}

void PromptDialogState::open_password(std::string title, std::string label,
                                        std::string initial,
                                        ConfirmCallback on_confirm) {
    g_open = true;
    g_title = std::move(title);
    g_label = std::move(label);
    g_initial = std::move(initial);
    g_error.clear();
    g_password = true;
    g_on_confirm = std::move(on_confirm);
    g_signal.emit();
}

void PromptDialogState::set_error(std::string err) {
    g_error = std::move(err);
    g_signal.emit();
}

void PromptDialogState::close() {
    if (!g_open) return;
    g_open = false;
    g_title.clear();
    g_label.clear();
    g_initial.clear();
    g_error.clear();
    g_password = false;
    g_on_confirm = nullptr;
    g_signal.emit();
}

jtui::Signal<>& PromptDialogState::on_changed() noexcept { return g_signal; }

}  // namespace jtcli
