export const MAX_RING_SOUND_BYTES = 2 * 1024 * 1024;
export const MAX_RING_SOUND_NAME_LENGTH = 128;

const SOUND_NAME_PREFIX = "ring-";
const SOUND_NAME_SUFFIX = ".wav";
const MAX_SOUND_STEM_LENGTH =
  MAX_RING_SOUND_NAME_LENGTH -
  SOUND_NAME_PREFIX.length -
  SOUND_NAME_SUFFIX.length;

export function buildUploadSoundName(originalName: string): string {
  const withoutExtension = originalName
    .trim()
    .toLowerCase()
    .replace(/\.wav$/i, "");
  const withoutPrefix = withoutExtension.replace(/^ring[-._]+/, "");
  const normalized = withoutPrefix
    .replace(/[^a-z0-9_.-]+/g, "-")
    .replace(/[-._]{2,}/g, "-")
    .replace(/^[._-]+/, "")
    .replace(/[._-]+$/, "");
  const truncated = normalized
    .slice(0, MAX_SOUND_STEM_LENGTH)
    .replace(/[._-]+$/, "");
  const stem = truncated || "custom";

  return `${SOUND_NAME_PREFIX}${stem}${SOUND_NAME_SUFFIX}`;
}

export function isWavFile(file: File): boolean {
  const fileNameLower = file.name.toLowerCase();
  const hasWavExtension = fileNameLower.endsWith(".wav");
  const hasWavMimeType =
    file.type === "audio/wav" || file.type === "audio/x-wav";
  return hasWavExtension || hasWavMimeType;
}
