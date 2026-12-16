import { describe, expect, test } from "bun:test";
import {
  type ConfigFormState,
  hasUnsavedChanges,
  isSaveDisabled,
  requireUploadableWav,
  validateConfigForm,
  wifiPasswordHint,
} from "./actions";

function sampleFormState(
  overrides: Partial<ConfigFormState> = {},
): ConfigFormState {
  return {
    wifiSsid: "HomeLab-5G",
    wifiPassword: "",
    mqttHost: "broker.local",
    mqttPort: 1883,
    mqttClientId: "chime",
    mqttUsername: "",
    mqttPassword: "",
    mqttTlsEnabled: false,
    mqttTlsValidateCertificate: true,
    mqttTlsCaFile: "",
    mqttTlsCertFile: "",
    mqttTlsKeyFile: "",
    ringTopic: "ring/+/pressed/#",
    mqttTopics: "ring/+/pressed/#,ring/+/status",
    notificationSuccessSoundPath: "/usr/local/share/chime/test.wav",
    notificationFailureSoundPath: "/usr/local/share/chime/ring.wav",
    volumeRing: 80,
    volumeNotifications: 70,
    ...overrides,
  };
}

describe("isSaveDisabled", () => {
  test("blocks save until hydrated, dirty, and idle", () => {
    expect(isSaveDisabled(false, false, true)).toBe(true);
    expect(isSaveDisabled(false, true, false)).toBe(true);
    expect(isSaveDisabled(true, true, true)).toBe(true);
    expect(isSaveDisabled(false, true, true)).toBe(false);
  });
});

describe("hasUnsavedChanges", () => {
  test("detects edits relative to the last saved snapshot", () => {
    const saved = sampleFormState();
    expect(hasUnsavedChanges(sampleFormState(), null)).toBe(false);
    expect(hasUnsavedChanges(sampleFormState(), saved)).toBe(false);
    expect(
      hasUnsavedChanges(sampleFormState({ mqttHost: "new.local" }), saved),
    ).toBe(true);
    expect(
      hasUnsavedChanges(sampleFormState({ wifiPassword: "secret123" }), saved),
    ).toBe(true);
  });
});

describe("validateConfigForm", () => {
  test("accepts a valid configuration when wifi password is already saved", () => {
    expect(
      validateConfigForm(sampleFormState(), { wifiPasswordSet: true }),
    ).toEqual({});
  });

  test("enforces cross-field and bounds rules", () => {
    const errors = validateConfigForm(
      sampleFormState({
        wifiPassword: "",
        mqttPort: 70000,
        mqttUsername: "",
        mqttPassword: "secret",
        mqttTlsCertFile: "/etc/chime/client.crt",
        mqttTlsKeyFile: "",
        volumeRing: 101,
        volumeNotifications: 12.5,
      }),
      { wifiPasswordSet: false },
    );

    expect(errors.wifi_password).toContain("required");
    expect(errors.mqtt_port).toContain("1 and 65535");
    expect(errors.mqtt_password).toContain("requires a username");
    expect(errors.mqtt_tls_key_file).toContain("both be set");
    expect(errors.volume_ring).toContain("0 and 100");
    expect(errors.volume_notifications).toContain("0 and 100");
  });

  test("requires notification sound paths whether empty or blank", () => {
    for (const path of ["", "   "]) {
      const errors = validateConfigForm(
        sampleFormState({
          notificationSuccessSoundPath: path,
          notificationFailureSoundPath: path,
        }),
        { wifiPasswordSet: true },
      );
      expect(errors.notification_success_sound_path).toBe(
        "Success sound path is required.",
      );
      expect(errors.notification_failure_sound_path).toBe(
        "Failure sound path is required.",
      );
    }
  });

  test("handles cleared numeric inputs bound as null without throwing", () => {
    const errors = validateConfigForm(
      {
        wifiSsid: "HomeLab",
        wifiPassword: "",
        mqttHost: "mqtt.local",
        mqttPort: null,
        mqttClientId: "chime-1",
        mqttUsername: "",
        mqttPassword: "",
        mqttTlsEnabled: false,
        mqttTlsValidateCertificate: true,
        mqttTlsCaFile: "",
        mqttTlsCertFile: "",
        mqttTlsKeyFile: "",
        ringTopic: "ring/+/pressed/#",
        mqttTopics: "",
        notificationSuccessSoundPath: "/usr/share/ok.wav",
        notificationFailureSoundPath: "/usr/share/err.wav",
        volumeRing: null,
        volumeNotifications: undefined,
      },
      { wifiPasswordSet: true },
    );

    expect(errors.mqtt_port).toContain("1 and 65535");
    expect(errors.volume_ring).toContain("0 and 100");
    expect(errors.volume_notifications).toContain("0 and 100");
    expect(isSaveDisabled(false, true, false, true)).toBe(false);
    expect(isSaveDisabled(false, true, false, false)).toBe(true);
  });
});

describe("wifiPasswordHint", () => {
  test("does not place a password value into the hint", () => {
    expect(wifiPasswordHint(true)).toBe(
      "Wi-Fi password is set. Leave blank to keep it unchanged.",
    );
    expect(wifiPasswordHint(false)).toBe(
      "No saved Wi-Fi password yet. Enter one before saving.",
    );
  });
});

describe("requireUploadableWav", () => {
  test("rejects missing, non-wav, and oversized files", () => {
    expect(() => requireUploadableWav(null)).toThrow(
      "Choose a .wav file to upload.",
    );
    expect(() =>
      requireUploadableWav(new File([""], "tone.bin", { type: "text/plain" })),
    ).toThrow("Please select a .wav file.");
    const oversized = new File([new Uint8Array(2 * 1024 * 1024 + 1)], "a.wav");
    expect(() => requireUploadableWav(oversized)).toThrow(
      "File must be <= 2MB.",
    );
  });

  test("accepts a wav under the upload cap", () => {
    const file = new File([new Uint8Array(16)], "tone.wav", {
      type: "audio/wav",
    });
    expect(requireUploadableWav(file)).toBe(file);
  });
});
