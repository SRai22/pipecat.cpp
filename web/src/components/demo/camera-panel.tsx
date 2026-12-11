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

/** Live camera view (MJPEG, with the detector's boxes drawn by the bot). Shown only once the stream delivers a
 * frame, so a bot without a camera stream shows nothing. Mount it while connected: the bot starts the camera
 * with the session, so a failed load is retried every few seconds. */
export function CameraPanel({ endpoint }: { endpoint: string }) {
  const src = cameraStreamUrl(endpoint);
  const [loaded, setLoaded] = useState(false);
  const [attempt, setAttempt] = useState(0);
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
      {/* A hidden element still loads; onLoad fires with the first frame. */}
      <img
        key={attempt}
        src={src}
        alt="What the bot's camera sees"
        onLoad={() => setLoaded(true)}
        onError={() => setLoaded(false)}
        className="block max-h-[40svh] w-full object-contain"
      />
    </Panel>
  );
}
