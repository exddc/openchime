import { CORE_CONFIG_INT_BOUNDS } from "../../generated/config_schema";
import { parseTopicList } from "../../lib/api";
import { MAX_RING_SOUND_BYTES, isWavFile } from "../../lib/ring-sound";

export type ConfigFormState = {
  wifiSsid: string;
  wifiPassword: string;
  mqttHost: string;
  mqttPort: number | string | null | undefined;
  mqttClientId: string;
  mqttUsername: string;
  mqttPassword: string;
  mqttTlsEnabled: boolean;
  mqttTlsValidateCertificate: boolean;
  mqttTlsCaFile: string;
  mqttTlsCertFile: string;
  mqttTlsKeyFile: string;
  ringTopic: string;
  mqttTopics: string;
  notificationSuccessSoundPath: string;
  notificationFailureSoundPath: string;
  volumeRing: number | string | null | undefined;
  volumeNotifications: number | string | null | undefined;
};

export function wifiPasswordHint(wifiPasswordSet: boolean | undefined): string {
  return wifiPasswordSet
    ? "Wi-Fi password is set. Leave blank to keep it unchanged."
    : "No saved Wi-Fi password yet. Enter one before saving.";
}

export function isSaveDisabled(
  isSaving: boolean,
  configHydrated: boolean,
  isDirty = true,
  applyFailed = false,
): boolean {
  return isSaving || !configHydrated || (!isDirty && !applyFailed);
}

export function hasUnsavedChanges(
  current: ConfigFormState,
  saved: ConfigFormState | null,
): boolean {
  if (!saved) {
    return false;
  }
  return (
    current.wifiSsid !== saved.wifiSsid ||
    current.wifiPassword !== saved.wifiPassword ||
    current.mqttHost !== saved.mqttHost ||
    String(current.mqttPort ?? "") !== String(saved.mqttPort ?? "") ||
    current.mqttClientId !== saved.mqttClientId ||
    current.mqttUsername !== saved.mqttUsername ||
    current.mqttPassword !== saved.mqttPassword ||
    current.mqttTlsEnabled !== saved.mqttTlsEnabled ||
    current.mqttTlsValidateCertificate !== saved.mqttTlsValidateCertificate ||
    current.mqttTlsCaFile !== saved.mqttTlsCaFile ||
    current.mqttTlsCertFile !== saved.mqttTlsCertFile ||
    current.mqttTlsKeyFile !== saved.mqttTlsKeyFile ||
    current.ringTopic !== saved.ringTopic ||
    current.mqttTopics !== saved.mqttTopics ||
    current.notificationSuccessSoundPath !==
      saved.notificationSuccessSoundPath ||
    current.notificationFailureSoundPath !==
      saved.notificationFailureSoundPath ||
    String(current.volumeRing ?? "") !== String(saved.volumeRing ?? "") ||
    String(current.volumeNotifications ?? "") !==
      String(saved.volumeNotifications ?? "")
  );
}

function hasNewline(value: string): boolean {
  return /[\r\n]/.test(value);
}

function hasWhitespace(value: string): boolean {
  return /\s/.test(value);
}

function parseStrictInt(
  value: number | string | null | undefined,
): number | null {
  if (value == null) {
    return null;
  }
  if (typeof value === "number") {
    return Number.isInteger(value) ? value : null;
  }
  const trimmed = value.trim();
  if (!/^-?\d+$/.test(trimmed)) {
    return null;
  }
  const parsed = Number(trimmed);
  return Number.isSafeInteger(parsed) ? parsed : null;
}

export function validateConfigForm(
  state: ConfigFormState,
  options: { wifiPasswordSet: boolean },
): Record<string, string> {
  const errors: Record<string, string> = {};

  const wifiSsid = state.wifiSsid.trim();
  if (!wifiSsid) {
    errors.wifi_ssid = "SSID is required.";
  } else if (hasNewline(wifiSsid)) {
    errors.wifi_ssid = "SSID must not contain newlines.";
  } else if (wifiSsid.length > 32) {
    errors.wifi_ssid = "SSID must be 32 characters or fewer.";
  }

  if (!options.wifiPasswordSet && state.wifiPassword.length === 0) {
    errors.wifi_password = "Wi-Fi password is required when none is saved.";
  } else if (state.wifiPassword.length > 0) {
    if (hasNewline(state.wifiPassword)) {
      errors.wifi_password = "Wi-Fi password must not contain newlines.";
    } else if (
      state.wifiPassword.length < 8 ||
      state.wifiPassword.length > 63
    ) {
      errors.wifi_password = "Wi-Fi password must be 8 to 63 characters.";
    }
  }

  const mqttHost = state.mqttHost.trim();
  if (!mqttHost) {
    errors.mqtt_host = "MQTT host is required.";
  } else if (hasWhitespace(mqttHost)) {
    errors.mqtt_host = "MQTT host must not contain spaces.";
  } else if (mqttHost.length > 256) {
    errors.mqtt_host = "MQTT host must be 256 characters or fewer.";
  }

  const port = parseStrictInt(state.mqttPort);
  if (
    port === null ||
    port < CORE_CONFIG_INT_BOUNDS.mqtt_port.min ||
    port > CORE_CONFIG_INT_BOUNDS.mqtt_port.max
  ) {
    errors.mqtt_port = `Port must be an integer between ${CORE_CONFIG_INT_BOUNDS.mqtt_port.min} and ${CORE_CONFIG_INT_BOUNDS.mqtt_port.max}.`;
  }

  const mqttClientId = state.mqttClientId.trim();
  if (!mqttClientId) {
    errors.mqtt_client_id = "Client ID is required.";
  } else if (hasNewline(mqttClientId)) {
    errors.mqtt_client_id = "Client ID must not contain newlines.";
  } else if (mqttClientId.length > 128) {
    errors.mqtt_client_id = "Client ID must be 128 characters or fewer.";
  }

  const mqttUsername = state.mqttUsername.trim();
  if (hasNewline(mqttUsername)) {
    errors.mqtt_username = "Username must not contain newlines.";
  } else if (mqttUsername.length > 128) {
    errors.mqtt_username = "Username must be 128 characters or fewer.";
  }

  if (state.mqttPassword.length > 0) {
    if (!mqttUsername) {
      errors.mqtt_password = "MQTT password requires a username.";
    } else if (hasNewline(state.mqttPassword)) {
      errors.mqtt_password = "MQTT password must not contain newlines.";
    } else if (state.mqttPassword.length > 256) {
      errors.mqtt_password = "MQTT password must be 256 characters or fewer.";
    }
  }

  const caFile = state.mqttTlsCaFile.trim();
  if (hasNewline(caFile)) {
    errors.mqtt_tls_ca_file = "CA file path must not contain newlines.";
  } else if (caFile.length > 256) {
    errors.mqtt_tls_ca_file = "CA file path must be 256 characters or fewer.";
  }

  const certFile = state.mqttTlsCertFile.trim();
  const keyFile = state.mqttTlsKeyFile.trim();
  if (hasNewline(certFile)) {
    errors.mqtt_tls_cert_file = "Client cert path must not contain newlines.";
  } else if (certFile.length > 256) {
    errors.mqtt_tls_cert_file =
      "Client cert path must be 256 characters or fewer.";
  }

  if (hasNewline(keyFile)) {
    errors.mqtt_tls_key_file = "Client key path must not contain newlines.";
  } else if (keyFile.length > 256) {
    errors.mqtt_tls_key_file =
      "Client key path must be 256 characters or fewer.";
  }

  if (Boolean(certFile) !== Boolean(keyFile)) {
    if (!certFile) {
      errors.mqtt_tls_cert_file = "Client cert and key files must both be set.";
    }
    if (!keyFile) {
      errors.mqtt_tls_key_file = "Client cert and key files must both be set.";
    }
  }

  const ringTopic = state.ringTopic.trim();
  if (!ringTopic) {
    errors.ring_topic = "Ring topic is required.";
  } else if (hasWhitespace(ringTopic)) {
    errors.ring_topic = "Ring topic must not contain spaces.";
  } else if (ringTopic.length > 256) {
    errors.ring_topic = "Ring topic must be 256 characters or fewer.";
  }

  const topics = parseTopicList(state.mqttTopics);
  if (topics.length === 0) {
    errors.mqtt_topics = "Enter at least one subscribe topic.";
  } else if (topics.some((topic) => hasWhitespace(topic))) {
    errors.mqtt_topics = "Subscribe topics must not contain spaces.";
  }

  const volumeRing = parseStrictInt(state.volumeRing);
  if (
    volumeRing === null ||
    volumeRing < CORE_CONFIG_INT_BOUNDS.volume_ring.min ||
    volumeRing > CORE_CONFIG_INT_BOUNDS.volume_ring.max
  ) {
    errors.volume_ring = `Ring volume must be an integer between ${CORE_CONFIG_INT_BOUNDS.volume_ring.min} and ${CORE_CONFIG_INT_BOUNDS.volume_ring.max}.`;
  }

  const volumeNotifications = parseStrictInt(state.volumeNotifications);
  if (
    volumeNotifications === null ||
    volumeNotifications < CORE_CONFIG_INT_BOUNDS.volume_notifications.min ||
    volumeNotifications > CORE_CONFIG_INT_BOUNDS.volume_notifications.max
  ) {
    errors.volume_notifications = `Notifications volume must be an integer between ${CORE_CONFIG_INT_BOUNDS.volume_notifications.min} and ${CORE_CONFIG_INT_BOUNDS.volume_notifications.max}.`;
  }

  if (state.notificationSuccessSoundPath.length > 0) {
    const trimmed = state.notificationSuccessSoundPath.trim();
    if (!trimmed) {
      errors.notification_success_sound_path =
        "Success sound path must not be blank spaces.";
    } else if (hasNewline(trimmed)) {
      errors.notification_success_sound_path =
        "Success sound path must not contain newlines.";
    } else if (trimmed.length > 256) {
      errors.notification_success_sound_path =
        "Success sound path must be 256 characters or fewer.";
    }
  }

  if (state.notificationFailureSoundPath.length > 0) {
    const trimmed = state.notificationFailureSoundPath.trim();
    if (!trimmed) {
      errors.notification_failure_sound_path =
        "Failure sound path must not be blank spaces.";
    } else if (hasNewline(trimmed)) {
      errors.notification_failure_sound_path =
        "Failure sound path must not contain newlines.";
    } else if (trimmed.length > 256) {
      errors.notification_failure_sound_path =
        "Failure sound path must be 256 characters or fewer.";
    }
  }

  return errors;
}

export function requireUploadableWav(file: File | null): File {
  if (!file) {
    throw new Error("Choose a .wav file to upload.");
  }
  if (!isWavFile(file)) {
    throw new Error("Please select a .wav file.");
  }
  if (file.size > MAX_RING_SOUND_BYTES) {
    throw new Error("File must be <= 2MB.");
  }
  return file;
}
