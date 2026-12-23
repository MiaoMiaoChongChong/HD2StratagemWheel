function buildStratagemOptionsHtml(selectedId, excludeMission, sortedStratagems, filterQuery = "") {
  const d = dict();
  const locale = isEn() ? "en" : "zh";
  const list = Array.isArray(sortedStratagems)
    ? sortedStratagems
    : [...state.stratagems].sort((a, b) => stratagemName(a).localeCompare(stratagemName(b), locale));
  const q = String(filterQuery || "").trim().toLowerCase();

  const groups = { red: [], blue: [], green: [], yellow: [], other: [] };
  for (const s of list) {
    const isSelected = (s.id === selectedId);
    if (!isSelected) {
      if (excludeMission && s.color === "yellow") continue;
      if (q) {
        const hay = `${s.name_zh || ""} ${s.name_en || ""} ${s.code || ""} ${s.id || ""}`.toLowerCase();
        if (!hay.includes(q)) continue;
      }
    }
    const bucket = Object.prototype.hasOwnProperty.call(groups, s.color) ? s.color : "other";
    groups[bucket].push(s);
  }

  const groupMeta = [
    ["red", d.filterRed],
    ["blue", d.filterBlue],
    ["green", d.filterGreen],
    ["yellow", d.filterYellow],
    ["other", d.colorNames.other]
  ];

  let html = `<option value="">${escapeHtml(d.slotUnassigned)}</option>`;
  for (const [key, groupLabel] of groupMeta) {
    const items = groups[key];
    if (!items || items.length === 0) continue;
    html += `<optgroup label="${escapeHtml(groupLabel)}">`;
    for (const s of items) {
      const sel = (s.id === selectedId) ? "selected" : "";
      const label = `${stratagemName(s)} [${codeToArrows(s.code)}]`;
      html += `<option value="${escapeHtml(s.id)}" ${sel}>${escapeHtml(label)}</option>`;
    }
    html += `</optgroup>`;
  }
  return html;
}

function refreshSlotIconPreview(boxId, stratagemId) {
  const wrap = document.getElementById(boxId);
  if (!wrap) return;
  const s = findStratagemById(stratagemId);
  wrap.innerHTML = renderStratagemIconHtml(s || stratagemId || "", "strat-icon-sl", s ? stratagemName(s) : "");
}

function onLoadoutSlotChange(idx, val) {
  if (!state.config) return;
  if (!Array.isArray(state.config.loadout_slots)) state.config.loadout_slots = ["", "", "", ""];
  state.config.loadout_slots[idx] = val;
  refreshSlotIconPreview(`loadoutSlotIcon_${idx}`, val);
  markDirty();
}

function onCustomSlotChange(idx, val) {
  if (!state.config) return;
  if (!Array.isArray(state.config.custom_slots)) state.config.custom_slots = [];
  if (!state.config.custom_slots[idx]) {
    state.config.custom_slots[idx] = { stratagem_id: "", hotkey_vk: 0, hotkey_enabled: false };
  }
  state.config.custom_slots[idx].stratagem_id = val;
  refreshSlotIconPreview(`customSlotIcon_${idx}`, val);
  markDirty();
}

function onCustomSlotHotkeyToggle(idx, checked) {
  if (!state.config) return;
  if (!Array.isArray(state.config.custom_slots)) state.config.custom_slots = [];
  if (!state.config.custom_slots[idx]) {
    state.config.custom_slots[idx] = { stratagem_id: "", hotkey_vk: 0, hotkey_enabled: false };
  }
  state.config.custom_slots[idx].hotkey_enabled = !!checked;
  markDirty();
}

function clearSlotSearch() {
  const inp = document.getElementById("inpSlotSearch");
  if (inp) {
    inp.value = "";
    inp.focus();
  }
  renderSlots();
}

function renderSlots() {
  const c = state.config;
  if (!c) return;
  const d = dict();

  if (recordingTarget && recordingTarget.slotIdx >= 0) {
    recordingTarget = null;
  }

  const searchInp = document.getElementById("inpSlotSearch");
  const filterQuery = searchInp ? searchInp.value.trim().toLowerCase() : "";
  const clearBtn = document.getElementById("btnClearSlotSearch");
  if (clearBtn) clearBtn.style.display = filterQuery ? "inline-block" : "none";

  const locale = isEn() ? "en" : "zh";
  const sortedStratagems = [...state.stratagems].sort((a, b) =>
    stratagemName(a).localeCompare(stratagemName(b), locale)
  );

  const lBox = document.getElementById("loadoutSlotsBox");
  lBox.innerHTML = "";
  for (let i = 0; i < 4; i++) {
    const sid = c.loadout_slots[i] || "";
    const s = findStratagemById(sid);
    const row = document.createElement("div");
    row.className = "slot-row";
    row.style.gridTemplateColumns = "98px 1fr";
    row.innerHTML = `<div style="color:var(--gold);font-weight:600">${escapeHtml(d.loadoutSlotLabel(i + 1))}</div>
      <div class="slot-select-wrap">
        <span id="loadoutSlotIcon_${i}">${renderStratagemIconHtml(s || sid, "strat-icon-sl", s ? stratagemName(s) : "")}</span>
        <select onchange="onLoadoutSlotChange(${i}, this.value)">
          ${buildStratagemOptionsHtml(sid, true, sortedStratagems, filterQuery)}
        </select>
      </div>`;
    lBox.appendChild(row);
  }

  const cBox = document.getElementById("customSlotsBox");
  cBox.innerHTML = "";
  for (let i = 0; i < 6; i++) {
    const sl = c.custom_slots[i] || {stratagem_id:"", hotkey_vk:0, hotkey_enabled:false};
    const sid = sl.stratagem_id || "";
    const s = findStratagemById(sid);
    const row = document.createElement("div");
    row.className = "slot-row";
    row.innerHTML = `<div style="color:var(--blue);font-weight:600">${escapeHtml(d.customSlotLabel(i + 1))}</div>
      <div class="slot-select-wrap">
        <span id="customSlotIcon_${i}">${renderStratagemIconHtml(s || sid, "strat-icon-sl", s ? stratagemName(s) : "")}</span>
        <select onchange="onCustomSlotChange(${i}, this.value)">
          ${buildStratagemOptionsHtml(sid, false, sortedStratagems, filterQuery)}
        </select>
      </div>
      <div class="key-group">
        <button class="key-btn" style="min-width:108px" onclick="startRecordKey('custom', this, ${i}, true)">${escapeHtml(vkLabel(sl.hotkey_vk || 0))}</button>
        <button class="btn-clear-key" onclick="clearOptionalKey('custom', ${i})" title="${escapeHtml(d.btnClearKey)}">×</button>
      </div>
      <label style="display:flex;align-items:center;gap:5px;color:var(--muted);font-size:12px;">
        <input type="checkbox" ${sl.hotkey_enabled ? "checked" : ""} onchange="onCustomSlotHotkeyToggle(${i}, this.checked)" />${escapeHtml(d.slotEnable)}
      </label>`;
    cBox.appendChild(row);
  }
}

function renderDbTable() {
  const d = dict();
  const q = (document.getElementById("inpSearchDb").value || "").trim().toLowerCase();
  const cf = document.getElementById("selColorFilter").value;
  const tbody = document.getElementById("dbTableBody");
  tbody.innerHTML = "";
  for (const s of state.stratagems) {
    if (cf && s.color !== cf) continue;
    const hay = `${s.name_zh} ${s.name_en} ${s.code} ${s.id}`.toLowerCase();
    if (q && !hay.includes(q)) continue;
    const tr = document.createElement("tr");
    const primary = stratagemName(s);
    const subHtml = (!isEn() && s.name_zh && s.name_en)
      ? `<div style="font-size:11px;color:var(--muted)">${escapeHtml(s.name_en)}</div>`
      : "";
    const delBtn = (s.source !== "wiki")
      ? `<button class="btn danger" style="padding:3px 8px;font-size:11.5px" data-delete-id="${escapeHtml(s.id)}">${escapeHtml(d.deleteBtn)}</button>`
      : `<span style="color:var(--muted)">-</span>`;
    const iconTip = s.icon_source === "cache"
      ? (isEn() ? "In-game HUD icon" : "游戏内高清原图")
      : (s.icon_source === "wiki" ? (isEn() ? "Wiki SVG icon" : "Wiki 矢量图标") : (isEn() ? "No cached icon" : "尚未缓存图标"));
    tr.innerHTML = `
      <td>
        <div class="db-name-cell">
          ${renderStratagemIconHtml(s, "strat-icon-tb", iconTip)}
          <div class="db-name-text"><strong>${escapeHtml(primary)}</strong>${subHtml}</div>
        </div>
      </td>
      <td class="arrows">${escapeHtml(codeToArrows(s.code))}</td>
      <td><span class="badge c-${escapeHtml(s.color)}">${escapeHtml(colorName(s.color))}</span></td>
      <td style="color:var(--muted)">${escapeHtml(s.cooldown || "-")}</td>
      <td style="color:var(--muted)">${escapeHtml(sourceName(s.source))}</td>
      <td>${delBtn}</td>`;
    tbody.appendChild(tr);
  }
}

document.getElementById("dbTableBody").addEventListener("click", (e) => {
  const btn = e.target.closest("[data-delete-id]");
  if (!btn) return;
  postNative({ type: "delete_custom_stratagem", id: btn.getAttribute("data-delete-id") });
});

function onUnkDraftInput(el) {
  const code = el.getAttribute("data-unk-code");
  if (code) unknownDrafts.set(code, el.value);
}


function saveDiscovered(idx, code, color) {
  const inp = document.getElementById("unkName_" + idx);
  const name = (inp ? inp.value.trim() : "") || dict().unknownDefaultName(code);
  unknownDrafts.delete(code);
  postNative({
    type: "add_custom_stratagem",
    entry: isEn()
      ? { name_zh: "", name_en: name, code, color, source: "hud_discovered" }
      : { name_zh: name, name_en: name, code, color, source: "hud_discovered" }
  });
  showToast(dict().toastDiscoveredSaved(name));
}


function triggerWikiSync() {
  wikiSyncing = true;
  const btn = document.getElementById("btnSyncWiki");
  btn.disabled = true;
  btn.textContent = dict().syncingWikiBtn;
  postNative({ type: "sync_wiki" });
}

function appendNewCode(d) {
  if (newCodeStr.length >= 10) return;
  newCodeStr += d;
  document.getElementById("lblNewCode").textContent = codeToArrows(newCodeStr);
}
function clearNewCode() {
  newCodeStr = "";
  document.getElementById("lblNewCode").textContent = dict().codeEmpty;
}
function submitCustomStratagem() {
  const zh = document.getElementById("inpNewZh").value.trim();
  const en = document.getElementById("inpNewEn").value.trim();
  const color = document.getElementById("selNewColor").value;
  if ((!zh && !en) || newCodeStr.length < 2) {
    showToast(dict().toastCustomInvalid);
    return;
  }
  postNative({
    type: "add_custom_stratagem",
    entry: { name_zh: zh, name_en: en || zh, code: newCodeStr, color, source: "custom" }
  });
  document.getElementById("inpNewZh").value = "";
  document.getElementById("inpNewEn").value = "";
  clearNewCode();
  showToast(dict().toastCustomAdded);
}
