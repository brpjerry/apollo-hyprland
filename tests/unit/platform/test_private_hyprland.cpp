/**
 * @file tests/unit/platform/test_private_hyprland.cpp
 * @brief Tests for the check that keeps live tests away from the desktop compositor.
 */
// test includes
#include "../../tests_common.h"
#include "private_hyprland.h"

// standard includes
#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

namespace {
  /**
   * @brief Sets environment variables for one test and restores them afterwards.
   */
  class environment_t {
  public:
    environment_t() {
      for (std::size_t x = 0; x < names.size(); ++x) {
        if (const char *value = std::getenv(names[x])) {
          saved[x] = value;
        }
      }
    }

    ~environment_t() {
      for (std::size_t x = 0; x < names.size(); ++x) {
        if (saved[x]) {
          setenv(names[x], saved[x]->c_str(), 1);
        } else {
          unsetenv(names[x]);
        }
      }
    }

    environment_t(const environment_t &) = delete;
    environment_t &operator=(const environment_t &) = delete;

    /**
     * @brief Set the three variables the check reads.
     *
     * @param private_dir APOLLO_HEADLESS_HYPRLAND_DIR.
     * @param runtime_dir XDG_RUNTIME_DIR.
     * @param signature HYPRLAND_INSTANCE_SIGNATURE.
     */
    static void set(const std::string &private_dir, const std::string &runtime_dir, const std::string &signature) {
      setenv("APOLLO_HEADLESS_HYPRLAND_DIR", private_dir.c_str(), 1);
      setenv("XDG_RUNTIME_DIR", runtime_dir.c_str(), 1);
      setenv("HYPRLAND_INSTANCE_SIGNATURE", signature.c_str(), 1);
    }

  private:
    static constexpr std::array names {"APOLLO_HEADLESS_HYPRLAND_DIR", "XDG_RUNTIME_DIR", "HYPRLAND_INSTANCE_SIGNATURE"};
    std::array<std::optional<std::string>, 3> saved;
  };
}  // namespace

// Bugs caught: 0, False positives: 0
TEST(PrivateHyprlandTest, AdmitsOnlyTheHarnessInstance) {
  environment_t environment;
  // A fresh directory of our own: a reused path could hold a stale marker, and remove_all() must not hit anything else.
  auto path = (std::filesystem::temp_directory_path() / "apollo-private-hyprland-XXXXXX").string();
  ASSERT_NE(::mkdtemp(path.data()), nullptr);
  const std::filesystem::path dir {path};

  // Empty variables compare equal, and the Hyprland IPC would then use the desktop's runtime directory.
  environment_t::set("", "", "desktop");
  EXPECT_FALSE(test_wl::in_private_hyprland());

  // A directory without the harness marker.
  environment_t::set(path, path, "private");
  EXPECT_FALSE(test_wl::in_private_hyprland());

  std::ofstream {dir / ".apollo-headless-hyprland"};
  EXPECT_TRUE(test_wl::in_private_hyprland());

  // The runtime directory is the desktop's, or there is no instance.
  environment_t::set(path, "/run/user/1000", "private");
  EXPECT_FALSE(test_wl::in_private_hyprland());
  environment_t::set(path, path, "");
  EXPECT_FALSE(test_wl::in_private_hyprland());

  std::filesystem::remove_all(dir);
}
