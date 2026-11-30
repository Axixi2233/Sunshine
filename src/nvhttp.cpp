/**
 * @file src/nvhttp.cpp
 * @brief Definitions for the nvhttp (GameStream) server.
 */
// macros
#define BOOST_BIND_GLOBAL_PLACEHOLDERS

// standard includes
#include <charconv>
#include <filesystem>
#include <fstream>
#include <format>
#include <string>
#include <utility>

// lib includes
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/context_base.hpp>
#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/property_tree/xml_parser.hpp>
#include <Simple-Web-Server/server_http.hpp>

// local includes
#include "config.h"
#include "display_control.h"
#include "display_device.h"
#include "file_handler.h"
#include "file_transfer.h"
#include "globals.h"
#include "httpcommon.h"
#include "logging.h"
#include "network.h"
#include "remote_play.h"
#include "nvhttp.h"
#include "platform/common.h"
#include "platform/mic_uplink.h"
#ifdef _WIN32
  #include "platform/windows/clipboard.h"
  #include "platform/windows/misc.h"
#endif
#include "process.h"
#include "rtsp.h"
#include "stream.h"
#include "system_tray.h"
#include "usbip.h"
#include "utility.h"
#include "uuid.h"
#include "video.h"

using namespace std::literals;

namespace nvhttp {

  static constexpr std::string_view EMPTY_PROPERTY_TREE_ERROR_MSG = "Property tree is empty. Probably, control flow got interrupted by an unexpected C++ exception. This is a bug in Sunshine. Moonlight-qt will report Malformed XML (missing root element)."sv;

  std::string mic_token_prefix_hex(const std::uint8_t *token, std::size_t count = 4) {
    static constexpr auto lut = "0123456789ABCDEF";
    std::string out;
    out.reserve(count * 2);

    for (std::size_t i = 0; i < count; ++i) {
      const auto value = token[i];
      out.push_back(lut[(value >> 4) & 0x0F]);
      out.push_back(lut[value & 0x0F]);
    }

    return out;
  }

  namespace fs = std::filesystem;
  namespace pt = boost::property_tree;

  crypto::cert_chain_t cert_chain;  ///< Certificate chain presented by Sunshine's GameStream HTTPS server.

  /**
   * @brief HTTPS server backend that adds Sunshine's client-certificate verification.
   */
  class SunshineHTTPSServer: public SimpleWeb::ServerBase<SunshineHTTPS> {
  public:
    /**
     * @brief Initialize the HTTPS server with Sunshine's certificate and key files.
     *
     * @param certification_file Path to the server certificate file.
     * @param private_key_file Path to the matching private key file.
     */
    SunshineHTTPSServer(const std::string &certification_file, const std::string &private_key_file):
        ServerBase<SunshineHTTPS>::ServerBase(443),
        context(boost::asio::ssl::context::tls_server) {
      // Disabling TLS 1.0 and 1.1 (see RFC 8996)
      context.set_options(boost::asio::ssl::context::no_tlsv1);
      context.set_options(boost::asio::ssl::context::no_tlsv1_1);
      context.use_certificate_chain_file(certification_file);
      context.use_private_key_file(private_key_file, boost::asio::ssl::context::pem);
    }

    std::function<int(SSL *)> verify;  ///< Callback that validates a client's TLS certificate after handshake.
    std::function<void(std::shared_ptr<Response>, std::shared_ptr<Request>)> on_verify_failed;  ///< Handler used to return the pairing challenge when client verification fails.

    /**
     * @brief Read the verified certificate from the TLS connection carrying this request.
     * @param request Incoming HTTPS request.
     * @return Peer certificate PEM, or an empty string after disconnection.
     */
    std::string verified_certificate(const std::shared_ptr<Request> &request) {
      std::lock_guard lock(verified_mutex);
      std::erase_if(verified_connections, [](const auto &connection) {
        return connection.expired();
      });
      for (const auto &weak : verified_connections) {
        if (const auto connection = weak.lock()) {
          SimpleWeb::error_code error;
          if (connection->socket->lowest_layer().remote_endpoint(error) == request->remote_endpoint() && !error) {
            crypto::x509_t certificate {SSL_get_peer_certificate(connection->socket->native_handle())};
            return certificate ? crypto::pem(certificate) : std::string {};
          }
        }
      }
      return {};
    }

  protected:
    boost::asio::ssl::context context;  ///< TLS server context configured with Sunshine's certificate and protocol policy.
    std::mutex verified_mutex;  ///< Protects active verified TLS connection references.
    std::vector<std::weak_ptr<Connection>> verified_connections;  ///< Connections available for request-scoped certificate lookup.

    /**
     * @brief Enable client-certificate verification after the listening socket is bound.
     */
    void after_bind() override {
      if (verify) {
        context.set_verify_mode(boost::asio::ssl::verify_peer | boost::asio::ssl::verify_fail_if_no_peer_cert | boost::asio::ssl::verify_client_once);
        context.set_verify_callback([](int verified, boost::asio::ssl::verify_context &ctx) {
          // To respond with an error message, a connection must be established
          return 1;
        });
      }
    }

    // This is Server<HTTPS>::accept() with SSL validation support added
    /**
     * @brief Accept a pending connection and arm the server for the next client.
     */
    void accept() override {
      auto connection = create_connection(*io_service, context);

      acceptor->async_accept(connection->socket->lowest_layer(), [this, connection](const SimpleWeb::error_code &ec) {
        auto lock = connection->handler_runner->continue_lock();
        if (!lock) {
          return;
        }

        if (ec != SimpleWeb::error::operation_aborted) {
          this->accept();
        }

        auto session = std::make_shared<Session>(config.max_request_streambuf_size, connection);

        if (!ec) {
          boost::asio::ip::tcp::no_delay option(true);
          SimpleWeb::error_code ec;
          session->connection->socket->lowest_layer().set_option(option, ec);

          session->connection->set_timeout(config.timeout_request);
          session->connection->socket->async_handshake(boost::asio::ssl::stream_base::server, [this, session](const SimpleWeb::error_code &ec) {
            session->connection->cancel_timeout();
            auto lock = session->connection->handler_runner->continue_lock();
            if (!lock) {
              return;
            }
            if (!ec) {
              if (verify && !verify(session->connection->socket->native_handle())) {
                this->write(session, on_verify_failed);
              } else {
                {
                  std::lock_guard verified_lock(verified_mutex);
                  std::erase_if(verified_connections, [](const auto &connection) {
                    return connection.expired();
                  });
                  verified_connections.push_back(session->connection);
                }
                this->read(session);
              }
            } else if (this->on_error) {
              this->on_error(session->request, ec);
            }
          });
        } else if (this->on_error) {
          this->on_error(session->request, ec);
        }
      });
    }
  };

  /**
   * @brief HTTPS server type used for GameStream endpoints requiring TLS.
   */
  using https_server_t = SunshineHTTPSServer;
  /**
   * @brief Plain HTTP server type used for GameStream endpoints without TLS.
   */
  using http_server_t = SimpleWeb::Server<SimpleWeb::HTTP>;

  /**
   * @brief Internal HTTPS credential paths for the configuration server.
   */
  struct conf_intern_t {
    std::string servercert;  ///< Server certificate PEM string.
    std::string pkey;  ///< Private key PEM string or path.
  } conf_intern;  ///< TLS credential paths loaded from Sunshine's runtime configuration.

  /**
   * @brief Certificate entry associated with a client name and UUID.
   */
  struct named_cert_t {
    std::string name;  ///< Human-readable name for this item.
    std::string uuid;  ///< Persistent Moonlight client UUID associated with the certificate.
    std::string cert;  ///< Certificate PEM string or path.
    bool enabled = true;  ///< Whether this persisted client entry may connect.
  };

  /**
   * @brief Persisted pairing data for one Moonlight client.
   */
  struct client_t {
    std::vector<named_cert_t> named_devices;  ///< Persisted Moonlight clients allowed to pair or reconnect.
  };

  // uniqueID, session
  std::unordered_map<std::string, pair_session_t> map_id_sess;  ///< Pairing sessions keyed by temporary unique ID.
  client_t client_root;  ///< In-memory representation of the paired-client database.
  std::recursive_mutex client_registry_mutex;  ///< Protects the paired devices and their GameStream TLS certificates.
  std::atomic<uint32_t> session_id_counter;  ///< Monotonic counter used to allocate GameStream session IDs.

  // Set by TLS verify callback, read by launch/resume handler (single-threaded HTTPS server)
  std::string last_verified_client_cert;  ///< Last client certificate accepted by the TLS verify callback.  // NOSONAR(cpp:S5421): intentionally mutable global

  /**
   * @brief Case-insensitive map used for HTTP headers and query parameters.
   */
  using args_t = SimpleWeb::CaseInsensitiveMultimap;
  /**
   * @brief Shared HTTPS response object passed to GameStream handlers.
   */
  using resp_https_t = std::shared_ptr<typename SimpleWeb::ServerBase<SunshineHTTPS>::Response>;
  /**
   * @brief Shared HTTPS request object received by GameStream handlers.
   */
  using req_https_t = std::shared_ptr<typename SimpleWeb::ServerBase<SunshineHTTPS>::Request>;
  /**
   * @brief Shared HTTP response object passed to redirect and discovery handlers.
   */
  using resp_http_t = std::shared_ptr<typename SimpleWeb::ServerBase<SimpleWeb::HTTP>::Response>;
  /**
   * @brief Shared HTTP request object received by redirect and discovery handlers.
   */
  using req_http_t = std::shared_ptr<typename SimpleWeb::ServerBase<SimpleWeb::HTTP>::Request>;

  /**
   * @brief Certificate operations supported by the pairing API.
   */
  enum class op_e {
    ADD,  ///< Add certificate
    REMOVE  ///< Remove certificate
  };

  /**
   * @brief Read a named query argument from the HTTP request map.
   *
   * @param args Parsed query-string argument map.
   * @param name Query parameter name to read.
   * @param default_value Value returned when the parameter is absent.
   * @return Query parameter value, default value, or an empty string.
   */
  std::string get_arg(const args_t &args, const char *name, const char *default_value = nullptr) {
    auto it = args.find(name);
    if (it == std::end(args)) {
      if (default_value != nullptr) {
        return std::string(default_value);
      }

      throw std::out_of_range(name);
    }
    return it->second;
  }

  /**
   * @brief Persist the current state to its backing store while holding the registry lock.
   * @return True when the replacement file was written successfully.
   */
  bool save_state() {
    const std::lock_guard lock(http::state_file_mutex);
    pt::ptree root;

    if (fs::exists(config::nvhttp.file_state)) {
      try {
        pt::read_json(config::nvhttp.file_state, root);
      } catch (std::exception &e) {
        BOOST_LOG(error) << "Couldn't read "sv << config::nvhttp.file_state << ": "sv << e.what();
        return false;
      }
    }

    root.erase("root"s);

    root.put("root.uniqueid", http::unique_id);
    client_t &client = client_root;
    pt::ptree node;

    pt::ptree named_cert_nodes;
    for (auto &named_cert : client.named_devices) {
      pt::ptree named_cert_node;
      named_cert_node.put("name"s, named_cert.name);
      named_cert_node.put("cert"s, named_cert.cert);
      named_cert_node.put("uuid"s, named_cert.uuid);
      named_cert_node.put("enabled"s, named_cert.enabled);
      named_cert_nodes.push_back(std::make_pair(""s, named_cert_node));
    }
    root.add_child("root.named_devices"s, named_cert_nodes);

    const fs::path output(config::nvhttp.file_state);
    auto temporary = output;
    temporary += ".pairing.tmp";
    auto cleanup = util::fail_guard([&] {
      std::error_code ignored;
      fs::remove(temporary, ignored);
    });
    try {
      std::ofstream file(temporary, std::ios::binary);
      pt::write_json(file, root);
      file.close();
      if (!file) {
        return false;
      }
      std::error_code error;
      fs::rename(temporary, output, error);
      return !error;
    } catch (std::exception &e) {
      BOOST_LOG(error) << "Couldn't write "sv << config::nvhttp.file_state << ": "sv << e.what();
      return false;
    }
  }

  /**
   * @brief Load state from its backing store.
   */
  void load_state() {
    const std::lock_guard registry_lock(client_registry_mutex);
    const std::lock_guard lock(http::state_file_mutex);
    if (!fs::exists(config::nvhttp.file_state)) {
      BOOST_LOG(info) << "File "sv << config::nvhttp.file_state << " doesn't exist"sv;
      http::unique_id = uuid_util::uuid_t::generate().string();
      return;
    }

    pt::ptree tree;
    try {
      pt::read_json(config::nvhttp.file_state, tree);
    } catch (std::exception &e) {
      BOOST_LOG(error) << "Couldn't read "sv << config::nvhttp.file_state << ": "sv << e.what();

      return;
    }

    auto unique_id_p = tree.get_optional<std::string>("root.uniqueid");
    if (!unique_id_p) {
      // This file doesn't contain moonlight credentials
      http::unique_id = uuid_util::uuid_t::generate().string();
      return;
    }
    http::unique_id = std::move(*unique_id_p);

    auto root = tree.get_child("root");
    client_t client;

    // Import from old format
    if (root.get_child_optional("devices")) {
      auto device_nodes = root.get_child("devices");
      for (auto &[_, device_node] : device_nodes) {
        auto uniqID = device_node.get<std::string>("uniqueid");

        if (device_node.count("certs")) {
          for (auto &[_, el] : device_node.get_child("certs")) {
            named_cert_t named_cert;
            named_cert.name = ""s;
            named_cert.cert = el.get_value<std::string>();
            named_cert.uuid = uuid_util::uuid_t::generate().string();
            client.named_devices.emplace_back(named_cert);
          }
        }
      }
    }

    if (root.count("named_devices")) {
      for (auto &[_, el] : root.get_child("named_devices")) {
        named_cert_t named_cert;
        named_cert.name = el.get_child("name").get_value<std::string>();
        named_cert.cert = el.get_child("cert").get_value<std::string>();
        named_cert.uuid = el.get_child("uuid").get_value<std::string>();
        named_cert.enabled = el.get<bool>("enabled", true);
        client.named_devices.emplace_back(named_cert);
      }
    }

    // Empty certificate chain and import certs from file
    cert_chain.clear();
    for (auto &named_cert : client.named_devices) {
      cert_chain.add(crypto::x509(named_cert.cert));
    }

    client_root = client;
  }

  /**
   * @brief Add authorized client data.
   *
   * @param name Human-readable name to assign.
   * @param cert Certificate data or object used by the operation.
   */
  void add_authorized_client(const std::string &name, std::string &&cert) {
    const std::lock_guard lock(client_registry_mutex);
    auto certificate = crypto::x509(cert);
    if (!certificate) {
      return;
    }
    client_t &client = client_root;
    named_cert_t named_cert;
    named_cert.name = name;
    named_cert.cert = crypto::pem(certificate);
    named_cert.uuid = uuid_util::uuid_t::generate().string();
    // Re-pairing replaces every legacy record with the same X.509 identity.
    std::erase_if(client.named_devices, [&certificate](const named_cert_t &existing) {
      auto existing_certificate = crypto::x509(existing.cert);
      return existing_certificate && X509_cmp(existing_certificate.get(), certificate.get()) == 0;
    });
    client.named_devices.emplace_back(named_cert);

    if (!config::sunshine.flags[config::flag::FRESH_STATE]) {
      save_state();
    }
  }

  bool register_qr_client(const std::string &name, crypto::x509_t certificate) {
    const std::lock_guard lock(client_registry_mutex);
    if (config::sunshine.flags[config::flag::FRESH_STATE]) {
      return false;
    }
    const auto pem = crypto::pem(certificate);
    const auto existing = std::ranges::find(client_root.named_devices, pem, &named_cert_t::cert);
    if (existing != client_root.named_devices.end()) {
      return existing->enabled;
    }
    client_root.named_devices.push_back({name, uuid_util::uuid_t::generate().string(), pem});
    if (!save_state()) {
      client_root.named_devices.pop_back();
      return false;
    }
    cert_chain.add(std::move(certificate));
    return true;
  }

#ifdef SUNSHINE_TESTS
  /**
   * @brief Run client database tests without changing persisted or existing client state.
   * @param test Assertions to execute against an empty in-memory database.
   */
  void test_with_isolated_clients(const std::function<void()> &test) {
    auto original = std::move(client_root);
    const auto flags = config::sunshine.flags;
    auto restore = util::fail_guard([&]() {
      client_root = std::move(original);
      config::sunshine.flags = flags;
    });
    client_root = {};
    config::sunshine.flags.set(config::flag::FRESH_STATE);
    test();
  }
#endif

  /**
   * @brief Create launch session.
   *
   * @param host_audio Host audio.
   * @param args Arguments forwarded to the callable or parser.
   * @param peer Authenticated client's network address used to choose direct LAN or public TLS transport.
   * @return Constructed launch session object.
   */
  std::shared_ptr<rtsp_stream::launch_session_t> make_launch_session(bool host_audio, const args_t &args, const std::string &peer) {
    auto launch_session = std::make_shared<rtsp_stream::launch_session_t>();

    launch_session->id = ++session_id_counter;

    auto rikey = util::from_hex_vec(get_arg(args, "rikey"), true);
    std::copy(rikey.cbegin(), rikey.cend(), std::back_inserter(launch_session->gcm_key));

    launch_session->host_audio = host_audio;
    std::stringstream mode = std::stringstream(get_arg(args, "mode", "0x0x0"));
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
        launch_session->fps = atoi(segment.c_str());
      }
      x++;
    }
    launch_session->unique_id = (get_arg(args, "uniqueid", "unknown"));
    launch_session->appid = (int) util::from_view(get_arg(args, "appid", "unknown"));
    launch_session->enable_sops = util::from_view(get_arg(args, "sops", "0"));
    launch_session->surround_info = (int) util::from_view(get_arg(args, "surroundAudioInfo", "196610"));
    launch_session->surround_params = (get_arg(args, "surroundParams", ""));
    launch_session->continuous_audio = util::from_view(get_arg(args, "continuousAudio", "0"));
    launch_session->gcmap = (int) util::from_view(get_arg(args, "gcmap", "0"));
    launch_session->enable_hdr = util::from_view(get_arg(args, "hdrMode", "0"));
    launch_session->usbip_mode = get_arg(args, "usbipMode", "0") == "1" && !net::is_tailcat_peer(boost::asio::ip::make_address(peer));

    if (auto virtual_display_it = args.find("virtualDisplay"s); virtual_display_it != std::end(args)) {
      switch (util::from_view(virtual_display_it->second)) {
        case 0:
          launch_session->virtual_display_mode = rtsp_stream::virtual_display_mode_e::none;
          break;
        case 1:
          launch_session->virtual_display_mode = rtsp_stream::virtual_display_mode_e::extend;
          break;
        case 2:
          launch_session->virtual_display_mode = rtsp_stream::virtual_display_mode_e::exclusive;
          break;
        default:
          BOOST_LOG(warning) << "Ignoring unsupported virtualDisplay value ["sv << virtual_display_it->second << "] from launch request."sv;
          break;
      }
    }

    // Encrypted RTSP is enabled with client reported corever >= 1
    auto corever = util::from_view(get_arg(args, "corever", "0"));
    if (corever >= 1) {
      launch_session->rtsp_cipher = crypto::cipher::gcm_t {
        launch_session->gcm_key,
        false
      };
      launch_session->rtsp_iv_counter = 0;
    }
    launch_session->rtsp_url_scheme = launch_session->rtsp_cipher ? "rtspenc://"s : "rtsp://"s;
    launch_session->client_cert = last_verified_client_cert;
    if (launch_session->usbip_mode && get_arg(args, "usbipTls", "0") == "1" && !launch_session->client_cert.empty() && !usbip::is_lan_peer(peer)) {
      launch_session->usbip_token = util::hex_vec(crypto::rand(32));
    }

    // Generate the unique identifiers for this connection that we will send later during RTSP handshake
    unsigned char raw_payload[8];
    RAND_bytes(raw_payload, sizeof(raw_payload));
    launch_session->av_ping_payload = util::hex_vec(raw_payload);
    RAND_bytes((unsigned char *) &launch_session->control_connect_data, sizeof(launch_session->control_connect_data));

    launch_session->iv.resize(16);
    uint32_t prepend_iv = util::endian::big<uint32_t>((int) util::from_view(get_arg(args, "rikeyid")));
    auto prepend_iv_p = (uint8_t *) &prepend_iv;
    std::copy(prepend_iv_p, prepend_iv_p + sizeof(prepend_iv), std::begin(launch_session->iv));
    return launch_session;
  }

  void append_mic_uplink_response_fields(pt::ptree &tree, const stream::mic_uplink_info_t &mic_uplink_info) {
    BOOST_LOG(info) << "Advertising client microphone uplink for active session ["sv << mic_uplink_info.session_id
                    << "] tokenPrefix=["sv << mic_token_prefix_hex(mic_uplink_info.token.data()) << ']';

    tree.put("root.axiMicEnabled", 1);
    tree.put("root.axiMicPort", static_cast<int>(net::map_port(stream::MIC_UPLINK_PORT)));
    tree.put("root.axiMicSessionId", mic_uplink_info.session_id);
    tree.put("root.axiMicCodec", "opus");
    tree.put("root.axiMicSampleRate", static_cast<int>(platf::mic_uplink::sample_rate));
    tree.put("root.axiMicChannels", static_cast<int>(platf::mic_uplink::channels));
    tree.put("root.axiMicFrameMs", static_cast<int>(platf::mic_uplink::frame_ms));
    tree.put("root.axiMicToken", util::hex_vec(mic_uplink_info.token, true));
  }

  void remove_session(const pair_session_t &sess) {
    map_id_sess.erase(sess.client.uniqueID);
  }

  /**
   * @brief Insert a pairing attempt, replacing an abandoned handshake after PIN approval.
   * @param session Fresh client identity and handshake state.
   * @return New session, or the existing session still waiting for PIN approval.
   */
  pair_session_t &insert_pair_session(pair_session_t &&session) {
    const auto id = session.client.uniqueID;
    const auto existing = map_id_sess.find(id);
    if (existing != map_id_sess.end() && existing->second.last_phase != PAIR_PHASE::NONE) {
      map_id_sess.erase(existing);
    }
    return map_id_sess.emplace(id, std::move(session)).first->second;
  }

  /**
   * @brief Return the GameStream pairing failure response.
   *
   * @param sess Pairing session that owns the request state.
   * @param tree XML property tree used for the response body.
   * @param status_msg Status msg.
   */
  void fail_pair(pair_session_t &sess, pt::ptree &tree, const std::string status_msg) {
    tree.put("root.paired", 0);
    tree.put("root.<xmlattr>.status_code", 400);
    tree.put("root.<xmlattr>.status_message", status_msg);
    remove_session(sess);  // Security measure, delete the session when something went wrong and force a re-pair
  }

  /**
   * @brief Return the server certificate text for pairing responses.
   *
   * @param sess Pairing session that owns the request state.
   * @param tree XML property tree used for the response body.
   * @param pin PIN supplied by the client during pairing.
   */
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

  /**
   * @brief Handle the client-challenge phase of GameStream pairing.
   *
   * @param sess Pairing session that owns the request state.
   * @param tree XML property tree used for the response body.
   * @param challenge Client challenge bytes from the pairing request.
   */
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

  /**
   * @brief Handle the server-challenge response phase of GameStream pairing.
   *
   * @param sess Pairing session that owns the request state.
   * @param tree XML property tree used for the response body.
   * @param encrypted_response Encrypted response.
   */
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

  /**
   * @brief Handle the client pairing-secret phase of GameStream pairing.
   *
   * @param sess Pairing session that owns the request state.
   * @param add_cert Add cert.
   * @param tree XML property tree used for the response body.
   * @param client_pairing_secret Client pairing secret.
   */
  void clientpairingsecret(pair_session_t &sess, std::shared_ptr<safe::queue_t<crypto::x509_t>> &add_cert, pt::ptree &tree, const std::string &client_pairing_secret) {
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
    if (same_hash && verify) {
      tree.put("root.paired", 1);
      add_cert->raise(crypto::x509(client.cert));

      // The client is now successfully paired and will be authorized to connect
      add_authorized_client(client.name, std::move(client.cert));
    } else {
      tree.put("root.paired", 0);
    }

    remove_session(sess);
    tree.put("root.<xmlattr>.status_code", 200);
  }

  template<class T>
  struct tunnel;

  /**
   * @brief HTTPS tunnel session used for encrypted client requests.
   */
  template<>
  struct tunnel<SunshineHTTPS> {
    static auto constexpr to_string = "HTTPS"sv;  ///< To string.
  };

  /**
   * @brief Plain HTTP server wrapper used for non-TLS endpoints.
   */
  template<>
  struct tunnel<SimpleWeb::HTTP> {
    static auto constexpr to_string = "NONE"sv;  ///< To string.
  };

  /**
   * @brief Write req details to the log.
   *
   * @param request HTTP request data from the client.
   */
  template<class T>
  void print_req(std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request) {
    BOOST_LOG(debug) << "TUNNEL :: "sv << tunnel<T>::to_string;

    BOOST_LOG(debug) << "METHOD :: "sv << request->method;
    BOOST_LOG(debug) << "DESTINATION :: "sv << request->path;

    for (auto &[name, val] : request->header) {
      BOOST_LOG(debug) << name << " -- " << val;
    }

    BOOST_LOG(debug) << " [--] "sv;

    for (auto &[name, val] : request->parse_query_string()) {
      BOOST_LOG(debug) << name << " -- " << val;
    }

    BOOST_LOG(debug) << " [--] "sv;
  }

  /**
   * @brief Return a GameStream HTTP not-found response.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  template<class T>
  void not_found(std::shared_ptr<typename SimpleWeb::ServerBase<T>::Response> response, std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request) {
    print_req<T>(request);

    pt::ptree tree;
    tree.put("root.<xmlattr>.status_code", 404);

    std::ostringstream data;

    pt::write_xml(data, tree);
    response->write(data.str());

    *response
      << "HTTP/1.1 404 NOT FOUND\r\n"
      << data.str();

    response->close_connection_after_response = true;
  }

  /**
   * @brief Dispatch the top-level GameStream pairing request by phase.
   *
   * @param add_cert Add cert.
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  template<class T>
  void pair(std::shared_ptr<safe::queue_t<crypto::x509_t>> &add_cert, std::shared_ptr<typename SimpleWeb::ServerBase<T>::Response> response, std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request) {
    print_req<T>(request);

    pt::ptree tree;

    auto fg = util::fail_guard([&]() {
      std::ostringstream data;

      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;
    });

    if (net::is_tailcat_peer(request->remote_endpoint().address())) {
      tree.put("root.<xmlattr>.status_code", 403);
      tree.put("root.<xmlattr>.status_message", "Pair directly with Sunshine before using remote play");
      return;
    }

    auto args = request->parse_query_string();
    if (args.find("uniqueid"s) == std::end(args)) {
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Missing uniqueid parameter");

      return;
    }

    auto uniqID {get_arg(args, "uniqueid")};

    args_t::const_iterator it;
    if (it = args.find("phrase"); it != std::end(args)) {
      if (it->second == "getservercert"sv) {
        pair_session_t sess;

        sess.client.uniqueID = std::move(uniqID);
        sess.client.cert = util::from_hex_vec(get_arg(args, "clientcert"), true);

        BOOST_LOG(debug) << sess.client.cert;
        auto &pending_session = insert_pair_session(std::move(sess));

        pending_session.async_insert_pin.salt = std::move(get_arg(args, "salt"));
        if (config::sunshine.flags[config::flag::PIN_STDIN]) {
          std::string pin;

          std::cout << "Please insert pin: "sv;
          std::getline(std::cin, pin);

          getservercert(pending_session, tree, pin);
          return;
        } else {
#if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1
          system_tray::update_tray_require_pin();
#endif
          pending_session.async_insert_pin.response = std::move(response);

          fg.disable();
          return;
        }
      } else if (it->second == "pairchallenge"sv) {
        tree.put("root.paired", 1);
        tree.put("root.<xmlattr>.status_code", 200);
        return;
      }
    }

    auto sess_it = map_id_sess.find(uniqID);
    if (sess_it == std::end(map_id_sess)) {
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Invalid uniqueid");

      return;
    }

    if (it = args.find("clientchallenge"); it != std::end(args)) {
      auto challenge = util::from_hex_vec(it->second, true);
      clientchallenge(sess_it->second, tree, challenge);
    } else if (it = args.find("serverchallengeresp"); it != std::end(args)) {
      auto encrypted_response = util::from_hex_vec(it->second, true);
      serverchallengeresp(sess_it->second, tree, encrypted_response);
    } else if (it = args.find("clientpairingsecret"); it != std::end(args)) {
      auto pairingsecret = util::from_hex_vec(it->second, true);
      clientpairingsecret(sess_it->second, add_cert, tree, pairingsecret);
    } else {
      tree.put("root.<xmlattr>.status_code", 404);
      tree.put("root.<xmlattr>.status_message", "Invalid pairing request");
    }
  }

  bool pin(std::string pin, std::string name) {
    pt::ptree tree;
    if (map_id_sess.empty()) {
      return false;
    }

    // ensure pin is 4 digits
    if (pin.size() != 4) {
      tree.put("root.paired", 0);
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put(
        "root.<xmlattr>.status_message",
        std::format("Pin must be 4 digits, {} provided", pin.size())
      );
      return false;
    }

    // ensure all pin characters are numeric
    if (!std::all_of(pin.begin(), pin.end(), ::isdigit)) {
      tree.put("root.paired", 0);
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Pin must be numeric");
      return false;
    }

    auto &sess = std::begin(map_id_sess)->second;
    getservercert(sess, tree, pin);
    sess.client.name = name;

    // response to the request for pin
    std::ostringstream data;
    pt::write_xml(data, tree);

    auto &async_response = sess.async_insert_pin.response;
    if (async_response.has_left() && async_response.left()) {
      async_response.left()->write(data.str());
    } else if (async_response.has_right() && async_response.right()) {
      async_response.right()->write(data.str());
    } else {
      return false;
    }

    // reset async_response
    async_response = std::decay_t<decltype(async_response.left())>();
    // response to the current request
    return true;
  }

  uint32_t get_codec_mode_flags() {
    uint32_t codec_mode_flags = SCM_H264;
    if (video::last_encoder_probe_supported_yuv444_for_codec[0]) {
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
    return codec_mode_flags;
  }

  /**
   * @brief Build the GameStream server-info response.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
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
    if (net::is_tailcat_peer(request->remote_endpoint().address())) {
      tree.put("root.axiTailcatRemotePlay", 1);
    }
    tree.put("root.MaxLumaPixelsHEVC", video::active_hevc_mode > 1 ? "1869449984" : "0");

    // Only include the MAC address for requests sent from paired clients over HTTPS.
    // For HTTP requests, use a placeholder MAC address that Moonlight knows to ignore.
    if constexpr (std::is_same_v<SunshineHTTPS, T>) {
      tree.put("root.mac", platf::get_mac_address(net::addr_to_normalized_string(local_endpoint.address())));
    } else {
      tree.put("root.mac", "00:00:00:00:00:00");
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

    auto current_appid = proc::proc.running();
    tree.put("root.PairStatus", pair_status);
    tree.put("root.currentgame", current_appid);
    tree.put("root.state", current_appid > 0 ? "SUNSHINE_SERVER_BUSY" : "SUNSHINE_SERVER_FREE");

    std::ostringstream data;

    pt::write_xml(data, tree);
    response->write(data.str());
    response->close_connection_after_response = true;
  }

  nlohmann::json get_all_clients() {
    const std::lock_guard lock(client_registry_mutex);
    nlohmann::json named_cert_nodes = nlohmann::json::array();
    client_t &client = client_root;
    for (auto &named_cert : client.named_devices) {
      nlohmann::json named_cert_node;
      named_cert_node["name"] = named_cert.name;
      named_cert_node["uuid"] = named_cert.uuid;
      named_cert_node["enabled"] = named_cert.enabled;
      named_cert_nodes.push_back(named_cert_node);
    }

    return named_cert_nodes;
  }

  /**
   * @brief Build the GameStream application list response.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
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

    for (auto &proc : proc::proc.get_apps()) {
      pt::ptree app;

      app.put("IsHdrSupported"s, video::active_hevc_mode >= 3 ? 1 : 0);
      app.put("AppTitle"s, proc.name);
      app.put("ID", proc.id);

      apps.push_back(std::make_pair("App", std::move(app)));
    }
  }

  /**
   * @brief Configure a first stream's display and verify an exclusive layout before and after encoder probing.
   * @param session Stream resolution, refresh rate and HDR preferences.
   * @param launching True on a new launch, when legacy extended HDR setup also runs.
   * @return Error message for the client, or an empty string on success.
   */
  std::string_view prepare_stream_display(const std::shared_ptr<rtsp_stream::launch_session_t> &session, bool launching) {
    const bool exclusive {proc::proc.virtual_display_active() && config::video.dd.configuration_option == config::video_t::dd_t::config_option_e::ensure_only_display};
    if (exclusive) {
      if (!display_device::configure_exclusive_display(config::video, *session)) {
        return "Windows could not activate only the virtual display."sv;
      }
    } else {
      display_device::configure_display(config::video, *session);
      if (launching && proc::proc.virtual_display_active()) {
        proc::proc.sync_virtual_display_hdr(session);
      }
    }

    // Probe again because the topology can change the active capture GPU.
    if (video::probe_encoders()) {
      return "Failed to initialize video capture/encoding. Is a display connected and turned on?"sv;
    }
    if (exclusive && !display_device::is_only_active_display(config::video.output_name)) {
      BOOST_LOG(error) << "Exclusive virtual display layout changed during encoder probing."sv;
      return "Windows could not keep only the virtual display active."sv;
    }
    return {};
  }

  /**
   * @brief Launch the requested application for a GameStream session.
   *
   * @param host_audio Host audio.
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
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
        if (proc::proc.virtual_display_active()) {
          proc::proc.release_virtual_display();
        } else {
          display_device::revert_configuration();
        }
      }
    });

    auto args = request->parse_query_string();
    if (
      args.find("rikey"s) == std::end(args) ||
      args.find("rikeyid"s) == std::end(args) ||
      args.find("localAudioPlayMode"s) == std::end(args) ||
      args.find("appid"s) == std::end(args)
    ) {
      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Missing a required launch parameter");

      return;
    }

    auto appid = util::from_view(get_arg(args, "appid"));

    auto current_appid = proc::proc.running();
    if (current_appid > 0) {
      tree.put("root.resume", 0);
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "An app is already running on this host");

      return;
    }

    host_audio = util::from_view(get_arg(args, "localAudioPlayMode"));
    auto launch_session = make_launch_session(host_audio, args, request->remote_endpoint().address().to_string());
    BOOST_LOG(info) << "Launch request received for app id ["sv << appid << ']';

    if (rtsp_stream::session_count() == 0) {
      // The display should be restored in case something fails as there are no other sessions.
      revert_display_configuration = true;

      if (appid > 0 && !proc::proc.prepare_virtual_display(static_cast<int>(appid), launch_session)) {
        tree.put("root.<xmlattr>.status_code", 503);
        tree.put("root.<xmlattr>.status_message", "Failed to create the required virtual display. Check the virtual display driver and host log.");
        tree.put("root.gamesession", 0);
        return;
      }

      if (const auto error = prepare_stream_display(launch_session, true); !error.empty()) {
        tree.put("root.<xmlattr>.status_code", 503);
        tree.put("root.<xmlattr>.status_message", std::string {error});
        tree.put("root.gamesession", 0);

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

    if (appid > 0) {
      auto err = proc::proc.execute((int) appid, launch_session);
      if (err) {
        tree.put("root.<xmlattr>.status_code", err);
        tree.put("root.<xmlattr>.status_message", "Failed to start the specified application");
        tree.put("root.gamesession", 0);

        return;
      }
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
    if (!launch_session->usbip_token.empty()) {
      tree.put("root.axiUsbIpTls", 1);
      tree.put("root.axiUsbIpToken", launch_session->usbip_token);
    }
    if (const auto source = usbip::import_source(launch_session->usbip_mode, request->remote_endpoint().address().to_string(), !launch_session->usbip_token.empty())) {
      tree.put("root.axiUsbIpHost", *source);
      BOOST_LOG(info) << "USB/IP IPv6 import source advertised to paired client: " << *source;
    }

    rtsp_stream::launch_session_raise(launch_session);

    // Stream was started successfully, we will revert the config when the app or session terminates
    revert_display_configuration = false;
  }

  /**
   * @brief Resume an existing GameStream session.
   *
   * @param host_audio Host audio.
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  void resume(bool &host_audio, resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);

    pt::ptree tree;
    auto g = util::fail_guard([&]() {
      std::ostringstream data;

      if (tree.empty()) {
        BOOST_LOG(error) << EMPTY_PROPERTY_TREE_ERROR_MSG;
      }

      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;
    });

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
    const auto launch_session = make_launch_session(host_audio, args, request->remote_endpoint().address().to_string());

    const auto encryption_mode = net::encryption_mode_for_address(request->remote_endpoint().address());
    if (!launch_session->rtsp_cipher && encryption_mode == config::ENCRYPTION_MODE_MANDATORY) {
      BOOST_LOG(error) << "Rejecting client that cannot comply with mandatory encryption requirement"sv;

      tree.put("root.<xmlattr>.status_code", 403);
      tree.put("root.<xmlattr>.status_message", "Encryption is mandatory for this host but unsupported by the client");
      tree.put("root.resume", 0);

      return;
    }

    if (no_active_sessions) {
      if (!proc::proc.prepare_virtual_display(current_appid, launch_session)) {
        tree.put("root.resume", 0);
        tree.put("root.<xmlattr>.status_code", 503);
        tree.put("root.<xmlattr>.status_message", "Failed to create the required virtual display. Check the virtual display driver and host log.");
        return;
      }

      if (const auto error = prepare_stream_display(launch_session, false); !error.empty()) {
        if (proc::proc.virtual_display_active()) {
          proc::proc.release_virtual_display();
        }
        tree.put("root.resume", 0);
        tree.put("root.<xmlattr>.status_code", 503);
        tree.put("root.<xmlattr>.status_message", std::string {error});

        return;
      }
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
    if (!launch_session->usbip_token.empty()) {
      tree.put("root.axiUsbIpTls", 1);
      tree.put("root.axiUsbIpToken", launch_session->usbip_token);
    }
    if (const auto source = usbip::import_source(launch_session->usbip_mode, request->remote_endpoint().address().to_string(), !launch_session->usbip_token.empty())) {
      tree.put("root.axiUsbIpHost", *source);
      BOOST_LOG(info) << "USB/IP IPv6 import source advertised to paired client: " << *source;
    }

    rtsp_stream::launch_session_raise(launch_session);
  }

  /**
   * @brief Return displays or apply a targeted display operation for a paired running client.
   * @param response HTTPS response.
   * @param request Request with the client unique ID and an optional JSON operation body.
   * @param certificate Verified certificate from this request's TLS connection.
   */
  void client_displays(resp_https_t response, req_https_t request, const std::string &certificate) {
    const auto args = request->parse_query_string();
    const auto unique_id = get_arg(args, "uniqueid");
    const bool changing = request->method == "POST";
    nlohmann::json result;
    if (!stream::owns_display_session(unique_id, certificate, changing)) {
      result = {{"status", false}, {"message", "An owned active stream is required. Display changes require a single active client."}};
    } else if (!changing) {
      result = display_control::inventory();
    } else {
      try {
        const auto body = request->content.string();
        if (body.size() > 4096) {
          result = {{"status", false}, {"message", "Display request is too large."}};
        } else {
          result = display_control::apply(nlohmann::json::parse(body));
        }
      } catch (const nlohmann::json::exception &) {
        result = {{"status", false}, {"message", "Invalid display request."}};
      }
    }
    response->write(result.dump(), {{"Content-Type", "application/json"}, {"Cache-Control", "no-store"}});
    response->close_connection_after_response = true;
  }

#ifdef _WIN32
  /**
   * @brief Send a clipboard error and log only its fixed status code.
   * @param response GameStream HTTPS response.
   * @param direction Fixed clipboard action label.
   * @param reason Error from the Windows clipboard.
   */
  static void send_clipboard_error(const resp_https_t &response, std::string_view direction, clipboard::error reason) {
    using status = SimpleWeb::StatusCode;
    auto code = status::server_error_service_unavailable;
    auto message = "clipboard_unavailable"sv;
    switch (reason) {
      case clipboard::error::empty:
        code = status::client_error_conflict;
        message = "clipboard_empty"sv;
        break;
      case clipboard::error::too_large:
        code = status::client_error_payload_too_large;
        message = "clipboard_too_large"sv;
        break;
      case clipboard::error::invalid_text:
        code = status::client_error_bad_request;
        message = "clipboard_invalid_text"sv;
        break;
      case clipboard::error::busy:
        code = status::client_error_conflict;
        message = "clipboard_busy"sv;
        break;
      case clipboard::error::unavailable:
        break;
    }
    BOOST_LOG(warning) << "[CLIPBOARD] direction="sv << direction << " result="sv << message;
    const nlohmann::json body {{"error", message}};
    response->write(code, body.dump(), {{"Content-Type", "application/json"}, {"Cache-Control", "no-store"}});
  }

  /**
   * @brief Read or write the clipboard for a paired client with an owned active stream.
   * @details GET replies with UTF-8 plain text. POST accepts UTF-8 plain text and replies
   *          with HTTP 204. The same 64 KiB limit applies to both directions.
   * @param response GameStream HTTPS response.
   * @param request Request with the stream owner ID and optional UTF-8 text.
   * @param certificate TLS certificate verified for this connection.
   */
  static void client_clipboard(const resp_https_t &response, const req_https_t &request, const std::string &certificate) {
    using status = SimpleWeb::StatusCode;
    const bool writing = request->method == "POST";
    const auto direction = writing ? "to_pc"sv : "to_phone"sv;
    const auto args = request->parse_query_string();
    if (!stream::owns_display_session(get_arg(args, "uniqueid", ""), certificate, false)) {
      BOOST_LOG(warning) << "[CLIPBOARD] direction="sv << direction << " result=session_unavailable"sv;
      response->write(status::client_error_forbidden, R"({"error":"clipboard_session_unavailable"})", {{"Content-Type", "application/json"}, {"Cache-Control", "no-store"}});
      return;
    }
    if (writing) {
      const auto result = clipboard::write_text(request->content.string());
      if (!result) {
        return send_clipboard_error(response, direction, result.error());
      }
      response->write(status::success_no_content, {{"Cache-Control", "no-store"}});
    } else {
      const auto result = clipboard::read_text();
      if (!result) {
        return send_clipboard_error(response, direction, result.error());
      }
      response->write(status::success_ok, *result, {{"Content-Type", "text/plain; charset=utf-8"}, {"Cache-Control", "no-store"}});
    }
    BOOST_LOG(info) << "[CLIPBOARD] direction="sv << direction << " result=ok"sv;
  }

  /**
   * @brief Paired file requests use the active stream's certificate and existing HTTPS listener.
   * @note The GameStream HTTP event loop owns this object, including the active uploads.
   */
  class client_file_service {
    using json = nlohmann::json;
    using status = SimpleWeb::StatusCode;
    using clock = std::chrono::steady_clock;

    /** @brief Owner-bound staging data and last activity time. */
    struct pending_upload {
      std::unique_ptr<file_transfer::upload> file;  ///< File in the receiving directory.
      std::string id;  ///< Client's unique queue item identifier.
      clock::time_point used;  ///< Last successful operation.
    };

    std::unordered_map<std::string, pending_upload> uploads;  ///< At most one upload per verified client.

    /** @brief Convert the native Windows path to UTF-8 for JSON. */
    static std::string utf8(const fs::path &path) {
      const auto result = path.u8string();
      return {result.begin(), result.end()};
    }

    /** @brief Read a nonnegative decimal from a request. */
    static std::uint64_t number(const args_t &args, const char *key) {
      const auto text = get_arg(args, key, "");
      std::uint64_t value {};
      const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
      if (error != std::errc {} || end != text.data() + text.size()) {
        throw std::invalid_argument("Invalid numeric argument");
      }
      return value;
    }

    /** @brief Convert a configured UTF-8 string to a filesystem path. */
    static fs::path native_path(std::string_view value) {
      return fs::path(std::u8string_view(reinterpret_cast<const char8_t *>(value.data()), value.size()));
    }

    /**
     * @brief Record a transfer event using approved stage names and a random trace identifier.
     * @param args Parsed request arguments.
     * @param result Internal success or failure code.
     * @param code Response status code.
     * @param system_error Windows storage error code, or zero.
     */
    static void log_transfer(const args_t &args, std::string_view result, status code, int system_error = 0) {
      const auto action = get_arg(args, "action", "info");
      const std::array known {"info"sv, "list"sv, "begin"sv, "write"sv, "read"sv, "finish"sv, "abort"sv};
      const auto stage = std::ranges::find(known, action) == known.end() ? "unknown"sv : std::string_view(action);
      const auto trace = get_arg(args, "trace", "");
      const auto value = get_arg(args, "offset", "0");
      std::uint64_t offset = 0;
      const auto parsed = std::from_chars(value.data(), value.data() + value.size(), offset);
      auto &level = result == "ok" ? info : warning;
      BOOST_LOG(level) << "[FILE_TRANSFER] trace="sv << file_transfer::diagnostic_trace(trace)
                       << " stage="sv << stage << " offset="sv << (parsed.ec == std::errc {} && parsed.ptr == value.data() + value.size() ? offset : 0)
                       << " result="sv << result << " http="sv << static_cast<int>(code) << " system_error="sv << system_error;
    }

    /** @brief Send and log a protocol reply that is readable only by the requesting client. */
    static void reply(const resp_https_t &response, const args_t &args, status code, const json &body, int system_error = 0) {
      const auto action = get_arg(args, "action", "info");
      if (action != "write" || code != status::success_ok) {
        log_transfer(args, body.value("error", "ok"), code, system_error);
      }
      response->write(code, body.dump(), {{"Content-Type", "application/json"}, {"Cache-Control", "no-store"}});
    }

  public:
    /**
     * @brief Return configuration or shared directory entries, or transfer a file chunk.
     * @param response GameStream HTTPS response.
     * @param request GameStream HTTPS request.
     * @param certificate Certificate from this request's verified TLS socket.
     */
    void handle(const resp_https_t &response, const req_https_t &request, const std::string &certificate) {
      const auto args = request->parse_query_string();
      if (!config::sunshine.file_transfer_enabled) {
        return reply(response, args, status::client_error_forbidden, {{"error", "disabled"}});
      }
      if (!stream::owns_display_session(get_arg(args, "uniqueid", ""), certificate, false)) {
        // The upload destructor uses the desktop user's permissions for cleanup.
        uploads.erase(certificate);
        return reply(response, args, status::client_error_forbidden, {{"error", "no_stream"}});
      }
      try {
        platf::with_desktop_user([&] {
          handle_files(response, request, certificate, args);
        });
      } catch (const std::invalid_argument &) {
        reply(response, args, status::client_error_bad_request, {{"error", "invalid_file"}});
      } catch (const std::system_error &error) {
        reply(response, args, status::server_error_internal_server_error, {{"error", "storage_unavailable"}}, error.code().value());
      } catch (const std::exception &) {
        reply(response, args, status::server_error_internal_server_error, {{"error", "storage_unavailable"}});
      }
    }

  private:
    /**
     * @brief Process a transfer request under the desktop user's filesystem permissions.
     * @param response GameStream HTTPS response.
     * @param request GameStream HTTPS request.
     * @param certificate Verified stream owner.
     * @param args Parsed request arguments.
     */
    void handle_files(const resp_https_t &response, const req_https_t &request, const std::string &certificate, const args_t &args) {
      const auto action = get_arg(args, "action", "info");
      const auto timestamp = clock::now();
      std::erase_if(uploads, [timestamp](const auto &entry) {
        return timestamp - entry.second.used > std::chrono::minutes(5);
      });
      const auto settings = config::decode_file_transfer_paths(config::sunshine.file_transfer_paths);
      if (request->method == "GET" && action == "info") {
        json shares = json::array();
        for (const auto &[id, root] : file_transfer::download_roots(settings, file_transfer::local_drives())) {
          shares.push_back({{"id", id}, {"name", utf8(root.filename().empty() ? root : root.filename())}});
        }
        const auto inbox = file_transfer::receiving_directory(settings);
        return reply(response, args, status::success_ok, {{"receive_path", utf8(inbox)}, {"shares", std::move(shares)}});
      }

      if (request->method == "GET" && (action == "list" || action == "read")) {
        const auto index = number(args, "share");
        fs::path root;
        if (index > 0 && index < settings.size()) {
          root = native_path(settings[index]);
        } else if (auto drive = file_transfer::local_drive(index)) {
          root = std::move(drive->path);
        } else {
          throw std::invalid_argument("Unknown shared directory");
        }
        const auto relative = get_arg(args, "path", "");
        if (action == "read") {
          const auto path = file_transfer::resolve(root, relative);
          if (std::to_string(fs::last_write_time(path).time_since_epoch().count()) != get_arg(args, "version", "")) {
            throw std::invalid_argument("Source file changed");
          }
          const auto offset = number(args, "offset");
          const auto size = number(args, "size");
          const auto bytes = file_transfer::download(root, relative, offset, size);
          if (offset == 0 || bytes.size() == size - offset) {
            log_transfer(args, "ok", status::success_ok);
          }
          response->write(status::success_ok, bytes, {{"Content-Type", "application/octet-stream"}, {"Cache-Control", "no-store"}});
          return;
        }

        const auto directory = file_transfer::resolve(root, relative);
        auto iterator = fs::directory_iterator(directory, fs::directory_options::skip_permission_denied);
        std::uint64_t next = number(args, "offset");
        for (std::uint64_t skipped = 0; skipped < next && iterator != fs::directory_iterator {}; ++skipped) {
          ++iterator;
        }
        json entries = json::array();
        for (int scanned = 0; scanned < 100 && iterator != fs::directory_iterator {}; ++scanned, ++next, ++iterator) {
          const auto name = utf8(iterator->path().filename());
          const auto child = relative.empty() ? name : relative + '/' + name;
          try {
            const auto path = file_transfer::resolve(root, child);
            const bool folder = fs::is_directory(path);
            if (folder || fs::is_regular_file(path)) {
              const auto time = fs::last_write_time(path);
              entries.push_back({{"name", name}, {"path", child}, {"directory", folder}, {"size", folder ? 0 : fs::file_size(path)}, {"version", std::to_string(time.time_since_epoch().count())}, {"modified", std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::file_clock::to_sys(time).time_since_epoch()).count()}});
            }
          } catch (const std::invalid_argument &) {
            // Skip reserved names or reparse points.
          } catch (const fs::filesystem_error &) {
            // A local file can disappear between enumeration and stat.
          }
        }
        return reply(response, args, status::success_ok, {{"entries", std::move(entries)}, {"next", iterator == fs::directory_iterator {} ? json(nullptr) : json(next)}});
      }

      if (request->method == "POST") {
        const auto id = get_arg(args, "id", "");
        if (id.empty() || id.size() > 80) {
          throw std::invalid_argument("Invalid transfer identifier");
        }
        const auto previous = uploads.find(certificate);
        if (action == "begin") {
          const auto inbox = file_transfer::receiving_directory(settings);
          uploads.erase(certificate);
          if (uploads.size() >= 16) {
            return reply(response, args, status::client_error_conflict, {{"error", "busy"}});
          }
          auto file = std::make_unique<file_transfer::upload>(inbox, get_arg(args, "name", ""), number(args, "size"));
          uploads.emplace(certificate, pending_upload {std::move(file), id, timestamp});
          return reply(response, args, status::success_ok, json::object());
        }
        if (previous == uploads.end() || previous->second.id != id) {
          return reply(response, args, status::client_error_not_found, {{"error", "missing_upload"}});
        }
        if (action == "write") {
          const auto offset = number(args, "offset");
          previous->second.file->append(offset, request->content.string());
          previous->second.used = timestamp;
          return reply(response, args, status::success_ok, json::object());
        }
        if (action == "finish") {
          auto file = std::move(previous->second.file);
          uploads.erase(previous);
          return reply(response, args, status::success_ok, {{"name", file->finish()}});
        }
        if (action == "abort") {
          uploads.erase(previous);
          return reply(response, args, status::success_ok, json::object());
        }
      }
      reply(response, args, status::client_error_bad_request, {{"error", "invalid_request"}});
    }
  };
#endif

  void microphone_uplink(resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);

    pt::ptree tree;
    auto g = util::fail_guard([&]() {
      std::ostringstream data;

      if (tree.empty()) {
        BOOST_LOG(error) << EMPTY_PROPERTY_TREE_ERROR_MSG;
      }

      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;
    });

    auto args = request->parse_query_string();
    const auto unique_id = get_arg(args, "uniqueid");
    if (unique_id.empty()) {
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Missing uniqueid parameter");
      tree.put("root.axiMicEnabled", 0);
      return;
    }

    const auto mic_uplink_info = stream::request_mic_uplink(unique_id, last_verified_client_cert);
    if (!mic_uplink_info) {
      tree.put("root.<xmlattr>.status_code", 404);
      tree.put("root.<xmlattr>.status_message", "No active streaming session matched the requested uniqueid");
      tree.put("root.axiMicEnabled", 0);
      return;
    }

    tree.put("root.<xmlattr>.status_code", 200);
    append_mic_uplink_response_fields(tree, *mic_uplink_info);
  }

  /**
   * @brief Check whether cel.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  void cancel(resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);

    pt::ptree tree;
    auto g = util::fail_guard([&]() {
      std::ostringstream data;

      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;
    });

    tree.put("root.cancel", 1);
    tree.put("root.<xmlattr>.status_code", 200);

    rtsp_stream::terminate_sessions();

    if (proc::proc.running() > 0) {
      proc::proc.terminate();
    }

    // A failed launch may still have changed the display without starting an app.
    if (proc::proc.virtual_display_active()) {
      proc::proc.release_virtual_display();
    } else {
      display_device::revert_configuration();
    }
  }

  /**
   * @brief Return an application asset requested by the client.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  void appasset(resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);

    auto args = request->parse_query_string();
    auto app_image = proc::proc.get_app_image((int) util::from_view(get_arg(args, "appid")));

    std::ifstream in(app_image, std::ios::binary);
    SimpleWeb::CaseInsensitiveMultimap headers;
    headers.emplace("Content-Type", "image/png");
    response->write(SimpleWeb::StatusCode::success_ok, in, headers);
    response->close_connection_after_response = true;
  }

  void setup(const std::string &pkey, const std::string &cert) {
    conf_intern.pkey = pkey;
    conf_intern.servercert = cert;
  }

  /**
   * @brief Check whether a paired client certificate is allowed to connect.
   *
   * @param cert_pem PEM-encoded client certificate to look up.
   * @return True when the client certificate belongs to an enabled device.
   */
  bool is_client_enabled(const std::string_view cert_pem);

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

    auto add_cert = std::make_shared<safe::queue_t<crypto::x509_t>>(30);

    // resume doesn't always get the parameter "localAudioPlayMode"
    // launch will store it in host_audio
    bool host_audio {};

    https_server_t https_server {config::nvhttp.cert, config::nvhttp.pkey};
    http_server_t http_server;
#ifdef _WIN32
    client_file_service client_files;
#endif

    // Verify certificates after establishing connection
    https_server.verify = [add_cert](SSL *ssl) {
      crypto::x509_t x509 {
#if OPENSSL_VERSION_MAJOR >= 3
        SSL_get1_peer_certificate(ssl)
#else
        SSL_get_peer_certificate(ssl)
#endif
      };
      if (!x509) {
        BOOST_LOG(info) << "unknown -- denied"sv;
        return 0;
      }

      int verified = 0;
      const std::lock_guard lock(client_registry_mutex);

      auto fg = util::fail_guard([&]() {
        char subject_name[256];

        X509_NAME_oneline(X509_get_subject_name(x509.get()), subject_name, sizeof(subject_name));

        BOOST_LOG(debug) << subject_name << " -- "sv << (verified ? "verified"sv : "denied"sv);
      });

      while (add_cert->peek()) {
        char subject_name[256];

        auto cert = add_cert->pop();
        X509_NAME_oneline(X509_get_subject_name(cert.get()), subject_name, sizeof(subject_name));

        BOOST_LOG(debug) << "Added cert ["sv << subject_name << ']';
        cert_chain.add(std::move(cert));
      }

      auto err_str = cert_chain.verify(x509.get());
      if (err_str) {
        BOOST_LOG(warning) << "SSL Verification error :: "sv << err_str;

        return verified;
      }

      // Check if this client is enabled
      auto pem = crypto::pem(x509);
      if (!is_client_enabled(pem)) {
        BOOST_LOG(info) << "Client is disabled -- denied"sv;
        return verified;
      }

      last_verified_client_cert = pem;
      verified = 1;

      return verified;
    };

    https_server.on_verify_failed = [](resp_https_t resp, req_https_t req) {
      pt::ptree tree;
      auto g = util::fail_guard([&]() {
        std::ostringstream data;

        pt::write_xml(data, tree);
        resp->write(data.str());
        resp->close_connection_after_response = true;
      });

      tree.put("root.<xmlattr>.status_code"s, 401);
      tree.put("root.<xmlattr>.query"s, req->path);
      tree.put("root.<xmlattr>.status_message"s, "The client is not authorized. Certificate verification failed."s);
    };

    https_server.default_resource["GET"] = not_found<SunshineHTTPS>;
    https_server.resource["^/serverinfo$"]["GET"] = serverinfo<SunshineHTTPS>;
    https_server.resource["^/pair$"]["GET"] = [&add_cert](auto resp, auto req) {
      pair<SunshineHTTPS>(add_cert, resp, req);
    };
    https_server.resource["^/applist$"]["GET"] = applist;
    https_server.resource["^/appasset$"]["GET"] = appasset;
    https_server.resource["^/launch$"]["GET"] = [&host_audio](auto resp, auto req) {
      launch(host_audio, resp, req);
    };
    https_server.resource["^/resume$"]["GET"] = [&host_audio](auto resp, auto req) {
      resume(host_audio, resp, req);
    };
    https_server.resource["^/mic-uplink$"]["GET"] = microphone_uplink;
#ifdef _WIN32
    // Simple-Web-Server buffers request bodies before routing them.
    https_server.config.max_request_streambuf_size = 256 * 1024;
    for (const auto *method : {"GET", "POST"}) {
      https_server.resource["^/file-transfer$"][method] = [&https_server, &client_files](auto response, auto request) {
        client_files.handle(response, request, https_server.verified_certificate(request));
      };
      https_server.resource["^/clipboard$"][method] = [&https_server](auto response, auto request) {
        client_clipboard(response, request, https_server.verified_certificate(request));
      };
    }
#endif
    https_server.resource["^/display-devices$"]["GET"] = [&https_server](auto response, auto request) {
      client_displays(response, request, https_server.verified_certificate(request));
    };
    https_server.resource["^/display-devices$"]["POST"] = [&https_server](auto response, auto request) {
      client_displays(response, request, https_server.verified_certificate(request));
    };
    https_server.resource["^/cancel$"]["GET"] = cancel;

    https_server.config.reuse_address = true;
    https_server.config.address = net::get_bind_address(address_family);
    https_server.config.port = port_https;

    http_server.default_resource["GET"] = not_found<SimpleWeb::HTTP>;
    http_server.resource["^/serverinfo$"]["GET"] = serverinfo<SimpleWeb::HTTP>;
    http_server.resource["^/pair$"]["GET"] = [&add_cert](auto resp, auto req) {
      pair<SimpleWeb::HTTP>(add_cert, resp, req);
    };

    http_server.config.reuse_address = true;
    http_server.config.address = net::get_bind_address(address_family);
    http_server.config.port = port_http;

    auto accept_and_run = [&](auto *http_server) {
      try {
        std::string name = "nvhttp::" + std::to_string(http_server->config.port);
        platf::set_thread_name(name);
        http_server->start();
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
    std::jthread tailcat_start;
#ifdef _WIN32
    if (config::sunshine.tailcat_remote_play && !clean_slate) {
      remote_play::configure((platf::appdata() / "tailcat-bindings.json").string(), http::unique_id, port_http, config::sunshine.tailcat_derp_map);
      tailcat_start = std::jthread {[] {
        // The Web UI can retry a failed startup.
        const auto started = remote_play::manage("start").value("status", false);
        remote_play::log_event("start", started ? "ok" : "unavailable");
        if (!started) {
          BOOST_LOG(warning) << "Remote Play runtime is unavailable";
        }
      }};
    }
#endif

    // Wait for any event
    shutdown_event->view();
#ifdef _WIN32
    if (tailcat_start.joinable()) {
      tailcat_start.join();
      remote_play::manage("stop");
    }
#endif

    https_server.stop();
    http_server.stop();

    ssl.join();
    tcp.join();
  }

  void erase_all_clients() {
    const std::lock_guard lock(client_registry_mutex);
    client_t client;
    client_root = client;
    cert_chain.clear();
    save_state();
  }

  bool unpair_client(const std::string_view uuid) {
    const std::lock_guard lock(client_registry_mutex);
    bool removed = false;
    client_t &client = client_root;
    for (auto it = client.named_devices.begin(); it != client.named_devices.end();) {
      if ((*it).uuid == uuid) {
        it = client.named_devices.erase(it);
        removed = true;
      } else {
        ++it;
      }
    }

    save_state();
    load_state();
    return removed;
  }

  bool set_client_enabled(const std::string_view uuid, bool enabled) {
    const std::lock_guard lock(client_registry_mutex);
    client_t &client = client_root;
    for (auto &named_cert : client.named_devices) {
      if (named_cert.uuid == uuid) {
        named_cert.enabled = enabled;
        save_state();
        return true;
      }
    }
    return false;
  }

  /**
   * @brief Get cert by UUID.
   */
  std::string get_cert_by_uuid(const std::string_view uuid) {
    const std::lock_guard lock(client_registry_mutex);
    for (const auto &named_cert : client_root.named_devices) {
      if (named_cert.uuid == uuid) {
        return named_cert.cert;
      }
    }
    return {};
  }

  /**
   * @brief Check whether a paired client certificate is allowed to connect.
   */
  bool is_client_enabled(const std::string_view cert_pem) {
    const std::lock_guard lock(client_registry_mutex);
    const client_t &client = client_root;
    for (const auto &named_cert : client.named_devices) {
      if (named_cert.cert == cert_pem) {
        return named_cert.enabled;
      }
    }
    return true;
  }
}  // namespace nvhttp
