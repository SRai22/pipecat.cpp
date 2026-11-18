#ifdef PIPECAT_WITH_WEBRTC

#include "pipecat/transports/smallwebrtc/connection.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <deque>
#include <format>
#include <mutex>
#include <random>

#include <rtc/rtc.hpp>
#if __has_include(<opus/opus.h>)
#include <opus/opus.h>
#else
#include <opus.h>
#endif

#include "pipecat/audio/resamplers/resampler.hpp"
#include "pipecat/utils/logger.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;
using Clock = std::chrono::steady_clock;

namespace {

constexpr const char* SIGNALLING_TYPE = "signalling";
constexpr size_t MAX_MESSAGE_QUEUE_SIZE = 50;
constexpr double DATA_CHANNEL_TIMEOUT_SECS = 10;
constexpr double ICE_GATHERING_TIMEOUT_SECS = 10;
constexpr double KEEP_ALIVE_SECS = 3;
constexpr int OPUS_CLOCK_RATE = 48000;
constexpr int OPUS_FRAME_MS = 20;

std::string random_hex(int bytes) {
  static std::mutex mutex;
  static std::mt19937_64 rng{std::random_device{}()};
  std::lock_guard lock(mutex);
  std::string out;
  for (int i = 0; i < bytes; ++i) out += std::format("{:02x}", static_cast<unsigned>(rng() & 0xFF));
  return out;
}

uint32_t random_ssrc() {
  auto hex = random_hex(4);
  return static_cast<uint32_t>(std::stoul(hex, nullptr, 16));
}

/// Opus codes 8, 12, 16, 24 and 48 kHz natively; anything else goes through the resampler at 48 kHz.
bool opus_native_rate(int rate) { return rate == 8000 || rate == 12000 || rate == 16000 || rate == 24000 || rate == 48000; }

std::string state_name(rtc::PeerConnection::State s) {
  switch (s) {
    case rtc::PeerConnection::State::New: return "new";
    case rtc::PeerConnection::State::Connecting: return "connecting";
    case rtc::PeerConnection::State::Connected: return "connected";
    case rtc::PeerConnection::State::Disconnected: return "disconnected";
    case rtc::PeerConnection::State::Failed: return "failed";
    case rtc::PeerConnection::State::Closed: return "closed";
  }
  return "unknown";
}

bool iequals(std::string_view a, std::string_view b) {
  return a.size() == b.size() &&
         std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) { return std::tolower(x) == std::tolower(y); });
}

}  // namespace

struct SmallWebRTCConnection::Impl : std::enable_shared_from_this<Impl> {
  Impl(SmallWebRTCConnection* owner, Executor ex, std::vector<IceServer> ice, int timeout_secs)
      : owner(owner),
        ex(ex),
        ice_servers(std::move(ice)),
        connection_timeout_secs(timeout_secs),
        connecting_timer(ex),
        data_channel_timer(ex),
        renegotiation_timer(ex),
        audio_out_timer(ex) {}

  SmallWebRTCConnection* owner;
  Executor ex;
  std::vector<IceServer> ice_servers;
  int connection_timeout_secs;
  std::string pc_id;

  // Loop thread only, unless noted.
  std::shared_ptr<rtc::PeerConnection> pc;
  int generation = 0;  ///< Bumped when the peer connection is replaced: callbacks of the old one are dropped.
  bool shut_down = false;
  std::optional<SmallWebRTCAnswer> answer;
  bool connect_invoked = false;
  rtc::PeerConnection::State state = rtc::PeerConnection::State::New;
  std::optional<Clock::time_point> last_received;
  std::shared_ptr<rtc::DataChannel> data_channel;
  std::deque<std::string> outgoing;
  bool data_channel_enabled = true;
  bool data_channel_timer_started = false;
  std::vector<json::value> pending_app_messages;
  bool renegotiation_in_progress = false;
  std::array<bool, 3> track_enabled{true, true, true};
  asio::steady_timer connecting_timer, data_channel_timer, renegotiation_timer;

  // Written by libdatachannel's `onTrack`, which runs inside setRemoteDescription.
  std::mutex tracks_mutex;
  std::vector<std::shared_ptr<rtc::Track>> tracks;  ///< libdatachannel only keeps weak references.
  std::shared_ptr<rtc::Track> audio_track;
  std::shared_ptr<rtc::RtpPacketizationConfig> rtp_config;
  std::shared_ptr<rtc::RtcpSrReporter> sr_reporter;

  // Audio in.
  AudioSink audio_sink;
  int in_rate = 16000;
  int in_channels = 1;
  int dec_rate = 16000;
  OpusDecoder* decoder = nullptr;
  std::vector<StreamResampler> in_resamplers;  ///< One per channel, when the rate is not native.
  std::optional<uint16_t> last_seq;

  // Audio out.
  int out_rate = 0;
  int enc_rate = 0;
  bool auto_silence = true;
  bool out_active = false;
  OpusEncoder* encoder = nullptr;
  StreamResampler out_resampler;
  std::string out_buffer;  ///< 16-bit mono PCM at enc_rate.
  Condition out_changed;
  asio::steady_timer audio_out_timer;
  uint32_t rtp_timestamp = 0;

  ~Impl() {
    if (decoder) opus_decoder_destroy(decoder);
    if (encoder) opus_encoder_destroy(encoder);
  }

  // -- helpers ---------------------------------------------------------------------------------------------------

  /// Runs `fn` on the loop thread, unless the peer connection was replaced or closed down meanwhile. Called from
  /// libdatachannel's threads.
  template <typename F>
  static void post_loop(const std::weak_ptr<Impl>& weak, Executor ex, int generation, F fn) {
    asio::post(ex, [weak, generation, fn = std::move(fn)]() mutable {
      auto self = weak.lock();
      if (self && !self->shut_down && self->generation == generation) fn(*self);
    });
  }

  /// Fires an event on the loop. The coroutine owns its arguments and only weakly refers to the connection: it
  /// may start after this call returns, even after the connection is gone.
  template <typename... Args>
  void emit(std::string event, Args... args) {
    if (shut_down || !owner) return;
    asio::co_spawn(
        ex,
        [](std::weak_ptr<SmallWebRTCConnection> weak, std::string name, Args... a) -> Awaitable<void> {
          if (auto connection = weak.lock()) co_await connection->call_event_handler(name, std::move(a)...);
        }(owner->weak_from_this(), std::move(event), std::move(args)...),
        asio::detached);
  }

  void start_timer(asio::steady_timer& timer, double secs, std::function<void(Impl&)> fn) {
    timer.expires_after(std::chrono::duration_cast<Clock::duration>(Seconds(secs)));
    timer.async_wait([weak = weak_from_this(), fn = std::move(fn)](error_code ec) {
      if (ec) return;
      if (auto self = weak.lock(); self && !self->shut_down) fn(*self);
    });
  }

  // -- peer connection -------------------------------------------------------------------------------------------

  void create_pc() {
    rtc::Configuration config;
    for (auto& s : ice_servers) {
      rtc::IceServer server(s.url);
      if (!s.username.empty()) {
        server.username = s.username;
        server.password = s.credential;
      }
      config.iceServers.push_back(std::move(server));
    }
    pc = std::make_shared<rtc::PeerConnection>(config);
    pc_id = owner->name() + "-" + random_hex(16);
    answer.reset();
    data_channel.reset();
    outgoing.clear();
    data_channel_enabled = true;
    data_channel_timer_started = false;
    pending_app_messages.clear();
    renegotiation_in_progress = false;
    last_received.reset();
    last_seq.reset();
    ++generation;

    auto weak = weak_from_this();
    auto g = generation;
    pc->onStateChange([weak, ex = ex, g](rtc::PeerConnection::State s) {
      post_loop(weak, ex, g, [s](Impl& self) { self.on_state(s); });
    });
    pc->onTrack([weak, g](std::shared_ptr<rtc::Track> track) {
      // Synchronous: the track's description must be settled before the answer is built.
      if (auto self = weak.lock()) self->on_track(std::move(track), g);
    });
    pc->onDataChannel([weak, ex = ex, g](std::shared_ptr<rtc::DataChannel> channel) {
      post_loop(weak, ex, g, [channel = std::move(channel)](Impl& self) mutable { self.on_data_channel(std::move(channel)); });
    });
  }

  /// Closes the peer connection and drops everything tied to it. The event for the closed state is still
  /// delivered, unless the connection is being replaced (`replace`).
  void close_pc(bool replace) {
    connecting_timer.cancel();
    data_channel_timer.cancel();
    stop_audio_output();
    if (replace) ++generation;
    auto old = std::exchange(pc, nullptr);
    data_channel.reset();
    {
      std::lock_guard lock(tracks_mutex);
      tracks.clear();
      audio_track.reset();
      rtp_config.reset();
      sr_reporter.reset();
    }
    outgoing.clear();
    data_channel_enabled = true;
    pending_app_messages.clear();
    if (old) {
      old->onStateChange(nullptr);
      old->onTrack(nullptr);
      old->onDataChannel(nullptr);
      old->close();
    }
    if (!replace) emit("closed");
  }

  void on_state(rtc::PeerConnection::State s) {
    if (!pc) return;  // closed meanwhile
    state = s;
    if (s == rtc::PeerConnection::State::Connecting) {
      start_timer(connecting_timer, connection_timeout_secs, [](Impl& self) {
        logger::warning("{}: timeout establishing the connection to the remote peer. Closing.", self.pc_id);
        self.close_pc(false);
      });
    } else {
      connecting_timer.cancel();
    }
    if (s == rtc::PeerConnection::State::Connected && !data_channel_timer_started) {
      data_channel_timer_started = true;
      start_timer(data_channel_timer, DATA_CHANNEL_TIMEOUT_SECS, [](Impl& self) {
        if (!self.data_channel || !self.data_channel->isOpen()) {
          logger::warning("{}: data channel not established within {}s after connection. Clearing message queue "
                          "and disabling future queueing.",
                          self.pc_id, DATA_CHANNEL_TIMEOUT_SECS);
          self.outgoing.clear();
          self.data_channel_enabled = false;
        }
      });
    }
    // The pipeline is not ready until connect(); it gets `connected` then.
    if (s == rtc::PeerConnection::State::Connected && !connect_invoked) return;
    logger::debug("{}: connection state changed to {}", pc_id, state_name(s));
    emit(state_name(s));
    if (s == rtc::PeerConnection::State::Failed) {
      logger::warning("{}: connection failed, closing peer connection.", pc_id);
      close_pc(false);
    }
  }

  // -- tracks ----------------------------------------------------------------------------------------------------

  void on_track(std::shared_ptr<rtc::Track> track, int g) {
    std::lock_guard lock(tracks_mutex);
    if (g != generation) return;
    tracks.push_back(track);
    auto desc = track->description();
    if (desc.type() != "audio" || audio_track) {
      // Video is not supported: refuse the m-line so the client knows, rather than accept and drop it.
      logger::info("{}: rejecting {} track '{}' (only one audio track is supported)", pc_id, desc.type(), track->mid());
      desc.markRemoved();
      track->setDescription(desc);
      track->onMessage([](rtc::binary) {}, nullptr);
      return;
    }
    int opus_pt = -1;
    for (int pt : desc.payloadTypes()) {
      if (auto* map = desc.rtpMap(pt); map && iequals(map->format, "opus")) opus_pt = pt;
    }
    if (opus_pt < 0) {
      logger::warning("{}: the offer has no Opus audio; rejecting the audio track", pc_id);
      desc.markRemoved();
      track->setDescription(desc);
      return;
    }
    // Answer with Opus only, and with an SSRC: the client cannot tell our packets apart without one.
    auto ssrc = random_ssrc();
    rtc::Description::Audio audio(track->mid(), rtc::Description::Direction::SendRecv);
    audio.addOpusCodec(opus_pt);
    audio.addSSRC(ssrc, "pipecat-audio");
    track->setDescription(audio);

    rtp_config = std::make_shared<rtc::RtpPacketizationConfig>(ssrc, "pipecat-audio", static_cast<uint8_t>(opus_pt),
                                                              rtc::OpusRtpPacketizer::DefaultClockRate);
    auto packetizer = std::make_shared<rtc::OpusRtpPacketizer>(rtp_config);
    sr_reporter = std::make_shared<rtc::RtcpSrReporter>(rtp_config);
    packetizer->addToChain(sr_reporter);
    packetizer->addToChain(std::make_shared<rtc::RtcpNackResponder>());
    packetizer->addToChain(std::make_shared<rtc::RtcpReceivingSession>());
    track->setMediaHandler(packetizer);
    audio_track = track;
    auto weak = weak_from_this();
    track->onMessage(
        [weak, ex = ex, g](rtc::binary packet) {
          post_loop(weak, ex, g, [packet = std::move(packet)](Impl& self) { self.on_rtp(packet); });
        },
        nullptr);
  }

  // -- data channel ----------------------------------------------------------------------------------------------

  void on_data_channel(std::shared_ptr<rtc::DataChannel> channel) {
    data_channel = channel;
    auto weak = weak_from_this();
    auto g = generation;
    channel->onOpen([weak, ex = ex, g] { post_loop(weak, ex, g, [](Impl& self) { self.flush_message_queue(); }); });
    channel->onMessage(
        [weak, ex = ex, g](rtc::binary) {},  // binary messages are not part of the protocol
        [weak, ex = ex, g](std::string text) {
          post_loop(weak, ex, g, [text = std::move(text)](Impl& self) { self.on_text_message(text); });
        });
    // A channel the client opened is usually open already when we hear of it, so no `open` will follow.
    if (channel->isOpen()) flush_message_queue();
  }

  void flush_message_queue() {
    data_channel_timer.cancel();
    if (!data_channel) return;
    logger::debug("{}: data channel is open, flushing queued messages", pc_id);
    while (!outgoing.empty()) {
      data_channel->send(std::move(outgoing.front()));
      outgoing.pop_front();
    }
  }

  bool connected() const {
    if (!connect_invoked) return false;
    // No keep-alive ever received: probably the client has no data channel, so trust the peer connection.
    if (!last_received) return state == rtc::PeerConnection::State::Connected;
    return std::chrono::duration<double>(Clock::now() - *last_received).count() < KEEP_ALIVE_SECS;
  }

  void on_text_message(const std::string& text) {
    // The client's keep-alive: a way to notice that it went away without the transport telling us.
    if (text.starts_with("ping")) {
      last_received = Clock::now();
      return;
    }
    boost::system::error_code ec;
    auto message = json::parse(text, ec);
    if (ec || !message.is_object()) {
      logger::error("{}: error parsing JSON message {}", pc_id, text);
      return;
    }
    auto& obj = message.as_object();
    auto type = obj.if_contains("type");
    auto inner = obj.if_contains("message");
    if (type && type->is_string() && type->as_string() == SIGNALLING_TYPE && inner && !inner->is_null()) {
      on_signalling_message(*inner);
    } else if (connected()) {
      emit("app-message", json::value(std::move(message)));
    } else {
      logger::debug("{}: client not connected. Queuing app-message.", pc_id);
      pending_app_messages.push_back(std::move(message));
    }
  }

  void on_signalling_message(const json::value& message) {
    logger::debug("{}: signalling message received: {}", pc_id, json::serialize(message));
    if (!message.is_object()) return;
    auto& obj = message.as_object();
    auto type = obj.if_contains("type");
    auto index = obj.if_contains("receiver_index");
    auto enabled = obj.if_contains("enabled");
    if (type && type->is_string() && type->as_string() == "trackStatus" && index && index->is_int64() && enabled &&
        enabled->is_bool()) {
      auto i = static_cast<int>(index->as_int64());
      if (i >= 0 && i < static_cast<int>(track_enabled.size())) track_enabled[i] = enabled->as_bool();
      emit("track-status", i, enabled->as_bool());
    } else {
      logger::warning("{}: unknown signalling message {}", pc_id, json::serialize(message));
    }
  }

  void send_text(const json::value& message) {
    auto text = json::serialize(message);
    if (data_channel && data_channel->isOpen()) {
      data_channel->send(std::move(text));
    } else if (data_channel_enabled) {
      if (outgoing.size() < MAX_MESSAGE_QUEUE_SIZE) {
        logger::debug("{}: data channel not ready, queuing message", pc_id);
        outgoing.push_back(std::move(text));
      } else {
        logger::warning("{}: message queue is full ({} messages). Discarding message.", pc_id, MAX_MESSAGE_QUEUE_SIZE);
      }
    }  // else: the client chose not to open a data channel
  }

  // -- audio in --------------------------------------------------------------------------------------------------

  void configure_decoder() {
    if (decoder) opus_decoder_destroy(decoder);
    decoder = nullptr;
    in_resamplers.clear();
    last_seq.reset();
    dec_rate = opus_native_rate(in_rate) ? in_rate : OPUS_CLOCK_RATE;
    int err = 0;
    decoder = opus_decoder_create(dec_rate, in_channels, &err);
    if (err != OPUS_OK) throw std::runtime_error(std::string("opus decoder: ") + opus_strerror(err));
    if (dec_rate != in_rate) in_resamplers.resize(static_cast<size_t>(in_channels));
  }

  void emit_decoded(const opus_int16* pcm, int samples_per_channel) {
    if (samples_per_channel <= 0 || !audio_sink) return;
    const size_t total = static_cast<size_t>(samples_per_channel) * static_cast<size_t>(in_channels);
    std::string out;
    if (dec_rate == in_rate) {
      out.assign(reinterpret_cast<const char*>(pcm), total * 2);
    } else {
      // Resample each channel on its own, then interleave again.
      std::vector<std::string> channels(static_cast<size_t>(in_channels));
      for (int c = 0; c < in_channels; ++c) {
        std::string mono(static_cast<size_t>(samples_per_channel) * 2, '\0');
        for (int i = 0; i < samples_per_channel; ++i) {
          std::memcpy(&mono[static_cast<size_t>(i) * 2], &pcm[static_cast<size_t>(i * in_channels + c)], 2);
        }
        channels[static_cast<size_t>(c)] = in_resamplers[static_cast<size_t>(c)].resample(mono, dec_rate, in_rate);
      }
      size_t n = channels[0].size() / 2;
      out.resize(n * static_cast<size_t>(in_channels) * 2);
      for (size_t i = 0; i < n; ++i) {
        for (int c = 0; c < in_channels; ++c) {
          std::memcpy(&out[(i * static_cast<size_t>(in_channels) + static_cast<size_t>(c)) * 2],
                      &channels[static_cast<size_t>(c)][i * 2], 2);
        }
      }
    }
    audio_sink(std::make_shared<InputAudioRawFrame>(std::move(out), in_rate, in_channels));
  }

  void on_rtp(const rtc::binary& packet) {
    if (!decoder || !audio_sink || packet.size() < 12) return;
    auto* p = reinterpret_cast<const uint8_t*>(packet.data());
    // RFC 5761: payload types 64-95 (with the marker bit masked) are RTCP.
    if (auto pt = p[1] & 0x7F; pt >= 64 && pt <= 95) return;
    if ((p[0] >> 6) != 2) return;
    size_t header = 12 + 4 * static_cast<size_t>(p[0] & 0x0F);
    if (p[0] & 0x10) {  // header extension
      if (packet.size() < header + 4) return;
      header += 4 + 4 * static_cast<size_t>((p[header + 2] << 8) | p[header + 3]);
    }
    size_t end = packet.size();
    if (p[0] & 0x20) end -= std::min<size_t>(end, p[end - 1]);  // padding
    if (header >= end) return;

    auto seq = static_cast<uint16_t>((p[2] << 8) | p[3]);
    std::array<opus_int16, 5760 * 2> pcm;  // 120 ms of stereo at 48 kHz
    if (last_seq) {
      auto gap = static_cast<int16_t>(seq - *last_seq);
      if (gap <= 0) return;  // a duplicate or a packet that came too late
      // Conceal a short loss rather than leave a hole.
      for (int i = 1; i < gap && i <= 5; ++i) {
        int n = opus_decode(decoder, nullptr, 0, pcm.data(), dec_rate / 1000 * OPUS_FRAME_MS, 0);
        if (n > 0) emit_decoded(pcm.data(), n);
      }
    }
    last_seq = seq;
    int n = opus_decode(decoder, p + header, static_cast<opus_int32>(end - header), pcm.data(), 5760, 0);
    if (n < 0) {
      logger::warning("{}: opus decode failed: {}", pc_id, opus_strerror(n));
      return;
    }
    emit_decoded(pcm.data(), n);
  }

  // -- audio out -------------------------------------------------------------------------------------------------

  void start_audio_output(int sample_rate, bool silence) {
    if (!audio_track || !rtp_config) {
      logger::warning("{}: no audio track to send on", pc_id);
      return;
    }
    stop_audio_output();
    out_rate = sample_rate;
    enc_rate = opus_native_rate(sample_rate) ? sample_rate : OPUS_CLOCK_RATE;
    auto_silence = silence;
    int err = 0;
    if (encoder) opus_encoder_destroy(encoder);
    encoder = opus_encoder_create(enc_rate, 1, OPUS_APPLICATION_VOIP, &err);
    if (err != OPUS_OK) throw std::runtime_error(std::string("opus encoder: ") + opus_strerror(err));
    out_resampler.reset();
    out_buffer.clear();
    out_active = true;
    asio::co_spawn(ex, audio_out_loop(shared_from_this(), generation), asio::detached);
  }

  void stop_audio_output() {
    out_active = false;
    audio_out_timer.cancel();
    out_buffer.clear();
    out_changed.notify_all();
  }

  /// Sends 20 ms of audio every 20 ms, or silence, which keeps the RTP clock on the wall clock.
  static Awaitable<void> audio_out_loop(std::shared_ptr<Impl> self, int g) {
    const auto step = std::chrono::milliseconds(OPUS_FRAME_MS);
    const size_t frame_bytes = static_cast<size_t>(self->enc_rate / 1000 * OPUS_FRAME_MS) * 2;
    auto next = Clock::now();
    std::array<unsigned char, 1275> packet;
    while (self->out_active && self->generation == g && !self->shut_down) {
      next += step;
      if (auto now = Clock::now(); now - next > std::chrono::milliseconds(200)) next = now;  // stalled: do not burst
      error_code ec;
      self->audio_out_timer.expires_at(next);
      co_await self->audio_out_timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
      if (ec || !self->out_active || self->generation != g || self->shut_down) break;

      std::string chunk;
      if (self->out_buffer.size() >= frame_bytes) {
        chunk = self->out_buffer.substr(0, frame_bytes);
        self->out_buffer.erase(0, frame_bytes);
      } else if (!self->out_buffer.empty()) {
        chunk = std::move(self->out_buffer);
        self->out_buffer.clear();
        chunk.resize(frame_bytes, '\0');  // a partial frame is padded with silence
      } else if (self->auto_silence) {
        chunk.assign(frame_bytes, '\0');
      }
      auto timestamp = self->rtp_timestamp;
      self->rtp_timestamp += OPUS_CLOCK_RATE / 1000 * OPUS_FRAME_MS;  // advances with the wall clock, audio or not
      if (!chunk.empty() && self->audio_track && self->audio_track->isOpen()) {
        int n = opus_encode(self->encoder, reinterpret_cast<const opus_int16*>(chunk.data()),
                            static_cast<int>(frame_bytes / 2), packet.data(), static_cast<opus_int32>(packet.size()));
        if (n > 0) {
          self->rtp_config->timestamp = self->rtp_config->startTimestamp + timestamp;
          try {
            self->audio_track->send(reinterpret_cast<const std::byte*>(packet.data()), static_cast<size_t>(n));
          } catch (const std::exception& e) {
            logger::debug("{}: audio send failed: {}", self->pc_id, e.what());
          }
        }
      }
      self->out_changed.notify_all();
    }
    self->out_changed.notify_all();
  }

  // -- answer ----------------------------------------------------------------------------------------------------

  Awaitable<void> create_answer(std::string sdp, std::string type) {
    answer.reset();
    pc->setRemoteDescription(rtc::Description(sdp, type));
    // libdatachannel answers by itself. Wait until it has, and has gathered its candidates, so the answer is
    // complete: the client then needs no trickled candidates from us.
    auto deadline = Clock::now() + std::chrono::duration_cast<Clock::duration>(Seconds(ICE_GATHERING_TIMEOUT_SECS));
    while (true) {
      auto local = pc->localDescription();
      bool answered = local && pc->signalingState() == rtc::PeerConnection::SignalingState::Stable;
      if (answered && pc->gatheringState() == rtc::PeerConnection::GatheringState::Complete) break;
      if (Clock::now() > deadline) {
        if (!answered) throw std::runtime_error("SmallWebRTC connection produced no SDP answer");
        logger::warning("{}: ICE gathering did not finish in {}s; answering with the candidates found so far", pc_id,
                        ICE_GATHERING_TIMEOUT_SECS);
        break;
      }
      co_await sleep(Seconds(0.01));
    }
    auto local = pc->localDescription();
    answer = SmallWebRTCAnswer{std::string(*local), local->typeString(), pc_id};
  }

  void shutdown() {
    shut_down = true;
    owner = nullptr;
    connecting_timer.cancel();
    data_channel_timer.cancel();
    renegotiation_timer.cancel();
    audio_out_timer.cancel();
    out_changed.notify_all();
    if (auto old = std::exchange(pc, nullptr)) {
      old->onStateChange(nullptr);
      old->onTrack(nullptr);
      old->onDataChannel(nullptr);
      old->close();
    }
  }
};

//
// Public API
//

SmallWebRTCConnection::SmallWebRTCConnection(Executor executor, std::vector<IceServer> ice_servers,
                                             int connection_timeout_secs)
    : BaseObject(default_object_name("SmallWebRTCConnection")),
      impl_(std::make_shared<Impl>(this, executor, std::move(ice_servers), connection_timeout_secs)) {
  impl_->create_pc();
  for (auto* event : {"app-message", "track-status", "connecting", "connected", "disconnected", "closed", "failed", "new"}) {
    register_event_handler(event);
  }
}

SmallWebRTCConnection::~SmallWebRTCConnection() { impl_->shutdown(); }

const std::string& SmallWebRTCConnection::pc_id() const { return impl_->pc_id; }

Awaitable<void> SmallWebRTCConnection::initialize(std::string sdp, std::string type) {
  co_await impl_->create_answer(std::move(sdp), std::move(type));
}

std::optional<SmallWebRTCAnswer> SmallWebRTCConnection::get_answer() const { return impl_->answer; }

Awaitable<void> SmallWebRTCConnection::connect() {
  impl_->connect_invoked = true;
  if (!is_connected()) co_return;
  // Connected before the pipeline was ready: tell it now, and hand over what the client already said.
  co_await call_event_handler("connected");
  logger::debug("{}: flushing pending app-messages", impl_->pc_id);
  auto pending = std::exchange(impl_->pending_app_messages, {});
  for (auto& message : pending) co_await call_event_handler("app-message", std::move(message));
}

Awaitable<void> SmallWebRTCConnection::renegotiate(std::string sdp, std::string type, bool restart_pc) {
  logger::debug("{}: renegotiating", impl_->pc_id);
  if (restart_pc) {
    co_await call_event_handler("disconnected");
    logger::debug("{}: closing old peer connection", impl_->pc_id);
    impl_->close_pc(true);
    impl_->create_pc();
  }
  co_await impl_->create_answer(std::move(sdp), std::move(type));
  // The client gives no sign that it is done; two seconds is good enough, as upstream.
  impl_->renegotiation_in_progress = true;
  impl_->start_timer(impl_->renegotiation_timer, 2.0, [](Impl& self) { self.renegotiation_in_progress = false; });
}

Awaitable<void> SmallWebRTCConnection::disconnect() {
  send_app_message(json::object{{"type", SIGNALLING_TYPE}, {"message", json::object{{"type", "peerLeft"}}}});
  impl_->close_pc(false);
  co_return;
}

Awaitable<void> SmallWebRTCConnection::add_ice_candidate(IceCandidate candidate) {
  logger::debug("{}: adding remote candidate: {}", impl_->pc_id, candidate.candidate);
  // An empty candidate is an end-of-candidates marker (RFC 8840), which needs no action.
  if (candidate.candidate.empty() || !impl_->pc) co_return;
  impl_->pc->addRemoteCandidate(rtc::Candidate(candidate.candidate, candidate.sdp_mid));
}

bool SmallWebRTCConnection::is_connected() const { return impl_->connected(); }

void SmallWebRTCConnection::send_app_message(const json::value& message) { impl_->send_text(message); }

void SmallWebRTCConnection::ask_to_renegotiate() {
  if (impl_->renegotiation_in_progress) return;
  impl_->renegotiation_in_progress = true;
  send_app_message(json::object{{"type", SIGNALLING_TYPE}, {"message", json::object{{"type", "renegotiate"}}}});
}

void SmallWebRTCConnection::set_audio_input(int sample_rate, int channels, AudioSink sink) {
  if (channels != 1 && channels != 2) throw std::invalid_argument("WebRTC audio input has 1 or 2 channels");
  impl_->in_rate = sample_rate;
  impl_->in_channels = channels;
  impl_->audio_sink = std::move(sink);
  impl_->configure_decoder();
}

void SmallWebRTCConnection::start_audio_output(int sample_rate, bool auto_silence) {
  impl_->start_audio_output(sample_rate, auto_silence);
}

Awaitable<bool> SmallWebRTCConnection::write_audio(std::string_view pcm, double max_backlog_secs) {
  auto self = impl_;
  if (!self->out_active) co_return false;
  if (self->enc_rate == self->out_rate) {
    self->out_buffer.append(pcm);
  } else {
    self->out_buffer.append(self->out_resampler.resample(pcm, self->out_rate, self->enc_rate));
  }
  const auto max_bytes = static_cast<size_t>(max_backlog_secs * self->enc_rate) * 2;
  while (self->out_active && self->out_buffer.size() > max_bytes) co_await self->out_changed.wait();
  co_return self->out_active;
}

void SmallWebRTCConnection::clear_audio_output() {
  impl_->out_buffer.clear();
  impl_->out_changed.notify_all();
}

bool SmallWebRTCConnection::track_enabled(int receiver_index) const {
  return receiver_index >= 0 && receiver_index < static_cast<int>(impl_->track_enabled.size()) &&
         impl_->track_enabled[static_cast<size_t>(receiver_index)];
}

}  // namespace pipecat

#endif  // PIPECAT_WITH_WEBRTC
