#pragma once

#include <events/events.hpp>
#include <immer/box.hpp>
#include <immer/vector.hpp>
#include <optional>
#include <sessions/handlers.hpp>
#include <state/data-structures.hpp>
#include <string>

namespace wolf::host_display {

using namespace wolf::core;

/**
 * Configuration for the local "LookingGlass-style" host window.
 * A single lobby is created and owned by this module; the local viewer is a
 * passive observer, not a counted connected_session.
 */
struct HostDisplayConfig {
  bool enabled = false;
  std::string app_id;     // which app (from the Moonlight profile) to run in the lobby
  std::string profile_id; // profile the lobby is started under
  int width = 1920;
  int height = 1080;
  int refresh_rate = 60;
  bool exclusive_input = true; // single local viewer => take input exclusively
  // Diode sockets the bare-metal wolf-local-client connects to (Phase 4).
  std::string video_socket_path;
  std::string input_socket_path;
};

/**
 * Creates and owns exactly one lobby running the configured app, with no edits
 * to lobbies.cpp. Returns the handler registrations to be kept alive alongside
 * the other module handlers (see wolf.cpp).
 *
 * Wired in wolf.cpp next to setup_lobbies_handlers(...).
 */
immer::vector<immer::box<events::EventBusHandlers>>
setup_host_display_handlers(const immer::box<state::AppState> &app_state,
                            const std::string &runtime_dir,
                            const std::optional<sessions::AudioServer> &audio_server,
                            const HostDisplayConfig &cfg);

} // namespace wolf::host_display
