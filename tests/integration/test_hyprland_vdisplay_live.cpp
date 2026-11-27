/**
 * @file tests/integration/test_hyprland_vdisplay_live.cpp
 * @brief Test platf::vdisplay on a live Hyprland session, if one is running.
 *
 * Creates the virtual display for a random identity (APOLLO-<8 random hex digits>) at 2560x1600@120 through
 * platf::vdisplay::create(), checks Hyprland and Wayland capture see it, removes it and checks it is gone.
 * Only runs in the private headless Hyprland of scripts/hyprland/test-live.sh; skipped when it does not answer, or
 * when APOLLO_SKIP_LIVE_HYPRLAND is set.
 */
#include "../tests_common.h"

#ifdef SUNSHINE_BUILD_WAYLAND

  // test includes
  #include "../unit/platform/private_hyprland.h"

  // standard includes
  #include <algorithm>
  #include <cstdlib>

  // local includes
  #include <src/platform/linux/hyprland/ipc.h>
  #include <src/platform/linux/hyprland/vdisplay.h>
  #include <src/platform/linux/wayland.h>
  #include <src/platform/vdisplay.h>

namespace {
  /**
   * @brief Removes the output when the test ends, including on assertion failure.
   */
  struct vdisplay_guard_t {
    const hyprland::ipc_t &ipc;
    uuid_util::uuid_t identity;
    std::string name;

    ~vdisplay_guard_t() {
      platf::vdisplay::remove(identity);
      ipc.remove_output(name);  // in case the backend lost track of it; fails harmlessly if already gone
    }
  };

  std::optional<hyprland::monitor_info_t> find_monitor(const hyprland::ipc_t &ipc, const std::string &name) {
    for (auto &m : ipc.monitors()) {
      if (m.name == name) {
        return m;
      }
    }
    return std::nullopt;
  }

  struct HyprlandVdisplayLiveTest: PlatformTestSuite {};
}  // namespace

// Bugs caught: 1, False positives: 1
TEST_F(HyprlandVdisplayLiveTest, CreateStreamableOutputAtClientModeAndRemoveIt) {
  // Creates and reconfigures outputs: never on the desktop session.
  if (!test_wl::in_private_hyprland()) {
    GTEST_SKIP() << "Needs the private headless Hyprland of scripts/hyprland/test-live.sh";
  }
  if (std::getenv("APOLLO_SKIP_LIVE_HYPRLAND")) {
    GTEST_SKIP() << "APOLLO_SKIP_LIVE_HYPRLAND is set";
  }
  auto ipc = hyprland::ipc_t::connect();
  if (!ipc) {
    GTEST_SKIP() << "no live Hyprland instance found";
  }
  ASSERT_EQ(platf::vdisplay::init(), platf::vdisplay::status_e::ok);

  const auto identity = uuid_util::uuid_t::generate();
  const auto name = hyprland::vdisplay_output_name(identity);
  ASSERT_FALSE(find_monitor(*ipc, name)) << name << " already exists";
  vdisplay_guard_t guard {*ipc, identity, name};

  ASSERT_EQ(platf::vdisplay::create(identity, "Live test", {2560, 1600, 120000}), name);
  EXPECT_EQ(platf::vdisplay::output_name_for(name), name);

  // create() only returns once the mode is applied, so no polling here.
  auto monitor = find_monitor(*ipc, name);
  ASSERT_TRUE(monitor) << name << " missing from monitors()";
  EXPECT_EQ(monitor->width, 2560);
  EXPECT_EQ(monitor->height, 1600);
  EXPECT_NEAR(monitor->refresh_hz, 120.0, 0.05);
  EXPECT_DOUBLE_EQ(monitor->scale, 1.0);
  EXPECT_FALSE(monitor->disabled);

  // Wayland capture can select it by name.
  const auto names = platf::display_names(platf::mem_type_e::system);
  EXPECT_NE(std::ranges::find(names, name), names.end()) << name << " not among the Wayland outputs";

  // The mode change process.cpp makes right after create() is a no-op, and a different mode applies.
  EXPECT_TRUE(platf::vdisplay::set_mode(name, {2560, 1600, 120000}, false));
  EXPECT_TRUE(platf::vdisplay::set_mode(name, {1920, 1080, 59940}, false));
  monitor = find_monitor(*ipc, name);
  ASSERT_TRUE(monitor);
  EXPECT_EQ(monitor->width, 1920);
  EXPECT_EQ(monitor->height, 1080);
  // Hyprland snaps 59.94 to the 60 Hz mode a headless output lists.
  EXPECT_NEAR(monitor->refresh_hz, 59.94, 1.0);

  EXPECT_TRUE(platf::vdisplay::remove(identity));
  EXPECT_FALSE(find_monitor(*ipc, name)) << name << " still exists after remove()";
}

// Bugs caught: 0, False positives: 0
TEST_F(HyprlandVdisplayLiveTest, HdrFollowsSetHdrAndSurvivesModeChanges) {
  // Creates and reconfigures outputs: never on the desktop session.
  if (!test_wl::in_private_hyprland()) {
    GTEST_SKIP() << "Needs the private headless Hyprland of scripts/hyprland/test-live.sh";
  }
  if (std::getenv("APOLLO_SKIP_LIVE_HYPRLAND")) {
    GTEST_SKIP() << "APOLLO_SKIP_LIVE_HYPRLAND is set";
  }
  auto ipc = hyprland::ipc_t::connect();
  if (!ipc) {
    GTEST_SKIP() << "no live Hyprland instance found";
  }
  ASSERT_EQ(platf::vdisplay::init(), platf::vdisplay::status_e::ok);

  const auto identity = uuid_util::uuid_t::generate();
  const auto name = hyprland::vdisplay_output_name(identity);
  vdisplay_guard_t guard {*ipc, identity, name};
  ASSERT_EQ(platf::vdisplay::create(identity, "Live HDR test", {1920, 1080, 60000}), name);

  // A fresh virtual display is SDR; physical monitors are not ours to read or change.
  EXPECT_EQ(platf::vdisplay::get_hdr(name), false);
  EXPECT_EQ(platf::vdisplay::get_hdr("DP-3"), std::nullopt);

  // set_hdr() only returns once Hyprland shows the HDR preset.
  ASSERT_TRUE(platf::vdisplay::set_hdr(name, true));
  EXPECT_EQ(platf::vdisplay::get_hdr(name), true);
  auto monitor = find_monitor(*ipc, name);
  ASSERT_TRUE(monitor);
  EXPECT_EQ(monitor->cm_preset, "hdr");
  std::cout << name << " in HDR: format " << monitor->current_format << std::endl;

  // Wayland clients see a PQ / BT.2020 output with the luminances of the rule.
  wl::output_color_t color;
  if (color.open(name)) {
    EXPECT_TRUE(color.is_hdr()) << wl::describe(*color.description());
    SS_HDR_METADATA metadata;
    ASSERT_TRUE(wl::fill_hdr_metadata(*color.description(), metadata));
    EXPECT_EQ(metadata.maxDisplayLuminance, 1000);
    EXPECT_EQ(metadata.maxFrameAverageLightLevel, 400);
  }

  // A mode change keeps HDR.
  EXPECT_TRUE(platf::vdisplay::set_mode(name, {1280, 720, 60000}, false));
  EXPECT_EQ(platf::vdisplay::get_hdr(name), true);

  ASSERT_TRUE(platf::vdisplay::set_hdr(name, false));
  EXPECT_EQ(platf::vdisplay::get_hdr(name), false);

  EXPECT_TRUE(platf::vdisplay::remove(identity));
}

#endif
