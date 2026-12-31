function saveConfig() {
  const c = state.config;
  if (!c) return;
  c.language = currentLang;
  c.open_key_behavior = document.getElementById("selOpenBehavior").value;
  c.trigger_mode = numVal("selTriggerMode", 0);
  c.direction_preset = numVal("selDirPreset", 0);
  c.key_hold_ms = numVal("inpHoldMs", 30);
  c.key_gap_ms = numVal("inpGapMs", 30);
  c.hud_settle_delay_ms = numVal("inpHudDelay", 130);
  c.only_in_game = document.getElementById("chkOnlyInGame").checked;
  c.hud_always_visible_poll = document.getElementById("chkHudPoll").checked;
  c.hud_cache_policy = document.getElementById("selCachePolicy").value;
  c.pin_mission_sectors = document.getElementById("chkPinSectors").checked;
  const chkDisDefer = document.getElementById("chkDisruptorDefer");
  if (chkDisDefer) c.disruptor_auto_defer_call = chkDisDefer.checked;
  const selCap = document.getElementById("selCaptureBackend");
  c.capture_backend = selCap ? (selCap.value || "auto") : "auto";
  c.debug_save_hud_captures = document.getElementById("chkDebugHudCapture").checked;
  c.enable_file_logging = document.getElementById("chkEnableFileLog").checked;
  c.auto_sync_wiki_on_start = document.getElementById("chkAutoWiki").checked;
  const chkAutoUpd = document.getElementById("chkAutoCheckUpdate");
  if (chkAutoUpd) c.auto_check_updates_on_start = chkAutoUpd.checked;
  c.wheel_deadzone_px = numVal("rngDeadzone", 30);
  c.wheel_mouse_sensitivity = numVal("rngWheelSens", 1.0);
  c.wheel_scale = numVal("rngScale", 1.0);
  c.wheel_opacity = numVal("rngOpacity", 0.88);
  c.loadout_equip_step_delay_ms = numVal("inpLoadoutEquipDelay", 180);
  c.loadout_equip_debug_captures = document.getElementById("chkLoadoutEquipDebug").checked;
  if (c.loadout_equip_hotkey_vk === undefined) c.loadout_equip_hotkey_vk = 120;
  c.crosshair = collectCrosshairForm();
  c.gamepad = collectGamepadForm();

  pendingForceSync = true;
  // Profile names are managed by the native profile commands. A quick Save can
  // otherwise send an old name back before the rename reply reaches the form.
  const { profiles, ...formConfig } = c;
  postNative({ type: "save_config", config: formConfig });
}


initNavGroups();
applyLanguageUi();
updateCrosshairSliderVisibility();
updateWikiIconsProgressUi();
renderAutoEquip();
renderOverview();
drawCrosshairPreview();

if (window.chrome && window.chrome.webview) {
  window.chrome.webview.addEventListener("message", (ev) => {
    const msg = ev.data;
    if (!msg) return;
    if (msg.type === "state") {
      // Switching from the tray also changes the active form and its timing preview.
      if (state.config && msg.config && msg.config.active_profile_id !== state.config.active_profile_id) {
        pendingForceSync = true;
      }
      const preserveUnsaved = isDirty && !pendingForceSync;
      const hadPresetPending = pendingPresetSyncCount > 0;
      const morePresetRepliesPending = pendingPresetSyncCount > 1;
      if (pendingPresetSyncCount > 0) {
        pendingPresetSyncCount--;
      }
      let synced46 = false;
      if (!preserveUnsaved) {
        const prevPresets = (morePresetRepliesPending && !pendingForceSync && state.config)
          ? state.config.loadout_presets : null;
        const prevActivePresetId = (morePresetRepliesPending && !pendingForceSync && state.config)
          ? state.config.active_loadout_preset_id : null;
        state.config = msg.config || state.config;
        if (prevPresets && state.config) {
          state.config.loadout_presets = prevPresets;
          state.config.active_loadout_preset_id = prevActivePresetId;
        }
        if (state.config) {
          currentLang = normalizeLang(state.config.language);
        }
        if (pendingForceSync) {
          pendingForceSync = false;
          pendingPresetSyncCount = 0;
          setDirty(false);
        }
        if (pendingPresetSyncCount === 0) {
          pendingSync46 = false;
        }
      } else if (hadPresetPending && !morePresetRepliesPending && msg.config && state.config) {
        if (Array.isArray(msg.config.loadout_presets)) {
          state.config.loadout_presets = msg.config.loadout_presets;
        }
        if (typeof msg.config.active_loadout_preset_id === "string") {
          state.config.active_loadout_preset_id = msg.config.active_loadout_preset_id;
        }
        if (pendingSync46 && Array.isArray(msg.config.loadout_slots)) {
          state.config.loadout_slots = msg.config.loadout_slots;
          synced46 = true;
        }
        pendingSync46 = false;
      }
      state.stratagems = msg.stratagems || state.stratagems;
      state.status = msg.status || state.status;
      wikiIconsFetching = !!(state.status && state.status.wiki_icons_busy);
      state.last_hud_items = msg.last_hud_items || [];
      state.unknown_discovered = msg.unknown_discovered || [];
      state.logs = msg.logs || [];

      applyLanguageUi();
      if (!preserveUnsaved) {
        renderConfigForm();
        renderSlots();
      } else {
        if (msg.config && state.config && msg.config.active_profile_id === state.config.active_profile_id &&
            Array.isArray(msg.config.profiles)) {
          state.config.profiles = msg.config.profiles;
          renderProfiles();
        }
        if (synced46) renderSlots();
        renderAutoEquip();
        refreshHotkeyConflicts();
        refreshGamepadConflicts();
      }
      renderDbTable();
      renderOverview();
      updateWikiIconsProgressUi();
    } else if (msg.type === "status_update") {
      if (msg.status) state.status = msg.status;
      wikiIconsFetching = !!(state.status && state.status.wiki_icons_busy);
      if (Array.isArray(msg.last_hud_items)) state.last_hud_items = msg.last_hud_items;
      if (Array.isArray(msg.unknown_discovered)) state.unknown_discovered = msg.unknown_discovered;
      if (Array.isArray(msg.logs)) state.logs = msg.logs;
      renderOverview();
      updateWikiIconsProgressUi();
    } else if (msg.type === "icons_updated") {
      if (!state.status) state.status = {};
      if (msg.icon_version !== undefined) {
        state.status.icon_version = msg.icon_version;
      }
      if (msg.icon_map && typeof msg.icon_map === "object") {
        for (const s of state.stratagems) {
          if (s && Object.prototype.hasOwnProperty.call(msg.icon_map, s.id)) {
            s.icon_source = msg.icon_map[s.id];
          }
        }
        for (const it of state.last_hud_items) {
          if (it && Object.prototype.hasOwnProperty.call(msg.icon_map, it.id)) {
            it.icon_source = msg.icon_map[it.id];
          }
        }
      }
      if (state.config) {
        const lSlots = Array.isArray(state.config.loadout_slots) ? state.config.loadout_slots : [];
        for (let i = 0; i < 4; i++) refreshSlotIconPreview(`loadoutSlotIcon_${i}`, lSlots[i] || "");
        const cSlots = Array.isArray(state.config.custom_slots) ? state.config.custom_slots : [];
        for (let i = 0; i < 6; i++) refreshSlotIconPreview(`customSlotIcon_${i}`, (cSlots[i] && cSlots[i].stratagem_id) || "");
      }
      renderAutoEquip();
      renderDbTable();
      renderOverview();
    } else if (msg.type === "sync_loadout_noop") {
      pendingForceSync = false;
    } else if (msg.type === "sync_hd2_done") {
      if (!msg.ok) pendingForceSync = false;
    } else if (msg.type === "config_saved") {
      if (msg.ok) {
        setDirty(false);
        showToast(dict().toastSaved);
      } else {
        pendingForceSync = false;
        setDirty(true);
        showToast(dict().toastSaveFail(msg.error || ""));
      }
    } else if (msg.type === "wiki_sync_done") {
      wikiSyncing = false;
      const btn = document.getElementById("btnSyncWiki");
      btn.disabled = false;
      btn.textContent = dict().syncWikiBtn;
      showToast(msg.ok
        ? dict().toastSyncOk(msg.total, msg.added, msg.updated)
        : dict().toastSyncFail(msg.error));
    } else if (msg.type === "wiki_icons_done") {
      wikiIconsFetching = false;
      wikiIconsCancelling = false;
      if (state.status) {
        state.status.wiki_icons_busy = false;
        state.status.wiki_icons_done = 0;
        state.status.wiki_icons_total = 0;
      }
      applyLanguageUi();
      updateWikiIconsProgressUi();
      renderOverview();
      if (msg.cancelled) {
        showToast(dict().toastWikiIconsCancelled(msg.downloaded || 0));
      } else {
        showToast(msg.ok
          ? dict().toastWikiIconsOk(msg.downloaded, msg.failed, msg.requested)
          : dict().toastWikiIconsFail(msg.error));
      }
    } else if (msg.type === "loadout_share_copied") {
      const d = dict();
      const cnt = Number(msg.count || 1);
      const skippedEmpty = Number(msg.skipped_empty || 0);
      const toastMsg = (cnt > 1 || skippedEmpty > 0)
        ? d.toastShareCodesCopied(cnt, skippedEmpty)
        : d.toastShareCodeCopied(msg.name || d.aePresetDefaultName);
      if (msg.ok) {
        showToast(toastMsg);
      } else if (msg.code && navigator.clipboard && navigator.clipboard.writeText) {
        navigator.clipboard.writeText(msg.code).then(
          () => showToast(toastMsg),
          () => showToast(d.toastShareCodeCopyFail)
        );
      } else {
        showToast(d.toastShareCodeCopyFail);
      }
    } else if (msg.type === "loadout_share_imported") {
      const d = dict();
      if (msg.ok) {
        const inp = document.getElementById("inpLoadoutShareCode");
        if (inp) {
          inp.value = "";
          if (typeof autoSizeShareTextarea === "function") autoSizeShareTextarea();
        }
        const importedCount = Number(msg.imported_count || 1);
        const skippedSlots = Number(msg.skipped_unknown || 0) + Number(msg.skipped_mission || 0) + Number(msg.skipped_duplicate || 0);
        const skippedInvalid = Number(msg.skipped_invalid || 0);
        if (importedCount > 1 || skippedInvalid > 0) {
          showToast(d.toastShareCodesImported(importedCount, Number(msg.valid_count || 0), skippedInvalid));
        } else {
          showToast(d.toastShareCodeImported(msg.name || d.aePresetDefaultName, Number(msg.valid_count || 0), skippedSlots));
        }
      } else {
        if (pendingPresetSyncCount > 0) pendingPresetSyncCount--;
        showToast(d.toastShareCodeInvalid(msg.error || ""));
      }
    } else if (msg.type === "loadout_equip_done") {
      if (state.status) {
        state.status.auto_equip_busy = false;
        state.status.auto_equip_status = "";
      }
      renderOverview();
      if (msg.message) {
        showToast(msg.message);
      } else {
        const d = dict();
        showToast(msg.cancelled ? d.toastAutoEquipCancelled : (msg.ok ? d.toastAutoEquipOk : d.toastAutoEquipFail));
      }
    } else if (msg.type === "update_check_done") {
      if (msg.manual) {
        const d = dict();
        if (!msg.ok) {
          showToast(d.toastUpdateCheckFail(msg.error || ""));
        } else if (msg.update_available) {
          updateBannerDismissedTag = "";
          showToast(d.toastUpdateAvailable(msg.latest_version || msg.latest_tag || ""));
        } else {
          showToast(d.toastUpdateUpToDate((state.status && state.status.app_version) || "1.3.4"));
        }
      }
    } else if (msg.type === "update_stage_done") {
      const d = dict();
      if (msg.cancelled) {
        showToast(d.toastUpdateCancelled);
      } else if (!msg.ok) {
        showToast(d.toastUpdateStageFail(msg.error || ""));
      }
    } else if (msg.type === "toast") {
      showToast(msg.message || "");
    }
  });
  postNative({ type: "init" });
}
