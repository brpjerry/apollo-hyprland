/**
 * @file tests/unit/platform/private_hyprland.h
 * @brief Check that live tests run in the private headless Hyprland of scripts/hyprland/test-live.sh.
 */
#pragma once

// standard includes
#include <cstdlib>
#include <filesystem>
#include <string_view>
#include <system_error>

namespace test_wl {

  /**
   * @brief Whether the tests run in the private headless Hyprland of scripts/hyprland/test-live.sh, which gives it its
   *        own XDG_RUNTIME_DIR. Tests that create or reconfigure outputs must skip otherwise: in a desktop session they
   *        would change the user's compositor.
   * @details Fails closed: the directory must be set, be the runtime directory and hold the marker the harness writes
   *          (run-headless-hyprland.sh), and an instance signature must be set. Empty variables would let the Hyprland
   *          IPC fall back to the desktop's runtime directory.
   * @return True inside the private instance.
   */
  inline bool in_private_hyprland() {
    const char *private_dir = std::getenv("APOLLO_HEADLESS_HYPRLAND_DIR");
    const char *runtime_dir = std::getenv("XDG_RUNTIME_DIR");
    const char *signature = std::getenv("HYPRLAND_INSTANCE_SIGNATURE");
    if (!private_dir || !*private_dir || !runtime_dir || std::string_view {private_dir} != runtime_dir || !signature || !*signature) {
      return false;
    }
    std::error_code ec;
    return std::filesystem::is_regular_file(std::filesystem::path {private_dir} / ".apollo-headless-hyprland", ec);
  }

}  // namespace test_wl
