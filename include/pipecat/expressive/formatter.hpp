// Reads expression tags from a unit of LLM text and formats them for a TTS service.
//
// With ElevenLabs' audio tags, one sentence goes:
//
//   "<<warm>> It's [[laugh]] ^^back^^ up."    the unit, as the LLM wrote it
//   "It's back up."                           shown to clients
//   "[warmly] It's [laughs] BACK up."         sent to ElevenLabs
//
// The tags are:
//
// - `<<name>>` sets the delivery of the words after it until the next delivery tag replaces it
//   or the response ends; a name may be several words (`<<soft tone>>`). `<<neutral>>` returns
//   to the voice's baseline.
// - `<<name: words>>` is a span: it speaks just those words in its delivery, added to the
//   delivery around them, then goes back to it, as in `<<slow: A B 7>>`. It holds words and
//   emphasis and doesn't nest.
// - `^^words^^` stresses words. It is a span of emphasis, written short, and can stand within
//   another span.
// - `[[name]]` is a sound at one point (`[[laugh]]`), or a pause, `[[pause N]]` for N milliseconds.
//
// The brackets decide a tag's kind, except that a universal name, or one the TTS service declares,
// keeps its kind in the other kind's brackets (`[[warm]]` still sets a delivery), which is logged
// as a warning since LLMs make that slip.
//
// The formatter reads whole units, so each tag must be whole in one. A tag left unfinished at the
// end of a unit is removed, never spoken.
#pragma once

#include <functional>
#include <memory>
#include <set>
#include <string>
#include <variant>
#include <vector>

#include "pipecat/adapters/tts/base_expression_adapter.hpp"

#include "pipecat/version.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

/// Words, in the delivery in effect where they were written.
struct ExpressionText {
  /// The words, with the spacing around them.
  std::string text;
  /// The delivery the words are spoken in, empty for the voice's baseline.
  std::vector<std::string> delivery;
  /// The delivery a span (`<<slow: A B 7>>` or `^^B^^`) adds for just these words.
  std::vector<std::string> span;
  /// A tag stood right before the words.
  bool after_tag = false;
};

struct ExpressionSound {
  std::string name;
};

struct ExpressionPause {
  int duration_ms = 0;
};

using ExpressionSegment = std::variant<ExpressionText, ExpressionSound, ExpressionPause>;

class ExpressionFormatter {
 public:
  /// `adapter` returns the service's adapter, which may depend on its settings (such as its
  /// model); `owner` names the service in warnings.
  ExpressionFormatter(std::function<std::shared_ptr<BaseExpressionAdapter>()> adapter, std::string owner)
      : adapter_(std::move(adapter)), owner_(std::move(owner)) {}

  /// What the service can perform now, or nullopt for nothing.
  std::optional<ExpressionCapabilities> capabilities() const;

  /// Splits a unit of text into segments. Words take the delivery in effect where they are
  /// written, which may have been set by an earlier unit of the response. Text that stands on
  /// its own, such as a TTSSpeakFrame's, is parsed with `whole`: it starts in the baseline, and
  /// the response's delivery carries on after it.
  std::vector<ExpressionSegment> parse(const std::string& text, bool whole = false);

  /// The words of a unit without its tags, trimmed, with one space where a tag stood between two
  /// and punctuation written after a tag moved onto the words before it: "Hi [[laugh]], there."
  /// is "Hi, there.".
  static std::string shown_text(const std::vector<ExpressionSegment>& segments);

  /// Builds the request text for a sentence: each run of words formatted by the adapter in the
  /// delivery the service can perform, sounds and pauses at their places. What the service can't
  /// perform is left out (warned about once). Empty when nothing is left to say.
  std::string format(const std::vector<ExpressionSegment>& segments);

  /// Returns to the baseline, as at the end of a response or an interruption.
  void reset();

 private:
  void add_text(std::vector<ExpressionSegment>& segments, const std::string& text, size_t start, size_t end,
                bool after_tag);
  void add_span(std::vector<ExpressionSegment>& segments, std::vector<std::string> span, const std::string& words,
                const std::vector<std::string>* around, bool after_tag);
  void set_delivery(const std::string& content);
  std::vector<std::string> performed_delivery(const std::vector<std::string>& delivery,
                                              const std::optional<ExpressionCapabilities>& capabilities);
  void warn_unperformed(const std::string& tag);

  std::function<std::shared_ptr<BaseExpressionAdapter>()> adapter_;
  std::string owner_;
  std::vector<std::string> active_delivery_;
  std::set<std::string> unperformed_;
};

/// The words of text written with expression tags, as clients are shown them.
std::string strip_expression_tags(const std::string& text);

}  // namespace pipecat
