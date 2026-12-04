# Haru demo scenarios

Haru-4B is a base model: it chats like a person and does not follow instructions or call tools, so each scenario is
a character card (facts about a person), not a list of rules. Run one with

    HARU_SESSION_FILE=examples/haru_voice_bot/scenarios/voice_assistant.json ./example_haru_voice_bot

Each file holds the card fields (`persona`, `name`, `gender`, `backchannel`, `other_name`, `relationship`, `situation`)
and the session settings (`speak_first`, `temperature`, `seed`, `voice`, `lang`, `eop_bias`) that `haru_server.py`
accepts. Everything in them is fictional.

## voice_assistant: Haru is the bot, you are the user
A warm Alexa-style assistant in a kitchen speaker. She speaks first. Things that go well, because they need no live data:
1. "Good morning Haru, what should I make for breakfast?" then answer her follow-up.
2. "Tell me something interesting about octopuses." Interrupt her halfway with "wait, really?" and watch her stop and answer.
3. "Help me plan a lazy Saturday." Change your mind mid-plan.
4. "Tell me a joke." then "Give me a better one."
5. Small talk: "What kind of music goes with pancakes?"
She has no internet, clock, timers or smart-home control, so avoid weather, news, "what time is it" and "set a timer": she
may answer anyway, and the answer would be made up.

## Role-play: Haru is the caller, you pick up
These two flip the roles: Haru phones you, so you play the agent or receptionist.

## lost_luggage: opening and beats
You answer: "Thank you for calling baggage services, this is Alex. How can I help you?"
1. Haru explains the missing bag. Ask for the reference number, to see it recall BX 4471.
2. Interrupt her mid-sentence with a question (full duplex: she stops and answers).
3. Say the bag is in another city. Listen to her react.
4. Offer delivery to her hotel tonight. Hear her warm up, and her laptop charger and blazer come up.

## clinic_reschedule: opening and beats
You answer: "Good morning, front desk, how can I help?"
1. She asks to move Tuesday's appointment. Offer Thursday at two or four and let her repeat it back.
2. Answer the fasting question however you like.
3. Give her something to bring and hear her read it back.

## Tips for a clean recording
- Use headphones, so Haru does not hear itself.
- Pass `seed` in the file for a repeatable first reply. Later turns still depend on your words.
- Record a short voice sample into haru-voice-demo/voices/ and set `"voice": "<name>"` for a distinct voice.
