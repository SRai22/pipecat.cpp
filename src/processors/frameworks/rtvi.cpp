#include "pipecat/processors/frameworks/rtvi.hpp"

#include <algorithm>
#include <cctype>
#include <sstream>

#include "pipecat/pipeline/worker.hpp"
#include "pipecat/processors/aggregators/llm_context.hpp"
#include "pipecat/transports/base_output.hpp"
#include "pipecat/utils/string.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;

PIPECAT_FRAME_DEFINE(RTVIClientMessageFrame)
PIPECAT_FRAME_DEFINE(RTVISendTextFrame)
PIPECAT_FRAME_DEFINE(RTVIServerMessageFrame)

namespace rtvi {
json::object message(const std::string& type, json::value data, std::optional<std::string> id) {
  json::object m{{"label", MESSAGE_LABEL}, {"type", type}};
  if (id) m["id"] = *id;
  if (!data.is_null()) m["data"] = std::move(data);
  return m;
}
}  // namespace rtvi

namespace {

std::string str_at(const json::object& o, std::string_view key) {
  auto* v = o.if_contains(key);
  return v && v->is_string() ? std::string(v->as_string()) : std::string();
}

const json::object& obj_at(const json::object& o, std::string_view key) {
  static const json::object empty;
  auto* v = o.if_contains(key);
  return v && v->is_object() ? v->as_object() : empty;
}

/// The bytes of standard, padded base64. Throws on anything else.
std::string strict_base64_decode(std::string_view text) {
  auto body = text;
  for (int i = 0; i < 2 && !body.empty() && body.back() == '='; ++i) body.remove_suffix(1);
  bool alphabet = std::all_of(body.begin(), body.end(), [](unsigned char c) { return std::isalnum(c) || c == '+' || c == '/'; });
  if (body.empty() || !alphabet || text.size() % 4 != 0) throw std::runtime_error("audio is not valid base64");
  return base64_decode(body);
}

/// The audio of a `raw-audio` or `raw-audio-batch` message. Throws if any part of it is malformed.
std::vector<FramePtr> raw_audio_frames(const json::object& data) {
  auto positive = [&](const char* key) {
    auto* v = data.if_contains(key);
    if (!v || !v->is_int64() || v->as_int64() <= 0 || v->as_int64() > 768000)
      throw std::runtime_error(std::string("raw audio needs a positive integer ") + key);
    return static_cast<int>(v->as_int64());
  };
  int sample_rate = positive("sampleRate");
  int channels = positive("numChannels");
  json::array chunks;
  if (auto* batch = data.if_contains("base64AudioBatch")) {
    if (!batch->is_array()) throw std::runtime_error("base64AudioBatch is not a list");
    chunks = batch->as_array();
  } else if (auto* one = data.if_contains("base64Audio")) {
    chunks.push_back(*one);
  }
  if (chunks.empty()) throw std::runtime_error("raw audio message has no audio");
  std::vector<FramePtr> frames;
  for (auto& chunk : chunks) {
    if (!chunk.is_string()) throw std::runtime_error("audio is not a string");
    auto pcm = strict_base64_decode(chunk.as_string());
    if (pcm.size() % (2 * static_cast<size_t>(channels)) != 0) throw std::runtime_error("audio ends mid-sample");
    frames.push_back(std::make_shared<InputAudioRawFrame>(std::move(pcm), sample_rate, channels));
  }
  return frames;
}

}  // namespace

//
// RTVIProcessor
//

RTVIProcessor::RTVIProcessor() : FrameProcessor({}, "RTVIProcessor") {
  register_event_handler("on_client_ready");
  register_event_handler("on_client_message");
  register_event_handler("on_bot_started");
}

std::shared_ptr<RTVIObserver> RTVIProcessor::create_rtvi_observer(RTVIObserverParams params) {
  return std::make_shared<RTVIObserver>(*this, params);
}

Awaitable<void> RTVIProcessor::set_client_ready() {
  logger::debug("{}: client is ready", name());
  client_ready_ = true;
  co_await call_event_handler("on_client_ready");
}

Awaitable<void> RTVIProcessor::set_bot_ready(std::optional<json::object> about) {
  json::object a = about ? *about : json::object{{"library", "pipecat-cpp"}, {"library_version", "0.1.0"}};
  // A legacy (1.x) client is answered in its own version.
  std::string version = rtvi::PROTOCOL_VERSION;
  if (client_version_[0] == rtvi::LEGACY_SUPPORTED_MAJOR)
    version = std::format("{}.{}.{}", client_version_[0], client_version_[1], client_version_[2]);
  json::object ready{{"version", version}, {"about", a}};
  if (is_set_up() && processor_setup().pipeline_worker) ready["capabilities"] = pipeline_worker().capabilities();
  co_await push_transport_message(rtvi::message("bot-ready", std::move(ready), client_ready_id_));
}

Awaitable<void> RTVIProcessor::interrupt_bot() { co_await broadcast_interruption(); }

Awaitable<void> RTVIProcessor::send_server_message(json::value data) {
  co_await push_transport_message(rtvi::message("server-message", std::move(data)));
}

Awaitable<void> RTVIProcessor::send_server_response(const RTVIClientMessage& client_msg, json::value data) {
  co_await push_transport_message(
      rtvi::message("server-response", json::object{{"t", client_msg.type}, {"d", std::move(data)}}, client_msg.msg_id));
}

Awaitable<void> RTVIProcessor::send_error_response(const RTVIClientMessage& client_msg, const std::string& error) {
  co_await send_error_response(client_msg.msg_id, error);
}

Awaitable<void> RTVIProcessor::send_error_response(const std::string& id, const std::string& error) {
  co_await push_transport_message(rtvi::message("error-response", json::object{{"error", error}}, id));
}

Awaitable<void> RTVIProcessor::send_error(const std::string& error, bool fatal) {
  co_await push_transport_message(rtvi::message("error", json::object{{"error", error}, {"fatal", fatal}}));
}

Awaitable<void> RTVIProcessor::push_transport_message(json::object message) {
  co_await push_frame(std::make_shared<OutputTransportMessageUrgentFrame>(std::move(message)));
}

Awaitable<void> RTVIProcessor::cleanup() {
  co_await FrameProcessor::cleanup();
  if (message_task_) co_await cancel_task(std::exchange(message_task_, nullptr));
}

Awaitable<void> RTVIProcessor::process_frame(FramePtr frame, FrameDirection direction) {
  co_await FrameProcessor::process_frame(frame, direction);

  if (is<StartFrame>(frame)) {
    co_await push_frame(frame, direction);
    if (!message_task_) message_task_ = create_task(message_task_handler(), "rtvi_messages");
    co_await call_event_handler("on_bot_started");
  } else if (is<CancelFrame>(frame)) {
    if (message_task_) co_await cancel_task(std::exchange(message_task_, nullptr));
    co_await push_frame(frame, direction);
  } else if (auto* err = frame_cast<ErrorFrame>(frame)) {
    co_await send_error(err->error, err->fatal);
    co_await push_frame(frame, direction);
  } else if (auto* m = frame_cast<InputTransportMessageFrame>(frame)) {
    if (m->message.is_object() && str_at(m->message.as_object(), "label") == rtvi::MESSAGE_LABEL) {
      message_queue_.put_nowait(m->message.as_object());
    } else {
      logger::warning("Ignoring not RTVI message: {}", json::serialize(m->message));
      co_await push_frame(frame, direction);
    }
  } else if (is<SystemFrame>(frame)) {
    co_await push_frame(frame, direction);
  } else if (is<EndFrame>(frame)) {
    co_await push_frame(frame, direction);
    if (message_task_) co_await cancel_task(std::exchange(message_task_, nullptr));
  } else if (auto* c = frame_cast<LLMConfigureOutputFrame>(frame)) {
    llm_skip_tts_ = c->skip_tts;
    co_await push_frame(frame, direction);
  } else {
    co_await push_frame(frame, direction);
  }
}

Awaitable<void> RTVIProcessor::message_task_handler() {
  while (true) co_await handle_message(co_await message_queue_.get());
}

Awaitable<void> RTVIProcessor::handle_message(json::object message) {
  auto type = str_at(message, "type");
  auto id = str_at(message, "id");
  const auto& data = obj_at(message, "data");
  std::exception_ptr error;
  try {
    if (type == "client-ready") {
      co_await handle_client_ready(id, data);
    } else if (type == "disconnect-bot") {
      co_await push_frame(std::make_shared<EndWorkerFrame>());
    } else if (type == "client-message") {
      auto f = std::make_shared<RTVIClientMessageFrame>();
      f->msg_id = id;
      f->type = str_at(data, "t");
      if (auto* d = data.if_contains("d")) f->data = *d;
      co_await push_frame(f);
      co_await call_event_handler("on_client_message", RTVIClientMessage{id, f->type, f->data});
    } else if (type == "send-text") {
      co_await handle_send_text(id, data);
    } else if (type == "send-file") {
      co_await handle_send_file(id, data);
    } else if (type == "raw-audio" || type == "raw-audio-batch") {
      // Decoded whole before any of it is pushed: a bad chunk drops the batch.
      for (auto& f : raw_audio_frames(data)) co_await push_frame(f);
    } else if (type == "dtmf") {
      if (auto* buttons = data.if_contains("buttons"); buttons && buttons->is_array()) {
        for (auto& b : buttons->as_array())
          if (b.is_string() && b.as_string().size() == 1)
            co_await push_frame(std::make_shared<InputDTMFFrame>(static_cast<KeypadEntry>(b.as_string()[0])));
      }
    } else if (type == "llm-function-call-result") {
      auto f = std::make_shared<FunctionCallResultFrame>();
      f->function_name = str_at(data, "function_name");
      f->tool_call_id = str_at(data, "tool_call_id");
      if (auto* a = data.if_contains("arguments")) f->arguments = *a;
      if (auto* r = data.if_contains("result")) f->result = *r;
      co_await push_frame(f);
    } else {
      logger::warning("Unsupported RTVI message type: {}", type);
      co_await send_error_response(id, "Unsupported type " + type);
    }
  } catch (...) {
    error = std::current_exception();
  }
  if (error) {
    if (is_cancellation(error)) std::rethrow_exception(error);
    co_await send_error_response(id, "Exception processing message: " + exception_message(error));
  }
}

Awaitable<void> RTVIProcessor::handle_client_ready(const std::string& id, const json::object& data) {
  auto version = str_at(data, "version");
  std::optional<std::string> version_error;
  if (!version.empty()) {
    std::vector<int> parts;
    std::istringstream ss(version);
    for (std::string p; std::getline(ss, p, '.');) {
      try {
        parts.push_back(std::stoi(p));
      } catch (...) {
        parts.clear();
        break;
      }
    }
    if (parts.size() != 3) {
      version_error = "Invalid client version format (" + version + ").";
    } else {
      client_version_ = parts;
      int server_major = rtvi::PROTOCOL_VERSION[0] - '0';
      if (parts[0] != server_major && parts[0] != rtvi::LEGACY_SUPPORTED_MAJOR)
        version_error = "RTVI version " + version + " is not compatible with server protocol " + rtvi::PROTOCOL_VERSION + ".";
    }
  } else {
    version_error = "Client version unknown.";
  }
  if (version_error) {
    *version_error += " Compatibility issues may occur.";
    logger::warning("{}", *version_error);
    co_await send_error_response(id, *version_error);
  }
  co_await push_frame(std::make_shared<InputTransportStartAudioStreamingFrame>());
  client_ready_id_ = id;
  co_await set_client_ready();
}

Awaitable<void> RTVIProcessor::handle_send_text(const std::string& id, const json::object& data) {
  auto content = str_at(data, "content");
  const auto& opts = obj_at(data, "options");
  auto opt_bool = [&](const char* key, bool def) {
    auto* v = opts.if_contains(key);
    return v && v->is_bool() ? v->as_bool() : def;
  };
  bool run_immediately = opt_bool("run_immediately", true);
  bool audio_response = opt_bool("audio_response", true);

  if (run_immediately) {
    co_await interrupt_bot();
    if (is_set_up() && processor_setup().pipeline_worker) co_await pipeline_worker().flush_pipeline();
  }
  auto current = llm_skip_tts_.value_or(false);
  bool should_skip = !audio_response;
  bool toggle = current != should_skip;
  if (toggle) {
    auto f = std::make_shared<LLMConfigureOutputFrame>();
    f->skip_tts = should_skip;
    co_await push_frame(f);
  }
  co_await push_frame(std::make_shared<LLMMessagesAppendFrame>(
      json::array{json::object{{"role", "user"}, {"content", content}}}, run_immediately));
  auto sent = std::make_shared<RTVISendTextFrame>();
  sent->msg_id = id;
  sent->text = content;
  co_await push_frame(sent);
  if (toggle) {
    auto f = std::make_shared<LLMConfigureOutputFrame>();
    f->skip_tts = current;
    co_await push_frame(f);
  }
}

Awaitable<void> RTVIProcessor::handle_send_file(const std::string& id, const json::object& data) {
  auto content = str_at(data, "content");
  const auto* file = data.if_contains("file");
  if (!file || !file->is_object()) throw std::runtime_error("send-file needs a file");
  const auto& f = file->as_object();
  auto format = str_at(f, "format");
  auto* source_value = f.if_contains("source");
  if (format.empty() || !source_value || !source_value->is_object())
    throw std::runtime_error("send-file needs a file format and source");
  const auto& source = source_value->as_object();
  auto source_type = str_at(source, "type");
  if (source_type != "bytes" && source_type != "url") {
    logger::warning("Unsupported file source type: {}", source_type);
    co_await send_error_response(id, "Unsupported file source type: " + source_type);
    co_return;
  }
  const auto& opts = obj_at(data, "options");
  auto opt_bool = [&](const char* key, bool def) {
    auto* v = opts.if_contains(key);
    return v && v->is_bool() ? v->as_bool() : def;
  };
  bool run_immediately = opt_bool("run_immediately", true);
  bool audio_response = opt_bool("audio_response", true);

  FramePtr frame;
  std::string name = str_at(f, "name");
  if (source_type == "bytes") {
    // `bytes` is raw base64, but a client may send a whole data URL.
    auto bytes = str_at(source, "bytes");
    auto data_url = starts_with(bytes, "data:") ? bytes : "data:" + format + ";base64," + bytes;
    if (starts_with(format, "image/")) {
      auto comma = data_url.find("base64,");
      if (comma == std::string::npos) throw std::runtime_error("send-file image is not base64");
      auto size_of = [&](const char* key) {
        auto* v = source.if_contains(key);
        return v && v->is_int64() ? static_cast<int>(v->as_int64()) : 0;
      };
      auto image = std::make_shared<UserImageRawFrame>();
      image->text = content;
      image->image = base64_decode(std::string_view(data_url).substr(comma + 7));
      image->size = {size_of("width"), size_of("height")};
      image->format = format;
      image->append_to_context = true;
      image->run_llm = run_immediately;
      frame = image;
    } else {
      auto file_frame = std::make_shared<UserFileRawFrame>();
      file_frame->file = std::move(data_url);
      file_frame->type = "bytes";
      file_frame->filename = name.empty() ? std::nullopt : std::optional<std::string>(name);
      file_frame->format = format;
      file_frame->text = content;
      if (auto* o = opts.if_contains("custom_options"); o && o->is_object()) file_frame->custom_options = o->as_object();
      file_frame->append_to_context = true;
      file_frame->run_llm = run_immediately;
      frame = file_frame;
    }
  } else {
    auto file_frame = std::make_shared<UserFileRawFrame>();
    file_frame->file = str_at(source, "url");
    file_frame->type = "url";
    file_frame->filename = name.empty() ? std::nullopt : std::optional<std::string>(name);
    file_frame->format = format;
    file_frame->text = content;
    if (auto* o = opts.if_contains("custom_options"); o && o->is_object()) file_frame->custom_options = o->as_object();
    file_frame->append_to_context = true;
    file_frame->run_llm = run_immediately;
    frame = file_frame;
  }

  if (run_immediately) co_await interrupt_bot();
  auto current = llm_skip_tts_.value_or(false);
  bool should_skip = !audio_response;
  bool toggle = current != should_skip;
  if (toggle) {
    auto o = std::make_shared<LLMConfigureOutputFrame>();
    o->skip_tts = should_skip;
    co_await push_frame(o);
  }
  co_await push_frame(frame);
  if (toggle) {
    auto o = std::make_shared<LLMConfigureOutputFrame>();
    o->skip_tts = current;
    co_await push_frame(o);
  }
}

//
// RTVIObserver
//

RTVIObserver::RTVIObserver(RTVIProcessor& rtvi, RTVIObserverParams params)
    : BaseObserver(default_object_name("RTVIObserver")), rtvi_(rtvi), params_(params) {}

void RTVIObserver::bot_output_messages(const AggregatedTextFrame& frame, std::vector<json::object>& out) {
  if (trim(frame.text).empty()) return;
  bool is_tts = dynamic_cast<const TTSTextFrame*>(&frame) != nullptr;
  auto segment_id = frame.id;
  if (auto* t = dynamic_cast<const TTSTextFrame*>(&frame); t && t->segment_id) segment_id = *t->segment_id;
  bool word_level = frame.text_type == TextType::WORD || frame.text_type == TextType::TOKEN;
  if (params_.bot_output_enabled && !word_level) {
    json::object data{{"text", frame.text},
                      {"spoken", is_tts},
                      {"will_be_spoken", frame.will_be_spoken},
                      {"output_type", frame.text_type},
                      {"aggregated_by", frame.text_type},
                      {"text_type", frame.text_type},
                      {"segment_id", segment_id}};
    if (frame.will_be_spoken) {
      data["spoken_status"] = is_tts ? "completed" : "new";
      data["spoken_progress"] = is_tts ? json::object{{"accumulated_text", frame.text}, {"remaining_text", ""}}
                                       : json::object{{"accumulated_text", ""}, {"remaining_text", frame.text}};
    } else {
      data["spoken_status"] = "new";
    }
    out.push_back(rtvi::message("bot-output", data));
  }
  if (is_tts && params_.bot_tts_enabled && frame.text_type != TextType::EXPRESSION_SOUND &&
      frame.text_type != TextType::EXPRESSION_PAUSE)
    out.push_back(rtvi::message("bot-tts-text", json::object{{"text", frame.text}}));
}

json::object RTVIObserver::metrics_message(const MetricsFrame& frame) {
  json::object metrics;
  auto add = [&](const char* key, json::value v) {
    if (!metrics.contains(key)) metrics[key] = json::array();
    metrics[key].as_array().push_back(std::move(v));
  };
  for (auto& d : frame.data) {
    if (auto* u = dynamic_cast<LLMUsageMetricsData*>(d.get())) {
      add("tokens", u->to_json().at("value"));
    } else if (dynamic_cast<TTSUsageMetricsData*>(d.get())) {
      add("characters", d->to_json());
    } else {
      add(d->type_name(), d->to_json());
    }
  }
  return rtvi::message("metrics", metrics);
}

void RTVIObserver::messages_for(const FramePushed& data, std::vector<json::object>& out) {
  const auto& frame = data.frame;
  // Broadcast frames are reported once, from their downstream copy.
  if (frame->broadcast_sibling_id && data.direction != FrameDirection::Downstream) return;
  if (is<AudioRawFrame>(frame) || is<InputAudioRawFrame>(frame) || is<OutputAudioRawFrame>(frame)) return;
  // Messages we push ourselves would otherwise echo.
  if (is_any<OutputTransportMessageUrgentFrame, OutputTransportMessageFrame>(frame)) return;

  // Messages for a transcript, with the diarization speaker and the perception when it has them.
  auto transcript_messages = [&](const TextFrame& f, const std::string& user_id, const std::string& timestamp, bool final,
                                 const std::optional<TranscriptionSpeaker>& speaker,
                                 const std::optional<std::vector<PerceptionSignal>>& perception) {
    json::object input{{"text", f.text}, {"input_type", "transcription"}, {"timestamp", timestamp}, {"final", final},
                       {"user_id", user_id}};
    json::object transcription{{"text", f.text}, {"user_id", user_id}, {"timestamp", timestamp}, {"final", final}};
    if (speaker) {
      json::object s{{"label", speaker->label}, {"number", speaker->number}};
      input["speaker"] = s;
      transcription["speaker"] = s;
    }
    if (perception && !perception->empty()) {
      json::array signals;
      for (auto& signal : *perception) {
        json::array labels;
        for (auto& [label, confidence] : signal.labels) labels.push_back(json::object{{"label", label}, {"confidence", confidence}});
        json::object o{{"name", signal.name}, {"labels", std::move(labels)}};
        if (signal.value) o["value"] = *signal.value;
        signals.push_back(std::move(o));
      }
      input["perception"] = std::move(signals);
    }
    if (params_.user_input_enabled) out.push_back(rtvi::message("user-input", std::move(input)));
    if (params_.user_transcription_enabled) out.push_back(rtvi::message("user-transcription", std::move(transcription)));
  };
  if (auto* t = frame_cast<TranscriptionFrame>(frame); t && data.first_push) {
    transcript_messages(*t, t->user_id, t->timestamp, true, t->speaker, t->perception);
    return;
  }
  if (auto* it = frame_cast<InterimTranscriptionFrame>(frame); it && data.first_push) {
    transcript_messages(*it, it->user_id, it->timestamp, false, it->speaker, it->perception);
    return;
  }

  // A server message pushed anywhere in the pipeline goes to the client, like Python's RTVIObserver;
  // the RTVIProcessor passes it on untouched.
  if (auto* sm = frame_cast<RTVIServerMessageFrame>(frame); sm && data.first_push) {
    out.push_back(rtvi::message("server-message", sm->data));
    return;
  }

  // Aggregated text is reported as it leaves the output transport (timed
  // with the audio); everything else on its first push.
  if (auto agg = frame_ptr_cast<AggregatedTextFrame>(frame)) {
    if (!dynamic_cast<BaseOutputTransport*>(data.source)) return;
    if (bot_is_speaking_ || (agg->skip_tts.value_or(false) && queued_text_.empty())) {
      bot_output_messages(*agg, out);
    } else {
      queued_text_.push_back(agg);
    }
    return;
  }
  if (!data.first_push) return;

  if (is<UserStartedSpeakingFrame>(frame) && params_.user_speaking_enabled) {
    out.push_back(rtvi::message("user-started-speaking"));
  } else if (is<UserStoppedSpeakingFrame>(frame) && params_.user_speaking_enabled) {
    out.push_back(rtvi::message("user-stopped-speaking"));
  } else if (is<VADUserStartedSpeakingFrame>(frame) && params_.vad_user_speaking_enabled) {
    out.push_back(rtvi::message("vad-user-started-speaking"));
  } else if (is<VADUserStoppedSpeakingFrame>(frame) && params_.vad_user_speaking_enabled) {
    out.push_back(rtvi::message("vad-user-stopped-speaking"));
  } else if (is<BotStartedSpeakingFrame>(frame)) {
    if (params_.bot_speaking_enabled) out.push_back(rtvi::message("bot-started-speaking"));
    while (!queued_text_.empty()) {
      bot_output_messages(*queued_text_.front(), out);
      queued_text_.pop_front();
    }
    bot_is_speaking_ = true;
  } else if (is<BotStoppedSpeakingFrame>(frame)) {
    if (params_.bot_speaking_enabled) out.push_back(rtvi::message("bot-stopped-speaking"));
    bot_is_speaking_ = false;
  } else if (is<InterruptionFrame>(frame)) {
    queued_text_.clear();
    out.push_back(rtvi::message("bot-interrupted"));
  } else if (auto* s = frame_cast<RTVISendTextFrame>(frame); s && params_.user_input_enabled) {
    out.push_back(rtvi::message("user-input", json::object{{"text", s->text},
                                                           {"input_type", "chat"},
                                                           {"timestamp", time_now_iso8601()},
                                                           {"final", true},
                                                           {"msg_id", s->msg_id}}));
  } else if (auto* ctx = frame_cast<LLMContextFrame>(frame); ctx && params_.user_llm_enabled && ctx->context) {
    auto& messages = ctx->context->messages();
    if (!messages.empty() && messages.back().is_object()) {
      auto& last = messages.back().as_object();
      if (str_at(last, "role") == "user")
        out.push_back(rtvi::message("user-llm-text", json::object{{"text", standard_message_text(last)}}));
    }
  } else if (is<LLMFullResponseStartFrame>(frame) && params_.bot_llm_enabled) {
    out.push_back(rtvi::message("bot-llm-started"));
  } else if (is<LLMFullResponseEndFrame>(frame) && params_.bot_llm_enabled) {
    out.push_back(rtvi::message("bot-llm-stopped"));
  } else if (auto* llm = frame_cast<LLMTextFrame>(frame); llm && params_.bot_llm_enabled) {
    out.push_back(rtvi::message("bot-llm-text", json::object{{"text", llm->text}}));
    bot_transcription_ += llm->text;
    if (match_endofsentence(bot_transcription_) && !bot_transcription_.empty()) {
      out.push_back(rtvi::message("bot-transcription", json::object{{"text", bot_transcription_}}));
      bot_transcription_.clear();
    }
  } else if (is<TTSStartedFrame>(frame) && params_.bot_tts_enabled) {
    out.push_back(rtvi::message("bot-tts-started"));
  } else if (is<TTSStoppedFrame>(frame) && params_.bot_tts_enabled) {
    out.push_back(rtvi::message("bot-tts-stopped"));
  } else if (auto* m = frame_cast<MetricsFrame>(frame); m && params_.metrics_enabled) {
    out.push_back(metrics_message(*m));
  } else if (params_.function_call_events_enabled) {
    if (auto* fs = frame_cast<FunctionCallsStartedFrame>(frame)) {
      for (auto& c : fs->function_calls)
        out.push_back(rtvi::message("llm-function-call-started", json::object{{"function_name", c.function_name}}));
    } else if (auto* ip = frame_cast<FunctionCallInProgressFrame>(frame)) {
      out.push_back(rtvi::message("llm-function-call-in-progress", json::object{{"tool_call_id", ip->tool_call_id},
                                                                                {"function_name", ip->function_name},
                                                                                {"arguments", ip->arguments}}));
    } else if (auto* r = frame_cast<FunctionCallResultFrame>(frame)) {
      if (r->properties && !r->properties->is_final) return;  // the call is still running
      out.push_back(rtvi::message("llm-function-call-stopped", json::object{{"tool_call_id", r->tool_call_id},
                                                                            {"cancelled", false},
                                                                            {"function_name", r->function_name},
                                                                            {"result", r->result}}));
    } else if (auto* fc = frame_cast<FunctionCallCancelFrame>(frame)) {
      out.push_back(rtvi::message("llm-function-call-stopped", json::object{{"tool_call_id", fc->tool_call_id},
                                                                            {"cancelled", true},
                                                                            {"function_name", fc->function_name}}));
    }
  }
}

Awaitable<void> RTVIObserver::on_push_frame(const FramePushed& data) {
  std::vector<json::object> out;
  messages_for(data, out);
  for (auto& m : out) co_await rtvi_.push_transport_message(std::move(m));
}

}  // namespace pipecat
