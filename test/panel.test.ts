// The web panel names the modes itself: they must be the ones the mod has, or a mode shows no fields of its own.
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import test from "node:test";
import manifest from "../mod.json" with { type: "json" };

const panel = readFileSync(new URL("../web/Panel.svelte", import.meta.url), "utf8");

test("the panel offers and compares exactly mod.json's modes", () => {
  const select = panel.match(/<select id="network-mode"[\s\S]*?<\/select>/)?.[0] ?? "";
  assert.deepEqual([...select.matchAll(/<option value="([^"]*)"/g)].map((m) => m[1]), manifest.config.mode.options);
  const compared = [...panel.matchAll(/n\.mode [!=]== "([^"]*)"/g)].map((m) => m[1]);
  assert.ok(compared.length > 0);
  for (const mode of compared) assert.ok(manifest.config.mode.options.includes(mode), mode);
});
