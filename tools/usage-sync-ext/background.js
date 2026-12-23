function setBadge(text, color, title) {
  try {
    chrome.action.setBadgeText({ text: String(text || "") });
    if (color) chrome.action.setBadgeBackgroundColor({ color });
    if (title) chrome.action.setTitle({ title });
  } catch {}
}

chrome.runtime.onMessage.addListener((msg, _sender, sendResponse) => {
  if (!msg || msg.type !== "HKEINK_USAGE" || !msg.payload) return;
  fetch("http://127.0.0.1:18787/update", {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify(msg.payload),
  })
    .then((r) => r.json())
    .then((data) => {
      const u = (data && data.usage) || msg.payload;
      const badge =
        typeof msg.payload.gem_cur === "number"
          ? `${msg.payload.gem_cur}%`
          : typeof msg.payload.agy_5h === "number"
          ? `${msg.payload.agy_5h}%`
          : "OK";
      const now = new Date().toTimeString().slice(0, 5);
      const title = `HkEink Synced (${now}) — Gemini ${u.gem_cur ?? "?"}%/${u.gem_wk ?? "?"}% · AGY ${u.agy_5h ?? "?"}%/${u.agy_wk ?? "?"}%`;
      setBadge(badge, "#1a73e8", title);
      sendResponse({ ok: true, data });
    })
    .catch((err) => {
      setBadge("ERR", "#d93025", `HkEink local sync unreachable on 127.0.0.1:18787 (${err})`);
      sendResponse({ ok: false, error: String(err) });
    });
  return true;
});

chrome.action.onClicked.addListener((tab) => {
  if (!tab || !tab.id) return;
  chrome.tabs.sendMessage(tab.id, { type: "HKEINK_SCAN_NOW" }, (resp) => {
    if (chrome.runtime.lastError) {
      setBadge("F5", "#5f6368", "Refresh this tab (F5) once after loading/reloading the extension.");
      return;
    }
    if (!resp || !resp.found) {
      setBadge("--", "#5f6368", "No Gemini/AGY usage panel detected on this tab.");
    }
  });
});
