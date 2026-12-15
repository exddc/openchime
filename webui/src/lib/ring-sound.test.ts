import { describe, expect, test } from "bun:test";
import {
  MAX_RING_SOUND_BYTES,
  MAX_RING_SOUND_NAME_LENGTH,
  buildUploadSoundName,
  isWavFile,
} from "./ring-sound";

describe("buildUploadSoundName", () => {
  test.each([
    ["Doorbell Tone.WAV", "ring-doorbell-tone.wav"],
    ["ring-front-door.wav", "ring-front-door.wav"],
    ["!!!", "ring-custom.wav"],
    ["", "ring-custom.wav"],
    [".wav", "ring-custom.wav"],
    ["ring-.wav", "ring-custom.wav"],
    ["foo..bar.wav", "ring-foo-bar.wav"],
  ])("normalizes %j to %j", (input, expected) => {
    expect(buildUploadSoundName(input)).toBe(expected);
  });

  test("caps long filenames to 128 characters while preserving ring- and .wav", () => {
    const longInput = `${"a".repeat(150)}.wav`;
    const result = buildUploadSoundName(longInput);
    expect(result.length).toBeLessThanOrEqual(MAX_RING_SOUND_NAME_LENGTH);
    expect(result.startsWith("ring-")).toBe(true);
    expect(result.endsWith(".wav")).toBe(true);
    expect(result).not.toContain("..");
  });

  test("strips a trailing dot left after truncation so ..wav cannot form", () => {
    const dotAtBoundary = `${"a".repeat(118)}.b.wav`;
    const result = buildUploadSoundName(dotAtBoundary);
    expect(result.length).toBeLessThanOrEqual(MAX_RING_SOUND_NAME_LENGTH);
    expect(result).toBe(`ring-${"a".repeat(118)}.wav`);
    expect(result).not.toContain("..");
  });
});

describe("isWavFile", () => {
  test("accepts wav extension or mime type", () => {
    expect(isWavFile(new File([""], "tone.wav", { type: "text/plain" }))).toBe(
      true,
    );
    expect(isWavFile(new File([""], "tone.bin", { type: "audio/wav" }))).toBe(
      true,
    );
    expect(isWavFile(new File([""], "tone.bin", { type: "text/plain" }))).toBe(
      false,
    );
  });

  test("keeps the 2MB upload cap", () => {
    expect(MAX_RING_SOUND_BYTES).toBe(2 * 1024 * 1024);
  });
});
