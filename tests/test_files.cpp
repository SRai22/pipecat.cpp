// Files sent by the client (RTVI `send-file`) and carried in the LLM context.
#include <boost/test/unit_test.hpp>

#include "pipecat/processors/aggregators/llm_response_universal.hpp"
#include "pipecat/processors/frameworks/rtvi.hpp"
#include "pipecat/services/anthropic/llm.hpp"
#include "pipecat/services/google/llm.hpp"
#include "pipecat/testing/utils.hpp"

using namespace pipecat;
namespace json = boost::json;

namespace {

class PassThrough : public FrameProcessor {
 public:
  PassThrough() : FrameProcessor({}, "PassThrough") {}
  Awaitable<void> process_frame(FramePtr frame, FrameDirection direction) override {
    co_await FrameProcessor::process_frame(frame, direction);
    co_await push_frame(frame, direction);
  }
};

RunTestResult send(json::object data) {
  auto message = rtvi::message("send-file", std::move(data), "m1");
  return run_sync(run_test(std::make_shared<PassThrough>(),
                           {.frames_to_send = {std::make_shared<InputTransportMessageFrame>(message),
                                               std::make_shared<SleepFrame>(0.1)},
                            .enable_rtvi = true}));
}

template <class T>
std::shared_ptr<T> find_frame(const std::vector<FramePtr>& frames) {
  for (auto& f : frames)
    if (auto p = frame_ptr_cast<T>(f)) return p;
  return nullptr;
}

json::object message_with(json::value content) {
  return json::object{{"role", "user"}, {"content", std::move(content)}};
}

json::value file_item(const std::string& type, const std::string& mime, const std::string& value) {
  auto key = type == "file_url" ? "url" : "file_data";
  return json::object{{"type", type}, {"file", json::object{{key, value}, {"filename", "a.bin"}, {"mime_type", mime}}}};
}

}  // namespace

BOOST_AUTO_TEST_SUITE(files)

BOOST_AUTO_TEST_CASE(context_messages_keep_the_text_before_the_file) {
  auto bytes = LLMContext::create_file_message("bytes", "application/pdf", "data:application/pdf;base64,QQ==", "a.pdf", "Summarise");
  auto& content = bytes.at("content").as_array();
  BOOST_REQUIRE(content.size() == 2);
  BOOST_TEST(content[0].at("text").as_string() == "Summarise");
  BOOST_TEST(content[1].at("type").as_string() == "file_base64");
  BOOST_TEST(content[1].at("file").at("mime_type").as_string() == "application/pdf");
  BOOST_TEST(content[1].at("file").at("filename").as_string() == "a.pdf");

  auto url = LLMContext::create_file_message("url", "image/png", "https://x/y.png");
  auto& only = url.at("content").as_array();
  BOOST_REQUIRE(only.size() == 1);  // no text, no name
  BOOST_TEST(only[0].at("type").as_string() == "file_url");
  BOOST_TEST(only[0].at("file").at("url").as_string() == "https://x/y.png");
  BOOST_TEST(only[0].at("file").at("filename").as_string() == "");
}

BOOST_AUTO_TEST_CASE(aggregator_appends_a_file_and_asks_for_a_response_unless_told_not_to) {
  for (bool run : {true, false}) {
    auto context = std::make_shared<LLMContext>();
    LLMContextAggregatorPair pair(context);
    auto f = std::make_shared<UserFileRawFrame>();
    f->file = "data:application/pdf;base64,QQ==";
    f->type = "bytes";
    f->format = "application/pdf";
    f->filename = "a.pdf";
    f->text = "Read this";
    f->append_to_context = true;
    f->run_llm = run;
    auto skipped = std::make_shared<UserFileRawFrame>(*f);
    skipped->append_to_context = false;
    auto result = run_sync(run_test(pair.assistant(), {.frames_to_send = {f, skipped, std::make_shared<SleepFrame>(0.05)}}));
    BOOST_REQUIRE(context->messages().size() == 1);  // only the one that asked to be appended
    BOOST_TEST(context->messages()[0].at("content").as_array()[1].at("type").as_string() == "file_base64");
    BOOST_TEST(bool(find_frame<LLMContextFrame>(result.up)) == run);
  }
}

BOOST_AUTO_TEST_CASE(send_file_frames_a_pdf_and_leaves_a_url_unresolved) {
  auto pdf = find_frame<UserFileRawFrame>(
      send({{"content", "Summarise"},
            {"file", json::object{{"format", "application/pdf"},
                                  {"name", "a.pdf"},
                                  {"source", json::object{{"type", "bytes"}, {"bytes", "QQ=="}}}}},
            {"options", json::object{{"run_immediately", false}, {"custom_options", json::object{{"detail", "low"}}}}}})
          .down);
  BOOST_REQUIRE(pdf);
  BOOST_TEST(pdf->file == "data:application/pdf;base64,QQ==");
  BOOST_TEST(pdf->type == "bytes");
  BOOST_TEST(pdf->filename.value_or("") == "a.pdf");
  BOOST_TEST(pdf->text == "Summarise");
  BOOST_TEST(pdf->append_to_context.value_or(false));
  BOOST_TEST(!pdf->run_llm.value_or(true));
  BOOST_REQUIRE(pdf->custom_options);
  BOOST_TEST(pdf->custom_options->at("detail").as_string() == "low");

  // A client that sends a whole data URL is accepted as it is.
  auto whole = find_frame<UserFileRawFrame>(
      send({{"content", ""},
            {"file", json::object{{"format", "application/pdf"},
                                  {"source", json::object{{"type", "bytes"}, {"bytes", "data:application/pdf;base64,QQ=="}}}}}})
          .down);
  BOOST_REQUIRE(whole);
  BOOST_TEST(whole->file == "data:application/pdf;base64,QQ==");
  BOOST_TEST(!whole->filename.has_value());
  BOOST_TEST(whole->run_llm.value_or(false));  // runs immediately by default

  auto url = find_frame<UserFileRawFrame>(
      send({{"content", "Look"},
            {"file", json::object{{"format", "application/pdf"},
                                  {"source", json::object{{"type", "url"}, {"url", "pipecat:abc"}}}}}})
          .down);
  BOOST_REQUIRE(url);
  BOOST_TEST(url->file == "pipecat:abc");
  BOOST_TEST(url->type == "url");
}

BOOST_AUTO_TEST_CASE(send_file_turns_an_inline_image_into_an_image_frame) {
  auto image = find_frame<UserImageRawFrame>(
      send({{"content", "What is this?"},
            {"file", json::object{{"format", "image/png"},
                                  {"source", json::object{{"type", "bytes"}, {"bytes", "QUJD"}, {"width", 3}, {"height", 2}}}}}})
          .down);
  BOOST_REQUIRE(image);
  BOOST_TEST(image->image == "ABC");
  BOOST_TEST((image->size == std::pair<int, int>{3, 2}));
  BOOST_TEST(image->format.value_or("") == "image/png");
  BOOST_TEST(image->text.value_or("") == "What is this?");
  BOOST_TEST(image->append_to_context.value_or(false));
}

BOOST_AUTO_TEST_CASE(send_file_switches_to_text_only_responses_and_back) {
  auto result = send({{"content", "x"},
                      {"file", json::object{{"format", "application/pdf"},
                                            {"source", json::object{{"type", "url"}, {"url", "u"}}}}},
                      {"options", json::object{{"audio_response", false}}}});
  // The file is a system frame, so it can overtake the two control frames; only their order is certain.
  std::vector<std::string> order;
  bool file = false;
  for (auto& f : result.down) {
    if (auto* o = frame_cast<LLMConfigureOutputFrame>(f)) order.push_back(o->skip_tts ? "skip" : "speak");
    file |= is<UserFileRawFrame>(f);
  }
  BOOST_TEST(file);
  BOOST_TEST(order == (std::vector<std::string>{"skip", "speak"}), boost::test_tools::per_element());
}

BOOST_AUTO_TEST_CASE(send_file_answers_an_unknown_source_and_a_malformed_message_with_an_error) {
  auto errors = [](const RunTestResult& r) {
    std::vector<std::string> out;
    for (auto& f : r.down)
      if (auto* m = frame_cast<OutputTransportMessageUrgentFrame>(f); m && m->message.is_object() &&
                                                                       m->message.as_object().at("type").as_string() == "error-response")
        out.push_back(std::string(m->message.as_object().at("data").at("error").as_string()));
    return out;
  };
  auto unknown = send({{"content", "x"},
                       {"file", json::object{{"format", "application/pdf"}, {"source", json::object{{"type", "ftp"}}}}}});
  BOOST_REQUIRE(errors(unknown).size() == 1);
  BOOST_TEST(errors(unknown)[0] == "Unsupported file source type: ftp");
  BOOST_TEST(!find_frame<UserFileRawFrame>(unknown.down));

  auto malformed = send({{"content", "x"}});
  BOOST_REQUIRE(errors(malformed).size() == 1);
  BOOST_TEST(errors(malformed)[0].find("Exception processing message") == 0);
}

BOOST_AUTO_TEST_CASE(openai_inlines_images_and_pdfs_and_rejects_the_rest) {
  OpenAILLMAdapter adapter;
  LLMContext ctx(json::array{message_with(json::array{
      json::object{{"type", "text"}, {"text", "Look"}},
      file_item("file_base64", "image/png", "data:image/png;base64,QQ=="),
      file_item("file_base64", "application/pdf", "data:application/pdf;base64,QQ=="),
      file_item("file_url", "image/png", "https://x/y.png")})});
  auto content = adapter.get_llm_invocation_params(ctx, std::nullopt).messages[0].at("content").as_array();
  BOOST_REQUIRE(content.size() == 4);
  BOOST_TEST(content[1].at("type").as_string() == "image_url");
  BOOST_TEST(content[1].at("image_url").at("url").as_string() == "data:image/png;base64,QQ==");
  BOOST_TEST(content[2].at("type").as_string() == "file");
  BOOST_TEST(content[2].at("file").at("filename").as_string() == "a.bin");
  BOOST_TEST(content[3].at("image_url").at("url").as_string() == "https://x/y.png");

  LLMContext bad(json::array{message_with(json::array{file_item("file_base64", "audio/wav", "data:audio/wav;base64,QQ==")})});
  BOOST_CHECK_THROW(adapter.get_llm_invocation_params(bad, std::nullopt), std::runtime_error);
  LLMContext pdf_url(json::array{message_with(json::array{file_item("file_url", "application/pdf", "https://x/a.pdf")})});
  BOOST_CHECK_THROW(adapter.get_llm_invocation_params(pdf_url, std::nullopt), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(anthropic_puts_a_single_file_before_the_text) {
  AnthropicLLMAdapter adapter;
  LLMContext ctx(json::array{message_with(json::array{
      json::object{{"type", "text"}, {"text", "Summarise"}},
      file_item("file_base64", "application/pdf", "data:application/pdf;base64,QQ==")})});
  auto content = adapter.get_llm_invocation_params(ctx, std::nullopt).messages[0].at("content").as_array();
  BOOST_REQUIRE(content.size() == 2);
  BOOST_TEST(content[0].at("type").as_string() == "document");
  BOOST_TEST(content[0].at("source").at("data").as_string() == "QQ==");
  BOOST_TEST(content[0].at("source").at("media_type").as_string() == "application/pdf");
  BOOST_TEST(content[1].at("type").as_string() == "text");

  LLMContext url(json::array{message_with(json::array{file_item("file_url", "image/png", "https://x/y.png")})});
  auto block = adapter.get_llm_invocation_params(url, std::nullopt).messages[0].at("content").as_array()[0];
  BOOST_TEST(block.at("type").as_string() == "image");
  BOOST_TEST(block.at("source").at("url").as_string() == "https://x/y.png");

  LLMContext bad(json::array{message_with(json::array{file_item("file_base64", "text/csv", "data:text/csv;base64,QQ==")})});
  BOOST_CHECK_THROW(adapter.get_llm_invocation_params(bad, std::nullopt), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(gemini_inlines_bytes_and_reads_only_its_own_file_urls) {
  GeminiLLMAdapter adapter;
  LLMContext ctx(json::array{message_with(json::array{
      file_item("file_base64", "text/csv", "data:text/csv;base64,QQ=="),
      file_item("file_url", "application/pdf", "https://generativelanguage.googleapis.com/v1beta/files/abc")})});
  auto parts = adapter.get_llm_invocation_params(ctx, std::nullopt).messages[0].at("parts").as_array();
  BOOST_REQUIRE(parts.size() == 2);
  BOOST_TEST(parts[0].at("inlineData").at("mimeType").as_string() == "text/csv");
  BOOST_TEST(parts[0].at("inlineData").at("data").as_string() == "QQ==");
  BOOST_TEST(parts[1].at("fileData").at("fileUri").as_string() == "https://generativelanguage.googleapis.com/v1beta/files/abc");

  LLMContext other(json::array{message_with(json::array{file_item("file_url", "application/pdf", "https://x/a.pdf")})});
  BOOST_CHECK_THROW(adapter.get_llm_invocation_params(other, std::nullopt), std::runtime_error);
}

BOOST_AUTO_TEST_SUITE_END()
