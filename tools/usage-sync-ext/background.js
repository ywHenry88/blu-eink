chrome.runtime.onMessage.addListener((msg) => {
  if (!msg || msg.type !== "HKEINK_USAGE" || !msg.payload) return;
  fetch("http://127.0.0.1:18787/update", {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify(msg.payload),
  }).catch(() => {});
});
