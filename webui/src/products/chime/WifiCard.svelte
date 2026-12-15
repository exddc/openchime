<script lang="ts">
  import type { WifiNetwork } from "../../lib/api";
  import { wifiPasswordHint } from "./actions";

  export let wifiSsid: string;
  export let wifiPassword: string;
  export let wifiPasswordSet: boolean;
  export let disabled: boolean;
  export let isScanning: boolean;
  export let scanResults: WifiNetwork[];
  export let fieldErrors: Record<string, string> = {};
  export let onScan: () => Promise<void>;

  let selectedScanSsid = "";

  function onScanSelectionChanged(event: Event): void {
    const target = event.currentTarget as HTMLSelectElement;
    selectedScanSsid = target.value;
    if (selectedScanSsid) {
      wifiSsid = selectedScanSsid;
    }
  }
</script>

<section class="card">
  <div class="card-header">
    <h2>Wi-Fi</h2>
  </div>
  <div class="row">
    <div class="field">
      <label for="wifi_ssid">SSID</label>
      <input
        id="wifi_ssid"
        bind:value={wifiSsid}
        maxlength="32"
        placeholder="Network name"
        {disabled}
        aria-invalid={Boolean(fieldErrors.wifi_ssid)}
      />
      {#if fieldErrors.wifi_ssid}
        <p class="field-error" role="alert">{fieldErrors.wifi_ssid}</p>
      {/if}
    </div>
    <div class="field">
      <label for="wifi_password">Password</label>
      <input
        id="wifi_password"
        type="password"
        autocomplete="new-password"
        bind:value={wifiPassword}
        placeholder="Leave blank to keep current"
        {disabled}
        aria-invalid={Boolean(fieldErrors.wifi_password)}
      />
      {#if fieldErrors.wifi_password}
        <p class="field-error" role="alert">{fieldErrors.wifi_password}</p>
      {/if}
      <p class="hint">{wifiPasswordHint(wifiPasswordSet)}</p>
    </div>
  </div>

  <div class="button-row">
    <button
      class="secondary"
      type="button"
      disabled={disabled || isScanning}
      on:click={onScan}
    >
      {#if isScanning}
        <span class="btn-spinner" aria-hidden="true"></span>
        Scanning…
      {:else}
        Scan Networks
      {/if}
    </button>
  </div>

  <div class="field field-spaced">
    <label for="scan_results">Scan Results</label>
    <select
      id="scan_results"
      bind:value={selectedScanSsid}
      disabled={disabled || isScanning}
      on:change={onScanSelectionChanged}
    >
      <option value="">Select SSID</option>
      {#if scanResults.length === 0}
        <option value="" disabled>No scan results yet</option>
      {/if}
      {#each scanResults as network}
        <option value={network.ssid}>
          {network.ssid} ({network.signal_dbm} dBm, {network.security})
        </option>
      {/each}
    </select>
    <p class="hint">Selecting an SSID fills the field above.</p>
  </div>
</section>
