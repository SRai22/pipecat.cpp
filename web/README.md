# pipecat.cpp web client

A browser client for the pipecat.cpp voice bots, built on [Pipecat UI](https://github.com/pipecat-ai/pipecat-ui)
components (copied in as source, the way the shadcn registry installs them). It shows the agent's audio
visualizer, the live transcript and session metrics, and has a **prompt** panel that sets the bot's prompt. The LLM
bots' system prompt can also be applied during a session.

```bash
npm install
npm run dev        # http://localhost:3700
```

Start a bot first (`example_haru_voice_bot`, `example_llamacpp_voice_bot`, `example_ovms_voice_bot`, ...). The start endpoint defaults to
`http://localhost:7860/start`; change it under **connection**, or set `VITE_BOT_START_URL` in `.env.local`.

## The prompt panel

The panel's values travel in the start request (`requestData` in `POST /start`). The bot's HTTP server hands them to
the session as `connection->request_data()`:

| Bot | Uses |
|---|---|
| `example_haru_voice_bot` | the character card fields (`persona`, `situation`, `speak_first`, ...) |
| `example_llamacpp_voice_bot`, `example_vision_voice_bot`, `example_ovms_voice_bot` | `system_prompt` |

Values come from the browser, so the bots accept only known keys, and strings up to 4000 characters. The bots listen
on localhost without authentication; do not expose them. Presets in `src/presets.ts` mirror
`examples/haru_voice_bot/scenarios/`.

## Layout

- `src/components/pipecat/`, `src/hooks/use-pipecat-*`, `src/lib/`: Pipecat UI source copies.
- `src/components/ui/`: shadcn/ui primitives.
- `src/components/demo/prompt-panel.tsx`: the prompt panel; `src/App.tsx` wires it into the connection.

Pipecat UI is BSD 2-Clause (Daily) and shadcn/ui is MIT; see `THIRD_PARTY_NOTICES.md` in the repository root.
