// strip_markdown: the cases of Python's TestStripMarkdown.
#include <boost/test/unit_test.hpp>

#include "pipecat/testing/utils.hpp"
#include "pipecat/utils/text/strip_markdown.hpp"

using namespace pipecat;

namespace {

using Cases = std::vector<std::pair<std::string, std::string>>;

void check(const Cases& cases, bool strip_urls = true) {
  for (auto& [text, expected] : cases) BOOST_TEST(strip_markdown(text, strip_urls) == expected, "input: " << text);
}

}  // namespace

BOOST_AUTO_TEST_SUITE(strip_markdown_suite)

BOOST_AUTO_TEST_CASE(emphasis_headers_and_plain_text) {
  check({{"**Hello** world", "Hello world"},
         {"*italic*", "italic"},
         {"_italic_", "italic"},
         {"# Title\n\nBody", "Title\n\nBody"},
         {"`code`", "code"},
         {"Hello world", "Hello world"}});
}

BOOST_AUTO_TEST_CASE(code_spans_keep_their_content) {
  check({{"Use ``__init__`` here.", "Use __init__ here."},
         {"Use ``a ` b`` here.", "Use a ` b here."},
         {"Use `a `` b` here.", "Use a `` b here."},
         {"``one ` two`` and `three`", "one ` two and three"},
         {"**bold ``a ` b``** end", "bold a ` b end"},
         {"``first\nsecond``", "first\nsecond"},
         {"call `__init__` please", "call __init__ please"},
         {"`*args`", "*args"},
         {"`# comment`", "# comment"},
         {"`> quoted`", "> quoted"},
         {"`- item`", "- item"},
         {"**bold `__x__`** end", "bold __x__ end"},
         {"- `*x*` item", "*x* item"},
         {"`a_b` and `c*d`", "a_b and c*d"},
         {"Use ``unclosed` here.", "Use ``unclosed` here."},
         {"Use `unclosed`` here.", "Use `unclosed`` here."},
         {"Use ``unclosed here.", "Use ``unclosed here."}});
}

BOOST_AUTO_TEST_CASE(fenced_code_is_removed) {
  for (std::string fence : {"```", "~~~"})
    check({{"Before " + fence + "python\nvalue = `code`\n" + fence + " after ``shown``.", "Before  after shown."}});
}

BOOST_AUTO_TEST_CASE(links_and_code) {
  for (bool strip_urls : {true, false})
    check({{"``[label](url)``", "[label](url)"},
           {"``![alt](image.png)``", "![alt](image.png)"},
           {"Use `[label](https://example.com)` here.", "Use [label](https://example.com) here."},
           {"`[Python](https://example.com/Python_(language))`", "[Python](https://example.com/Python_(language))"}},
          strip_urls);
  check({{"[Guide](https://example.com) shows `[label](url)` and `![alt](image.png)`.",
          "Guide shows [label](url) and ![alt](image.png)."},
         {"Read [`__init__`](https://example.com).", "Read __init__."},
         {"[Link](`url`) followed by `[label](target)`.", "Link followed by [label](target)."}});
}

BOOST_AUTO_TEST_CASE(links_reduce_to_the_label) {
  check({{"See [the docs](https://example.com/docs) here.", "See the docs here."},
         {"See ![a cat](cat.png) here.", "See a cat here."},
         {"Go to [example.com](https://example.com).", "Go to example.com."},
         {"Visit https://example.com today", "Visit https://example.com today"},
         {"[**bold** link](x)", "bold link"},
         {"See [Python (language)](https://en.wikipedia.org/wiki/Python_(language)) now.",
          "See Python (language) now."},
         {"![chart](c.png \"Q3 (draft)\")", "chart"},
         {"Read [the [beta] guide](https://example.com/guide).", "Read the [beta] guide."},
         {"Open [the page](https://example.com/a_(b) now.", "Open the page now."}});
  std::string text = "See [the docs](https://example.com/docs) here.";
  BOOST_TEST(strip_markdown(text, false) == text);
}

BOOST_AUTO_TEST_CASE(content_asterisks_bullets_strikethrough_and_rules) {
  check({{"Press * then #", "Press * then #"},
         {"5 * 3 = 15", "5 * 3 = 15"},
         {"2 * 3 * 4 = 24", "2 * 3 * 4 = 24"},
         {"Use the * key, then * again", "Use the * key, then * again"},
         {"2*3*4 is 24", "2*3*4 is 24"},
         {"2**3 is 8", "2**3 is 8"},
         {R"(Type \*literal\* asterisks)", "Type *literal* asterisks"}});
  check({{"\n- Coffee for three dollars.", "\nCoffee for three dollars."},
         {"- Step one.\n    - Sub step.", "Step one.\n    Sub step."},
         {"* item one\n* item two", "item one\nitem two"},
         {"+ plus item", "plus item"},
         {"1. First\n2. Second", "1. First\n2. Second"},
         {"a - b", "a - b"}});
  check({{"The price was ~~ten~~ eight dollars.", "The price was eight dollars."},
         {"It is ~~not ready~~ ready now.", "It is ready now."},
         {"~~Old.~~ New.", " New."},
         {"About ~~ 5 minutes", "About ~~ 5 minutes"},
         {"Roughly ~5 minutes", "Roughly ~5 minutes"}});
  check({{"First part.\n\n---\n\nSecond part.", "First part.\n\n\nSecond part."},
         {"* * *\ntext", "text"},
         {"___\ntext", "text"}});
}

BOOST_AUTO_TEST_CASE(the_transform_runs_through_a_tts_service_registration) {
  auto transform = strip_markdown_transform();
  BOOST_TEST(run_sync(transform("**Hi** there", "sentence")) == "Hi there");
}

BOOST_AUTO_TEST_SUITE_END()
