
let currentLang = "zh-CN";
let wikiSyncing = false;
let wikiIconsFetching = false;
let wikiIconsCancelling = false;
let updateBannerDismissedTag = "";
let isDirty = false;
let pendingForceSync = false;
let pendingPresetSyncCount = 0;
let pendingSync46 = false;
let deleteProfileArmed = false;
let deleteProfileTimer = null;
let lastActiveProfileId = null;
let deleteLoadoutPresetArmed = false;
let deleteLoadoutPresetTimer = null;
let lastActiveLoadoutPresetId = null;
let aeBatchMode = false;
const aeBatchSelectedIds = new Set();
let batchDeletePresetsArmed = false;
let batchDeletePresetsTimer = null;
let aePickerSlot = -1;
let aePickerColor = "";
const unknownDrafts = new Map();
let state = {
  config: null,
  stratagems: [],
  status: {},
  last_hud_items: [],
  unknown_discovered: [],
  logs: []
};
let recordingTarget = null;
let newCodeStr = "";

const VK_NAMES = {
  8: "Backspace", 9: "Tab", 13: "Enter", 16: "Shift", 17: "Ctrl", 18: "Alt",
  20: "CapsLock", 27: "Esc", 32: "Space", 33: "PgUp", 34: "PgDn", 35: "End", 36: "Home",
  37: "Left ←", 38: "Up ↑", 39: "Right →", 40: "Down ↓", 45: "Ins", 46: "Del",
  106: "Num *", 107: "Num +", 109: "Num -", 110: "Num .", 111: "Num /",
  160: "LShift", 161: "RShift", 162: "LCtrl", 163: "RCtrl", 164: "LAlt", 165: "RAlt",
  186: "; :", 187: "= +", 188: ", <", 189: "- _", 190: ". >", 191: "/ ?", 192: "` ~",
  219: "[ {", 220: "\\ |", 221: "] }", 222: "' \""
};
for (let i = 48; i <= 57; i++) VK_NAMES[i] = String.fromCharCode(i);
for (let i = 65; i <= 90; i++) VK_NAMES[i] = String.fromCharCode(i);
for (let i = 96; i <= 105; i++) VK_NAMES[i] = "Num" + (i - 96);
for (let i = 112; i <= 123; i++) VK_NAMES[i] = "F" + (i - 111);

const CODE_TO_VK = {
  Backspace: 8, Tab: 9, Enter: 13, NumpadEnter: 13, CapsLock: 20, Escape: 27, Space: 32,
  PageUp: 33, PageDown: 34, End: 35, Home: 36,
  ArrowLeft: 37, ArrowUp: 38, ArrowRight: 39, ArrowDown: 40,
  Insert: 45, Delete: 46,
  NumpadMultiply: 106, NumpadAdd: 107, NumpadSubtract: 109, NumpadDecimal: 110, NumpadDivide: 111,
  ShiftLeft: 160, ShiftRight: 161, ControlLeft: 162, ControlRight: 163, AltLeft: 164, AltRight: 165,
  Semicolon: 186, Equal: 187, Comma: 188, Minus: 189, Period: 190, Slash: 191, Backquote: 192,
  BracketLeft: 219, Backslash: 220, BracketRight: 221, Quote: 222
};
for (let i = 0; i < 26; i++) CODE_TO_VK["Key" + String.fromCharCode(65 + i)] = 65 + i;
for (let i = 0; i <= 9; i++) {
  CODE_TO_VK["Digit" + i] = 48 + i;
  CODE_TO_VK["Numpad" + i] = 96 + i;
}
for (let i = 1; i <= 12; i++) CODE_TO_VK["F" + i] = 111 + i;

function numVal(id, fallback) {
  const el = document.getElementById(id);
  if (!el) return fallback;
  const raw = String(el.value ?? "").trim();
  if (raw === "") return fallback;
  const n = Number(raw);
  return Number.isFinite(n) ? n : fallback;
}

function normalizeLang(lang) {
  return /^en($|[-_])/i.test(String(lang || "")) ? "en" : "zh-CN";
}
function isEn() { return currentLang === "en"; }
function dict() { return I18N[currentLang] || I18N["zh-CN"]; }
function escapeHtml(s) {
  return String(s ?? "")
    .replace(/&/g, "&amp;")
    .replace(/</g, "&lt;")
    .replace(/>/g, "&gt;")
    .replace(/"/g, "&quot;")
    .replace(/'/g, "&#39;");
}
function stratagemName(s) {
  if (!s) return "";
  if (s.unknown_new) {
    return `${isEn() ? "Unknown " : "未知新战备 "}${codeToArrows(s.code)}`;
  }
  return isEn()
    ? (s.name_en || s.name_zh || s.display_name || "")
    : (s.name_zh || s.name_en || s.display_name || "");
}
function vkLabel(vk) {
  const sp = dict().vkSpecial;
  if (Object.prototype.hasOwnProperty.call(sp, vk)) return sp[vk];
  return VK_NAMES[vk] || ("VK_" + vk);
}
function codeToArrows(code) {
  return (code || "").split("").map(c => ({U:"↑",D:"↓",L:"←",R:"→"}[c] || c)).join(" ");
}
function colorName(c) {
  const cn = dict().colorNames;
  return cn[c] || cn.other;
}
function sourceName(src) {
  const sn = dict().sourceNames;
  return sn[src] || src || "";
}
function showToast(msg) {
  const el = document.getElementById("toast");
  el.textContent = msg;
  el.classList.add("show");
  clearTimeout(window._toastTid);
  window._toastTid = setTimeout(() => el.classList.remove("show"), 2200);
}
function postNative(obj) {
  if (obj && obj.type === "clear_loadout_calibration") {
    pendingForceSync = true;
  }
  if (window.chrome && window.chrome.webview) {
    window.chrome.webview.postMessage(obj);
  }
}
const NAV_GROUPS_STORAGE_KEY = "hd2_sidebar_groups_v1";

function loadNavGroupStates() {
  try {
    const raw = window.localStorage && window.localStorage.getItem(NAV_GROUPS_STORAGE_KEY);
    if (!raw) return {};
    const parsed = JSON.parse(raw);
    return (parsed && typeof parsed === "object") ? parsed : {};
  } catch {
    return {};
  }
}

function saveNavGroupStates() {
  try {
    if (!window.localStorage) return;
    const states = {};
    document.querySelectorAll(".nav-group[data-group]").forEach(group => {
      const key = group.dataset.group;
      if (key) states[key] = !group.classList.contains("collapsed");
    });
    window.localStorage.setItem(NAV_GROUPS_STORAGE_KEY, JSON.stringify(states));
  } catch {
    // Ignore storage quota or security errors in restricted WebView environments.
  }
}

function setNavGroupOpen(groupKey, open, persist = true) {
  if (!groupKey) return;
  const group = document.querySelector(`.nav-group[data-group="${groupKey}"]`);
  if (!group) return;
  group.classList.toggle("collapsed", !open);
  const header = group.querySelector(".nav-group-header");
  if (header) header.setAttribute("aria-expanded", open ? "true" : "false");
  if (persist) saveNavGroupStates();
}

function toggleNavGroup(groupKey) {
  if (!groupKey) return;
  const group = document.querySelector(`.nav-group[data-group="${groupKey}"]`);
  if (!group) return;
  setNavGroupOpen(groupKey, group.classList.contains("collapsed"), true);
}

function syncActiveNavGroupHighlights() {
  document.querySelectorAll(".nav-group[data-group]").forEach(group => {
    const hasActive = !!group.querySelector(".nav-btn.active");
    group.classList.toggle("has-active", hasActive);
  });
}

function initNavGroups() {
  const saved = loadNavGroupStates();
  document.querySelectorAll(".nav-group[data-group]").forEach(group => {
    const key = group.dataset.group;
    const hasActive = !!group.querySelector(".nav-btn.active");
    const open = hasActive ? true : (saved[key] !== false);
    setNavGroupOpen(key, open, false);
  });
  syncActiveNavGroupHighlights();
}

function switchTab(id, btn) {
  cancelRecordKey();
  const targetTab = document.getElementById("tab-" + id);
  if (!targetTab) return;
  const targetBtn = btn || document.querySelector(`.nav-btn[data-tab="${id}"]`);
  document.querySelectorAll(".tab").forEach(t => t.classList.remove("active"));
  document.querySelectorAll(".nav-btn").forEach(b => b.classList.remove("active"));
  targetTab.classList.add("active");
  if (targetBtn) {
    targetBtn.classList.add("active");
    const group = targetBtn.closest(".nav-group");
    if (group && group.classList.contains("collapsed")) {
      setNavGroupOpen(group.dataset.group, true, true);
    }
  }
  syncActiveNavGroupHighlights();
}

function setDirty(flag) {
  isDirty = !!flag;
  document.querySelectorAll(".js-save-btn").forEach(btn => {
    btn.classList.toggle("dirty", isDirty);
  });
}

function markDirty() {
  setDirty(true);
  refreshHotkeyConflicts();
  refreshGamepadConflicts();
}

function getStratagemIconSource(sOrId) {
  if (!sOrId) return "";
  if (typeof sOrId === "object") {
    if (sOrId.icon_source) return sOrId.icon_source;
    if (sOrId.id) {
      const found = findStratagemById(sOrId.id);
      if (found && found.icon_source) return found.icon_source;
    }
    return "";
  }
  const found = findStratagemById(String(sOrId));
  return (found && found.icon_source) ? found.icon_source : "";
}

function getStratagemIconUrls(id, iconSource) {
  if (!id || !iconSource) return { primary: "", fallback: "" };
  const st = state.status || {};
  const base = String(st.icon_asset_base || "https://hd2-data.local").replace(/\/+$/, "");
  const ver = Number(st.icon_version || 1);
  const enc = encodeURIComponent(id);
  if (iconSource === "wiki") {
    return {
      primary: `${base}/wiki_icons/${enc}.png?v=${ver}`,
      fallback: `${base}/icon_cache/${enc}.png?v=${ver}`
    };
  }
  if (iconSource === "cache") {
    return {
      primary: `${base}/icon_cache/${enc}.png?v=${ver}`,
      fallback: `${base}/wiki_icons/${enc}.png?v=${ver}`
    };
  }
  return { primary: "", fallback: "" };
}

function stratagemMonogram(s) {
  if (!s) return "+";
  const name = stratagemName(s).trim();
  if (!name) return "?";
  return name.slice(0, isEn() ? 2 : 1).toUpperCase();
}

function handleStratagemIconError(img) {
  if (!img) return;
  const fb = img.getAttribute("data-fallback-src");
  if (fb) {
    img.removeAttribute("data-fallback-src");
    img.src = fb;
    return;
  }
  const box = img.parentElement;
  const mono = img.getAttribute("data-mono") || "?";
  img.remove();
  if (box && !box.querySelector(".strat-icon-fallback")) {
    const span = document.createElement("span");
    span.className = "strat-icon-fallback";
    span.textContent = mono;
    box.appendChild(span);
  }
}

function renderStratagemIconHtml(sOrId, sizeClass = "strat-icon-pick", extraTitle = "") {
  const s = (sOrId && typeof sOrId === "object")
    ? sOrId
    : (sOrId ? findStratagemById(String(sOrId)) : null);
  const id = s ? s.id : (typeof sOrId === "string" ? sOrId : "");
  const color = (s && s.color) ? s.color : "";
  const colorCls = color ? ` c-${escapeHtml(color)}` : "";
  const isEmpty = !id;
  const emptyCls = isEmpty ? " is-empty" : "";
  const titleAttr = extraTitle ? ` title="${escapeHtml(extraTitle)}"` : "";
  const mono = isEmpty ? "+" : stratagemMonogram(s);
  const iconSource = isEmpty ? "" : getStratagemIconSource(s || id);
  const urls = getStratagemIconUrls(id, iconSource);

  if (urls.primary) {
    const fbAttr = urls.fallback ? ` data-fallback-src="${escapeHtml(urls.fallback)}"` : "";
    return `<span class="strat-icon ${escapeHtml(sizeClass)}${colorCls}"${titleAttr}>` +
      `<img src="${escapeHtml(urls.primary)}"${fbAttr} data-mono="${escapeHtml(mono)}" alt="" loading="lazy" decoding="async" onerror="handleStratagemIconError(this)" />` +
      `</span>`;
  }
  return `<span class="strat-icon ${escapeHtml(sizeClass)}${colorCls}${emptyCls}"${titleAttr}>` +
    `<span class="strat-icon-fallback">${escapeHtml(mono)}</span>` +
    `</span>`;
}

