/**
 * @file src/platform/linux/misc.h
 * @brief Miscellaneous declarations for Linux.
 */
#pragma once

// standard includes
#include <atomic>
#include <chrono>
#include <fcntl.h>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unistd.h>
#include <vector>

// local includes
#include "src/utility.h"

#ifndef DOXYGEN
KITTY_USING_MOVE_T(file_t, int, -1, {
  if (el >= 0) {
    close(el);
  }
});
#else
/**
 * @brief Move-only wrapper for a POSIX file descriptor.
 */
class file_t;
#endif

/**
 * @brief Enumerates supported window system options.
 */
enum class window_system_e {
  NONE,  ///< No window system
  X11,  ///< X11
  WAYLAND,  ///< Wayland
};

extern window_system_e window_system;  ///< Window system.

namespace dyn {
  /**
   * @brief Opaque shared-library handle returned by the dynamic loader.
   */
  struct library_t;

  /**
   * @brief Generic GLX procedure pointer returned by the loader.
   */
  using apiproc = void (*)(void);

  /**
   * @brief Load named functions from an open shared library.
   * @param handle Library whose symbols are queried.
   * @param funcs Function pointer destinations and corresponding symbol names.
   * @param strict Whether missing symbols make the operation fail.
   * @return Zero on success or minus one when a required symbol is missing.
   */
  int load(library_t *handle, const std::vector<std::tuple<apiproc *, const char *>> &funcs, bool strict = true);
  /**
   * @brief Open the first available shared library from a nonempty list.
   * @return Open library handle, or null if none could be loaded.
   */
  library_t *handle(const std::vector<const char *> &libs);

}  // namespace dyn

#ifdef SUNSHINE_BUILD_PORTAL
namespace portal {
  /**
   * @brief Check if a Portal restore token already exists on disk.
   *
   * @return True if a saved token was found.
   */
  bool has_saved_token();

  /**
   * @brief Clear a restore token if it already exists on disk.
   */
  void clear_saved_token();

  /**
   * @brief Get path of the XDG Portal restore token.
   *
   * @return Path of token that may include the session desktop as a suffix (e.g. .gnome, .kde).
   */
  std::filesystem::path get_saved_token_path();

  #ifdef SUNSHINE_TESTS
  /**
   * @brief Resolve and migrate a saved token using isolated test inputs.
   *
   * @param directory Directory containing test tokens.
   * @param desktop Session desktop used to select the token suffix.
   * @return Path of the selected test token.
   */
  std::filesystem::path get_saved_token_path_for_testing(const std::filesystem::path &directory, const std::string &desktop);

  /**
   * @brief Override the token path used by portal persistence in unit tests.
   *
   * @param path Token path used by load, save, clear and existence checks.
   */
  void set_saved_token_path_for_testing(const std::filesystem::path &path);

  /**
   * @brief Restore the production token path after a unit test.
   */
  void reset_saved_token_path_for_testing();
  #endif

  /**
   * @brief Check if the Portal service responds to a DBus Ping within 2 seconds.
   *
   * @return True if the Portal is reachable.
   */
  bool is_portal_service_reachable();

  inline std::jthread xdg_worker;  ///< XDG worker thread to negotiate restore token.
  inline std::once_flag xdg_worker_flag;  ///< Flag to ensure xdg_worker spawns only once.
}  // namespace portal
#endif

namespace platf {
  /**
   * @brief Result of scanning one netlink datagram of a route dump (scan_gateway_routes()).
   */
  enum class route_scan_e {
    more,  ///< Nothing yet; read the next datagram.
    found,  ///< Found the local address of a route through a gateway.
    done,  ///< The dump ended without one.
    failed,  ///< The kernel answered with an error.
  };

  /**
   * @brief Look for the local address of the default gateway's route in one datagram of an RTM_GETROUTE dump.
   *
   * @param data Datagram as received.
   * @param size Length of the datagram.
   * @param local_ip Receives the local address when one is found.
   * @return Whether to keep reading.
   */
  route_scan_e scan_gateway_routes(const char *data, std::size_t size, std::string &local_ip);

  /**
   * @brief Remove environment variables that can load untrusted GUI modules.
   *
   * Loader paths and module lists used by Qt, GTK, GIO, and GdkPixbuf are removed before any of those libraries
   * can initialize. The caller determines whether privileged execution requires the policy.
   *
   * @return `true` when the environment is safe to use; `false` if a variable could not be removed.
   */
  bool sanitize_process_environment();

  /**
   * @brief Log a hint when no graphical session is visible to Sunshine.
   *
   * Called after every capture method failed to initialize. When neither `WAYLAND_DISPLAY` nor `DISPLAY` is set
   * and the configured capture method is not KMS, an error explains that Sunshine is not running inside a
   * graphical session and how to export the session environment to systemd.
   *
   * @return `true` when the hint was logged; `false` when a session variable is set or KMS capture is configured.
   */
  bool log_missing_graphical_session_hint();

  /**
   * @brief Open a DRM card node and drop implicit DRM master, if any.
   *
   * Performs `open(path, flags | O_CLOEXEC)` and probes the resulting fd with
   * `DRM_IOCTL_AUTH_MAGIC`. If the kernel implicitly handed us master, calls
   * `drmDropMaster` and re-verifies before returning. Master check/drop failures
   * are logged as warnings but do not fail the call: the caller still receives
   * a usable fd.
   *
   * Callers should use this helper for any `/dev/dri/cardN` open so we never
   * keep implicit master and block compositors from re-acquiring it on VT
   * switches.
   *
   * @param path Path to the DRM card node (e.g. `/dev/dri/card0`).
   * @param flags `open()` flags. `O_CLOEXEC` is always OR-ed in.
   * @return A file descriptor on success, or `-1` if `open()` itself fails.
   */
  int open_drm_card_fd(const std::filesystem::path &path, int flags = O_RDWR);

  /**
   * @brief How long before a deadline precise_sleep_until() stops sleeping and spins.
   * @details With a timer slack of 1 ns the kernel wakes a sleeping thread a few microseconds late (measured on a
   *          Ryzen 9800X3D: 2 us median, 12 us at p99), against about 52 us with the default slack of 50 us. Waking
   *          this much early and spinning the rest absorbs that tail for about 2% of a core at one sleep per
   *          millisecond.
   */
  constexpr std::chrono::nanoseconds precise_sleep_spin {20'000};

  /**
   * @brief Set the calling thread's timer slack to 1 ns, once per thread.
   * @details The kernel lets a timed wait (nanosleep(), poll(), ppoll(), ...) of a normal thread end up to the timer
   *          slack late, 50 us by default. Capture and send threads that pace frames call this.
   */
  void use_precise_timers();

  /**
   * @brief Sleep until a deadline on the steady clock with microsecond precision.
   *
   * Calls use_precise_timers(), sleeps with an absolute `clock_nanosleep()` on `CLOCK_MONOTONIC` until
   * precise_sleep_spin before the deadline, and spins the rest. Returns at once when the deadline has passed. Never
   * returns before the deadline.
   *
   * @param deadline Time point to wake at.
   */
  void precise_sleep_until(std::chrono::steady_clock::time_point deadline);

  /**
   * @brief Thread priority requests and the way they are carried out (RTKit, else setpriority()).
   */
  namespace thread_priority {
    /**
     * @brief Outcome of asking RTKit for a nice level.
     */
    enum class rtkit_result_e {
      ok,  ///< RTKit set the nice level.
      failed,  ///< RTKit answered but refused, or the call failed.
      unavailable,  ///< No RTKit on the system bus (or no system bus): it will not be asked again.
    };

    /**
     * @brief How a request was carried out.
     */
    enum class method_e {
      rtkit,  ///< RTKit set the nice level.
      setpriority,  ///< setpriority() set the requested nice level.
      clamped,  ///< setpriority() set the lowest nice level RLIMIT_NICE allows, above the requested one.
      failed,  ///< The nice level is unchanged.
    };

    /**
     * @brief The system calls a priority request uses, replaceable in tests.
     */
    struct backend_t {
      /// Ask RTKit (MakeThreadHighPriority) for a nice level. The string receives the error message on failure.
      std::function<rtkit_result_e(pid_t tid, int nice, std::string &error)> rtkit;
      /// Set a thread's nice level. Returns 0, or the errno of the failure.
      std::function<int(pid_t tid, int nice)> set_nice;
      /// Lowest nice level RLIMIT_NICE lets the process set without CAP_SYS_NICE (20 - rlim_cur).
      std::function<int()> nice_floor;
      /// Current nice level of a thread, or -20 when it cannot be read (so that nothing is set in its place).
      std::function<int(pid_t tid)> current_nice;
    };

    /**
     * @brief Result of one request.
     */
    struct outcome_t {
      method_e method;  ///< How the request was carried out.
      int nice;  ///< Nice level the thread has now, when the method is not `failed`.
      bool warned;  ///< Whether this request logged the warning that is logged once per process.
    };

    /**
     * @brief Carries out thread priority requests, logging each kind of failure once per process.
     *
     * Negative nice levels (higher priority) are asked of RTKit first. Once RTKit turns out to be missing it is not
     * asked again; until RTKit has answered (set a level, or turned out missing) such requests run one at a time,
     * so threads that start together ask a missing RTKit once, even after a transient failure. Otherwise, and
     * for nice levels of 0 and above, setpriority() is used. When it is refused and RLIMIT_NICE allows a level
     * between the requested one and 0 that is better than the thread's current one (which it may have inherited),
     * that level is set instead. A refusal is logged as a warning once, with what would grant the priority, and at
     * debug level after that. Thread-safe.
     */
    class adjuster_t {
    public:
      /**
       * @brief Create an adjuster that uses the given system calls.
       *
       * @param backend RTKit, setpriority() and RLIMIT_NICE access.
       */
      explicit adjuster_t(backend_t backend);

      /**
       * @brief Set the nice level of a thread.
       *
       * @param tid Kernel thread id.
       * @param nice Requested nice level, -20 to 19.
       * @param thread_name Name used in log messages.
       * @return How the request was carried out.
       */
      outcome_t apply(pid_t tid, int nice, std::string_view thread_name);

    private:
      /**
       * @brief Carry out one request; apply() serializes requests for a higher priority until RTKit has answered.
       *
       * @param tid Kernel thread id.
       * @param nice Requested nice level.
       * @param thread_name Name used in log messages.
       * @return How the request was carried out.
       */
      outcome_t apply_request(pid_t tid, int nice, std::string_view thread_name);

      backend_t backend_;  ///< System calls in use.
      std::mutex probe_mutex_;  ///< Held by a request for a higher priority until RTKit has answered.
      std::atomic<bool> rtkit_known_ {false};  ///< RTKit set a level or was found missing: requests run concurrently.
      std::atomic<bool> rtkit_unavailable_ {false};  ///< RTKit was found missing; not asked again.
      std::atomic<bool> warned_ {false};  ///< The refusal warning was logged.
    };

    /**
     * @brief The system calls used outside tests: RTKit on the system bus, setpriority() and getrlimit().
     *
     * @return Backend for the running system.
     */
    backend_t system_backend();
  }  // namespace thread_priority

  /**
   * @brief Generic frame pacing logic for Linux capture methods.
   *
   * Advances the frame pacing timeline and re-anchors it if the capture thread falls behind.
   *
   * @param next_frame Time point that the next frame will be targeted against.
   * @param delay Delay interval used to pace next frame.
   * @param logger The sleep_overshoot_logger for tracking discontinuities.
   */
  inline void handle_pacing(std::chrono::steady_clock::time_point &next_frame, std::chrono::nanoseconds delay, auto &logger) {
    auto now = std::chrono::steady_clock::now();

    if (next_frame > now) {
      precise_sleep_until(next_frame);
      logger.first_point(next_frame);
      logger.second_point_now_and_log();
    }

    next_frame += delay;
    if (next_frame < now) {  // some major slowdown happened; we couldn't keep up
      next_frame = now + delay;
    }
  }

#if defined(__linux__) && defined(SUNSHINE_BUILD_DRM)
  namespace kms {
    /**
     * @brief Force-construct the DRM privileged worker thread while the calling
     *        thread still holds CAP_SYS_ADMIN in CAP_PERMITTED.
     *
     * This must be called before dropping CAP_SYS_ADMIN from the calling thread,
     * since newly-created threads inherit its capability sets.
     */
    void ensure_privileged_drm_worker_started();

    /**
     * @brief Drop the DRM worker thread's privileges.
     */
    void drop_drm_worker_privileges();

    /**
     * @brief Open a DRM card file descriptor using the privileged DRM worker.
     *
     * @param path Path to the DRM card node.
     * @return A file descriptor on success, or `-1` on failure.
     */
    int privileged_open_drm_card_fd(const char *path);
  }  // namespace kms
#endif
}  // namespace platf
