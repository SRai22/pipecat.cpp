// Core frame definitions.
//
// Frames are the data units that flow through a pipeline. Every frame derives
// from one of SystemFrame (processed immediately, not cancelled by
// interruptions), DataFrame or ControlFrame (processed in order, dropped by
// interruptions unless `interruptible` is false). Python's mixins
// (AudioRawFrame, ImageRawFrame, TextFrame used by input frames, ...) become
// secondary bases, so `frame_cast<AudioRawFrame>(f)` works for both input and
// output audio. The three categories derive virtually from Frame for that.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <boost/json.hpp>

#include "pipecat/audio/vad/vad_params.hpp"
#include "pipecat/metrics/metrics.hpp"
#include "pipecat/utils/asyncio.hpp"
#include "pipecat/expressive/expression.hpp"
#include "pipecat/expressive/perception.hpp"
#include "pipecat/utils/context/llm_context_summarization.hpp"
#include "pipecat/utils/errors.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace json = boost::json;

class FrameProcessor;
class LLMContext;
class ToolsSchema;
struct Frame;
using FramePtr = std::shared_ptr<Frame>;

/// Process-wide unique, increasing identifier (obj_id in Python).
uint64_t obj_id();

/// A frame's reference to a processor. It does not keep the processor alive, and `lock()` is null once
/// the processor is gone. Comparisons use the processor's id, which is never reused. Implicit from a
/// pointer, so `frame->processor = this` works.
class ProcessorRef {
 public:
  ProcessorRef() = default;
  ProcessorRef(std::nullptr_t) {}
  ProcessorRef(FrameProcessor* processor);

  std::shared_ptr<FrameProcessor> lock() const { return processor_.lock(); }
  /// The processor's name, kept for logging after it is gone.
  const std::string& name() const { return name_; }
  explicit operator bool() const { return id_.has_value(); }
  bool operator==(const ProcessorRef& other) const { return id_ == other.id_; }
  bool operator==(const FrameProcessor* processor) const;

 private:
  std::weak_ptr<FrameProcessor> processor_;
  std::optional<uint64_t> id_;
  std::string name_;
};

/// Text type names (TextType in Python). Services may use their own strings.
namespace TextType {
inline constexpr const char* BACKCHANNEL = "backchannel";
inline constexpr const char* EXPRESSION_SOUND = "expression_sound";
inline constexpr const char* EXPRESSION_PAUSE = "expression_pause";
inline constexpr const char* SENTENCE = "sentence";
inline constexpr const char* TOKEN = "token";
inline constexpr const char* WORD = "word";
}  // namespace TextType

/// DTMF keypad entries.
enum class KeypadEntry : char {
  ONE = '1', TWO = '2', THREE = '3', FOUR = '4', FIVE = '5', SIX = '6',
  SEVEN = '7', EIGHT = '8', NINE = '9', ZERO = '0', POUND = '#', STAR = '*',
};

// Declares the type name used in frame names and a copy-based clone(). They are defined out of line by
// PIPECAT_FRAME_DEFINE(Cls) in one .cpp, which makes type_name() the key function: the vtable and type_info
// then live in that one module, so frame_cast works across shared-library boundaries.
#define PIPECAT_FRAME(Cls)                  \
 public:                                    \
  const char* type_name() const override; \
  FramePtr clone() const override;

#define PIPECAT_FRAME_DEFINE(Cls)                         \
  const char* Cls::type_name() const { return #Cls; }     \
  FramePtr Cls::clone() const { return std::make_shared<Cls>(*this); }

// For a frame used only inside one module (e.g. in an anonymous namespace): no PIPECAT_FRAME_DEFINE needed.
#define PIPECAT_FRAME_INLINE(Cls)                                                \
 public:                                                                         \
  const char* type_name() const override { return #Cls; }                        \
  FramePtr clone() const override { return std::make_shared<Cls>(*this); }

struct Frame {
  Frame();
  Frame(const Frame& other) = default;
  virtual ~Frame();

  /// Class name, e.g. "TextFrame".
  virtual const char* type_name() const { return "Frame"; }
  /// Shallow copy keeping every field, id included.
  virtual FramePtr clone() const { return std::make_shared<Frame>(*this); }
  /// "<ClassName>#<n>", n counting the instances of that class.
  const std::string& name() const;
  virtual std::string to_string() const { return name(); }

  uint64_t id;
  std::optional<int64_t> pts;  ///< Presentation timestamp in nanoseconds.
  std::optional<uint64_t> broadcast_sibling_id;
  json::object metadata;
  std::optional<std::string> transport_source;
  std::optional<std::string> transport_destination;
  bool interruptible = true;

  /// Gives the frame a fresh id and name, as a newly created frame has.
  void renew_identity();

 private:
  mutable std::string name_;
};

struct SystemFrame : virtual Frame {
  PIPECAT_FRAME(SystemFrame)
};
struct DataFrame : virtual Frame {
  PIPECAT_FRAME(DataFrame)
};
struct ControlFrame : virtual Frame {
  PIPECAT_FRAME(ControlFrame)
};

/// Casts a frame to a frame type or mixin, nullptr if it isn't one.
template <typename T>
T* frame_cast(const FramePtr& f) {
  return dynamic_cast<T*>(f.get());
}
template <typename T>
std::shared_ptr<T> frame_ptr_cast(const FramePtr& f) {
  return std::dynamic_pointer_cast<T>(f);
}
template <typename T>
bool is(const FramePtr& f) {
  return dynamic_cast<const T*>(f.get()) != nullptr;
}
template <typename... T>
bool is_any(const FramePtr& f) {
  return (is<T>(f) || ...);
}

/// A runtime frame type test, for filters configured with a list of types.
using FrameTypeTest = std::function<bool(const FramePtr&)>;
template <typename T>
FrameTypeTest frame_type() {
  return [](const FramePtr& f) { return is<T>(f); };
}
bool matches_any(const FramePtr& f, const std::vector<FrameTypeTest>& types);

//
// Mixins
//

struct AudioRawFrame {
  AudioRawFrame() = default;
  AudioRawFrame(std::string audio, int sample_rate, int num_channels);
  virtual ~AudioRawFrame();
  std::string audio;  ///< Raw 16-bit PCM bytes.
  int sample_rate = 0;
  int num_channels = 1;
  int num_frames = 0;  ///< Calculated from the audio size.
};

struct ImageRawFrame {
  ImageRawFrame() = default;
  ImageRawFrame(std::string image, std::pair<int, int> size, std::optional<std::string> format)
      : image(std::move(image)), size(size), format(std::move(format)) {}
  virtual ~ImageRawFrame();
  std::string image;
  std::pair<int, int> size;
  std::optional<std::string> format;
};

struct FileRawFrame {
  virtual ~FileRawFrame();
  std::string file;
  std::string type;  ///< "url", or "bytes" for a base64 data URL.
  std::optional<std::string> filename;
  std::string format;
};

struct DTMFFrame {
  virtual ~DTMFFrame();
};

//
// Data frames
//

struct OutputAudioRawFrame : DataFrame, AudioRawFrame {
  PIPECAT_FRAME(OutputAudioRawFrame)
  OutputAudioRawFrame() = default;
  OutputAudioRawFrame(std::string audio, int sample_rate, int num_channels)
      : AudioRawFrame(std::move(audio), sample_rate, num_channels) {}
};

struct OutputImageRawFrame : DataFrame, ImageRawFrame {
  PIPECAT_FRAME(OutputImageRawFrame)
  using ImageRawFrame::ImageRawFrame;
  OutputImageRawFrame() = default;
  bool sync_with_audio = false;
};

struct TTSAudioRawFrame : OutputAudioRawFrame {
  PIPECAT_FRAME(TTSAudioRawFrame)
  TTSAudioRawFrame() = default;
  TTSAudioRawFrame(std::string audio, int sample_rate, int num_channels,
                   std::optional<std::string> context_id = std::nullopt)
      : OutputAudioRawFrame(std::move(audio), sample_rate, num_channels), context_id(std::move(context_id)) {}
  std::optional<std::string> context_id;
};

struct SpeechOutputAudioRawFrame : OutputAudioRawFrame {
  PIPECAT_FRAME(SpeechOutputAudioRawFrame)
  using OutputAudioRawFrame::OutputAudioRawFrame;
};

struct URLImageRawFrame : OutputImageRawFrame {
  PIPECAT_FRAME(URLImageRawFrame)
  using OutputImageRawFrame::OutputImageRawFrame;
  std::optional<std::string> url;
};

struct SpriteFrame : DataFrame {
  PIPECAT_FRAME(SpriteFrame)
  std::vector<std::shared_ptr<OutputImageRawFrame>> images;
};

struct TextFrame : DataFrame {
  PIPECAT_FRAME(TextFrame)
  TextFrame() = default;
  explicit TextFrame(std::string text) : text(std::move(text)) {}
  std::string to_string() const override;
  std::string text;
  std::optional<bool> skip_tts;
  bool includes_inter_frame_spaces = false;
  bool append_to_context = true;
};

struct LLMTextFrame : TextFrame {
  PIPECAT_FRAME(LLMTextFrame)
  LLMTextFrame() { includes_inter_frame_spaces = true; }
  explicit LLMTextFrame(std::string text) : TextFrame(std::move(text)) { includes_inter_frame_spaces = true; }
};

struct LLMMarkerFrame : DataFrame {
  PIPECAT_FRAME(LLMMarkerFrame)
  explicit LLMMarkerFrame(std::string marker = {}) : marker(std::move(marker)) {}
  std::string marker;
  bool append_to_context_immediately = true;
};

struct LLMMarkerResponseFrame : DataFrame {
  PIPECAT_FRAME(LLMMarkerResponseFrame)
  std::string raw;
  std::optional<std::string> marker;
  std::optional<std::string> kind;
  std::vector<std::string> markers;
};

struct AggregatedTextFrame : TextFrame {
  PIPECAT_FRAME(AggregatedTextFrame)
  AggregatedTextFrame() = default;
  AggregatedTextFrame(std::string text, std::string text_type)
      : TextFrame(std::move(text)), text_type(std::move(text_type)) {}
  std::string text_type = TextType::SENTENCE;
  std::optional<std::string> context_id;
  std::optional<std::string> raw_text;
  bool will_be_spoken = false;
};

struct VisionTextFrame : LLMTextFrame {
  PIPECAT_FRAME(VisionTextFrame)
  using LLMTextFrame::LLMTextFrame;
};

struct TTSTextFrame : AggregatedTextFrame {
  PIPECAT_FRAME(TTSTextFrame)
  using AggregatedTextFrame::AggregatedTextFrame;
  std::optional<int> segment_id;
  std::optional<std::vector<std::string>> delivery;
};

struct AggregatedTextProgressFrame : DataFrame {
  PIPECAT_FRAME(AggregatedTextProgressFrame)
  int segment_id = 0;
  std::optional<std::string> context_id;
  std::string text;
  std::string text_type;
  std::string accumulated_text;
  std::string remaining_text;
  std::optional<std::vector<std::string>> delivery;
};

/// A speaker an STT service's diarization told apart in a transcription stream. Labels are opaque and
/// provider-specific; numbers count speakers in the order they first appeared in the STT service's session.
/// Neither is a participant identity.
struct TranscriptionSpeaker {
  std::string label;
  int number = 0;
  bool operator==(const TranscriptionSpeaker&) const = default;
};

struct TranscriptionFrame : TextFrame {
  PIPECAT_FRAME(TranscriptionFrame)
  TranscriptionFrame() = default;
  TranscriptionFrame(std::string text, std::string user_id, std::string timestamp,
                     std::optional<std::string> language = std::nullopt)
      : TextFrame(std::move(text)),
        user_id(std::move(user_id)),
        timestamp(std::move(timestamp)),
        language(std::move(language)) {}
  std::string user_id;
  std::string timestamp;
  std::optional<std::string> language;
  json::value result;
  bool finalized = false;
  /// The speaker the STT service's diarization assigned to these words, if it diarizes.
  std::optional<TranscriptionSpeaker> speaker;
  /// How the user said these words, as a perception producer read it (expressive conversation).
  std::optional<std::vector<PerceptionSignal>> perception;
};

/// Confirms that the transcription of an utterance is complete, when the confirmation arrives with no
/// text to carry it. It means what `finalized` means on a `TranscriptionFrame`, for the transcripts pushed
/// before it.
struct TranscriptionFinalizedFrame : DataFrame {
  PIPECAT_FRAME(TranscriptionFinalizedFrame)
  std::string user_id;
  std::string timestamp;
};

struct InterimTranscriptionFrame : TextFrame {
  PIPECAT_FRAME(InterimTranscriptionFrame)
  InterimTranscriptionFrame() = default;
  InterimTranscriptionFrame(std::string text, std::string user_id, std::string timestamp,
                            std::optional<std::string> language = std::nullopt)
      : TextFrame(std::move(text)),
        user_id(std::move(user_id)),
        timestamp(std::move(timestamp)),
        language(std::move(language)) {}
  std::string user_id;
  std::string timestamp;
  std::optional<std::string> language;
  json::value result;
  std::optional<TranscriptionSpeaker> speaker;
  std::optional<std::vector<PerceptionSignal>> perception;
};

struct EagerTranscriptionFrame : TextFrame {
  PIPECAT_FRAME(EagerTranscriptionFrame)
  std::string user_id;
  std::string timestamp;
  std::optional<std::string> language;
  json::value result;
  std::optional<TranscriptionSpeaker> speaker;
  std::optional<std::vector<PerceptionSignal>> perception;
};

struct TranslationFrame : TextFrame {
  PIPECAT_FRAME(TranslationFrame)
  std::string user_id;
  std::string timestamp;
  std::optional<std::string> language;
};

struct UserBackchannelFrame : DataFrame {
  PIPECAT_FRAME(UserBackchannelFrame)
  std::string text;
  std::string user_id;
  std::string timestamp;
};

struct LLMContextAssistantTimestampFrame : DataFrame {
  PIPECAT_FRAME(LLMContextAssistantTimestampFrame)
  std::string timestamp;
};

struct LLMContextAssistantTurnFrame : DataFrame {
  PIPECAT_FRAME(LLMContextAssistantTurnFrame)
  std::string text;
  std::string timestamp;
};

struct LLMContextUserTurnFrame : DataFrame {
  PIPECAT_FRAME(LLMContextUserTurnFrame)
  std::string text;
  std::string timestamp;
  /// The turn's reading of how the user spoke, merged, when expressive conversation is on.
  std::optional<std::vector<PerceptionSignal>> perception;
  bool speculation = false;
};

/// Asks an LLM service to run inference on a context. Derives Frame directly,
/// as in Python: it is processed in order but is neither data nor control.
struct LLMContextFrame : Frame {
  PIPECAT_FRAME(LLMContextFrame)
  explicit LLMContextFrame(std::shared_ptr<LLMContext> context = nullptr) : context(std::move(context)) {}
  std::shared_ptr<LLMContext> context;
  bool speculation = false;
};

struct LLMThoughtTextFrame : DataFrame {
  PIPECAT_FRAME(LLMThoughtTextFrame)
  explicit LLMThoughtTextFrame(std::string text = {}) : text(std::move(text)) {}
  std::string text;
  bool includes_inter_frame_spaces = true;
};

struct LLMRunFrame : DataFrame {
  PIPECAT_FRAME(LLMRunFrame)
};

struct LLMMessagesAppendFrame : DataFrame {
  PIPECAT_FRAME(LLMMessagesAppendFrame)
  explicit LLMMessagesAppendFrame(json::array messages = {}, std::optional<bool> run_llm = std::nullopt)
      : messages(std::move(messages)), run_llm(run_llm) {}
  json::array messages;
  std::optional<bool> run_llm;
};

struct LLMMessagesUpdateFrame : DataFrame {
  PIPECAT_FRAME(LLMMessagesUpdateFrame)
  explicit LLMMessagesUpdateFrame(json::array messages = {}, std::optional<bool> run_llm = std::nullopt)
      : messages(std::move(messages)), run_llm(run_llm) {}
  json::array messages;
  std::optional<bool> run_llm;
};

struct LLMMessagesTransformFrame : DataFrame {
  PIPECAT_FRAME(LLMMessagesTransformFrame)
  std::function<json::array(const json::array&)> transform;
  std::optional<bool> run_llm;
};

struct LLMSetToolsFrame : DataFrame {
  PIPECAT_FRAME(LLMSetToolsFrame)
  std::shared_ptr<ToolsSchema> tools;  ///< nullptr clears the tools (NOT_GIVEN).
};

struct LLMSetToolChoiceFrame : DataFrame {
  PIPECAT_FRAME(LLMSetToolChoiceFrame)
  json::value tool_choice;  ///< "none", "auto", "required" or an object.
};

struct LLMEnablePromptCachingFrame : DataFrame {
  PIPECAT_FRAME(LLMEnablePromptCachingFrame)
  bool enable = false;
};

struct LLMConfigureOutputFrame : DataFrame {
  PIPECAT_FRAME(LLMConfigureOutputFrame)
  bool skip_tts = false;
};

struct FunctionCallResultProperties {
  std::optional<bool> run_llm;
  std::function<Awaitable<void>()> on_context_updated;
  bool is_final = true;
};

/// Reports a function call's result; see `FunctionCallParams::result_callback`.
using FunctionCallResultCallback =
    std::function<Awaitable<void>(json::value result, std::optional<FunctionCallResultProperties> properties)>;

struct FunctionCallResultFrame : DataFrame {
  PIPECAT_FRAME(FunctionCallResultFrame)
  FunctionCallResultFrame() { interruptible = false; }
  std::string function_name;
  std::string tool_call_id;
  json::value arguments;
  json::value result;
  std::optional<bool> run_llm;
  std::optional<FunctionCallResultProperties> properties;
  std::optional<std::string> error;
};

struct TTSSpeakFrame : DataFrame {
  PIPECAT_FRAME(TTSSpeakFrame)
  explicit TTSSpeakFrame(std::string text = {}, bool append_to_context = true)
      : text(std::move(text)), append_to_context(append_to_context) {}
  std::string text;
  bool append_to_context = true;
  std::string text_type = TextType::SENTENCE;
};

struct BotBackchannelFrame : TTSSpeakFrame {
  PIPECAT_FRAME(BotBackchannelFrame)
  explicit BotBackchannelFrame(std::string text = {}) : TTSSpeakFrame(std::move(text), false) {
    text_type = TextType::BACKCHANNEL;
    interruptible = false;
  }
};

struct OutputTransportMessageFrame : DataFrame {
  PIPECAT_FRAME(OutputTransportMessageFrame)
  explicit OutputTransportMessageFrame(json::value message = {}) : message(std::move(message)) {}
  json::value message;
};

struct OutputDTMFFrame : DTMFFrame, DataFrame {
  PIPECAT_FRAME(OutputDTMFFrame)
  std::optional<KeypadEntry> button;
  std::optional<std::vector<KeypadEntry>> buttons;
};

//
// System frames
//

struct StartFrame : SystemFrame {
  PIPECAT_FRAME(StartFrame)
  int audio_in_sample_rate = 16000;
  int audio_out_sample_rate = 24000;
  bool enable_metrics = false;
  bool enable_tracing = false;
  bool enable_usage_metrics = false;
  bool report_only_initial_ttfb = false;
};

struct CancelFrame : SystemFrame {
  PIPECAT_FRAME(CancelFrame)
  explicit CancelFrame(std::optional<std::string> reason = std::nullopt) : reason(std::move(reason)) {}
  std::optional<std::string> reason;
};

struct ErrorFrame : SystemFrame {
  PIPECAT_FRAME(ErrorFrame)
  /// Credentials the message quotes are masked (`redact_secrets`).
  explicit ErrorFrame(std::string error = {});
  std::string to_string() const override;
  std::string error;
  /// Deprecated since 1.8.0 in Python; still cancels the pipeline.
  bool fatal = false;
  ProcessorRef processor;
  std::exception_ptr exception;
  std::optional<ErrorCategory> category;
};

struct FatalErrorFrame : ErrorFrame {
  PIPECAT_FRAME(FatalErrorFrame)
  explicit FatalErrorFrame(std::string error = {}) : ErrorFrame(std::move(error)) { fatal = true; }
};

struct FrameProcessorPauseUrgentFrame : SystemFrame {
  PIPECAT_FRAME(FrameProcessorPauseUrgentFrame)
  explicit FrameProcessorPauseUrgentFrame(ProcessorRef processor = nullptr) : processor(std::move(processor)) {}
  ProcessorRef processor;
};

struct FrameProcessorResumeUrgentFrame : SystemFrame {
  PIPECAT_FRAME(FrameProcessorResumeUrgentFrame)
  explicit FrameProcessorResumeUrgentFrame(ProcessorRef processor = nullptr) : processor(std::move(processor)) {}
  ProcessorRef processor;
};

struct InterruptionFrame : SystemFrame {
  PIPECAT_FRAME(InterruptionFrame)
};
struct UserStartedSpeakingFrame : SystemFrame {
  PIPECAT_FRAME(UserStartedSpeakingFrame)
};
struct UserStoppedSpeakingFrame : SystemFrame {
  PIPECAT_FRAME(UserStoppedSpeakingFrame)
};
struct UserTurnResponseCancelFrame : SystemFrame {
  PIPECAT_FRAME(UserTurnResponseCancelFrame)
};
struct EagerEndOfTurnCancelFrame : UserTurnResponseCancelFrame {
  PIPECAT_FRAME(EagerEndOfTurnCancelFrame)
};
struct UserMuteStartedFrame : SystemFrame {
  PIPECAT_FRAME(UserMuteStartedFrame)
};
struct UserMuteStoppedFrame : SystemFrame {
  PIPECAT_FRAME(UserMuteStoppedFrame)
};
struct UserSpeakingFrame : SystemFrame {
  PIPECAT_FRAME(UserSpeakingFrame)
};
struct UserTurnInferenceCompletedFrame : SystemFrame {
  PIPECAT_FRAME(UserTurnInferenceCompletedFrame)
};

struct UserTurnCompletionFrame : SystemFrame {
  PIPECAT_FRAME(UserTurnCompletionFrame)
  std::optional<std::string> kind;
  std::optional<std::string> marker;
  std::optional<uint64_t> context_frame_id;
};

/// Seconds since the epoch, as Python's time.time().
double unix_time();

struct VADUserStartedSpeakingFrame : SystemFrame {
  PIPECAT_FRAME(VADUserStartedSpeakingFrame)
  explicit VADUserStartedSpeakingFrame(double start_secs = 0.0) : start_secs(start_secs) {}
  double start_secs;
  double timestamp = unix_time();
};

struct VADUserStoppedSpeakingFrame : SystemFrame {
  PIPECAT_FRAME(VADUserStoppedSpeakingFrame)
  explicit VADUserStoppedSpeakingFrame(double stop_secs = 0.0) : stop_secs(stop_secs) {}
  double stop_secs;
  double timestamp = unix_time();
};

struct ProposedUserStartedSpeakingFrame : SystemFrame {
  PIPECAT_FRAME(ProposedUserStartedSpeakingFrame)
};
struct BotStartedSpeakingFrame : SystemFrame {
  PIPECAT_FRAME(BotStartedSpeakingFrame)
};
struct BotStoppedSpeakingFrame : SystemFrame {
  PIPECAT_FRAME(BotStoppedSpeakingFrame)
};
struct BotSpeakingFrame : SystemFrame {
  PIPECAT_FRAME(BotSpeakingFrame)
};

struct MetricsFrame : SystemFrame {
  PIPECAT_FRAME(MetricsFrame)
  explicit MetricsFrame(std::vector<MetricsDataPtr> data = {}) : data(std::move(data)) {}
  std::vector<MetricsDataPtr> data;
};

struct FunctionCallFromLLM {
  std::string function_name;
  std::string tool_call_id;
  json::object arguments;
  std::shared_ptr<LLMContext> context;
};

struct FunctionCallsStartedFrame : SystemFrame {
  PIPECAT_FRAME(FunctionCallsStartedFrame)
  std::vector<FunctionCallFromLLM> function_calls;
};

struct ExternalFunctionCall {
  std::string function_name;
  std::string tool_call_id;
};

struct ExternalFunctionCallsStartedFrame : SystemFrame {
  PIPECAT_FRAME(ExternalFunctionCallsStartedFrame)
  std::vector<ExternalFunctionCall> function_calls;
};

struct ExternalFunctionCallInProgressFrame : SystemFrame {
  PIPECAT_FRAME(ExternalFunctionCallInProgressFrame)
  std::string function_name;
  std::string tool_call_id;
  json::value arguments;
};

struct ExternalFunctionCallResultFrame : SystemFrame {
  PIPECAT_FRAME(ExternalFunctionCallResultFrame)
  std::string function_name;
  std::string tool_call_id;
  json::value arguments;
  json::value result;
  bool is_final = true;
};

struct ExternalFunctionCallCancelFrame : SystemFrame {
  PIPECAT_FRAME(ExternalFunctionCallCancelFrame)
  std::string function_name;
  std::string tool_call_id;
};

struct FunctionCallCancelFrame : SystemFrame {
  PIPECAT_FRAME(FunctionCallCancelFrame)
  std::string function_name;
  std::string tool_call_id;
  bool run_llm = false;
};

struct STTMuteFrame : SystemFrame {
  PIPECAT_FRAME(STTMuteFrame)
  explicit STTMuteFrame(bool mute = false) : mute(mute) {}
  bool mute;
};

struct InputTransportMessageFrame : SystemFrame {
  PIPECAT_FRAME(InputTransportMessageFrame)
  explicit InputTransportMessageFrame(json::value message = {}) : message(std::move(message)) {}
  json::value message;
};

struct OutputTransportMessageUrgentFrame : SystemFrame {
  PIPECAT_FRAME(OutputTransportMessageUrgentFrame)
  explicit OutputTransportMessageUrgentFrame(json::value message = {}) : message(std::move(message)) {}
  json::value message;
};

struct UserImageRequestFrame : SystemFrame {
  PIPECAT_FRAME(UserImageRequestFrame)
  std::string user_id;
  std::optional<std::string> text;
  std::optional<bool> append_to_context;
  std::optional<std::string> video_source;
  std::optional<std::string> function_name;
  std::optional<std::string> tool_call_id;
  /// The result callback of the function call that made the request. The assistant aggregator calls it
  /// (with a null result) when the image arrives, so the call finishes together with the image.
  FunctionCallResultCallback result_callback;
};

struct InputAudioRawFrame : SystemFrame, AudioRawFrame {
  PIPECAT_FRAME(InputAudioRawFrame)
  InputAudioRawFrame() = default;
  InputAudioRawFrame(std::string audio, int sample_rate, int num_channels)
      : AudioRawFrame(std::move(audio), sample_rate, num_channels) {}
};

struct InputImageRawFrame : SystemFrame, ImageRawFrame {
  PIPECAT_FRAME(InputImageRawFrame)
  using ImageRawFrame::ImageRawFrame;
  InputImageRawFrame() = default;
};

struct InputFileRawFrame : SystemFrame, FileRawFrame {
  PIPECAT_FRAME(InputFileRawFrame)
};

/// Text typed by the user. A system frame that is also a TextFrame.
struct InputTextRawFrame : SystemFrame, TextFrame {
  PIPECAT_FRAME(InputTextRawFrame)
  explicit InputTextRawFrame(std::string text = {}) : TextFrame(std::move(text)) {}
  std::string to_string() const override { return TextFrame::to_string(); }
};

struct UserAudioRawFrame : InputAudioRawFrame {
  PIPECAT_FRAME(UserAudioRawFrame)
  using InputAudioRawFrame::InputAudioRawFrame;
  std::string user_id;
};

struct UserImageRawFrame : InputImageRawFrame {
  PIPECAT_FRAME(UserImageRawFrame)
  using InputImageRawFrame::InputImageRawFrame;
  std::string user_id;
  std::optional<std::string> text;
  std::optional<bool> append_to_context;
  std::shared_ptr<UserImageRequestFrame> request;
  std::optional<bool> run_llm;
};

struct UserFileRawFrame : InputFileRawFrame {
  PIPECAT_FRAME(UserFileRawFrame)
  std::string user_id;
  std::string text;
  std::optional<bool> append_to_context;
  /// Options for one LLM provider, such as OpenAI's `detail`.
  std::optional<boost::json::object> custom_options;
  std::optional<bool> run_llm;
};

struct AssistantImageRawFrame : OutputImageRawFrame {
  PIPECAT_FRAME(AssistantImageRawFrame)
  using OutputImageRawFrame::OutputImageRawFrame;
  std::optional<std::string> original_data;
  std::optional<std::string> original_mime_type;
};

struct InputDTMFFrame : DTMFFrame, SystemFrame {
  PIPECAT_FRAME(InputDTMFFrame)
  explicit InputDTMFFrame(KeypadEntry button = KeypadEntry::ZERO) : button(button) {}
  KeypadEntry button;
};

struct OutputDTMFUrgentFrame : DTMFFrame, SystemFrame {
  PIPECAT_FRAME(OutputDTMFUrgentFrame)
  std::optional<KeypadEntry> button;
  std::optional<std::vector<KeypadEntry>> buttons;
};

struct SpeechControlParamsFrame : SystemFrame {
  PIPECAT_FRAME(SpeechControlParamsFrame)
  std::optional<VADParams> vad_params;
};

struct ServiceMetadataFrame : SystemFrame {
  PIPECAT_FRAME(ServiceMetadataFrame)
  std::string service_name;
};
struct STTMetadataFrame : ServiceMetadataFrame {
  PIPECAT_FRAME(STTMetadataFrame)
  /// Seconds from the end of speech to the final transcript, 99th percentile.
  double ttfs_p99_latency = 0.0;
};
struct LLMServiceMetadataFrame : ServiceMetadataFrame {
  PIPECAT_FRAME(LLMServiceMetadataFrame)
  bool is_realtime_service = false;
};
struct TTSMetadataFrame : ServiceMetadataFrame {
  PIPECAT_FRAME(TTSMetadataFrame)
  /// The expression tags the service performs (expressive conversation), or unset.
  std::optional<ExpressionCapabilities> expression;
};

/// Broadcast at start by a processor that perceives how the user spoke (an STT service or a processor of its
/// own), declaring the signals it reports. Expressive conversation (alpha).
struct PerceptionMetadataFrame : ServiceMetadataFrame {
  PIPECAT_FRAME(PerceptionMetadataFrame)
  PerceptionCapabilities perception;
};
/// Broadcast by a processor that tags the LLM's replies itself: the LLM is then taught no tags. Expressive
/// conversation (alpha).
struct ExpressionMetadataFrame : ServiceMetadataFrame {
  PIPECAT_FRAME(ExpressionMetadataFrame)
};

struct WorkerSystemFrame : SystemFrame {
  PIPECAT_FRAME(WorkerSystemFrame)
};

struct CancelWorkerFrame : WorkerSystemFrame {
  PIPECAT_FRAME(CancelWorkerFrame)
  explicit CancelWorkerFrame(std::optional<std::string> reason = std::nullopt) : reason(std::move(reason)) {}
  std::optional<std::string> reason;
};

struct InterruptionWorkerFrame : WorkerSystemFrame {
  PIPECAT_FRAME(InterruptionWorkerFrame)
};

struct BotConnectedFrame : SystemFrame {
  PIPECAT_FRAME(BotConnectedFrame)
};
struct ClientConnectedFrame : SystemFrame {
  PIPECAT_FRAME(ClientConnectedFrame)
};

struct FrameProcessorResumeFrame : SystemFrame {
  PIPECAT_FRAME(FrameProcessorResumeFrame)
  explicit FrameProcessorResumeFrame(ProcessorRef processor = nullptr) : processor(std::move(processor)) {}
  ProcessorRef processor;
};

struct UserIdleTimeoutUpdateFrame : SystemFrame {
  PIPECAT_FRAME(UserIdleTimeoutUpdateFrame)
  explicit UserIdleTimeoutUpdateFrame(double timeout = 0) : timeout(timeout) {}
  double timeout;
};

struct UserWaitingTimeoutUpdateFrame : SystemFrame {
  PIPECAT_FRAME(UserWaitingTimeoutUpdateFrame)
  explicit UserWaitingTimeoutUpdateFrame(double timeout = 0) : timeout(timeout) {}
  double timeout;
};

/// Work the bot runs without blocking the conversation (e.g. an async function call). Broadcast by whoever
/// starts it, with a `BackgroundWorkFinishedFrame` carrying the same `work_id` once it is over.
struct BackgroundWorkStartedFrame : SystemFrame {
  PIPECAT_FRAME(BackgroundWorkStartedFrame)
  std::string work_id;
};

struct BackgroundWorkFinishedFrame : SystemFrame {
  PIPECAT_FRAME(BackgroundWorkFinishedFrame)
  std::string work_id;
};

/// The user has been idle, with no background work in progress, for the idle timeout.
struct UserTurnIdleFrame : SystemFrame {
  PIPECAT_FRAME(UserTurnIdleFrame)
  double quiet_secs = 0;
};

/// The user has waited quietly on background work for the waiting timeout.
struct UserWaitingFrame : SystemFrame {
  PIPECAT_FRAME(UserWaitingFrame)
  double quiet_secs = 0;
};

//
// Control frames
//

/// Asks for an on-demand context summarization.
struct LLMSummarizeContextFrame : ControlFrame {
  PIPECAT_FRAME(LLMSummarizeContextFrame)
  /// Per-request override of the summary settings.
  std::optional<LLMContextSummaryConfig> config;
};

/// Asks an LLM service to summarize older messages of a context.
struct LLMContextSummaryRequestFrame : ControlFrame {
  PIPECAT_FRAME(LLMContextSummaryRequestFrame)
  /// Matches the request with its response.
  std::string request_id;
  std::shared_ptr<LLMContext> context;
  int min_messages_to_keep = 4;
  int target_context_tokens = 6000;
  std::string summarization_prompt;
  std::optional<double> summarization_timeout;
};

/// The summary an LLM service produced, or the error that prevented one.
struct LLMContextSummaryResultFrame : ControlFrame {
  PIPECAT_FRAME(LLMContextSummaryResultFrame)
  LLMContextSummaryResultFrame() { interruptible = false; }
  std::string request_id;
  std::string summary;
  /// Index of the last message the summary covers; later messages are preserved.
  int last_summarized_index = -1;
  std::optional<std::string> error;
};

struct LLMThoughtStartFrame : ControlFrame {
  PIPECAT_FRAME(LLMThoughtStartFrame)
  bool append_to_context = false;
  std::optional<std::string> llm;
};

struct LLMThoughtEndFrame : ControlFrame {
  PIPECAT_FRAME(LLMThoughtEndFrame)
  json::value signature;
};

struct ProposedUserStoppedSpeakingFrame : ControlFrame {
  PIPECAT_FRAME(ProposedUserStoppedSpeakingFrame)
};

struct ServiceSwitcherRequestMetadataFrame : ControlFrame {
  PIPECAT_FRAME(ServiceSwitcherRequestMetadataFrame)
  ProcessorRef service;
};

struct WorkerFrame : ControlFrame {
  PIPECAT_FRAME(WorkerFrame)
};

struct EndWorkerFrame : WorkerFrame {
  PIPECAT_FRAME(EndWorkerFrame)
  explicit EndWorkerFrame(std::optional<std::string> reason = std::nullopt) : reason(std::move(reason)) {
    interruptible = false;
  }
  std::optional<std::string> reason;
};

struct StopWorkerFrame : WorkerFrame {
  PIPECAT_FRAME(StopWorkerFrame)
  StopWorkerFrame() { interruptible = false; }
};

struct EndFrame : ControlFrame {
  PIPECAT_FRAME(EndFrame)
  explicit EndFrame(std::optional<std::string> reason = std::nullopt) : reason(std::move(reason)) {
    interruptible = false;
  }
  std::optional<std::string> reason;
};

struct StopFrame : ControlFrame {
  PIPECAT_FRAME(StopFrame)
  StopFrame() { interruptible = false; }
};

struct PipelineFlushFrame : ControlFrame {
  PIPECAT_FRAME(PipelineFlushFrame)
  PipelineFlushFrame() { interruptible = false; }
  std::shared_ptr<Event> event;
  bool returning = false;
  std::optional<std::string> origin;
  uint64_t flush_id = obj_id();
};

struct OutputTransportReadyFrame : ControlFrame {
  PIPECAT_FRAME(OutputTransportReadyFrame)
};
struct InputTransportStartAudioStreamingFrame : ControlFrame {
  PIPECAT_FRAME(InputTransportStartAudioStreamingFrame)
};

struct HeartbeatFrame : ControlFrame {
  PIPECAT_FRAME(HeartbeatFrame)
  explicit HeartbeatFrame(int64_t timestamp = 0) : timestamp(timestamp) {}
  int64_t timestamp;
};

struct FrameProcessorPauseFrame : ControlFrame {
  PIPECAT_FRAME(FrameProcessorPauseFrame)
  explicit FrameProcessorPauseFrame(ProcessorRef processor = nullptr) : processor(std::move(processor)) {}
  ProcessorRef processor;
};

struct LLMFullResponseStartFrame : ControlFrame {
  PIPECAT_FRAME(LLMFullResponseStartFrame)
  std::optional<bool> skip_tts;
};

struct LLMFullResponseEndFrame : ControlFrame {
  PIPECAT_FRAME(LLMFullResponseEndFrame)
  std::optional<bool> skip_tts;
};

struct LLMAssistantPushAggregationFrame : ControlFrame {
  PIPECAT_FRAME(LLMAssistantPushAggregationFrame)
};

struct FunctionCallInProgressFrame : ControlFrame {
  PIPECAT_FRAME(FunctionCallInProgressFrame)
  FunctionCallInProgressFrame() { interruptible = false; }
  std::string function_name;
  std::string tool_call_id;
  json::value arguments;
  bool cancel_on_interruption = false;
  std::optional<std::string> group_id;
};

struct VisionFullResponseStartFrame : LLMFullResponseStartFrame {
  PIPECAT_FRAME(VisionFullResponseStartFrame)
};
struct VisionFullResponseEndFrame : LLMFullResponseEndFrame {
  PIPECAT_FRAME(VisionFullResponseEndFrame)
};

struct TTSStartedFrame : ControlFrame {
  PIPECAT_FRAME(TTSStartedFrame)
  explicit TTSStartedFrame(std::optional<std::string> context_id = std::nullopt) : context_id(std::move(context_id)) {}
  std::optional<std::string> context_id;
  bool append_to_context = true;
};

struct TTSStoppedFrame : ControlFrame {
  PIPECAT_FRAME(TTSStoppedFrame)
  explicit TTSStoppedFrame(std::optional<std::string> context_id = std::nullopt) : context_id(std::move(context_id)) {}
  std::optional<std::string> context_id;
};

/// Updates a service's settings. `settings` holds the changed keys.
struct ServiceUpdateSettingsFrame : ControlFrame {
  PIPECAT_FRAME(ServiceUpdateSettingsFrame)
  ServiceUpdateSettingsFrame() { interruptible = false; }
  explicit ServiceUpdateSettingsFrame(json::object settings) : settings(std::move(settings)) { interruptible = false; }
  json::object settings;
  ProcessorRef service;  ///< Only this service applies it, if set.
  bool reach_inactive_services = false;
};
class LLMExtension;
/// Builds an extension; called once per service that applies the frame, since an extension belongs to one.
using LLMExtensionFactory = std::function<std::shared_ptr<LLMExtension>()>;

struct LLMUpdateSettingsFrame : ServiceUpdateSettingsFrame {
  PIPECAT_FRAME(LLMUpdateSettingsFrame)
  using ServiceUpdateSettingsFrame::ServiceUpdateSettingsFrame;
  /// Extensions to attach; one whose class the service already has is not attached again.
  std::vector<LLMExtensionFactory> extensions;
};
struct TTSUpdateSettingsFrame : ServiceUpdateSettingsFrame {
  PIPECAT_FRAME(TTSUpdateSettingsFrame)
  using ServiceUpdateSettingsFrame::ServiceUpdateSettingsFrame;
};
struct STTUpdateSettingsFrame : ServiceUpdateSettingsFrame {
  PIPECAT_FRAME(STTUpdateSettingsFrame)
  using ServiceUpdateSettingsFrame::ServiceUpdateSettingsFrame;
};

struct VADParamsUpdateFrame : ControlFrame {
  PIPECAT_FRAME(VADParamsUpdateFrame)
  explicit VADParamsUpdateFrame(VADParams params = {}) : params(params) {}
  VADParams params;
};

struct FilterControlFrame : ControlFrame {
  PIPECAT_FRAME(FilterControlFrame)
};
struct FilterUpdateSettingsFrame : FilterControlFrame {
  PIPECAT_FRAME(FilterUpdateSettingsFrame)
  json::object settings;
};
struct FilterEnableFrame : FilterControlFrame {
  PIPECAT_FRAME(FilterEnableFrame)
  explicit FilterEnableFrame(bool enable = true) : enable(enable) {}
  bool enable;
};

struct AudioBufferStartRecordingFrame : ControlFrame {
  PIPECAT_FRAME(AudioBufferStartRecordingFrame)
  AudioBufferStartRecordingFrame() { interruptible = false; }
};
struct AudioBufferStopRecordingFrame : ControlFrame {
  PIPECAT_FRAME(AudioBufferStopRecordingFrame)
  AudioBufferStopRecordingFrame() { interruptible = false; }
};

struct MixerControlFrame : ControlFrame {
  PIPECAT_FRAME(MixerControlFrame)
};
struct MixerUpdateSettingsFrame : MixerControlFrame {
  PIPECAT_FRAME(MixerUpdateSettingsFrame)
  json::object settings;
};
struct MixerEnableFrame : MixerControlFrame {
  PIPECAT_FRAME(MixerEnableFrame)
  explicit MixerEnableFrame(bool enable = true) : enable(enable) {}
  bool enable;
};

struct VolumeFrame : ControlFrame {
  PIPECAT_FRAME(VolumeFrame)
  explicit VolumeFrame(double volume = 1.0) : volume(volume) { interruptible = false; }
  double volume;
};
struct VolumeGainFrame : ControlFrame {
  PIPECAT_FRAME(VolumeGainFrame)
  explicit VolumeGainFrame(double gain = 1.0) : gain(gain) { interruptible = false; }
  double gain;
};

struct ServiceSwitcherFrame : ControlFrame {
  PIPECAT_FRAME(ServiceSwitcherFrame)
};
struct ManuallySwitchServiceFrame : ServiceSwitcherFrame {
  PIPECAT_FRAME(ManuallySwitchServiceFrame)
  explicit ManuallySwitchServiceFrame(ProcessorRef service = nullptr) : service(std::move(service)) {}
  ProcessorRef service;
};

}  // namespace pipecat
