<script lang="ts">
  import { CORE_CONFIG_DEFAULTS } from "../../generated/config_schema";

  export let notificationSuccessSoundPath: string;
  export let notificationFailureSoundPath: string;
  export let disabled: boolean;
  export let fieldErrors: Record<string, string> = {};
</script>

<section class="card">
  <div class="card-header">
    <h2>Notifications</h2>
  </div>
  <div class="row">
    <div class="field">
      <label for="notification_success_sound_path">Success Sound Path</label>
      <input
        id="notification_success_sound_path"
        bind:value={notificationSuccessSoundPath}
        maxlength="256"
        placeholder={CORE_CONFIG_DEFAULTS.notification_success_sound_path}
        {disabled}
        aria-invalid={Boolean(fieldErrors.notification_success_sound_path)}
      />
      {#if fieldErrors.notification_success_sound_path}
        <p class="field-error" role="alert">
          {fieldErrors.notification_success_sound_path}
        </p>
      {/if}
    </div>
    <div class="field">
      <label for="notification_failure_sound_path">Failure Sound Path</label>
      <input
        id="notification_failure_sound_path"
        bind:value={notificationFailureSoundPath}
        maxlength="256"
        placeholder={CORE_CONFIG_DEFAULTS.notification_failure_sound_path}
        {disabled}
        aria-invalid={Boolean(fieldErrors.notification_failure_sound_path)}
      />
      {#if fieldErrors.notification_failure_sound_path}
        <p class="field-error" role="alert">
          {fieldErrors.notification_failure_sound_path}
        </p>
      {/if}
    </div>
  </div>
  <p class="hint">Used for startup and other system notification beeps.</p>
</section>
