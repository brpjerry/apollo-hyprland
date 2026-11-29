/**
 * @file src/platform/linux/input/touch_pen.h
 * @brief What the per-client libvirtualhid touch screen and pen tablet get for a client event on Linux (HYP-24).
 * @details libvirtualhid's Linux touch screen and pen tablet take Sunshine's events as they are, which libinput gets
 *          wrong in a few cases. These functions adjust the events before they reach the devices:
 *          - touch hover is not a touch (Linux touch screens have no hover): a hover over nothing is dropped, and a
 *            hover over a contact that is down lifts it;
 *          - a contact with unknown pressure (0) gets half pressure;
 *          - a pen with an unknown tool keeps the tool it had (a pen at first), so it still comes into proximity;
 *          - a pen contact with unknown pressure still puts the tip down (libinput decides contact by pressure);
 *          - events without a position (leaving, cancels) keep the last position instead of jumping to 0,0;
 *          - a button-only event only changes buttons (see pen_buttons_only()).
 *          Palm cancels, contact area, pen rotation and the pen leaving proximity are done by the devices themselves,
 *          with Apollo's libvirtualhid patch (patches/libvirtualhid-0001-*.patch).
 */
#pragma once

// standard includes
#include <cstdint>
#include <optional>
#include <string>

// local includes
#include "src/platform/common.h"

namespace platf::touch_pen {
  /**
   * @brief The touch event for the device.
   * @param touch Client event.
   * @param contact_down Whether the event's pointer has a contact down on the device.
   * @return The event to submit, or nullopt to drop it.
   */
  std::optional<touch_input_t> touch_event(const touch_input_t &touch, bool contact_down);

  /**
   * @brief What the pen tablet remembers between events.
   */
  struct pen_state_t {
    std::uint8_t tool = LI_TOOL_TYPE_PEN;  ///< Tool of the last event that named one.
    float x = 0;  ///< Last known position.
    float y = 0;  ///< Last known position.
    bool in_proximity = false;  ///< Whether the last event left the tool over the device.
  };

  /**
   * @brief Whether a pen event only changes buttons: the device must not move, lift or land the tool for it.
   * @param pen Client event.
   * @return True for LI_TOUCH_EVENT_BUTTON_ONLY.
   */
  bool pen_buttons_only(const pen_input_t &pen);

  /**
   * @brief The pen event for the device.
   * @param pen Client event (not a button-only one).
   * @param state Updated with the event's tool and position.
   * @return The event to submit.
   */
  pen_input_t pen_event(const pen_input_t &pen, pen_state_t &state);

  /**
   * @brief Whether a pen event brings a tool other than the one the device has in proximity.
   * @details The old tool then has to leave before the event's button changes are submitted: libvirtualhid submits
   *          them first, and would otherwise press a button on the old tool and again on the new one. The device's
   *          tool is what it last accepted, not what the client last asked for, so a leave or swap that failed is
   *          tried again by the next event.
   * @param device_tool LI_TOOL_TYPE_* the device last accepted in proximity, or nullopt when it has none.
   * @param after State after pen_event() applied the event.
   * @return True when the event keeps a tool in proximity and it is not the device's.
   */
  bool pen_tool_changes(std::optional<std::uint8_t> device_tool, const pen_state_t &after);

  /**
   * @brief Whether the device still has a tool in proximity that the client took out.
   * @details The client's leave failed on the device. A button-only event must retry it first: the button would
   *          otherwise be pressed on the old tool and again on the next tool that comes in.
   * @param device_tool LI_TOOL_TYPE_* the device last accepted in proximity, or nullopt when it has none.
   * @param state The client's pen state.
   * @return True when the client has no tool in proximity and the device has one.
   */
  bool pen_exit_pending(std::optional<std::uint8_t> device_tool, const pen_state_t &state);

  /**
   * @brief Suffix for a client's device names, unique on the host, e.g. " (client 4242-3)".
   * @details Hyprland binds devices to an output by name, so clients must not share names, not even with the clients
   * of another Apollo process on the same compositor: the process id keeps them apart.
   * @param process_id Id of this process.
   * @param client_id Client number within the process.
   * @return The suffix.
   */
  std::string client_device_suffix(int process_id, int client_id);
}  // namespace platf::touch_pen
