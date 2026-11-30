/**
 * @file src/platform/linux/command.h
 * @brief How platf::run_command() turns a configured command into what it executes on Linux.
 *
 * Kept free of process creation so it can be unit-tested without running anything:
 * - URLs (`scheme://...`) open with `xdg-open`, as Windows hands them to rundll32's URL handler.
 * - Elevated commands run as root through `pkexec`, `sudo -n`, or `sudo` in a terminal window. A small helper
 *   (`apollo-run-elevated DIR COMMAND...`, installed with Apollo's polkit action) changes to the working
 *   directory first, because pkexec starts programs in root's home; without it an equivalent `sh -c` is used.
 * - Everything else runs as the words split() finds in it, without a shell.
 */
#pragma once

// standard includes
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace platf::command {
  /**
   * @brief The programs searched for a command whose environment has no PATH (the shell's usual default).
   */
  constexpr const char *default_search_path = "/usr/local/bin:/usr/bin:/bin";

  /**
   * @brief The programs searched for an elevated command's bare program name, whatever the app's PATH says (as sudo's
   *        secure_path does).
   */
  constexpr const char *elevated_search_path = "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin";

  /**
   * @brief Find an elevated command's program in elevated_search_path.
   *
   * A regular file with some execute bit counts, also one only root may execute (Apollo's own execute permission says
   * nothing about root's); one with none is skipped. A symlink Apollo cannot follow (into a directory only root may
   * enter) counts too, for the launcher to decide.
   * @param name The program name, without a directory.
   * @return Its path, or empty if no directory has it.
   */
  std::string find_elevated_program(const std::string &name);

  enum class elevation_e {
    pkexec,  ///< `pkexec`: authorization through the polkit agent.
    sudo,  ///< `sudo -n`: never prompts; needs a sudoers rule without a password.
    terminal,  ///< `sudo` in a terminal window, where the password can be typed from the stream.
  };

  /**
   * @brief Parse the `elevation_method` config value. Unknown values give pkexec.
   */
  elevation_e parse_elevation(std::string_view value);

  /**
   * @brief Exit status of pkexec when the user dismissed or failed the authorization.
   */
  constexpr int exit_auth_denied = 126;

  struct options_t {
    bool elevated = false;
    elevation_e elevation = elevation_e::pkexec;
    std::string working_dir;  ///< For elevated commands; "/" if empty.
    std::string helper;  ///< Path of apollo-run-elevated, or "" for the `sh -c` fallback.
    std::vector<std::string> terminal;  ///< Terminal prefix for elevation_e::terminal (see terminal_prefix()).
    std::string pkexec = "pkexec";  ///< The pkexec to run, by its path (found in Apollo's PATH, not the app's).
    std::string sudo = "sudo";  ///< The sudo to run, by its path (found in Apollo's PATH, not the app's).
  };

  struct plan_t {
    std::vector<std::string> argv;  ///< What to execute: the program, then its arguments. Never empty.
    bool url = false;  ///< The command was a URL handed to xdg-open.
  };

  /**
   * @brief Split a command line into words the way a POSIX shell would, without expanding anything.
   *
   * Words are separated by spaces, tabs and newlines. Single quotes keep everything up to the next single quote,
   * double quotes keep everything but a backslash before `$`, a backtick, `"`, another backslash or a newline, and a backslash
   * outside quotes keeps the next character (a backslash and newline join lines). Quoted and unquoted parts next to
   * each other form one word, and `''` gives an empty word. `$VAR`, `$(...)`, globs, `|`, `>` and the like are
   * passed through to the program; run the command with `sh -c '...'` for shell expansion. In apps.json, Apollo's
   * own `$(NAME)` environment substitution runs first: write `$$(...)` to pass a literal command substitution on.
   * @param cmd The command line.
   * @return The words, or nullopt if there are none or a quote is not closed.
   */
  std::optional<std::vector<std::string>> split(std::string_view cmd);

  /**
   * @brief Whether a command target is a URL: `scheme://...` with an RFC 3986 scheme.
   */
  bool is_url(std::string_view target);

  /**
   * @brief Decide how to execute a command.
   * @return nullopt if the command is empty or cannot be split into words, or if a terminal is needed and
   *         `options.terminal` is empty.
   */
  std::optional<plan_t> plan(const std::string &cmd, const options_t &options);

  /**
   * @brief The command line that opens a terminal running the arguments appended to it.
   *
   * In order: `xdg-terminal-exec`; `$TERMINAL` (with the flag known for it, `-e` otherwise); the first known
   * terminal found in PATH.
   * @param getenv Reads an environment variable (nullptr if unset).
   * @param in_path Whether an executable is in PATH.
   * @return Empty if no terminal was found.
   */
  std::vector<std::string> terminal_prefix(
    const std::function<const char *(const char *)> &getenv,
    const std::function<bool(const std::string &)> &in_path
  );

  /**
   * @brief Join argv for logs, quoting words that need it.
   */
  std::string to_string(const std::vector<std::string> &argv);
}  // namespace platf::command
