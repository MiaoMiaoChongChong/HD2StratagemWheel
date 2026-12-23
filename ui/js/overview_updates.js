function renderOverview() {
  const d = dict();
  const st = state.status || {};
  document.getElementById("gameDot").classList.toggle("ok", !!st.game_foreground);
  document.getElementById("gameStatusText").textContent = st.game_foreground ? d.gameLocked : d.gameWaiting;
  const elevEl = document.getElementById("elevStatusText");
  const elevBadge = document.getElementById("elevBadge");
  const elevPill = document.getElementById("elevStatusPill");
  if (elevEl && elevBadge) {
    const elevLabel = st.is_elevated ? d.elevAdmin : d.elevNormal;
    elevEl.textContent = elevLabel;
    elevBadge.style.color = st.is_elevated ? "var(--green)" : "var(--muted)";
    if (elevPill) {
      elevPill.title = st.is_elevated ? (d.elevAdminTitle || elevLabel) : (d.elevNormalTitle || elevLabel);
    }
  }
  const dbText = d.dbCount(state.stratagems.length);
  document.getElementById("dbCountText").textContent = dbText;
  const dbPill = document.getElementById("dbCountPill");
  if (dbPill) {
    dbPill.title = d.dbCountTitle ? d.dbCountTitle(state.stratagems.length) : dbText;
  }
  document.getElementById("lblSyncTime").textContent = st.synced_at_utc || d.neverSynced;
  document.getElementById("lblIconCount").textContent = String(st.cached_icon_count || 0);
  const lblWikiIcon = document.getElementById("lblWikiIconCount");
  if (lblWikiIcon) lblWikiIcon.textContent = String(st.wiki_icon_count || 0);
  const lblPinned = document.getElementById("lblPinnedCount");
  if (lblPinned) lblPinned.textContent = String(st.pinned_count || 0);
  const lblSettingsIcon = document.getElementById("lblIconCountSettings");
  if (lblSettingsIcon) lblSettingsIcon.textContent = String(st.cached_icon_count || 0);
  const lblDebugCap = document.getElementById("lblDebugCapCount");
  if (lblDebugCap) lblDebugCap.textContent = String(st.debug_capture_count || 0);
  const lblAppLog = document.getElementById("lblAppLogSize");
  if (lblAppLog) {
    const bytes = Number(st.log_file_bytes || 0);
    lblAppLog.textContent = bytes > 0 ? `${Math.max(1, Math.round(bytes / 1024))} KB` : "0 KB";
  }

  // Overview compatibility & config warning card
  const warnCard = document.getElementById("hd2WarningCard");
  const warnTitle = document.getElementById("hd2WarningTitle");
  const warnBody = document.getElementById("hd2WarningBody");
  if (warnCard && warnTitle && warnBody) {
    const warnings = [];
    if (st.hd2_exclusive_fullscreen) {
      warnings.push({ level: "severe", tag: d.warnTagSevere, text: d.warnExclusiveFullscreen });
    }
    if (st.fg_access_denied && !st.is_elevated) {
      warnings.push({ level: "amber", tag: d.warnTagPerm, text: d.warnFgAccessDenied });
    }
    const cfgWarn = String(st.config_load_warning || "").trim();
    if (cfgWarn) {
      warnings.push({ level: "amber", tag: d.warnTagConfig, text: d.warnConfigLoad(cfgWarn) });
    }
    if (warnings.length > 0) {
      const hasSevere = warnings.some(w => w.level === "severe");
      warnCard.style.display = "block";
      warnCard.classList.toggle("severe", hasSevere);
      warnTitle.textContent = hasSevere ? d.warnCardTitleSevere : d.warnCardTitleAmber;
      warnBody.innerHTML = warnings.map(w => `
        <div class="warning-item">
          <span class="warn-tag ${w.level}">${escapeHtml(w.tag)}</span>
          <span>${escapeHtml(w.text)}</span>
        </div>`).join("");
    } else {
      warnCard.style.display = "none";
      warnCard.classList.remove("severe");
    }
  }

  // HD2 user_settings.config info badge
  const hd2Badge = document.getElementById("hd2SettingsBadge");
  if (hd2Badge) {
    if (st.hd2_settings_found && st.hd2_settings_summary) {
      hd2Badge.style.display = "inline-flex";
      hd2Badge.textContent = st.hd2_settings_summary;
      hd2Badge.classList.toggle("warn", !!st.hd2_exclusive_fullscreen);
      hd2Badge.classList.toggle("ok", !st.hd2_exclusive_fullscreen);
    } else {
      hd2Badge.style.display = "none";
    }
  }

  document.getElementById("hudTimingText").textContent = (st.last_hud_ms > 0)
    ? d.hudTiming(st.last_capture_ms || 0, st.last_hud_ms, state.last_hud_items.length, !!st.disruptor_active)
    : d.hudNotTriggered;

  const hudBox = document.getElementById("hudItemsBox");
  if (state.last_hud_items && state.last_hud_items.length > 0) {
    hudBox.innerHTML = state.last_hud_items.map((it, idx) => `
      <div class="hud-chip" style="${it.on_cooldown ? "opacity:0.48;" : ""}">
        <div style="display:flex;justify-content:space-between;align-items:center;">
          <span class="badge c-${escapeHtml(it.color)}">#${idx + 1} ${escapeHtml(it.on_cooldown ? d.hudTagCooldown : (it.unknown_new ? d.hudTagNew : d.hudTagVerified))}</span>
          <span style="font-size:11px;color:var(--muted)">${escapeHtml(d.hudConfidence(Math.round((it.min_score || 0) * 100)))}</span>
        </div>
        <div class="hud-chip-body">
          ${renderStratagemIconHtml(it, "strat-icon-hud", stratagemName(it))}
          <div class="hud-chip-meta">
            <div style="font-weight:700;margin-bottom:3px;word-break:break-word;">${escapeHtml(stratagemName(it))}</div>
            <div class="arrows">${escapeHtml(codeToArrows(it.code))}</div>
          </div>
        </div>
      </div>`).join("");
  } else {
    hudBox.innerHTML = `<div style="color:var(--muted);grid-column:1 / -1;">${escapeHtml(d.hudEmptyHint)}</div>`;
  }

  const unkCard = document.getElementById("unknownCard");
  const unkList = document.getElementById("unknownList");
  if (state.unknown_discovered && state.unknown_discovered.length > 0) {
    unkCard.style.display = "block";
    // Preserve typed text keyed by u.code across re-renders.
    unkList.querySelectorAll("input[data-unk-code]").forEach(inp => {
      const code = inp.getAttribute("data-unk-code");
      if (code) unknownDrafts.set(code, inp.value);
    });
    const sig = currentLang + "|" + state.unknown_discovered.map(u => `${u.code}:${u.color}`).join(",");
    if (unkList.dataset.renderSig !== sig) {
      let focusedCode = null;
      let selStart = null;
      let selEnd = null;
      const activeEl = document.activeElement;
      if (activeEl && activeEl.id && activeEl.id.startsWith("unkName_")) {
        focusedCode = activeEl.getAttribute("data-unk-code");
        selStart = activeEl.selectionStart;
        selEnd = activeEl.selectionEnd;
      }
      unkList.dataset.renderSig = sig;
      unkList.innerHTML = state.unknown_discovered.map((u, idx) => {
        const draftVal = unknownDrafts.get(u.code) || "";
        return `
        <div class="row">
          <div>
            <span class="badge c-${escapeHtml(u.color)}">${escapeHtml(d.unknownBadge)}</span>
            <span class="arrows" style="margin-left:8px;">${escapeHtml(codeToArrows(u.code))}</span>
          </div>
          <div style="display:flex;gap:8px;">
            <input id="unkName_${idx}" data-unk-code="${escapeHtml(u.code)}" type="text" value="${escapeHtml(draftVal)}" placeholder="${escapeHtml(d.unknownNamePlaceholder)}" style="width:180px" oninput="onUnkDraftInput(this)" />
            <button class="btn primary" onclick="saveDiscovered(${idx},'${escapeHtml(u.code)}','${escapeHtml(u.color)}')">${escapeHtml(d.unknownSaveBtn)}</button>
          </div>
        </div>`;
      }).join("");
      if (focusedCode) {
        const nextInp = Array.from(unkList.querySelectorAll("input[data-unk-code]"))
          .find(inp => inp.getAttribute("data-unk-code") === focusedCode);
        if (nextInp) {
          nextInp.focus();
          if (selStart !== null && selEnd !== null) {
            try { nextInp.setSelectionRange(selStart, selEnd); } catch (_) {}
          }
        }
      }
    }
  } else {
    unkCard.style.display = "none";
    unkList.dataset.renderSig = "";
    unkList.innerHTML = "";
  }

  const logEl = document.getElementById("logBox");
  if (state.logs && state.logs.length) {
    const nextText = state.logs.join("\n");
    if (logEl.textContent !== nextText) {
      const wasNearBottom = (logEl.scrollHeight - logEl.scrollTop - logEl.clientHeight) < 28;
      logEl.textContent = nextText;
      if (wasNearBottom) logEl.scrollTop = logEl.scrollHeight;
    }
  } else if (logEl.textContent !== d.logConnecting) {
    logEl.textContent = d.logConnecting;
  }

  const equipBanner = document.getElementById("autoEquipBanner");
  const equipStatusEl = document.getElementById("autoEquipStatusText");
  if (equipBanner && equipStatusEl) {
    const busy = !!st.auto_equip_busy;
    equipBanner.style.display = busy ? "flex" : "none";
    equipStatusEl.textContent = busy ? String(st.auto_equip_status || d.autoEquipRunningDefault) : "";
  }

  renderAutoEquipIconBadge();
  renderGamepadStatus();
  renderUpdateUi();
}

function formatBytesUi(bytes) {
  const n = Number(bytes || 0);
  if (!Number.isFinite(n) || n <= 0) return "";
  if (n < 1024) return `${n} B`;
  if (n < 1024 * 1024) return `${(n / 1024).toFixed(1)} KB`;
  return `${(n / (1024 * 1024)).toFixed(2)} MB`;
}

function extractLocalizedReleaseNotes(rawBody) {
  const text = String(rawBody || "").replace(/\r\n/g, "\n").trim();
  if (!text) return "";
  const zhMarker = "### 更新内容";
  const enMarker = "### What's New";
  const zhIdx = text.indexOf(zhMarker);
  const enIdx = text.indexOf(enMarker);
  if (zhIdx >= 0 && enIdx > zhIdx) {
    if (!isEn()) {
      const slice = text.slice(zhIdx, enIdx).replace(/\n---\s*$/, "").trim();
      if (slice) return slice;
    } else {
      const endMarkers = ["### 使用方式", "### 文件校验", "### Checksum"];
      let endIdx = text.length;
      for (const m of endMarkers) {
        const idx = text.indexOf(m, enIdx);
        if (idx > enIdx && idx < endIdx) endIdx = idx;
      }
      const slice = text.slice(enIdx, endIdx).trim();
      if (slice) return slice;
    }
  }
  return text.length > 2600 ? (text.slice(0, 2600) + "\n...") : text;
}

function triggerUpdateCheck() {
  updateBannerDismissedTag = "";
  postNative({ type: "check_update" });
}

function startOneClickUpdate() {
  updateBannerDismissedTag = "";
  postNative({ type: "start_update" });
}

function cancelUpdateDownload() {
  postNative({ type: "cancel_update" });
}

function openReleasePage() {
  const u = (state.status && state.status.update) ? state.status.update : {};
  const url = u.release_url || (state.status && state.status.github_releases_url) || "";
  postNative({ type: "open_release_page", url });
}

function dismissUpdateBanner() {
  const u = (state.status && state.status.update) ? state.status.update : {};
  updateBannerDismissedTag = u.latest_tag || u.latest_version || "dismissed";
  renderUpdateUi();
}

function jumpToUpdateSection() {
  switchTab("overview");
  updateBannerDismissedTag = "";
  renderUpdateUi();
  const banner = document.getElementById("updateAvailableCard");
  const card = document.getElementById("updateSettingsCard");
  const target = (banner && banner.style.display !== "none") ? banner : card;
  if (target) target.scrollIntoView({ behavior: "smooth", block: "start" });
}

function renderUpdateUi() {
  const d = dict();
  const st = state.status || {};
  const curVer = String(st.app_version || "1.3.4");
  const u = st.update || {};
  const checking = !!u.checking;
  const downloading = !!u.downloading;
  const cancelling = !!u.cancelling;
  const available = !!u.update_available;
  const latestVer = String(u.latest_version || "");
  const latestTag = String(u.latest_tag || "");
  const errStr = String(u.error || "");

  // Sidebar version pill
  const verBadge = document.getElementById("btnVerBadge");
  if (verBadge) {
    verBadge.classList.toggle("has-update", available);
    verBadge.textContent = (available && latestVer) ? d.updateBadgeHasUpdate(latestVer) : `v${curVer}`;
    verBadge.title = available && latestVer ? d.updateBannerTitle(latestVer) : `v${curVer}`;
  }

  // Compact update card status chip, subtitle & check button
  const chip = document.getElementById("updateStatusChip");
  const sub = document.getElementById("updateStatusSub");
  const checkBtn = document.getElementById("btnCheckUpdate");
  if (chip) {
    chip.classList.remove("ok", "warn");
    if (checking) {
      chip.textContent = d.updateChipChecking;
    } else if (available && latestVer) {
      chip.classList.add("ok");
      chip.textContent = d.updateChipAvailable(latestVer);
    } else if (u.checked_once && u.last_check_ok) {
      chip.classList.add("ok");
      chip.textContent = d.updateChipUpToDate(curVer);
    } else if (u.checked_once && !u.last_check_ok && errStr) {
      chip.classList.add("warn");
      chip.textContent = d.updateChipFailed;
    } else {
      chip.textContent = d.updateChipCurrent(curVer);
    }
  }
  if (sub) {
    if (available && latestVer) {
      sub.textContent = d.updateSubAvailable(curVer, latestVer);
    } else if (u.checked_once && !u.last_check_ok && errStr) {
      sub.textContent = d.updateSubFailed(errStr);
    } else if (u.checked_once && u.last_check_ok) {
      sub.textContent = d.updateSubUpToDate(curVer);
    } else {
      sub.textContent = d.autoCheckUpdateSub;
    }
  }
  if (checkBtn) {
    checkBtn.disabled = checking || downloading;
    checkBtn.textContent = checking ? d.btnCheckingUpdate : d.btnCheckUpdate;
  }

  // Compute shared download/verify/extract progress state once for both top banner and bottom update card
  let progTextStr = "";
  let progPctStr = "0%";
  let progWidthStr = "0%";
  let progIndeterminate = false;
  if (downloading) {
    const phase = Number(u.phase || 1);
    const done = Number(u.downloaded_bytes || 0);
    const total = Number(u.total_bytes || 0);
    if (cancelling) {
      progTextStr = d.updatePhaseCancelling;
      progPctStr = "...";
      progWidthStr = "100%";
      progIndeterminate = true;
    } else if (phase === 1) {
      progTextStr = d.updatePhaseDownloading(formatBytesUi(done) || "0 B", formatBytesUi(total));
      if (total > 0) {
        const pct = Math.max(0, Math.min(100, Math.round((done / total) * 100)));
        progPctStr = `${pct}%`;
        progWidthStr = `${pct}%`;
        progIndeterminate = false;
      } else {
        progPctStr = "...";
        progWidthStr = "100%";
        progIndeterminate = true;
      }
    } else if (phase === 2) {
      progTextStr = d.updatePhaseVerifying;
      progPctStr = "100%";
      progWidthStr = "100%";
      progIndeterminate = true;
    } else if (phase === 3) {
      progTextStr = d.updatePhaseExtracting;
      progPctStr = "100%";
      progWidthStr = "100%";
      progIndeterminate = true;
    } else {
      progTextStr = d.updatePhasePreparing;
      progPctStr = "100%";
      progWidthStr = "100%";
      progIndeterminate = true;
    }
  }

  const syncProgressGroup = (wrap, textEl, pctEl, barEl) => {
    if (!wrap || !textEl || !pctEl || !barEl) return;
    if (downloading) {
      wrap.style.display = "block";
      textEl.textContent = progTextStr;
      pctEl.textContent = progPctStr;
      barEl.classList.toggle("indeterminate", progIndeterminate);
      barEl.style.width = progWidthStr;
    } else {
      wrap.style.display = "none";
      barEl.classList.remove("indeterminate");
      barEl.style.width = "0%";
    }
  };

  // In-place update button, cancel button, progress bar & error inside #updateSettingsCard
  const cardUpdBtn = document.getElementById("btnCardOneClickUpdate");
  const cardCancelBtn = document.getElementById("btnCardCancelUpdate");
  const cardErrEl = document.getElementById("updateCardErrorInline");
  const showInlineUpdate = (available && !!u.has_download_url) || downloading;
  if (cardUpdBtn) {
    cardUpdBtn.style.display = showInlineUpdate ? "inline-block" : "none";
    cardUpdBtn.disabled = downloading || !u.has_download_url;
    cardUpdBtn.textContent = downloading ? d.btnUpdatingNow : d.btnCardOneClickUpdate(latestVer || latestTag);
  }
  if (cardCancelBtn) {
    cardCancelBtn.style.display = downloading ? "inline-block" : "none";
    cardCancelBtn.disabled = !downloading || cancelling;
    cardCancelBtn.textContent = cancelling ? d.cancellingBtn : d.btnCancel;
  }
  syncProgressGroup(
    document.getElementById("updateCardProgressWrap"),
    document.getElementById("updateCardProgressText"),
    document.getElementById("updateCardProgressPct"),
    document.getElementById("updateCardProgressBar")
  );
  if (cardErrEl) {
    if (!downloading && available && errStr) {
      cardErrEl.style.display = "block";
      cardErrEl.textContent = errStr;
    } else {
      cardErrEl.style.display = "none";
      cardErrEl.textContent = "";
    }
  }

  // Prominent Update Available Banner at top of Overview
  const card = document.getElementById("updateAvailableCard");
  if (!card) return;
  const dismissed = !downloading && updateBannerDismissedTag &&
                    (updateBannerDismissedTag === latestTag || updateBannerDismissedTag === latestVer);
  const showBanner = (available || downloading) && !dismissed;
  card.style.display = showBanner ? "block" : "none";
  if (!showBanner) return;

  const titleEl = document.getElementById("updateBannerTitle");
  const metaEl = document.getElementById("updateVersionMeta");
  const headEl = document.getElementById("updateReleaseHeadline");
  const notesEl = document.getElementById("updateNotesBox");
  const errEl = document.getElementById("updateErrorInline");
  const updBtn = document.getElementById("btnOneClickUpdate");
  const cancelBtn = document.getElementById("btnCancelUpdate");
  const dismissBtn = document.getElementById("btnDismissUpdate");

  if (titleEl) titleEl.textContent = d.updateBannerTitle(latestVer || latestTag);
  if (metaEl) {
    metaEl.textContent = d.updateMetaText(curVer, latestVer || latestTag, formatBytesUi(u.asset_size), !!u.has_sha256);
  }
  if (headEl) {
    const headline = String(u.release_title || "").trim();
    if (headline && headline !== latestTag) {
      headEl.style.display = "block";
      headEl.textContent = headline;
    } else {
      headEl.style.display = "none";
    }
  }
  if (notesEl) {
    const notes = extractLocalizedReleaseNotes(u.release_notes);
    if (notes) {
      notesEl.style.display = "block";
      if (notesEl.textContent !== notes) notesEl.textContent = notes;
    } else {
      notesEl.style.display = "none";
    }
  }

  syncProgressGroup(
    document.getElementById("updateProgressWrap"),
    document.getElementById("updateProgressText"),
    document.getElementById("updateProgressPct"),
    document.getElementById("updateProgressBar")
  );

  if (errEl) {
    if (!downloading && errStr) {
      errEl.style.display = "block";
      errEl.textContent = errStr;
    } else {
      errEl.style.display = "none";
      errEl.textContent = "";
    }
  }

  if (updBtn) {
    updBtn.disabled = downloading || !u.has_download_url;
    updBtn.textContent = downloading ? d.btnUpdatingNow : d.btnOneClickUpdate;
  }
  if (cancelBtn) {
    cancelBtn.style.display = downloading ? "inline-block" : "none";
    cancelBtn.disabled = !downloading || cancelling;
    cancelBtn.textContent = cancelling ? d.cancellingBtn : d.btnCancel;
  }
  if (dismissBtn) {
    dismissBtn.style.display = downloading ? "none" : "inline-block";
  }
}

