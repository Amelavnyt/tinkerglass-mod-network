<script module lang="ts">
  import { FIELDS } from "./settings.ts";
  /** The settings this panel shows itself; the mod card's form leaves them out. */
  export const handles: string[] = [...FIELDS];
</script>

<script lang="ts">
  // Each field is saved on its own once it passes the program's check (settings.ts); all are live.
  import { app } from "#web/app.svelte.ts";
  import Icon from "#web/components/Icon.svelte";
  import {
    AP_ADDRESS,
    BANDS,
    CHANNELS_5G,
    DEFAULTS,
    FALLBACK_COUNTRY,
    fromConfig,
    invalid,
    LIMITS,
    problems,
    pskState,
    toConfig,
    type Band,
    type Field,
    type Network,
  } from "./settings.ts";

  let stored = $state<Record<string, string>>({});
  /** Text being typed that is not saved (yet, or because the check refuses it). */
  let typed = $state<Partial<Record<Field, string>>>({});
  /** Fields left with text the check refuses: their error shows, also while typing on. */
  let refused = $state<Partial<Record<Field, true>>>({});
  let showPsk = $state(false);

  const n = $derived(fromConfig(stored));
  const ap = $derived(n.mode === "ap");
  const sf = $derived(ap ? "ap_ssid" : "ssid");
  const pf = $derived(ap ? "ap_psk" : "psk");
  const psk = $derived(pskState(n[pf]));
  const locked = $derived(!app.g || (!!app.busy && !app.finalCheck));
  const channels = Array.from(
    { length: LIMITS.channelMax - LIMITS.channelMin + 1 },
    (_, i) => LIMITS.channelMin + i,
  );
  const BAND_TEXT: Record<Band, string> = {
    both: "Both: 2.4 and 5 GHz, any channel",
    "5low": "5 GHz channels 36 to 48 (for flying a DJI O3)",
    "5": "5 GHz below 5.725 GHz",
    "24": "2.4 GHz only",
  };
  const refusals = $derived(problems(n));

  // read again when the settings changed anywhere (the goggles' settings app too); only the latest read
  // of the current connection counts, not one that resolves after a reconnect or a newer read
  let reads = 0;
  function readConfig(g: NonNullable<typeof app.g>) {
    const read = ++reads;
    g.getConfig("network").then(
      (c) => {
        if (read === reads && app.g === g) stored = c;
      },
      () => {},
    );
  }
  $effect(() => {
    const g = app.g;
    void app.configTick;
    void app.status;
    if (g) readConfig(g);
  });

  // What was typed, shown or read belongs to the goggles it came from: other goggles attached (or restored)
  // start clean. The same ones after a re-enumeration or a mode switch keep it: same USB serial, or without
  // one the same USBDevice.
  let owner: USBDevice | null = null;
  $effect(() => {
    const u = app.usb;
    if (!u || u === owner) return;
    const same =
      owner !== null &&
      !!u.serialNumber &&
      u.serialNumber === owner.serialNumber;
    if (owner !== null && !same) {
      typed = {};
      refused = {};
      stored = {};
      showPsk = false;
    }
    owner = u;
  });

  const shown = (f: Field) => typed[f] ?? String(n[f]);
  const error = (f: Field) =>
    refused[f] && typed[f] !== undefined ? invalid(f, typed[f]) : null;

  async function save(f: Field, v: Network[Field]) {
    const values = toConfig({ [f]: v });
    const g = app.g;
    await app.setConfig("network", values);
    if (app.error) return;
    // a save that waited for a reload may finish on a connection that is gone: the new one reads its own. A
    // read that began before the save would bring back the value it replaced: a new read supersedes it.
    if (app.g === g && g) {
      stored = { ...stored, ...values };
      readConfig(g);
    }
    // text typed while the save ran is a newer draft: keep it
    if (typed[f] === undefined || typed[f] === String(v)) {
      delete typed[f];
      delete refused[f];
    }
  }
  /** A text field: saved when it is left with text that passes the check, else kept with the reason. */
  function typing(
    f: "ssid" | "psk" | "ap_ssid" | "ap_psk" | "country",
    v: string,
    left: boolean,
  ) {
    typed[f] = v;
    if (!left) return;
    if (invalid(f, v)) refused[f] = true;
    else void save(f, v);
  }
</script>

<section class="stack net" aria-labelledby="network-settings">
  <h4 id="network-settings">Network</h4>
  <label class="small field mode">
    Mode
    <select
      id="network-mode"
      value={n.mode}
      disabled={locked}
      onchange={(e) => save("mode", e.currentTarget.value as Network["mode"])}
    >
      <option value="ap">Wi-Fi hotspot: the goggles host a network</option>
      <option value="join">Wi-Fi join: the goggles join your network</option>
    </select>
  </label>

  <p class="small muted">
    The mode picks the link; the More → tinkerglass → Apps → Network switch on
    the goggles turns it on and off.
  </p>

  {#if n.mode === "ap" && psk === "default"}
    <div class="note warn small" role="alert">
      <Icon name="alert" size={18} />
      <strong>
        The hotspot password is the public default, <code>
          {DEFAULTS.ap_psk}
        </code>.
      </strong>
      <span>
        Anyone nearby who knows it (it is in the README) can join the hotspot.
        Set your own below.
      </span>
    </div>
  {:else if psk === "open"}
    <div class="note warn small" role="alert">
      <Icon name="alert" size={18} />
      <strong>
        No password: {n.mode === "ap" ? "an open hotspot" : "an open network"}.
      </strong>
      <span>Anyone in range can join it.</span>
    </div>
  {/if}

  <div class="grid">
    <label class="small field">
      {n.mode === "ap" ? "Hotspot name" : "Network name"}
      <input
        id="network-ssid"
        type="text"
        value={shown(sf)}
        disabled={locked}
        autocomplete="off"
        spellcheck="false"
        aria-invalid={!!error(sf)}
        oninput={(e) => typing(sf, e.currentTarget.value, false)}
        onchange={(e) => typing(sf, e.currentTarget.value, true)}
      />
      {#if error(sf)}<span class="err">Not saved: {error(sf)}.</span>
      {:else if refusals[sf] && typed[sf] === undefined}<span class="err">
          {n.mode === "ap" ? "The hotspot" : "The link"} will not start: the name
          {refusals[sf]}.
        </span>
      {:else}<span class="muted">
          1 to {LIMITS.ssidMax} bytes, no quotes or backslashes.
        </span>{/if}
    </label>
    <div class="field small">
      <label for="network-psk">
        {n.mode === "ap" ? "Hotspot password" : "Network password"}
      </label>
      <div class="row nowrap">
        <input
          id="network-psk"
          type={showPsk ? "text" : "password"}
          value={shown(pf)}
          disabled={locked}
          autocomplete="off"
          spellcheck="false"
          aria-invalid={!!error(pf)}
          oninput={(e) => typing(pf, e.currentTarget.value, false)}
          onchange={(e) => typing(pf, e.currentTarget.value, true)}
        />
        <button
          type="button"
          class="ghost"
          onclick={() => (showPsk = !showPsk)}
          aria-pressed={showPsk}
        >
          {showPsk ? "Hide" : "Show"}
        </button>
      </div>
      {#if error(pf)}<span class="err">Not saved: {error(pf)}.</span>
      {:else}<span class="muted">
          {LIMITS.pskMin} to {LIMITS.pskMax} ASCII characters, no quotes or backslashes;
          empty: an open network.
        </span>{/if}
    </div>
    {#if n.mode === "ap"}
      <label class="small field">
        <span>5 GHz hotspot</span>
        <input
          id="network-hotspot-5g"
          type="checkbox"
          checked={n.hotspot_5g}
          disabled={locked}
          onchange={(e) => save("hotspot_5g", e.currentTarget.checked)}
        />
      </label>
      {#if n.hotspot_5g}
        <label class="small field">
          5 GHz channel
          <select
            id="network-channel-5g"
            value={n.channel_5g}
            disabled={locked}
            onchange={(e) => save("channel_5g", e.currentTarget.value)}
          >
            {#each CHANNELS_5G as c (c)}<option value={c}>{c}</option>{/each}
          </select>
          {#if refusals.channel_5g}<span class="err">
              The hotspot will not start: channel {n.channel_5g}
              {refusals.channel_5g}.
            </span>{/if}
        </label>
      {:else}
        <label class="small field">
          2.4 GHz channel
          <select
            id="network-channel"
            value={n.channel}
            disabled={locked}
            onchange={(e) => save("channel", Number(e.currentTarget.value))}
          >
            {#each channels as c (c)}<option value={c}>{c}</option>{/each}
          </select>
          {#if refusals.channel}<span class="err">
              The hotspot will not start: channel {n.channel}
              {refusals.channel}.
            </span>{/if}
        </label>
      {/if}
      <label class="small field">
        Hotspot country
        <input
          id="network-country"
          type="text"
          maxlength="2"
          value={shown("country")}
          disabled={locked}
          autocomplete="off"
          spellcheck="false"
          aria-invalid={!!error("country")}
          oninput={(e) => typing("country", e.currentTarget.value, false)}
          onchange={(e) => typing("country", e.currentTarget.value, true)}
        />
        {#if error("country")}<span class="err">
            Not saved: {error("country")}.
          </span>{/if}
        {#if refusals.country}<span class="err">
            The saved country {refusals.country}.
          </span>{/if}
        <span class="muted">
          Empty uses {FALLBACK_COUNTRY}. Use the country where the goggles are
          and check local rules for outdoor use.
        </span>
      </label>
    {:else}
      <label class="small field">
        Join band
        <select
          id="network-band"
          value={n.band}
          disabled={locked}
          onchange={(e) => save("band", e.currentTarget.value as Band)}
        >
          {#each BANDS as b (b)}<option value={b}>{BAND_TEXT[b]}</option>{/each}
        </select>
        <span class="muted">
          A DJI O3 sends video on 5.725 to 5.850 GHz and listens on 2.4 GHz:
          choose 5 GHz channels 36 to 48 while flying.
        </span>
      </label>
    {/if}
  </div>

  <p class="small muted">
    Switch it on from More → tinkerglass → Apps → Network on the goggles (the
    same switch turns it off); Screen Cast then streams over it. These settings
    apply at once: a link that is up comes up again with them.
    {#if n.mode === "ap"}The goggles' address on their hotspot is <span
        class="mono"
      >
        {AP_ADDRESS}
      </span>.{:else}The goggles' address is given by your network (your router
      lists it).{/if}
    Watch Screen Cast with <code>tg screencast --discover</code>; its stream has
    no password, so anyone on this network can watch it.
  </p>
</section>

<style>
  .net {
    gap: 12px;
    min-width: 0;
  }
  .mode {
    max-width: 460px;
  }
  select {
    width: 100%;
    min-width: 0;
  }
  h4 {
    font-size: 15px;
    margin: 0;
  }
  .grid {
    display: grid;
    gap: 12px;
    grid-template-columns: repeat(auto-fit, minmax(min(220px, 100%), 1fr));
    max-width: 720px;
  }
  .field {
    display: grid;
    gap: 5px;
    font-weight: 560;
    align-content: start;
    min-width: 0;
  }
  .field > span {
    font-weight: 400;
  }
  .nowrap {
    flex-wrap: nowrap;
    gap: 6px;
    min-width: 0;
  }
  .nowrap input {
    flex: 1;
    min-width: 0;
  }
  input[aria-invalid="true"] {
    border-color: var(--bad);
  }
  .err {
    color: var(--bad);
  }
</style>
