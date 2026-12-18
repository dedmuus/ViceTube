// Adds "Play in GTA" and "Queue" buttons on YouTube video pages.
(() => {
  "use strict";
  let bar = null;

  function videoInfo() {
    const id = new URL(location.href).searchParams.get("v") || (location.pathname.match(/^\/shorts\/([\w-]{11})/) || [])[1];
    if (!id || !/^[\w-]{11}$/.test(id)) return null;
    const title = (document.querySelector("h1.ytd-watch-metadata yt-formatted-string, h1.title") || {}).textContent ||
      document.title.replace(/ - YouTube$/, "");
    const channel = (document.querySelector("#owner #channel-name a, ytd-channel-name a") || {}).textContent || "";
    const v = document.querySelector("video");
    return { id: id, title: title.trim().slice(0, 200), channel: channel.trim().slice(0, 100), dur: v && isFinite(v.duration) ? Math.round(v.duration) : 0 };
  }

  function toast(text) {
    const t = document.createElement("div");
    t.className = "vt-toast";
    t.textContent = text;
    document.body.appendChild(t);
    setTimeout(() => t.remove(), 2200);
  }

  function button(label, cmd, pauseHere) {
    const b = document.createElement("button");
    b.className = "vt-btn" + (cmd === "playnow" ? " vt-red" : "");
    b.textContent = label;
    b.addEventListener("click", () => {
      const v = videoInfo();
      if (!v) return;
      if (pauseHere) { const el = document.querySelector("video"); if (el) el.pause(); }
      chrome.runtime.sendMessage({ type: "send", cmd: cmd, body: v }, (r) => toast((r && r.msg) || "Sent to GTA VI"));
    });
    return b;
  }

  function update() {
    const watching = !!videoInfo();
    if (watching && !bar) {
      bar = document.createElement("div");
      bar.className = "vt-bar";
      const logo = document.createElement("span");
      logo.className = "vt-logo";
      logo.textContent = "GTA VI TV";
      bar.appendChild(logo);
      bar.appendChild(button("▶ Play in GTA", "playnow", true));
      bar.appendChild(button("+ Queue", "add", false));
      document.body.appendChild(bar);
    } else if (!watching && bar) {
      bar.remove();
      bar = null;
    }
  }

  // YouTube changes pages without reloading
  window.addEventListener("yt-navigate-finish", update);
  setInterval(update, 1500);
  update();
})();
