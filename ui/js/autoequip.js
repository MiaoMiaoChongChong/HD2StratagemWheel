function findStratagemById(id) {
  if (!id || !Array.isArray(state.stratagems)) return null;
  for (const s of state.stratagems) {
    if (s && s.id === id) return s;
  }
  return null;
}

function normalizeFourSlots(arr) {
  const out = ["", "", "", ""];
  if (Array.isArray(arr)) {
    for (let i = 0; i < 4 && i < arr.length; i++) {
      out[i] = typeof arr[i] === "string" ? arr[i] : "";
    }
  }
  return out;
}

function getLoadoutPresets() {
  const c = state.config;
  if (c) {
    if (!Array.isArray(c.loadout_presets) || c.loadout_presets.length === 0) {
      const defId = c.active_loadout_preset_id || "default_loadout";
      c.loadout_presets = [{
        id: defId,
        name: dict().aePresetDefaultName,
        slots: normalizeFourSlots(c.loadout_slots)
      }];
      c.active_loadout_preset_id = defId;
    }
    return c.loadout_presets;
  }
  return [{
    id: "default_loadout",
    name: dict().aePresetDefaultName,
    slots: ["", "", "", ""]
  }];
}

function getActiveLoadoutPreset() {
  const presets = getLoadoutPresets();
  const activeId = (state.config && state.config.active_loadout_preset_id) || "";
  for (const p of presets) {
    if (p && p.id === activeId) {
      p.slots = normalizeFourSlots(p.slots);
      return p;
    }
  }
  const first = presets[0];
  if (first) first.slots = normalizeFourSlots(first.slots);
  return first;
}

function resetDeleteLoadoutPresetArm() {
  deleteLoadoutPresetArmed = false;
  if (deleteLoadoutPresetTimer) {
    clearTimeout(deleteLoadoutPresetTimer);
    deleteLoadoutPresetTimer = null;
  }
  const btn = document.getElementById("btnDeleteLoadoutPreset");
  if (btn) {
    btn.classList.remove("confirm-armed");
    btn.textContent = dict().btnDeleteLoadoutPreset;
  }
}

function resetBatchDeletePresetsArm() {
  batchDeletePresetsArmed = false;
  if (batchDeletePresetsTimer) {
    clearTimeout(batchDeletePresetsTimer);
    batchDeletePresetsTimer = null;
  }
  const btn = document.getElementById("btnBatchDeletePresets");
  if (btn) {
    btn.classList.remove("confirm-armed");
    btn.textContent = dict().btnAeBatchDelete(aeBatchSelectedIds.size);
  }
}

function toggleAeBatchMode() {
  aeBatchMode = !aeBatchMode;
  resetBatchDeletePresetsArm();
  if (!aeBatchMode) {
    aeBatchSelectedIds.clear();
  }
  renderAutoEquip();
}

function exitAeBatchMode() {
  if (!aeBatchMode) return;
  aeBatchMode = false;
  aeBatchSelectedIds.clear();
  resetBatchDeletePresetsArm();
  renderAutoEquip();
}

function toggleAeBatchItem(id) {
  if (!id) return;
  resetBatchDeletePresetsArm();
  if (aeBatchSelectedIds.has(id)) {
    aeBatchSelectedIds.delete(id);
  } else {
    aeBatchSelectedIds.add(id);
  }
  renderAutoEquip();
}

function selectAllAePresets() {
  resetBatchDeletePresetsArm();
  for (const p of getLoadoutPresets()) {
    if (p && p.id) aeBatchSelectedIds.add(p.id);
  }
  renderAutoEquip();
}

function clearAeBatchSelection() {
  resetBatchDeletePresetsArm();
  aeBatchSelectedIds.clear();
  renderAutoEquip();
}

function batchCopyLoadoutShareCodes() {
  const presets = getLoadoutPresets();
  const ids = presets.filter(p => p && aeBatchSelectedIds.has(p.id)).map(p => p.id);
  if (ids.length === 0) {
    showToast(dict().toastAeBatchEmptySelection);
    return;
  }
  postNative({ type: "copy_loadout_share_codes", ids });
}

function batchDeleteLoadoutPresets() {
  if (!state.config) return;
  const presets = getLoadoutPresets();
  const ids = presets.filter(p => p && aeBatchSelectedIds.has(p.id)).map(p => p.id);
  if (ids.length === 0) {
    showToast(dict().toastAeBatchEmptySelection);
    return;
  }
  if (ids.length >= presets.length) {
    resetBatchDeletePresetsArm();
    showToast(dict().toastAeBatchKeepOne);
    return;
  }
  const btn = document.getElementById("btnBatchDeletePresets");
  if (!batchDeletePresetsArmed) {
    batchDeletePresetsArmed = true;
    if (btn) {
      btn.classList.add("confirm-armed");
      btn.textContent = dict().btnAeBatchDeleteConfirm(ids.length);
    }
    if (batchDeletePresetsTimer) clearTimeout(batchDeletePresetsTimer);
    batchDeletePresetsTimer = setTimeout(() => {
      resetBatchDeletePresetsArm();
    }, 3500);
    return;
  }
  resetBatchDeletePresetsArm();
  aePickerSlot = -1;
  for (const id of ids) aeBatchSelectedIds.delete(id);
  pendingPresetSyncCount++;
  postNative({ type: "delete_loadout_presets", ids });
}

function autoSizeShareTextarea() {
  const ta = document.getElementById("inpLoadoutShareCode");
  if (!ta) return;
  ta.style.height = "auto";
  const next = Math.min(92, Math.max(32, ta.scrollHeight));
  ta.style.height = `${next}px`;
}

function renderAutoEquipIconBadge() {
  const chip = document.getElementById("aeIconReadyChip");
  const dot = document.getElementById("aeIconReadyDot");
  const textEl = document.getElementById("aeIconReadyText");
  if (!chip || !textEl) return;
  const d = dict();
  const st = state.status || {};
  const cached = Number(st.cached_icon_count || 0);
  const wiki = Number(st.wiki_icon_count || 0);
  const ready = (cached + wiki) > 0;
  chip.classList.toggle("ok", ready);
  chip.classList.toggle("warn", !ready);
  if (dot) {
    dot.classList.toggle("ok", ready);
    dot.classList.toggle("warn", !ready);
  }
  textEl.textContent = ready ? d.aeIconReady(cached, wiki) : d.aeIconMissing;
}

function renderAutoEquip() {
  const d = dict();
  const presets = getLoadoutPresets();
  const active = getActiveLoadoutPreset();
  if (!active) return;

  if (lastActiveLoadoutPresetId !== null && lastActiveLoadoutPresetId !== active.id) {
    resetDeleteLoadoutPresetArm();
  }
  lastActiveLoadoutPresetId = active.id;

  const validPresetIds = new Set(presets.map(p => p && p.id).filter(Boolean));
  for (const id of Array.from(aeBatchSelectedIds)) {
    if (!validPresetIds.has(id)) aeBatchSelectedIds.delete(id);
  }
  if (aeBatchSelectedIds.size === 0 && batchDeletePresetsArmed) {
    resetBatchDeletePresetsArm();
  }

  const toggleBatchBtn = document.getElementById("btnToggleAeBatch");
  if (toggleBatchBtn) {
    toggleBatchBtn.classList.toggle("batch-active", aeBatchMode);
    toggleBatchBtn.textContent = aeBatchMode ? d.btnAeBatchModeExit : d.btnAeBatchMode;
  }
  const batchBar = document.getElementById("aeBatchBar");
  if (batchBar) {
    batchBar.style.display = aeBatchMode ? "flex" : "none";
    const cnt = aeBatchSelectedIds.size;
    const cntEl = document.getElementById("aeBatchCountText");
    if (cntEl) {
      cntEl.textContent = d.aeBatchCount(cnt, presets.length);
      cntEl.classList.toggle("ok", cnt > 0);
    }
    const shareBtn = document.getElementById("btnBatchSharePresets");
    if (shareBtn) {
      shareBtn.disabled = cnt === 0;
      shareBtn.textContent = d.btnAeBatchShare(cnt);
    }
    const delBatchBtn = document.getElementById("btnBatchDeletePresets");
    if (delBatchBtn) {
      delBatchBtn.disabled = cnt === 0;
      delBatchBtn.textContent = batchDeletePresetsArmed
        ? d.btnAeBatchDeleteConfirm(cnt)
        : d.btnAeBatchDelete(cnt);
      delBatchBtn.classList.toggle("confirm-armed", batchDeletePresetsArmed);
    }
  }

  const listEl = document.getElementById("aePresetList");
  if (listEl) {
    listEl.innerHTML = presets.map(p => {
      const slots = normalizeFourSlots(p.slots);
      const isAct = p.id === active.id;
      const isChecked = aeBatchMode && aeBatchSelectedIds.has(p.id);
      const thumbsHtml = slots.map(sid => {
        const s = findStratagemById(sid);
        const tip = s ? stratagemName(s) : d.aeSlotEmptyTag;
        return renderStratagemIconHtml(s || "", "strat-icon-sm", tip);
      }).join("");
      const checkHtml = aeBatchMode ? `<span class="ae-check-box" aria-hidden="true">✓</span>` : "";
      const cls = `ae-preset-pill${isAct ? " active" : ""}${isChecked ? " batch-selected" : ""}`;
      return `<button type="button" class="${cls}" data-ae-preset-id="${escapeHtml(p.id)}" title="${escapeHtml(aeBatchMode ? d.aeBatchItemHint : d.aePresetItemHint)}">
        ${checkHtml}
        <span>${escapeHtml(p.name || d.aePresetDefaultName)}</span>
        <span class="ae-preset-thumbs">${thumbsHtml}</span>
      </button>`;
    }).join("");
  }

  const delBtn = document.getElementById("btnDeleteLoadoutPreset");
  if (delBtn) {
    if (presets.length <= 1) resetDeleteLoadoutPresetArm();
    delBtn.disabled = presets.length <= 1;
  }

  const activeSlots = normalizeFourSlots(active.slots);
  const filledCount = activeSlots.filter(id => !!id).length;

  const titleEl = document.getElementById("aeActivePresetTitle");
  if (titleEl) titleEl.textContent = active.name || d.aePresetDefaultName;

  const filledEl = document.getElementById("aeSlotsFilledBadge");
  if (filledEl) {
    filledEl.textContent = d.aeSlotsFilled(filledCount);
    filledEl.classList.toggle("ok", filledCount === 4);
  }

  const gridEl = document.getElementById("aeSlotsGrid");
  if (gridEl) {
    gridEl.innerHTML = activeSlots.map((sid, idx) => {
      const s = findStratagemById(sid);
      const isPicking = aePickerSlot === idx;
      const isEmpty = !sid;
      const colorCls = s && s.color ? ` color-${escapeHtml(s.color)}` : "";
      const cardCls = `ae-slot-card${isEmpty ? " empty" : colorCls}${isPicking ? " picking" : ""}`;
      const catBadge = s
        ? `<span class="badge c-${escapeHtml(s.color)}">${escapeHtml(colorName(s.color))}</span>`
        : `<span class="badge" style="background:rgba(139,151,171,0.14);color:var(--muted);">${escapeHtml(d.aeSlotEmptyTag)}</span>`;
      const clearBtn = !isEmpty
        ? `<button type="button" class="ae-slot-clear" data-ae-clear-slot="${idx}" title="${escapeHtml(d.aeClearSlotTitle)}">×</button>`
        : "";
      let bodyHtml = "";
      if (s) {
        const primary = stratagemName(s);
        const subHtml = (!isEn() && s.name_zh && s.name_en && s.name_zh !== s.name_en)
          ? `<div class="ae-slot-sub">${escapeHtml(s.name_en)}</div>`
          : "";
        bodyHtml = `
          <div class="ae-slot-body">
            ${renderStratagemIconHtml(s, "strat-icon-card", primary)}
            <div class="ae-slot-meta">
              <div class="ae-slot-name">${escapeHtml(primary)}</div>
              ${subHtml}
              <div class="arrows ae-slot-arrows">${escapeHtml(codeToArrows(s.code))}</div>
            </div>
          </div>`;
      } else if (sid) {
        bodyHtml = `
          <div class="ae-slot-body">
            ${renderStratagemIconHtml(sid, "strat-icon-card", sid)}
            <div class="ae-slot-meta">
              <div class="ae-slot-name" style="color:var(--muted);">${escapeHtml(d.aeSlotUnknown)}</div>
              <div class="ae-slot-sub">${escapeHtml(sid)}</div>
            </div>
          </div>`;
      } else {
        bodyHtml = `
          <div class="ae-slot-body">
            ${renderStratagemIconHtml("", "strat-icon-card", d.aeSlotEmptyTag)}
            <div class="ae-slot-empty-hint" style="text-align:left;padding:0;">${escapeHtml(d.aeSlotClickHint)}</div>
          </div>`;
      }
      return `<div class="${cardCls}" data-ae-slot="${idx}">
        <div class="ae-slot-top">
          <div style="display:flex;align-items:center;gap:6px;min-width:0;">
            <span class="ae-slot-num">${escapeHtml(d.aeSlotNum(idx + 1))}</span>
            ${catBadge}
          </div>
          ${clearBtn}
        </div>
        ${bodyHtml}
      </div>`;
    }).join("");
  }

  const drawer = document.getElementById("aePickerDrawer");
  if (drawer) {
    if (aePickerSlot >= 0 && aePickerSlot < 4) {
      drawer.classList.add("open");
      const pickerTitle = document.getElementById("aePickerTitle");
      if (pickerTitle) pickerTitle.textContent = d.aePickerTitle(aePickerSlot + 1);
      syncAeColorPillState();
      renderAePickerGrid();
    } else {
      drawer.classList.remove("open");
    }
  }

  renderAutoEquipIconBadge();
}

function syncAeColorPillState() {
  const pillsWrap = document.getElementById("aePickerColorPills");
  if (!pillsWrap) return;
  pillsWrap.querySelectorAll("[data-ae-color]").forEach(btn => {
    btn.classList.toggle("active", (btn.getAttribute("data-ae-color") || "") === aePickerColor);
  });
}

function renderAePickerGrid() {
  const grid = document.getElementById("aePickerGrid");
  if (!grid) return;
  const d = dict();
  const active = getActiveLoadoutPreset();
  const activeSlots = active ? normalizeFourSlots(active.slots) : ["", "", "", ""];

  const searchInp = document.getElementById("inpAePickerSearch");
  const rawQ = searchInp ? searchInp.value.trim() : "";
  const q = rawQ.toLowerCase();
  const qCompact = q.replace(/\s+/g, "");
  const clearBtn = document.getElementById("btnClearAeSearch");
  if (clearBtn) clearBtn.style.display = rawQ ? "inline-block" : "none";

  const tokens = q ? q.split(/\s+/).filter(Boolean) : [];
  const colorRank = { red: 0, blue: 1, green: 2 };
  const locale = isEn() ? "en" : "zh";

  const filtered = (Array.isArray(state.stratagems) ? state.stratagems : [])
    .filter(s => {
      if (!s || s.color === "yellow") return false;
      if (aePickerColor && s.color !== aePickerColor) return false;
      if (tokens.length > 0) {
        const arrowsSpaced = codeToArrows(s.code);
        const arrowsCompact = arrowsSpaced.replace(/\s+/g, "");
        const hay = `${s.name_zh || ""} ${s.name_en || ""} ${s.id || ""} ${s.code || ""} ${arrowsSpaced} ${arrowsCompact}`.toLowerCase();
        const matchTokens = tokens.every(tok => hay.includes(tok));
        const matchCompact = qCompact.length > 0 && (arrowsCompact.includes(qCompact) || String(s.code || "").toLowerCase().includes(qCompact));
        if (!matchTokens && !matchCompact) return false;
      }
      return true;
    })
    .sort((a, b) => {
      if (!aePickerColor) {
        const ra = Object.prototype.hasOwnProperty.call(colorRank, a.color) ? colorRank[a.color] : 3;
        const rb = Object.prototype.hasOwnProperty.call(colorRank, b.color) ? colorRank[b.color] : 3;
        if (ra !== rb) return ra - rb;
      }
      return stratagemName(a).localeCompare(stratagemName(b), locale);
    });

  if (filtered.length === 0) {
    grid.innerHTML = `<div class="ae-picker-empty">${escapeHtml(d.aePickerEmpty)}</div>`;
    return;
  }

  grid.innerHTML = filtered.map(s => {
    const existingIdx = activeSlots.indexOf(s.id);
    const isCurrent = existingIdx >= 0 && existingIdx === aePickerSlot;
    const isOther = existingIdx >= 0 && existingIdx !== aePickerSlot;
    const colorCls = s.color ? ` color-${escapeHtml(s.color)}` : "";
    const stateCls = isCurrent ? " in-current" : (isOther ? " in-other" : "");
    const tagHtml = isCurrent
      ? `<span class="ae-picked-tag">${escapeHtml(d.aePickedCurrent)}</span>`
      : (isOther ? `<span class="ae-picked-tag other">${escapeHtml(d.aePickedOther(existingIdx + 1))}</span>` : "");
    const primary = stratagemName(s);
    const subHtml = (!isEn() && s.name_zh && s.name_en && s.name_zh !== s.name_en)
      ? `<div class="ae-pick-sub">${escapeHtml(s.name_en)}</div>`
      : "";
    return `<button type="button" class="ae-pick-item${colorCls}${stateCls}" data-ae-pick-id="${escapeHtml(s.id)}">
      ${renderStratagemIconHtml(s, "strat-icon-pick", primary)}
      <div class="ae-pick-body">
        <div class="ae-pick-top">
          <span class="ae-pick-name">${escapeHtml(primary)}</span>
          ${tagHtml}
        </div>
        ${subHtml}
        <div class="arrows ae-pick-arrows">${escapeHtml(codeToArrows(s.code))}</div>
      </div>
    </button>`;
  }).join("");
}

function selectLoadoutPreset(id) {
  if (!id || !state.config) return;
  const active = getActiveLoadoutPreset();
  if (active && active.id === id) return;
  resetDeleteLoadoutPresetArm();
  state.config.active_loadout_preset_id = id;
  pendingPresetSyncCount++;
  renderAutoEquip();
  postNative({ type: "select_loadout_preset", id });
}

function createLoadoutPreset() {
  if (!state.config) return;
  const inp = document.getElementById("inpLoadoutPresetName");
  const name = inp ? inp.value.trim() : "";
  const active = getActiveLoadoutPreset();
  const slots = active ? normalizeFourSlots(active.slots) : ["", "", "", ""];
  resetDeleteLoadoutPresetArm();
  pendingPresetSyncCount++;
  postNative({ type: "create_loadout_preset", name, slots });
  if (inp) inp.value = "";
}

function renameActiveLoadoutPreset() {
  if (!state.config) return;
  const active = getActiveLoadoutPreset();
  if (!active) return;
  const inp = document.getElementById("inpLoadoutPresetName");
  const name = inp ? inp.value.trim() : "";
  if (!name) {
    showToast(dict().toastLoadoutPresetNameEmpty);
    if (inp) inp.focus();
    return;
  }
  resetDeleteLoadoutPresetArm();
  active.name = name;
  pendingPresetSyncCount++;
  renderAutoEquip();
  postNative({ type: "rename_loadout_preset", id: active.id, name });
  if (inp) inp.value = "";
}

function deleteActiveLoadoutPreset() {
  const presets = getLoadoutPresets();
  if (!state.config || presets.length <= 1) return;
  const active = getActiveLoadoutPreset();
  if (!active) return;
  const btn = document.getElementById("btnDeleteLoadoutPreset");
  if (!deleteLoadoutPresetArmed) {
    deleteLoadoutPresetArmed = true;
    if (btn) {
      btn.classList.add("confirm-armed");
      btn.textContent = dict().btnDeleteLoadoutPresetConfirm;
    }
    if (deleteLoadoutPresetTimer) clearTimeout(deleteLoadoutPresetTimer);
    deleteLoadoutPresetTimer = setTimeout(() => {
      resetDeleteLoadoutPresetArm();
    }, 3500);
    return;
  }
  resetDeleteLoadoutPresetArm();
  aePickerSlot = -1;
  pendingPresetSyncCount++;
  postNative({ type: "delete_loadout_preset", id: active.id });
}

function importHudToLoadoutPreset() {
  const active = getActiveLoadoutPreset();
  if (!active) return;
  pendingPresetSyncCount++;
  postNative({ type: "import_hud_to_loadout_preset", id: active.id });
}

function syncLoadoutPresetTo46() {
  const active = getActiveLoadoutPreset();
  if (!active) return;
  pendingPresetSyncCount++;
  pendingSync46 = true;
  postNative({ type: "sync_loadout_preset_to_46", id: active.id });
}

function copyLoadoutShareCode() {
  const active = getActiveLoadoutPreset();
  if (!active) return;
  postNative({ type: "copy_loadout_share_code", id: active.id });
}

function importLoadoutShareCode() {
  const inp = document.getElementById("inpLoadoutShareCode");
  const raw = inp ? inp.value.trim() : "";
  if (!raw) {
    showToast(dict().toastShareCodeEmpty);
    if (inp) inp.focus();
    return;
  }
  pendingPresetSyncCount++;
  postNative({ type: "import_loadout_share_code", code: raw });
}

function openAePicker(slotIdx) {
  if (slotIdx < 0 || slotIdx > 3) return;
  if (aePickerSlot === slotIdx) {
    closeAePicker();
    return;
  }
  aePickerSlot = slotIdx;
  const searchInp = document.getElementById("inpAePickerSearch");
  if (searchInp) searchInp.value = "";
  renderAutoEquip();
  if (searchInp) {
    searchInp.focus();
  }
}

function closeAePicker() {
  aePickerSlot = -1;
  renderAutoEquip();
}

function setAePickerColor(color) {
  aePickerColor = color || "";
  syncAeColorPillState();
  renderAePickerGrid();
}

function clearAePickerSearch() {
  const inp = document.getElementById("inpAePickerSearch");
  if (inp) {
    inp.value = "";
    inp.focus();
  }
  renderAePickerGrid();
}

function clearAeSlot(slotIdx) {
  if (slotIdx < 0 || slotIdx > 3 || !state.config) return;
  const active = getActiveLoadoutPreset();
  if (!active) return;
  const slots = normalizeFourSlots(active.slots);
  if (!slots[slotIdx]) return;
  slots[slotIdx] = "";
  active.slots = slots;
  pendingPresetSyncCount++;
  renderAutoEquip();
  postNative({ type: "update_loadout_preset_slots", id: active.id, slots });
}

function pickAeStratagem(stratagemId) {
  if (!stratagemId || aePickerSlot < 0 || aePickerSlot > 3 || !state.config) return;
  const active = getActiveLoadoutPreset();
  if (!active) return;
  const slots = normalizeFourSlots(active.slots);
  const existingIdx = slots.indexOf(stratagemId);
  if (existingIdx >= 0 && existingIdx !== aePickerSlot) {
    const prev = slots[aePickerSlot] || "";
    slots[aePickerSlot] = stratagemId;
    slots[existingIdx] = prev;
    showToast(dict().toastAeSwapped(aePickerSlot + 1, existingIdx + 1));
  } else {
    slots[aePickerSlot] = stratagemId;
  }
  active.slots = slots;
  pendingPresetSyncCount++;
  postNative({ type: "update_loadout_preset_slots", id: active.id, slots });

  let nextEmpty = -1;
  for (let offset = 1; offset <= 3; offset++) {
    const cand = (aePickerSlot + offset) % 4;
    if (!slots[cand]) {
      nextEmpty = cand;
      break;
    }
  }
  const searchInp = document.getElementById("inpAePickerSearch");
  if (nextEmpty >= 0) {
    aePickerSlot = nextEmpty;
    if (searchInp) searchInp.value = "";
    renderAutoEquip();
    if (searchInp) searchInp.focus();
  } else {
    aePickerSlot = -1;
    renderAutoEquip();
  }
}

document.getElementById("aePresetList").addEventListener("click", (e) => {
  const pill = e.target.closest("[data-ae-preset-id]");
  if (!pill) return;
  const pid = pill.getAttribute("data-ae-preset-id");
  if (aeBatchMode) {
    toggleAeBatchItem(pid);
    return;
  }
  if (e.ctrlKey || e.metaKey) {
    aeBatchMode = true;
    aeBatchSelectedIds.add(pid);
    renderAutoEquip();
    return;
  }
  selectLoadoutPreset(pid);
});

document.getElementById("aeSlotsGrid").addEventListener("click", (e) => {
  const clearBtn = e.target.closest("[data-ae-clear-slot]");
  if (clearBtn) {
    e.stopPropagation();
    clearAeSlot(Number(clearBtn.getAttribute("data-ae-clear-slot")));
    return;
  }
  const card = e.target.closest("[data-ae-slot]");
  if (!card) return;
  openAePicker(Number(card.getAttribute("data-ae-slot")));
});

document.getElementById("aePickerGrid").addEventListener("click", (e) => {
  const item = e.target.closest("[data-ae-pick-id]");
  if (!item) return;
  pickAeStratagem(item.getAttribute("data-ae-pick-id"));
});

document.addEventListener("keydown", (e) => {
  if (recordingTarget) return;
  if (e.key === "Escape") {
    const tab = document.getElementById("tab-autoequip");
    if (tab && tab.classList.contains("active")) {
      if (aePickerSlot >= 0) {
        e.preventDefault();
        closeAePicker();
      } else if (aeBatchMode) {
        e.preventDefault();
        exitAeBatchMode();
      }
    }
  }
});

