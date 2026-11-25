// RTVI (Real-Time Voice Interface): the protocol between Pipecat bots and clients.
#pragma once

#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <boost/json.hpp>

#include "pipecat/observers/base_observer.hpp"
#include "pipecat/processors/frame_processor.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace rtvi {
inline constexpr const char* PROTOCOL_VERSION = "2.3.0";
inline constexpr int LEGACY_SUPPORTED_MAJOR = 1;
inline constexpr const char* MESSAGE_LABEL = "rtvi-ai";

/// {"label": "rtvi-ai", "type": type, "data": data, "id": id}
boost::json::object message(const std::string& type, boost::json::value data = nullptr,
                            std::optional<std::string> id = std::nullopt);
}  // namespace rtvi

/// A client message (`client-message`), for the application to answer.
struct RTVIClientMessage {
  std::string msg_id;
  std::string type;
  boost::json::value data;
};

/// A client-message as a frame, pushed downstream.
struct RTVIClientMessageFrame : SystemFrame {
  PIPECAT_FRAME(RTVIClientMessageFrame)
  std::string msg_id;
  std::string type;
  boost::json::value data;
};

/// Text the user typed (`send-text`), reported back as user input.
struct RTVISendTextFrame : SystemFrame {
  PIPECAT_FRAME(RTVISendTextFrame)
  std::string msg_id;
  std::string text;
  std::optional<std::string> user_id;
};

/// A server message to send to the client.
struct RTVIServerMessageFrame : SystemFrame {
  PIPECAT_FRAME(RTVIServerMessageFrame)
  boost::json::value data;
};

class RTVIObserver;

struct RTVIObserverParams {
  bool bot_output_enabled = true;
  bool bot_llm_enabled = true;
  bool bot_tts_enabled = true;
  bool bot_speaking_enabled = true;
  bool user_llm_enabled = true;
  bool user_speaking_enabled = true;
  bool vad_user_speaking_enabled = true;
  bool user_transcription_enabled = true;
  bool user_input_enabled = true;
  bool metrics_enabled = true;
  bool function_call_events_enabled = true;
};

/// Handles messages from an RTVI client and sends the bot's replies.
///
/// Sits first in the pipeline. Handles client-ready (answered with
/// bot-ready by `set_bot_ready()`), send-text, send-file, client-message,
/// disconnect-bot, dtmf, raw-audio(-batch) and llm-function-call-result.
///
/// Events: on_client_ready(), on_client_message(RTVIClientMessage), on_bot_started()
class RTVIProcessor : public FrameProcessor {
 public:
  RTVIProcessor();

  std::shared_ptr<RTVIObserver> create_rtvi_observer(RTVIObserverParams params = {});

  bool client_ready() const { return client_ready_; }
  Awaitable<void> set_client_ready();
  Awaitable<void> set_bot_ready(std::optional<boost::json::object> about = std::nullopt);
  Awaitable<void> interrupt_bot();
  Awaitable<void> send_server_message(boost::json::value data);
  Awaitable<void> send_server_response(const RTVIClientMessage& client_msg, boost::json::value data);
  Awaitable<void> send_error_response(const RTVIClientMessage& client_msg, const std::string& error);
  Awaitable<void> send_error(const std::string& error, bool fatal = false);
  /// Pushes an RTVI message to the transport.
  Awaitable<void> push_transport_message(boost::json::object message);

  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override;
  Awaitable<void> cleanup() override;

 private:
  Awaitable<void> handle_message(boost::json::object message);
  Awaitable<void> message_task_handler();
  Awaitable<void> handle_client_ready(const std::string& id, const boost::json::object& data);
  Awaitable<void> handle_send_text(const std::string& id, const boost::json::object& data);
  Awaitable<void> handle_send_file(const std::string& id, const boost::json::object& data);
  Awaitable<void> send_error_response(const std::string& id, const std::string& error);

  bool client_ready_ = false;
  std::string client_ready_id_;
  std::vector<int> client_version_{0, 0, 0};
  std::optional<bool> llm_skip_tts_;
  Queue<boost::json::object> message_queue_;
  Task message_task_;
};

/// Turns pipeline frames into RTVI messages for the client: speaking events,
/// transcriptions, LLM/TTS output, bot output, metrics and function calls.
class RTVIObserver : public BaseObserver {
 public:
  RTVIObserver(RTVIProcessor& rtvi, RTVIObserverParams params = {});

  Awaitable<void> on_push_frame(const FramePushed& data) override;

 private:
  /// The RTVI messages a frame push turns into (and the observer's state change).
  void messages_for(const FramePushed& data, std::vector<boost::json::object>& out);
  void bot_output_messages(const AggregatedTextFrame& frame, std::vector<boost::json::object>& out);
  boost::json::object metrics_message(const MetricsFrame& frame);

  RTVIProcessor& rtvi_;
  RTVIObserverParams params_;
  bool bot_is_speaking_ = false;
  std::deque<std::shared_ptr<AggregatedTextFrame>> queued_text_;
  std::string bot_transcription_;
};

}  // namespace pipecat
