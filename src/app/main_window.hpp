#pragma once

#include <memory>

#include "jtui/jtui.hpp"

namespace jtcli {

// Build the root widget tree for the main application window: chrome (window
// frame + title bar), left sidebar with connection list, and a content
// workspace on the right hosting the terminal / SFTP / monitor tabs.
//
// Returns the root Panel ready to be handed to Window::set_content.
std::unique_ptr<jtui::Panel> build_main_window(float width, float height);

}  // namespace jtcli
