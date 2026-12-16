<script lang="ts">
  import {
    CORE_CONFIG_DEFAULTS,
    CORE_CONFIG_INT_BOUNDS,
  } from "../../generated/config_schema";

  export let mqttHost: string;
  export let mqttPort: number | string | null | undefined;
  export let mqttClientId: string;
  export let mqttUsername: string;
  export let mqttPassword: string;
  export let mqttPasswordSet: boolean;
  export let mqttTlsEnabled: boolean;
  export let mqttTlsValidateCertificate: boolean;
  export let mqttTlsCaFile: string;
  export let mqttTlsCertFile: string;
  export let mqttTlsKeyFile: string;
  export let ringTopic: string;
  export let mqttTopics: string;
  export let observedTopics: string[];
  export let disabled: boolean;
  export let isRefreshingTopics: boolean;
  export let fieldErrors: Record<string, string> = {};
  export let onRefreshTopics: () => Promise<void>;

  $: showTlsDetails =
    mqttTlsEnabled ||
    Boolean(fieldErrors.mqtt_tls_ca_file) ||
    Boolean(fieldErrors.mqtt_tls_cert_file) ||
    Boolean(fieldErrors.mqtt_tls_key_file);
</script>

<section class="card">
  <div class="card-header">
    <h2>MQTT</h2>
  </div>

  <div class="row">
    <div class="field">
      <label for="mqtt_host">Host</label>
      <input
        id="mqtt_host"
        bind:value={mqttHost}
        placeholder="broker.local"
        {disabled}
        aria-invalid={Boolean(fieldErrors.mqtt_host)}
      />
      {#if fieldErrors.mqtt_host}
        <p class="field-error" role="alert">{fieldErrors.mqtt_host}</p>
      {/if}
    </div>
    <div class="field">
      <label for="mqtt_port">Port</label>
      <input
        id="mqtt_port"
        type="number"
        min={CORE_CONFIG_INT_BOUNDS.mqtt_port.min}
        max={CORE_CONFIG_INT_BOUNDS.mqtt_port.max}
        step="1"
        bind:value={mqttPort}
        {disabled}
        aria-invalid={Boolean(fieldErrors.mqtt_port)}
      />
      {#if fieldErrors.mqtt_port}
        <p class="field-error" role="alert">{fieldErrors.mqtt_port}</p>
      {/if}
    </div>
  </div>

  <div class="row">
    <div class="field">
      <label for="mqtt_client_id">Client ID</label>
      <input
        id="mqtt_client_id"
        bind:value={mqttClientId}
        maxlength="128"
        {disabled}
        aria-invalid={Boolean(fieldErrors.mqtt_client_id)}
      />
      {#if fieldErrors.mqtt_client_id}
        <p class="field-error" role="alert">{fieldErrors.mqtt_client_id}</p>
      {/if}
    </div>
    <div class="field">
      <label for="mqtt_username">Username</label>
      <input
        id="mqtt_username"
        bind:value={mqttUsername}
        maxlength="128"
        placeholder="Optional"
        {disabled}
        aria-invalid={Boolean(fieldErrors.mqtt_username)}
      />
      {#if fieldErrors.mqtt_username}
        <p class="field-error" role="alert">{fieldErrors.mqtt_username}</p>
      {/if}
    </div>
  </div>

  <div class="row">
    <div class="field">
      <label for="mqtt_password">Password</label>
      <input
        id="mqtt_password"
        type="password"
        autocomplete="new-password"
        bind:value={mqttPassword}
        placeholder="Leave blank to keep current"
        {disabled}
        aria-invalid={Boolean(fieldErrors.mqtt_password)}
      />
      {#if fieldErrors.mqtt_password}
        <p class="field-error" role="alert">{fieldErrors.mqtt_password}</p>
      {/if}
      <p class="hint">
        {mqttPasswordSet
          ? "MQTT password is set. Leave blank to keep it unchanged."
          : "No MQTT password saved yet."}
      </p>
    </div>
    <div class="field">
      <label for="ring_topic">Ring Topic</label>
      <input
        id="ring_topic"
        bind:value={ringTopic}
        list="observed_topics"
        placeholder={CORE_CONFIG_DEFAULTS.ring_topic}
        {disabled}
        aria-invalid={Boolean(fieldErrors.ring_topic)}
      />
      <datalist id="observed_topics">
        {#each observedTopics as topic}
          <option value={topic}></option>
        {/each}
      </datalist>
      {#if fieldErrors.ring_topic}
        <p class="field-error" role="alert">{fieldErrors.ring_topic}</p>
      {/if}
      {#if observedTopics.length > 0}
        <div class="topic-pills" role="group" aria-label="Observed MQTT topics">
          {#each observedTopics as topic}
            <button
              type="button"
              class="topic-pill"
              class:active={ringTopic === topic}
              aria-pressed={ringTopic === topic}
              {disabled}
              on:click={() => {
                ringTopic = topic;
              }}
            >
              {topic}
            </button>
          {/each}
        </div>
      {/if}
    </div>
  </div>

  <div class="button-row">
    <button
      class="secondary"
      type="button"
      disabled={disabled || isRefreshingTopics}
      on:click={onRefreshTopics}
    >
      {#if isRefreshingTopics}
        <span class="btn-spinner" aria-hidden="true"></span>
        Refreshing…
      {:else}
        Refresh Observed Topics
      {/if}
    </button>
  </div>
  <p class="hint">Pick an observed topic above or enter a topic manually.</p>

  <div class="field field-spaced">
    <label for="mqtt_topics">Subscribe Topics (comma-separated)</label>
    <input
      id="mqtt_topics"
      bind:value={mqttTopics}
      placeholder="ring/+/pressed/#,ring/+/status"
      {disabled}
      aria-invalid={Boolean(fieldErrors.mqtt_topics)}
    />
    {#if fieldErrors.mqtt_topics}
      <p class="field-error" role="alert">{fieldErrors.mqtt_topics}</p>
    {/if}
  </div>

  <div class="tls-section">
    <label class="checkbox-row" for="mqtt_tls_enabled">
      <input
        id="mqtt_tls_enabled"
        type="checkbox"
        bind:checked={mqttTlsEnabled}
        {disabled}
      />
      <span>TLS Enabled</span>
    </label>

    {#if showTlsDetails}
      <div class="tls-fields">
        <label class="checkbox-row" for="mqtt_tls_validate_certificate">
          <input
            id="mqtt_tls_validate_certificate"
            type="checkbox"
            bind:checked={mqttTlsValidateCertificate}
            {disabled}
          />
          <span>Validate Certificate</span>
        </label>

        <div class="row">
          <div class="field">
            <label for="mqtt_tls_ca_file">CA File</label>
            <input
              id="mqtt_tls_ca_file"
              bind:value={mqttTlsCaFile}
              placeholder="/etc/ssl/certs/ca.pem"
              {disabled}
              aria-invalid={Boolean(fieldErrors.mqtt_tls_ca_file)}
            />
            {#if fieldErrors.mqtt_tls_ca_file}
              <p class="field-error" role="alert">{fieldErrors.mqtt_tls_ca_file}</p>
            {/if}
          </div>
          <div class="field">
            <label for="mqtt_tls_cert_file">Client Cert File</label>
            <input
              id="mqtt_tls_cert_file"
              bind:value={mqttTlsCertFile}
              placeholder="/etc/chime/client.crt"
              {disabled}
              aria-invalid={Boolean(fieldErrors.mqtt_tls_cert_file)}
            />
            {#if fieldErrors.mqtt_tls_cert_file}
              <p class="field-error" role="alert">{fieldErrors.mqtt_tls_cert_file}</p>
            {/if}
          </div>
        </div>

        <div class="row">
          <div class="field">
            <label for="mqtt_tls_key_file">Client Key File</label>
            <input
              id="mqtt_tls_key_file"
              bind:value={mqttTlsKeyFile}
              placeholder="/etc/chime/client.key"
              {disabled}
              aria-invalid={Boolean(fieldErrors.mqtt_tls_key_file)}
            />
            {#if fieldErrors.mqtt_tls_key_file}
              <p class="field-error" role="alert">{fieldErrors.mqtt_tls_key_file}</p>
            {/if}
          </div>
          <div></div>
        </div>
        <p class="hint">Client cert and key files are optional, but must be provided together.</p>
      </div>
    {/if}
  </div>
</section>
