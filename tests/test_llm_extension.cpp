// LLM extensions: layer order, filtering, own pushes, instructions, attaching by settings frame.
#include <boost/test/unit_test.hpp>

#include "pipecat/services/llm_service.hpp"
#include "pipecat/testing/utils.hpp"

using namespace pipecat;
namespace json = boost::json;

namespace {

using Log = std::shared_ptr<std::vector<std::string>>;

/// Pushes "Hi " and "there." and records the system instruction it was given.
class TextLLM : public LLMService {
 public:
  TextLLM(std::optional<std::string> instruction = std::nullopt)
      : LLMService(json::object{{"model", "mock"}}, {.system_instruction = std::move(instruction)},
                   std::make_unique<OpenAILLMAdapter>(), "TextLLM") {}
  std::optional<std::string> seen_instruction;

 protected:
  Awaitable<void> process_context(LLMContextPtr context) override {
    seen_instruction = invocation_params(*context).system_instruction;
    co_await push_frame(std::make_shared<LLMFullResponseStartFrame>());
    co_await push_llm_text("Hi ");
    co_await push_llm_text("there.");
    co_await push_frame(std::make_shared<LLMFullResponseEndFrame>());
  }
};

/// Logs what it sees; `mode` changes what it does with text.
template <int N>
class Probe : public LLMExtension {
 public:
  Probe(Log log, int order, std::string instruction = {}) : log_(std::move(log)), instruction_(std::move(instruction)) {
    order_ = order;
  }
  std::string mode;

  std::optional<std::string> system_instruction() const override {
    if (instruction_.empty()) return std::nullopt;
    return instruction_;
  }
  Awaitable<void> process_frame(FramePtr frame, FrameDirection) override {
    if (is<LLMContextFrame>(frame)) {
      log_->push_back(std::format("in{}", N));
      if (mode == "push") co_await push_frame(std::make_shared<LLMTextFrame>("own"));
    }
  }
  Awaitable<std::vector<FramePtr>> filter_push_frame(FramePtr frame, FrameDirection) override {
    if (auto* t = frame_cast<LLMTextFrame>(frame)) {
      log_->push_back(std::format("out{}:{}", N, t->text));
      if (mode == "drop") co_return std::vector<FramePtr>{};
      if (mode == "double") co_return std::vector<FramePtr>{frame, std::make_shared<LLMTextFrame>("+")};
    }
    co_return std::vector<FramePtr>{frame};
  }

 private:
  Log log_;
  std::string instruction_;
};

struct Run {
  RunTestResult result;
  std::shared_ptr<TextLLM> llm;
};

Run run_llm(std::shared_ptr<TextLLM> llm, std::vector<FramePtr> frames = {}) {
  auto context = std::make_shared<LLMContext>(json::array{json::object{{"role", "user"}, {"content", "Hi"}}});
  frames.insert(frames.begin(), std::make_shared<LLMContextFrame>(context));
  frames.push_back(std::make_shared<SleepFrame>(0.1));
  return {run_sync(run_test(llm, {.frames_to_send = std::move(frames)})), llm};
}

std::vector<std::string> texts(const RunTestResult& r) {
  std::vector<std::string> out;
  for (auto& f : r.down)
    if (auto* t = frame_cast<LLMTextFrame>(f)) out.push_back(t->text);
  return out;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(llm_extension)

BOOST_AUTO_TEST_CASE(incoming_frames_go_outside_in_and_outgoing_inside_out) {
  auto log = std::make_shared<std::vector<std::string>>();
  auto llm = std::make_shared<TextLLM>();
  // Attached out of order: the order() decides, not the attach sequence.
  BOOST_TEST(llm->add_extension(std::make_shared<Probe<3>>(log, 3)));
  BOOST_TEST(llm->add_extension(std::make_shared<Probe<1>>(log, 1)));
  BOOST_TEST(llm->add_extension(std::make_shared<Probe<2>>(log, 2)));
  run_llm(llm);
  std::vector<std::string> expected{"in3", "in2", "in1", "out1:Hi ", "out2:Hi ", "out3:Hi ",
                                    "out1:there.", "out2:there.", "out3:there."};
  BOOST_TEST(*log == expected, boost::test_tools::per_element());
}

BOOST_AUTO_TEST_CASE(a_filter_can_drop_or_add_frames_and_farther_layers_see_the_result) {
  auto log = std::make_shared<std::vector<std::string>>();
  auto llm = std::make_shared<TextLLM>();
  auto inner = std::make_shared<Probe<1>>(log, 1);
  inner->mode = "double";
  llm->add_extension(inner);
  llm->add_extension(std::make_shared<Probe<2>>(log, 2));
  auto r = run_llm(llm);
  BOOST_TEST((texts(r.result) == std::vector<std::string>{"Hi ", "+", "there.", "+"}), boost::test_tools::per_element());
  BOOST_TEST(std::ranges::count(*log, "out2:+") == 2);

  auto dropper_log = std::make_shared<std::vector<std::string>>();
  auto llm2 = std::make_shared<TextLLM>();
  auto dropper = std::make_shared<Probe<1>>(dropper_log, 1);
  dropper->mode = "drop";
  llm2->add_extension(dropper);
  llm2->add_extension(std::make_shared<Probe<2>>(dropper_log, 2));
  auto r2 = run_llm(llm2);
  BOOST_TEST(texts(r2.result).empty());
  BOOST_TEST(std::ranges::count(*dropper_log, "out2:Hi ") == 0);
}

BOOST_AUTO_TEST_CASE(an_own_push_skips_closer_layers_and_passes_farther_ones) {
  auto log = std::make_shared<std::vector<std::string>>();
  auto llm = std::make_shared<TextLLM>();
  auto inner = std::make_shared<Probe<1>>(log, 1);
  auto outer = std::make_shared<Probe<2>>(log, 2);
  outer->mode = "push";  // pushes from layer 2: only layers beyond it filter the frame
  inner->mode = "";
  llm->add_extension(inner);
  llm->add_extension(outer);
  llm->add_extension(std::make_shared<Probe<3>>(log, 3));
  auto r = run_llm(llm);
  BOOST_TEST(std::ranges::count(*log, "out1:own") == 0);
  BOOST_TEST(std::ranges::count(*log, "out2:own") == 0);
  BOOST_TEST(std::ranges::count(*log, "out3:own") == 1);
  BOOST_TEST(texts(r.result).front() == "own");
}

BOOST_AUTO_TEST_CASE(instructions_compose_after_the_prompt_lowest_order_first) {
  auto log = std::make_shared<std::vector<std::string>>();
  auto llm = std::make_shared<TextLLM>("Be brief.");
  llm->add_extension(std::make_shared<Probe<2>>(log, 2, "second"));
  llm->add_extension(std::make_shared<Probe<1>>(log, 1, "first"));
  auto r = run_llm(llm);
  BOOST_TEST(r.llm->seen_instruction.value_or("") == "Be brief.\n\nfirst\n\nsecond");
}

BOOST_AUTO_TEST_CASE(a_service_holds_one_extension_per_class_and_an_extension_belongs_to_one_service) {
  auto log = std::make_shared<std::vector<std::string>>();
  auto a = std::make_shared<TextLLM>();
  auto b = std::make_shared<TextLLM>();
  auto probe = std::make_shared<Probe<1>>(log, 1);
  BOOST_TEST(a->add_extension(probe));
  BOOST_TEST(!a->add_extension(std::make_shared<Probe<1>>(log, 1)));
  BOOST_TEST(!b->add_extension(probe));
  BOOST_TEST(a->get_extension<Probe<1>>() == probe.get());
  BOOST_TEST(a->get_extension<Probe<2>>() == nullptr);
}

BOOST_AUTO_TEST_CASE(a_settings_frame_attaches_extensions_built_per_service) {
  auto log = std::make_shared<std::vector<std::string>>();
  auto llm = std::make_shared<TextLLM>();
  auto update = std::make_shared<LLMUpdateSettingsFrame>();
  update->extensions.push_back([log] { return std::make_shared<Probe<1>>(log, 1, "added"); });
  auto r = run_llm(llm, {update, std::make_shared<SleepFrame>(0.05)});
  // The settings frame arrives after the first context; send another to see the effect.
  BOOST_TEST(llm->get_extension<Probe<1>>() != nullptr);
  auto r2 = run_llm(llm);
  BOOST_TEST(r2.llm->seen_instruction.value_or("") == "added");
}

BOOST_AUTO_TEST_SUITE_END()
