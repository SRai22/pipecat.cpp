// A WebRTC peer connection for the SmallWebRTC transport (libdatachannel + Opus).
// Needs a pipecat built with PIPECAT_WITH_WEBRTC; the header itself pulls in no WebRTC library.
#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <boost/json.hpp>

#include "pipecat/frames/frames.hpp"
#include "pipecat/utils/asyncio.hpp"
#include "pipecat/utils/base_object.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// An ICE server: "stun:host:port" or "turn:host:port" (with credentials).
struct IceServer {
  std::string url;
  std::string username;
  std::string credential;
};

/// A remote ICE candidate. An empty `candidate` is the RFC 8840 end-of-candidates marker.
struct IceCandidate {
  std::string candidate;
  std::string sdp_mid;
  int sdp_mline_index = 0;
};

/// The answer to an offer, as the client expects it (`{"sdp", "type", "pc_id"}`).
struct SmallWebRTCAnswer {
  std::string sdp;
  std::string type;
  std::string pc_id;
};

/// Transceiver indexes of the client: audio, camera video, screen video.
inline constexpr int AUDIO_TRANSCEIVER_INDEX = 0;
inline constexpr int VIDEO_TRANSCEIVER_INDEX = 1;
inline constexpr int SCREEN_VIDEO_TRANSCEIVER_INDEX = 2;

/// One WebRTC session with a client: the SDP exchange, an Opus audio track each way, and the data channel the
/// client opens for application messages (RTVI) and signalling.
///
/// Everything libdatachannel reports on its own threads is moved onto the executor given to the constructor,
/// so handlers run on the pipeline's loop. Only audio is supported: video m-lines of an offer are answered
/// but their packets are dropped.
///
/// Events (as in Python): connecting, connected, disconnected, closed, failed, new (no arguments);
/// app-message(boost::json::value); track-status(int receiver_index, bool enabled). `connected` is held back
/// until `connect()` is called, so a transport that is not ready yet does not miss it. Create it with
/// `std::make_shared`: events are delivered through a weak reference to the connection.
class SmallWebRTCConnection : public BaseObject, public std::enable_shared_from_this<SmallWebRTCConnection> {
 public:
  using AudioSink = std::function<void(std::shared_ptr<InputAudioRawFrame>)>;

  explicit SmallWebRTCConnection(Executor executor, std::vector<IceServer> ice_servers = {},
                                 int connection_timeout_secs = 60);
  ~SmallWebRTCConnection() override;

  /// Identifies the session to the client ("SmallWebRTCConnection#<n>-<hex>").
  const std::string& pc_id() const;

  /// What the client asked for when it started the session (`requestData`, from the offer or from `/start`);
  /// null when it sent nothing. It comes from the client: check it before use.
  const boost::json::value& request_data() const { return request_data_; }
  void set_request_data(boost::json::value data) { request_data_ = std::move(data); }

  /// Takes the client's SDP offer and prepares the answer. Waits for ICE gathering, so the answer carries
  /// the server's candidates and the client needs no trickle ICE from this side.
  Awaitable<void> initialize(std::string sdp, std::string type);
  std::optional<SmallWebRTCAnswer> get_answer() const;

  /// Called by the transport once it is ready. Fires `connected` (now, or when the peer connects).
  Awaitable<void> connect();
  /// A new offer on an existing session. With `restart_pc` the peer connection is rebuilt.
  Awaitable<void> renegotiate(std::string sdp, std::string type, bool restart_pc = false);
  /// Tells the client we are leaving (`peerLeft`) and closes.
  Awaitable<void> disconnect();
  Awaitable<void> add_ice_candidate(IceCandidate candidate);

  /// True once `connect()` was called and the client is alive: its keep-alive pings are less than 3 s old,
  /// or, if it never pinged, the peer connection is connected.
  bool is_connected() const;

  /// Sends JSON on the data channel. Before it opens, up to 50 messages are queued; if it does not open
  /// within 10 s of the connection, queued messages are dropped and later ones are too.
  void send_app_message(const boost::json::value& message);
  /// Asks the client to renegotiate (a `renegotiate` signalling message).
  void ask_to_renegotiate();

  /// Delivers the client's audio as 16-bit PCM at `sample_rate` with `channels` (1 or 2).
  void set_audio_input(int sample_rate, int channels, AudioSink sink);
  /// Starts sending audio to the client, at `sample_rate`. With `auto_silence` the track sends silence while
  /// nothing is queued, which keeps the RTP clock running; without it nothing is sent.
  void start_audio_output(int sample_rate, bool auto_silence);
  /// Queues 16-bit mono PCM (a multiple of 10 ms) and returns when at most `max_backlog_secs` of it is still
  /// waiting, which paces the caller to real time. False if the connection is not sending.
  Awaitable<bool> write_audio(std::string_view pcm, double max_backlog_secs = 0.04);
  /// Drops queued audio (an interruption).
  void clear_audio_output();

  /// Whether the client has the track on (`trackStatus` messages switch it).
  bool track_enabled(int receiver_index) const;

 private:
  struct Impl;
  std::shared_ptr<Impl> impl_;
  boost::json::value request_data_;
};

}  // namespace pipecat
