<script lang="ts">
  export let productLabel: string;
  export let productVersion: string;
  export let osVersion: string;
  export let configVersion: string;
</script>

<footer class="version-strip">
  <span>{productLabel} {productVersion}</span>
  <span class="dot" aria-hidden="true">•</span>
  <span>OS {osVersion}</span>
  <span class="dot" aria-hidden="true">•</span>
  <span>Config {configVersion}</span>
</footer>
