// ViceTube for GTA VI: talks to the ViceTube mod's queue page on this PC.
const BASE = "http://localhost:8742";

async function send(cmd, body) {
  try {
    const r = await fetch(BASE + "/api/" + cmd, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(body || {}),
    });
    return await r.json();
  } catch (e) {
    return { msg: "Can't reach the game. Is GTA VI running with ViceTube?" };
  }
}

async function state() {
  try {
    return await (await fetch(BASE + "/api/state")).json();
  } catch (e) {
    return null;
  }
}

function videoId(url) {
  const m = String(url || "").match(/(?:v=|youtu\.be\/|shorts\/|embed\/)([\w-]{11})/);
  return m ? m[1] : null;
}

chrome.runtime.onInstalled.addListener(() => {
  const yt = ["https://www.youtube.com/*", "https://m.youtube.com/*", "https://youtu.be/*"];
  chrome.contextMenus.create({ id: "vt-play", title: "Play on the TV in GTA VI", contexts: ["link"], targetUrlPatterns: yt });
  chrome.contextMenus.create({ id: "vt-queue", title: "Add to the GTA VI TV queue", contexts: ["link"], targetUrlPatterns: yt });
});

chrome.contextMenus.onClicked.addListener(async (info) => {
  const id = videoId(info.linkUrl);
  if (!id) return;
  await send(info.menuItemId === "vt-play" ? "playnow" : "add", { id: id, title: (info.selectionText || "YouTube video").slice(0, 200) });
});

chrome.runtime.onMessage.addListener((m, _sender, reply) => {
  if (m && m.type === "send") send(m.cmd, m.body).then(reply);
  else if (m && m.type === "state") state().then(reply);
  else return false;
  return true; // answers later
});
