"use strict";
let paused = false;
function show() {
  chrome.runtime.sendMessage({ type: "state" }, (s) => {
    const now = document.getElementById("now"), st = document.getElementById("state");
    if (!s) { now.textContent = "The game isn't running"; st.textContent = "Start GTA VI with the ViceTube mod."; return; }
    now.textContent = s.now ? s.now.title : "Nothing playing";
    st.textContent = (s.now ? s.state : "") + (s.queue && s.queue.length ? " · " + s.queue.length + " up next" : "");
    paused = s.state === "paused";
    document.getElementById("vol").textContent = "Volume " + Math.round((s.volume || 0) * 100) + "%";
    document.getElementById("pause").textContent = paused ? "Play" : "Pause";
  });
}
function cmd(c) { chrome.runtime.sendMessage({ type: "send", cmd: c }, () => setTimeout(show, 300)); }
document.getElementById("pause").addEventListener("click", () => cmd(paused ? "resume" : "pause"));
document.getElementById("skip").addEventListener("click", () => cmd("skip"));
document.getElementById("stop").addEventListener("click", () => cmd("stop"));
function vol(step) { chrome.runtime.sendMessage({ type: "send", cmd: "volume", body: { step: step } }, () => setTimeout(show, 300)); }
document.getElementById("vdown").addEventListener("click", () => vol(-0.05));
document.getElementById("vup").addEventListener("click", () => vol(0.05));
show();
