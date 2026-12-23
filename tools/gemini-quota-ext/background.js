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

function parseBatchexecuteRows(rawText) {
  const cleaned = rawText.replace(/^\)\]\}'\s*/, "");
  const lines = cleaned.split(/\r?\n/);
  for (const line of lines) {
    const trimmed = line.trim();
    if (!trimmed.startsWith("[")) continue;
    try {
      const outer = JSON.parse(trimmed);
      if (!Array.isArray(outer)) continue;
      for (const item of outer) {
        if (Array.isArray(item) && item[0] === "wrb.fr" && item[1] === "qpEbW" && typeof item[2] === "string") {
          return JSON.parse(item[2]);
        }
      }
    } catch {}
  }
  return null;
}

function extractGeminiWindows(data) {
  // Recursively find rows matching: [[mode, action, ...], unit, percentUsed, [resetEpochSec, nanos], ...]
  const rows = [];
  function walk(node) {
    if (!Array.isArray(node)) return;
    if (
      node.length >= 4 &&
      Array.isArray(node[0]) &&
      typeof node[0][1] === "number" &&
      typeof node[2] === "number" &&
      Array.isArray(node[3]) &&
      typeof node[3][0] === "number" &&
      node[3][0] > 1_000_000_000
    ) {
      rows.push({
        action: node[0][1],
        unit: node[1],
        pct: node[2],
        resetSec: Math.floor(node[3][0])
      });
      return;
    }
    for (const child of node) walk(child);
  }
  walk(data);

  const computeRows = rows.filter((r) => r.action === 2);
  const useRows = computeRows.length > 0 ? computeRows : rows;
  if (useRows.length === 0) return null;

  const nowSec = Math.floor(Date.now() / 1000);
  const payload = {};
  for (const r of useRows) {
    const pct = r.pct <= 1 && r.pct > 0 ? Math.round(r.pct * 100) : Math.round(r.pct);
    const delta = r.resetSec - nowSec;
    if (delta <= 12 * 3600) {
      payload.gem_cur = pct;
      payload.gem_cur_ts = r.resetSec;
    } else {
      payload.gem_wk = pct;
      payload.gem_wk_ts = r.resetSec;
    }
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

    const params = new URLSearchParams({
      rpcids: "qpEbW",
      "source-path": "/app",
      rt: "c"
    });
    if (blM) params.set("bl", blM[1]);
    if (sidM) params.set("f.sid", sidM[1]);

    const body = new URLSearchParams({
      "f.req": JSON.stringify([[["qpEbW", "[[1,2]]", null, "generic"]]]),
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
    const parsed = parseBatchexecuteRows(rpcText);
    const payload = parsed ? extractGeminiWindows(parsed) : null;
    if (!payload) {
      sendDebug({
        stage: "parse",
        rpcStatus: rpcResp.status,
        hasParsed: !!parsed,
        sample: parsed ? JSON.stringify(parsed).slice(0, 350) : rpcText.slice(0, 250)
      });
      setBadge("--", "#5f6368", "Gemini qpEbW returned no compute quota rows.");
      return;
    }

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
