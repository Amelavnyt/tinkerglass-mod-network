import { mount } from "svelte";
import { connectPanel } from "#tg/panel";
import Panel from "./Panel.svelte";
import "#tg/panel.css";

const target = document.getElementById("app");
if (!target) throw new Error("panel root missing");
connectPanel().then((client) => mount(Panel, { target, props: { client } }), (error) => {
  target.textContent = `Panel failed: ${error instanceof Error ? error.message : String(error)}`;
});
