<script lang="ts">
  import { buildUploadSoundName } from "../../lib/ring-sound";

  export let ringSounds: string[];
  export let activeRingSound: string;
  export let selectedRingSound: string;
  export let isUploadingRingSound: boolean;
  export let isActivatingSound: boolean;
  export let isRefreshingSounds: boolean;
  export let onUpload: (file: File) => Promise<boolean>;
  export let onActivate: () => Promise<void>;
  export let onRefresh: () => Promise<void>;

  let ringSoundUpload: File | null = null;
  let preparedUploadName = "";
  let fileInput: HTMLInputElement | undefined;

  async function handleUploadClick(): Promise<void> {
    if (!ringSoundUpload) {
      return;
    }
    const succeeded = await onUpload(ringSoundUpload);
    if (succeeded) {
      ringSoundUpload = null;
      preparedUploadName = "";
      if (fileInput) {
        fileInput.value = "";
      }
    }
  }
</script>

<section class="card immediate-card">
  <div class="card-header">
    <h2>Ring Sound</h2>
    <span class="badge">Applies immediately</span>
  </div>
  <div class="row">
    <div class="field">
      <label for="ring_sound_upload">Upload WAV</label>
      <input
        bind:this={fileInput}
        id="ring_sound_upload"
        type="file"
        accept=".wav,audio/wav"
        disabled={isUploadingRingSound || isActivatingSound}
        on:change={(event) => {
          const target = event.currentTarget as HTMLInputElement;
          ringSoundUpload =
            target.files && target.files.length > 0 ? target.files[0] : null;
          preparedUploadName = ringSoundUpload
            ? buildUploadSoundName(ringSoundUpload.name)
            : "";
        }}
      />
      {#if preparedUploadName}
        <p class="hint">Upload filename: <code>{preparedUploadName}</code></p>
      {/if}
    </div>
    <div class="field">
      <label for="ring_sound_select">Available Sounds</label>
      <select
        id="ring_sound_select"
        bind:value={selectedRingSound}
        disabled={isUploadingRingSound || isActivatingSound || isRefreshingSounds}
      >
        <option value="">Select sound</option>
        {#each ringSounds as sound}
          <option value={sound}>
            {sound === activeRingSound ? `${sound} (Active)` : sound}
          </option>
        {/each}
      </select>
      {#if activeRingSound}
        <p class="hint">
          Active sound: <code>{activeRingSound}</code>
        </p>
      {/if}
    </div>
  </div>
  <div class="button-row">
    <button
      class="secondary"
      type="button"
      disabled={isUploadingRingSound || isActivatingSound || !ringSoundUpload}
      on:click={handleUploadClick}
    >
      {#if isUploadingRingSound}
        <span class="btn-spinner" aria-hidden="true"></span>
        Uploading…
      {:else}
        Upload Sound
      {/if}
    </button>
    <button
      class="secondary"
      type="button"
      disabled={isUploadingRingSound || isActivatingSound || !selectedRingSound}
      on:click={onActivate}
    >
      {#if isActivatingSound}
        <span class="btn-spinner" aria-hidden="true"></span>
        Activating…
      {:else}
        Activate Selected Sound
      {/if}
    </button>
    <button
      class="secondary"
      type="button"
      disabled={isRefreshingSounds || isUploadingRingSound || isActivatingSound}
      on:click={onRefresh}
    >
      {#if isRefreshingSounds}
        <span class="btn-spinner" aria-hidden="true"></span>
        Refreshing…
      {:else}
        Refresh Sounds
      {/if}
    </button>
  </div>
  <p class="hint">
    Uploading or activating a ring sound takes effect immediately without Save &amp; Apply.
  </p>
</section>
