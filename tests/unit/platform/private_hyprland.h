/**
 * @file tests/unit/platform/private_hyprland.h
 * @brief Check that live tests run in the private headless Hyprland of scripts/hyprland/test-live.sh.
 */
#pragma once

// standard includes
#include <cstdlib>
#include <string>

namespace test_wl {

  /**
   * @brief Whether the tests run in the private headless Hyprland of scripts/hyprland/test-live.sh, which gives it its
   *        own XDG_RUNTIME_DIR. Tests that create or reconfigure outputs must skip otherwise: in a desktop session they
   *        would change the user's compositor.
   * @return True inside the private instance.
   */
  inline bool in_private_hyprland() {
    const char *private_dir = std::getenv("APOLLO_HEADLESS_HYPRLAND_DIR");
    const char *runtime_dir = std::getenv("XDG_RUNTIME_DIR");
    return private_dir && runtime_dir && std::string {private_dir} == runtime_dir && std::getenv("HYPRLAND_INSTANCE_SIGNATURE");
  }

}  // namespace test_wl
