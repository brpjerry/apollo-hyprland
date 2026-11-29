/**
 * @file tests/unit/platform/linux/test_virtualhid_uinput_devices.cpp
 * @brief Verify what libvirtualhid's Linux touch screen and pen tablet (with Apollo's libvirtualhid patch) send:
 *        palm cancels, contact area, pen rotation and proximity.
 * @details libvirtualhid's test hooks run the uinput devices on a pipe (the events they write) and on a fake libevdev
 *          (the capabilities they declare), so no uinput device is created. What libinput makes of these events is
 *          checked by TouchPenUinputTest, which needs real uinput.
 */

// test includes
#include "../../../tests_common.h"

#ifdef __linux__

  // standard includes
  #include <algorithm>
  #include <cstddef>
  #include <cstdint>
  #include <optional>
  #include <vector>

  // platform includes
  #include <linux/input.h>
  #include <unistd.h>

  // lib includes
  #include <fixtures/linux_backend_test_hooks.hpp>

namespace {
  using lvh::detail::test::LinuxInputEventRecord;
  using frame_t = std::vector<LinuxInputEventRecord>;

  /**
   * @brief Split events into frames, each ending before its SYN_REPORT.
   * @param events Events in the order the device wrote them.
   * @return The frames.
   */
  std::vector<frame_t> frames(const std::vector<LinuxInputEventRecord> &events) {
    std::vector<frame_t> out {{}};
    for (const auto &event : events) {
      if (event.type == EV_SYN && event.code == SYN_REPORT) {
        out.emplace_back();
      } else {
        out.back().push_back(event);
      }
    }
    // Nothing may be left unsent after the last SYN_REPORT.
    EXPECT_TRUE(out.back().empty()) << out.back().size() << " events after the last SYN_REPORT";
    out.pop_back();
    return out;
  }

  /**
   * @brief Position of an event in a frame.
   * @param frame Frame to search.
   * @param type Event type.
   * @param code Event code.
   * @param value Event value.
   * @return Index of the first match, or -1.
   */
  int find(const frame_t &frame, std::uint16_t type, std::uint16_t code, std::int32_t value) {
    const auto it = std::ranges::find_if(frame, [&](const auto &event) {
      return event.type == type && event.code == code && event.value == value;
    });
    return it == frame.end() ? -1 : static_cast<int>(it - frame.begin());
  }

  /**
   * @brief Value of the last event with a code in a frame.
   * @param frame Frame to search.
   * @param type Event type.
   * @param code Event code.
   * @return The value, or nullopt when the frame has no such event.
   */
  std::optional<std::int32_t> value(const frame_t &frame, std::uint16_t type, std::uint16_t code) {
    std::optional<std::int32_t> out;
    for (const auto &event : frame) {
      if (event.type == type && event.code == code) {
        out = event.value;
      }
    }
    return out;
  }

  /**
   * @brief Absolute axis declared by a fake libevdev device.
   * @param device Device definition.
   * @param code ABS_* code.
   * @return The axis, or nullptr.
   */
  const lvh::detail::test::LinuxLibevdevEventCode *abs_axis(const lvh::detail::test::LinuxLibevdevCreationResult &device, std::uint32_t code) {
    const auto it = std::ranges::find_if(device.event_codes, [code](const auto &event_code) {
      return event_code.type == EV_ABS && event_code.code == code;
    });
    return it == device.event_codes.end() ? nullptr : &*it;
  }

  /**
   * @brief A touch contact in the middle of a 1920x1080 viewport.
   * @param id Contact id.
   * @param major Major axis in viewport pixels.
   * @param minor Minor axis in viewport pixels.
   * @param orientation Degrees clockwise from vertical.
   * @return The contact.
   */
  lvh::TouchContact contact(std::int32_t id, float major = 0.0F, float minor = 0.0F, std::int32_t orientation = 0) {
    lvh::TouchContact out;
    out.id = id;
    out.x = 0.5F;
    out.y = 0.5F;
    out.pressure = 0.5F;
    out.orientation = orientation;
    out.viewport.width = 1920;
    out.viewport.height = 1080;
    out.contact_major_axis = major;
    out.contact_minor_axis = minor;
    return out;
  }

  /**
   * @brief Release a contact.
   * @param id Contact id.
   * @param transition How it ends.
   * @return The step.
   */
  lvh::detail::test::LinuxTouchStep release(std::int32_t id, lvh::PointerTransition transition) {
    return {.contact = contact(id), .release = transition};
  }

  /**
   * @brief A pen tool state.
   * @param tool Tool.
   * @param transition Transition.
   * @param pressure Pressure, or negative for a hover.
   * @param rotation Barrel rotation, or negative when unknown.
   * @return The step.
   */
  lvh::detail::test::LinuxPenStep tool_step(lvh::PenToolType tool, lvh::PointerTransition transition = lvh::PointerTransition::update, float pressure = -1.0F, float rotation = -1.0F) {
    lvh::PenToolState state;
    state.tool = tool;
    state.x = 0.25F;
    state.y = 0.25F;
    state.pressure = pressure;
    state.distance = pressure < 0.0F ? 0.5F : -1.0F;
    state.rotation = rotation;
    state.transition = transition;
    return {.state = state};
  }

  /**
   * @brief A pen button change.
   * @param button Button.
   * @param pressed Whether it is pressed.
   * @return The step.
   */
  lvh::detail::test::LinuxPenStep button_step(lvh::PenButton button, bool pressed) {
    return {.button = std::pair {button, pressed}};
  }
}  // namespace

// Bugs caught: 0, False positives: 0
TEST(VirtualHidUinputDevicesTest, TouchScreenDeclaresContactAreaAndToolType) {
  const auto touchscreen = lvh::detail::test::linux_uinput_create_fake_libevdev_device(lvh::DeviceType::touchscreen);
  ASSERT_TRUE(touchscreen.status.ok()) << touchscreen.status.message();
  for (const auto code : {ABS_MT_TOUCH_MAJOR, ABS_MT_TOUCH_MINOR}) {
    const auto *axis = abs_axis(touchscreen, code);
    ASSERT_NE(axis, nullptr) << code;
    EXPECT_EQ(axis->minimum, 0);
    EXPECT_EQ(axis->maximum, 19200);  // The position units (19200 x 10800)
  }
  const auto *tool_type = abs_axis(touchscreen, ABS_MT_TOOL_TYPE);
  ASSERT_NE(tool_type, nullptr);
  EXPECT_EQ(tool_type->maximum, MT_TOOL_MAX);
  ASSERT_NE(abs_axis(touchscreen, ABS_MT_ORIENTATION), nullptr);

  // The trackpad has no palms or contact area: libinput would use them for its own palm and thumb detection.
  const auto trackpad = lvh::detail::test::linux_uinput_create_fake_libevdev_device(lvh::DeviceType::trackpad);
  ASSERT_TRUE(trackpad.status.ok()) << trackpad.status.message();
  EXPECT_EQ(abs_axis(trackpad, ABS_MT_TOOL_TYPE), nullptr);
  EXPECT_EQ(abs_axis(trackpad, ABS_MT_TOUCH_MAJOR), nullptr);
}

// Bugs caught: 0, False positives: 0
TEST(VirtualHidUinputDevicesTest, PenTabletDeclaresRotation) {
  const auto pen_tablet = lvh::detail::test::linux_uinput_create_fake_libevdev_device(lvh::DeviceType::pen_tablet);
  ASSERT_TRUE(pen_tablet.status.ok()) << pen_tablet.status.message();
  const auto *rotation = abs_axis(pen_tablet, ABS_Z);
  ASSERT_NE(rotation, nullptr);
  EXPECT_EQ(rotation->minimum, 0);
  EXPECT_EQ(rotation->maximum, 359);  // One unit per degree
}

// Bugs caught: 0, False positives: 0
TEST(VirtualHidUinputDevicesTest, CancelledTouchIsAPalm) {
  const auto result = lvh::detail::test::linux_uinput_touchscreen_steps_pipe({
    {.contact = contact(1)},
    release(1, lvh::PointerTransition::cancel),
    {.contact = contact(2)},
    release(2, lvh::PointerTransition::release),
    {.contact = contact(3)},
    release(3, lvh::PointerTransition::leave),
  });
  ASSERT_TRUE(result.status.ok()) << result.status.message();
  const auto f = frames(result.events);
  ASSERT_EQ(f.size(), 6u);

  // The cancel turns the contact into a palm before it lifts, in one frame: libinput cancels it.
  EXPECT_EQ(find(f[0], EV_ABS, ABS_MT_TOOL_TYPE, MT_TOOL_PALM), -1);
  const auto palm = find(f[1], EV_ABS, ABS_MT_TOOL_TYPE, MT_TOOL_PALM);
  const auto lift = find(f[1], EV_ABS, ABS_MT_TRACKING_ID, -1);
  ASSERT_GE(palm, 0);
  ASSERT_GE(lift, 0);
  EXPECT_LT(palm, lift);

  // The next contact in that slot is a finger again, before its tracking id starts.
  const auto finger = find(f[2], EV_ABS, ABS_MT_TOOL_TYPE, MT_TOOL_FINGER);
  ASSERT_GE(finger, 0);
  const auto tracking = find(f[2], EV_ABS, ABS_MT_TRACKING_ID, 1);
  ASSERT_GE(tracking, 0);
  EXPECT_LT(finger, tracking);

  // A lift and a hover leaving are not palms, and the slot needs no reset afterwards.
  EXPECT_FALSE(value(f[3], EV_ABS, ABS_MT_TOOL_TYPE));
  EXPECT_GE(find(f[3], EV_ABS, ABS_MT_TRACKING_ID, -1), 0);
  EXPECT_FALSE(value(f[4], EV_ABS, ABS_MT_TOOL_TYPE));
  EXPECT_FALSE(value(f[5], EV_ABS, ABS_MT_TOOL_TYPE));
}

// Bugs caught: 0, False positives: 0
TEST(VirtualHidUinputDevicesTest, CancelAllLeavesNoPalmBehind) {
  // Two contacts cancelled: both become palms, and both slots are fingers again for the next contacts.
  const auto result = lvh::detail::test::linux_uinput_touchscreen_steps_pipe({
    {.contact = contact(1)},
    {.contact = contact(2)},
    release(1, lvh::PointerTransition::cancel),
    release(2, lvh::PointerTransition::cancel),
    {.contact = contact(3)},
    {.contact = contact(4)},
  });
  ASSERT_TRUE(result.status.ok()) << result.status.message();
  const auto f = frames(result.events);
  ASSERT_EQ(f.size(), 6u);
  EXPECT_GE(find(f[2], EV_ABS, ABS_MT_TOOL_TYPE, MT_TOOL_PALM), 0);
  EXPECT_GE(find(f[3], EV_ABS, ABS_MT_TOOL_TYPE, MT_TOOL_PALM), 0);
  EXPECT_GE(find(f[3], EV_KEY, BTN_TOUCH, 0), 0);
  EXPECT_GE(find(f[4], EV_ABS, ABS_MT_TOOL_TYPE, MT_TOOL_FINGER), 0);
  EXPECT_GE(find(f[5], EV_ABS, ABS_MT_TOOL_TYPE, MT_TOOL_FINGER), 0);
}

// Bugs caught: 0, False positives: 0
TEST(VirtualHidUinputDevicesTest, TouchCarriesItsContactArea) {
  const auto result = lvh::detail::test::linux_uinput_touchscreen_steps_pipe({
    // 30 x 20 pixels, major axis vertical: 10 device units per pixel either way on a 16:9 viewport.
    {.contact = contact(1, 30.0F, 20.0F, 0)},
    // Unknown minor axis: a round contact.
    {.contact = contact(1, 30.0F, 0.0F, 0)},
    // Unknown area.
    {.contact = contact(1)},
  });
  ASSERT_TRUE(result.status.ok()) << result.status.message();
  const auto f = frames(result.events);
  ASSERT_EQ(f.size(), 3u);
  EXPECT_EQ(value(f[0], EV_ABS, ABS_MT_TOUCH_MAJOR), 300);
  EXPECT_EQ(value(f[0], EV_ABS, ABS_MT_TOUCH_MINOR), 200);
  EXPECT_EQ(value(f[1], EV_ABS, ABS_MT_TOUCH_MAJOR), 300);
  EXPECT_EQ(value(f[1], EV_ABS, ABS_MT_TOUCH_MINOR), 300);
  EXPECT_EQ(value(f[2], EV_ABS, ABS_MT_TOUCH_MAJOR), 0);
  EXPECT_EQ(value(f[2], EV_ABS, ABS_MT_TOUCH_MINOR), 0);
}

// Bugs caught: 0, False positives: 0
TEST(VirtualHidUinputDevicesTest, ContactAreaFollowsOrientationOnASquareViewport) {
  // A square viewport has more device units per pixel on X (19200 / 1000) than on Y (10800 / 1000), so the axes
  // depend on which way the ellipse points.
  auto vertical = contact(1, 30.0F, 20.0F, 0);
  vertical.viewport.width = vertical.viewport.height = 1000;
  auto horizontal = vertical;
  horizontal.orientation = 90;
  const auto result = lvh::detail::test::linux_uinput_touchscreen_steps_pipe({{.contact = vertical}, {.contact = horizontal}});
  ASSERT_TRUE(result.status.ok()) << result.status.message();
  const auto f = frames(result.events);
  ASSERT_EQ(f.size(), 2u);
  // Vertical: major 30 * 10.8 = 324 and minor 20 * 19.2 = 384, reported larger first.
  EXPECT_EQ(value(f[0], EV_ABS, ABS_MT_TOUCH_MAJOR), 384);
  EXPECT_EQ(value(f[0], EV_ABS, ABS_MT_TOUCH_MINOR), 324);
  // The longer axis is the horizontal one now, and the orientation says so.
  EXPECT_EQ(value(f[0], EV_ABS, ABS_MT_ORIENTATION), 90);
  // Horizontal: major 30 * 19.2 = 576 and minor 20 * 10.8 = 216.
  EXPECT_EQ(value(f[1], EV_ABS, ABS_MT_TOUCH_MAJOR), 576);
  EXPECT_EQ(value(f[1], EV_ABS, ABS_MT_TOUCH_MINOR), 216);
  EXPECT_EQ(value(f[1], EV_ABS, ABS_MT_ORIENTATION), 90);
}

// Bugs caught: 0, False positives: 0
TEST(VirtualHidUinputDevicesTest, ContactAreaScalesTheWholeEllipse) {
  // A 30 pixel circle on the square viewport is 576 x 324 on the device, whichever way the client says it points.
  auto circle = contact(1, 30.0F, 30.0F, 45);
  circle.viewport.width = circle.viewport.height = 1000;
  // On a 16:9 viewport the scales are equal: a tilted ellipse keeps its axes and direction.
  const auto tilted = contact(2, 30.0F, 20.0F, 30);
  const auto tilted_left = contact(3, 30.0F, 20.0F, -30);
  // Without a contact area the orientation is passed on as it is.
  const auto no_area = contact(4, 0.0F, 0.0F, 45);
  const auto result = lvh::detail::test::linux_uinput_touchscreen_steps_pipe({
    {.contact = circle},
    {.contact = tilted},
    {.contact = tilted_left},
    {.contact = no_area},
  });
  ASSERT_TRUE(result.status.ok()) << result.status.message();
  const auto f = frames(result.events);
  ASSERT_EQ(f.size(), 4u);
  EXPECT_EQ(value(f[0], EV_ABS, ABS_MT_TOUCH_MAJOR), 576);
  EXPECT_EQ(value(f[0], EV_ABS, ABS_MT_TOUCH_MINOR), 324);
  EXPECT_EQ(value(f[0], EV_ABS, ABS_MT_ORIENTATION), 90);
  EXPECT_EQ(value(f[1], EV_ABS, ABS_MT_TOUCH_MAJOR), 300);
  EXPECT_EQ(value(f[1], EV_ABS, ABS_MT_TOUCH_MINOR), 200);
  EXPECT_EQ(value(f[1], EV_ABS, ABS_MT_ORIENTATION), 30);
  EXPECT_EQ(value(f[2], EV_ABS, ABS_MT_ORIENTATION), -30);
  EXPECT_EQ(value(f[3], EV_ABS, ABS_MT_ORIENTATION), 45);
}

// Bugs caught: 0, False positives: 0
TEST(VirtualHidUinputDevicesTest, PenRotationIsAbsZ) {
  using enum lvh::PenToolType;
  const auto result = lvh::detail::test::linux_uinput_pen_tablet_steps_pipe({
    tool_step(pen, lvh::PointerTransition::update, -1.0F, 30.0F),
    tool_step(pen, lvh::PointerTransition::update, -1.0F, 359.6F),
    tool_step(pen, lvh::PointerTransition::update, -1.0F, -1.0F),
  });
  ASSERT_TRUE(result.status.ok()) << result.status.message();
  const auto f = frames(result.events);
  ASSERT_EQ(f.size(), 3u);
  // libinput reports ABS_Z as (value + 90) mod 360 degrees.
  EXPECT_EQ(value(f[0], EV_ABS, ABS_Z), 300);
  EXPECT_EQ(value(f[1], EV_ABS, ABS_Z), 270);  // 360 is 0
  // Unknown rotation leaves the axis alone.
  EXPECT_FALSE(value(f[2], EV_ABS, ABS_Z));
}

// Bugs caught: 0, False positives: 0
TEST(VirtualHidUinputDevicesTest, PenStartsUpright) {
  using enum lvh::PenToolType;
  // A client that never knows the rotation: the pen is upright (0 degrees), not at a raw 0 (90 degrees in libinput).
  const auto result = lvh::detail::test::linux_uinput_pen_tablet_steps_pipe({tool_step(pen), tool_step(pen)});
  ASSERT_TRUE(result.status.ok()) << result.status.message();
  const auto f = frames(result.events);
  ASSERT_EQ(f.size(), 2u);
  EXPECT_EQ(value(f[0], EV_ABS, ABS_Z), 270);
  EXPECT_FALSE(value(f[1], EV_ABS, ABS_Z));
}

// Bugs caught: 0, False positives: 0
TEST(VirtualHidUinputDevicesTest, PenLeavesProximity) {
  using enum lvh::PenToolType;
  using enum lvh::PointerTransition;
  const auto result = lvh::detail::test::linux_uinput_pen_tablet_steps_pipe({
    tool_step(pen),
    tool_step(pen, leave),
    tool_step(unchanged),
    tool_step(unchanged, update, 0.5F),
    tool_step(unchanged, cancel),
    tool_step(unchanged, cancel),
  });
  ASSERT_TRUE(result.status.ok()) << result.status.message();
  const auto f = frames(result.events);
  // The second cancel finds the pen out of proximity already and sends nothing.
  ASSERT_EQ(f.size(), 5u);

  EXPECT_GE(find(f[0], EV_KEY, BTN_TOOL_PEN, 1), 0);
  // Leaving: the tool goes out of proximity, without moving it.
  EXPECT_GE(find(f[1], EV_KEY, BTN_TOOL_PEN, 0), 0);
  EXPECT_FALSE(value(f[1], EV_ABS, ABS_X));
  // The next event brings the same tool back, though the client did not name it.
  EXPECT_GE(find(f[2], EV_KEY, BTN_TOOL_PEN, 1), 0);
  EXPECT_GE(find(f[3], EV_KEY, BTN_TOUCH, 1), 0);
  EXPECT_FALSE(value(f[3], EV_KEY, BTN_TOOL_PEN));
  // A cancel during contact lifts the tip and leaves proximity.
  EXPECT_GE(find(f[4], EV_KEY, BTN_TOUCH, 0), 0);
  EXPECT_GE(find(f[4], EV_ABS, ABS_PRESSURE, 0), 0);
  EXPECT_GE(find(f[4], EV_KEY, BTN_TOOL_PEN, 0), 0);
}

// Bugs caught: 0, False positives: 0
TEST(VirtualHidUinputDevicesTest, PenButtonsFollowProximity) {
  using enum lvh::PenToolType;
  using enum lvh::PointerTransition;
  const auto result = lvh::detail::test::linux_uinput_pen_tablet_steps_pipe({
    // Out of proximity: the press waits for the tool.
    button_step(lvh::PenButton::secondary, true),
    tool_step(pen),
    button_step(lvh::PenButton::primary, true),
    tool_step(pen, leave),
    tool_step(pen),
    button_step(lvh::PenButton::primary, false),
  });
  ASSERT_TRUE(result.status.ok()) << result.status.message();
  const auto f = frames(result.events);
  ASSERT_EQ(f.size(), 5u);

  // In: the held button is pressed in the tool's first frame, after the tool.
  const auto tool_in = find(f[0], EV_KEY, BTN_TOOL_PEN, 1);
  const auto held = find(f[0], EV_KEY, BTN_STYLUS2, 1);
  ASSERT_GE(tool_in, 0);
  ASSERT_GE(held, 0);
  EXPECT_LT(tool_in, held);
  EXPECT_GE(find(f[1], EV_KEY, BTN_STYLUS, 1), 0);
  // Out: the buttons are released before the tool goes.
  const auto tool_out = find(f[2], EV_KEY, BTN_TOOL_PEN, 0);
  ASSERT_GE(tool_out, 0);
  EXPECT_LT(find(f[2], EV_KEY, BTN_STYLUS, 0), tool_out);
  EXPECT_LT(find(f[2], EV_KEY, BTN_STYLUS2, 0), tool_out);
  EXPECT_GE(find(f[2], EV_KEY, BTN_STYLUS, 0), 0);
  EXPECT_GE(find(f[2], EV_KEY, BTN_STYLUS2, 0), 0);
  // Back in: still held, so pressed again.
  EXPECT_GE(find(f[3], EV_KEY, BTN_STYLUS, 1), 0);
  EXPECT_GE(find(f[3], EV_KEY, BTN_STYLUS2, 1), 0);
  ASSERT_EQ(f[4].size(), 1u);
  EXPECT_EQ(find(f[4], EV_KEY, BTN_STYLUS, 0), 0);
}

// Bugs caught: 0, False positives: 0
TEST(VirtualHidUinputDevicesTest, ButtonPressedOutOfProximityGoesToTheNextTool) {
  // What the Linux input does when a client switches tools and presses a button in the same event: the pen leaves
  // first, so the press reaches the eraser only.
  using enum lvh::PenToolType;
  using enum lvh::PointerTransition;
  const auto result = lvh::detail::test::linux_uinput_pen_tablet_steps_pipe({
    tool_step(pen),
    tool_step(pen, leave),
    button_step(lvh::PenButton::primary, true),
    tool_step(eraser),
  });
  ASSERT_TRUE(result.status.ok()) << result.status.message();
  const auto f = frames(result.events);
  ASSERT_EQ(f.size(), 3u);
  EXPECT_FALSE(value(f[0], EV_KEY, BTN_STYLUS));
  EXPECT_FALSE(value(f[1], EV_KEY, BTN_STYLUS));
  const auto eraser_in = find(f[2], EV_KEY, BTN_TOOL_RUBBER, 1);
  ASSERT_GE(eraser_in, 0);
  EXPECT_GT(find(f[2], EV_KEY, BTN_STYLUS, 1), eraser_in);
}

// Bugs caught: 0, False positives: 1
TEST(VirtualHidUinputDevicesTest, FailedProximityOutIsSentAgain) {
  using enum lvh::PenToolType;
  using enum lvh::PointerTransition;
  const auto clean = lvh::detail::test::linux_uinput_pen_tablet_steps_fake({tool_step(pen), tool_step(pen, leave)}, -1);
  ASSERT_GE(clean.events.size(), 2u);
  ASSERT_EQ(clean.events.back().type, EV_SYN);
  ASSERT_EQ(clean.events[clean.events.size() - 2].code, BTN_TOOL_PEN);
  const auto failing_sync = static_cast<int>(clean.events.size());

  // The tool's release fails: still in proximity, so the second leave sends the whole frame again.
  auto result = lvh::detail::test::linux_uinput_pen_tablet_steps_fake({tool_step(pen), tool_step(pen, leave), tool_step(pen, leave)}, failing_sync - 1);
  ASSERT_EQ(result.statuses.size(), 3u);
  EXPECT_TRUE(result.statuses[0].ok());
  EXPECT_FALSE(result.statuses[1].ok());
  EXPECT_TRUE(result.statuses[2].ok()) << result.statuses[2].message();
  ASSERT_GE(result.events.size(), clean.events.size());
  auto f = frames({result.events.begin() + (failing_sync - 2), result.events.end()});
  ASSERT_EQ(f.size(), 1u);
  EXPECT_GE(find(f[0], EV_KEY, BTN_TOOL_PEN, 0), 0);

  // Only its SYN_REPORT fails: the device has the release, so the second leave only ends the frame.
  result = lvh::detail::test::linux_uinput_pen_tablet_steps_fake({tool_step(pen), tool_step(pen, leave), tool_step(pen, leave)}, failing_sync);
  ASSERT_EQ(result.statuses.size(), 3u);
  EXPECT_FALSE(result.statuses[1].ok());
  EXPECT_TRUE(result.statuses[2].ok()) << result.statuses[2].message();
  ASSERT_GE(result.events.size(), clean.events.size());
  f = frames({result.events.begin() + (failing_sync - 1), result.events.end()});
  ASSERT_EQ(f.size(), 1u);
  EXPECT_TRUE(f[0].empty());
}

// Bugs caught: 0, False positives: 0
TEST(VirtualHidUinputDevicesTest, PenComingBackAfterAnUnsyncedLeaveEntersAgain) {
  using enum lvh::PenToolType;
  using enum lvh::PointerTransition;
  // The write that fails is the SYN_REPORT ending the leave's frame; the release before it was written.
  const auto clean = lvh::detail::test::linux_uinput_pen_tablet_steps_fake({tool_step(pen), tool_step(pen, leave)}, -1);
  ASSERT_FALSE(clean.events.empty());
  const auto failing_sync = static_cast<int>(clean.events.size());

  const auto result = lvh::detail::test::linux_uinput_pen_tablet_steps_fake(
    {
      tool_step(pen),
      tool_step(pen, leave),
      button_step(lvh::PenButton::primary, true),
      tool_step(pen),
    },
    failing_sync
  );
  ASSERT_EQ(result.statuses.size(), 4u);
  EXPECT_FALSE(result.statuses[1].ok());
  EXPECT_TRUE(result.statuses[2].ok());
  EXPECT_TRUE(result.statuses[3].ok()) << result.statuses[3].message();
  ASSERT_GE(result.events.size(), clean.events.size());
  const std::vector after_failure(result.events.begin() + (failing_sync - 1), result.events.end());
  const auto f = frames(after_failure);
  // The leave's frame is ended on its own, then the same pen comes back in, with the button pressed while it was
  // leaving.
  ASSERT_EQ(f.size(), 2u);
  EXPECT_TRUE(f[0].empty());
  const auto tool_in = find(f[1], EV_KEY, BTN_TOOL_PEN, 1);
  ASSERT_GE(tool_in, 0);
  EXPECT_GT(find(f[1], EV_KEY, BTN_STYLUS, 1), tool_in);
}

// Bugs caught: 0, False positives: 0
TEST(VirtualHidUinputDevicesTest, ButtonWaitsForAnUnsyncedEntry) {
  using enum lvh::PenToolType;
  // The write that fails is the SYN_REPORT ending the pen's entry frame; the pen's tool event was written.
  const auto clean = lvh::detail::test::linux_uinput_pen_tablet_steps_fake({tool_step(pen)}, -1);
  ASSERT_FALSE(clean.events.empty());
  ASSERT_EQ(clean.events.back().type, EV_SYN);
  const auto failing_sync = static_cast<int>(clean.events.size());
  const auto stylus_presses = [](const std::vector<LinuxInputEventRecord> &events) {
    return std::ranges::count_if(events, [](const auto &event) {
      return event.type == EV_KEY && event.code == BTN_STYLUS && event.value == 1;
    });
  };

  // The eraser replaces the pen before its entry was synced: the press reaches the eraser only.
  auto result = lvh::detail::test::linux_uinput_pen_tablet_steps_fake({tool_step(pen), button_step(lvh::PenButton::primary, true), tool_step(eraser)}, failing_sync);
  ASSERT_EQ(result.statuses.size(), 3u);
  EXPECT_FALSE(result.statuses[0].ok());
  EXPECT_TRUE(result.statuses[2].ok()) << result.statuses[2].message();
  EXPECT_EQ(stylus_presses(result.events), 1);
  const auto eraser_in = std::ranges::find_if(result.events, [](const auto &event) {
    return event.type == EV_KEY && event.code == BTN_TOOL_RUBBER && event.value == 1;
  });
  const auto pressed = std::ranges::find_if(result.events, [](const auto &event) {
    return event.type == EV_KEY && event.code == BTN_STYLUS && event.value == 1;
  });
  EXPECT_LT(eraser_in, pressed);

  // The same pen's next state completes its entry, with the press; a release after that is sent at once.
  result = lvh::detail::test::linux_uinput_pen_tablet_steps_fake(
    {
      tool_step(pen),
      button_step(lvh::PenButton::primary, true),
      tool_step(pen),
      button_step(lvh::PenButton::primary, false),
    },
    failing_sync
  );
  ASSERT_EQ(result.statuses.size(), 4u);
  EXPECT_TRUE(result.statuses[2].ok()) << result.statuses[2].message();
  EXPECT_TRUE(result.statuses[3].ok()) << result.statuses[3].message();
  ASSERT_GE(result.events.size(), clean.events.size());
  const auto f = frames({result.events.begin() + (failing_sync - 1), result.events.end()});
  ASSERT_EQ(f.size(), 2u);
  EXPECT_GE(find(f[0], EV_KEY, BTN_STYLUS, 1), 0);
  EXPECT_GE(find(f[1], EV_KEY, BTN_STYLUS, 0), 0);
}

// Bugs caught: 0, False positives: 0
TEST(VirtualHidUinputDevicesTest, CancelThatFailsKeepsTheContact) {
  // The write that fails is the palm, before the contact's tracking id ends.
  const auto clean = lvh::detail::test::linux_uinput_touchscreen_steps_fake({{.contact = contact(1)}, release(1, lvh::PointerTransition::cancel)}, -1);
  const auto palm = std::ranges::find_if(clean.events, [](const auto &event) {
    return event.type == EV_ABS && event.code == ABS_MT_TOOL_TYPE && event.value == MT_TOOL_PALM;
  });
  ASSERT_NE(palm, clean.events.end());
  const auto failing_write = static_cast<int>(palm - clean.events.begin()) + 1;

  const auto result = lvh::detail::test::linux_uinput_touchscreen_steps_fake(
    {{.contact = contact(1)}, release(1, lvh::PointerTransition::cancel), release(1, lvh::PointerTransition::cancel)},
    failing_write
  );
  ASSERT_EQ(result.statuses.size(), 3u);
  EXPECT_FALSE(result.statuses[1].ok());
  EXPECT_TRUE(result.statuses[2].ok()) << result.statuses[2].message();
  // The retried cancel still finds the contact, and lifts it as a palm.
  ASSERT_GE(result.events.size(), static_cast<std::size_t>(failing_write - 1));
  const auto f = frames({result.events.begin() + (failing_write - 1), result.events.end()});
  ASSERT_EQ(f.size(), 1u);
  EXPECT_GE(find(f[0], EV_ABS, ABS_MT_TOOL_TYPE, MT_TOOL_PALM), 0);
  EXPECT_GE(find(f[0], EV_ABS, ABS_MT_TRACKING_ID, -1), 0);
}

// Bugs caught: 0, False positives: 0
TEST(VirtualHidUinputDevicesTest, PenReturningAfterAPartialExitKeepsItsButton) {
  using enum lvh::PenToolType;
  using enum lvh::PointerTransition;
  // The write that fails is the pen's release in the leave's frame; the button's release before it was written.
  const auto clean = lvh::detail::test::linux_uinput_pen_tablet_steps_fake({tool_step(pen), button_step(lvh::PenButton::primary, true), tool_step(pen, leave)}, -1);
  const auto tool_out = std::ranges::find_if(clean.events, [](const auto &event) {
    return event.type == EV_KEY && event.code == BTN_TOOL_PEN && event.value == 0;
  });
  ASSERT_NE(tool_out, clean.events.end());
  const auto failing_write = static_cast<int>(tool_out - clean.events.begin()) + 1;

  // The same pen comes back with the button still held.
  const auto result = lvh::detail::test::linux_uinput_pen_tablet_steps_fake(
    {tool_step(pen), button_step(lvh::PenButton::primary, true), tool_step(pen, leave), tool_step(pen)},
    failing_write
  );
  ASSERT_EQ(result.statuses.size(), 4u);
  EXPECT_FALSE(result.statuses[2].ok());
  EXPECT_TRUE(result.statuses[3].ok()) << result.statuses[3].message();
  ASSERT_GE(result.events.size(), static_cast<std::size_t>(failing_write - 1));
  const auto f = frames({result.events.begin() + (failing_write - 1), result.events.end()});
  // The exit is finished in its own frame, then the pen comes in with the button pressed again.
  ASSERT_EQ(f.size(), 2u);
  EXPECT_GE(find(f[0], EV_KEY, BTN_TOOL_PEN, 0), 0);
  const auto tool_in = find(f[1], EV_KEY, BTN_TOOL_PEN, 1);
  ASSERT_GE(tool_in, 0);
  EXPECT_GT(find(f[1], EV_KEY, BTN_STYLUS, 1), tool_in);
}

// Bugs caught: 0, False positives: 0
TEST(VirtualHidUinputDevicesTest, ButtonReleasedDuringAnUnsyncedEntryEndsReleased) {
  using enum lvh::PenToolType;
  // Pressed before the pen comes in, so its entry presses it; that entry's SYN_REPORT fails.
  const auto clean = lvh::detail::test::linux_uinput_pen_tablet_steps_fake({button_step(lvh::PenButton::primary, true), tool_step(pen)}, -1);
  ASSERT_FALSE(clean.events.empty());
  ASSERT_EQ(clean.events.back().type, EV_SYN);
  const auto failing_sync = static_cast<int>(clean.events.size());
  const auto last_stylus = [](const std::vector<LinuxInputEventRecord> &events) {
    std::optional<std::int32_t> out;
    for (const auto &event : events) {
      if (event.type == EV_KEY && event.code == BTN_STYLUS) {
        out = event.value;
      }
    }
    return out;
  };

  // Released while the entry is pending, then the pen's next state completes the entry: the button ends up.
  for (const auto next : {pen, eraser}) {
    const auto result = lvh::detail::test::linux_uinput_pen_tablet_steps_fake(
      {button_step(lvh::PenButton::primary, true), tool_step(pen), button_step(lvh::PenButton::primary, false), tool_step(next)},
      failing_sync
    );
    ASSERT_EQ(result.statuses.size(), 4u);
    EXPECT_FALSE(result.statuses[1].ok());
    EXPECT_TRUE(result.statuses[3].ok()) << result.statuses[3].message();
    EXPECT_EQ(last_stylus(result.events), std::optional<std::int32_t> {0}) << static_cast<int>(next);
  }
}

// Bugs caught: 0, False positives: 0
TEST(VirtualHidUinputDevicesTest, SequenceThatFillsThePipeFails) {
  // More events than the pipe holds: the device reports the failed write instead of blocking the test. A pipe
  // holds 16 pages by default, and every update writes at least its SYN_REPORT.
  const auto pipe_bytes = 16 * static_cast<std::size_t>(::getpagesize());
  const std::vector steps(pipe_bytes / sizeof(input_event) + 1, tool_step(lvh::PenToolType::pen));
  const auto result = lvh::detail::test::linux_uinput_pen_tablet_steps_pipe(steps);
  EXPECT_FALSE(result.status.ok());
}

// Bugs caught: 0, False positives: 0
TEST(VirtualHidUinputDevicesTest, PenToolChangeLeavesProximityFirst) {
  using enum lvh::PenToolType;
  const auto result = lvh::detail::test::linux_uinput_pen_tablet_steps_pipe({tool_step(pen), tool_step(eraser)});
  ASSERT_TRUE(result.status.ok()) << result.status.message();
  const auto f = frames(result.events);
  ASSERT_EQ(f.size(), 3u);
  // libinput needs the pen out in its own frame before the eraser comes in.
  EXPECT_GE(find(f[1], EV_KEY, BTN_TOOL_PEN, 0), 0);
  EXPECT_FALSE(value(f[1], EV_KEY, BTN_TOOL_RUBBER));
  EXPECT_GE(find(f[2], EV_KEY, BTN_TOOL_RUBBER, 1), 0);
  EXPECT_FALSE(value(f[2], EV_KEY, BTN_TOOL_PEN));
}

#endif
