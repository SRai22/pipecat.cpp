// Typed messages exchanged between workers over a WorkerBus.
//
// Data messages are delivered in order; system messages jump ahead of them.
// Local messages never leave this process.
#pragma once

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <boost/json.hpp>

#include "pipecat/frames/frames.hpp"
#include "pipecat/observers/base_observer.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

class BaseWorker;

// Out-of-line type_name() (defined by PIPECAT_BUS_MESSAGE_DEFINE) anchors the vtable and type_info in one
// module, as PIPECAT_FRAME does for frames.
#define PIPECAT_BUS_MESSAGE(Cls) \
 public:                         \
  const char* type_name() const override;

#define PIPECAT_BUS_MESSAGE_DEFINE(Cls) \
  const char* Cls::type_name() const { return #Cls; }

struct BusMessage {
  explicit BusMessage(std::string source, std::optional<std::string> target = std::nullopt)
      : id(obj_id()), source(std::move(source)), target(std::move(target)) {}
  virtual ~BusMessage();
  virtual const char* type_name() const { return "BusMessage"; }
  virtual bool is_system() const { return false; }
  virtual bool is_local() const { return false; }

  uint64_t id;
  std::string source;
  std::optional<std::string> target;  ///< nullopt broadcasts to every subscriber.
};
using BusMessagePtr = std::shared_ptr<BusMessage>;

template <typename T>
T* message_cast(const BusMessagePtr& m) {
  return dynamic_cast<T*>(m.get());
}

struct BusDataMessage : BusMessage {
  PIPECAT_BUS_MESSAGE(BusDataMessage)
  using BusMessage::BusMessage;
};

struct BusSystemMessage : BusMessage {
  PIPECAT_BUS_MESSAGE(BusSystemMessage)
  using BusMessage::BusMessage;
  bool is_system() const override { return true; }
};

/// A frame crossing from one worker's pipeline to another's.
struct BusFrameMessage : BusDataMessage {
  PIPECAT_BUS_MESSAGE(BusFrameMessage)
  BusFrameMessage(std::string source, FramePtr frame, FrameDirection direction,
                  std::optional<std::string> bridge = std::nullopt)
      : BusDataMessage(std::move(source)), frame(std::move(frame)), direction(direction), bridge(std::move(bridge)) {}
  FramePtr frame;
  FrameDirection direction;
  std::optional<std::string> bridge;
};

struct BusTTSSpeakMessage : BusDataMessage {
  PIPECAT_BUS_MESSAGE(BusTTSSpeakMessage)
  BusTTSSpeakMessage(std::string source, std::string text, bool append_to_context = true)
      : BusDataMessage(std::move(source)), text(std::move(text)), append_to_context(append_to_context) {}
  std::string text;
  bool append_to_context;
};

struct BusFlushProgressMessage : BusDataMessage {
  PIPECAT_BUS_MESSAGE(BusFlushProgressMessage)
  BusFlushProgressMessage(std::string source, std::string target, uint64_t flush_id)
      : BusDataMessage(std::move(source), std::move(target)), flush_id(flush_id) {}
  uint64_t flush_id;
};

struct BusActivateWorkerMessage : BusDataMessage {
  PIPECAT_BUS_MESSAGE(BusActivateWorkerMessage)
  BusActivateWorkerMessage(std::string source, std::string target, std::optional<boost::json::object> args = {})
      : BusDataMessage(std::move(source), std::move(target)), args(std::move(args)) {}
  std::optional<boost::json::object> args;
};

struct BusDeactivateWorkerMessage : BusDataMessage {
  PIPECAT_BUS_MESSAGE(BusDeactivateWorkerMessage)
  BusDeactivateWorkerMessage(std::string source, std::string target)
      : BusDataMessage(std::move(source), std::move(target)) {}
};

/// Asks the runner to end the session gracefully.
struct BusEndMessage : BusDataMessage {
  PIPECAT_BUS_MESSAGE(BusEndMessage)
  BusEndMessage(std::string source, std::optional<std::string> reason = std::nullopt)
      : BusDataMessage(std::move(source)), reason(std::move(reason)) {}
  std::optional<std::string> reason;
};

/// Tells one worker to end gracefully.
struct BusEndWorkerMessage : BusDataMessage {
  PIPECAT_BUS_MESSAGE(BusEndWorkerMessage)
  BusEndWorkerMessage(std::string source, std::string target, std::optional<std::string> reason = std::nullopt)
      : BusDataMessage(std::move(source), std::move(target)), reason(std::move(reason)) {}
  std::optional<std::string> reason;
};

/// Asks the runner to cancel the session.
struct BusCancelMessage : BusSystemMessage {
  PIPECAT_BUS_MESSAGE(BusCancelMessage)
  BusCancelMessage(std::string source, std::optional<std::string> reason = std::nullopt)
      : BusSystemMessage(std::move(source)), reason(std::move(reason)) {}
  std::optional<std::string> reason;
};

/// Tells one worker to cancel.
struct BusCancelWorkerMessage : BusSystemMessage {
  PIPECAT_BUS_MESSAGE(BusCancelWorkerMessage)
  BusCancelWorkerMessage(std::string source, std::string target, std::optional<std::string> reason = std::nullopt)
      : BusSystemMessage(std::move(source), std::move(target)), reason(std::move(reason)) {}
  std::optional<std::string> reason;
};

/// Asks the local runner to run a child worker.
struct BusAddWorkerMessage : BusSystemMessage {
  PIPECAT_BUS_MESSAGE(BusAddWorkerMessage)
  BusAddWorkerMessage(std::string source, std::shared_ptr<BaseWorker> worker)
      : BusSystemMessage(std::move(source)), worker(std::move(worker)) {}
  bool is_local() const override { return true; }
  std::shared_ptr<BaseWorker> worker;
};

struct WorkerRegistryEntry {
  std::string name;
  std::optional<std::string> parent;
  bool active = false;
  bool bridged = false;
  std::optional<double> started_at;
};

struct BusWorkerRegistryMessage : BusSystemMessage {
  PIPECAT_BUS_MESSAGE(BusWorkerRegistryMessage)
  BusWorkerRegistryMessage(std::string source, std::string runner, std::vector<WorkerRegistryEntry> workers)
      : BusSystemMessage(std::move(source)), runner(std::move(runner)), workers(std::move(workers)) {}
  std::string runner;
  std::vector<WorkerRegistryEntry> workers;
};

struct BusWorkerReadyMessage : BusDataMessage {
  PIPECAT_BUS_MESSAGE(BusWorkerReadyMessage)
  BusWorkerReadyMessage(std::string source, std::string runner) : BusDataMessage(std::move(source)), runner(std::move(runner)) {}
  std::string runner;
  std::optional<std::string> parent;
  bool active = false;
  bool bridged = false;
  std::optional<double> started_at;
};

struct BusWorkerErrorMessage : BusSystemMessage {
  PIPECAT_BUS_MESSAGE(BusWorkerErrorMessage)
  BusWorkerErrorMessage(std::string source, std::string error)
      : BusSystemMessage(std::move(source)), error(std::move(error)) {}
  std::string error;
};

struct BusWorkerLocalErrorMessage : BusSystemMessage {
  PIPECAT_BUS_MESSAGE(BusWorkerLocalErrorMessage)
  BusWorkerLocalErrorMessage(std::string source, std::string error)
      : BusSystemMessage(std::move(source)), error(std::move(error)) {}
  bool is_local() const override { return true; }
  std::string error;
};

//
// Jobs
//

enum class JobStatus { Completed, Cancelled, Failed, Error };
const char* to_string(JobStatus status);

struct BusJobRequestMessage : BusDataMessage {
  PIPECAT_BUS_MESSAGE(BusJobRequestMessage)
  BusJobRequestMessage(std::string source, std::string target, std::string job_id)
      : BusDataMessage(std::move(source), std::move(target)), job_id(std::move(job_id)) {}
  std::string job_id;
  std::optional<std::string> job_name;
  std::optional<boost::json::object> payload;
};

struct BusJobResponseMessage : BusDataMessage {
  PIPECAT_BUS_MESSAGE(BusJobResponseMessage)
  BusJobResponseMessage(std::string source, std::string target, std::string job_id, JobStatus status)
      : BusDataMessage(std::move(source), std::move(target)), job_id(std::move(job_id)), status(status) {}
  std::string job_id;
  JobStatus status;
  std::optional<boost::json::object> response;
};

struct BusJobResponseUrgentMessage : BusSystemMessage {
  PIPECAT_BUS_MESSAGE(BusJobResponseUrgentMessage)
  BusJobResponseUrgentMessage(std::string source, std::string target, std::string job_id, JobStatus status)
      : BusSystemMessage(std::move(source), std::move(target)), job_id(std::move(job_id)), status(status) {}
  std::string job_id;
  JobStatus status;
  std::optional<boost::json::object> response;
};

struct BusJobUpdateMessage : BusDataMessage {
  PIPECAT_BUS_MESSAGE(BusJobUpdateMessage)
  BusJobUpdateMessage(std::string source, std::string target, std::string job_id)
      : BusDataMessage(std::move(source), std::move(target)), job_id(std::move(job_id)) {}
  std::string job_id;
  std::optional<boost::json::object> update;
};

struct BusJobUpdateUrgentMessage : BusSystemMessage {
  PIPECAT_BUS_MESSAGE(BusJobUpdateUrgentMessage)
  BusJobUpdateUrgentMessage(std::string source, std::string target, std::string job_id)
      : BusSystemMessage(std::move(source), std::move(target)), job_id(std::move(job_id)) {}
  std::string job_id;
  std::optional<boost::json::object> update;
};

struct BusJobUpdateRequestMessage : BusDataMessage {
  PIPECAT_BUS_MESSAGE(BusJobUpdateRequestMessage)
  BusJobUpdateRequestMessage(std::string source, std::string target, std::string job_id)
      : BusDataMessage(std::move(source), std::move(target)), job_id(std::move(job_id)) {}
  std::string job_id;
};

struct BusJobCancelMessage : BusSystemMessage {
  PIPECAT_BUS_MESSAGE(BusJobCancelMessage)
  BusJobCancelMessage(std::string source, std::string target, std::string job_id,
                      std::optional<std::string> reason = std::nullopt)
      : BusSystemMessage(std::move(source), std::move(target)), job_id(std::move(job_id)), reason(std::move(reason)) {}
  std::string job_id;
  std::optional<std::string> reason;
};

struct BusJobStreamStartMessage : BusDataMessage {
  PIPECAT_BUS_MESSAGE(BusJobStreamStartMessage)
  BusJobStreamStartMessage(std::string source, std::string target, std::string job_id)
      : BusDataMessage(std::move(source), std::move(target)), job_id(std::move(job_id)) {}
  std::string job_id;
  std::optional<boost::json::object> data;
};

struct BusJobStreamDataMessage : BusDataMessage {
  PIPECAT_BUS_MESSAGE(BusJobStreamDataMessage)
  BusJobStreamDataMessage(std::string source, std::string target, std::string job_id)
      : BusDataMessage(std::move(source), std::move(target)), job_id(std::move(job_id)) {}
  std::string job_id;
  std::optional<boost::json::object> data;
};

struct BusJobStreamEndMessage : BusDataMessage {
  PIPECAT_BUS_MESSAGE(BusJobStreamEndMessage)
  BusJobStreamEndMessage(std::string source, std::string target, std::string job_id)
      : BusDataMessage(std::move(source), std::move(target)), job_id(std::move(job_id)) {}
  std::string job_id;
  std::optional<boost::json::object> data;
};

}  // namespace pipecat
