<script lang="ts">
  import { CORE_CONFIG_INT_BOUNDS } from "../../generated/config_schema";

  export let volumeRing: number | string | null | undefined;
  export let volumeNotifications: number | string | null | undefined;
  export let disabled: boolean;
  export let fieldErrors: Record<string, string> = {};
</script>

<section class="card">
  <div class="card-header">
    <h2>Volume</h2>
  </div>
  <div class="row">
    <div class="field">
      <label for="volume_ring">Ring (%)</label>
      <div class="volume-control">
        <input
          type="range"
          min={CORE_CONFIG_INT_BOUNDS.volume_ring.min}
          max={CORE_CONFIG_INT_BOUNDS.volume_ring.max}
          step="1"
          bind:value={volumeRing}
          {disabled}
          aria-label="Ring volume slider"
        />
        <input
          id="volume_ring"
          class="volume-number"
          type="number"
          min={CORE_CONFIG_INT_BOUNDS.volume_ring.min}
          max={CORE_CONFIG_INT_BOUNDS.volume_ring.max}
          step="1"
          bind:value={volumeRing}
          {disabled}
          aria-invalid={Boolean(fieldErrors.volume_ring)}
        />
      </div>
      {#if fieldErrors.volume_ring}
        <p class="field-error" role="alert">{fieldErrors.volume_ring}</p>
      {/if}
    </div>
    <div class="field">
      <label for="volume_notifications">Notifications (%)</label>
      <div class="volume-control">
        <input
          type="range"
          min={CORE_CONFIG_INT_BOUNDS.volume_notifications.min}
          max={CORE_CONFIG_INT_BOUNDS.volume_notifications.max}
          step="1"
          bind:value={volumeNotifications}
          {disabled}
          aria-label="Notifications volume slider"
        />
        <input
          id="volume_notifications"
          class="volume-number"
          type="number"
          min={CORE_CONFIG_INT_BOUNDS.volume_notifications.min}
          max={CORE_CONFIG_INT_BOUNDS.volume_notifications.max}
          step="1"
          bind:value={volumeNotifications}
          {disabled}
          aria-invalid={Boolean(fieldErrors.volume_notifications)}
        />
      </div>
      {#if fieldErrors.volume_notifications}
        <p class="field-error" role="alert">{fieldErrors.volume_notifications}</p>
      {/if}
    </div>
  </div>
  <p class="hint">Software volume levels (0–100) applied before playback.</p>
</section>
