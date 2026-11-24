#include "pipecat/frames/frames.hpp"

#include <atomic>
#include <chrono>
#include <format>
#include <mutex>
#include <unordered_map>

#include "pipecat/processors/frame_processor.hpp"
#include "pipecat/utils/security/redaction.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

uint64_t obj_id() {
  static std::atomic<uint64_t> next{0};
  return next++;
}

ProcessorRef::ProcessorRef(FrameProcessor* processor) {
  if (!processor) return;
  processor_ = processor->weak_from_this();  // empty for a processor not owned by a shared_ptr
  id_ = processor->id();
  name_ = processor->name();
}

bool ProcessorRef::operator==(const FrameProcessor* processor) const {
  return processor ? id_ == processor->id() : !id_;
}

namespace {

uint64_t next_type_count(const char* type_name) {
  static std::mutex mutex;
  static std::unordered_map<std::string, uint64_t> counts;
  std::lock_guard lock(mutex);
  return counts[type_name]++;
}

}  // namespace

double unix_time() {
  return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}

Frame::Frame() : id(obj_id()) {}
Frame::~Frame() = default;
AudioRawFrame::~AudioRawFrame() = default;
ImageRawFrame::~ImageRawFrame() = default;
FileRawFrame::~FileRawFrame() = default;
DTMFFrame::~DTMFFrame() = default;

PIPECAT_FRAME_DEFINE(SystemFrame)
PIPECAT_FRAME_DEFINE(DataFrame)
PIPECAT_FRAME_DEFINE(ControlFrame)
PIPECAT_FRAME_DEFINE(OutputAudioRawFrame)
PIPECAT_FRAME_DEFINE(OutputImageRawFrame)
PIPECAT_FRAME_DEFINE(TTSAudioRawFrame)
PIPECAT_FRAME_DEFINE(SpeechOutputAudioRawFrame)
PIPECAT_FRAME_DEFINE(URLImageRawFrame)
PIPECAT_FRAME_DEFINE(SpriteFrame)
PIPECAT_FRAME_DEFINE(TextFrame)
PIPECAT_FRAME_DEFINE(LLMTextFrame)
PIPECAT_FRAME_DEFINE(LLMMarkerFrame)
PIPECAT_FRAME_DEFINE(LLMMarkerResponseFrame)
PIPECAT_FRAME_DEFINE(AggregatedTextFrame)
PIPECAT_FRAME_DEFINE(VisionTextFrame)
PIPECAT_FRAME_DEFINE(TTSTextFrame)
PIPECAT_FRAME_DEFINE(AggregatedTextProgressFrame)
PIPECAT_FRAME_DEFINE(TranscriptionFrame)
PIPECAT_FRAME_DEFINE(TranscriptionFinalizedFrame)
PIPECAT_FRAME_DEFINE(InterimTranscriptionFrame)
PIPECAT_FRAME_DEFINE(EagerTranscriptionFrame)
PIPECAT_FRAME_DEFINE(TranslationFrame)
PIPECAT_FRAME_DEFINE(UserBackchannelFrame)
PIPECAT_FRAME_DEFINE(LLMContextAssistantTimestampFrame)
PIPECAT_FRAME_DEFINE(LLMContextAssistantTurnFrame)
PIPECAT_FRAME_DEFINE(LLMContextUserTurnFrame)
PIPECAT_FRAME_DEFINE(LLMContextFrame)
PIPECAT_FRAME_DEFINE(LLMThoughtTextFrame)
PIPECAT_FRAME_DEFINE(LLMRunFrame)
PIPECAT_FRAME_DEFINE(LLMMessagesAppendFrame)
PIPECAT_FRAME_DEFINE(LLMMessagesUpdateFrame)
PIPECAT_FRAME_DEFINE(LLMMessagesTransformFrame)
PIPECAT_FRAME_DEFINE(LLMSetToolsFrame)
PIPECAT_FRAME_DEFINE(LLMSetToolChoiceFrame)
PIPECAT_FRAME_DEFINE(LLMEnablePromptCachingFrame)
PIPECAT_FRAME_DEFINE(LLMConfigureOutputFrame)
PIPECAT_FRAME_DEFINE(FunctionCallResultFrame)
PIPECAT_FRAME_DEFINE(TTSSpeakFrame)
PIPECAT_FRAME_DEFINE(BotBackchannelFrame)
PIPECAT_FRAME_DEFINE(OutputTransportMessageFrame)
PIPECAT_FRAME_DEFINE(OutputDTMFFrame)
PIPECAT_FRAME_DEFINE(StartFrame)
PIPECAT_FRAME_DEFINE(CancelFrame)
PIPECAT_FRAME_DEFINE(ErrorFrame)
PIPECAT_FRAME_DEFINE(FatalErrorFrame)
PIPECAT_FRAME_DEFINE(FrameProcessorPauseUrgentFrame)
PIPECAT_FRAME_DEFINE(FrameProcessorResumeUrgentFrame)
PIPECAT_FRAME_DEFINE(InterruptionFrame)
PIPECAT_FRAME_DEFINE(UserStartedSpeakingFrame)
PIPECAT_FRAME_DEFINE(UserStoppedSpeakingFrame)
PIPECAT_FRAME_DEFINE(UserTurnResponseCancelFrame)
PIPECAT_FRAME_DEFINE(EagerEndOfTurnCancelFrame)
PIPECAT_FRAME_DEFINE(UserMuteStartedFrame)
PIPECAT_FRAME_DEFINE(UserMuteStoppedFrame)
PIPECAT_FRAME_DEFINE(UserSpeakingFrame)
PIPECAT_FRAME_DEFINE(UserTurnInferenceCompletedFrame)
PIPECAT_FRAME_DEFINE(UserTurnCompletionFrame)
PIPECAT_FRAME_DEFINE(VADUserStartedSpeakingFrame)
PIPECAT_FRAME_DEFINE(VADUserStoppedSpeakingFrame)
PIPECAT_FRAME_DEFINE(ProposedUserStartedSpeakingFrame)
PIPECAT_FRAME_DEFINE(BotStartedSpeakingFrame)
PIPECAT_FRAME_DEFINE(BotStoppedSpeakingFrame)
PIPECAT_FRAME_DEFINE(BotSpeakingFrame)
PIPECAT_FRAME_DEFINE(MetricsFrame)
PIPECAT_FRAME_DEFINE(FunctionCallsStartedFrame)
PIPECAT_FRAME_DEFINE(ExternalFunctionCallsStartedFrame)
PIPECAT_FRAME_DEFINE(ExternalFunctionCallInProgressFrame)
PIPECAT_FRAME_DEFINE(ExternalFunctionCallResultFrame)
PIPECAT_FRAME_DEFINE(ExternalFunctionCallCancelFrame)
PIPECAT_FRAME_DEFINE(FunctionCallCancelFrame)
PIPECAT_FRAME_DEFINE(STTMuteFrame)
PIPECAT_FRAME_DEFINE(InputTransportMessageFrame)
PIPECAT_FRAME_DEFINE(OutputTransportMessageUrgentFrame)
PIPECAT_FRAME_DEFINE(UserImageRequestFrame)
PIPECAT_FRAME_DEFINE(InputAudioRawFrame)
PIPECAT_FRAME_DEFINE(InputImageRawFrame)
PIPECAT_FRAME_DEFINE(InputFileRawFrame)
PIPECAT_FRAME_DEFINE(InputTextRawFrame)
PIPECAT_FRAME_DEFINE(UserAudioRawFrame)
PIPECAT_FRAME_DEFINE(UserImageRawFrame)
PIPECAT_FRAME_DEFINE(UserFileRawFrame)
PIPECAT_FRAME_DEFINE(AssistantImageRawFrame)
PIPECAT_FRAME_DEFINE(InputDTMFFrame)
PIPECAT_FRAME_DEFINE(OutputDTMFUrgentFrame)
PIPECAT_FRAME_DEFINE(SpeechControlParamsFrame)
PIPECAT_FRAME_DEFINE(ServiceMetadataFrame)
PIPECAT_FRAME_DEFINE(STTMetadataFrame)
PIPECAT_FRAME_DEFINE(LLMServiceMetadataFrame)
PIPECAT_FRAME_DEFINE(TTSMetadataFrame)
PIPECAT_FRAME_DEFINE(PerceptionMetadataFrame)
PIPECAT_FRAME_DEFINE(ExpressionMetadataFrame)
PIPECAT_FRAME_DEFINE(WorkerSystemFrame)
PIPECAT_FRAME_DEFINE(CancelWorkerFrame)
PIPECAT_FRAME_DEFINE(InterruptionWorkerFrame)
PIPECAT_FRAME_DEFINE(BotConnectedFrame)
PIPECAT_FRAME_DEFINE(ClientConnectedFrame)
PIPECAT_FRAME_DEFINE(FrameProcessorResumeFrame)
PIPECAT_FRAME_DEFINE(UserIdleTimeoutUpdateFrame)
PIPECAT_FRAME_DEFINE(UserWaitingTimeoutUpdateFrame)
PIPECAT_FRAME_DEFINE(BackgroundWorkStartedFrame)
PIPECAT_FRAME_DEFINE(BackgroundWorkFinishedFrame)
PIPECAT_FRAME_DEFINE(UserTurnIdleFrame)
PIPECAT_FRAME_DEFINE(UserWaitingFrame)
PIPECAT_FRAME_DEFINE(LLMSummarizeContextFrame)
PIPECAT_FRAME_DEFINE(LLMContextSummaryRequestFrame)
PIPECAT_FRAME_DEFINE(LLMContextSummaryResultFrame)
PIPECAT_FRAME_DEFINE(LLMThoughtStartFrame)
PIPECAT_FRAME_DEFINE(LLMThoughtEndFrame)
PIPECAT_FRAME_DEFINE(ProposedUserStoppedSpeakingFrame)
PIPECAT_FRAME_DEFINE(ServiceSwitcherRequestMetadataFrame)
PIPECAT_FRAME_DEFINE(WorkerFrame)
PIPECAT_FRAME_DEFINE(EndWorkerFrame)
PIPECAT_FRAME_DEFINE(StopWorkerFrame)
PIPECAT_FRAME_DEFINE(EndFrame)
PIPECAT_FRAME_DEFINE(StopFrame)
PIPECAT_FRAME_DEFINE(PipelineFlushFrame)
PIPECAT_FRAME_DEFINE(OutputTransportReadyFrame)
PIPECAT_FRAME_DEFINE(InputTransportStartAudioStreamingFrame)
PIPECAT_FRAME_DEFINE(HeartbeatFrame)
PIPECAT_FRAME_DEFINE(FrameProcessorPauseFrame)
PIPECAT_FRAME_DEFINE(LLMFullResponseStartFrame)
PIPECAT_FRAME_DEFINE(LLMFullResponseEndFrame)
PIPECAT_FRAME_DEFINE(LLMAssistantPushAggregationFrame)
PIPECAT_FRAME_DEFINE(FunctionCallInProgressFrame)
PIPECAT_FRAME_DEFINE(VisionFullResponseStartFrame)
PIPECAT_FRAME_DEFINE(VisionFullResponseEndFrame)
PIPECAT_FRAME_DEFINE(TTSStartedFrame)
PIPECAT_FRAME_DEFINE(TTSStoppedFrame)
PIPECAT_FRAME_DEFINE(ServiceUpdateSettingsFrame)
PIPECAT_FRAME_DEFINE(LLMUpdateSettingsFrame)
PIPECAT_FRAME_DEFINE(TTSUpdateSettingsFrame)
PIPECAT_FRAME_DEFINE(STTUpdateSettingsFrame)
PIPECAT_FRAME_DEFINE(VADParamsUpdateFrame)
PIPECAT_FRAME_DEFINE(FilterControlFrame)
PIPECAT_FRAME_DEFINE(FilterUpdateSettingsFrame)
PIPECAT_FRAME_DEFINE(FilterEnableFrame)
PIPECAT_FRAME_DEFINE(AudioBufferStartRecordingFrame)
PIPECAT_FRAME_DEFINE(AudioBufferStopRecordingFrame)
PIPECAT_FRAME_DEFINE(MixerControlFrame)
PIPECAT_FRAME_DEFINE(MixerUpdateSettingsFrame)
PIPECAT_FRAME_DEFINE(MixerEnableFrame)
PIPECAT_FRAME_DEFINE(VolumeFrame)
PIPECAT_FRAME_DEFINE(VolumeGainFrame)
PIPECAT_FRAME_DEFINE(ServiceSwitcherFrame)
PIPECAT_FRAME_DEFINE(ManuallySwitchServiceFrame)

const std::string& Frame::name() const {
  if (name_.empty()) name_ = std::format("{}#{}", type_name(), next_type_count(type_name()));
  return name_;
}

void Frame::renew_identity() {
  id = obj_id();
  name_.clear();
}

bool matches_any(const FramePtr& f, const std::vector<FrameTypeTest>& types) {
  for (const auto& t : types)
    if (t(f)) return true;
  return false;
}

AudioRawFrame::AudioRawFrame(std::string audio_, int sample_rate_, int num_channels_)
    : audio(std::move(audio_)), sample_rate(sample_rate_), num_channels(num_channels_) {
  num_frames = num_channels > 0 ? static_cast<int>(audio.size() / (num_channels * 2)) : 0;
}

std::string TextFrame::to_string() const {
  return std::format("{}(pts: {}, text: [{}])", name(), pts ? std::to_string(*pts) : "None", text);
}

ErrorFrame::ErrorFrame(std::string error) : error(redact_secrets(error)) {}

std::string ErrorFrame::to_string() const {
  return std::format("{}(error: {}, fatal: {})", name(), error, fatal);
}

}  // namespace pipecat
