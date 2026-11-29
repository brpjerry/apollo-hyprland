/**
 * @file src/process.cpp
 * @brief Definitions for the startup and shutdown of the apps started by a streaming Session.
 */
#define BOOST_BIND_GLOBAL_PLACEHOLDERS

#ifndef BOOST_PROCESS_VERSION
 #define BOOST_PROCESS_VERSION 1
#endif
// standard includes
#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <ranges>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

// lib includes
#include <boost/algorithm/string.hpp>
#include <boost/crc.hpp>
#include <boost/filesystem.hpp>
#include <boost/program_options/parsers.hpp>
#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/range/algorithm/find_if.hpp>
#include <boost/token_functions.hpp>
#include <openssl/evp.h>
#include <openssl/sha.h>

// local includes
#include "config.h"
#include "crypto.h"
#include "display_device.h"
#include "file_handler.h"
#include "input.h"
#include "logging.h"
#include "platform/common.h"
#include "platform/vdisplay.h"
#include "process.h"
#include "httpcommon.h"
#include "system_tray.h"
#include "utility.h"
#include "video.h"
#include "uuid.h"

#ifdef _WIN32
  // from_utf8() string conversion function
  #include "platform/windows/misc.h"
  #include "platform/windows/utf_utils.h"
  #include "platform/windows/utils.h"

  // _SH constants for _wfsopen()
  #include <share.h>
#elif !defined(__APPLE__)
  // How run_command() splits commands into words
  #include "platform/linux/command.h"
#endif

namespace proc {
  using namespace std::literals;
  namespace pt = boost::property_tree;

  proc_t proc;  ///< Global process registry used to track and terminate child processes.

  int input_only_app_id = -1;
  std::string input_only_app_id_str;
  int terminate_app_id = -1;
  std::string terminate_app_id_str;

  /**
   * @brief RAII helper that runs shutdown cleanup when destroyed.
   */
  class deinit_t: public platf::deinit_t {
  public:
    /**
     * @brief Destroy the process subsystem deinitializer.
     */
    ~deinit_t() {
      proc.terminate();
    }
  };

  std::unique_ptr<platf::deinit_t> init() {
    return std::make_unique<deinit_t>();
  }

  /**
   * @brief Say why an elevated command failed when its exit code tells: on Linux, 126 is pkexec's status for a
   *        denied or dismissed authorization. The command is not retried.
   */
  void log_if_elevation_denied(bool elevated, int exit_code) {
#ifdef __linux__
    if (elevated && exit_code == 126) {
      BOOST_LOG(error) << "Authorization to run the command as root was denied or dismissed (exit code 126); not retrying"sv;
    }
#endif
  }

  void terminate_process_group(boost::process::v1::child &child_process, boost::process::v1::group &group, std::chrono::seconds exit_timeout) {
    if (group.valid() && platf::process_group_running((std::uintptr_t) group.native_handle())) {
      if (exit_timeout.count() > 0) {
        // Request processes in the group to exit gracefully
        if (platf::request_process_group_exit((std::uintptr_t) group.native_handle())) {
          // If the request was successful, wait for a little while for them to exit.
          BOOST_LOG(info) << "Successfully requested the app to exit. Waiting up to "sv << exit_timeout.count() << " seconds for it to close."sv;

          // group::wait_for() and similar functions are broken and deprecated, so we use a simple polling loop
          while (platf::process_group_running((std::uintptr_t) group.native_handle()) && (--exit_timeout).count() >= 0) {
            std::this_thread::sleep_for(1s);
          }
#ifdef __linux__
          // Its windows were asked to close first. SIGTERM gets a short last chance before the SIGKILL below.
          if (exit_timeout.count() < 0 && platf::escalate_process_group_exit((std::uintptr_t) group.native_handle())) {
            BOOST_LOG(info) << "App did not exit after closing its windows. Sent SIGTERM."sv;
            exit_timeout = 3s;
            while (platf::process_group_running((std::uintptr_t) group.native_handle()) && (--exit_timeout).count() >= 0) {
              std::this_thread::sleep_for(1s);
            }
          }
#endif

          if (exit_timeout.count() < 0) {
            BOOST_LOG(warning) << "App did not fully exit within the timeout. Terminating the app's remaining processes."sv;
          } else {
            BOOST_LOG(info) << "All app processes have successfully exited."sv;
          }
        } else {
          BOOST_LOG(info) << "App did not respond to a graceful termination request. Forcefully terminating the app's processes."sv;
        }
      } else {
        BOOST_LOG(info) << "No graceful exit timeout was specified for this app. Forcefully terminating the app's processes."sv;
      }

      // We always call terminate() even if we waited successfully for all processes above.
      // This ensures the process group state is consistent with the OS in boost.
      std::error_code ec;
      group.terminate(ec);
      group.detach();
    }

    if (child_process.valid()) {
      // avoid zombie process
      child_process.detach();
    }
  }

  /**
   * @brief Resolve the working directory for a configured command.
   *
   * @param cmd Command line to execute or inspect.
   * @param env Environment variables for the child process.
   * @return Directory used to launch the command, falling back to PATH lookup when needed.
   */
  boost::filesystem::path find_working_directory(const std::string &cmd, const boost::process::v1::environment &env) {
#if !defined(_WIN32) && !defined(__APPLE__)
    // The directory run_command() will use for the program it runs.
    return resolve_launch(cmd, {}, env).working_dir;
#else
    // Parse the raw command string into parts to get the actual command portion
    std::vector<std::string> parts;
    try {
  #ifdef _WIN32
      parts = boost::program_options::split_winmain(cmd);
  #else
      parts = boost::program_options::split_unix(cmd);
  #endif
    } catch (boost::escaped_list_error &err) {
      BOOST_LOG(error) << "Boost failed to parse command ["sv << cmd << "] because " << err.what();
      return boost::filesystem::path();
    }
    if (parts.empty()) {
      BOOST_LOG(error) << "Unable to parse command: "sv << cmd;
      return boost::filesystem::path();
    }

    BOOST_LOG(debug) << "Parsed target ["sv << parts.at(0) << "] from command ["sv << cmd << ']';

    // If the target is a URL, don't parse any further here
    if (parts.at(0).contains("://")) {
      return boost::filesystem::path();
    }

    // If the cmd path is not an absolute path, resolve it using our PATH variable
    boost::filesystem::path cmd_path(parts.at(0));
    if (!cmd_path.is_absolute()) {
      // Search the child's PATH. Boost's default search list reads this process's environment through a
      // std::locale("") on POSIX, which throws when an LC_* variable names a locale that is not installed.
      if (const auto path_var = env.find("PATH"); path_var != env.end()) {
        const auto path_entries = path_var->to_vector();
        const std::vector<boost::filesystem::path> search_dirs {path_entries.begin(), path_entries.end()};
        cmd_path = boost::process::v1::search_path(parts.at(0), search_dirs);
      } else {
        cmd_path = boost::process::v1::search_path(parts.at(0));
      }
      if (cmd_path.empty()) {
        BOOST_LOG(error) << "Unable to find executable ["sv << parts.at(0) << "]. Is it in your PATH?"sv;
        return boost::filesystem::path();
      }
    }

    BOOST_LOG(debug) << "Resolved target ["sv << parts.at(0) << "] to path ["sv << cmd_path << ']';

    // Now that we have a complete path, we can just use parent_path()
    return cmd_path.parent_path();
#endif
  }

  launch_t resolve_launch(const std::string &command, const std::string &working_dir, const boost::process::v1::environment &env, bool elevated) {
    launch_t launch {command, working_dir};
#if defined(_WIN32) || defined(__APPLE__)
    (void) elevated;
    if (working_dir.empty()) {
      launch.working_dir = find_working_directory(command, env);
    }
    return launch;
#else
    auto words = platf::command::split(command);
    if (!words) {
      BOOST_LOG(error) << "Unable to parse command: "sv << command;
      return launch;
    }
    if (platf::command::is_url(words->front())) {
      return launch;
    }

    // Relative names start from the child's working directory, or Apollo's when it takes the program's: an empty
    // base leaves them relative to Apollo's, made absolute below only when needed.
    const std::filesystem::path base {working_dir};
    const std::filesystem::path program {words->front()};
    std::filesystem::path found;
    if (program.has_parent_path()) {
      found = program.is_absolute() ? program : base / program;
    } else {
      // Root never runs a program the app's PATH chose: an elevated command is looked up in the system's directories,
      // as sudo's secure_path and pkexec would.
      std::vector<std::string> entries;
      const auto path_var = env.find("PATH");
      if (!elevated && path_var != env.end()) {
        entries = path_var->to_vector();
      } else {
        const std::string_view list = elevated ? platf::command::elevated_search_path : platf::command::default_search_path;
        for (const auto dir : std::views::split(list, ':')) {
          entries.emplace_back(dir.begin(), dir.end());
        }
      }
      std::vector<boost::filesystem::path> dirs;
      for (const auto &entry : entries) {
        const std::filesystem::path dir {entry.empty() ? "." : entry};
        dirs.emplace_back((dir.is_absolute() ? dir : base / dir).string());
      }
      // Boost's default search list is not used: it reads this process's environment through a std::locale("") on
      // POSIX, which throws when an LC_* variable names a locale that is not installed.
      found = boost::process::v1::search_path(program.string(), dirs).string();
      if (found.empty()) {
        if (elevated) {
          BOOST_LOG(error) << "Unable to find executable ["sv << program.string() << "] for an elevated command in "sv
                           << platf::command::elevated_search_path << "; give its full path"sv;
        } else {
          BOOST_LOG(error) << "Unable to find executable ["sv << program.string() << "]. Is it in your PATH?"sv;
        }
        return launch;
      }
    }
    if (found.is_relative()) {
      std::error_code ec;
      found = std::filesystem::absolute(found, ec);
      if (ec) {
        BOOST_LOG(error) << "Unable to resolve the executable for ["sv << command << "]: "sv << ec.message();
        return launch;
      }
    }
    // Only cosmetic: after a symlink, `..` is the parent of its target, which removing it lexically would change.
    if (std::ranges::find(found, "..") == found.end()) {
      found = found.lexically_normal();
    }
    BOOST_LOG(debug) << "Resolved target ["sv << program.string() << "] to path ["sv << found.string() << ']';

    words->front() = found.string();
    launch.command = platf::command::to_string(*words);
    if (working_dir.empty()) {
      launch.working_dir = found.parent_path().string();
    }
    return launch;
#endif
  }

  std::string prepare_command(const std::string &command) {
#ifdef SUNSHINE_BUILD_FLATPAK
    constexpr auto host_command_prefix = "flatpak-spawn --host "sv;
    const auto stripped_command = boost::trim_copy(command);
    if (stripped_command.empty() || stripped_command.starts_with(host_command_prefix)) {
      if (!stripped_command.empty()) {
        BOOST_LOG(warning) << "Command ["sv << stripped_command << "] already includes [flatpak-spawn --host], which is no longer required for Flatpak builds."sv;
      }
      return stripped_command;
    }

    return std::string {host_command_prefix} + stripped_command;
#else
    return command;
#endif
  }

  /**
   * @brief Check a prep-command launch and wait for successful completion.
   *
   * @param child Process returned by the prep-command launch, or an empty child on failure.
   * @param command Command line used for logging.
   * @param ec Launch error, updated by the wait or cleared when permission denial is allowed.
   * @param allow_permission_denied Whether a permission-denied launch may be skipped for Desktop access before login.
   * @return True if the command succeeded or its permission-denied launch was allowed.
   */
  bool wait_for_prep_command(boost::process::v1::child &child, const std::string &command, std::error_code &ec, bool allow_permission_denied) {
    if (ec) {
      BOOST_LOG(error) << "Couldn't run ["sv << command << "]: System: "sv << ec.message();
      // User impersonation can fail before anyone signs in after a reboot. Allow Desktop access
      // without waiting on the child that never started or passing its launch error to later commands.
      if (allow_permission_denied && ec == std::errc::permission_denied) {
        ec.clear();
        return true;
      }
      return false;
    }

    child.wait(ec);
    if (ec) {
      BOOST_LOG(error) << '[' << command << "] wait failed with error code ["sv << ec << ']';
      return false;
    }
    auto ret = child.exit_code();
    if (ret != 0) {
      BOOST_LOG(error) << '[' << command << "] exited with code ["sv << ret << ']';
      return false;
    }
    return true;
  }

  int proc_t::execute(int app_id, std::shared_ptr<rtsp_stream::launch_session_t> launch_session) {
    const auto app_id_str = std::to_string(app_id);
    const auto app_iter = std::ranges::find_if(_apps, [&app_id_str](const ctx_t &app) {
      return app.id == app_id_str;
    });
    if (app_iter == _apps.end()) {
      BOOST_LOG(error) << "Couldn't find app with ID ["sv << app_id << ']';
      return 404;
    }

    // execute() replaces _app and may refresh _apps: launch a copy.
    const ctx_t app = *app_iter;
    return execute(app, std::move(launch_session));
  }

  void proc_t::launch_input_only() {
    _app_id = input_only_app_id;
    _app_name = "Remote Input";
    _app.uuid = REMOTE_INPUT_UUID;
    _app.terminate_on_pause = true;
    allow_client_commands = false;
    placebo = true;

#if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1
    system_tray::update_tray_playing(_app_name);
#endif
  }

  /**
   * @brief The UUID an identifier stands for: the identifier itself when it is a UUID, otherwise one derived from it.
   *
   * App and client identifiers are UUIDs once Apollo has migrated them, but an app list written by Sunshine uses
   * numeric ids and a launch without a paired client has no id at all. Deriving a UUID keeps the virtual display's
   * identity stable for the same identifier instead of failing the launch.
   */
  uuid_util::uuid_t identity_uuid(const std::string &id) {
    try {
      return uuid_util::uuid_t::parse(id);
    } catch (const std::invalid_argument &) {
      const auto digest = crypto::hash("apollo-vdisplay-identity:" + id);
      uuid_util::uuid_t uuid;
      std::copy_n(digest.begin(), uuid.b8.size(), uuid.b8.begin());
      return uuid;
    }
  }

  vdisplay_identity_t vdisplay_identity(const ctx_t &app, const rtsp_stream::launch_session_t &launch_session) {
    vdisplay_identity_t identity;

    if (app.use_app_identity) {
      identity.name = app.name;
      if (app.per_client_app_identity) {
        identity.uuid = identity_uuid(launch_session.unique_id);
        const auto app_uuid = identity_uuid(app.uuid);

        // Use XOR to mix the two UUIDs
        identity.uuid.b64[0] ^= app_uuid.b64[0];
        identity.uuid.b64[1] ^= app_uuid.b64[1];
        identity.uuid_str = identity.uuid.string();
      } else {
        identity.uuid = identity_uuid(app.uuid);
        identity.uuid_str = uuid_util::uuid_t::valid_text(app.uuid) ? app.uuid : identity.uuid.string();
      }
    } else {
      identity.name = launch_session.device_name;
      identity.uuid = identity_uuid(launch_session.unique_id);
      identity.uuid_str = uuid_util::uuid_t::valid_text(launch_session.unique_id) ? launch_session.unique_id : identity.uuid.string();
    }

    return identity;
  }

  int vdisplay_refresh_millihz(int client_fps, bool double_refreshrate) {
    int target_fps = client_fps ? client_fps : 60000;

    if (target_fps < 1000) {
      target_fps *= 1000;
    }

    if (double_refreshrate) {
      target_fps *= 2;
    }

    return target_fps;
  }

  std::string create_virtual_display(const ctx_t &app, rtsp_stream::launch_session_t &launch_session, uint32_t render_width, uint32_t render_height) {
    namespace vdisplay = platf::vdisplay;

    if (vdisplay::status() != vdisplay::status_e::ok) {
      // Try init driver again
      vdisplay::init();
    }

    if (vdisplay::status() != vdisplay::status_e::ok) {
      // Driver isn't working so we don't need to track virtual display.
      launch_session.virtual_display = false;
      return {};
    }

    // Try set the render adapter matching the capture adapter if user has specified one
    if (!config::video.adapter_name.empty()) {
      vdisplay::set_render_adapter(config::video.adapter_name);
    }

    const auto identity = vdisplay_identity(app, launch_session);
    launch_session.display_guid = identity.uuid;

    const vdisplay::mode_t mode {
      static_cast<int>(render_width),
      static_cast<int>(render_height),
      vdisplay_refresh_millihz(launch_session.fps, config::video.double_refreshrate),
      // The same scale factor proc_t::execute() scaled the render size with; it becomes the output scale on Hyprland.
      app.scale_factor != 100 ? app.scale_factor : static_cast<int>(launch_session.scale_factor),
    };

    auto display_name = vdisplay::create(identity.uuid, identity.name, mode, identity.uuid_str);

    // No matter we get the display name or not, the virtual display might still be created.
    // We need to track it properly to remove the display when the session terminates.
    launch_session.virtual_display = true;

    if (display_name.empty()) {
      BOOST_LOG(warning) << "Virtual Display creation failed, or cannot get created display name in time!";
      return {};
    }

    BOOST_LOG(info) << "Virtual Display created at " << display_name;

    // nvhttp always fills in the client's mode, so this only skips applying a zero mode.
    if (mode.width && mode.height && launch_session.fps) {
      // Apply display settings
      vdisplay::set_mode(display_name, mode, false);
    }

    // Check the ISOLATED DISPLAY configuration setting and rearrange the displays
    if (config::video.isolated_virtual_display_option == true) {
      // Apply the isolated display settings
      vdisplay::set_mode(display_name, mode, true);
    }

#ifndef _WIN32
    // Focus the display and give it its workspace, so windows open on it rather than on a physical monitor. Without
    // that the app would open on the host's desktop while the client watches an empty display: fail instead.
    // launch_session.virtual_display stays set, so terminate() removes the display.
    if (!vdisplay::activate(display_name)) {
      BOOST_LOG(error) << "Could not activate the virtual display " << display_name;
      return {};
    }
#endif

    return display_name;
  }

  bool may_stream_without_virtual_display(platf::vdisplay::status_e status, bool display_attempted) {
#ifdef _WIN32
    return true;
#else
    return !display_attempted && status == platf::vdisplay::status_e::unavailable;
#endif
  }

  std::string compatible_client_fps(int fps_millihz) {
    // An integer, rounded: std::round() returns a float, which std::to_string() prints as "60.000000".
    return std::to_string(std::lround(fps_millihz / 1000.0));
  }

  int proc_t::execute(const ctx_t& app, std::shared_ptr<rtsp_stream::launch_session_t> launch_session) {
    if (_app_id == input_only_app_id) {
      terminate(false, false);
      std::this_thread::sleep_for(1s);
    } else {
      // Ensure starting from a clean slate
      terminate(false, false);
    }

    _app = app;
    _app_id = util::from_view(app.id);
    _app_name = app.name;
    _launch_session = launch_session;
    allow_client_commands = app.allow_client_commands;

    uint32_t client_width = launch_session->width ? launch_session->width : 1920;
    uint32_t client_height = launch_session->height ? launch_session->height : 1080;

    uint32_t render_width = client_width;
    uint32_t render_height = client_height;

    int scale_factor = launch_session->scale_factor;
    if (_app.scale_factor != 100) {
      scale_factor = _app.scale_factor;
    }

    if (scale_factor != 100) {
      render_width *= ((float)scale_factor / 100);
      render_height *= ((float)scale_factor / 100);

      // Chop the last bit to ensure the scaled resolution is even numbered
      // Most odd resolutions won't work well
      render_width &= ~1;
      render_height &= ~1;
    }

    launch_session->width = render_width;
    launch_session->height = render_height;

    this->initial_display = config::video.output_name;
    // Executed when returning from function
    auto fg = util::fail_guard([&]() {
      // Restore to user defined output name
      config::video.output_name = this->initial_display;
      terminate();
      display_device::revert_configuration();
    });

    if (!app.gamepad.empty()) {
      _saved_input_config = std::make_shared<config::input_t>(config::input);
      if (app.gamepad == "disabled") {
        config::input.controller = false;
      } else {
        config::input.controller = true;
        config::input.gamepad = app.gamepad;
      }
    }

    if (
      config::video.headless_mode        // Headless mode
      || launch_session->virtual_display // User requested virtual display
      || _app.virtual_display            // App is configured to use virtual display
      || !video::allow_encoder_probing() // No active display presents
    ) {
      auto vdisplay_name = create_virtual_display(_app, *launch_session, render_width, render_height);
      if (!vdisplay_name.empty()) {
        // Set virtual_display to true when everything went fine
        this->virtual_display = true;
        this->display_name = std::move(vdisplay_name);

        // When using virtual display, we don't care which display user configured to use.
        // So we always set output_name to the newly created virtual display as a workaround for
        // empty name when probing graphics cards.
        config::video.output_name = platf::vdisplay::output_name_for(this->display_name);
      }
      else if (!may_stream_without_virtual_display(platf::vdisplay::status(), launch_session->virtual_display)) {
        // Falling back to the configured physical display would stream (and reconfigure) the host's desktop for a
        // client that asked for its own display.
        BOOST_LOG(error) << "Could not prepare the virtual display for this session"sv;
        return 503;
      }
    }

    display_device::configure_display(config::video, *launch_session);

#ifdef _WIN32
    // We should not preserve display state when using virtual display.
    // It is already handled by Windows properly.
    if (this->virtual_display) {
      display_device::reset_persistence();
    }
#else
    // Hyprland does not bring back monitors that were disabled (ensure_only_display) when the virtual display goes
    // away, so the saved state stays and terminate() reverts it.
#endif

    // Probe encoders again before streaming to ensure our chosen
    // encoder matches the active GPU (which could have changed
    // due to hotplugging, driver crash, primary monitor change,
    // or any number of other factors).
    if (rtsp_stream::session_count() == 0 && video::probe_encoders()) {
      if (config::video.ignore_encoder_probe_failure) {
        BOOST_LOG(warning) << "Encoder probe failed, but continuing due to user configuration.";
      } else {
        return 503;
      }
    }

    std::string fps_str;
    char fps_buf[8];
    snprintf(fps_buf, sizeof(fps_buf), "%.3f", (float)launch_session->fps / 1000.0f);
    fps_str = fps_buf;

    // Add Stream-specific environment variables
    // Sunshine Compatibility
    _env["SUNSHINE_APP_ID"] = _app.id;
    _env["SUNSHINE_APP_NAME"] = _app.name;
    _env["SUNSHINE_CLIENT_NAME"] = launch_session->client_name;
    _env["SUNSHINE_CLIENT_WIDTH"] = std::to_string(render_width);
    _env["SUNSHINE_CLIENT_HEIGHT"] = std::to_string(render_height);
    _env["SUNSHINE_CLIENT_FPS"] = config::sunshine.envvar_compatibility_mode ? compatible_client_fps(launch_session->fps) : fps_str;
    _env["SUNSHINE_CLIENT_HDR"] = launch_session->enable_hdr ? "true" : "false";
    _env["SUNSHINE_CLIENT_GCMAP"] = std::to_string(launch_session->gcmap);
    _env["SUNSHINE_CLIENT_HOST_AUDIO"] = launch_session->host_audio ? "true" : "false";
    _env["SUNSHINE_CLIENT_ENABLE_SOPS"] = launch_session->enable_sops ? "true" : "false";

    _env["APOLLO_APP_ID"] = _app.id;
    _env["APOLLO_APP_NAME"] = _app.name;
    _env["APOLLO_APP_UUID"] = _app.uuid;
    _env["APOLLO_APP_STATUS"] = "STARTING";
    _env["APOLLO_CLIENT_UUID"] = launch_session->unique_id;
    _env["APOLLO_CLIENT_NAME"] = launch_session->device_name;
    _env["APOLLO_CLIENT_WIDTH"] = std::to_string(render_width);
    _env["APOLLO_CLIENT_HEIGHT"] = std::to_string(render_height);
    _env["APOLLO_CLIENT_RENDER_WIDTH"] = std::to_string(launch_session->width);
    _env["APOLLO_CLIENT_RENDER_HEIGHT"] = std::to_string(launch_session->height);
    _env["APOLLO_CLIENT_SCALE_FACTOR"] = std::to_string(scale_factor);
    _env["APOLLO_CLIENT_FPS"] = fps_str;
    _env["APOLLO_CLIENT_HDR"] = launch_session->enable_hdr ? "true" : "false";
    _env["APOLLO_CLIENT_GCMAP"] = std::to_string(launch_session->gcmap);
    _env["APOLLO_CLIENT_HOST_AUDIO"] = launch_session->host_audio ? "true" : "false";
    _env["APOLLO_CLIENT_ENABLE_SOPS"] = launch_session->enable_sops ? "true" : "false";

    int channelCount = launch_session->surround_info & 65535;
    switch (channelCount) {
      case 2:
        _env["SUNSHINE_CLIENT_AUDIO_CONFIGURATION"] = "2.0";
        _env["APOLLO_CLIENT_AUDIO_CONFIGURATION"] = "2.0";
        break;
      case 6:
        _env["SUNSHINE_CLIENT_AUDIO_CONFIGURATION"] = "5.1";
        _env["APOLLO_CLIENT_AUDIO_CONFIGURATION"] = "5.1";
        break;
      case 8:
        _env["SUNSHINE_CLIENT_AUDIO_CONFIGURATION"] = "7.1";
        _env["APOLLO_CLIENT_AUDIO_CONFIGURATION"] = "7.1";
        break;
    }
    _env["SUNSHINE_CLIENT_AUDIO_SURROUND_PARAMS"] = launch_session->surround_params;
    _env["APOLLO_CLIENT_AUDIO_SURROUND_PARAMS"] = launch_session->surround_params;

    if (!_app.output.empty() && _app.output != "null"sv) {
#ifdef _WIN32
      // fopen() interprets the filename as an ANSI string on Windows, so we must convert it
      // to UTF-16 and use the wchar_t variants for proper Unicode log file path support.
      auto woutput = utf_utils::from_utf8(_app.output);

      // Use _SH_DENYNO to allow us to open this log file again for writing even if it is
      // still open from a previous execution. This is required to handle the case of a
      // detached process executing again while the previous process is still running.
      _pipe.reset(_wfsopen(woutput.c_str(), L"a", _SH_DENYNO));
#else
      _pipe.reset(fopen(_app.output.c_str(), "a"));
#endif
    }

    std::error_code ec;
    _app_prep_begin = std::begin(_app.prep_cmds);
    _app_prep_it = _app_prep_begin;

    for (; _app_prep_it != std::end(_app.prep_cmds); ++_app_prep_it) {
      auto &cmd = *_app_prep_it;

      // Skip empty commands
      if (cmd.do_cmd.empty()) {
        continue;
      }

      const auto command = prepare_command(cmd.do_cmd);
      const auto launch = resolve_launch(command, _app.working_dir, _env, cmd.elevated);
      boost::filesystem::path working_dir = launch.working_dir;
      BOOST_LOG(info) << "Executing Do Cmd: ["sv << command << "] elevated: " << cmd.elevated;
      auto child = platf::run_command(cmd.elevated, true, launch.command, working_dir, _env, _pipe.get(), ec, nullptr);

      if (!wait_for_prep_command(child, command, ec, _app.cmd.empty())) {
        if (!ec && child.valid()) {
          log_if_elevation_denied(cmd.elevated, child.exit_code());
        }
        return -1;
      }
    }

    _env["APOLLO_APP_STATUS"] = "RUNNING";

    for (auto &cmd : _app.detached) {
      const auto command = prepare_command(cmd);
      const auto launch = resolve_launch(command, _app.working_dir, _env, _app.elevated);
      boost::filesystem::path working_dir = launch.working_dir;
      BOOST_LOG(info) << "Spawning ["sv << command << "] in ["sv << working_dir << ']';
      auto child = platf::run_command(_app.elevated, true, launch.command, working_dir, _env, _pipe.get(), ec, nullptr);
      if (ec) {
        BOOST_LOG(warning) << "Couldn't spawn ["sv << command << "]: System: "sv << ec.message();
      } else {
        child.detach();
      }
    }

    if (_app.cmd.empty()) {
      BOOST_LOG(info) << "No commands configured, showing desktop..."sv;
      placebo = true;
    } else {
      const auto command = prepare_command(_app.cmd);
      const auto launch = resolve_launch(command, _app.working_dir, _env, _app.elevated);
      boost::filesystem::path working_dir = launch.working_dir;
      BOOST_LOG(info) << "Executing: ["sv << command << "] in ["sv << working_dir << ']';
      _process = platf::run_command(_app.elevated, true, launch.command, working_dir, _env, _pipe.get(), ec, &_process_group);
      if (ec) {
        BOOST_LOG(warning) << "Couldn't run ["sv << command << "]: System: "sv << ec.message();
        return -1;
      }
#ifndef _WIN32
      if (this->virtual_display) {
        platf::vdisplay::track_process_group(this->display_name, static_cast<int>(_process_group.native_handle()));
      }
#endif
    }

    _app_launch_time = std::chrono::steady_clock::now();

#ifdef _WIN32
    // Windows has always run this, even when no virtual display was created.
    const bool sync_hdr = true;
#else
    const bool sync_hdr = this->virtual_display;
#endif
    if (sync_hdr) {
      auto sync_display_hdr = [this, enable_hdr = launch_session->enable_hdr]{
        // Windows doesn't seem to be able to set HDR correctly when a display is just connected / changed resolution,
        // so we have tooggle HDR for the virtual display manually after a delay.
        auto retryInterval = 200ms;
    #ifdef _WIN32
        while (is_changing_settings_going_to_fail()) {
          if (retryInterval > 2s) {
            BOOST_LOG(warning) << "Restoring HDR settings failed due to retry timeout!";
            return;
          }
          std::this_thread::sleep_for(retryInterval);
          retryInterval *= 2;
        }
    #endif

        retryInterval = 200ms;
        while (this->display_name.empty()) {
          if (retryInterval > 2s) {
            BOOST_LOG(warning) << "Not getting current display in time! HDR will not be toggled.";
            return;
          }
          std::this_thread::sleep_for(retryInterval);
          retryInterval *= 2;
        }

        // We should have got the actual streaming display by now
        std::string currentDisplay = this->display_name;

        const auto current_hdr = platf::vdisplay::get_hdr(currentDisplay);
        if (!current_hdr) {
          BOOST_LOG(debug) << "Cannot read the HDR state of display " << currentDisplay << ", leaving HDR alone.";
          return;
        }
        initial_hdr = *current_hdr;

        if (config::video.dd.hdr_option == config::video_t::dd_t::hdr_option_e::automatic) {
          mode_changed_display = currentDisplay;

    #ifdef _WIN32
          // Try turn off HDR whatever
          // As we always have to apply the workaround by turining off HDR first
          platf::vdisplay::set_hdr(currentDisplay, false);

          if (enable_hdr) {
            if (platf::vdisplay::set_hdr(currentDisplay, true)) {
              BOOST_LOG(info) << "HDR enabled for display " << currentDisplay;
            } else {
              BOOST_LOG(info) << "HDR enable failed for display " << currentDisplay;
            }
          }
    #else
          // Hyprland applies the state as asked (no off/on workaround), and an SDR client gets SDR even when the
          // output was left in HDR.
          if (platf::vdisplay::set_hdr(currentDisplay, enable_hdr)) {
            BOOST_LOG(info) << "HDR " << (enable_hdr ? "enabled" : "disabled") << " for display " << currentDisplay;
          } else {
            BOOST_LOG(info) << "Setting HDR " << (enable_hdr ? "on" : "off") << " failed for display " << currentDisplay;
          }
    #endif
        } else if (initial_hdr) {
    #ifdef _WIN32
          if (platf::vdisplay::set_hdr(currentDisplay, false) && platf::vdisplay::set_hdr(currentDisplay, true)) {
            BOOST_LOG(info) << "HDR toggled successfully for display " << currentDisplay;
          } else {
            BOOST_LOG(info) << "HDR toggle failed for display " << currentDisplay;
          }
    #endif
        }
      };

#ifdef _WIN32
      std::thread(std::move(sync_display_hdr)).detach();
#else
      // Hyprland applies the state right away, and a detached thread would race terminate() over display_name,
      // initial_hdr and mode_changed_display (and could apply this session's HDR state to the next one's display).
      sync_display_hdr();
#endif
    }

    fg.disable();

#if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1
    system_tray::update_tray_playing(_app.name);
#endif

    return 0;
  }

  int proc_t::running() {
#ifndef _WIN32
    // On POSIX OSes, we must periodically wait for our children to avoid
    // them becoming zombies. This must be synchronized carefully with
    // calls to bp::wait() and platf::process_group_running() which both
    // invoke waitpid() under the hood.
    auto reaper = util::fail_guard([]() {
      while (waitpid(-1, nullptr, WNOHANG) > 0);
    });
#endif

    if (placebo) {
      return _app_id;
    } else if (_app.wait_all && _process_group && platf::process_group_running((std::uintptr_t) _process_group.native_handle())) {
      // The app is still running if any process in the group is still running
      return _app_id;
    } else if (_process.running()) {
      // The app is still running only if the initial process launched is still running
      return _app_id;
    } else if (_app.auto_detach && std::chrono::steady_clock::now() - _app_launch_time < 5s) {
      BOOST_LOG(info) << "App exited with code ["sv << _process.native_exit_code() << "] within 5 seconds of launch. Treating the app as a detached command."sv;
      BOOST_LOG(info) << "Adjust this behavior in the Applications tab or apps.json if this is not what you want."sv;
      placebo = true;

    #if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1
      if (_process.native_exit_code() != 0) {
        system_tray::update_tray_launch_error(proc::proc.get_last_run_app_name(), _process.native_exit_code());
      }
    #endif

      return _app_id;
    }

    // Perform cleanup actions now if needed
    if (_process) {
      terminate();
    }

    return 0;
  }

  void proc_t::resume() {
    BOOST_LOG(info) << "Session resuming for app [" << _app_name << "].";

    if (!_app.state_cmds.empty()) {
      auto exec_thread = std::thread([cmd_list = _app.state_cmds, app_working_dir = _app.working_dir, _env = _env]() mutable {

        _env["APOLLO_APP_STATUS"] = "RESUMING";

        std::error_code ec;
        auto _state_resume_it = std::begin(cmd_list);

        for (; _state_resume_it != std::end(cmd_list); ++_state_resume_it) {
          auto &cmd = *_state_resume_it;

          // Skip empty commands
          if (cmd.do_cmd.empty()) {
            continue;
          }

          const auto launch = resolve_launch(cmd.do_cmd, app_working_dir, _env, cmd.elevated);
          boost::filesystem::path working_dir = launch.working_dir;
          BOOST_LOG(info) << "Executing Resume Cmd: ["sv << cmd.do_cmd << "] elevated: " << cmd.elevated;
          auto child = platf::run_command(cmd.elevated, true, launch.command, working_dir, _env, nullptr, ec, nullptr);

          if (ec) {
            BOOST_LOG(error) << "Couldn't run ["sv << cmd.do_cmd << "]: System: "sv << ec.message();
            break;
          }

          child.wait();

          auto ret = child.exit_code();
          log_if_elevation_denied(cmd.elevated, ret);
          if (ret != 0 && ec != std::errc::permission_denied) {
            BOOST_LOG(error) << '[' << cmd.do_cmd << "] failed with code ["sv << ret << ']';
            break;
          }
        }
      });

      exec_thread.detach();
    }
  }

  void proc_t::pause() {
    if (!running()) {
      BOOST_LOG(info) << "Session already stopped, do not run pause commands.";
      return;
    }

    if (_app.terminate_on_pause) {
      BOOST_LOG(info) << "Terminating app [" << _app_name << "] when all clients are disconnected. Pause commands are skipped.";
      terminate();
      return;
    }

    BOOST_LOG(info) << "Session pausing for app [" << _app_name << "].";

    if (!_app.state_cmds.empty()) {
      auto exec_thread = std::thread([cmd_list = _app.state_cmds, app_working_dir = _app.working_dir, _env = _env]() mutable {
        _env["APOLLO_APP_STATUS"] = "PAUSING";

        std::error_code ec;
        auto _state_pause_it = std::begin(cmd_list);

        for (; _state_pause_it != std::end(cmd_list); ++_state_pause_it) {
          auto &cmd = *_state_pause_it;

          // Skip empty commands
          if (cmd.undo_cmd.empty()) {
            continue;
          }

          const auto launch = resolve_launch(cmd.undo_cmd, app_working_dir, _env, cmd.elevated);
          boost::filesystem::path working_dir = launch.working_dir;
          BOOST_LOG(info) << "Executing Pause Cmd: ["sv << cmd.undo_cmd << "] elevated: " << cmd.elevated;
          auto child = platf::run_command(cmd.elevated, true, launch.command, working_dir, _env, nullptr, ec, nullptr);

          if (ec) {
            BOOST_LOG(error) << "Couldn't run ["sv << cmd.undo_cmd << "]: System: "sv << ec.message();
            break;
          }

          child.wait();

          auto ret = child.exit_code();
          log_if_elevation_denied(cmd.elevated, ret);
          if (ret != 0 && ec != std::errc::permission_denied) {
            BOOST_LOG(error) << '[' << cmd.undo_cmd << "] failed with code ["sv << ret << ']';
            break;
          }
        }
      });

      exec_thread.detach();
    }

#if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1
    system_tray::update_tray_pausing(proc::proc.get_last_run_app_name());
#endif
  }

  void proc_t::terminate(bool immediate, bool needs_refresh) {
    input::terminate_gamepads();
    std::error_code ec;
    placebo = false;

    if (!immediate) {
      terminate_process_group(_process, _process_group, _app.exit_timeout);
    }

    _process = boost::process::v1::child();
    _process_group = boost::process::v1::group();

    _env["APOLLO_APP_STATUS"] = "TERMINATING";

    for (; _app_prep_it != _app_prep_begin; --_app_prep_it) {
      auto &cmd = *(_app_prep_it - 1);

      if (cmd.undo_cmd.empty()) {
        continue;
      }

      const auto command = prepare_command(cmd.undo_cmd);
      const auto launch = resolve_launch(command, _app.working_dir, _env, cmd.elevated);
      boost::filesystem::path working_dir = launch.working_dir;
      BOOST_LOG(info) << "Executing Undo Cmd: ["sv << command << ']';
      auto child = platf::run_command(cmd.elevated, true, launch.command, working_dir, _env, _pipe.get(), ec, nullptr);

      if (ec) {
        BOOST_LOG(warning) << "System: "sv << ec.message();
      }

      child.wait();
      auto ret = child.exit_code();
      log_if_elevation_denied(cmd.elevated, ret);

      if (ret != 0) {
        BOOST_LOG(warning) << "Return code ["sv << ret << ']';
      }
    }

    _pipe.reset();

    bool has_run = _app_id > 0;

    // Revert HDR state
    if (has_run && !mode_changed_display.empty()) {
      if (platf::vdisplay::set_hdr(mode_changed_display, initial_hdr)) {
        BOOST_LOG(info) << "HDR reverted for display " << mode_changed_display;
      } else {
        BOOST_LOG(info) << "HDR revert failed for display " << mode_changed_display;
      }
    }

#ifdef _WIN32
    bool used_virtual_display = platf::vdisplay::status() == platf::vdisplay::status_e::ok && _launch_session && _launch_session->virtual_display;
#else
    // The session's own record, not the backend's current status: a backend that failed and recovered during the
    // stream still owns this session's output, so the revert must run now (before remove()), not after the delay.
    const bool used_virtual_display = _launch_session && _launch_session->virtual_display;
#endif

#ifndef _WIN32
    // Revert before removing the virtual display: monitors disabled for the stream come back while it still exists,
    // so their workspaces return to them and remove() can give focus back to the monitor that had it. That needs the
    // first attempt now, not after dd_config_revert_delay; retries (Hyprland not answering) still come later.
    if (proc::proc.get_last_run_app_name().length() > 0 && has_run) {
      display_device::revert_configuration(!used_virtual_display);
    }
#endif

    // On Linux also when the backend is not OK now: remove() reconnects, and if it still fails the backend removes the
    // output on its next stale cleanup. Without the call it would keep the output for a session that is gone.
    if (used_virtual_display) {
      if (platf::vdisplay::remove(_launch_session->display_guid)) {
        BOOST_LOG(info) << "Virtual Display removed successfully";
      } else if (this->virtual_display) {
        BOOST_LOG(warning) << "Virtual Display remove failed";
      } else {
        BOOST_LOG(warning) << "Virtual Display remove failed, but it seems it was not created correctly either.";
      }
    }

    // Only show the Stopped notification if we actually have an app to stop
    // Since terminate() is always run when a new app has started
    if (proc::proc.get_last_run_app_name().length() > 0 && has_run) {
#ifdef _WIN32
      if (used_virtual_display) {
        display_device::reset_persistence();
      } else {
        display_device::revert_configuration();
      }
#endif

#if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1
      system_tray::update_tray_stopped(proc::proc.get_last_run_app_name());
#endif
    }

    // Load the configured output_name first
    // to prevent the value being write to empty when the initial terminate happens
    if (!has_run && initial_display.empty()) {
      initial_display = config::video.output_name;
    } else {
      // Restore output name to its original value
      config::video.output_name = initial_display;
    }

    _app_id = -1;
    _app_name.clear();
    _app = {};
    display_name.clear();
    initial_display.clear();
    mode_changed_display.clear();
    _launch_session.reset();
    virtual_display = false;
    allow_client_commands = false;

    if (_saved_input_config) {
      config::input = *_saved_input_config;
      _saved_input_config.reset();
    }

    if (needs_refresh) {
      refresh(config::stream.file_apps, false);
    }
  }

  const std::vector<ctx_t> &proc_t::get_apps() const {
    return _apps;
  }

  std::vector<ctx_t> &proc_t::get_apps() {
    return _apps;
  }

  // Gets application image from application list.
  // Returns image from assets directory if found there.
  // Returns default image if image configuration is not set.
  // Returns http content-type header compatible image type.
  std::string proc_t::get_app_image(int app_id) {
    auto iter = std::find_if(_apps.begin(), _apps.end(), [&app_id](const auto app) {
      return app.id == std::to_string(app_id);
    });
    auto app_image_path = iter == _apps.end() ? std::string() : iter->image_path;

    return validate_app_image_path(app_image_path);
  }

  std::string proc_t::get_last_run_app_name() {
    return _app_name;
  }

  std::string proc_t::get_running_app_uuid() {
    return _app.uuid;
  }

  boost::process::environment proc_t::get_env() {
    return _env;
  }

  void proc_t::update_apps_and_env(proc_t &&other) {
    if (_app_id > 0 || placebo) {
      // Preserve session-specific environment variables for the running app
      for (const auto &var : _env) {
        std::string name = var.get_name();
        if (name.starts_with("SUNSHINE_APP_") || name.starts_with("SUNSHINE_CLIENT_") || name.starts_with("APOLLO_APP_") || name.starts_with("APOLLO_CLIENT_")) {
          other._env[name] = var.to_string();
        }
      }
    }
    _env = std::move(other._env);
    _apps = std::move(other._apps);
  }

  proc_t::~proc_t() {
    // It's not safe to call terminate() here because our proc_t is a static variable
    // that may be destroyed after the Boost loggers have been destroyed. Instead,
    // we return a deinit_t to main() to handle termination when we're exiting.
    // Once we reach this point here, termination must have already happened.
    assert(!placebo);
    assert(!_process.running());
  }

  /**
   * @brief Find the closing parenthesis for an environment-variable expression.
   *
   * @param begin Iterator positioned at the opening parenthesis.
   * @param end End iterator for the expression being scanned.
   * @return Iterator for the matching closing parenthesis, or end when unmatched.
   */
  std::string_view::iterator find_match(std::string_view::iterator begin, std::string_view::iterator end) {
    int stack = 0;

    --begin;
    do {
      ++begin;
      switch (*begin) {
        case '(':
          ++stack;
          break;
        case ')':
          --stack;
      }
    } while (begin != end && stack != 0);

    if (begin == end) {
      throw std::out_of_range("Missing closing bracket \')\'");
    }
    return begin;
  }

  /**
   * @brief Parse env val.
   *
   * @param env Environment variables for the child process.
   * @param val_raw Raw value that may contain $(NAME) substitutions.
   * @return Value with recognized environment-variable substitutions expanded.
   */
  std::string parse_env_val(boost::process::v1::native_environment &env, const std::string_view &val_raw) {
    auto pos = std::begin(val_raw);
    auto dollar = std::find(pos, std::end(val_raw), '$');

    std::stringstream ss;

    while (dollar != std::end(val_raw)) {
      auto next = dollar + 1;
      if (next != std::end(val_raw)) {
        switch (*next) {
          case '(':
            {
              ss.write(pos, (dollar - pos));
              auto var_begin = next + 1;
              auto var_end = find_match(next, std::end(val_raw));
              auto var_name = std::string {var_begin, var_end};

#ifdef _WIN32
              // Windows treats environment variable names in a case-insensitive manner,
              // so we look for a case-insensitive match here. This is critical for
              // correctly appending to PATH on Windows.
              auto itr = boost::range::find_if(std::as_const(env), [&var_name](const auto &e) {
                return boost::iequals(e.get_name(), var_name);
              });
              if (itr != env.cend()) {
                // Use an existing case-insensitive match
                var_name = itr->get_name();
              }
#endif

              ss << env[var_name].to_string();

              pos = var_end + 1;
              next = var_end;

              break;
            }
          case '$':
            ss.write(pos, (next - pos));
            pos = next + 1;
            ++next;
            break;
        }

        dollar = std::find(next, std::end(val_raw), '$');
      } else {
        dollar = next;
      }
    }

    ss.write(pos, (dollar - pos));

    return ss.str();
  }

  /**
   * @brief Validates a path whether it is a valid PNG.
   * @param path The path to the PNG file.
   * @return true if the file has a valid PNG signature, false otherwise.
   */
  bool check_valid_png(const std::filesystem::path &path) {
    // PNG signature as defined in PNG specification
    // http://www.libpng.org/pub/png/spec/1.2/PNG-Structure.html
    static constexpr std::array<unsigned char, 8> PNG_SIGNATURE = {
      0x89,
      0x50,
      0x4E,
      0x47,
      0x0D,
      0x0A,
      0x1A,
      0x0A
    };

    std::ifstream file(path, std::ios::binary);
    if (!file) {
      return false;
    }

    std::array<unsigned char, 8> header;
    file.read(reinterpret_cast<char *>(header.data()), 8);

    if (file.gcount() != 8) {
      return false;
    }

    return header == PNG_SIGNATURE;
  }

  /**
   * @brief Validate app image path.
   */
  std::string validate_app_image_path(std::string app_image_path) {
    if (app_image_path.empty()) {
      return DEFAULT_APP_IMAGE_PATH;
    }

    // get the image extension and convert it to lowercase
    auto image_extension = std::filesystem::path(app_image_path).extension().string();
    boost::to_lower(image_extension);

    // return the default box image if the extension is not "png"
    if (image_extension != ".png") {
      return DEFAULT_APP_IMAGE_PATH;
    }

    // check if image is in assets directory
    if (auto full_image_path = std::filesystem::path(SUNSHINE_ASSETS_DIR) / app_image_path; std::filesystem::exists(full_image_path)) {
      // Validate PNG signature
      if (!check_valid_png(full_image_path)) {
        BOOST_LOG(warning) << "Invalid PNG file at path ["sv << full_image_path << ']';
        return DEFAULT_APP_IMAGE_PATH;
      }
      return full_image_path.string();
    }

    if (app_image_path == "./assets/steam.png") {
      // handle old default steam image definition
      return SUNSHINE_ASSETS_DIR "/steam.png";
    }

    // check if specified image exists
    if (std::error_code code; !std::filesystem::exists(app_image_path, code)) {
      // return default box image if image does not exist
      BOOST_LOG(warning) << "Couldn't find app image at path ["sv << app_image_path << ']';
      return DEFAULT_APP_IMAGE_PATH;
    }

    // Validate PNG signature
    if (!check_valid_png(app_image_path)) {
      BOOST_LOG(warning) << "Invalid PNG file at path ["sv << app_image_path << ']';
      return DEFAULT_APP_IMAGE_PATH;
    }

    // image is a png, and not in assets directory
    // return only "content-type" http header compatible image type
    return app_image_path;
  }

  /**
   * @brief Calculate the SHA-256 digest for a file.
   *
   * @param filename File path whose contents should be hashed.
   * @return Lowercase hexadecimal SHA-256 digest, or std::nullopt on read/hash failure.
   */
  std::optional<std::string> calculate_sha256(const std::string &filename) {
    crypto::md_ctx_t ctx {EVP_MD_CTX_create()};
    if (!ctx) {
      return std::nullopt;
    }

    if (!EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr)) {
      return std::nullopt;
    }

    // Read file and update calculated SHA
    std::array<char, 1024 * 16> buf;
    std::ifstream file(filename, std::ifstream::binary);
    while (file.good()) {
      file.read(buf.data(), buf.size());
      if (!EVP_DigestUpdate(ctx.get(), buf.data(), file.gcount())) {
        return std::nullopt;
      }
    }
    file.close();

    std::array<unsigned char, SHA256_DIGEST_LENGTH> result;
    if (!EVP_DigestFinal_ex(ctx.get(), result.data(), nullptr)) {
      return std::nullopt;
    }

    // Transform byte-array to string
    std::stringstream ss;
    ss << std::hex << std::setfill('0');
    for (const auto &byte : result) {
      ss << std::setw(2) << (int) byte;
    }
    return ss.str();
  }

  /**
   * @brief Calculate the CRC-32 checksum for a string.
   *
   * @param input Bytes to include in the checksum.
   * @return CRC-32 value for the input bytes.
   */
  uint32_t calculate_crc32(const std::string &input) {
    boost::crc_32_type result;
    result.process_bytes(input.data(), input.length());
    return result.checksum();
  }

  std::tuple<std::string, std::string> calculate_app_id(const std::string &app_name, std::string app_image_path, int index) {
    // Generate id by hashing name with image data if present
    std::vector<std::string> to_hash;
    to_hash.push_back(app_name);
    auto file_path = validate_app_image_path(app_image_path);
    if (file_path != DEFAULT_APP_IMAGE_PATH) {
      auto file_hash = calculate_sha256(file_path);
      if (file_hash) {
        to_hash.push_back(file_hash.value());
      } else {
        // Fallback to just hashing image path
        to_hash.push_back(file_path);
      }
    }

    // Create combined strings for hash
    std::stringstream ss;
    for_each(to_hash.begin(), to_hash.end(), [&ss](const std::string &s) {
      ss << s;
    });
    auto input_no_index = ss.str();
    ss << index;
    auto input_with_index = ss.str();

    // CRC32 then truncate to signed 32-bit range due to client limitations
    auto id_no_index = std::to_string(abs((int32_t) calculate_crc32(input_no_index)));
    auto id_with_index = std::to_string(abs((int32_t) calculate_crc32(input_with_index)));

    return std::make_tuple(id_no_index, id_with_index);
  }

  /**
   * @brief Migrate the applications stored in the file tree by merging in a new app.
   *
   * This function updates the application entries in *fileTree_p* using the data in *inputTree_p*.
   * If an app in the file tree does not have a UUID, one is generated and inserted.
   * If an app with the same UUID as the new app is found, it is replaced.
   * Additionally, empty keys (such as "prep-cmd" or "detached") and keys no longer needed ("launching", "index")
   * are removed from the input.
   *
   * Legacy versions of Sunshine/Apollo stored boolean and integer values as strings.
   * The following keys are converted:
   *   - Boolean keys: "exclude-global-prep-cmd", "elevated", "auto-detach", "wait-all",
   *                     "use-app-identity", "per-client-app-identity", "virtual-display"
   *   - Integer keys: "exit-timeout"
   *
   * A migration version is stored in the file tree (under "version") so that future changes can be applied.
   *
   * @param fileTree_p Pointer to the JSON object representing the file tree.
   * @param inputTree_p Pointer to the JSON object representing the new app.
   */
  void migrate_apps(nlohmann::json* fileTree_p, nlohmann::json* inputTree_p) {
    std::string new_app_uuid;

    if (inputTree_p) {
      // If the input contains a non-empty "uuid", use it; otherwise generate one.
      if (inputTree_p->contains("uuid") && !(*inputTree_p)["uuid"].get<std::string>().empty()) {
        new_app_uuid = (*inputTree_p)["uuid"].get<std::string>();
      } else {
        new_app_uuid = uuid_util::uuid_t::generate().string();
        (*inputTree_p)["uuid"] = new_app_uuid;
      }

      // Remove "prep-cmd" if empty.
      if (inputTree_p->contains("prep-cmd") && (*inputTree_p)["prep-cmd"].empty()) {
        inputTree_p->erase("prep-cmd");
      }

      // Remove "detached" if empty.
      if (inputTree_p->contains("detached") && (*inputTree_p)["detached"].empty()) {
        inputTree_p->erase("detached");
      }

      // Remove keys that are no longer needed.
      inputTree_p->erase("launching");
      inputTree_p->erase("index");
    }

    // Get the current apps array; if it doesn't exist, create one.
    nlohmann::json newApps = nlohmann::json::array();
    if (fileTree_p->contains("apps") && (*fileTree_p)["apps"].is_array()) {
      for (auto &app : (*fileTree_p)["apps"]) {
        // For apps without a UUID, generate one and remove "launching".
        if (!app.contains("uuid") || app["uuid"].get<std::string>().empty()) {
          app["uuid"] = uuid_util::uuid_t::generate().string();
          app.erase("launching");
          newApps.push_back(std::move(app));
        } else {
          // If an app with the same UUID as the new app is found, replace it.
          if (!new_app_uuid.empty() && app["uuid"].get<std::string>() == new_app_uuid) {
            newApps.push_back(*inputTree_p);
            new_app_uuid.clear();
          } else {
            newApps.push_back(std::move(app));
          }
        }
      }
    }
    // If the new app's UUID has not been merged yet, add it.
    if (!new_app_uuid.empty() && inputTree_p) {
      newApps.push_back(*inputTree_p);
    }
    (*fileTree_p)["apps"] = newApps;
  }

  void migration_v2(nlohmann::json& fileTree) {
    static const int this_version = 2;
    // Determine the current migration version (default to 1 if not present).
    int file_version = 1;
    if (fileTree.contains("version")) {
      try {
        file_version = fileTree["version"].get<int>();
      } catch (const std::exception& e) {
        BOOST_LOG(info) << "Cannot parse apps.json version, treating as v1: " << e.what();
      }
    }

    // If the version is less than this_version, perform legacy conversion.
    if (file_version < this_version) {
      BOOST_LOG(info) << "Migrating app list from v1 to v2...";
      migrate_apps(&fileTree, nullptr);

      // List of keys to convert to booleans.
      std::vector<std::string> boolean_keys = {
        "allow-client-commands",
        "exclude-global-prep-cmd",
        "elevated",
        "auto-detach",
        "wait-all",
        "use-app-identity",
        "per-client-app-identity",
        "virtual-display"
      };

      // List of keys to convert to integers.
      std::vector<std::string> integer_keys = {
        "exit-timeout",
        "scale-factor"
      };

      // Walk through each app and convert legacy string values.
      for (auto &app : fileTree["apps"]) {
        for (const auto &key : boolean_keys) {
          if (app.contains(key)) {
            auto& _key = app[key];
            if (_key.is_string()) {
              std::string s = _key.get<std::string>();
              std::transform(s.begin(), s.end(), s.begin(), ::tolower);  // Normalize to lowercase for comparison
              _key = (s == "true" || s == "on" || s == "yes");
            } else if (_key.is_array()) {
              // Check if the array contains at least one item and interpret the first element
              if (!_key.empty() && _key[0].is_string()) {
                std::string first = _key[0].get<std::string>();
                std::transform(first.begin(), first.end(), first.begin(), ::tolower);  // Normalize
                if (first == "on" || first == "true" || first == "yes") {
                  _key = true;
                } else if (first == "off" || first == "false" || first == "no") {
                  _key = false;
                } else {
                  _key = false;  // Default for unknown values
                }
              } else {
                _key = false;  // Treat empty arrays or non-string first elements as false
              }
            } else {
              // Fallback: Treat truthy/falsey cases
              if (_key.is_boolean()) {
                // Leave booleans as they are
              } else if (_key.is_number()) {
                _key = (_key.get<double>() != 0);  // Non-zero numbers are truthy
              } else if (_key.is_null()) {
                _key = false;  // Null is false
              } else {
                _key = !_key.empty();  // Non-empty objects/arrays are truthy, empty ones are falsey
              }
            }
          }
        }

        for (const auto &key : integer_keys) {
          if (app.contains(key) && app[key].is_string()) {
            std::string s = app[key].get<std::string>();
            app[key] = std::stoi(s);
          }
        }

        // For each entry in the "prep-cmd" and "state-cmd" arrays, convert "elevated" if necessary. Older Web UIs saved
        // it as a string in both, and the reader only takes a boolean.
        for (const auto *commands : {"prep-cmd", "state-cmd"}) {
          if (app.contains(commands) && app[commands].is_array()) {
            for (auto &prep : app[commands]) {
              if (prep.is_object() && prep.contains("elevated") && prep["elevated"].is_string()) {
                std::string s = prep["elevated"].get<std::string>();
                prep["elevated"] = (s == "true");
              }
            }
          }
        }
      }

      // Update migration version to this_version.
      fileTree["version"] = this_version;

      BOOST_LOG(info) << "Migrated app list from v1 to v2.";
    }
  }

  void migrate(nlohmann::json& fileTree, const std::string& fileName) {
    int last_version = 2;

    int file_version = 0;
    if (fileTree.contains("version")) {
      file_version = fileTree["version"].get<int>();
    }

    if (file_version < last_version) {
      migration_v2(fileTree);
      // The migrated list is used either way; a failed write only means migrating again next time.
      if (file_handler::write_file(fileName.c_str(), fileTree.dump(4)) != 0) {
        BOOST_LOG(warning) << "Couldn't save the migrated app list to "sv << fileName;
      }
    }
  }

  /**
   * @brief The "elevated" flag of a prep-cmd or state-cmd entry.
   *
   * The migration turns old string values into booleans, but a hand-edited file at version 2 can still hold one; like
   * the config parser, accept "true"/"false" and "1"/"0" rather than fail the whole app list. Anything else is not
   * elevated.
   *
   * @param command Command entry.
   */
  static bool command_elevated(const nlohmann::json &command) {
    if (!command.is_object() || !command.contains("elevated")) {
      return false;
    }
    const auto &value = command["elevated"];
    if (value.is_boolean()) {
      return value.get<bool>();
    }
    if (value.is_number()) {
      return value.get<double>() != 0;
    }
    if (value.is_string()) {
      const auto text = value.get<std::string>();
      if (text == "true" || text == "1") {
        return true;
      }
      if (text != "false" && text != "0") {
        BOOST_LOG(warning) << "Ignoring the \"elevated\" value ["sv << text << "] of a command in the app list"sv;
      }
    }
    return false;
  }

  /**
   * @brief Build the app list from the apps file, followed by the built-in entries.
   *
   * @param file_name Path of the apps file.
   * @param builtins_only Skip the file: only the built-in entries (Virtual Display, Remote Input, Terminate).
   * @return The app list, or nullopt when the file couldn't be read (never with `builtins_only`).
   */
  static std::optional<proc::proc_t> parse_apps(const std::string &file_name, bool builtins_only) {

    // Prepare environment variables.
    auto this_env = boost::this_process::environment();

    std::set<std::string> ids;
    std::vector<proc::ctx_t> apps;
    int i = 0;

    size_t fail_count = 0;
    do {
      if (builtins_only) {
        break;
      }
      // Read the JSON file into a tree.
      nlohmann::json tree;
      try {
        std::string content = file_handler::read_file(file_name.c_str());
        tree = nlohmann::json::parse(content);
      } catch (const std::exception& e) {
        // No app list rather than an empty one: refresh() then keeps the apps it has and tries the file again later
        // (e.g. while an editor is still writing it).
        BOOST_LOG(warning) << "Couldn't read apps.json properly ("sv << e.what() << "), keeping the current app list"sv;
        return std::nullopt;
      }

      try {
        migrate(tree, file_name);

        if (tree.contains("env") && tree["env"].is_object()) {
          for (auto &item : tree["env"].items()) {
            this_env[item.key()] = parse_env_val(this_env, item.value().get<std::string>());
          }
        }

        // Ensure the "apps" array exists.
        if (!tree.contains("apps") || !tree["apps"].is_array()) {
          BOOST_LOG(warning) << "No apps were defined in apps.json!!!"sv;
          break;
        }

        // Iterate over each application in the "apps" array.
        for (auto &app_node : tree["apps"]) {
          proc::ctx_t ctx;
          ctx.idx = std::to_string(i);
          ctx.uuid = app_node.at("uuid");

          // Build the list of preparation commands.
          std::vector<proc::cmd_t> prep_cmds;
          bool exclude_global_prep = app_node.value("exclude-global-prep-cmd", false);
          if (!exclude_global_prep) {
            prep_cmds.reserve(config::sunshine.prep_cmds.size());
            for (auto &prep_cmd : config::sunshine.prep_cmds) {
              auto do_cmd = parse_env_val(this_env, prep_cmd.do_cmd);
              auto undo_cmd = parse_env_val(this_env, prep_cmd.undo_cmd);
              prep_cmds.emplace_back(
                std::move(do_cmd),
                std::move(undo_cmd),
                std::move(prep_cmd.elevated)
              );
            }
          }
          if (app_node.contains("prep-cmd") && app_node["prep-cmd"].is_array()) {
            for (auto &prep_node : app_node["prep-cmd"]) {
              std::string do_cmd = parse_env_val(this_env, prep_node.value("do", ""));
              std::string undo_cmd = parse_env_val(this_env, prep_node.value("undo", ""));
              bool elevated = command_elevated(prep_node);
              prep_cmds.emplace_back(
                std::move(do_cmd),
                std::move(undo_cmd),
                std::move(elevated)
              );
            }
          }

          // Build the list of pause/resume commands.
          std::vector<proc::cmd_t> state_cmds;
          bool exclude_global_state_cmds = app_node.value("exclude-global-state-cmd", false);
          if (!exclude_global_state_cmds) {
            state_cmds.reserve(config::sunshine.state_cmds.size());
            for (auto &state_cmd : config::sunshine.state_cmds) {
              auto do_cmd = parse_env_val(this_env, state_cmd.do_cmd);
              auto undo_cmd = parse_env_val(this_env, state_cmd.undo_cmd);
              state_cmds.emplace_back(
                std::move(do_cmd),
                std::move(undo_cmd),
                std::move(state_cmd.elevated)
              );
            }
          }
          if (app_node.contains("state-cmd") && app_node["state-cmd"].is_array()) {
            for (auto &prep_node : app_node["state-cmd"]) {
              std::string do_cmd = parse_env_val(this_env, prep_node.value("do", ""));
              std::string undo_cmd = parse_env_val(this_env, prep_node.value("undo", ""));
              bool elevated = command_elevated(prep_node);
              state_cmds.emplace_back(
                std::move(do_cmd),
                std::move(undo_cmd),
                std::move(elevated)
              );
            }
          }

          // Build the list of detached commands.
          std::vector<std::string> detached;
          if (app_node.contains("detached") && app_node["detached"].is_array()) {
            for (auto &detached_val : app_node["detached"]) {
              detached.emplace_back(parse_env_val(this_env, detached_val.get<std::string>()));
            }
          }

          // Process other fields.
          if (app_node.contains("output"))
            ctx.output = parse_env_val(this_env, app_node.value("output", ""));
          std::string name = parse_env_val(this_env, app_node.value("name", ""));
          if (app_node.contains("cmd"))
            ctx.cmd = parse_env_val(this_env, app_node.value("cmd", ""));
          if (app_node.contains("working-dir")) {
            ctx.working_dir = parse_env_val(this_env, app_node.value("working-dir", ""));
    #ifdef _WIN32
            // The working directory, unlike the command itself, should not be quoted.
            boost::erase_all(ctx.working_dir, "\"");
            ctx.working_dir += '\\';
    #endif
          }
          if (app_node.contains("image-path"))
            ctx.image_path = parse_env_val(this_env, app_node.value("image-path", ""));

          ctx.elevated = app_node.value("elevated", false);
          ctx.auto_detach = app_node.value("auto-detach", true);
          ctx.wait_all = app_node.value("wait-all", true);
          ctx.exit_timeout = std::chrono::seconds { app_node.value("exit-timeout", 5) };
          ctx.virtual_display = app_node.value("virtual-display", false);
          ctx.scale_factor = app_node.value("scale-factor", 100);
          ctx.use_app_identity = app_node.value("use-app-identity", false);
          ctx.per_client_app_identity = app_node.value("per-client-app-identity", false);
          ctx.allow_client_commands = app_node.value("allow-client-commands", true);
          ctx.terminate_on_pause = app_node.value("terminate-on-pause", false);
          ctx.gamepad = app_node.value("gamepad", "");

          // Calculate a unique application id.
          auto possible_ids = calculate_app_id(name, ctx.image_path, i++);
          if (ids.count(std::get<0>(possible_ids)) == 0) {
            ctx.id = std::get<0>(possible_ids);
          } else {
            ctx.id = std::get<1>(possible_ids);
          }
          ids.insert(ctx.id);

          ctx.name = std::move(name);
          ctx.prep_cmds = std::move(prep_cmds);
          ctx.state_cmds = std::move(state_cmds);
          ctx.detached = std::move(detached);

          apps.emplace_back(std::move(ctx));
        }

        fail_count = 0;
      } catch (std::exception &e) {
        BOOST_LOG(error) << "Error happened during app loading: "sv << e.what();

        fail_count += 1;

        if (fail_count >= 3) {
          // No hope for recovering
          BOOST_LOG(warning) << "Couldn't parse/migrate apps.json properly! Apps will not be loaded."sv;
          break;
        }

        BOOST_LOG(warning) << "App format is still invalid! Trying to re-migrate the app list..."sv;

        // Always try migrating from scratch when error happened
        tree["version"] = 0;

        try {
          migrate(tree, file_name);
        } catch (std::exception &e) {
          BOOST_LOG(error) << "Error happened during migration: "sv << e.what();
          break;
        }

        this_env = boost::this_process::environment();
        ids.clear();
        apps.clear();
        i = 0;

        continue;
      }

      break;
    } while (fail_count < 3);

    if (fail_count > 0) {
      BOOST_LOG(warning) << "No applications configured, adding fallback Desktop entry.";
      proc::ctx_t ctx;
      ctx.idx = std::to_string(i);
      ctx.uuid = FALLBACK_DESKTOP_UUID; // Placeholder UUID
      ctx.name = "Desktop (fallback)";
      ctx.image_path = parse_env_val(this_env, "desktop-alt.png");
      ctx.virtual_display = false;
      ctx.scale_factor = 100;
      ctx.use_app_identity = false;
      ctx.per_client_app_identity = false;
      ctx.allow_client_commands = false;
      ctx.terminate_on_pause = false;

      ctx.elevated = false;
      ctx.auto_detach = true;
      ctx.wait_all = false; // Desktop doesn't have a specific command to wait for
      ctx.exit_timeout = 5s;

      // Calculate unique ID
      auto possible_ids = calculate_app_id(ctx.name, ctx.image_path, i++);
      if (ids.count(std::get<0>(possible_ids)) == 0) {
        // Avoid using index to generate id if possible
        ctx.id = std::get<0>(possible_ids);
      } else {
        // Fallback to include index on collision
        ctx.id = std::get<1>(possible_ids);
      }
      ids.insert(ctx.id);

      apps.emplace_back(std::move(ctx));
    }

    // Virtual Display entry
    if (platf::vdisplay::status() == platf::vdisplay::status_e::ok) {
      proc::ctx_t ctx;
      ctx.idx = std::to_string(i);
      ctx.uuid = VIRTUAL_DISPLAY_UUID;
      ctx.name = "Virtual Display";
      ctx.image_path = parse_env_val(this_env, "virtual_desktop.png");
      ctx.virtual_display = true;
      ctx.scale_factor = 100;
      ctx.use_app_identity = false;
      ctx.per_client_app_identity = false;
      ctx.allow_client_commands = false;
      ctx.terminate_on_pause = false;

      ctx.elevated = false;
      ctx.auto_detach = true;
      ctx.wait_all = false;
      ctx.exit_timeout = 5s;

      auto possible_ids = calculate_app_id(ctx.name, ctx.image_path, i++);
      if (ids.count(std::get<0>(possible_ids)) == 0) {
        // Avoid using index to generate id if possible
        ctx.id = std::get<0>(possible_ids);
      }
      else {
        // Fallback to include index on collision
        ctx.id = std::get<1>(possible_ids);
      }
      ids.insert(ctx.id);

      apps.emplace_back(std::move(ctx));
    }

    if (config::input.enable_input_only_mode) {
      // Input Only entry
      {
        proc::ctx_t ctx;
        ctx.idx = std::to_string(i);
        ctx.uuid = REMOTE_INPUT_UUID;
        ctx.name = "Remote Input";
        ctx.image_path = parse_env_val(this_env, "input_only.png");
        ctx.virtual_display = false;
        ctx.scale_factor = 100;
        ctx.use_app_identity = false;
        ctx.per_client_app_identity = false;
        ctx.allow_client_commands = false;
        ctx.terminate_on_pause = true; // There's no need to keep an active input only session ongoing

        ctx.elevated = false;
        ctx.auto_detach = true;
        ctx.wait_all = true;
        ctx.exit_timeout = 5s;

        auto possible_ids = calculate_app_id(ctx.name, ctx.image_path, i++);
        if (ids.count(std::get<0>(possible_ids)) == 0) {
          // Avoid using index to generate id if possible
          ctx.id = std::get<0>(possible_ids);
        }
        else {
          // Fallback to include index on collision
          ctx.id = std::get<1>(possible_ids);
        }
        ids.insert(ctx.id);

        input_only_app_id_str = ctx.id;
        input_only_app_id = util::from_view(ctx.id);

        apps.emplace_back(std::move(ctx));
      }

      // Terminate entry
      {
        proc::ctx_t ctx;
        ctx.idx = std::to_string(i);
        ctx.uuid = TERMINATE_APP_UUID;
        ctx.name = "Terminate";
        ctx.image_path = parse_env_val(this_env, "terminate.png");
        ctx.virtual_display = false;
        ctx.scale_factor = 100;
        ctx.use_app_identity = false;
        ctx.per_client_app_identity = false;
        ctx.allow_client_commands = false;
        ctx.terminate_on_pause = false;

        ctx.elevated = false;
        ctx.auto_detach = true;
        ctx.wait_all = true;
        ctx.exit_timeout = 5s;

        auto possible_ids = calculate_app_id(ctx.name, ctx.image_path, i++);
        if (ids.count(std::get<0>(possible_ids)) == 0) {
          // Avoid using index to generate id if possible
          ctx.id = std::get<0>(possible_ids);
        }
        else {
          // Fallback to include index on collision
          ctx.id = std::get<1>(possible_ids);
        }
        // ids.insert(ctx.id);

        terminate_app_id_str = ctx.id;
        terminate_app_id = util::from_view(ctx.id);

        apps.emplace_back(std::move(ctx));
      }
    }

    return proc::proc_t {
      std::move(this_env),
      std::move(apps)
    };
  }

  std::optional<proc::proc_t> parse(const std::string &file_name) {
    return parse_apps(file_name, false);
  }

  /**
   * @brief Reload the application list and re-initialise the virtual display backend.
   *
   * The apps file is parsed again only when it changed since it was last parsed (or was never parsed), unless
   * `needs_terminate` asks for a full reload. When an app is running, only the cached app list and environment are
   * updated: the active process state is kept so the running session can still be terminated properly.
   *
   * An optional is used rather than a bare file_time_type because value-initialized
   * file_time_type{} is not a reliable "never parsed" sentinel. On some toolchains
   * (e.g. MSYS2 UCRT64 GCC 16.2), file_time_type::clock::now() compares
   * less-or-equal to file_time_type{}, which would cause the initial parse to be skipped.
   *
   * @param file_name Path of the apps file.
   * @param needs_terminate Terminate the running app first (Apollo).
   */
  void refresh(const std::string &file_name, bool needs_terminate) {
    static std::optional<std::filesystem::file_time_type> last_apps_file_update;  ///< Timestamp of the last successful apps.json parse, or nullopt if never parsed.

    if (needs_terminate) {
      proc.terminate(false, false);
    }

    std::error_code ec;
    auto current_time = std::filesystem::last_write_time(file_name, ec);

    // Only skip parsing when we have a known-good timestamp and the file hasn't changed
    if (!needs_terminate && last_apps_file_update && !ec && current_time == *last_apps_file_update) {
      // A session's virtual display that could not be removed at its end still goes once the backend answers.
      platf::vdisplay::cleanup_stale(true);
      return;
    }

    // (Re)initialise the virtual display backend, retrying a few times while it is starting up.
    // A platform without virtual display support reports `unavailable` and is not retried.
    size_t fail_count = 0;
    while (fail_count < 5 && platf::vdisplay::status() != platf::vdisplay::status_e::ok) {
      const auto status = platf::vdisplay::init();
      if (status == platf::vdisplay::status_e::ok || status == platf::vdisplay::status_e::unavailable) {
        break;
      }

      fail_count += 1;
      std::this_thread::sleep_for(1s);
    }

    // There is no watchdog on Linux: remove virtual displays a crashed earlier run left behind.
    // Displays of the current session are kept.
    if (platf::vdisplay::status() == platf::vdisplay::status_e::ok) {
      platf::vdisplay::cleanup_stale();
    }

    // parse() may rewrite the file (Apollo migrates app ids to UUIDs), and someone else may replace it meanwhile. Only
    // record a timestamp the parsed list was read at: when the file changed during the read, read it again.
    auto proc_opt = proc::parse(file_name);
    for (int reread = 0; proc_opt && reread < 3; ++reread) {
      std::error_code after_ec;
      const auto after_read = std::filesystem::last_write_time(file_name, after_ec);
      if (after_ec || ec || after_read == current_time) {
        break;
      }
      current_time = after_read;
      proc_opt = proc::parse(file_name);
    }

    if (proc_opt) {
      proc.update_apps_and_env(std::move(*proc_opt));
      last_apps_file_update = current_time;
    } else if (proc.get_apps().empty()) {
      // Nothing loaded yet (first start): offer the built-in entries meanwhile. The timestamp stays unrecorded, so the
      // next refresh reads the file again.
      proc.update_apps_and_env(std::move(*parse_apps(file_name, true)));
    }
  }
}  // namespace proc
