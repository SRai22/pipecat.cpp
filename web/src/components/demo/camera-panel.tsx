import { useEffect, useState } from "react";

import { Panel } from "@/components/demo/panel";

/** The bot's camera stream: VITE_CAMERA_STREAM_URL, else port 7861 on the bot's host. */
export function cameraStreamUrl(endpoint: string): string | null {
  const configured = import.meta.env.VITE_CAMERA_STREAM_URL;
  if (configured) return configured;
  try {
    const { protocol, hostname } = new URL(endpoint);
    return `${protocol}//${hostname}:7861/stream.mjpg`;
  } catch {
    return null;
  }
}

type Detections = {
  width: number;
  height: number;
  boxes: { label: string; x: number; y: number; w: number; h: number; confidence: number }[];
};

/** The detector's latest boxes, from the bot's /detections.json next to the stream, while `active`. */
function useDetections(streamUrl: string | null, active: boolean): Detections | null {
  const [detections, setDetections] = useState<Detections | null>(null);
  useEffect(() => {
    if (!streamUrl || !active) return;
    const url = streamUrl.replace(/stream\.mjpg$/, "detections.json");
    let stopped = false;
    const poll = async () => {
      try {
        const reply = await fetch(url);
        if (!stopped && reply.ok) setDetections(await reply.json());
      } catch {
        // The bot is gone or has no detector: the video just has no boxes.
      }
    };
    poll();
    const id = setInterval(poll, 250);
    return () => {
      stopped = true;
      clearInterval(id);
    };
  }, [streamUrl, active]);
  return detections;
}

/** A colour per label, the same each time. */
function labelColor(label: string): string {
  let h = 0;
  for (const c of label) h = (h * 31 + c.charCodeAt(0)) % 360;
  return `hsl(${h} 70% 55%)`;
}

/** Live camera view (MJPEG) with the detector's boxes drawn over it. Shown only once the stream delivers a
 * frame, so a bot without a camera stream shows nothing. Mount it while connected: the bot starts the camera
 * with the session, so a failed load is retried every few seconds. */
export function CameraPanel({ endpoint }: { endpoint: string }) {
  const src = cameraStreamUrl(endpoint);
  const [loaded, setLoaded] = useState(false);
  const [attempt, setAttempt] = useState(0);
  const detections = useDetections(src, loaded);
  useEffect(() => {
    if (loaded) return;
    const id = setInterval(() => setAttempt((n) => n + 1), 3000);
    return () => clearInterval(id);
  }, [loaded]);
  if (!src) return null;
  return (
    <Panel
      title="camera"
      status={<span className="text-active">live</span>}
      className={loaded ? "shrink-0" : "hidden"}
    >
      {/* The wrapper is exactly the picture's size, so boxes placed in percent line up with the frame. */}
      <div className="relative mx-auto w-fit max-w-full">
        {/* A hidden element still loads; onLoad fires with the first frame. */}
        <img
          key={attempt}
          src={src}
          alt="What the bot's camera sees"
          onLoad={() => setLoaded(true)}
          onError={() => setLoaded(false)}
          className="block max-h-[40svh] w-auto max-w-full"
        />
        {detections && detections.width > 0 && detections.height > 0 &&
          detections.boxes.map((b, i) => (
            <div
              key={i}
              className="pointer-events-none absolute border-2"
              style={{
                left: `${(b.x / detections.width) * 100}%`,
                top: `${(b.y / detections.height) * 100}%`,
                width: `${(b.w / detections.width) * 100}%`,
                height: `${(b.h / detections.height) * 100}%`,
                borderColor: labelColor(b.label),
              }}
            >
              <span
                className="absolute bottom-full left-[-2px] whitespace-nowrap px-1 text-[10px] leading-4 text-black"
                style={{ backgroundColor: labelColor(b.label) }}
              >
                {b.label.replace(/_/g, " ")} {Math.round(b.confidence * 100)}%
              </span>
            </div>
          ))}
      </div>
    </Panel>
  );
}
