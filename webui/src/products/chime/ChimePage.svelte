<script lang="ts">
  import { onMount, tick } from "svelte";
  import MessageBanner from "../../components/MessageBanner.svelte";
  import { CORE_CONFIG_DEFAULTS } from "../../generated/config_schema";
  import {
    errorMessage,
    getCoreConfig,
    getObservedTopics,
    getRingSounds,
    parseTopicList,
    saveCoreConfig,
    scanWifi,
    selectRingSound,
    sleep,
    uploadRingSound,
    waitForApplyCompletion,
    type WifiNetwork,
  } from "../../lib/api";
  import { buildUploadSoundName } from "../../lib/ring-sound";
  import {
    hasUnsavedChanges,
    isSaveDisabled,
    requireUploadableWav,
    validateConfigForm,
    type ConfigFormState,
  } from "./actions";
  import MqttCard from "./MqttCard.svelte";
  import NotificationsCard from "./NotificationsCard.svelte";
  import RingSoundCard from "./RingSoundCard.svelte";
  import VolumeCard from "./VolumeCard.svelte";
  import WifiCard from "./WifiCard.svelte";

  export let messageText: string;
  export let messageIsError: boolean;
  export let setMessage: (text: string, isError?: boolean) => void;
  export let onLoadFailed: (error: unknown) => void;
  export let loadRetryDelayMs = 800;
  export let maxLoadRetries = 3;

  let wifiSsid = CORE_CONFIG_DEFAULTS.wifi_ssid;
  let wifiPassword = "";
  let wifiPasswordSet = false;
  let mqttHost = CORE_CONFIG_DEFAULTS.mqtt_host;
  let mqttPort: ConfigFormState["mqttPort"] = CORE_CONFIG_DEFAULTS.mqtt_port;
  let mqttClientId = CORE_CONFIG_DEFAULTS.mqtt_client_id;
  let mqttUsername = CORE_CONFIG_DEFAULTS.mqtt_username;
  let mqttPassword = "";
  let mqttPasswordSet = false;
  let mqttTlsEnabled = CORE_CONFIG_DEFAULTS.mqtt_tls_enabled;
  let mqttTlsValidateCertificate =
    CORE_CONFIG_DEFAULTS.mqtt_tls_validate_certificate;
  let mqttTlsCaFile = CORE_CONFIG_DEFAULTS.mqtt_tls_ca_file;
  let mqttTlsCertFile = CORE_CONFIG_DEFAULTS.mqtt_tls_cert_file;
  let mqttTlsKeyFile = CORE_CONFIG_DEFAULTS.mqtt_tls_key_file;
  let ringTopic = CORE_CONFIG_DEFAULTS.ring_topic;
  let notificationSuccessSoundPath =
    CORE_CONFIG_DEFAULTS.notification_success_sound_path ?? "";
  let notificationFailureSoundPath =
    CORE_CONFIG_DEFAULTS.notification_failure_sound_path ?? "";
  let volumeRing: ConfigFormState["volumeRing"] = CORE_CONFIG_DEFAULTS.volume_ring;
  let volumeNotifications: ConfigFormState["volumeNotifications"] =
    CORE_CONFIG_DEFAULTS.volume_notifications;
  let mqttTopics = "";

  let observedTopics: string[] = [];
  let ringSounds: string[] = [];
  let activeRingSound = "";
  let selectedRingSound = "";
  let scanResults: WifiNetwork[] = [];

  let isSaving = false;
  let isScanning = false;
  let isUploadingRingSound = false;
  let isActivatingSound = false;
  let isRefreshingSounds = false;
  let isRefreshingTopics = false;
  let isFetchingConfig = false;
  let isLoadingLoopActive = false;

  let configHydrated = false;
  let loadFailed = false;
  let applyFailed = false;
  let saveFailure: "save" | "apply" | null = null;
  let savedSnapshot: ConfigFormState | null = null;
  let fieldErrors: Record<string, string> = {};

  let applyAbort: AbortController | undefined;
  let retryDelayAbort: AbortController | undefined;
  let configForm: HTMLFormElement;

  $: currentFormState = {
    wifiSsid,
    wifiPassword,
    mqttHost,
    mqttPort,
    mqttClientId,
    mqttUsername,
    mqttPassword,
    mqttTlsEnabled,
    mqttTlsValidateCertificate,
    mqttTlsCaFile,
    mqttTlsCertFile,
    mqttTlsKeyFile,
    ringTopic,
    mqttTopics,
    notificationSuccessSoundPath,
    notificationFailureSoundPath,
    volumeRing,
    volumeNotifications,
  } satisfies ConfigFormState;

  $: isDirty =
    configHydrated && hasUnsavedChanges(currentFormState, savedSnapshot);

  $: formDisabled = !configHydrated || isSaving;

  $: showSaveFailure = configHydrated && !isSaving && saveFailure !== null;

  function requestInit(): RequestInit {
    return { signal: applyAbort?.signal };
  }

  function snapshotCurrentForm(): ConfigFormState {
    return {
      wifiSsid,
      wifiPassword: "",
      mqttHost,
      mqttPort,
      mqttClientId,
      mqttUsername,
      mqttPassword: "",
      mqttTlsEnabled,
      mqttTlsValidateCertificate,
      mqttTlsCaFile,
      mqttTlsCertFile,
      mqttTlsKeyFile,
      ringTopic,
      mqttTopics,
      notificationSuccessSoundPath,
      notificationFailureSoundPath,
      volumeRing,
      volumeNotifications,
    };
  }

  function discardChanges(): void {
    if (!savedSnapshot) {
      return;
    }
    wifiSsid = savedSnapshot.wifiSsid;
    wifiPassword = "";
    mqttHost = savedSnapshot.mqttHost;
    mqttPort = savedSnapshot.mqttPort;
    mqttClientId = savedSnapshot.mqttClientId;
    mqttUsername = savedSnapshot.mqttUsername;
    mqttPassword = "";
    mqttTlsEnabled = savedSnapshot.mqttTlsEnabled;
    mqttTlsValidateCertificate = savedSnapshot.mqttTlsValidateCertificate;
    mqttTlsCaFile = savedSnapshot.mqttTlsCaFile;
    mqttTlsCertFile = savedSnapshot.mqttTlsCertFile;
    mqttTlsKeyFile = savedSnapshot.mqttTlsKeyFile;
    ringTopic = savedSnapshot.ringTopic;
    mqttTopics = savedSnapshot.mqttTopics;
    notificationSuccessSoundPath = savedSnapshot.notificationSuccessSoundPath;
    notificationFailureSoundPath = savedSnapshot.notificationFailureSoundPath;
    volumeRing = savedSnapshot.volumeRing;
    volumeNotifications = savedSnapshot.volumeNotifications;
    fieldErrors = {};
    saveFailure = null;
    if (messageIsError) {
      setMessage("", false);
    }
  }

  async function runAction(action: () => Promise<void>): Promise<boolean> {
    try {
      await action();
      return true;
    } catch (error) {
      if (error instanceof Error && error.name === "AbortError") {
        return false;
      }
      setMessage(errorMessage(error), true);
      return false;
    }
  }

  async function loadConfig(): Promise<void> {
    isFetchingConfig = true;
    try {
      const data = await getCoreConfig(requestInit());

      wifiSsid = data.wifi_ssid ?? CORE_CONFIG_DEFAULTS.wifi_ssid;
      wifiPassword = "";
      wifiPasswordSet = data.wifi_password_set ?? false;
      mqttHost = data.mqtt_host ?? CORE_CONFIG_DEFAULTS.mqtt_host;
      mqttPort = data.mqtt_port ?? CORE_CONFIG_DEFAULTS.mqtt_port;
      mqttClientId = data.mqtt_client_id ?? CORE_CONFIG_DEFAULTS.mqtt_client_id;
      mqttUsername = data.mqtt_username ?? CORE_CONFIG_DEFAULTS.mqtt_username;
      mqttPassword = "";
      mqttPasswordSet = data.mqtt_password_set ?? false;
      mqttTlsEnabled =
        data.mqtt_tls_enabled ?? CORE_CONFIG_DEFAULTS.mqtt_tls_enabled;
      mqttTlsValidateCertificate =
        data.mqtt_tls_validate_certificate ??
        CORE_CONFIG_DEFAULTS.mqtt_tls_validate_certificate;
      mqttTlsCaFile =
        data.mqtt_tls_ca_file ?? CORE_CONFIG_DEFAULTS.mqtt_tls_ca_file;
      mqttTlsCertFile =
        data.mqtt_tls_cert_file ?? CORE_CONFIG_DEFAULTS.mqtt_tls_cert_file;
      mqttTlsKeyFile =
        data.mqtt_tls_key_file ?? CORE_CONFIG_DEFAULTS.mqtt_tls_key_file;
      ringTopic = data.ring_topic ?? CORE_CONFIG_DEFAULTS.ring_topic;
      notificationSuccessSoundPath =
        data.notification_success_sound_path ??
        CORE_CONFIG_DEFAULTS.notification_success_sound_path ??
        "";
      notificationFailureSoundPath =
        data.notification_failure_sound_path ??
        CORE_CONFIG_DEFAULTS.notification_failure_sound_path ??
        "";
      volumeRing = data.volume_ring ?? CORE_CONFIG_DEFAULTS.volume_ring;
      volumeNotifications =
        data.volume_notifications ?? CORE_CONFIG_DEFAULTS.volume_notifications;
      mqttTopics = (data.mqtt_topics ?? []).join(",");
      fieldErrors = {};
      savedSnapshot = snapshotCurrentForm();
    } finally {
      isFetchingConfig = false;
    }
  }

  async function loadRingSoundState(preserveSelection = false): Promise<void> {
    const data = await getRingSounds(requestInit());
    ringSounds = data.sounds ?? [];
    activeRingSound = data.selected_sound ?? "";
    if (!preserveSelection || !ringSounds.includes(selectedRingSound)) {
      selectedRingSound = activeRingSound;
    }
  }

  async function loadObservedTopicState(): Promise<void> {
    observedTopics = await getObservedTopics(requestInit());
  }

  async function loadAuxiliaryState(): Promise<void> {
    const results = await Promise.allSettled([
      loadObservedTopicState(),
      loadRingSoundState(),
    ]);
    for (const result of results) {
      if (result.status === "rejected") {
        const reason = result.reason;
        if (reason instanceof Error && reason.name === "AbortError") {
          continue;
        }
        onLoadFailed(reason);
      }
    }
  }

  async function loadConsole(): Promise<void> {
    await loadConfig();
    configHydrated = true;
    loadFailed = false;
    await loadAuxiliaryState();
  }

  function retryLoad(): void {
    if (retryDelayAbort) {
      retryDelayAbort.abort();
      return;
    }
    if (!isLoadingLoopActive && !configHydrated) {
      void loadConsoleUntilHydrated();
    }
  }

  async function waitForRetryDelay(delayMs: number): Promise<void> {
    const controller = new AbortController();
    retryDelayAbort = controller;
    try {
      await sleep(delayMs, controller.signal);
    } catch (error) {
      if (error instanceof Error && error.name === "AbortError") {
        if (applyAbort?.signal.aborted) {
          throw error;
        }
        return;
      }
      throw error;
    } finally {
      if (retryDelayAbort === controller) {
        retryDelayAbort = undefined;
      }
    }
  }

  async function loadConsoleUntilHydrated(): Promise<void> {
    if (isLoadingLoopActive) {
      return;
    }
    isLoadingLoopActive = true;
    let attempt = 0;

    try {
      while (!configHydrated) {
        if (applyAbort?.signal.aborted) {
          return;
        }
        try {
          loadFailed = false;
          await loadConsole();
          return;
        } catch (error) {
          if (error instanceof Error && error.name === "AbortError") {
            return;
          }
          onLoadFailed(error);
          if (configHydrated) {
            return;
          }
          loadFailed = true;
          if (attempt >= maxLoadRetries) {
            return;
          }
          const backoffMs = loadRetryDelayMs * 2 ** attempt;
          attempt += 1;
          await waitForRetryDelay(backoffMs);
        }
      }
    } finally {
      isLoadingLoopActive = false;
    }
  }

  async function scanNetworks(): Promise<void> {
    isScanning = true;
    try {
      scanResults = await scanWifi(requestInit());
      if (scanResults.length === 0) {
        setMessage("No networks found.", false);
      }
    } finally {
      isScanning = false;
    }
  }

  async function refreshObservedTopics(): Promise<void> {
    isRefreshingTopics = true;
    try {
      await loadObservedTopicState();
      setMessage("Observed topics refreshed.", false);
    } finally {
      isRefreshingTopics = false;
    }
  }

  async function refreshRingSounds(): Promise<void> {
    isRefreshingSounds = true;
    try {
      await loadRingSoundState(true);
      setMessage("Ring sounds refreshed.", false);
    } finally {
      isRefreshingSounds = false;
    }
  }

  async function uploadSelectedSound(file: File): Promise<void> {
    const uploadFile = requireUploadableWav(file);
    const uploadName = buildUploadSoundName(uploadFile.name);
    isUploadingRingSound = true;
    try {
      await uploadRingSound(
        uploadName,
        await uploadFile.arrayBuffer(),
        requestInit(),
      );
      await loadRingSoundState(true);
      selectedRingSound = uploadName;
      setMessage(`Uploaded ${uploadName}. Activate it below to use it.`, false);
    } finally {
      isUploadingRingSound = false;
    }
  }

  async function activateSelectedSound(): Promise<void> {
    if (!selectedRingSound) {
      throw new Error("Select a ring sound to activate.");
    }
    isActivatingSound = true;
    try {
      const data = await selectRingSound(selectedRingSound, requestInit());
      activeRingSound = data.selected ?? selectedRingSound;
      if (data.selection_persisted === false) {
        setMessage(
          "Ring sound activated, but selected-sound metadata could not be persisted.",
          true,
        );
        return;
      }
      setMessage(
        "Ring sound updated. New rings use this sound immediately.",
        false,
      );
    } finally {
      isActivatingSound = false;
    }
  }

  async function focusFirstInvalidField(): Promise<void> {
    await tick();
    const field = configForm.querySelector<HTMLElement>(
      '[aria-invalid="true"]',
    );
    if (!field) {
      return;
    }
    field.scrollIntoView({ block: "center" });
    field.focus({ preventScroll: true });
  }

  async function saveConfig(): Promise<void> {
    if (isSaveDisabled(isSaving, configHydrated, isDirty, applyFailed)) {
      return;
    }

    saveFailure = null;
    const errors = validateConfigForm(currentFormState, { wifiPasswordSet });
    fieldErrors = errors;
    const errorMessages = Object.values(errors);
    if (errorMessages.length > 0) {
      setMessage(errorMessages[0], true);
      await focusFirstInvalidField();
      return;
    }

    isSaving = true;
    setMessage("Saving and applying changes…", false);

    const submittedWifiPassword = wifiPassword.length > 0;
    const submittedMqttPassword = mqttPassword.length > 0;
    const trimmedWifiSsid = wifiSsid.trim();
    const trimmedMqttHost = mqttHost.trim();
    const parsedMqttPort = Number(mqttPort);
    const trimmedMqttClientId = mqttClientId.trim();
    const trimmedMqttUsername = mqttUsername.trim();
    const trimmedCaFile = mqttTlsCaFile.trim();
    const trimmedCertFile = mqttTlsCertFile.trim();
    const trimmedKeyFile = mqttTlsKeyFile.trim();
    const parsedTopics = parseTopicList(mqttTopics);
    const trimmedRingTopic = ringTopic.trim();
    const trimmedSuccessPath = notificationSuccessSoundPath.trim();
    const trimmedFailurePath = notificationFailureSoundPath.trim();
    const parsedVolumeRing = Number(volumeRing);
    const parsedVolumeNotifications = Number(volumeNotifications);
    let phase: "save" | "apply" = "save";

    try {
      const data = await saveCoreConfig(
        {
          wifi_ssid: trimmedWifiSsid,
          wifi_password: wifiPassword,
          mqtt_host: trimmedMqttHost,
          mqtt_port: parsedMqttPort,
          mqtt_client_id: trimmedMqttClientId,
          mqtt_username: trimmedMqttUsername,
          mqtt_password: mqttPassword,
          mqtt_tls_enabled: mqttTlsEnabled,
          mqtt_tls_validate_certificate: mqttTlsValidateCertificate,
          mqtt_tls_ca_file: trimmedCaFile,
          mqtt_tls_cert_file: trimmedCertFile,
          mqtt_tls_key_file: trimmedKeyFile,
          mqtt_topics: parsedTopics,
          ring_topic: trimmedRingTopic,
          notification_success_sound_path: trimmedSuccessPath,
          notification_failure_sound_path: trimmedFailurePath,
          volume_ring: parsedVolumeRing,
          volume_notifications: parsedVolumeNotifications,
        },
        requestInit(),
      );

      wifiSsid = trimmedWifiSsid;
      wifiPassword = "";
      wifiPasswordSet =
        data.wifi_password_set ?? (wifiPasswordSet || submittedWifiPassword);
      mqttHost = trimmedMqttHost;
      mqttPort = parsedMqttPort;
      mqttClientId = trimmedMqttClientId;
      mqttUsername = trimmedMqttUsername;
      mqttPassword = "";
      mqttPasswordSet =
        data.mqtt_password_set ?? (mqttPasswordSet || submittedMqttPassword);
      mqttTlsCaFile = trimmedCaFile;
      mqttTlsCertFile = trimmedCertFile;
      mqttTlsKeyFile = trimmedKeyFile;
      mqttTopics = parsedTopics.join(",");
      ringTopic = trimmedRingTopic;
      notificationSuccessSoundPath = trimmedSuccessPath;
      notificationFailureSoundPath = trimmedFailurePath;
      volumeRing = parsedVolumeRing;
      volumeNotifications = parsedVolumeNotifications;
      fieldErrors = {};
      savedSnapshot = snapshotCurrentForm();

      const apply = data.apply;
      if (!apply || apply.state === "succeeded") {
        applyFailed = false;
        setMessage("Saved and applied.", false);
        return;
      }

      applyFailed = true;
      phase = "apply";
      const outcome = await waitForApplyCompletion(apply.job_id, {
        signal: applyAbort?.signal,
      });
      applyFailed = false;
      setMessage(
        outcome === "succeeded"
          ? "Saved and applied."
          : "Saved. Apply status unknown, reload to confirm.",
        false,
      );
    } catch (error) {
      if (error instanceof Error && error.name === "AbortError") {
        return;
      }
      saveFailure = phase;
      throw error;
    } finally {
      isSaving = false;
    }
  }

  function handleBeforeUnload(event: BeforeUnloadEvent): void {
    if (!isDirty) {
      return;
    }
    event.preventDefault();
    event.returnValue = "";
  }

  onMount(() => {
    applyAbort = new AbortController();
    window.addEventListener("beforeunload", handleBeforeUnload);
    void loadConsoleUntilHydrated();
    return () => {
      window.removeEventListener("beforeunload", handleBeforeUnload);
      applyAbort?.abort();
      retryDelayAbort?.abort();
    };
  });
</script>

{#if messageText || (loadFailed && !configHydrated)}
  <div class="status-region">
    <MessageBanner
      text={messageText}
      isError={messageIsError}
      showSpinner={isSaving}
    />
    {#if loadFailed && !configHydrated}
      <div class="retry-row">
        <button
          class="secondary"
          type="button"
          disabled={isFetchingConfig}
          on:click={retryLoad}
        >
          Retry
        </button>
      </div>
    {/if}
  </div>
{/if}

<form
  bind:this={configForm}
  class="config-form"
  novalidate
  on:submit|preventDefault={() => {
    void runAction(saveConfig);
  }}
>
  <WifiCard
    bind:wifiSsid
    bind:wifiPassword
    {wifiPasswordSet}
    disabled={formDisabled}
    {isScanning}
    {scanResults}
    {fieldErrors}
    onScan={async () => {
      await runAction(scanNetworks);
    }}
  />

  <MqttCard
    bind:mqttHost
    bind:mqttPort
    bind:mqttClientId
    bind:mqttUsername
    bind:mqttPassword
    {mqttPasswordSet}
    bind:mqttTlsEnabled
    bind:mqttTlsValidateCertificate
    bind:mqttTlsCaFile
    bind:mqttTlsCertFile
    bind:mqttTlsKeyFile
    bind:ringTopic
    bind:mqttTopics
    {observedTopics}
    disabled={formDisabled}
    {isRefreshingTopics}
    {fieldErrors}
    onRefreshTopics={async () => {
      await runAction(refreshObservedTopics);
    }}
  />

  <VolumeCard
    bind:volumeRing
    bind:volumeNotifications
    disabled={formDisabled}
    {fieldErrors}
  />

  <NotificationsCard
    bind:notificationSuccessSoundPath
    bind:notificationFailureSoundPath
    disabled={formDisabled}
    {fieldErrors}
  />

  <div class="save-bar" class:dirty={isDirty}>
    <div class="save-bar-status" class:error={showSaveFailure}>
      {#if isSaving}
        <span class="spinner" aria-hidden="true"></span>
        <span>Saving and applying changes…</span>
      {:else if !configHydrated}
        <span class="status-text">
          {loadFailed ? "Configuration unavailable" : "Loading configuration…"}
        </span>
      {:else if showSaveFailure}
        <span class="dirty-dot" aria-hidden="true"></span>
        <span>{saveFailure === "apply" ? "Apply failed" : "Save failed"}</span>
      {:else if isDirty}
        <span class="dirty-dot" aria-hidden="true"></span>
        <span>Unsaved changes</span>
      {:else if applyFailed}
        <span class="dirty-dot" aria-hidden="true"></span>
        <span>Apply did not complete</span>
      {:else}
        <span class="status-text">All changes saved</span>
      {/if}
    </div>
    <div class="save-bar-actions">
      <button
        class="secondary"
        type="button"
        disabled={!isDirty || isSaving}
        on:click={discardChanges}
      >
        Discard
      </button>
      <button
        type="submit"
        disabled={isSaveDisabled(isSaving, configHydrated, isDirty, applyFailed)}
      >
        {#if isSaving}
          <span class="btn-spinner" aria-hidden="true"></span>
          Applying…
        {:else if !isDirty && applyFailed}
          Retry Apply
        {:else}
          Save &amp; Apply
        {/if}
      </button>
    </div>
  </div>
</form>

<RingSoundCard
  {ringSounds}
  {activeRingSound}
  bind:selectedRingSound
  {isUploadingRingSound}
  {isActivatingSound}
  {isRefreshingSounds}
  onUpload={(file) => runAction(() => uploadSelectedSound(file))}
  onActivate={async () => {
    await runAction(activateSelectedSound);
  }}
  onRefresh={async () => {
    await runAction(refreshRingSounds);
  }}
/>
