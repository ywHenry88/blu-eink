const ALARM_NAME = "hkeink_gemini_poll";
const POLL_MINUTES = 5;
const LOCAL_ENDPOINT = "http://127.0.0.1:18787/update";
const DEBUG_ENDPOINT = "http://127.0.0.1:18787/debug";
const DNR_RULE_ID = 101;

function sendDebug(obj) {
  fetch(DEBUG_ENDPOINT, {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify(obj)
  }).catch(() => {});
}

function setBadge(text, color, title) {
  try {
    chrome.action.setBadgeText({ text: String(text || "") });
    if (color) chrome.action.setBadgeBackgroundColor({ color });
    if (title) chrome.action.setTitle({ title });
  } catch {}
}

async function ensureOriginRule() {
  try {
    await chrome.declarativeNetRequest.updateSessionRules({
      removeRuleIds: [DNR_RULE_ID],
      addRules: [
        {
          id: DNR_RULE_ID,
          priority: 1,
          action: {
            type: "modifyHeaders",
            requestHeaders: [
              { header: "Origin", operation: "set", value: "https://gemini.google.com" },
              { header: "Referer", operation: "set", value: "https://gemini.google.com/" }
            ]
          },
          condition: {
            urlFilter: "https://gemini.google.com/_/BardChatUi/data/batchexecute*",
            resourceTypes: ["xmlhttprequest", "other"]
          }
        }
      ]
    });
  } catch {}
}

function parseBatchexecuteRows(rawText, rpcId) {
  const cleaned = rawText.replace(/^\)\]\}'\s*/, "");
  const lines = cleaned.split(/\r?\n/);
  for (const line of lines) {
    const trimmed = line.trim();
    if (!trimmed.startsWith("[")) continue;
    try {
      const outer = JSON.parse(trimmed);
      if (!Array.isArray(outer)) continue;
      for (const item of outer) {
        if (Array.isArray(item) && item[0] === "wrb.fr" && item[1] === rpcId && typeof item[2] === "string") {
          return JSON.parse(item[2]);
        }
      }
    } catch {}
  }
  return null;
}

function findEpochSec(node) {
  if (typeof node === "number" && node > 1700000000 && node < 2500000000) return Math.floor(node);
  if (typeof node === "string") {
    if (/^\d{10}$/.test(node)) return Number(node);
    const ms = Date.parse(node);
    if (!Number.isNaN(ms) && ms > 1700000000000) return Math.floor(ms / 1000);
  }
  if (Array.isArray(node)) {
    for (const c of node) {
      const v = findEpochSec(c);
      if (v) return v;
    }
  }
  return null;
}

function extractGeminiWindows(data) {
  const candidates = [];
  function walk(node) {
    if (!Array.isArray(node)) return;
    let directTs = null;
    for (const el of node) {
      if (Array.isArray(el) && el.length <= 2) {
        directTs = findEpochSec(el);
      } else if (typeof el === "number" || typeof el === "string") {
        directTs = findEpochSec(el);
      }
      if (directTs) break;
    }
    if (directTs && node.length >= 2 && node.length <= 12) {
      const floats = node.filter((x) => typeof x === "number" && x >= 0 && x <= 1 && !Number.isInteger(x));
      const pctNums = node.filter((x) => typeof x === "number" && x >= 0 && x <= 100);
      let pct = null;
      if (floats.length > 0) {
        pct = Math.round(floats[0] * 100);
      } else if (pctNums.length > 0) {
        const pCand =
          typeof node[1] === "number" && node[1] >= 0 && node[1] <= 100 && node[0] !== node[1]
            ? node[1]
            : typeof node[2] === "number" && node[2] >= 0 && node[2] <= 100
            ? node[2]
            : pctNums[pctNums.length - 1];
        pct = pCand <= 1 && pCand > 0 ? Math.round(pCand * 100) : Math.round(pCand);
      }
      if (pct !== null) {
        const winId = typeof node[0] === "number" ? node[0] : null;
        candidates.push({ winId, pct, resetSec: directTs });
        return;
      }
    }
    for (const child of node) walk(child);
  }
  walk(data);
  if (candidates.length === 0) return null;

  const nowSec = Math.floor(Date.now() / 1000);
  const payload = {};
  let bestCur = null;
  let bestWk = null;
  for (const r of candidates) {
    const delta = r.resetSec - nowSec;
    if (r.winId === 1 || (r.winId !== 2 && delta > 0 && delta <= 12 * 3600)) {
      if (!bestCur || r.resetSec < bestCur.resetSec) bestCur = r;
    } else if (r.winId === 2 || delta > 36 * 3600) {
      if (!bestWk || r.resetSec > bestWk.resetSec) bestWk = r;
    }
  }
  if (bestCur) {
    payload.gem_cur = bestCur.pct;
    payload.gem_cur_ts = bestCur.resetSec;
  }
  if (bestWk) {
    payload.gem_wk = bestWk.pct;
    payload.gem_wk_ts = bestWk.resetSec;
  }
  return Object.keys(payload).length > 0 ? payload : null;
}

async function pollGeminiQuota() {
  try {
    await ensureOriginRule();
    const appResp = await fetch("https://gemini.google.com/app", {
      method: "GET",
      credentials: "include"
    });
    if (!appResp.ok) {
      sendDebug({ stage: "app", status: appResp.status, url: appResp.url });
      setBadge("AUTH", "#d93025", `Sign in to gemini.google.com in Chrome (HTTP ${appResp.status})`);
      return;
    }
    const html = await appResp.text();
    const atM = html.match(/"SNlM0e":"([^"]+)"/);
    const blM = html.match(/"cfb2h":"([^"]+)"/);
    const sidM = html.match(/"FdrFJe":"([^"]+)"/);
    if (!atM) {
      sendDebug({ stage: "token", foundAt: false, url: appResp.url, htmlLen: html.length });
      setBadge("AUTH", "#d93025", "Not signed in to gemini.google.com in this Chrome profile.");
      return;
    }

    const rpcId = "jSf9Qc";
    const params = new URLSearchParams({
      rpcids: rpcId,
      "source-path": "/usage",
      rt: "c"
    });
    if (blM) params.set("bl", blM[1]);
    if (sidM) params.set("f.sid", sidM[1]);

    const body = new URLSearchParams({
      "f.req": JSON.stringify([[[rpcId, "[]", null, "generic"]]]),
      at: atM[1]
    });

    const rpcResp = await fetch(
      `https://gemini.google.com/_/BardChatUi/data/batchexecute?${params.toString()}`,
      {
        method: "POST",
        credentials: "include",
        headers: { "Content-Type": "application/x-www-form-urlencoded;charset=UTF-8" },
        body: body.toString()
      }
    );
    const rpcText = await rpcResp.text();
    const parsed = parseBatchexecuteRows(rpcText, rpcId);
    const payload = parsed ? extractGeminiWindows(parsed) : null;
    if (!payload) {
      sendDebug({
        stage: "parse",
        rpcId,
        rpcStatus: rpcResp.status,
        hasParsed: !!parsed,
        sample: parsed ? JSON.stringify(parsed).slice(0, 450) : rpcText.slice(0, 250)
      });
      setBadge("--", "#5f6368", "Gemini jSf9Qc returned no quota rows.");
      return;
    }
    sendDebug({ stage: "ok", rpcId, payload });

    const syncResp = await fetch(LOCAL_ENDPOINT, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(payload)
    });
    const syncData = await syncResp.json();
    const u = (syncData && syncData.usage) || payload;
    const now = new Date().toTimeString().slice(0, 5);
    const badge = typeof payload.gem_cur === "number" ? `${payload.gem_cur}%` : "OK";
    setBadge(
      badge,
      "#1a73e8",
      `HkEink Synced (${now}) — Gemini ${u.gem_cur ?? "?"}%/${u.gem_wk ?? "?"}% · AGY ${u.agy_5h ?? "?"}%/${u.agy_wk ?? "?"}%`
    );
  } catch (err) {
    sendDebug({ stage: "exception", error: String(err) });
    setBadge("ERR", "#d93025", `HkEink poll error: ${err}`);
  }
}

function setupAlarm() {
  chrome.alarms.create(ALARM_NAME, { periodInMinutes: POLL_MINUTES });
}

chrome.runtime.onInstalled.addListener(() => {
  setupAlarm();
  pollGeminiQuota();
});

chrome.runtime.onStartup.addListener(() => {
  setupAlarm();
  pollGeminiQuota();
});

chrome.alarms.onAlarm.addListener((alarm) => {
  if (alarm.name === ALARM_NAME) pollGeminiQuota();
});

chrome.action.onClicked.addListener(() => {
  pollGeminiQuota();
});
