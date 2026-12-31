function gpButtonLabel(btnId) {
  const d = dict();
  const key = "gpBtn" + btnId;
  return (typeof d[key] === "string") ? d[key] : ("Button " + btnId);
}

function refreshGamepadConflicts() {
  const banner = document.getElementById("gamepadConflictBanner");
  if (!banner) return;
  const d = dict();
  const gp = (state.config && state.config.gamepad) ? state.config.gamepad : {};
  const openBtn = numVal("selGpOpenBtn", gp.open_button ?? 1);
  const confirmBtn = numVal("selGpConfirmBtn", gp.confirm_button ?? 0);
  const repeatBtn = numVal("selGpRepeatBtn", gp.repeat_last_button ?? 0);

  const bindings = [];
  if (openBtn > 0) bindings.push([openBtn, d.gpConflictOpen]);
  if (confirmBtn > 0 && confirmBtn !== openBtn) bindings.push([confirmBtn, d.gpConflictConfirm]);
  if (repeatBtn > 0) bindings.push([repeatBtn, d.gpConflictRepeat]);

  const byBtn = new Map();
  for (const [btn, label] of bindings) {
    if (!byBtn.has(btn)) byBtn.set(btn, []);
    byBtn.get(btn).push(label);
  }

  const conflicts = [];
  for (const [btn, labels] of byBtn.entries()) {
    if (labels.length > 1) {
      conflicts.push(d.conflictEntry(gpButtonLabel(btn), labels));
    }
  }

  if (conflicts.length === 0) {
    banner.style.display = "none";
    banner.innerHTML = "";
    return;
  }

  banner.innerHTML = `<span>⚠</span><span><strong>${escapeHtml(d.gpConflictBannerTitle)}</strong>${escapeHtml(conflicts.join(d.conflictJoiner))}</span>`;
  banner.style.display = "flex";
}

function collectGamepadForm() {
  return {
    enabled: document.getElementById("chkGpEnabled").checked,
    open_button: numVal("selGpOpenBtn", 1),
    open_behavior: document.getElementById("selGpOpenBehavior").value === "toggle" ? "toggle" : "hold",
    select_stick: numVal("selGpStick", 0),
    confirm_button: numVal("selGpConfirmBtn", 0),
    repeat_last_button: numVal("selGpRepeatBtn", 0),
    stick_deadzone: numVal("rngGpDeadzone", 0.28),
    aim_crosshair_on_lt: document.getElementById("chkGpAimLt").checked
  };
}

function renderGamepadStatus() {
  const chip = document.getElementById("gpStatusChip");
  const dot = document.getElementById("gpStatusDot");
  const textEl = document.getElementById("gpStatusText");
  if (!chip || !textEl) return;
  const d = dict();
  const st = state.status || {};
  if (st.gamepad_available === false) {
    chip.classList.remove("ok");
    chip.classList.add("warn");
    if (dot) { dot.classList.remove("ok"); dot.classList.add("warn"); }
    textEl.textContent = d.gpStatusUnavailable;
  } else if (st.gamepad_connected) {
    const idx = Number(st.gamepad_index);
    const slotNum = (Number.isInteger(idx) && idx >= 0) ? (idx + 1) : 1;
    chip.classList.remove("warn");
    chip.classList.add("ok");
    if (dot) { dot.classList.remove("warn"); dot.classList.add("ok"); }
    textEl.textContent = d.gpStatusConnected(slotNum);
  } else {
    chip.classList.remove("ok", "warn");
    if (dot) dot.classList.remove("ok", "warn");
    textEl.textContent = d.gpStatusDisconnected;
  }
}

function refreshHotkeyConflicts() {
  const banners = document.querySelectorAll(".js-hotkey-conflict-banner");
  const c = state.config;
  if (!c || !banners.length) {
    banners.forEach(b => { b.style.display = "none"; b.innerHTML = ""; });
    return;
  }
  const d = dict();
  const triggerMode = numVal("selTriggerMode", c.trigger_mode ?? 0);
  const bindings = [];
  const addBinding = (vk, label) => {
    const n = Number(vk || 0);
    if (n > 0) bindings.push([n, label]);
  };

  addBinding(c.open_key_vk, d.conflictOpenKey);
  if (triggerMode === 3) {
    addBinding(4, d.conflictMouseTrigger);
  } else if (triggerMode === 4) {
    addBinding(5, d.conflictMouseTrigger);
  } else if (triggerMode === 5) {
    addBinding(6, d.conflictMouseTrigger);
  } else if (triggerMode === 6) {
    addBinding(c.trigger_custom_vk || 32, d.conflictCustomTrigger);
  }
  addBinding(c.repeat_last_hotkey_vk, d.conflictRepeatLast);
  addBinding(c.loadout_scan_hotkey_vk, d.conflictLoadoutScan);
  addBinding(c.loadout_equip_hotkey_vk, d.conflictLoadoutEquip);
  if (c.crosshair) {
    addBinding(c.crosshair.toggle_hotkey_vk, d.conflictCrosshairToggle);
  }
  if (Array.isArray(c.custom_slots)) {
    for (let i = 0; i < c.custom_slots.length; i++) {
      const sl = c.custom_slots[i];
      if (sl && sl.hotkey_enabled && sl.hotkey_vk) {
        addBinding(sl.hotkey_vk, d.conflictCustomSlot(i + 1));
      }
    }
  }

  const byVk = new Map();
  for (const [vk, label] of bindings) {
    if (!byVk.has(vk)) byVk.set(vk, []);
    byVk.get(vk).push(label);
  }

  const conflicts = [];
  for (const [vk, labels] of byVk.entries()) {
    if (labels.length > 1) {
      conflicts.push(d.conflictEntry(vkLabel(vk), labels));
    }
  }

  if (conflicts.length === 0) {
    banners.forEach(b => {
      b.style.display = "none";
      b.innerHTML = "";
    });
    return;
  }

  const html = `<span>⚠</span><span><strong>${escapeHtml(d.conflictBannerTitle)}</strong>${escapeHtml(conflicts.join(d.conflictJoiner))}</span>`;
  banners.forEach(b => {
    b.innerHTML = html;
    b.style.display = "flex";
  });
}

function updateWikiIconsProgressUi() {
  const d = dict();
  const st = state.status || {};
  const busy = !!(wikiIconsFetching || st.wiki_icons_busy);
  const done = Number(st.wiki_icons_done || 0);
  const total = Number(st.wiki_icons_total || 0);

  const iconBtn = document.getElementById("btnFetchWikiIcons");
  if (iconBtn) {
    iconBtn.disabled = busy;
    iconBtn.textContent = busy ? d.fetchingWikiIconsBtn : d.fetchWikiIconsBtn;
  }
  const shortBtn = document.getElementById("btnFetchWikiIconsShort");
  if (shortBtn) {
    shortBtn.disabled = busy;
    shortBtn.textContent = busy ? d.fetchingWikiIconsBtn : d.fetchWikiIconsShortBtn;
  }
  const aeIconBtn = document.getElementById("btnFetchWikiIconsAutoEquip");
  if (aeIconBtn) {
    aeIconBtn.disabled = busy;
    aeIconBtn.textContent = busy ? d.fetchingWikiIconsBtn : d.fetchWikiIconsBtn;
  }
  const cancelBtns = [
    document.getElementById("btnCancelWikiIcons"),
    document.getElementById("btnCancelWikiIconsAutoEquip")
  ];
  for (const cancelBtn of cancelBtns) {
    if (!cancelBtn) continue;
    cancelBtn.style.display = busy ? "inline-block" : "none";
    cancelBtn.disabled = !busy || wikiIconsCancelling;
    cancelBtn.textContent = wikiIconsCancelling ? d.cancellingBtn : d.btnCancel;
  }

  const progressGroups = [
    [
      document.getElementById("wikiIconsProgressWrap"),
      document.getElementById("wikiIconsProgressText"),
      document.getElementById("wikiIconsProgressPct"),
      document.getElementById("wikiIconsProgressBar")
    ],
    [
      document.getElementById("aeWikiIconsProgressWrap"),
      document.getElementById("aeWikiIconsProgressText"),
      document.getElementById("aeWikiIconsProgressPct"),
      document.getElementById("aeWikiIconsProgressBar")
    ]
  ];

  if (!busy) {
    wikiIconsCancelling = false;
    for (const [wrap, , , barEl] of progressGroups) {
      if (wrap) wrap.style.display = "none";
      if (barEl) {
        barEl.classList.remove("indeterminate");
        barEl.style.width = "0%";
      }
    }
    return;
  }

  let statusText = "";
  let pctText = "...";
  let widthPct = "100%";
  let indeterminate = true;
  if (total > 0) {
    const clampedDone = Math.max(0, Math.min(done, total));
    const pct = Math.round((clampedDone / total) * 100);
    statusText = wikiIconsCancelling
      ? d.wikiIconsCancellingText(clampedDone, total)
      : d.wikiIconsProgressText(clampedDone, total);
    pctText = `${pct}%`;
    widthPct = `${pct}%`;
    indeterminate = false;
  } else {
    statusText = wikiIconsCancelling ? d.wikiIconsCancellingPrep : d.wikiIconsPreparingText;
  }

  for (const [wrap, textEl, pctEl, barEl] of progressGroups) {
    if (!wrap) continue;
    wrap.style.display = "block";
    if (textEl) textEl.textContent = statusText;
    if (pctEl) pctEl.textContent = pctText;
    if (barEl) {
      barEl.classList.toggle("indeterminate", indeterminate);
      barEl.style.width = widthPct;
    }
  }
}

function applyLanguageUi() {
  const d = dict();
  document.documentElement.lang = currentLang;
  document.title = d.pageTitle;
  document.body.classList.toggle("lang-en", isEn());

  document.querySelectorAll("[data-i18n]").forEach(el => {
    const key = el.getAttribute("data-i18n");
    if (typeof d[key] === "string") el.textContent = d[key];
  });
  document.querySelectorAll("[data-i18n-placeholder]").forEach(el => {
    const key = el.getAttribute("data-i18n-placeholder");
    if (typeof d[key] === "string") el.placeholder = d[key];
  });

  document.getElementById("btnLangZh").classList.toggle("active", !isEn());
  document.getElementById("btnLangEn").classList.toggle("active", isEn());
  document.getElementById("selLanguage").value = currentLang;
  document.getElementById("dbBadgeLabel").textContent = d.dbBadge;
  document.getElementById("elevBadge").textContent = d.elevBadge;

  const syncBtn = document.getElementById("btnSyncWiki");
  syncBtn.disabled = wikiSyncing;
  syncBtn.textContent = wikiSyncing ? d.syncingWikiBtn : d.syncWikiBtn;

  if (deleteProfileArmed) {
    const delBtn = document.getElementById("btnDeleteProfile");
    if (delBtn) delBtn.textContent = d.btnDeleteProfileConfirm;
  }
  if (deleteLoadoutPresetArmed) {
    const delLpBtn = document.getElementById("btnDeleteLoadoutPreset");
    if (delLpBtn) delLpBtn.textContent = d.btnDeleteLoadoutPresetConfirm;
  }

  updateWikiIconsProgressUi();
  renderAutoEquipIconBadge();
  renderTimingSuggestion();
  renderUpdateUi();

  document.getElementById("lblNewCode").textContent = newCodeStr ? codeToArrows(newCodeStr) : d.codeEmpty;
  if (recordingTarget && recordingTarget.btn) {
    recordingTarget.btn.textContent = d.recordingKey;
  }

  // Keep primary custom-name input on the left for the active language.
  const inpEn = document.getElementById("inpNewEn");
  const inpZh = document.getElementById("inpNewZh");
  const parent = inpEn && inpEn.parentElement;
  if (parent) {
    if (isEn() && parent.firstElementChild !== inpEn) {
      parent.insertBefore(inpEn, inpZh);
    } else if (!isEn() && parent.firstElementChild !== inpZh) {
      parent.insertBefore(inpZh, inpEn);
    }
  }

  refreshHotkeyConflicts();
  refreshGamepadConflicts();
}

function setLanguage(lang) {
  cancelRecordKey();
  const next = normalizeLang(lang);
  if (next === currentLang) {
    applyLanguageUi();
    return;
  }
  currentLang = next;
  if (state.config) state.config.language = currentLang;
  const selLang = document.getElementById("selLanguage");
  if (selLang) selLang.value = currentLang;
  applyLanguageUi();
  // Preserve unsaved form edits if isDirty; only re-render config inputs when clean.
  if (!isDirty) {
    renderConfigForm();
  }
  renderSlots();
  renderAutoEquip();
  renderDbTable();
  renderOverview();
  postNative({ type: "set_language", language: currentLang });
  showToast(dict().toastLangSwitched);
}

function getTargetCurrentVk(t) {
  const c = state.config;
  if (!c || !t) return null;
  if (t.slotIdx >= 0) {
    return (c.custom_slots && c.custom_slots[t.slotIdx]) ? (c.custom_slots[t.slotIdx].hotkey_vk || 0) : 0;
  }
  if (t.field === "crosshair_toggle_vk") {
    return (c.crosshair && c.crosshair.toggle_hotkey_vk) ? c.crosshair.toggle_hotkey_vk : 0;
  }
  if (t.field === "trigger_custom_vk") {
    return c.trigger_custom_vk || 32;
  }
  if (t.field === "loadout_equip_hotkey_vk") {
    return (c.loadout_equip_hotkey_vk !== undefined) ? c.loadout_equip_hotkey_vk : 120;
  }
  return c[t.field] || 0;
}

function restoreRecordingBtn(t) {
  if (!t || !t.btn) return;
  t.btn.classList.remove("recording");
  const vk = getTargetCurrentVk(t);
  t.btn.textContent = (vk !== null) ? vkLabel(vk) : (t.prevText || "");
}

function cancelRecordKey() {
  if (!recordingTarget) return;
  const t = recordingTarget;
  recordingTarget = null;
  restoreRecordingBtn(t);
}

window.addEventListener("blur", () => {
  cancelRecordKey();
});
window.addEventListener("dragover", (e) => {
  e.preventDefault();
});
window.addEventListener("drop", (e) => {
  e.preventDefault();
});

function startRecordKey(field, btnEl, slotIdx = -1, allowMouse = false) {
  if (recordingTarget) {
    restoreRecordingBtn(recordingTarget);
    recordingTarget = null;
  }
  recordingTarget = {
    field,
    btn: btnEl,
    slotIdx,
    allowMouse: allowMouse || slotIdx >= 0,
    prevText: btnEl.textContent
  };
  btnEl.classList.add("recording");
  btnEl.textContent = dict().recordingKey;
}

function clearOptionalKey(field, slotIdx = -1) {
  if (!state.config) return;
  if (recordingTarget) {
    restoreRecordingBtn(recordingTarget);
    recordingTarget = null;
  }
  if (slotIdx >= 0) {
    if (!Array.isArray(state.config.custom_slots)) state.config.custom_slots = [];
    if (!state.config.custom_slots[slotIdx]) {
      state.config.custom_slots[slotIdx] = { stratagem_id: "", hotkey_vk: 0, hotkey_enabled: false };
    }
    state.config.custom_slots[slotIdx].hotkey_vk = 0;
    state.config.custom_slots[slotIdx].hotkey_enabled = false;
    renderSlots();
  } else if (field === "crosshair_toggle_vk") {
    if (!state.config.crosshair) state.config.crosshair = {};
    state.config.crosshair.toggle_hotkey_vk = 0;
    const btn = document.getElementById("btnChToggleKey");
    if (btn) btn.textContent = vkLabel(0);
  } else {
    state.config[field] = 0;
    const map = {
      repeat_last_hotkey_vk: "btnRepeatLastKey",
      loadout_scan_hotkey_vk: "btnLoadoutScanKey",
      loadout_equip_hotkey_vk: "btnLoadoutEquipKey"
    };
    const btn = map[field] ? document.getElementById(map[field]) : null;
    if (btn) btn.textContent = vkLabel(0);
  }
  markDirty();
  showToast(dict().toastKeyCleared);
}

window.addEventListener("keydown", (e) => {
  if (!recordingTarget) return;
  e.preventDefault();
  e.stopPropagation();
  let vk = Object.prototype.hasOwnProperty.call(CODE_TO_VK, e.code)
    ? CODE_TO_VK[e.code]
    : 0;
  if (!vk) {
    if (e.isComposing || e.keyCode === 229 || e.keyCode === 0) {
      showToast(dict().toastImeHint);
      return;
    }
    vk = e.keyCode;
    if (vk === 17) vk = (e.location === 2) ? 163 : 162;
    if (vk === 16) vk = (e.location === 2) ? 161 : 160;
    if (vk === 18) vk = (e.location === 2) ? 165 : 164;
  }
  if (vk === 27) {
    finishRecord(null);
    return;
  }
  if (!vk || vk === 229) {
    showToast(dict().toastImeHint);
    return;
  }
  // Reject non-bindable system keys (LWin/RWin/Apps/Pause/PrintScreen) that lack reliable scan codes or hijack focus.
  if (vk === 19 || vk === 44 || vk === 91 || vk === 92 || vk === 93) {
    showToast(dict().toastUnsupportedKey);
    return;
  }
  finishRecord(vk);
}, true);

window.addEventListener("mousedown", (e) => {
  if (!recordingTarget || !recordingTarget.allowMouse) return;
  if (e.button === 1 || e.button === 3 || e.button === 4) {
    e.preventDefault();
    e.stopPropagation();
    const map = {1: 4, 3: 5, 4: 6};
    finishRecord(map[e.button]);
  }
}, true);

window.addEventListener("mouseup", (e) => {
  if (e.button === 3 || e.button === 4) {
    e.preventDefault();
    e.stopPropagation();
  }
}, true);

window.addEventListener("auxclick", (e) => {
  if (e.button === 1 || e.button === 3 || e.button === 4) {
    if (recordingTarget || e.button === 3 || e.button === 4) {
      e.preventDefault();
      e.stopPropagation();
    }
  }
}, true);

function finishRecord(vk) {
  const t = recordingTarget;
  recordingTarget = null;
  if (!t) return;
  if (vk !== null && state.config) {
    t.btn.classList.remove("recording");
    if (t.slotIdx >= 0) {
      if (!Array.isArray(state.config.custom_slots)) state.config.custom_slots = [];
      if (!state.config.custom_slots[t.slotIdx]) {
        state.config.custom_slots[t.slotIdx] = { stratagem_id: "", hotkey_vk: 0, hotkey_enabled: false };
      }
      state.config.custom_slots[t.slotIdx].hotkey_vk = vk;
      state.config.custom_slots[t.slotIdx].hotkey_enabled = true;
      renderSlots();
    } else if (t.field === "crosshair_toggle_vk") {
      if (!state.config.crosshair) state.config.crosshair = {};
      state.config.crosshair.toggle_hotkey_vk = vk;
      t.btn.textContent = vkLabel(vk);
    } else {
      state.config[t.field] = vk;
      t.btn.textContent = vkLabel(vk);
    }
    markDirty();
    showToast(dict().toastRecorded(vkLabel(vk)));
  } else {
    restoreRecordingBtn(t);
  }
}

function resetDeleteProfileArm() {
  deleteProfileArmed = false;
  if (deleteProfileTimer) {
    clearTimeout(deleteProfileTimer);
    deleteProfileTimer = null;
  }
  const btn = document.getElementById("btnDeleteProfile");
  if (btn) {
    btn.classList.remove("confirm-armed");
    btn.textContent = dict().btnDeleteProfile;
  }
}

function renderProfiles() {
  const c = state.config;
  if (!c || !Array.isArray(c.profiles)) return;
  if (lastActiveProfileId !== null && lastActiveProfileId !== c.active_profile_id) {
    resetDeleteProfileArm();
    resetTimingSuggestion();
  }
  lastActiveProfileId = c.active_profile_id;
  const html = c.profiles.map(p =>
    `<option value="${escapeHtml(p.id)}" ${p.id === c.active_profile_id ? "selected" : ""}>${escapeHtml(p.name)}</option>`
  ).join("");
  const selSide = document.getElementById("selSidebarProfile");
  const selOv = document.getElementById("selProfileOverview");
  if (selSide) selSide.innerHTML = html;
  if (selOv) selOv.innerHTML = html;
  const delBtn = document.getElementById("btnDeleteProfile");
  if (delBtn) {
    if (c.profiles.length <= 1) resetDeleteProfileArm();
    delBtn.disabled = c.profiles.length <= 1;
  }
}

function onSwitchProfile(id) {
  if (!id || !state.config || id === state.config.active_profile_id) return;
  resetDeleteProfileArm();
  pendingForceSync = true;
  postNative({ type: "switch_profile", id });
}

function createProfile() {
  const inp = document.getElementById("inpProfileName");
  const name = (inp.value || "").trim();
  if (!name) {
    showToast(dict().toastProfileNameEmpty);
    inp.focus();
    return;
  }
  resetDeleteProfileArm();
  pendingForceSync = true;
  postNative({ type: "create_profile", name });
  inp.value = "";
}

function renameActiveProfile() {
  if (!state.config) return;
  const inp = document.getElementById("inpProfileName");
  const name = (inp.value || "").trim();
  if (!name) {
    showToast(dict().toastProfileNameEmpty);
    inp.focus();
    return;
  }
  resetDeleteProfileArm();
  postNative({ type: "rename_profile", id: state.config.active_profile_id, name });
  inp.value = "";
}

function deleteActiveProfile() {
  if (!state.config || !state.config.profiles || state.config.profiles.length <= 1) return;
  const btn = document.getElementById("btnDeleteProfile");
  if (!deleteProfileArmed) {
    deleteProfileArmed = true;
    if (btn) {
      btn.classList.add("confirm-armed");
      btn.textContent = dict().btnDeleteProfileConfirm;
    }
    if (deleteProfileTimer) clearTimeout(deleteProfileTimer);
    deleteProfileTimer = setTimeout(() => {
      resetDeleteProfileArm();
    }, 3500);
    return;
  }
  resetDeleteProfileArm();
  pendingForceSync = true;
  postNative({ type: "delete_profile", id: state.config.active_profile_id });
}

function onChModeChange() {
  const v = numVal("selChMode", 0);
  document.getElementById("rowChHideMmb").style.display = (v === 0) ? "flex" : "none";
}

function updateCrosshairSliderVisibility() {
  const style = numVal("selChStyle", 2);
  const useSize = (style !== 0);
  const useThick = (style !== 0);
  const useGap = (style === 1 || style === 3);
  const useDot = (style !== 1);
  const pairs = [
    ["rngChSize", "wrapLblChSize", useSize],
    ["rngChThick", "wrapLblChThick", useThick],
    ["rngChGap", "wrapLblChGap", useGap],
    ["rngChDot", "wrapLblChDot", useDot]
  ];
  for (const [inpId, lblId, enabled] of pairs) {
    const inp = document.getElementById(inpId);
    const lbl = document.getElementById(lblId);
    if (inp) inp.disabled = !enabled;
    if (lbl) lbl.classList.toggle("dimmed", !enabled);
  }
}

function pickChColor(hex, fromUser = false) {
  const norm = String(hex || "#38f2ff").toLowerCase();
  document.getElementById("inpChColor").value = norm;
  document.querySelectorAll(".swatch").forEach(el => {
    el.classList.toggle("active", el.getAttribute("data-color") === norm);
  });
  drawCrosshairPreview();
  if (fromUser) markDirty();
}

function resetChOffset() {
  document.getElementById("inpChOffX").value = 0;
  document.getElementById("inpChOffY").value = 0;
  markDirty();
}

function collectCrosshairForm() {
  const existing = (state.config && state.config.crosshair) ? state.config.crosshair : {};
  return {
    enabled: document.getElementById("chkChEnabled").checked,
    toggle_hotkey_vk: existing.toggle_hotkey_vk || 0,
    display_mode: numVal("selChMode", 0),
    hide_on_mmb_ads: document.getElementById("chkChHideMmb").checked,
    style: numVal("selChStyle", 2),
    color_hex: document.getElementById("inpChColor").value || "#38f2ff",
    opacity: numVal("rngChOpacity", 0.92),
    size_px: numVal("rngChSize", 14),
    thickness_px: numVal("rngChThick", 2),
    gap_px: numVal("rngChGap", 4),
    dot_radius_px: numVal("rngChDot", 2.2),
    outline: document.getElementById("chkChOutline").checked,
    offset_x: numVal("inpChOffX", 0),
    offset_y: numVal("inpChOffY", 0)
  };
}

function drawCrosshairPreview() {
  const canvas = document.getElementById("chPreviewCanvas");
  if (!canvas) return;
  const ctx = canvas.getContext("2d");
  const w = canvas.width, h = canvas.height;
  // Left dark night half, right bright HDR snow half
  ctx.fillStyle = "#101620";
  ctx.fillRect(0, 0, w / 2, h);
  ctx.fillStyle = "#e8eff7";
  ctx.fillRect(w / 2, 0, w / 2, h);

  const ch = collectCrosshairForm();
  const drawAt = (cx, cy) => {
    const pass = (color, padStroke, padDot) => {
      ctx.save();
      ctx.globalAlpha = ch.opacity;
      ctx.strokeStyle = color;
      ctx.fillStyle = color;
      ctx.lineWidth = ch.thickness_px + padStroke;
      ctx.lineCap = "butt";
      const armIn = Math.max(0, ch.gap_px - padStroke * 0.35);
      const armOut = ch.gap_px + ch.size_px + padStroke * 0.35;
      const dr = ch.dot_radius_px + padDot;
      if (ch.style === 0) {
        ctx.beginPath(); ctx.arc(cx, cy, dr, 0, Math.PI * 2); ctx.fill();
      } else if (ch.style === 1) {
        ctx.beginPath();
        ctx.moveTo(cx - armOut, cy); ctx.lineTo(cx - armIn, cy);
        ctx.moveTo(cx + armIn, cy); ctx.lineTo(cx + armOut, cy);
        ctx.moveTo(cx, cy - armOut); ctx.lineTo(cx, cy - armIn);
        ctx.moveTo(cx, cy + armIn); ctx.lineTo(cx, cy + armOut);
        ctx.stroke();
      } else if (ch.style === 2) {
        ctx.beginPath(); ctx.arc(cx, cy, Math.max(5, ch.size_px), 0, Math.PI * 2); ctx.stroke();
        ctx.beginPath(); ctx.arc(cx, cy, dr, 0, Math.PI * 2); ctx.fill();
      } else if (ch.style === 3) {
        ctx.beginPath();
        ctx.moveTo(cx - armOut, cy); ctx.lineTo(cx - armIn, cy);
        ctx.moveTo(cx + armIn, cy); ctx.lineTo(cx + armOut, cy);
        ctx.moveTo(cx, cy + armIn); ctx.lineTo(cx, cy + armOut);
        ctx.stroke();
        ctx.beginPath(); ctx.arc(cx, cy, dr, 0, Math.PI * 2); ctx.fill();
      }
      ctx.restore();
    };
    if (ch.outline) pass("rgba(0,0,0,0.9)", 2.2, 1.2);
    pass(ch.color_hex, 0, 0);
  };
  drawAt(w * 0.25, h * 0.5);
  drawAt(w * 0.75, h * 0.5);
}

function previewCrosshair() {
  postNative({ type: "preview_crosshair", crosshair: collectCrosshairForm() });
}

function previewWheel() {
  const c = state.config || {};
  postNative({
    type: "preview_wheel",
    scale: numVal("rngScale", c.wheel_scale ?? 1.0),
    opacity: numVal("rngOpacity", c.wheel_opacity ?? 0.88),
    deadzone_px: numVal("rngDeadzone", c.wheel_deadzone_px ?? 30),
    wheel_source_mode: c.wheel_source_mode || "dynamic_hud"
  });
}

function syncLoadoutFromHud() {
  pendingForceSync = true;
  postNative({ type: "sync_loadout_from_hud" });
}

function refreshHd2Settings() {
  postNative({ type: "refresh_hd2_settings" });
}

function syncFromHd2Settings(opts) {
  pendingForceSync = true;
  postNative({
    type: "sync_from_hd2_settings",
    sync_keybinds: opts ? (opts.sync_keybinds !== false) : true,
    sync_hdr: opts ? (opts.sync_hdr !== false) : true,
    sync_gamepad: opts ? (opts.sync_gamepad !== false) : true
  });
}

function cancelLoadoutEquip() {
  postNative({ type: "cancel_loadout_equip" });
}

function triggerWikiIconsFetch() {
  if (wikiIconsFetching) return;
  wikiIconsFetching = true;
  wikiIconsCancelling = false;
  updateWikiIconsProgressUi();
  postNative({ type: "fetch_wiki_icons" });
}

function cancelWikiIconsFetch() {
  if (!wikiIconsFetching || wikiIconsCancelling) return;
  wikiIconsCancelling = true;
  updateWikiIconsProgressUi();
  postNative({ type: "cancel_wiki_icons" });
}

function setWheelMode(mode) {
  if (!state.config) return;
  state.config.wheel_source_mode = mode;
  document.getElementById("ovModeHud").classList.toggle("selected", mode !== "loadout_4_plus_6");
  document.getElementById("ovMode46").classList.toggle("selected", mode === "loadout_4_plus_6");
  pendingForceSync = true;
  saveConfig();
}

function onTriggerModeChange() {
  const v = numVal("selTriggerMode", 0);
  document.getElementById("rowCustomTriggerKey").style.display = (v === 6) ? "flex" : "none";
}
function onDirPresetChange() {
  const v = numVal("selDirPreset", 0);
  document.getElementById("customDirGrid").style.display = (v === 2) ? "grid" : "none";
}

function renderConfigForm() {
  const c = state.config;
  if (!c) return;
  document.getElementById("selLanguage").value = normalizeLang(c.language);
  document.getElementById("ovModeHud").classList.toggle("selected", c.wheel_source_mode !== "loadout_4_plus_6");
  document.getElementById("ovMode46").classList.toggle("selected", c.wheel_source_mode === "loadout_4_plus_6");

  document.getElementById("btnOpenKey").textContent = vkLabel(c.open_key_vk);
  document.getElementById("selOpenBehavior").value = c.open_key_behavior || "hold";
  document.getElementById("selTriggerMode").value = String(c.trigger_mode ?? 0);
  document.getElementById("btnCustomTriggerKey").textContent = vkLabel(c.trigger_custom_vk || 32);
  onTriggerModeChange();

  document.getElementById("selDirPreset").value = String(c.direction_preset ?? 0);
  document.getElementById("btnDirUp").textContent = vkLabel(c.dir_up_vk);
  document.getElementById("btnDirDown").textContent = vkLabel(c.dir_down_vk);
  document.getElementById("btnDirLeft").textContent = vkLabel(c.dir_left_vk);
  document.getElementById("btnDirRight").textContent = vkLabel(c.dir_right_vk);
  onDirPresetChange();

  document.getElementById("inpHoldMs").value = c.key_hold_ms;
  document.getElementById("inpGapMs").value = c.key_gap_ms;
  renderTimingSuggestion();
  document.getElementById("inpHudDelay").value = c.hud_settle_delay_ms;
  document.getElementById("chkOnlyInGame").checked = !!c.only_in_game;
  document.getElementById("chkHudPoll").checked = !!c.hud_always_visible_poll;
  document.getElementById("selCachePolicy").value = c.hud_cache_policy || "smart";
  document.getElementById("chkPinSectors").checked = !!c.pin_mission_sectors;
  const chkDisDefer = document.getElementById("chkDisruptorDefer");
  if (chkDisDefer) chkDisDefer.checked = c.disruptor_auto_defer_call !== false;
  const selCap = document.getElementById("selCaptureBackend");
  if (selCap) {
    if (c.capture_backend === "hdr" || c.capture_backend === "wgc" || c.capture_backend === "dxgi") {
      selCap.value = "hdr";
    } else if (c.capture_backend === "gdi") {
      selCap.value = "gdi";
    } else {
      selCap.value = "auto";
    }
  }
  document.getElementById("chkDebugHudCapture").checked = !!c.debug_save_hud_captures;
  document.getElementById("chkEnableFileLog").checked = !!c.enable_file_logging;
  document.getElementById("chkAutoWiki").checked = !!c.auto_sync_wiki_on_start;
  const chkAutoUpd = document.getElementById("chkAutoCheckUpdate");
  if (chkAutoUpd) chkAutoUpd.checked = c.auto_check_updates_on_start !== false;

  document.getElementById("rngDeadzone").value = c.wheel_deadzone_px;
  document.getElementById("lblDeadzone").textContent = Math.round(c.wheel_deadzone_px);
  const wSens = Number(c.wheel_mouse_sensitivity ?? 1.0);
  document.getElementById("rngWheelSens").value = wSens;
  document.getElementById("lblWheelSens").textContent = wSens.toFixed(2);
  document.getElementById("rngScale").value = c.wheel_scale;
  document.getElementById("lblScale").textContent = Number(c.wheel_scale).toFixed(2);
  document.getElementById("rngOpacity").value = c.wheel_opacity;
  document.getElementById("lblOpacity").textContent = Math.round(c.wheel_opacity * 100);
  document.getElementById("btnLoadoutScanKey").textContent = vkLabel(c.loadout_scan_hotkey_vk || 0);
  document.getElementById("btnLoadoutEquipKey").textContent = vkLabel(
    c.loadout_equip_hotkey_vk !== undefined ? c.loadout_equip_hotkey_vk : 120
  );
  document.getElementById("inpLoadoutEquipDelay").value = c.loadout_equip_step_delay_ms ?? 180;
  document.getElementById("chkLoadoutEquipDebug").checked = !!c.loadout_equip_debug_captures;
  document.getElementById("btnRepeatLastKey").textContent = vkLabel(c.repeat_last_hotkey_vk || 0);

  const ch = c.crosshair || {};
  document.getElementById("chkChEnabled").checked = !!ch.enabled;
  document.getElementById("btnChToggleKey").textContent = vkLabel(ch.toggle_hotkey_vk || 0);
  document.getElementById("selChMode").value = String(ch.display_mode ?? 0);
  document.getElementById("chkChHideMmb").checked = !!ch.hide_on_mmb_ads;
  onChModeChange();
  document.getElementById("selChStyle").value = String(ch.style ?? 2);
  document.getElementById("rngChSize").value = ch.size_px ?? 14;
  document.getElementById("lblChSize").textContent = Math.round(ch.size_px ?? 14);
  document.getElementById("rngChThick").value = ch.thickness_px ?? 2;
  document.getElementById("lblChThick").textContent = Number(ch.thickness_px ?? 2).toFixed(1);
  document.getElementById("rngChGap").value = ch.gap_px ?? 4;
  document.getElementById("lblChGap").textContent = Math.round(ch.gap_px ?? 4);
  document.getElementById("rngChDot").value = ch.dot_radius_px ?? 2.2;
  document.getElementById("lblChDot").textContent = Number(ch.dot_radius_px ?? 2.2).toFixed(1);
  document.getElementById("rngChOpacity").value = ch.opacity ?? 0.92;
  document.getElementById("lblChOpacity").textContent = Math.round((ch.opacity ?? 0.92) * 100);
  document.getElementById("chkChOutline").checked = ch.outline !== false;
  document.getElementById("inpChOffX").value = ch.offset_x ?? 0;
  document.getElementById("inpChOffY").value = ch.offset_y ?? 0;
  updateCrosshairSliderVisibility();
  pickChColor(ch.color_hex || "#38f2ff", false);

  const gp = c.gamepad || {};
  document.getElementById("chkGpEnabled").checked = !!gp.enabled;
  const gpOpen = Number(gp.open_button ?? 1);
  document.getElementById("selGpOpenBtn").value = String((gpOpen >= 1 && gpOpen <= 16) ? gpOpen : 1);
  document.getElementById("selGpOpenBehavior").value = (gp.open_behavior === "toggle") ? "toggle" : "hold";
  document.getElementById("selGpStick").value = String(gp.select_stick === 1 ? 1 : 0);
  const gpConfirm = Number(gp.confirm_button ?? 0);
  document.getElementById("selGpConfirmBtn").value = String((gpConfirm >= 0 && gpConfirm <= 16) ? gpConfirm : 0);
  const gpRepeat = Number(gp.repeat_last_button ?? 0);
  document.getElementById("selGpRepeatBtn").value = String((gpRepeat >= 0 && gpRepeat <= 16) ? gpRepeat : 0);
  const gpDzRaw = Number(gp.stick_deadzone ?? 0.28);
  const gpDz = Number.isFinite(gpDzRaw) ? Math.max(0.15, Math.min(0.65, gpDzRaw)) : 0.28;
  document.getElementById("rngGpDeadzone").value = gpDz.toFixed(2);
  document.getElementById("lblGpDeadzone").textContent = Math.round(gpDz * 100) + "%";
  document.getElementById("chkGpAimLt").checked = gp.aim_crosshair_on_lt !== false;

  renderProfiles();
  renderAutoEquip();
  refreshHotkeyConflicts();
  refreshGamepadConflicts();
  if (typeof renderHd2SyncBanner === "function") renderHd2SyncBanner();
}

