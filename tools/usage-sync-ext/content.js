(() => {
  let lastSent = "";
  let timer = null;

  function collectDeepText(root) {
    const chunks = [];
    const seen = new Set();
    function walk(node) {
      if (!node || seen.has(node)) return;
      seen.add(node);
      if (node.innerText) {
        chunks.push(node.innerText);
      } else if (node.textContent && node instanceof ShadowRoot) {
        chunks.push(node.textContent);
      }
      const all = node.querySelectorAll ? node.querySelectorAll("*") : [];
      for (let i = 0; i < all.length; i++) {
        if (all[i].shadowRoot) {
          walk(all[i].shadowRoot);
        }
      }
    }
    if (root) walk(root);
    return chunks.join("\n");
  }

  function extractPayload(text) {
    const payload = {};
    if (!text) return payload;

    // 1. Gemini usage panel:
    // "Current usage ... 43% used ... Resets at 3:02"
    // "Weekly limit ... Resets on 30 Dec at 0:02 ... 10% used"
    if (/Current usage/i.test(text) || /Weekly limit/i.test(text)) {
      const curM =
        text.match(/Current usage[\s\S]{0,350}?(\d{1,3})%\s*used[\s\S]{0,200}?Resets\s+(?:at|in)\s+([^\n]{2,32})/i) ||
        text.match(/Current usage[\s\S]{0,200}?Resets\s+(?:at|in)\s+([^\n]{2,32})[\s\S]{0,200}?(\d{1,3})%\s*used/i);
      if (curM) {
        if (/^\d+$/.test(curM[1])) {
          payload.gem_cur = Number(curM[1]);
          payload.gem_cur_rst = curM[2].trim();
        } else {
          payload.gem_cur_rst = curM[1].trim();
          payload.gem_cur = Number(curM[2]);
        }
      }

      const wkM =
        text.match(/Weekly limit[\s\S]{0,250}?Resets\s+(?:on|in)\s+([^\n]{2,40})[\s\S]{0,200}?(\d{1,3})%\s*used/i) ||
        text.match(/Weekly limit[\s\S]{0,250}?(\d{1,3})%\s*used[\s\S]{0,200}?Resets\s+(?:on|in)\s+([^\n]{2,40})/i);
      if (wkM) {
        if (/^\d+$/.test(wkM[1])) {
          payload.gem_wk = Number(wkM[1]);
          payload.gem_wk_rst = wkM[2].trim();
        } else {
          payload.gem_wk_rst = wkM[1].trim();
          payload.gem_wk = Number(wkM[2]);
        }
      }
    }

    // 2. AGY Gemini Models usage panel:
    // "Weekly Limit Remaining ... refresh in 6 days, 19 hours. ... 98%"
    // "Five Hour Limit Remaining ... refresh in 17 minutes. ... 98%"
    if (/Weekly Limit Remaining/i.test(text) || /Five Hour Limit Remaining/i.test(text)) {
      const awM =
        text.match(/Weekly Limit Remaining[\s\S]{0,300}?refresh in\s+([^.\n]+)[\s\S]{0,120}?(\d{1,3})%/i) ||
        text.match(/Weekly Limit Remaining[\s\S]{0,120}?(\d{1,3})%[\s\S]{0,300}?refresh in\s+([^.\n]+)/i);
      if (awM) {
        if (/^\d+$/.test(awM[1])) {
          payload.agy_wk = Number(awM[1]);
          payload.agy_wk_rst = awM[2].trim();
        } else {
          payload.agy_wk_rst = awM[1].trim();
          payload.agy_wk = Number(awM[2]);
        }
      }

      const a5M =
        text.match(/Five Hour Limit Remaining[\s\S]{0,300}?refresh in\s+([^.\n]+)[\s\S]{0,120}?(\d{1,3})%/i) ||
        text.match(/Five Hour Limit Remaining[\s\S]{0,120}?(\d{1,3})%[\s\S]{0,300}?refresh in\s+([^.\n]+)/i);
      if (a5M) {
        if (/^\d+$/.test(a5M[1])) {
          payload.agy_5h = Number(a5M[1]);
          payload.agy_5h_rst = a5M[2].trim();
        } else {
          payload.agy_5h_rst = a5M[1].trim();
          payload.agy_5h = Number(a5M[2]);
        }
      }
    }

    return payload;
  }

  function scrape(force = false) {
    if (!document.body) return false;
    const text = collectDeepText(document.body);
    const payload = extractPayload(text);
    if (Object.keys(payload).length === 0) return false;

    const sig = JSON.stringify(payload);
    if (!force && sig === lastSent) return true;
    lastSent = sig;
    try {
      chrome.runtime.sendMessage({ type: "HKEINK_USAGE", payload });
    } catch {}
    return true;
  }

  function schedule() {
    if (timer) return;
    timer = setTimeout(() => {
      timer = null;
      scrape(false);
    }, 1500);
  }

  chrome.runtime.onMessage.addListener((msg, _sender, sendResponse) => {
    if (msg && msg.type === "HKEINK_SCAN_NOW") {
      const found = scrape(true);
      sendResponse({ found });
    }
  });

  scrape(false);
  const obs = new MutationObserver(schedule);
  if (document.body) {
    obs.observe(document.body, { childList: true, subtree: true, characterData: true });
  }
  setInterval(() => {
    if (document.visibilityState === "visible") scrape(false);
  }, 4000);
})();
