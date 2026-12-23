<script lang="ts">
  export let text: string;
  export let isError = false;
  export let showSpinner = false;
</script>

{#if text}
  <div
    class="message"
    class:error={isError}
    role={isError ? "alert" : "status"}
    aria-live={isError ? "assertive" : "polite"}
  >
    {#if showSpinner}<span class="spinner" aria-hidden="true"></span>{/if}
    <span>{text}</span>
  </div>
{/if}
