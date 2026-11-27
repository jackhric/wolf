#include <chrono>
#include <host-display/diode_server.hpp>
#include <host-display/host_display.hpp>
#include <immer/vector_transient.hpp>
#include <memory>
#include <mutex>
#include <state/config.hpp>
#include <state/sessions.hpp>
#include <streaming/streaming.hpp>
#include <thread>

namespace wolf::host_display {

using namespace std::chrono_literals;

/**
 * Module-local ownership of the single lobby we create. Singular by design:
 * host-display owns exactly one lobby and explicitly controls its lifetime
 * (the local viewer is a passive observer, not a counted connected_session).
 */
struct OwnedLobby {
  std::mutex mtx;
  std::optional<std::string> lobby_id;
  std::unique_ptr<DiodeServer> diode; // host-side socket listener (Phase 4)

  void set(std::string id) {
    std::lock_guard lk(mtx);
    lobby_id = std::move(id);
  }
  /** Clears ownership iff we currently own `id`, tearing down the diode server.
   * Returns true if it matched. */
  bool clear_if(std::string_view id) {
    std::lock_guard lk(mtx);
    if (lobby_id && *lobby_id == id) {
      lobby_id = std::nullopt;
      if (diode) {
        diode->stop();
        diode.reset();
      }
      return true;
    }
    return false;
  }
};

/**
 * Fires a CreateLobbyEvent in-process (the same recipe endpoint_LobbyCreate
 * uses) and blocks until the lobby is up, then records ownership of its id.
 * Runs on its own thread because lobby setup waits on a promise.
 */
static void bootstrap_lobby(const immer::box<state::AppState> &app_state,
                            const HostDisplayConfig &cfg,
                            const std::shared_ptr<OwnedLobby> &owned) {
  auto app = state::get_moonlight_app_by_id(app_state->config.get(), cfg.app_id);
  if (!app) {
    logs::log(logs::error, "[HOST_DISPLAY] App '{}' not found, cannot start host display lobby", cfg.app_id);
    return;
  }

  auto lobby_id = state::gen_uuid();
  auto create_lobby_ev = events::CreateLobbyEvent{
      .id = lobby_id,
      .profile_id = cfg.profile_id,
      .name = "host-display",
      .icon_png_path = std::nullopt,
      .pin = std::nullopt,
      .multi_user = false,
      // passive-observer: the local viewer is not a counted connected_session,
      // so empty-lobby teardown must not fire. We own the lifetime explicitly.
      .stop_when_everyone_leaves = false,
      .video_settings = events::VideoSettings{.width = cfg.width,
                                              .height = cfg.height,
                                              .refresh_rate = cfg.refresh_rate,
                                              .wayland_render_node = app.value()->render_node,
                                              .runner_render_node = app.value()->render_node,
                                              .video_producer_buffer_caps = app.value()->video_producer_buffer_caps},
      .audio_settings = events::AudioSettings{.channel_count = 2},
      .runner_state_folder = lobby_id,
      .runner = app.value()->runner};

  app_state->event_bus->fire_event(immer::box<events::CreateLobbyEvent>(create_lobby_ev));

  auto setup_over = create_lobby_ev.on_setup_over.get()->get_future();
  if (setup_over.wait_for(20s) == std::future_status::timeout) {
    logs::log(logs::error, "[HOST_DISPLAY] Lobby setup timed out");
    return;
  }

  auto lobby = state::get_lobby_by_id(app_state->lobbies->load(), lobby_id);
  if (!lobby) {
    logs::log(logs::error, "[HOST_DISPLAY] Lobby {} not found after setup", lobby_id);
    return;
  }

  owned->set(lobby_id);
  logs::log(logs::info, "[HOST_DISPLAY] Owning lobby {} (app '{}')", lobby_id, cfg.app_id);

  // Phase 4: bring up the diode sockets the bare-metal wolf-local-client connects
  // to. Held under the same OwnedLobby so StopLobbyEvent tears it down.
  {
    std::lock_guard lk(owned->mtx);
    owned->diode = std::make_unique<DiodeServer>(cfg.video_socket_path, cfg.input_socket_path);
    owned->diode->start();
  }

  // Phase 4: tap the lobby's video into the diode appsink consumer, extracting a
  // DMABuf DiodeFrame per frame and forwarding it to the connected host client
  // over the video socket. Runs a GStreamer main loop until the lobby stops
  // (StopLobbyEvent -> EOS), so its own thread.
  std::thread([lobby_id, ev_bus = app_state->event_bus, owned]() {
    streaming::start_diode_consumer(lobby_id, ev_bus, [owned](const streaming::DiodeFrame &frame) {
      std::lock_guard lk(owned->mtx);
      if (owned->diode) {
        owned->diode->send_frame(frame.desc, frame.fds, frame.n_fds, frame.keepalive);
      }
    });
  }).detach();
}

immer::vector<immer::box<events::EventBusHandlers>>
setup_host_display_handlers(const immer::box<state::AppState> &app_state,
                            const std::string & /*runtime_dir*/,
                            const std::optional<sessions::AudioServer> & /*audio_server*/,
                            const HostDisplayConfig &cfg) {
  immer::vector_transient<immer::box<events::EventBusHandlers>> handlers;
  auto owned = std::make_shared<OwnedLobby>();

  // When our owned lobby stops, relinquish ownership. (Phase 1 owns no local
  // resources yet; later phases tear down the consumer/input here.)
  handlers.push_back(app_state->event_bus->register_handler<immer::box<events::StopLobbyEvent>>(
      [owned](const immer::box<events::StopLobbyEvent> &ev) {
        if (owned->clear_if(ev->lobby_id)) {
          logs::log(logs::info, "[HOST_DISPLAY] Owned lobby {} stopped, releasing ownership", ev->lobby_id);
        }
      }));

  // Bootstrap the lobby off-thread: setup blocks on a promise.
  std::thread([app_state, cfg, owned]() { bootstrap_lobby(app_state, cfg, owned); }).detach();

  return handlers.persistent();
}

} // namespace wolf::host_display
