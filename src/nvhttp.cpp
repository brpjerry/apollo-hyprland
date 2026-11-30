/**
 * @file src/nvhttp.cpp
 * @brief Definitions for the nvhttp (GameStream) server.
 */
// macros
#define BOOST_BIND_GLOBAL_PLACEHOLDERS

// standard includes
#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

// lib includes
#include <boost/algorithm/string/predicate.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/context_base.hpp>
#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/property_tree/xml_parser.hpp>
#include <Simple-Web-Server/server_http.hpp>

// local includes
#include "config.h"
#include "display_device.h"
#include "file_handler.h"
#include "globals.h"
#include "httpcommon.h"
#include "logging.h"
#include "network.h"
#include "nvhttp.h"
#include "platform/common.h"
#include "platform/vdisplay.h"
#include "process.h"
#include "rtsp.h"
#include "stream.h"
#include "string_hash.h"
#include "system_tray.h"
#include "utility.h"
#include "uuid.h"
#include "video.h"
#include "zwpad.h"

using namespace std::literals;

namespace nvhttp {

  static constexpr std::string_view EMPTY_PROPERTY_TREE_ERROR_MSG = "Property tree is empty. Probably, control flow got interrupted by an unexpected C++ exception. This is a bug in Sunshine. Moonlight-qt will report Malformed XML (missing root element)."sv;

  namespace fs = std::filesystem;
  namespace pt = boost::property_tree;

  using p_named_cert_t = crypto::p_named_cert_t;  ///< Shared paired-client record (Apollo).
  using PERM = crypto::PERM;  ///< Client permission flags (Apollo).

  /**
   * @brief Persisted pairing data for all Moonlight clients.
   */
  struct client_t {
    std::vector<p_named_cert_t> named_devices;  ///< Persisted Moonlight clients allowed to pair or reconnect.
  };

  crypto::cert_chain_t cert_chain;  ///< Enabled paired-client certificates accepted by the GameStream HTTPS server.

  /**
   * @brief Get the mutex protecting paired-client authorization state.
   *
   * @return Mutex serializing paired-client state and certificate authorization changes.
   */
  std::mutex &client_auth_mutex() {
    static std::mutex mutex;
    return mutex;
  }

  // Apollo one-time PIN (OTP) pairing state, guarded by otp_mutex().
  static std::string one_time_pin;
  static std::string otp_passphrase;
  static std::string otp_device_name;
  static std::chrono::time_point<std::chrono::steady_clock> otp_creation_time;

  /**
   * @brief Get the mutex protecting the one-time PIN state.
   *
   * @return Mutex serializing OTP creation and use.
   */
  std::mutex &otp_mutex() {
    static std::mutex mutex;
    return mutex;
  }

  class SunshineHTTPSServer: public SimpleWeb::ServerBase<SunshineHTTPS> {
  public:
    SunshineHTTPSServer(const std::string &certification_file, const std::string &private_key_file):
        ServerBase<SunshineHTTPS>::ServerBase(443) {
      // Disabling TLS 1.0 and 1.1 (see RFC 8996)
      context.set_options(boost::asio::ssl::context::no_tlsv1);
      context.set_options(boost::asio::ssl::context::no_tlsv1_1);
      context.use_certificate_chain_file(certification_file);
      context.use_private_key_file(private_key_file, boost::asio::ssl::context::pem);
    }

    /**
     * @brief Callback that validates a client's TLS certificate after handshake.
     *
     * Apollo: the callback also receives the request, so it can attach the verified paired client (`userp`).
     */
    std::function<bool(std::shared_ptr<Request>, SSL *)> verify;
    std::function<void(std::shared_ptr<Response>, std::shared_ptr<Request>)> on_verify_failed;  ///< Handler used to return the pairing challenge when client verification fails.

  protected:
    boost::asio::ssl::context context {boost::asio::ssl::context::tls_server};  ///< TLS server context configured with Sunshine's certificate and protocol policy.

    /**
     * @brief Enable client-certificate verification after the listening socket is bound.
     * @details Ignore the TLS preverification result and context so failed authorization can receive an HTTP error.
     */
    void after_bind() override {
      if (verify) {
        context.set_verify_mode(boost::asio::ssl::verify_peer | boost::asio::ssl::verify_fail_if_no_peer_cert | boost::asio::ssl::verify_client_once);
        context.set_verify_callback([](int, boost::asio::ssl::verify_context &) {
          // To respond with an error message, a connection must be established
          return 1;
        });
      }
    }

    /**
     * @brief Process a completed TLS handshake under the callback's server lifetime guard.
     *
     * @param session Session whose TLS handshake has completed.
     * @param ec Result of the asynchronous handshake.
     * @pre The caller holds the session's handler scope guard.
     */
    void handle_handshake(const std::shared_ptr<Session> &session, const SimpleWeb::error_code &ec) {
      if (!ec) {
        if (verify && !verify(session->request, session->connection->socket->native_handle())) {
          this->write(session, on_verify_failed);
        } else {
          this->read(session);
        }
      } else if (this->on_error) {
        this->on_error(session->request, ec);
      }
    }

    // This is Server<HTTPS>::accept() with SSL validation support added
    /**
     * @brief Accept a pending connection and arm the server for the next client.
     * @details Keep each handler's scope guard alive until all access to the server has finished.
     */
    void accept() override {
      auto connection = create_connection(*io_service, context);

      acceptor->async_accept(connection->socket->lowest_layer(), [this, connection](const SimpleWeb::error_code &ec) {
        if (auto lock = connection->handler_runner->continue_lock(); lock) {
          if (ec != SimpleWeb::error::operation_aborted) {
            this->accept();
          }

          auto session = std::make_shared<Session>(config.max_request_streambuf_size, connection);

          if (!ec) {
            boost::asio::ip::tcp::no_delay option(true);
            SimpleWeb::error_code option_error;
            session->connection->socket->lowest_layer().set_option(option, option_error);

            session->connection->set_timeout(config.timeout_request);
            session->connection->socket->async_handshake(boost::asio::ssl::stream_base::server, [this, session](const SimpleWeb::error_code &ec) {
              session->connection->cancel_timeout();
              if (auto lock = session->connection->handler_runner->continue_lock(); lock) {
                this->handle_handshake(session, ec);
              }
            });
          } else if (this->on_error) {
            this->on_error(session->request, ec);
          }
        }
      });
    }
  };

  using https_server_t = SunshineHTTPSServer;
  using http_server_t = SimpleWeb::Server<SimpleWeb::HTTP>;

  struct conf_intern_t {
    std::string servercert;
    std::string pkey;
  } conf_intern;

  // uniqueID, session
  std::unordered_map<std::string, pair_session_t, util::transparent_string_hash, std::equal_to<>> map_id_sess;  ///< Pairing sessions keyed by temporary unique ID.

  /**
   * @brief Get the mutex protecting pairing-session state.
   *
   * @return Mutex serializing pairing-session storage and lifecycle transitions.
   */
  std::mutex &map_id_sess_mutex() {
    static std::mutex mutex;
    return mutex;
  }

  /**
   * @brief Get the mutex that lets one console PIN prompt read stdin at a time.
   *
   * Shared by the HTTP and HTTPS pairing handlers: a static inside the templated handler would give each its own.
   *
   * @return Mutex held while a console PIN prompt is open.
   */
  std::mutex &console_pin_mutex() {
    static std::mutex mutex;
    return mutex;
  }

  client_t client_root;  ///< In-memory representation of the paired-client database, guarded by client_auth_mutex().
  std::atomic<uint32_t> session_id_counter;  ///< Monotonic counter used to allocate GameStream session IDs.

  using resp_https_t = std::shared_ptr<typename SimpleWeb::ServerBase<SunshineHTTPS>::Response>;
  using req_https_t = std::shared_ptr<typename SimpleWeb::ServerBase<SunshineHTTPS>::Request>;
  using resp_http_t = std::shared_ptr<typename SimpleWeb::ServerBase<SimpleWeb::HTTP>::Response>;
  using req_http_t = std::shared_ptr<typename SimpleWeb::ServerBase<SimpleWeb::HTTP>::Request>;

  enum class op_e {
    ADD,  ///< Add certificate
    REMOVE  ///< Remove certificate
  };

  std::string get_arg(const args_t &args, const char *name, const char *default_value) {
    auto it = args.find(name);
    if (it == std::end(args)) {
      if (default_value != nullptr) {
        return std::string(default_value);
      }

      throw std::out_of_range(name);
    }
    return it->second;
  }

  // Helper function to extract command entries from a JSON object.
  cmd_list_t extract_command_entries(const nlohmann::json& j, const std::string& key) {
    cmd_list_t commands;

    // Check if the key exists in the JSON.
    if (j.contains(key)) {
      // Ensure that the value for the key is an array.
      try {
        for (const auto& item : j.at(key)) {
          try {
            // Extract "cmd" and "elevated" fields from the JSON object.
            std::string cmd = item.at("cmd").get<std::string>();
            bool elevated = util::get_non_string_json_value<bool>(item, "elevated", false);

            // Add the command entry to the list.
            commands.push_back({cmd, elevated});
          } catch (const std::exception& e) {
            BOOST_LOG(warning) << "Error parsing command entry: " << e.what();
          }
        }
      } catch (const std::exception &e) {
        BOOST_LOG(warning) << "Error retrieving key \"" << key << "\": " << e.what();
      }
    } else {
      BOOST_LOG(debug) << "Key \"" << key << "\" not found in the JSON.";
    }

    return commands;
  }

  /**
   * @brief UUIDs of the clients unpaired since the last successful save, which the state file still holds.
   *
   * Guarded by `client_auth_mutex()`.
   */
  std::unordered_set<std::string> pending_unpairs;

  /**
   * @brief How many times write_state() tried to write the state file, for tests. Guarded by `client_auth_mutex()`.
   */
  std::size_t state_write_count = 0;

  /**
   * @brief Write the current state to its backing store.
   *
   * @return `true` when the state file now holds the in-memory state.
   * @note The caller must hold `client_auth_mutex()`. A file system error is a failed save, not an exception.
   */
  bool write_state() {
    ++state_write_count;
    nlohmann::json root = nlohmann::json::object();
    // If the state file exists, try to read it. A failed check (an inaccessible directory) is a failed save, not an
    // exception past the caller's rollback or stream shutdown.
    std::error_code exists_error;
    const bool exists = fs::exists(config::nvhttp.file_state, exists_error);
    if (exists_error) {
      BOOST_LOG(error) << "Couldn't check "sv << config::nvhttp.file_state << ": "sv << exists_error.message();
      return false;
    }
    if (exists) {
      try {
        std::ifstream in(config::nvhttp.file_state);
        in >> root;
      } catch (std::exception &e) {
        BOOST_LOG(error) << "Couldn't read "sv << config::nvhttp.file_state << ": "sv << e.what();
        return false;
      }
    }
    // The file holds other settings too (the Web UI credentials): leave a file that isn't a JSON object alone.
    if (!root.is_object()) {
      BOOST_LOG(error) << "Not saving to "sv << config::nvhttp.file_state << ": it is not a JSON object"sv;
      return false;
    }

    // Erase any previous "root" key.
    root.erase("root");

    // Create a new "root" object and set the unique id.
    root["root"] = nlohmann::json::object();
    root["root"]["uniqueid"] = http::unique_id;

    client_t &client = client_root;
    nlohmann::json named_cert_nodes = nlohmann::json::array();

    for (auto &named_cert_p : client.named_devices) {
      // Persist every record, duplicates included: is_client_enabled() rejects a certificate with several records, and
      // dropping all but the first would authorize it again after a restart. Re-pairing resolves the duplicates.
      {
        nlohmann::json named_cert_node = nlohmann::json::object();
        // Saved as stored: clients are identified by UUID, and nothing needs their names to be unique (they are
        // only shown and logged), so two clients may share one.
        named_cert_node["name"] = named_cert_p->name;
        named_cert_node["cert"] = named_cert_p->cert;
        named_cert_node["uuid"] = named_cert_p->uuid;
        named_cert_node["display_mode"] = named_cert_p->display_mode;
        named_cert_node["perm"] = static_cast<uint32_t>(named_cert_p->perm);
        named_cert_node["enable_legacy_ordering"] = named_cert_p->enable_legacy_ordering;
        named_cert_node["allow_client_commands"] = named_cert_p->allow_client_commands;
        named_cert_node["always_use_virtual_display"] = named_cert_p->always_use_virtual_display;
        named_cert_node["enabled"] = named_cert_p->enabled;

        // Add "do" commands if available.
        if (!named_cert_p->do_cmds.empty()) {
          nlohmann::json do_cmds_node = nlohmann::json::array();
          for (const auto &cmd : named_cert_p->do_cmds) {
            do_cmds_node.push_back(crypto::command_entry_t::serialize(cmd));
          }
          named_cert_node["do"] = do_cmds_node;
        }

        // Add "undo" commands if available.
        if (!named_cert_p->undo_cmds.empty()) {
          nlohmann::json undo_cmds_node = nlohmann::json::array();
          for (const auto &cmd : named_cert_p->undo_cmds) {
            undo_cmds_node.push_back(crypto::command_entry_t::serialize(cmd));
          }
          named_cert_node["undo"] = undo_cmds_node;
        }

        named_cert_nodes.push_back(named_cert_node);
      }
    }

    root["root"]["named_devices"] = named_cert_nodes;

    // Replaced as a whole (write_file()): the file also holds the Web UI credentials, so a failed write must not
    // truncate it. Invalid UTF-8 (names are sanitized when added) is replaced rather than thrown on.
    if (file_handler::write_file(config::nvhttp.file_state.c_str(), root.dump(4, ' ', false, nlohmann::json::error_handler_t::replace)) != 0) {
      BOOST_LOG(error) << "Couldn't save "sv << config::nvhttp.file_state;
      return false;
    }
    return true;
  }

  /**
   * @brief Persist the current state to its backing store, unless this run keeps its state in memory only.
   *
   * @return `true` when the state file now holds the in-memory state, or persistence is disabled for this run (the
   * fresh-state flag: the state file holds pairings this run didn't load, which must not be overwritten).
   * @note The caller must hold `client_auth_mutex()`.
   */
  bool save_state() {
    if (!config::sunshine.flags[config::flag::FRESH_STATE] && !write_state()) {
      return false;
    }
    pending_unpairs.clear();
    return true;
  }

  /**
   * @brief Replace invalid UTF-8 in a client-supplied name, which the state file and the client list can't hold.
   *
   * @param text Name as received.
   * @return The name with each invalid byte sequence replaced by U+FFFD.
   */
  std::string valid_utf8(const std::string &text) {
    return nlohmann::json::parse(nlohmann::json(text).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace)).get<std::string>();
  }

  /**
   * @brief Convert a PEM certificate to Sunshine's canonical OpenSSL serialization.
   *
   * @param cert_pem PEM-encoded certificate to canonicalize.
   * @return Canonical PEM text, or an empty string when the certificate is invalid.
   */
  std::string canonical_certificate_pem(const std::string_view cert_pem) {
    auto certificate = crypto::x509(cert_pem);
    return certificate ? crypto::pem(certificate) : std::string {};
  }

  /**
   * @brief How many times rebuild_client_cert_chain() ran, for tests. Guarded by `client_auth_mutex()`.
   */
  std::size_t cert_chain_rebuild_count = 0;

  /**
   * @brief Rebuild the GameStream trust stores from enabled paired-client records.
   *
   * @note The caller must hold `client_auth_mutex()`.
   */
  void rebuild_client_cert_chain() {
    ++cert_chain_rebuild_count;
    cert_chain.clear();
    for (const auto &named_cert_p : client_root.named_devices) {
      if (!named_cert_p->enabled) {
        continue;
      }

      if (!crypto::x509(named_cert_p->cert)) {
        BOOST_LOG(warning) << "Ignoring invalid paired-client certificate"sv;
        continue;
      }

      cert_chain.add(named_cert_p);
    }
  }

  /**
   * @brief Check whether a certificate exactly matches an enabled paired-client record.
   *
   * @param certificate Parsed client certificate to compare by canonical X.509 identity.
   * @return `true` only when exactly one matching paired-client record is enabled.
   * @note The caller must hold `client_auth_mutex()`.
   */
  bool is_client_enabled(const X509 *certificate) {
    bool matched = false;
    for (const auto &named_cert_p : client_root.named_devices) {
      if (auto stored_certificate = crypto::x509(named_cert_p->cert); !stored_certificate || X509_cmp(stored_certificate.get(), certificate) != 0) {
        continue;
      }

      if (matched || !named_cert_p->enabled) {
        return false;
      }
      matched = true;
    }
    return matched;
  }

  /**
   * @brief Verify a client certificate against the exact enabled paired identity.
   *
   * @param certificate Parsed client certificate presented during the TLS handshake.
   * @param named_cert_out Receives the paired client the certificate belongs to.
   * @return `nullptr` when authorized, otherwise a non-sensitive error string.
   * @note The caller must hold `client_auth_mutex()`.
   */
  const char *verify_client_certificate(X509 *certificate, p_named_cert_t &named_cert_out) {
    if (const auto verification_error = cert_chain.verify(certificate, named_cert_out); verification_error) {
      return verification_error;
    }
    if (!named_cert_out || !is_client_enabled(certificate)) {
      named_cert_out.reset();
      return "Client certificate identity is not enabled";
    }
    return nullptr;
  }

  /**
   * @brief Load state from its backing store.
   */
  void load_state() {
    if (!fs::exists(config::nvhttp.file_state)) {
      BOOST_LOG(info) << "File "sv << config::nvhttp.file_state << " doesn't exist"sv;
      http::uuid = uuid_util::uuid_t::generate();
      http::unique_id = http::uuid.string();
      return;
    }

    nlohmann::json tree;
    try {
      std::ifstream in(config::nvhttp.file_state);
      in >> tree;
    } catch (std::exception &e) {
      BOOST_LOG(error) << "Couldn't read "sv << config::nvhttp.file_state << ": "sv << e.what();
      return;
    }

    // A missing, malformed or non-string root.uniqueid gets a new host id, which is saved below so the host keeps that
    // identity across restarts. The paired clients are loaded either way.
    const bool has_root = tree.contains("root") && tree["root"].is_object();
    nlohmann::json root = has_root ? tree["root"] : nlohmann::json::object();
    const auto uid = root.contains("uniqueid") && root["uniqueid"].is_string() ? root["uniqueid"].get<std::string>() : std::string {};
    bool repaired_id = false;
    bool repaired_client_uuid = false;
    try {
      http::uuid = uuid_util::uuid_t::parse(uid);
      http::unique_id = uid;
    } catch (const std::invalid_argument &) {
      if (!uid.empty() || root.contains("uniqueid")) {
        BOOST_LOG(warning) << "Invalid host uniqueid in "sv << config::nvhttp.file_state << ", generating a new one"sv;
      }
      http::uuid = uuid_util::uuid_t::generate();
      http::unique_id = http::uuid.string();
      repaired_id = true;
    }

    client_t client;  // Local client to load into

    // Import from the old format if available.
    if (root.contains("devices")) {
      for (auto &device_node : root["devices"]) {
        // For each device, if there is a "certs" array, add a named certificate.
        if (device_node.contains("certs")) {
          for (auto &el : device_node["certs"]) {
            auto named_cert_p = std::make_shared<crypto::named_cert_t>();
            named_cert_p->name = "";
            named_cert_p->cert = el.get<std::string>();
            named_cert_p->uuid = uuid_util::uuid_t::generate().string();
            named_cert_p->display_mode = "";
            named_cert_p->perm = PERM::_all;
            named_cert_p->enable_legacy_ordering = true;
            named_cert_p->allow_client_commands = true;
            named_cert_p->always_use_virtual_display = false;
            client.named_devices.emplace_back(named_cert_p);
          }
        }
      }
    }

    // Import from the new format. Sunshine (and older Apollo) wrote the state with Boost's property tree, which stores
    // booleans and numbers as strings ("true", "7") and an empty client list as "".
    if (root.contains("named_devices") && root["named_devices"].is_array()) {
      for (auto &el : root["named_devices"]) {
        if (!el.is_object()) {
          continue;
        }
        auto named_cert_p = std::make_shared<crypto::named_cert_t>();
        named_cert_p->name = util::get_non_string_json_value<std::string>(el, "name", "");
        named_cert_p->cert = util::get_non_string_json_value<std::string>(el, "cert", "");
        named_cert_p->uuid = util::get_non_string_json_value<std::string>(el, "uuid", "");
        if (named_cert_p->uuid.empty()) {
          // The Web UI and the API address clients by UUID and reject an empty one: give it one, keeping the rest.
          named_cert_p->uuid = uuid_util::uuid_t::generate().string();
          repaired_client_uuid = true;
        }
        named_cert_p->display_mode = util::get_non_string_json_value<std::string>(el, "display_mode", "");
        named_cert_p->perm = (PERM)(util::get_non_string_json_value<uint32_t>(el, "perm", (uint32_t)PERM::_all)) & PERM::_all;
        named_cert_p->enable_legacy_ordering = util::get_non_string_json_value<bool>(el, "enable_legacy_ordering", true);
        named_cert_p->allow_client_commands = util::get_non_string_json_value<bool>(el, "allow_client_commands", true);
        named_cert_p->always_use_virtual_display = util::get_non_string_json_value<bool>(el, "always_use_virtual_display", false);
        named_cert_p->enabled = util::get_non_string_json_value<bool>(el, "enabled", true);
        // Load command entries for "do" and "undo" keys.
        named_cert_p->do_cmds = extract_command_entries(el, "do");
        named_cert_p->undo_cmds = extract_command_entries(el, "undo");
        client.named_devices.emplace_back(named_cert_p);
      }
    }

    for (auto &named_cert_p : client.named_devices) {
      auto canonical_certificate = canonical_certificate_pem(named_cert_p->cert);
      if (!canonical_certificate.empty()) {
        named_cert_p->cert = std::move(canonical_certificate);
      }
    }

    std::lock_guard lock {client_auth_mutex()};
    client_root = std::move(client);
    rebuild_client_cert_chain();
    // Saved right away, so the repaired identifiers stay the same across restarts.
    if ((repaired_id || repaired_client_uuid) && !config::sunshine.flags[config::flag::FRESH_STATE]) {
      save_state();
    }
  }

  /**
   * @brief Add authorized client data.
   *
   * A completed pairing replaces all records with the same exact X.509 identity so legacy duplicate records cannot
   * make the newly paired client fail authorization. The first client paired with the server gets all permissions.
   *
   * @param named_cert_p Client record to add; its certificate is canonicalized.
   * @return Persistent UUID for the added client, or an empty string when the certificate is invalid.
   */
  std::string add_authorized_client(const p_named_cert_t &named_cert_p) {
    auto certificate = crypto::x509(named_cert_p->cert);
    if (!certificate) {
      return {};
    }

    named_cert_p->cert = crypto::pem(certificate);
    named_cert_p->name = valid_utf8(named_cert_p->name);
    if (named_cert_p->uuid.empty()) {
      named_cert_p->uuid = uuid_util::uuid_t::generate().string();
    }
    const auto uuid = named_cert_p->uuid;

    {
      std::lock_guard lock {client_auth_mutex()};
      const auto previous = client_root.named_devices;
      std::erase_if(client_root.named_devices, [&certificate](const p_named_cert_t &existing_client) {
        auto existing_certificate = crypto::x509(existing_client->cert);
        return existing_certificate && X509_cmp(existing_certificate.get(), certificate.get()) == 0;
      });

      // If the device is the first one paired with the server, assign full permission.
      if (client_root.named_devices.empty()) {
        named_cert_p->perm = PERM::_all;
      }

      client_root.named_devices.emplace_back(named_cert_p);
      rebuild_client_cert_chain();

      // A pairing that can't be saved would be gone after a restart: undo it and report the failure.
      if (!save_state()) {
        client_root.named_devices = previous;
        rebuild_client_cert_chain();
        return {};
      }
    }

#if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1
    system_tray::update_tray_paired(named_cert_p->name);
#endif

    return uuid;
  }

  std::shared_ptr<rtsp_stream::launch_session_t> make_launch_session(bool host_audio, bool input_only, const args_t &args, const crypto::named_cert_t* named_cert_p) {
    auto launch_session = std::make_shared<rtsp_stream::launch_session_t>();

    launch_session->id = ++session_id_counter;

    // If launched from client
    if (named_cert_p->uuid != http::unique_id) {
      auto rikey = util::from_hex_vec(get_arg(args, "rikey"), true);
      std::copy(rikey.cbegin(), rikey.cend(), std::back_inserter(launch_session->gcm_key));

      launch_session->host_audio = host_audio;

      // Encrypted RTSP is enabled with client reported corever >= 1
      auto corever = util::from_view(get_arg(args, "corever", "0"));
      if (corever >= 1) {
        launch_session->rtsp_cipher = crypto::cipher::gcm_t {
          launch_session->gcm_key, false
        };
        launch_session->rtsp_iv_counter = 0;
      }
      launch_session->rtsp_url_scheme = launch_session->rtsp_cipher ? "rtspenc://"s : "rtsp://"s;

      // Generate the unique identifiers for this connection that we will send later during RTSP handshake
      std::array<unsigned char, 8> raw_payload;
      RAND_bytes(raw_payload.data(), raw_payload.size());
      launch_session->av_ping_payload = util::hex_vec(raw_payload);
      RAND_bytes((unsigned char *) &launch_session->control_connect_data, sizeof(launch_session->control_connect_data));

      launch_session->iv.resize(16);
      uint32_t prepend_iv = util::endian::big<uint32_t>((int) util::from_view(get_arg(args, "rikeyid")));
      auto prepend_iv_p = (uint8_t *) &prepend_iv;
      std::copy(prepend_iv_p, prepend_iv_p + sizeof(prepend_iv), std::begin(launch_session->iv));
    }

    std::stringstream mode;
    if (named_cert_p->display_mode.empty()) {
      auto mode_str = get_arg(args, "mode", config::video.fallback_mode.c_str());
      mode = std::stringstream(mode_str);
      BOOST_LOG(info) << "Display mode for client ["sv << named_cert_p->name <<"] requested to ["sv << mode_str << ']';
    } else {
      mode = std::stringstream(named_cert_p->display_mode);
      BOOST_LOG(info) << "Display mode for client ["sv << named_cert_p->name <<"] overriden to ["sv << named_cert_p->display_mode << ']';
    }

    // Split mode by the char "x", to populate width/height/fps
    int x = 0;
    std::string segment;
    while (std::getline(mode, segment, 'x')) {
      if (x == 0) {
        launch_session->width = atoi(segment.c_str());
      }
      if (x == 1) {
        launch_session->height = atoi(segment.c_str());
      }
      if (x == 2) {
        auto fps = atof(segment.c_str());
        if (fps < 1000) {
          fps *= 1000;
        };
        launch_session->fps = (int)fps;
        break;
      }
      x++;
    }

    // Parsing have failed or missing components
    if (x != 2) {
      launch_session->width = 1920;
      launch_session->height = 1080;
      launch_session->fps = 60000; // 60fps * 1000 denominator
    } else if (launch_session->fps <= 0) {
      // "1920x1080x" or a zero rate: the encoder divides by the rate, so use the default one.
      launch_session->fps = 60000;
    }

    // Cap the session resolution up front so downstream consumers (e.g. the display device
    // configuration that switches the host display mode) target the actual streamed size
    // instead of the uncapped client request.
    config::cap_stream_resolution(launch_session->width, launch_session->height);

    launch_session->device_name = named_cert_p->name.empty() ? "ApolloDisplay"s : named_cert_p->name;
    launch_session->client_name = named_cert_p->name;
    launch_session->client_cert = named_cert_p->cert;
    launch_session->unique_id = named_cert_p->uuid;
    launch_session->perm = named_cert_p->perm;
    launch_session->appid = (int) util::from_view(get_arg(args, "appid", "0"));
    launch_session->enable_sops = util::from_view(get_arg(args, "sops", "0"));
    launch_session->surround_info = (int) util::from_view(get_arg(args, "surroundAudioInfo", "196610"));
    launch_session->surround_params = (get_arg(args, "surroundParams", ""));
    launch_session->continuous_audio = util::from_view(get_arg(args, "continuousAudio", "0"));
    launch_session->gcmap = (int) util::from_view(get_arg(args, "gcmap", "0"));
    launch_session->enable_hdr = util::from_view(get_arg(args, "hdrMode", "0"));
    launch_session->virtual_display = util::from_view(get_arg(args, "virtualDisplay", "0")) || named_cert_p->always_use_virtual_display;
    launch_session->scale_factor = (uint32_t) util::from_view(get_arg(args, "scaleFactor", "100"));

    // The client's commands only enter the session when the client may run them; every launch path then applies the
    // app's own switch on top.
    if (named_cert_p->allow_client_commands) {
      launch_session->client_do_cmds = named_cert_p->do_cmds;
      launch_session->client_undo_cmds = named_cert_p->undo_cmds;
    }

    launch_session->input_only = input_only;

    return launch_session;
  }

  bool launch_targets_running_app(const std::int64_t appid, const std::string_view appuuid, const std::int64_t current_appid, const std::string_view current_app_uuid) {
    return (appid > 0 && appid == current_appid) || (!appuuid.empty() && appuuid == current_app_uuid);
  }

  bool launch_names_terminate(const std::int64_t appid, const std::string_view appuuid) {
    return appuuid == TERMINATE_APP_UUID || appid == proc::terminate_app_id;
  }

  crypto::PERM launch_permission(const std::int64_t appid, const std::string_view appuuid, const bool is_input_only, const std::int64_t current_appid, const std::string_view current_app_uuid) {
    // A client with view permission may join what is running, but a request that names Terminate by either identifier
    // stops the app, so it needs launch permission even when its other identifier names the running app.
    if (
      current_appid > 0 &&
      !launch_names_terminate(appid, appuuid) &&
      (is_input_only || launch_targets_running_app(appid, appuuid, current_appid, current_app_uuid))
    ) {
      return PERM::_allow_view;
    }
    return PERM::launch;
  }

  /**
   * @brief Write a completed response to the client waiting for PIN approval.
   *
   * @param sess Pairing session that owns the waiting response.
   * @param tree XML response body to write.
   * @return `true` when a live response was available.
   */
  bool write_pairing_response(pair_session_t &sess, const pt::ptree &tree) {
    std::ostringstream data;
    pt::write_xml(data, tree);

    auto &response = sess.async_insert_pin.response;
    if (response.has_left() && response.left()) {
      response.left()->close_connection_after_response = true;
      response.left()->write(data.str());
    } else if (response.has_right() && response.right()) {
      response.right()->close_connection_after_response = true;
      response.right()->write(data.str());
    } else {
      return false;
    }

    response = std::monostate {};
    return true;
  }

  /**
   * @brief Publish the final result of a pairing handshake.
   *
   * @param sess Pairing session whose waiter should be notified.
   * @param success Whether the client completed the authenticated handshake.
   */
  void complete_pairing(pair_session_t &sess, const bool success) {
    {
      std::lock_guard lock {sess.completion->mutex};
      if (sess.completion->result.has_value()) {
        return;
      }
      sess.completion->result = success;
    }
    sess.completion->condition.notify_all();
  }

  /**
   * @brief Expire stale pairing sessions while the session mutex is held.
   *
   * @param now Monotonic time used to evaluate session deadlines.
   */
  void expire_pair_sessions_unlocked(const std::chrono::steady_clock::time_point now) {
    for (auto it = map_id_sess.begin(); it != map_id_sess.end();) {
      if (it->second.async_insert_pin.expires_at > now) {
        ++it;
        continue;
      }

      pt::ptree tree;
      tree.put("root.paired", 0);
      tree.put("root.<xmlattr>.status_code", 408);
      tree.put("root.<xmlattr>.status_message", "Pairing session expired");
      write_pairing_response(it->second, tree);
      complete_pairing(it->second, false);
      it = map_id_sess.erase(it);
    }
  }

  pair_session_insert_e insert_pair_session(pair_session_t sess, std::string &pairing_id) {
    std::scoped_lock lock {map_id_sess_mutex()};
    const auto now = std::chrono::steady_clock::now();
    expire_pair_sessions_unlocked(now);
    pairing_id.clear();

    if (map_id_sess.contains(sess.client.uniqueID)) {
      return pair_session_insert_e::ALREADY_EXISTS;
    }
    if (map_id_sess.size() >= MAX_PENDING_PAIRING_SESSIONS) {
      return pair_session_insert_e::FULL;
    }

    do {
      pairing_id = crypto::rand_alphabet(PAIRING_ID_SIZE, "0123456789abcdef"sv);
    } while (std::ranges::any_of(map_id_sess, [&](const auto &entry) {
      return entry.second.async_insert_pin.id == pairing_id;
    }));

    sess.async_insert_pin.id = pairing_id;
    sess.async_insert_pin.expires_at = now + PAIRING_SESSION_TIMEOUT;
    map_id_sess.try_emplace(sess.client.uniqueID, std::move(sess));
    return pair_session_insert_e::ADDED;
  }

  bool evict_abandoned_pair_session(const std::string &unique_id) {
    std::scoped_lock lock {map_id_sess_mutex()};
    const auto sess_it = map_id_sess.find(unique_id);
    if (sess_it == map_id_sess.end() || sess_it->second.last_phase == PAIR_PHASE::NONE) {
      return false;
    }

    complete_pairing(sess_it->second, false);
    map_id_sess.erase(sess_it);
    return true;
  }

  bool is_valid_pairing_id(const std::string_view pairing_id) {
    return pairing_id.size() == PAIRING_ID_SIZE && std::ranges::all_of(pairing_id, [](const char character) {
             return (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f') || (character >= 'A' && character <= 'F');
           });
  }

  bool is_valid_pairing_pin(const std::string_view pin) {
    return pin.size() == 4 && std::ranges::all_of(pin, [](const char character) {
             return character >= '0' && character <= '9';
           });
  }

  bool is_valid_pairing_name(const std::string_view name) {
    return !name.empty() && name.size() <= MAX_PAIRING_CLIENT_NAME_SIZE;
  }

  void expire_pair_sessions(const std::chrono::steady_clock::time_point now) {
    std::scoped_lock lock {map_id_sess_mutex()};
    expire_pair_sessions_unlocked(now);
  }

  std::vector<pending_pairing_t> get_pending_pairings() {
    std::scoped_lock lock {map_id_sess_mutex()};
    expire_pair_sessions_unlocked(std::chrono::steady_clock::now());

    std::vector<const pair_session_t *> pending_sessions;
    pending_sessions.reserve(map_id_sess.size());
    for (const auto &[_, sess] : map_id_sess) {
      if (sess.last_phase == PAIR_PHASE::NONE) {
        pending_sessions.push_back(&sess);
      }
    }
    std::ranges::sort(pending_sessions, {}, [](const pair_session_t *sess) {
      return sess->async_insert_pin.expires_at;
    });

    std::vector<pending_pairing_t> result;
    result.reserve(pending_sessions.size());
    for (const auto *sess : pending_sessions) {
      result.push_back({
        .id = sess->async_insert_pin.id,
        .name = sess->async_insert_pin.device_name,
        .address = sess->async_insert_pin.address,
      });
    }
    return result;
  }

  bool cancel_pairing(const std::string_view pairing_id) {
    if (!is_valid_pairing_id(pairing_id)) {
      return false;
    }

    std::scoped_lock lock {map_id_sess_mutex()};
    expire_pair_sessions_unlocked(std::chrono::steady_clock::now());

    const auto sess_it = std::ranges::find_if(map_id_sess, [&](const auto &entry) {
      return entry.second.last_phase == PAIR_PHASE::NONE && entry.second.async_insert_pin.id == pairing_id;
    });
    if (sess_it == map_id_sess.end()) {
      return false;
    }

    pt::ptree tree;
    tree.put("root.paired", 0);
    tree.put("root.<xmlattr>.status_code", 400);
    tree.put("root.<xmlattr>.status_message", "Pairing request cancelled by operator");
    write_pairing_response(sess_it->second, tree);
    complete_pairing(sess_it->second, false);
    map_id_sess.erase(sess_it);
    return true;
  }

  void remove_session(const pair_session_t &sess) {
    std::scoped_lock lock {map_id_sess_mutex()};
    if (const auto sess_it = map_id_sess.find(sess.client.uniqueID); sess_it != map_id_sess.end()) {
      complete_pairing(sess_it->second, false);
      map_id_sess.erase(sess_it);
    }
  }

  /**
   * @brief Return the GameStream pairing failure response.
   *
   * @param sess Pairing session that owns the request state.
   * @param tree XML property tree used for the response body.
   * @param status_msg Status msg.
   */
  void fail_pair(pair_session_t &sess, pt::ptree &tree, const std::string &status_msg) {
    tree.put("root.paired", 0);
    tree.put("root.<xmlattr>.status_code", 400);
    tree.put("root.<xmlattr>.status_message", status_msg);
    sess.failed = true;
    complete_pairing(sess, false);
    BOOST_LOG(warning) << "Pair attempt failed due to " << status_msg;
  }

  void getservercert(pair_session_t &sess, pt::ptree &tree, const std::string &pin) {
    if (sess.last_phase != PAIR_PHASE::NONE) {
      fail_pair(sess, tree, "Out of order call to getservercert");
      return;
    }
    sess.last_phase = PAIR_PHASE::GETSERVERCERT;

    if (sess.async_insert_pin.salt.size() < 32) {
      fail_pair(sess, tree, "Salt too short");
      return;
    }

    std::string_view salt_view {sess.async_insert_pin.salt.data(), 32};

    auto salt = util::from_hex<std::array<uint8_t, 16>>(salt_view, true);

    auto key = crypto::gen_aes_key(salt, pin);
    sess.cipher_key = std::make_unique<crypto::aes_t>(key);

    tree.put("root.paired", 1);
    tree.put("root.plaincert", util::hex_vec(conf_intern.servercert, true));
    tree.put("root.<xmlattr>.status_code", 200);
  }

  void clientchallenge(pair_session_t &sess, pt::ptree &tree, const std::string &challenge) {
    if (sess.last_phase != PAIR_PHASE::GETSERVERCERT) {
      fail_pair(sess, tree, "Out of order call to clientchallenge");
      return;
    }
    sess.last_phase = PAIR_PHASE::CLIENTCHALLENGE;

    if (!sess.cipher_key) {
      fail_pair(sess, tree, "Cipher key not set");
      return;
    }
    crypto::cipher::ecb_t cipher(*sess.cipher_key, false);

    std::vector<uint8_t> decrypted;
    cipher.decrypt(challenge, decrypted);

    auto x509 = crypto::x509(conf_intern.servercert);
    auto sign = crypto::signature(x509);
    auto serversecret = crypto::rand(16);

    decrypted.insert(std::end(decrypted), std::begin(sign), std::end(sign));
    decrypted.insert(std::end(decrypted), std::begin(serversecret), std::end(serversecret));

    auto hash = crypto::hash({(char *) decrypted.data(), decrypted.size()});
    auto serverchallenge = crypto::rand(16);

    std::string plaintext;
    plaintext.reserve(hash.size() + serverchallenge.size());

    plaintext.insert(std::end(plaintext), std::begin(hash), std::end(hash));
    plaintext.insert(std::end(plaintext), std::begin(serverchallenge), std::end(serverchallenge));

    std::vector<uint8_t> encrypted;
    cipher.encrypt(plaintext, encrypted);

    sess.serversecret = std::move(serversecret);
    sess.serverchallenge = std::move(serverchallenge);

    tree.put("root.paired", 1);
    tree.put("root.challengeresponse", util::hex_vec(encrypted, true));
    tree.put("root.<xmlattr>.status_code", 200);
  }

  void serverchallengeresp(pair_session_t &sess, pt::ptree &tree, const std::string &encrypted_response) {
    if (sess.last_phase != PAIR_PHASE::CLIENTCHALLENGE) {
      fail_pair(sess, tree, "Out of order call to serverchallengeresp");
      return;
    }
    sess.last_phase = PAIR_PHASE::SERVERCHALLENGERESP;

    if (!sess.cipher_key || sess.serversecret.empty()) {
      fail_pair(sess, tree, "Cipher key or serversecret not set");
      return;
    }

    std::vector<uint8_t> decrypted;
    crypto::cipher::ecb_t cipher(*sess.cipher_key, false);

    cipher.decrypt(encrypted_response, decrypted);

    sess.clienthash = std::move(decrypted);

    auto serversecret = sess.serversecret;
    auto sign = crypto::sign256(crypto::pkey(conf_intern.pkey), serversecret);

    serversecret.insert(std::end(serversecret), std::begin(sign), std::end(sign));

    tree.put("root.pairingsecret", util::hex_vec(serversecret, true));
    tree.put("root.paired", 1);
    tree.put("root.<xmlattr>.status_code", 200);
  }

  void clientpairingsecret(pair_session_t &sess, pt::ptree &tree, const std::string &client_pairing_secret) {
    if (sess.last_phase != PAIR_PHASE::SERVERCHALLENGERESP) {
      fail_pair(sess, tree, "Out of order call to clientpairingsecret");
      return;
    }
    sess.last_phase = PAIR_PHASE::CLIENTPAIRINGSECRET;

    auto &client = sess.client;

    if (client_pairing_secret.size() <= 16) {
      fail_pair(sess, tree, "Client pairing secret too short");
      return;
    }

    std::string_view secret {client_pairing_secret.data(), 16};
    std::string_view sign {client_pairing_secret.data() + secret.size(), client_pairing_secret.size() - secret.size()};

    auto x509 = crypto::x509(client.cert);
    if (!x509) {
      fail_pair(sess, tree, "Invalid client certificate");
      return;
    }
    auto x509_sign = crypto::signature(x509);

    std::string data;
    data.reserve(sess.serverchallenge.size() + x509_sign.size() + secret.size());

    data.insert(std::end(data), std::begin(sess.serverchallenge), std::end(sess.serverchallenge));
    data.insert(std::end(data), std::begin(x509_sign), std::end(x509_sign));
    data.insert(std::end(data), std::begin(secret), std::end(secret));

    auto hash = crypto::hash(data);

    // if hash not correct, probably MITM
    bool same_hash = hash.size() == sess.clienthash.size() && std::equal(hash.begin(), hash.end(), sess.clienthash.begin());
    auto verify = crypto::verify256(crypto::x509(client.cert), secret, sign);
    bool paired = false;
    if (same_hash && verify) {
      auto named_cert_p = std::make_shared<crypto::named_cert_t>();
      named_cert_p->name = client.name;
      for (char &c : named_cert_p->name) {
        if (c == '(') {
          c = '[';
        } else if (c == ')') {
          c = ']';
        }
      }
      named_cert_p->cert = std::move(client.cert);
      // add_authorized_client() upgrades the first client paired with the server to all permissions.
      named_cert_p->perm = PERM::_default;
      named_cert_p->enable_legacy_ordering = true;
      named_cert_p->allow_client_commands = true;
      named_cert_p->always_use_virtual_display = false;

      // The client is now successfully paired and will be authorized to connect
      paired = !add_authorized_client(named_cert_p).empty();
    } else {
      BOOST_LOG(warning) << "Pair attempt failed due to same_hash: " << same_hash << ", verify: " << verify;
    }

    // The caller (pair()) removes the finished session.
    tree.put("root.paired", paired ? 1 : 0);
    tree.put("root.<xmlattr>.status_code", 200);
    complete_pairing(sess, paired);
  }

  template<class T>
  struct tunnel;

  template<>
  struct tunnel<SunshineHTTPS> {
    static auto constexpr to_string = "HTTPS"sv;
  };

  template<>
  struct tunnel<SimpleWeb::HTTP> {
    static auto constexpr to_string = "NONE"sv;
  };

  /**
   * @brief What a GameStream HTTPS connection carries in `Request::userp` (Apollo's Simple-Web-Server patch).
   *
   * The TLS handshake verifies the client certificate once per connection, but a keep-alive connection serves later
   * requests too, after the client may have been unpaired, disabled or edited. So the connection keeps the certificate
   * it presented, and every request looks the paired client up again (reverify_request_client()).
   */
  struct verified_client_t {
    crypto::x509_t certificate;  ///< Peer certificate of the connection, from the TLS handshake.
    p_named_cert_t record;  ///< Private copy of the paired client's record for the current request.
  };

  /**
   * @brief Copy the record of the paired client a certificate belongs to, if it may still connect.
   *
   * @param certificate Certificate the client presented.
   * @return Copy of the current record, or nullptr when the client is unpaired, disabled or ambiguous.
   */
  p_named_cert_t current_client_record(X509 *certificate) {
    std::lock_guard lock {client_auth_mutex()};
    p_named_cert_t current;
    if (!certificate || verify_client_certificate(certificate, current) || !current) {
      return nullptr;
    }
    // A copy: update_device_info() may change the shared record while a handler reads it.
    return std::make_shared<crypto::named_cert_t>(*current);
  }

  /**
   * @brief Check the paired client of an HTTPS request against the current client database.
   *
   * @param request Request whose connection completed the TLS handshake.
   * @return `true` when the client may still connect; the request then carries a copy of its record.
   */
  bool reverify_request_client(const req_https_t &request) {
    auto client = std::static_pointer_cast<verified_client_t>(request->userp);
    if (!client) {
      return false;
    }
    client->record = current_client_record(client->certificate.get());
    return client->record != nullptr;
  }

  /**
   * @brief The paired client of a request that passed reverify_request_client().
   *
   * @param request Request of a verified HTTPS handler.
   * @return The request's own copy of the client record.
   */
  inline crypto::named_cert_t *get_verified_cert(req_https_t request) {
    return static_cast<verified_client_t *>(request->userp.get())->record.get();
  }

  /**
   * @brief Answer a GameStream HTTPS request whose client is not (or no longer) authorized.
   *
   * @param response Response to write.
   * @param request Request that failed authorization.
   */
  bool client_may_stream(const std::string_view cert) {
    auto certificate = crypto::x509(cert);
    return current_client_record(certificate.get()) != nullptr;
  }

  void respond_client_not_authorized(resp_https_t response, req_https_t request) {
    pt::ptree tree;
    tree.put("root.<xmlattr>.status_code"s, 401);
    tree.put("root.<xmlattr>.query"s, request->path);
    tree.put("root.<xmlattr>.status_message"s, "The client is not authorized. Certificate verification failed."s);

    std::ostringstream data;
    pt::write_xml(data, tree);
    response->close_connection_after_response = true;
    response->write(data.str());
  }

  /**
   * @brief Run an HTTPS handler only for a client that is still paired and enabled.
   *
   * @param handler Handler that reads the client with get_verified_cert().
   * @return Resource callback that reverifies the client first.
   */
  template<class F>
  auto verified_handler(F handler) {
    return [handler = std::move(handler)](resp_https_t response, req_https_t request) {
      if (!reverify_request_client(request)) {
        BOOST_LOG(info) << "Rejecting a request from a client that is no longer authorized"sv;
        respond_client_not_authorized(std::move(response), std::move(request));
        return;
      }
      handler(std::move(response), std::move(request));
    };
  }

  template <class T>
  void print_req(std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request) {
    BOOST_LOG(debug) << "TUNNEL :: "sv << tunnel<T>::to_string;

    BOOST_LOG(debug) << "METHOD :: "sv << request->method;
    BOOST_LOG(debug) << "DESTINATION :: "sv << request->path;

    // A browser sends the Web UI's login cookie to this host's other ports too, and rikey is the stream's AES key.
    for (auto &[name, val] : request->header) {
      const bool credentials = boost::iequals(name, "Cookie") || boost::iequals(name, "Authorization");
      BOOST_LOG(debug) << name << " -- " << (credentials ? "CREDENTIALS REDACTED" : val);
    }

    BOOST_LOG(debug) << " [--] "sv;

    for (auto &[name, val] : request->parse_query_string()) {
      BOOST_LOG(debug) << name << " -- " << (boost::iequals(name, "rikey") ? "REDACTED" : val);
    }

    BOOST_LOG(debug) << " [--] "sv;
  }

  template<class T>
  void not_found(std::shared_ptr<typename SimpleWeb::ServerBase<T>::Response> response, std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request) {
    print_req<T>(request);

    pt::ptree tree;
    tree.put("root.<xmlattr>.status_code", 404);

    std::ostringstream data;

    pt::write_xml(data, tree);
    response->write(SimpleWeb::StatusCode::client_error_not_found, data.str());
    response->close_connection_after_response = true;
  }

  /**
   * @brief Start a GameStream pairing session for a `getservercert` request.
   *
   * The PIN comes from the Web UI (the response stays pending until the operator approves the session), from the
   * console (`PIN_STDIN`), or, in Apollo, from a one-time PIN created in the Web UI (`otpauth`).
   *
   * @tparam T HTTP server transport type.
   * @param response HTTP response retained while Web UI PIN approval is pending.
   * @param request HTTP request containing the client pairing parameters.
   * @param args Parsed request query parameters.
   * @param tree XML property tree used for immediate responses.
   * @param unique_id Client-provided pairing-session identifier.
   * @return `true` when the response remains pending for Web UI PIN approval.
   */
  template<class T>
  bool start_pairing_session(
    const std::shared_ptr<typename SimpleWeb::ServerBase<T>::Response> &response,
    const std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> &request,
    const args_t &args,
    pt::ptree &tree,
    const std::string &unique_id
  ) {
    const auto otpauth_it = args.find("otpauth");
    const bool otp_auth = otpauth_it != std::end(args);
    const bool pin_stdin = !otp_auth && config::sunshine.flags[config::flag::PIN_STDIN];

    auto device_name {get_arg(args, "devicename", "")};
    if (device_name == "roth"sv) {
      device_name = "Legacy Moonlight Client";
    }

    auto make_session = [&]() {
      pair_session_t fresh_sess;
      fresh_sess.client.uniqueID = unique_id;
      fresh_sess.client.name = device_name;
      fresh_sess.client.cert = util::from_hex_vec(get_arg(args, "clientcert"), true);
      fresh_sess.async_insert_pin.salt = get_arg(args, "salt");
      fresh_sess.async_insert_pin.device_name = device_name;
      fresh_sess.async_insert_pin.address = net::addr_to_normalized_string(request->remote_endpoint().address());
      if (!pin_stdin && !otp_auth) {
        fresh_sess.async_insert_pin.response = response;
      }

      BOOST_LOG(debug) << fresh_sess.client.cert;
      return fresh_sess;
    };

    std::string pairing_id;
    auto insert_result = insert_pair_session(make_session(), pairing_id);
    if (insert_result == pair_session_insert_e::ALREADY_EXISTS && evict_abandoned_pair_session(unique_id)) {
      // The previous handshake was abandoned mid-flight; the old session cannot resume,
      // so replace it with a fresh one and retry the insert once.
      insert_result = insert_pair_session(make_session(), pairing_id);
    }
    switch (insert_result) {
      using enum pair_session_insert_e;

      case ALREADY_EXISTS:
        tree.put("root.paired", 0);
        tree.put("root.<xmlattr>.status_code", 409);
        tree.put("root.<xmlattr>.status_message", "A pairing session with this uniqueid already exists");
        return false;
      case FULL:
        tree.put("root.paired", 0);
        tree.put("root.<xmlattr>.status_code", 503);
        tree.put("root.<xmlattr>.status_message", "Too many pending pairing sessions");
        return false;
      case ADDED:
        break;
      default:
        // All enumerators are handled above; any other value cannot occur.
        std::unreachable();
    }

    if (!pin_stdin && !otp_auth) {
#if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1
      system_tray::update_tray_require_pin();
#endif
      return true;
    }

    // This request's session, or end() (with the reply set) once it expired or was replaced. Needs the session lock.
    const auto find_session_locked = [&]() {
      expire_pair_sessions_unlocked(std::chrono::steady_clock::now());
      auto it = map_id_sess.find(unique_id);
      if (it == map_id_sess.end() || it->second.async_insert_pin.id != pairing_id) {
        tree.put("root.paired", 0);
        tree.put("root.<xmlattr>.status_code", 408);
        tree.put("root.<xmlattr>.status_message", "Pairing session expired");
        return map_id_sess.end();
      }
      return it;
    };

    std::string pin;
    if (pin_stdin) {
      // The console prompt can wait forever: it is read without the session lock. One prompt at a time, whichever
      // server it is for; a request that waited for the console may have expired meanwhile, and must not take the
      // operator's next PIN.
      std::lock_guard prompt {console_pin_mutex()};
      {
        std::scoped_lock lock {map_id_sess_mutex()};
        if (find_session_locked() == map_id_sess.end()) {
          return false;
        }
      }
      std::cout << "Please insert pin: "sv;
      std::getline(std::cin, pin);
    }

    std::scoped_lock lock {map_id_sess_mutex()};
    const auto sess_it = find_session_locked();
    if (sess_it == map_id_sess.end()) {
      return false;
    }

    if (otp_auth) {
      // Apollo: pair with the one-time PIN created in the Web UI.
      std::lock_guard otp_lock {otp_mutex()};
      if (one_time_pin.empty() || (std::chrono::steady_clock::now() - otp_creation_time > OTP_EXPIRE_DURATION)) {
        one_time_pin.clear();
        otp_passphrase.clear();
        otp_device_name.clear();
        tree.put("root.paired", 0);
        tree.put("root.<xmlattr>.status_code", 503);
        tree.put("root.<xmlattr>.status_message", "OTP auth not available.");
        complete_pairing(sess_it->second, false);
        map_id_sess.erase(sess_it);
        return false;
      }

      auto hash = util::hex(crypto::hash(one_time_pin + sess_it->second.async_insert_pin.salt + otp_passphrase), true);
      if (hash.to_string_view() == otpauth_it->second) {
        if (!otp_device_name.empty()) {
          sess_it->second.client.name = std::move(otp_device_name);
        }
        pin = one_time_pin;

        one_time_pin.clear();
        otp_passphrase.clear();
        otp_device_name.clear();
      } else {
        // Always return positive, attackers will fail in the next steps.
        pin = crypto::rand(16);
      }
    }

    getservercert(sess_it->second, tree, pin);
    if (sess_it->second.failed) {
      map_id_sess.erase(sess_it);
    }
    return false;
  }

  /**
   * @brief Dispatch the top-level GameStream pairing request by phase.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  template<class T>
  void pair(std::shared_ptr<typename SimpleWeb::ServerBase<T>::Response> response, std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request) {
    print_req<T>(request);

    pt::ptree tree;

    auto fg = util::fail_guard([&tree, &response]() {
      std::ostringstream data;

      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;
    });

    if (!config::sunshine.enable_pairing) {
      tree.put("root.<xmlattr>.status_code", 403);
      tree.put("root.<xmlattr>.status_message", "Pairing is disabled for this instance");

      return;
    }

    auto args = request->parse_query_string();
    if (args.find("uniqueid"s) == std::end(args)) {
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Missing uniqueid parameter");

      return;
    }

    auto uniqID {get_arg(args, "uniqueid")};

    const auto phrase_it = args.find("phrase");
    if (phrase_it != std::end(args) && phrase_it->second == "getservercert"sv) {
      if (start_pairing_session<T>(response, request, args, tree, uniqID)) {
        fg.disable();
      }
      return;
    }
    if (phrase_it != std::end(args) && phrase_it->second == "pairchallenge"sv) {
      tree.put("root.paired", 1);
      tree.put("root.<xmlattr>.status_code", 200);
      return;
    }

    std::scoped_lock lock {map_id_sess_mutex()};
    expire_pair_sessions_unlocked(std::chrono::steady_clock::now());
    auto sess_it = map_id_sess.find(uniqID);
    if (sess_it == std::end(map_id_sess)) {
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Invalid uniqueid");

      return;
    }

    bool pairing_complete = false;
    if (const auto challenge_it = args.find("clientchallenge"); challenge_it != std::end(args)) {
      auto challenge = util::from_hex_vec(challenge_it->second, true);
      clientchallenge(sess_it->second, tree, challenge);
    } else if (const auto response_it = args.find("serverchallengeresp"); response_it != std::end(args)) {
      auto encrypted_response = util::from_hex_vec(response_it->second, true);
      serverchallengeresp(sess_it->second, tree, encrypted_response);
    } else if (const auto secret_it = args.find("clientpairingsecret"); secret_it != std::end(args)) {
      auto pairingsecret = util::from_hex_vec(secret_it->second, true);
      clientpairingsecret(sess_it->second, tree, pairingsecret);
      pairing_complete = true;
    } else {
      fail_pair(sess_it->second, tree, "Invalid pairing request");
    }

    if (pairing_complete || sess_it->second.failed) {
      map_id_sess.erase(sess_it);
    }
  }

  bool pin(const std::string_view pairing_id, const std::string &pin, std::string name) {
    if (!is_valid_pairing_id(pairing_id) || !is_valid_pairing_pin(pin) || !is_valid_pairing_name(name)) {
      return false;
    }

    std::shared_ptr<pairing_completion_t> completion;
    auto completion_deadline = std::chrono::steady_clock::time_point::min();
    {
      std::scoped_lock lock {map_id_sess_mutex()};
      const auto now = std::chrono::steady_clock::now();
      expire_pair_sessions_unlocked(now);
      const auto sess_it = std::ranges::find_if(map_id_sess, [&](const auto &entry) {
        return entry.second.last_phase == PAIR_PHASE::NONE && entry.second.async_insert_pin.id == pairing_id;
      });
      if (sess_it == map_id_sess.end()) {
        return false;
      }

      auto &sess = sess_it->second;
      pt::ptree tree;
      getservercert(sess, tree, pin);
      if (!sess.failed) {
        sess.client.name = std::move(name);
      }

      if (!write_pairing_response(sess, tree) || sess.failed) {
        complete_pairing(sess, false);
        map_id_sess.erase(sess_it);
        return false;
      }

      completion = sess.completion;
      completion_deadline = std::min(sess.async_insert_pin.expires_at, now + config::stream.ping_timeout);
    }

    {
      std::unique_lock lock {completion->mutex};
      if (completion->condition.wait_until(lock, completion_deadline, [&completion]() {
            return completion->result.has_value();
          })) {
        return *completion->result;
      }
    }

    std::scoped_lock lock {map_id_sess_mutex()};
    if (const auto sess_it = std::ranges::find_if(map_id_sess, [&](const auto &entry) {
          return entry.second.async_insert_pin.id == pairing_id && entry.second.completion == completion;
        });
        sess_it != map_id_sess.end()) {
      complete_pairing(sess_it->second, false);
      map_id_sess.erase(sess_it);
    }
    return false;
  }

  uint32_t get_codec_mode_flags() {
    const auto &modes = video::probed_codec_modes();
    uint32_t codec_mode_flags = modes.h264 ? SCM_H264 : 0;
    if (modes.h264 && video::last_encoder_probe_supported_yuv444_for_codec[0]) {
      codec_mode_flags |= SCM_H264_HIGH8_444;
    }
    if (video::active_hevc_mode >= 2) {
      codec_mode_flags |= SCM_HEVC;
      if (video::last_encoder_probe_supported_yuv444_for_codec[1]) {
        codec_mode_flags |= SCM_HEVC_REXT8_444;
      }
    }
    if ((video::active_hevc_mode == 3 || video::active_hevc_mode == 5) && video::last_encoder_probe_supported_dynamic_range_for_codec[1]) {
      codec_mode_flags |= SCM_HEVC_MAIN10;
    }
    if ((video::active_hevc_mode == 4 || video::active_hevc_mode == 5) && video::last_encoder_probe_supported_dynamic_range_yuv444_for_codec[1]) {
      codec_mode_flags |= SCM_HEVC_REXT10_444;
    }

    if (video::active_av1_mode >= 2) {
      codec_mode_flags |= SCM_AV1_MAIN8;
      if (video::last_encoder_probe_supported_yuv444_for_codec[2]) {
        codec_mode_flags |= SCM_AV1_HIGH8_444;
      }
    }
    if ((video::active_av1_mode == 3 || video::active_av1_mode == 5) && video::last_encoder_probe_supported_dynamic_range_for_codec[2]) {
      codec_mode_flags |= SCM_AV1_MAIN10;
    }
    if ((video::active_av1_mode == 4 || video::active_av1_mode == 5) && video::last_encoder_probe_supported_dynamic_range_yuv444_for_codec[2]) {
      codec_mode_flags |= SCM_AV1_HIGH10_444;
    }
    if (modes.mpeg2 >= 2) {
      codec_mode_flags |= SCM_MPEG2;
    }
    if (modes.h263p == 2) {
      codec_mode_flags |= SCM_H263P;
    }
    return codec_mode_flags;
  }

  template<class T>
  void serverinfo(std::shared_ptr<typename SimpleWeb::ServerBase<T>::Response> response, std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request) {
    print_req<T>(request);

    int pair_status = 0;
    if constexpr (std::is_same_v<SunshineHTTPS, T>) {
      auto args = request->parse_query_string();
      auto clientID = args.find("uniqueid"s);

      if (clientID != std::end(args)) {
        pair_status = 1;
      }
    }

    auto local_endpoint = request->local_endpoint();

    pt::ptree tree;

    tree.put("root.<xmlattr>.status_code", 200);
    tree.put("root.hostname", config::nvhttp.sunshine_name);

    tree.put("root.appversion", VERSION);
    tree.put("root.GfeVersion", GFE_VERSION);
    tree.put("root.uniqueid", http::unique_id);
    tree.put("root.HttpsPort", net::map_port(PORT_HTTPS));
    tree.put("root.ExternalPort", net::map_port(PORT_HTTP));
    tree.put("root.MaxLumaPixelsHEVC", video::active_hevc_mode > 1 ? "1869449984" : "0");

    // Only include the MAC address for requests sent from paired clients over HTTPS.
    // For HTTP requests, use a placeholder MAC address that Moonlight knows to ignore.
    if constexpr (std::is_same_v<SunshineHTTPS, T>) {
      tree.put("root.mac", platf::get_mac_address(net::addr_to_normalized_string(local_endpoint.address())));

      auto named_cert_p = get_verified_cert(request);
      if (!!(named_cert_p->perm & PERM::server_cmd)) {
        pt::ptree& root_node = tree.get_child("root");

        if (config::sunshine.server_cmds.size() > 0) {
          // Broadcast server_cmds
          for (const auto& cmd : config::sunshine.server_cmds) {
            pt::ptree cmd_node;
            cmd_node.put_value(cmd.cmd_name);
            root_node.push_back(std::make_pair("ServerCommand", cmd_node));
          }
        }
      } else {
        BOOST_LOG(debug) << "Permission Get ServerCommand denied for [" << named_cert_p->name << "] (" << (uint32_t)named_cert_p->perm << ")";
      }

      tree.put("root.Permission", std::to_string((uint32_t)named_cert_p->perm));

      if (const auto vdisplay_status = platf::vdisplay::status(); vdisplay_status != platf::vdisplay::status_e::unavailable) {
        tree.put("root.VirtualDisplayCapable", true);
        if (!!(named_cert_p->perm & PERM::_all_actions)) {
          tree.put("root.VirtualDisplayDriverReady", vdisplay_status == platf::vdisplay::status_e::ok);
        } else {
          tree.put("root.VirtualDisplayDriverReady", true);
        }
      }
    } else {
      tree.put("root.mac", "00:00:00:00:00:00");
      tree.put("root.Permission", "0");
    }

    // Moonlight clients track LAN IPv6 addresses separately from LocalIP which is expected to
    // always be an IPv4 address. If we return that same IPv6 address here, it will clobber the
    // stored LAN IPv4 address. To avoid this, we need to return an IPv4 address in this field
    // when we get a request over IPv6.
    //
    // HACK: We should return the IPv4 address of local interface here, but we don't currently
    // have that implemented. For now, we will emulate the behavior of GFE+GS-IPv6-Forwarder,
    // which returns 127.0.0.1 as LocalIP for IPv6 connections. Moonlight clients with IPv6
    // support know to ignore this bogus address.
    if (local_endpoint.address().is_v6() && !local_endpoint.address().to_v6().is_v4_mapped()) {
      tree.put("root.LocalIP", "127.0.0.1");
    } else {
      tree.put("root.LocalIP", net::addr_to_normalized_string(local_endpoint.address()));
    }

    const uint32_t codec_mode_flags = get_codec_mode_flags();
    tree.put("root.ServerCodecModeSupport", codec_mode_flags);

    if (!config::nvhttp.external_ip.empty()) {
      tree.put("root.ExternalIP", config::nvhttp.external_ip);
    }

    tree.put("root.PairStatus", pair_status);

    if constexpr (std::is_same_v<SunshineHTTPS, T>) {
      int current_appid = proc::proc.running();
      // When input only mode is enabled, the only resume method should be launching the same app again.
      if (config::input.enable_input_only_mode && current_appid != proc::input_only_app_id) {
        current_appid = 0;
      }
      tree.put("root.currentgame", current_appid);
      tree.put("root.currentgameuuid", proc::proc.get_running_app_uuid());
      tree.put("root.state", current_appid > 0 ? "SUNSHINE_SERVER_BUSY" : "SUNSHINE_SERVER_FREE");
    } else {
      tree.put("root.currentgame", 0);
      tree.put("root.currentgameuuid", "");
      tree.put("root.state", "SUNSHINE_SERVER_FREE");
    }

    std::ostringstream data;

    pt::write_xml(data, tree);
    response->write(data.str());
    response->close_connection_after_response = true;
  }

  nlohmann::json get_all_clients(bool *unpair_pending) {
    nlohmann::json named_cert_nodes = nlohmann::json::array();
    std::list<std::string> connected_uuids = rtsp_stream::get_all_session_uuids();

    std::lock_guard lock {client_auth_mutex()};
    if (unpair_pending) {
      *unpair_pending = !pending_unpairs.empty();
    }
    for (const auto &named_cert : client_root.named_devices) {
      nlohmann::json named_cert_node;
      named_cert_node["name"] = named_cert->name;
      named_cert_node["uuid"] = named_cert->uuid;
      named_cert_node["enabled"] = named_cert->enabled;
      named_cert_node["display_mode"] = named_cert->display_mode;
      named_cert_node["perm"] = static_cast<uint32_t>(named_cert->perm);
      named_cert_node["enable_legacy_ordering"] = named_cert->enable_legacy_ordering;
      named_cert_node["allow_client_commands"] = named_cert->allow_client_commands;
      named_cert_node["always_use_virtual_display"] = named_cert->always_use_virtual_display;

      // Add "do" commands if available
      if (!named_cert->do_cmds.empty()) {
        nlohmann::json do_cmds_node = nlohmann::json::array();
        for (const auto &cmd : named_cert->do_cmds) {
          do_cmds_node.push_back(crypto::command_entry_t::serialize(cmd));
        }
        named_cert_node["do"] = do_cmds_node;
      }

      // Add "undo" commands if available
      if (!named_cert->undo_cmds.empty()) {
        nlohmann::json undo_cmds_node = nlohmann::json::array();
        for (const auto &cmd : named_cert->undo_cmds) {
          undo_cmds_node.push_back(crypto::command_entry_t::serialize(cmd));
        }
        named_cert_node["undo"] = undo_cmds_node;
      }

      // Determine connection status
      bool connected = false;
      if (connected_uuids.empty()) {
        connected = false;
      } else {
        for (auto it = connected_uuids.begin(); it != connected_uuids.end(); ++it) {
          if (*it == named_cert->uuid) {
            connected = true;
            connected_uuids.erase(it);
            break;
          }
        }
      }
      named_cert_node["connected"] = connected;

      named_cert_nodes.push_back(named_cert_node);
    }

    return named_cert_nodes;
  }

  void applist(resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);
    proc::refresh(config::stream.file_apps);

    pt::ptree tree;

    auto g = util::fail_guard([&]() {
      std::ostringstream data;

      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;
    });

    auto &apps = tree.add_child("root", pt::ptree {});

    apps.put("<xmlattr>.status_code", 200);

    auto named_cert_p = get_verified_cert(request);
    if (!!(named_cert_p->perm & PERM::_all_actions)) {
      auto current_appid = proc::proc.running();
      auto should_hide_inactive_apps = config::input.enable_input_only_mode && current_appid > 0 && current_appid != proc::input_only_app_id;

      auto app_list = proc::proc.get_apps();

      bool enable_legacy_ordering = config::sunshine.legacy_ordering && named_cert_p->enable_legacy_ordering;
      size_t bits;
      if (enable_legacy_ordering) {
        bits = zwpad::pad_width_for_count(app_list.size());
      }

      for (size_t i = 0; i < app_list.size(); i++) {
        auto& app = app_list[i];
        auto appid = util::from_view(app.id);
        if (should_hide_inactive_apps) {
          if (
            appid != current_appid
            && appid != proc::input_only_app_id
            && appid != proc::terminate_app_id
          ) {
            continue;
          }
        } else {
          if (appid == proc::terminate_app_id) {
            continue;
          }
        }

        std::string app_name;
        if (enable_legacy_ordering) {
          app_name = zwpad::pad_for_ordering(app.name, bits, i);
        } else {
          app_name = app.name;
        }

        pt::ptree app_node;

        app_node.put("IsHdrSupported"s, video::active_hevc_mode >= 3 ? 1 : 0);
        app_node.put("AppTitle"s, app_name);
        app_node.put("UUID", app.uuid);
        app_node.put("IDX", app.idx);
        app_node.put("ID", app.id);

        apps.push_back(std::make_pair("App", std::move(app_node)));
      }
    } else {
      BOOST_LOG(debug) << "Permission ListApp denied for [" << named_cert_p->name << "] (" << (uint32_t)named_cert_p->perm << ")";

      pt::ptree app_node;

      app_node.put("IsHdrSupported"s, 0);
      app_node.put("AppTitle"s, "Permission Denied");
      app_node.put("UUID", "");
      app_node.put("IDX", "0");
      app_node.put("ID", "114514");

      apps.push_back(std::make_pair("App", std::move(app_node)));

      return;
    }

  }

  void launch(bool &host_audio, resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);

    pt::ptree tree;
    bool revert_display_configuration {false};
    auto g = util::fail_guard([&]() {
      std::ostringstream data;

      if (tree.empty()) {
        BOOST_LOG(error) << EMPTY_PROPERTY_TREE_ERROR_MSG;
      }

      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;

      if (revert_display_configuration) {
        display_device::revert_configuration();
      }
    });

    auto args = request->parse_query_string();

    auto appid_str = get_arg(args, "appid", "0");
    auto appuuid_str = get_arg(args, "appuuid", "");
    auto appid = util::from_view(appid_str);
    auto current_appid = proc::proc.running();
    auto current_app_uuid = proc::proc.get_running_app_uuid();
    bool is_input_only = config::input.enable_input_only_mode && (appid == proc::input_only_app_id || (appuuid_str == REMOTE_INPUT_UUID));

    auto named_cert_p = get_verified_cert(request);

    BOOST_LOG(verbose) << "Launching app [" << appid_str << "] with UUID [" << appuuid_str << "]";
    // BOOST_LOG(verbose) << "QS: " << request->query_string;

    // If we have already launched an app, we should allow clients with view permission to join the input only or current app's session.
    const auto perm = launch_permission(appid, appuuid_str, is_input_only, current_appid, current_app_uuid);

    if (!(named_cert_p->perm & perm)) {
      BOOST_LOG(debug) << "Permission LaunchApp denied for [" << named_cert_p->name << "] (" << (uint32_t)named_cert_p->perm << ")";

      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 403);
      tree.put("root.<xmlattr>.status_message", "Permission denied");

      return;
    }
    if (
      args.find("rikey"s) == std::end(args) ||
      args.find("rikeyid"s) == std::end(args) ||
      args.find("localAudioPlayMode"s) == std::end(args) ||
      (args.find("appid"s) == std::end(args) && args.find("appuuid"s) == std::end(args))
    ) {
      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Missing a required launch parameter");

      return;
    }

    if (!is_input_only) {
      // Special handling for the "terminate" app
      if (
        (config::input.enable_input_only_mode && appid == proc::terminate_app_id)
        || appuuid_str == TERMINATE_APP_UUID
      ) {
        proc::proc.terminate();

        tree.put("root.resume", 0);
        tree.put("root.<xmlattr>.status_code", 410);
        tree.put("root.<xmlattr>.status_message", "App terminated.");

        return;
      }

      if (
        current_appid > 0
        && current_appid != proc::input_only_app_id
        && (
          (appid > 0 && appid != current_appid)
          || (!appuuid_str.empty() && appuuid_str != current_app_uuid)
        )
      ) {
        tree.put("root.resume", 0);
        tree.put("root.<xmlattr>.status_code", 400);
        tree.put("root.<xmlattr>.status_message", "An app is already running on this host");

        return;
      }
    }

    host_audio = util::from_view(get_arg(args, "localAudioPlayMode"));
    auto launch_session = make_launch_session(host_audio, is_input_only, args, named_cert_p);

    auto encryption_mode = net::encryption_mode_for_address(request->remote_endpoint().address());
    if (!launch_session->rtsp_cipher && encryption_mode == config::ENCRYPTION_MODE_MANDATORY) {
      BOOST_LOG(error) << "Rejecting client that cannot comply with mandatory encryption requirement"sv;

      tree.put("root.<xmlattr>.status_code", 403);
      tree.put("root.<xmlattr>.status_message", "Encryption is mandatory for this host but unsupported by the client");
      tree.put("root.gamesession", 0);

      return;
    }

    bool no_active_sessions = rtsp_stream::session_count() == 0;

    if (is_input_only) {
      BOOST_LOG(info) << "Launching input only session..."sv;

      launch_session->client_do_cmds.clear();
      launch_session->client_undo_cmds.clear();

      // Still probe encoders once, if input only session is launched first
      // But we're ignoring if it's successful or not
      if (no_active_sessions && !proc::proc.virtual_display) {
        video::probe_encoders();
        if (current_appid == 0) {
          proc::proc.launch_input_only();
        }
      }
    } else if (appid > 0 || !appuuid_str.empty()) {
      if (launch_targets_running_app(appid, appuuid_str, current_appid, current_app_uuid)) {
        // We're basically resuming the same app

        BOOST_LOG(debug) << "Resuming app [" << proc::proc.get_last_run_app_name() << "] from launch app path...";

        if (!proc::proc.allow_client_commands || !named_cert_p->allow_client_commands) {
          launch_session->client_do_cmds.clear();
          launch_session->client_undo_cmds.clear();
        }

        if (current_appid == proc::input_only_app_id) {
          launch_session->input_only = true;
        }

        if (no_active_sessions && !proc::proc.virtual_display) {
          // The display should be restored in case something fails as there are no other sessions.
          revert_display_configuration = true;
          display_device::configure_display(config::video, *launch_session);
          if (video::probe_encoders()) {
            tree.put("root.resume", 0);
            tree.put("root.<xmlattr>.status_code", 503);
            tree.put("root.<xmlattr>.status_message", "Failed to initialize video capture/encoding. Is a display connected and turned on?");

            return;
          }
        }
      } else {
        const auto& apps = proc::proc.get_apps();
        auto app_iter = std::find_if(apps.begin(), apps.end(), [&appid_str, &appuuid_str](const auto _app) {
          return _app.id == appid_str || _app.uuid == appuuid_str;
        });

        if (app_iter == apps.end()) {
          BOOST_LOG(error) << "Couldn't find app with ID ["sv << appid_str << "] or UUID ["sv << appuuid_str << ']';
          tree.put("root.<xmlattr>.status_code", 404);
          tree.put("root.<xmlattr>.status_message", "Cannot find requested application");
          tree.put("root.gamesession", 0);
          return;
        }

        if (!app_iter->allow_client_commands) {
          launch_session->client_do_cmds.clear();
          launch_session->client_undo_cmds.clear();
        }

        auto err = proc::proc.execute(*app_iter, launch_session);
        if (err) {
          tree.put("root.<xmlattr>.status_code", err);
          tree.put(
            "root.<xmlattr>.status_message",
            err == 503
            ? "Failed to initialize video capture/encoding. Is a display connected and turned on?"
            : "Failed to start the specified application");
          tree.put("root.gamesession", 0);

          return;
        }
      }
    } else {
      tree.put("root.<xmlattr>.status_code", 403);
      tree.put("root.<xmlattr>.status_message", "How did you get here?");
      tree.put("root.gamesession", 0);
      return;
    }

    tree.put("root.<xmlattr>.status_code", 200);
    tree.put(
      "root.sessionUrl0",
      std::format(
        "{}{}:{}",
        launch_session->rtsp_url_scheme,
        net::addr_to_url_escaped_string(request->local_endpoint().address()),
        static_cast<int>(net::map_port(rtsp_stream::RTSP_SETUP_PORT))
      )
    );
    tree.put("root.gamesession", 1);

    rtsp_stream::launch_session_raise(launch_session);

    // Stream was started successfully, we will revert the config when the app or session terminates
    revert_display_configuration = false;
  }

  void resume(bool &host_audio, resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);

    pt::ptree tree;
    auto g = util::fail_guard([&]() {
      std::ostringstream data;

      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;
    });

    auto named_cert_p = get_verified_cert(request);
    if (!(named_cert_p->perm & PERM::_allow_view)) {
      BOOST_LOG(debug) << "Permission ViewApp denied for [" << named_cert_p->name << "] (" << (uint32_t) named_cert_p->perm << ")";

      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 403);
      tree.put("root.<xmlattr>.status_message", "Permission denied");

      return;
    }

    auto current_appid = proc::proc.running();
    if (current_appid == 0) {
      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 503);
      tree.put("root.<xmlattr>.status_message", "No running app to resume");

      return;
    }

    auto args = request->parse_query_string();
    if (
      args.find("rikey"s) == std::end(args) ||
      args.find("rikeyid"s) == std::end(args)
    ) {
      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Missing a required resume parameter");

      return;
    }

    // Newer Moonlight clients send localAudioPlayMode on /resume too,
    // so we should use it if it's present in the args and there are
    // no active sessions we could be interfering with.
    const bool no_active_sessions {rtsp_stream::session_count() == 0};
    if (no_active_sessions && args.find("localAudioPlayMode"s) != std::end(args)) {
      host_audio = util::from_view(get_arg(args, "localAudioPlayMode"));
    }
    auto launch_session = make_launch_session(host_audio, false, args, named_cert_p);

    if (!proc::proc.allow_client_commands || !named_cert_p->allow_client_commands) {
      launch_session->client_do_cmds.clear();
      launch_session->client_undo_cmds.clear();
    }

    if (config::input.enable_input_only_mode && current_appid == proc::input_only_app_id) {
      launch_session->input_only = true;
    }

    if (no_active_sessions && !proc::proc.virtual_display) {
      // We want to prepare display only if there are no active sessions
      // and the current session isn't virtual display at the moment.
      // This should be done before probing encoders as it could change the active displays.
      display_device::configure_display(config::video, *launch_session);

      // Probe encoders again before streaming to ensure our chosen
      // encoder matches the active GPU (which could have changed
      // due to hotplugging, driver crash, primary monitor change,
      // or any number of other factors).
      if (video::probe_encoders()) {
        tree.put("root.resume", 0);
        tree.put("root.<xmlattr>.status_code", 503);
        tree.put("root.<xmlattr>.status_message", "Failed to initialize video capture/encoding. Is a display connected and turned on?");

        return;
      }
    }

    auto encryption_mode = net::encryption_mode_for_address(request->remote_endpoint().address());
    if (!launch_session->rtsp_cipher && encryption_mode == config::ENCRYPTION_MODE_MANDATORY) {
      BOOST_LOG(error) << "Rejecting client that cannot comply with mandatory encryption requirement"sv;

      tree.put("root.<xmlattr>.status_code", 403);
      tree.put("root.<xmlattr>.status_message", "Encryption is mandatory for this host but unsupported by the client");
      tree.put("root.gamesession", 0);

      return;
    }

    tree.put("root.<xmlattr>.status_code", 200);
    tree.put(
      "root.sessionUrl0",
      std::format(
        "{}{}:{}",
        launch_session->rtsp_url_scheme,
        net::addr_to_url_escaped_string(request->local_endpoint().address()),
        static_cast<int>(net::map_port(rtsp_stream::RTSP_SETUP_PORT))
      )
    );
    tree.put("root.resume", 1);

    rtsp_stream::launch_session_raise(launch_session);

#if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1
    system_tray::update_tray_client_connected(named_cert_p->name);
#endif
  }

  void cancel(resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);

    pt::ptree tree;
    auto g = util::fail_guard([&]() {
      std::ostringstream data;

      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;
    });

    auto named_cert_p = get_verified_cert(request);
    if (!(named_cert_p->perm & PERM::launch)) {
      BOOST_LOG(debug) << "Permission CancelApp denied for [" << named_cert_p->name << "] (" << (uint32_t)named_cert_p->perm << ")";

      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 403);
      tree.put("root.<xmlattr>.status_message", "Permission denied");

      return;
    }

    tree.put("root.cancel", 1);
    tree.put("root.<xmlattr>.status_code", 200);

    rtsp_stream::terminate_sessions();

    if (proc::proc.running() > 0) {
      proc::proc.terminate();
    }

    // The config needs to be reverted regardless of whether "proc::proc.terminate()" was called or not.
    display_device::revert_configuration();
  }

  void appasset(resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);

    auto fg = util::fail_guard([&]() {
      response->write(SimpleWeb::StatusCode::server_error_internal_server_error);
      response->close_connection_after_response = true;
    });

    auto named_cert_p = get_verified_cert(request);

    if (!(named_cert_p->perm & PERM::_all_actions)) {
      BOOST_LOG(debug) << "Permission Get AppAsset denied for [" << named_cert_p->name << "] (" << (uint32_t)named_cert_p->perm << ")";

      fg.disable();
      response->write(SimpleWeb::StatusCode::client_error_unauthorized);
      response->close_connection_after_response = true;
      return;
    }

    auto args = request->parse_query_string();
    auto app_image = proc::proc.get_app_image(util::from_view(get_arg(args, "appid")));

    fg.disable();

    std::ifstream in(app_image, std::ios::binary);
    SimpleWeb::CaseInsensitiveMultimap headers;
    headers.emplace("Content-Type", "image/png");
    response->write(SimpleWeb::StatusCode::success_ok, in, headers);
    response->close_connection_after_response = true;
  }

  SimpleWeb::StatusCode clipboard_access(
    const crypto::named_cert_t &client,
    bool write,
    std::string_view type,
    const std::list<std::string> &session_uuids
  ) {
    auto needed = write ? PERM::clipboard_set : PERM::clipboard_read;
    if (!(client.perm & PERM::_allow_view) || !(client.perm & needed)) {
      BOOST_LOG(debug) << "Permission "sv << (write ? "Write"sv : "Read"sv) << " Clipboard denied for ["sv << client.name << "] ("sv << (uint32_t) client.perm << ')';
      return SimpleWeb::StatusCode::client_error_unauthorized;
    }

    if (type != "text"sv) {
      BOOST_LOG(debug) << "Clipboard type ["sv << type << "] is not supported!"sv;
      return SimpleWeb::StatusCode::client_error_bad_request;
    }

    if (std::find(session_uuids.begin(), session_uuids.end(), client.uuid) == session_uuids.end()) {
      BOOST_LOG(debug) << "Client ["sv << client.name << "] trying to "sv << (write ? "set"sv : "get"sv) << " clipboard is not connected to a stream"sv;
      return SimpleWeb::StatusCode::client_error_forbidden;
    }

    return SimpleWeb::StatusCode::success_ok;
  }

  void getClipboard(resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);

    auto named_cert_p = get_verified_cert(request);

    auto args = request->parse_query_string();
    auto status = clipboard_access(*named_cert_p, false, get_arg(args, "type", ""), rtsp_stream::get_all_session_uuids());
    if (status != SimpleWeb::StatusCode::success_ok) {
      response->write(status);
      response->close_connection_after_response = true;
      return;
    }

    auto content = platf::get_clipboard();
    if (!content) {
      // Not an empty clipboard: a client syncing it must not replace its own with nothing.
      BOOST_LOG(debug) << "Reading clipboard failed!";

      response->write(SimpleWeb::StatusCode::server_error_internal_server_error);
      response->close_connection_after_response = true;
      return;
    }

    response->write(*content);
    return;
  }

  void
  setClipboard(resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);

    auto named_cert_p = get_verified_cert(request);

    auto args = request->parse_query_string();
    auto status = clipboard_access(*named_cert_p, true, get_arg(args, "type", ""), rtsp_stream::get_all_session_uuids());
    if (status != SimpleWeb::StatusCode::success_ok) {
      response->write(status);
      response->close_connection_after_response = true;
      return;
    }

    std::string content = request->content.string();

    bool success = platf::set_clipboard(content);

    if (!success) {
      BOOST_LOG(debug) << "Setting clipboard failed!";

      response->write(SimpleWeb::StatusCode::server_error_internal_server_error);
      response->close_connection_after_response = true;
      return;
    }

    response->write();
    return;
  }

  void setup(const std::string &pkey, const std::string &cert) {
    conf_intern.pkey = pkey;
    conf_intern.servercert = cert;
  }

  void start() {
    platf::set_thread_name("nvhttp");
    auto shutdown_event = mail::man->event<bool>(mail::shutdown);

    auto port_http = net::map_port(PORT_HTTP);
    auto port_https = net::map_port(PORT_HTTPS);
    auto address_family = net::af_from_enum_string(config::sunshine.address_family);

    bool clean_slate = config::sunshine.flags[config::flag::FRESH_STATE];

    if (!clean_slate) {
      load_state();
    }

    auto pkey = file_handler::read_file(config::nvhttp.pkey.c_str());
    auto cert = file_handler::read_file(config::nvhttp.cert.c_str());
    setup(pkey, cert);

    // resume doesn't always get the parameter "localAudioPlayMode"
    // launch will store it in host_audio
    bool host_audio {};

    https_server_t https_server {config::nvhttp.cert, config::nvhttp.pkey};
    http_server_t http_server;

    // Verify certificates after establishing connection
    https_server.verify = [](req_https_t req, SSL *ssl) {
      crypto::x509_t x509 {
#if OPENSSL_VERSION_MAJOR >= 3
        SSL_get1_peer_certificate(ssl)
#else
        SSL_get_peer_certificate(ssl)
#endif
      };
      if (!x509) {
        BOOST_LOG(info) << "unknown -- denied"sv;
        return false;
      }

      bool verified = false;
      p_named_cert_t named_cert_p;

      auto fg = util::fail_guard([&]() {
        std::array<char, 256> subject_name;

        X509_NAME_oneline(X509_get_subject_name(x509.get()), subject_name.data(), subject_name.size());

        if (verified) {
          BOOST_LOG(debug) << subject_name.data() << " -- "sv << "verified, device name: "sv << named_cert_p->name;
        } else {
          BOOST_LOG(debug) << subject_name.data() << " -- "sv << "denied"sv;
        }

      });

      std::lock_guard lock {client_auth_mutex()};
      auto err_str = verify_client_certificate(x509.get(), named_cert_p);
      if (err_str) {
        BOOST_LOG(warning) << "SSL Verification error :: "sv << err_str;
        return verified;
      }

      verified = true;
      // Keep the certificate, not the record: every request checks it again (verified_handler()).
      X509_up_ref(x509.get());
      req->userp = std::make_shared<verified_client_t>(crypto::x509_t {x509.get()}, nullptr);

      return true;
    };

    https_server.on_verify_failed = respond_client_not_authorized;

    https_server.default_resource["GET"] = not_found<SunshineHTTPS>;
    // The handshake verified the connection once; verified_handler() checks the client again for every request, so
    // unpairing, disabling or editing a client applies to keep-alive connections too.
    https_server.resource["^/serverinfo$"]["GET"] = verified_handler(serverinfo<SunshineHTTPS>);
    https_server.resource["^/pair$"]["GET"] = [](auto resp, auto req) {
      pair<SunshineHTTPS>(resp, req);
    };
    https_server.resource["^/applist$"]["GET"] = verified_handler(applist);
    https_server.resource["^/appasset$"]["GET"] = verified_handler(appasset);
    https_server.resource["^/launch$"]["GET"] = verified_handler([&host_audio](resp_https_t resp, req_https_t req) {
      launch(host_audio, resp, req);
    });
    https_server.resource["^/resume$"]["GET"] = verified_handler([&host_audio](resp_https_t resp, req_https_t req) {
      resume(host_audio, resp, req);
    });
    https_server.resource["^/cancel$"]["GET"] = verified_handler(cancel);
    https_server.resource["^/actions/clipboard$"]["GET"] = verified_handler(getClipboard);
    https_server.resource["^/actions/clipboard$"]["POST"] = verified_handler(setClipboard);

    https_server.config.reuse_address = true;
    https_server.config.address = net::get_bind_address(address_family);
    https_server.config.port = port_https;

    http_server.default_resource["GET"] = not_found<SimpleWeb::HTTP>;
    http_server.resource["^/serverinfo$"]["GET"] = serverinfo<SimpleWeb::HTTP>;
    http_server.resource["^/pair$"]["GET"] = [](auto resp, auto req) {
      pair<SimpleWeb::HTTP>(resp, req);
    };

    http_server.config.reuse_address = true;
    http_server.config.address = net::get_bind_address(address_family);
    http_server.config.port = port_http;

    auto accept_and_run = [&](auto *web_server) {
      try {
        std::string name = "nvhttp::" + std::to_string(web_server->config.port);
        platf::set_thread_name(name);
        web_server->start();
      } catch (boost::system::system_error &err) {
        // It's possible the exception gets thrown after calling http_server->stop() from a different thread
        if (shutdown_event->peek()) {
          return;
        }

        BOOST_LOG(fatal) << "Couldn't start http server on ports ["sv << port_https << ", "sv << port_https << "]: "sv << err.what();
        shutdown_event->raise(true);
        return;
      }
    };
    std::jthread ssl {accept_and_run, &https_server};
    std::jthread tcp {accept_and_run, &http_server};

    // Wait for any event
    shutdown_event->view();

    // Answer and drop every pending pairing session.
    expire_pair_sessions(std::chrono::steady_clock::time_point::max());

    https_server.stop();
    http_server.stop();

    ssl.join();
    tcp.join();
  }

  std::string request_otp(const std::string& passphrase, const std::string& deviceName) {
    if (passphrase.size() < 4) {
      return "";
    }

    std::lock_guard lock {otp_mutex()};
    one_time_pin = crypto::rand_alphabet(4, "0123456789"sv);
    otp_passphrase = passphrase;
    otp_device_name = deviceName;
    otp_creation_time = std::chrono::steady_clock::now();

    return one_time_pin;
  }

  client_change_t retry_pending_unpairs() {
    std::lock_guard lock {client_auth_mutex()};
    // Only a save: another save (a new pairing, say) may already have written the removals.
    return {.applied = true, .saved = pending_unpairs.empty() || save_state()};
  }

  client_change_t erase_all_clients() {
    std::lock_guard lock {client_auth_mutex()};
    for (const auto &client : client_root.named_devices) {
      pending_unpairs.insert(client->uuid);
    }
    client_root = {};
    rebuild_client_cert_chain();
    // A revocation stays in effect even when it can't be saved: an admin must be able to cut clients off.
    return {.applied = true, .saved = save_state()};
  }

  void stop_session(stream::session_t& session, bool graceful) {
    if (graceful) {
      stream::session::graceful_stop(session);
    } else {
      stream::session::stop(session);
    }
  }

  bool find_and_stop_session(const std::string& uuid, bool graceful) {
    const auto sessions = rtsp_stream::find_sessions(uuid);
    for (const auto &session : sessions) {
      stop_session(*session, graceful);
    }
    return !sessions.empty();
  }

  void update_session_info(stream::session_t& session, const std::string& name, const crypto::PERM newPerm) {
    stream::session::update_device_info(session, name, newPerm);
  }

  bool find_and_udpate_session_info(const std::string& uuid, const std::string& name, const crypto::PERM newPerm) {
    // Every stream of the client, so none keeps the permissions it had.
    const auto sessions = rtsp_stream::find_sessions(uuid);
    for (const auto &session : sessions) {
      update_session_info(*session, name, newPerm);
    }
    return !sessions.empty();
  }

  /**
   * @brief Whether an edit of a client record only takes something away (permissions, client commands).
   *
   * @param before Record before the edit.
   * @param after Record after the edit.
   */
  bool only_revokes(const crypto::named_cert_t &before, const crypto::named_cert_t &after) {
    // Each remaining command is a later command of the old list, no more elevated: removals and lost elevation only.
    // Matching in order also keeps an added duplicate or a reordering from counting as a removal.
    const auto only_removes_commands = [](const cmd_list_t &old_commands, const cmd_list_t &new_commands) {
      auto next = old_commands.begin();
      for (const auto &command : new_commands) {
        next = std::find_if(next, old_commands.end(), [&command](const auto &old) {
          return old.cmd == command.cmd && (!command.elevated || old.elevated);
        });
        if (next == old_commands.end()) {
          return false;
        }
        ++next;
      }
      return true;
    };
    const auto before_perm = static_cast<std::uint32_t>(before.perm);
    const auto after_perm = static_cast<std::uint32_t>(after.perm);
    return (after_perm & ~before_perm) == 0 &&
           (!after.allow_client_commands || before.allow_client_commands) &&
           after.name == before.name && after.display_mode == before.display_mode &&
           only_removes_commands(before.do_cmds, after.do_cmds) && only_removes_commands(before.undo_cmds, after.undo_cmds) &&
           after.enable_legacy_ordering == before.enable_legacy_ordering &&
           after.always_use_virtual_display == before.always_use_virtual_display;
  }

  client_change_t update_client(const std::string &uuid, const std::optional<client_settings_t> &settings, const std::optional<bool> enabled) {
    if (uuid.empty()) {
      return {};  // No client has an empty UUID.
    }
    if (!settings && !enabled) {
      // Nothing requested: nothing to change or save (the endpoint only requires the UUID).
      return {.applied = true};
    }
    client_change_t change;
    std::string cert;
    std::string name;
    crypto::PERM perm = crypto::PERM::_no;
    bool settings_in_effect = false;
    {
      std::lock_guard lock {client_auth_mutex()};
      const auto client = std::ranges::find_if(client_root.named_devices, [&uuid](const p_named_cert_t &named_cert_p) {
        return named_cert_p->uuid == uuid;
      });
      if (client == client_root.named_devices.end()) {
        return change;
      }
      auto &named_cert = **client;
      const auto previous = named_cert;
      if (settings) {
        named_cert.name = settings->name;
        named_cert.display_mode = settings->display_mode;
        named_cert.perm = settings->perm;
        named_cert.do_cmds = settings->do_cmds;
        named_cert.undo_cmds = settings->undo_cmds;
        named_cert.enable_legacy_ordering = settings->enable_legacy_ordering;
        named_cert.allow_client_commands = settings->allow_client_commands;
        named_cert.always_use_virtual_display = settings->always_use_virtual_display;
      }
      if (enabled) {
        named_cert.enabled = *enabled;
      }
      const bool enabled_changed = named_cert.enabled != previous.enabled;
      if (enabled_changed) {
        rebuild_client_cert_chain();
      }

      // One write for the whole request.
      change = {.applied = true, .saved = save_state()};
      bool settings_undone = false;
      if (!change.saved) {
        // Grants are undone; revocations stay in effect, so an admin can always cut a client off.
        settings_undone = settings && !only_revokes(previous, named_cert);
        const bool enable_undone = enabled_changed && named_cert.enabled;
        if (settings_undone) {
          const bool kept_enabled = named_cert.enabled;
          named_cert = previous;
          named_cert.enabled = kept_enabled;
        }
        if (enable_undone) {
          named_cert.enabled = previous.enabled;
          rebuild_client_cert_chain();
        }
        // A disable is never undone and always stops the client's streams below, a repeated one too, so it counts as
        // kept. A changed enable is undone; a repeated enable changes nothing.
        const bool settings_kept = settings && !settings_undone;
        const bool disable_kept = enabled && !*enabled;
        change.applied = (!settings_undone && !enable_undone) || settings_kept || disable_kept;
        if (change.applied && (settings_undone || enable_undone)) {
          change.partly = std::format(
            "The save failed: {} is in effect but may be undone on restart, and {} was not made.",
            settings_kept ? "the settings change" : "disabling the client",
            settings_undone ? "the settings change" : "enabling the client"
          );
        }
      }
      settings_in_effect = settings && !settings_undone;
      cert = named_cert.cert;
      name = named_cert.name;
      perm = named_cert.perm;
    }

    // After the record: a request that starts now already sees the new permissions.
    if (settings_in_effect) {
      find_and_udpate_session_info(uuid, name, perm);
    }
    // A disabled client loses its streams, and the app when nobody else streams it (a disable is never undone).
    if (enabled && !*enabled) {
      rtsp_stream::terminate_sessions_by_cert(cert);
      if (rtsp_stream::session_count() == 0 && proc::proc.running() > 0) {
        proc::proc.terminate();
      }
    }
    return change;
  }

  client_change_t update_device_info(
    const std::string &uuid,
    const std::string &name,
    const std::string &display_mode,
    const cmd_list_t &do_cmds,
    const cmd_list_t &undo_cmds,
    const crypto::PERM newPerm,
    const bool enable_legacy_ordering,
    const bool allow_client_commands,
    const bool always_use_virtual_display
  ) {
    return update_client(
      uuid,
      client_settings_t {
        .name = name,
        .display_mode = display_mode,
        .do_cmds = do_cmds,
        .undo_cmds = undo_cmds,
        .perm = newPerm,
        .enable_legacy_ordering = enable_legacy_ordering,
        .allow_client_commands = allow_client_commands,
        .always_use_virtual_display = always_use_virtual_display,
      },
      std::nullopt
    );
  }

  client_change_t unpair_client(const std::string_view uuid) {
    bool no_clients_left = false;
    bool saved = true;
    bool retried = false;
    std::vector<std::string> removed_certs;
    {
      std::lock_guard lock {client_auth_mutex()};
      for (auto it = client_root.named_devices.begin(); it != client_root.named_devices.end();) {
        if ((*it)->uuid == uuid) {
          removed_certs.push_back((*it)->cert);
          it = client_root.named_devices.erase(it);
        } else {
          ++it;
        }
      }

      rebuild_client_cert_chain();
      // A revocation stays in effect even when it can't be saved (the caller reports that it will be undone on
      // restart): an admin must be able to cut a client off. Retrying the unpair of a client that is already gone
      // retries that save.
      if (!removed_certs.empty()) {
        pending_unpairs.emplace(uuid);
      }
      retried = removed_certs.empty() && pending_unpairs.contains(std::string {uuid});
      if (!removed_certs.empty() || retried) {
        saved = save_state();
      }
      no_clients_left = client_root.named_devices.empty();
    }

    const bool removed = !removed_certs.empty();
    if (retried) {
      // The client is already gone from memory; the save decides whether that lasts.
      return {.applied = true, .saved = saved};
    }
    if (removed) {
      // Every stream of the client, and the input devices it kept for a resume, not just the first stream found.
      for (const auto &cert : removed_certs) {
        rtsp_stream::terminate_sessions_by_cert(cert);
      }

      if (no_clients_left) {
        proc::proc.terminate();
      }
    }

    return {.applied = removed, .saved = saved};
  }

  client_change_t set_client_enabled(const std::string_view uuid, bool enabled) {
    return update_client(std::string {uuid}, std::nullopt, enabled);
  }

  std::string get_cert_by_uuid(const std::string_view uuid) {
    std::lock_guard lock {client_auth_mutex()};
    for (const auto &named_cert_p : client_root.named_devices) {
      if (named_cert_p->uuid == uuid) {
        return named_cert_p->cert;
      }
    }
    return {};
  }

#ifdef SUNSHINE_TESTS
  namespace test_support {
    std::unique_ptr<SimpleWeb::ServerBase<SunshineHTTPS>> make_https_server(
      const std::string &certificate_file,
      const std::string &private_key_file,
      std::shared_ptr<SimpleWeb::ScopeRunner> &handler_scope
    ) {
      /**
       * @brief Expose the production HTTPS handler scope to lifetime regression tests.
       */
      class test_https_server_t: public SunshineHTTPSServer {
      public:
        using SunshineHTTPSServer::handler_runner;
        using SunshineHTTPSServer::SunshineHTTPSServer;
      };

      auto server = std::make_unique<test_https_server_t>(certificate_file, private_key_file);
      handler_scope = server->handler_runner;
      return server;
    }

    void pair_http(
      std::shared_ptr<typename SimpleWeb::ServerBase<SimpleWeb::HTTP>::Response> response,
      std::shared_ptr<typename SimpleWeb::ServerBase<SimpleWeb::HTTP>::Request> request
    ) {
      pair<SimpleWeb::HTTP>(std::move(response), std::move(request));
    }

    std::size_t cert_chain_rebuilds() {
      std::lock_guard lock {client_auth_mutex()};
      return cert_chain_rebuild_count;
    }

    std::size_t state_writes() {
      std::lock_guard lock {client_auth_mutex()};
      return state_write_count;
    }

    void reset_client_state() {
      std::lock_guard lock {client_auth_mutex()};
      client_root = {};
      cert_chain.clear();
      pending_unpairs.clear();
    }

    std::string add_client(const std::string &name, std::string cert, bool enabled) {
      auto named_cert_p = std::make_shared<crypto::named_cert_t>();
      named_cert_p->name = name;
      named_cert_p->cert = std::move(cert);
      named_cert_p->perm = PERM::_default;
      named_cert_p->enable_legacy_ordering = true;
      named_cert_p->allow_client_commands = true;
      auto uuid = add_authorized_client(named_cert_p);
      if (!uuid.empty() && !enabled) {
        set_client_enabled(uuid, false);
      }
      return uuid;
    }

    bool duplicate_client(const std::string_view uuid) {
      std::lock_guard lock {client_auth_mutex()};
      const auto client_it = std::ranges::find_if(client_root.named_devices, [uuid](const p_named_cert_t &named_cert_p) {
        return named_cert_p->uuid == uuid;
      });
      if (client_it == client_root.named_devices.end()) {
        return false;
      }

      auto duplicate = std::make_shared<crypto::named_cert_t>(**client_it);
      duplicate->uuid = uuid_util::uuid_t::generate().string();
      client_root.named_devices.emplace_back(std::move(duplicate));
      rebuild_client_cert_chain();
      save_state();
      return true;
    }

    bool authorize_client_certificate(const std::string_view cert) {
      auto certificate = crypto::x509(cert);
      if (!certificate) {
        return false;
      }

      std::lock_guard lock {client_auth_mutex()};
      p_named_cert_t named_cert_p;
      return verify_client_certificate(certificate.get(), named_cert_p) == nullptr;
    }

    bool complete_pairing(const std::string_view pairing_id, const bool success) {
      std::scoped_lock lock {map_id_sess_mutex()};
      const auto sess_it = std::ranges::find_if(map_id_sess, [&](const auto &entry) {
        return entry.second.async_insert_pin.id == pairing_id;
      });
      if (sess_it == map_id_sess.end()) {
        return false;
      }

      nvhttp::complete_pairing(sess_it->second, success);
      map_id_sess.erase(sess_it);
      return true;
    }

    void reload_client_state() {
      load_state();
    }

    std::shared_ptr<crypto::named_cert_t> current_client_record(const std::string_view cert) {
      auto certificate = crypto::x509(cert);
      return nvhttp::current_client_record(certificate.get());
    }

    std::mutex &console_pin_mutex() {
      return nvhttp::console_pin_mutex();
    }
  }  // namespace test_support
#endif
}  // namespace nvhttp
