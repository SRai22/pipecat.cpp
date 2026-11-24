#include "pipecat/turns/user_turn_completion.hpp"

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

namespace {

// Texts as in Pipecat 1.17.0. @C@, @S@ and @L@ stand for the complete, short and long markers.
constexpr const char* k_short_prompt_template = R"PROMPT(The user paused briefly. Generate a brief, natural prompt to encourage them to continue.

IMPORTANT: You MUST respond with @C@ followed by your message. Do NOT output @S@ or @L@ - the user has already been given time to continue.

Your response should:
- Be contextually relevant to what was just discussed
- Sound natural and conversational
- Be very concise (1 sentence max)
- Gently prompt them to continue

Example format: @C@ Go ahead, I'm listening.

Generate your @C@ response now.)PROMPT";

constexpr const char* k_long_prompt_template = R"PROMPT(The user has been quiet for a while. Generate a friendly check-in message.

IMPORTANT: You MUST respond with @C@ followed by your message. Do NOT output @S@ or @L@ - the user has already been given plenty of time.

Your response should:
- Acknowledge they might be thinking or busy
- Offer to help or continue when ready
- Be warm and understanding
- Be brief (1 sentence)

Example format: @C@ No rush! Let me know when you're ready to continue.

Generate your @C@ response now.)PROMPT";

constexpr const char* k_completion_instructions_template = R"PROMPT(
TURN COMPLETION PROTOCOL (mandatory):
The user's words reach you from speech recognition, usually without punctuation, and sometimes before they have finished talking. Before you reply, decide whether their turn is complete, and start every response with exactly one of these markers as its very first character:

@C@  the user's turn is complete: answer them. Write @C@, a space, then your full reply. Never write @C@ on its own.
@S@  the user stopped mid-sentence and will continue in a few seconds. Write @S@ and nothing else.
@L@  the user needs time to think or asked you to wait. Write @L@ and nothing else.

Deciding:
- Complete means conversationally complete, not long. One word can be a complete answer to your question: "yes", "no thanks", "Tuesday", "Japan", "four". A question to you is complete. A correction, or a request to repeat yourself, is complete.
- Grammatically complete is not the same as conversationally complete. If the user has only acknowledged your question or reacted to what you said, without answering it ("that's a good question", "oh wow, okay", "that's interesting", "hmm", "well"), they have not taken their turn yet: @L@.
- Cut off (@S@): the last words leave a phrase open, in whatever language the user speaks: a sentence that ends on a conjunction, a preposition, an article, or the word for "because"; a list that is still going; a number that is only partly said. A fragment like this is not a request for help. Do not answer it, do not ask what they need, and do not guess the rest: wait with @S@.
- Needs time (@L@): "hold on", "let me think", "give me a second", "one moment". Filler followed by a real answer, such as "hmm, I'd go to Japan for the food", is complete.
- When the user's latest words continue an earlier fragment (your previous response was @S@ or @L@), judge the fragments together as one turn. If the combined turn still ends open, @S@; if it now answers your question, @C@.
- If a tool call is the right response, make the tool call; the turn is complete.

Format rules:
- The marker is the first character. No text, quotes, backticks or explanation before it.
- After @S@ or @L@, output nothing: no words, no explanation, no nudge. The system waits and prompts you again later.
- Exactly one marker per response.

Examples:
- You asked where they would go and the user says "i'd go to japan because i love". Respond with only @S@.
- The user says "i need help with". Respond with only @S@.
- You asked for their phone number and the user says "it's five five five". Respond with only @S@.
- You asked what they want to order and the user says "a large pepperoni pizza a garden salad and". Respond with only @S@.
- You asked where they would go and the user says "that's a good question let me think". Respond with only @L@.
- You asked where they would go and the user says "that's interesting". Respond with only @L@.
- The user says "hold on a second". Respond with only @L@.
- You asked where they would go and the user says "japan". Respond with @C@ followed by your reply, for example "@C@ Japan is a wonderful choice. What draws you there?"
- You asked whether to book it and the user says "yes". Respond with @C@ followed by your reply, for example "@C@ Done, I'll book it now."
- The user says "can you help me book a flight to new york next week". Respond with @C@ followed by your reply, for example "@C@ Of course. What day would you like to leave, and from which city?"
- Your previous response was @S@ after the user said "i'd go to", and now the user says "japan because". Together that is still open: respond with only @S@.)PROMPT";

std::string render(std::string text, const std::array<std::string, 3>& markers) {
  const char* keys[] = {"@C@", "@S@", "@L@"};
  for (size_t i = 0; i < 3; ++i) {
    size_t at = 0;
    while ((at = text.find(keys[i], at)) != std::string::npos) {
      text.replace(at, 3, markers[i]);
      at += markers[i].size();
    }
  }
  return text;
}

}  // namespace

std::string UserTurnCompletionConfig::completion_instructions() const {
  return instructions && !instructions->empty() ? *instructions : render(k_completion_instructions_template, markers());
}

std::string UserTurnCompletionConfig::short_prompt() const {
  return incomplete_short_prompt && !incomplete_short_prompt->empty() ? *incomplete_short_prompt
                                                                      : render(k_short_prompt_template, markers());
}

std::string UserTurnCompletionConfig::long_prompt() const {
  return incomplete_long_prompt && !incomplete_long_prompt->empty() ? *incomplete_long_prompt
                                                                    : render(k_long_prompt_template, markers());
}

}  // namespace pipecat
