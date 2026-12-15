<script lang="ts">
  import MessageBanner from "./MessageBanner.svelte";

  export let loginPassword: string;
  export let authBusy: boolean;
  export let messageText: string;
  export let messageIsError: boolean;
  export let onSubmit: () => Promise<void>;
</script>

<section class="card auth-card">
  <h1>Sign in</h1>
  <p>This administration API requires the device password.</p>
  <form
    on:submit|preventDefault={async () => {
      await onSubmit();
    }}
  >
    <div class="field">
      <label for="login_password">Admin password</label>
      <input
        id="login_password"
        type="password"
        bind:value={loginPassword}
        autocomplete="current-password"
        disabled={authBusy}
        required
      />
    </div>
    <div class="button-row">
      <button type="submit" disabled={authBusy}>
        {#if authBusy}
          <span class="btn-spinner" aria-hidden="true"></span>
          Signing in…
        {:else}
          Sign in
        {/if}
      </button>
    </div>
  </form>
  <MessageBanner text={messageText} isError={messageIsError} />
</section>
