import { usePipecatClient } from "@pipecat-ai/client-react";
import { useEffect, useState } from "react";

import { Tray } from "@/components/demo/tray";
import { HARU_PRESETS, LLM_PROMPTS, type HaruCard } from "@/presets";

/** What the panel sends to the bot in its start request. Each bot uses the part that is its own. */
export interface BotSettings {
  card: HaruCard;
  systemPrompt: string;
}

const STORAGE_KEY = "pipecat-cpp-web.settings";

export const DEFAULT_SETTINGS: BotSettings = {
  card: HARU_PRESETS[0].card,
  systemPrompt: LLM_PROMPTS[0].prompt,
};

export function loadSettings(): BotSettings {
  try {
    const saved = JSON.parse(localStorage.getItem(STORAGE_KEY) ?? "null");
    if (saved?.card && typeof saved.systemPrompt === "string") return saved;
  } catch {
    // A bad saved value falls back to the defaults.
  }
  return DEFAULT_SETTINGS;
}

/** The start request body: the Haru card fields flat, and `system_prompt` for the LLM bots. */
export function requestData(settings: BotSettings) {
  return { ...settings.card, system_prompt: settings.systemPrompt };
}

const FIELD = "bg-input w-full border p-3 disabled:opacity-50";

function Field({
  label,
  children,
}: {
  label: string;
  children: React.ReactNode;
}) {
  return (
    <label className="flex flex-col gap-1">
      <span className="text-muted-foreground">{label}</span>
      {children}
    </label>
  );
}

export function PromptPanel({
  settings,
  onChange,
  disabled,
  live,
}: {
  settings: BotSettings;
  onChange: (settings: BotSettings) => void;
  disabled: boolean;
  /** In a session: the system prompt can still be changed, and applied to it. */
  live: boolean;
}) {
  const client = usePipecatClient();
  const [status, setStatus] = useState("");
  const apply = async () => {
    setStatus("Applying…");
    try {
      const reply = (await client?.sendClientRequest("set-system-prompt", {
        system_prompt: settings.systemPrompt,
      })) as { applied?: boolean } | undefined;
      setStatus(
        reply?.applied
          ? "Applied. It takes effect from the next reply."
          : "The bot rejected the prompt.",
      );
    } catch {
      setStatus("No answer: this bot can't change the prompt during a session.");
    }
  };
  const [haruPreset, setHaruPreset] = useState("");
  useEffect(() => {
    localStorage.setItem(STORAGE_KEY, JSON.stringify(settings));
  }, [settings]);

  const setCard = (patch: Partial<HaruCard>) =>
    onChange({ ...settings, card: { ...settings.card, ...patch } });
  const text = (key: "persona" | "other_name" | "relationship" | "situation") => ({
    value: settings.card[key],
    disabled,
    className: FIELD,
    onChange: (e: React.ChangeEvent<HTMLTextAreaElement>) =>
      setCard({ [key]: e.target.value }),
  });

  return (
    <Tray
      label="prompt"
      description="Edit the prompt the bot uses for the next session"
    >
      <div className="mx-auto flex max-h-[70svh] w-full max-w-2xl flex-col gap-4 overflow-y-auto p-4">
        <p className="text-muted-foreground">
          Changes apply when you connect; the system prompt can also be applied
          during a session. Each bot uses its own part.
        </p>

        <h2 className="text-agent-foreground text-lg">Haru (speech-to-speech)</h2>
        <Field label="Scenario">
          <select
            className={FIELD}
            disabled={disabled}
            value={haruPreset}
            onChange={(e) => {
              setHaruPreset(e.target.value);
              const preset = HARU_PRESETS.find((p) => p.id === e.target.value);
              if (preset) setCard(preset.card);
            }}
          >
            <option value="">Custom</option>
            {HARU_PRESETS.map((p) => (
              <option key={p.id} value={p.id}>
                {p.label}
              </option>
            ))}
          </select>
        </Field>
        <Field label="Persona (facts about the character, not rules)">
          <textarea rows={5} {...text("persona")} />
        </Field>
        <Field label="Who Haru is talking to">
          <textarea rows={1} {...text("other_name")} />
        </Field>
        <Field label="Relationship">
          <textarea rows={2} {...text("relationship")} />
        </Field>
        <Field label="Situation">
          <textarea rows={4} {...text("situation")} />
        </Field>
        <div className="flex flex-wrap items-center gap-4">
          <label className="flex items-center gap-2">
            <input
              type="checkbox"
              disabled={disabled}
              checked={settings.card.speak_first}
              onChange={(e) => setCard({ speak_first: e.target.checked })}
            />
            Haru speaks first
          </label>
          <label className="flex items-center gap-2">
            Backchannels
            <select
              className="bg-input border p-1"
              disabled={disabled}
              value={settings.card.backchannel}
              onChange={(e) =>
                setCard({ backchannel: e.target.value as HaruCard["backchannel"] })
              }
            >
              <option value="low">sparse</option>
              <option value="mid">moderate</option>
              <option value="high">frequent</option>
            </select>
          </label>
        </div>

        <h2 className="text-agent-foreground mt-2 text-lg">
          LLM bots (llama.cpp, OVMS, vision)
        </h2>
        <Field label="System prompt">
          <select
            className={FIELD}
            disabled={disabled && !live}
            defaultValue=""
            onChange={(e) => {
              const p = LLM_PROMPTS.find((x) => x.id === e.target.value);
              if (p) onChange({ ...settings, systemPrompt: p.prompt });
              setStatus("");
            }}
          >
            <option value="">Custom</option>
            {LLM_PROMPTS.map((p) => (
              <option key={p.id} value={p.id}>
                {p.label}
              </option>
            ))}
          </select>
        </Field>
        <textarea
          rows={5}
          className={FIELD}
          disabled={disabled && !live}
          value={settings.systemPrompt}
          maxLength={4000}
          onChange={(e) => {
            onChange({ ...settings, systemPrompt: e.target.value });
            setStatus("");
          }}
        />
        {live && (
          <div className="flex flex-wrap items-center gap-3">
            <button
              type="button"
              className="bg-input border px-4 py-2 disabled:opacity-50"
              disabled={!settings.systemPrompt.trim()}
              onClick={() => void apply()}
            >
              Apply
            </button>
            <span role="status" className="text-muted-foreground">
              {status}
            </span>
          </div>
        )}
      </div>
    </Tray>
  );
}
