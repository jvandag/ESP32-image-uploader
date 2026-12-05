<script>
  let { timing } = $props();
  const rows = [
    ['compressionMs', 'JPEG compression'],
    ['uploadMs', 'Browser to ESP32 (estimated)'],
    ['httpReceiveMs', 'ESP32 HTTP receive'],
    ['spiPayloadMs', 'ESP32 to FPGA over SPI'],
    ['fpgaProcessingMs', 'FPGA processing (including JPEG decode)'],
    ['fpgaClassificationMs', 'CNN input transfer and classification'],
    ['lcdMs', 'LCD display'],
    ['deviceResponseMs', 'ESP32 receive-to-reply'],
    ['returnMs', 'ESP32 to browser (estimated)'],
    ['totalMs', 'Total to prediction or error'],
  ];
</script>

{#if timing}
  <dl class="timing">
    {#each rows as [key, label]}
      {#if Number.isFinite(timing[key])}
        <div><dt>{label}</dt><dd>{timing[key].toFixed(1)} ms</dd></div>
      {:else if key === 'lcdMs' && timing.displayPending}
        <div><dt>{label}</dt><dd>Waiting for LCD</dd></div>
      {/if}
    {/each}
  </dl>
{/if}

<style>
  .timing { margin: 1rem 0; }
  .timing div { display: flex; justify-content: space-between; gap: .75rem; }
  dd { margin: 0; white-space: nowrap; font-variant-numeric: tabular-nums; }
</style>
