#include "app/session.hpp"

#include <utility>

namespace jtcli {

Session::Session(jtui::Application& app, const Connection& conn)
    : conn_id_{conn.id},
      display_name_{conn.name.empty() ? conn.host : conn.name},
      host_{conn.host},
      port_{conn.port},
      user_{conn.user},
      auth_{conn.auth},
      terminal_{},
      // SshSession's reader writes received bytes into our terminal_. The
      // raw pointer capture is safe because terminal_ outlives ssh_ (member
      // declaration order — ssh_ destructs first).
      ssh_{app, conn,
           [ts = &terminal_](std::string bytes) {
               ts->append(std::move(bytes));
           }},
      monitor_{app, ssh_} {}

}  // namespace jtcli
