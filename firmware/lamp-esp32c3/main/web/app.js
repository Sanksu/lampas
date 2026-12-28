// app.js — Lampas 前端逻辑（REST 控制 + WebSocket 实时同步 + 统一黑白极简交互）
(function () {
  "use strict";

  let ws = null;
  let wsTimer = null;
  let toastTimer = null;
  let dragging = [false, false];
  let dragUnlockAt = [0, 0]; // 滑块松手后短暂忽略在途旧 WS 广播，避免回弹跳格
  let lastKnownIp = "";
  let currentSwap = false;
  let currentSleepSec = 15;
  let lastState = null;
  let lastSingleSel = 0;
  let presets = [
    { name: "夜灯", y: 5, w: 0 },
    { name: "暖光", y: 80, w: 15 },
    { name: "阅读", y: 55, w: 70 },
    { name: "白光", y: 15, w: 85 },
  ];
  let editingPresets = false;

  const toastEl = document.getElementById("toast");
  function showToast(msg) {
    if (!msg) return;
    toastEl.textContent = msg;
    toastEl.classList.add("show");
    if (toastTimer) clearTimeout(toastTimer);
    toastTimer = setTimeout(() => toastEl.classList.remove("show"), 2000);
  }

  function setRangeFill(rng, val) {
    rng.style.setProperty("--p", Math.max(0, Math.min(100, val)) + "%");
  }

  function setSegActive(containerId, val) {
    const box = document.getElementById(containerId);
    if (!box) return;
    box.querySelectorAll(".segBtn").forEach(btn => {
      btn.classList.toggle("active", btn.dataset.val === String(val));
    });
  }

  function fmtSleepBadge(sec) {
    if (sec === 0) return "常亮";
    if (sec >= 60 && sec % 60 === 0) return (sec / 60) + "m";
    return sec + "s";
  }

  function updateDispBadge() {
    document.getElementById("dispBadge").textContent =
      (currentSwap ? "W/Y" : "Y/W") + " · " + fmtSleepBadge(currentSleepSec);
  }

  function wsUrl() {
    const proto = location.protocol === "https:" ? "wss" : "ws";
    return proto + "://" + location.host + "/ws";
  }

  function setStatus(txt, ok) {
    document.getElementById("statusText").textContent = txt;
    document.getElementById("dot").className = "dot " + (ok ? "on" : "off");
  }

  function connectWS() {
    try { ws = new WebSocket(wsUrl()); } catch (e) { scheduleReconnect(); return; }
    ws.onopen = () => setStatus(lastKnownIp ? ("已连接 " + lastKnownIp) : "已连接", true);
    ws.onclose = () => { setStatus("已断开", false); scheduleReconnect(); };
    ws.onerror = () => { try { ws.close(); } catch (e) {} };
    ws.onmessage = (ev) => {
      try { const st = JSON.parse(ev.data); if (st.lamp) applyState(st); } catch (e) {}
    };
  }

  function scheduleReconnect() {
    if (wsTimer) clearTimeout(wsTimer);
    wsTimer = setTimeout(connectWS, 1500);
  }

  function applyState(st) {
    lastState = st;
    const allOn = !!st.allOn;
    document.getElementById("swMaster").checked = allOn;
    document.getElementById("mSub").textContent = allOn ? "全部开启" : "全部关闭";

    const nowMs = Date.now();
    for (let i = 0; i < 2; i++) {
      const L = st.lamp[i];
      const rng = document.getElementById("rng" + i);
      if (!dragging[i] && nowMs >= dragUnlockAt[i]) {
        rng.value = L.pct;
        setRangeFill(rng, L.pct);
        document.getElementById("pct" + i).textContent = L.pct;
      }
      document.getElementById("lamp" + i).classList.toggle("dimmed", !allOn);
    }

    const both = (st.selected === 2);
    if (!both && (st.selected === 0 || st.selected === 1)) {
      lastSingleSel = st.selected;
    }
    document.getElementById("lamp0").classList.toggle("selected", both || st.selected === 0);
    document.getElementById("lamp1").classList.toggle("selected", both || st.selected === 1);
    const selBothBtn = document.getElementById("selBothBtn");
    if (selBothBtn) {
      selBothBtn.textContent = both ? "双路 ✓" : "双路";
      selBothBtn.style.fontWeight = both ? "700" : "";
    }

    if (typeof st.swap === "boolean") {
      currentSwap = st.swap;
      document.getElementById("name0").textContent = st.swap ? "W" : "Y";
      document.getElementById("name1").textContent = st.swap ? "Y" : "W";
      document.getElementById("swSwap").checked = st.swap;
      document.getElementById("swapMsg").textContent = "当前顺序：" + (st.swap ? "W / Y" : "Y / W");
    }
    if (typeof st.oledFlip === "boolean") {
      document.getElementById("swFlip").checked = st.oledFlip;
      document.getElementById("flipMsg").textContent = "当前方向：" + (st.oledFlip ? "已翻转 180°" : "正常");
    }
    if (typeof st.bootStyle === "number") {
      setSegActive("bootStyleSeg", st.bootStyle);
    }
    if (typeof st.oledSleep === "number") {
      currentSleepSec = st.oledSleep;
      setSegActive("oledSleepSeg", st.oledSleep);
    }
    updateDispBadge();
    updatePresetHighlight();

    if (st.ap) document.getElementById("apHint").textContent = "设备热点：" + st.ap;
    if (st.ip) {
      lastKnownIp = st.ip;
      if (ws && ws.readyState === WebSocket.OPEN) {
        document.getElementById("statusText").textContent = "已连接 " + st.ip;
        document.getElementById("dot").className = "dot on";
      }
    }
  }

  async function post(path) {
    try {
      const r = await fetch(path, { method: "POST" });
      let data = null;
      try { data = await r.json(); } catch (e) { data = null; }
      return { ok: r.ok, status: r.status, data };
    } catch (e) {
      return { ok: false, status: 0, data: null, error: "network" };
    }
  }

  function reportCtrlFail(res, what) {
    if (res.ok) return;
    const reason = res.error === "network" ? "网络异常"
      : (res.status === 400 ? "参数无效" : ("HTTP " + res.status));
    setStatus(what + "失败：" + reason, false);
    showToast(what + "失败：" + reason);
  }

  // 总开关
  document.getElementById("swMaster").addEventListener("change", (e) => {
    const prev = !e.target.checked;
    post("/api/master?on=" + (e.target.checked ? 1 : 0))
      .then(res => {
        if (res.ok && res.data) applyState(res.data);
        else {
          e.target.checked = prev;
          reportCtrlFail(res, "总开关");
        }
      });
  });

  // 点击通道标题切换 OLED 选中路
  document.querySelectorAll("[data-select]").forEach(el => {
    el.addEventListener("click", () => {
      const idx = el.getAttribute("data-select");
      post("/api/select?idx=" + idx).then(res => {
        if (res.ok && res.data) applyState(res.data);
        else reportCtrlFail(res, "切换通道");
      });
    });
  });

  // 每路亮度滑块（70ms 节流实时调光 + 同步白条进度）
  function setupLamp(i) {
    const rng = document.getElementById("rng" + i);
    const pct = document.getElementById("pct" + i);
    setRangeFill(rng, parseInt(rng.value, 10) || 0);
    let lastSent = -1;
    let lastSendTime = 0;
    let pendingTimer = null;

    function sendNow(val) {
      lastSent = val;
      lastSendTime = Date.now();
      post("/api/lamp?idx=" + i + "&pct=" + val)
        .then(res => reportCtrlFail(res, "调光"));
    }

    function finishDrag() {
      dragging[i] = false;
      dragUnlockAt[i] = Date.now() + 180;
    }

    rng.addEventListener("input", () => {
      dragging[i] = true;
      dragUnlockAt[i] = 0;
      const val = parseInt(rng.value, 10);
      pct.textContent = val;
      setRangeFill(rng, val);
      const wait = 70 - (Date.now() - lastSendTime);
      if (wait <= 0) {
        if (pendingTimer) { clearTimeout(pendingTimer); pendingTimer = null; }
        if (val !== lastSent) sendNow(val);
      } else if (!pendingTimer) {
        pendingTimer = setTimeout(() => {
          pendingTimer = null;
          const cur = parseInt(rng.value, 10);
          if (cur !== lastSent) sendNow(cur);
        }, wait);
      }
    });
    rng.addEventListener("change", () => {
      finishDrag();
      if (pendingTimer) { clearTimeout(pendingTimer); pendingTimer = null; }
      const val = parseInt(rng.value, 10);
      if (val !== lastSent) sendNow(val);
    });
    rng.addEventListener("pointerup", finishDrag);
    rng.addEventListener("pointercancel", finishDrag);
  }
  setupLamp(0);
  setupLamp(1);

  // 快捷场景预设
  const presetsBox = document.getElementById("presets");
  const presetEditor = document.getElementById("presetEditor");
  const presetRows = document.getElementById("presetRows");
  const presetEditBtn = document.getElementById("presetEditBtn");
  const presetAddBtn = document.getElementById("presetAddBtn");
  const presetSaveBtn = document.getElementById("presetSaveBtn");
  const presetMsg = document.getElementById("presetMsg");

  function curYW() {
    const p0 = parseInt(document.getElementById("rng0").value, 10) || 0;
    const p1 = parseInt(document.getElementById("rng1").value, 10) || 0;
    return currentSwap ? { y: p1, w: p0 } : { y: p0, w: p1 };
  }

  function updatePresetHighlight() {
    if (!lastState) return;
    const allOn = !!lastState.allOn;
    const yPct = lastState.lamp[currentSwap ? 1 : 0].pct;
    const wPct = lastState.lamp[currentSwap ? 0 : 1].pct;
    presetsBox.querySelectorAll(".presetBtn").forEach(btn => {
      const match = allOn &&
        parseInt(btn.dataset.y, 10) === yPct &&
        parseInt(btn.dataset.w, 10) === wPct;
      btn.classList.toggle("active", match);
    });
  }

  function renderPresets() {
    presetsBox.innerHTML = "";
    presets.forEach(p => {
      const btn = document.createElement("button");
      btn.className = "presetBtn";
      btn.textContent = p.name;
      btn.dataset.y = String(p.y);
      btn.dataset.w = String(p.w);
      btn.addEventListener("click", async () => {
        const p0 = currentSwap ? p.w : p.y;
        const p1 = currentSwap ? p.y : p.w;
        const res = await post("/api/lamp?p0=" + p0 + "&p1=" + p1);
        if (res.ok && res.data) applyState(res.data);
        else reportCtrlFail(res, "场景预设");
      });
      presetsBox.appendChild(btn);
    });
    updatePresetHighlight();
  }

  function appendEditorRow(p) {
    const row = document.createElement("div");
    row.className = "presetRow";

    const nameIn = document.createElement("input");
    nameIn.type = "text"; nameIn.maxLength = 23; nameIn.placeholder = "名称（≤23字节）";
    nameIn.value = p.name || "";

    const yTag = document.createElement("span");
    yTag.className = "pTag"; yTag.textContent = "Y";
    const yIn = document.createElement("input");
    yIn.type = "number"; yIn.min = "0"; yIn.max = "100"; yIn.value = String(p.y);

    const wTag = document.createElement("span");
    wTag.className = "pTag"; wTag.textContent = "W";
    const wIn = document.createElement("input");
    wIn.type = "number"; wIn.min = "0"; wIn.max = "100"; wIn.value = String(p.w);

    const capBtn = document.createElement("button");
    capBtn.type = "button"; capBtn.className = "presetMini"; capBtn.textContent = "当前";
    capBtn.addEventListener("click", () => {
      const cur = curYW();
      yIn.value = String(cur.y);
      wIn.value = String(cur.w);
    });

    const delBtn = document.createElement("button");
    delBtn.type = "button"; delBtn.className = "presetMini"; delBtn.textContent = "×";
    delBtn.addEventListener("click", () => {
      row.remove();
      presetAddBtn.disabled = presetRows.children.length >= 8;
    });

    row.append(nameIn, yTag, yIn, wTag, wIn, capBtn, delBtn);
    presetRows.appendChild(row);
    presetAddBtn.disabled = presetRows.children.length >= 8;
  }

  function renderEditor() {
    presetRows.innerHTML = "";
    presets.forEach(appendEditorRow);
    presetMsg.textContent = "";
  }

  presetEditBtn.addEventListener("click", () => {
    editingPresets = !editingPresets;
    presetEditBtn.textContent = editingPresets ? "取消" : "编辑";
    presetsBox.hidden = editingPresets;
    presetEditor.hidden = !editingPresets;
    if (editingPresets) renderEditor();
  });

  presetAddBtn.addEventListener("click", () => {
    if (presetRows.children.length >= 8) return;
    const cur = curYW();
    appendEditorRow({ name: "自定义", y: cur.y, w: cur.w });
  });

  presetSaveBtn.addEventListener("click", async () => {
    const next = [];
    for (const row of presetRows.children) {
      const inputs = row.querySelectorAll("input");
      const name = inputs[0].value.trim();
      const yRaw = inputs[1].value.trim();
      const wRaw = inputs[2].value.trim();
      if (!name) { presetMsg.textContent = "预设名称不能为空"; return; }
      if (new TextEncoder().encode(name).length > 23) {
        presetMsg.textContent = "预设名称「" + name + "」超过 23 字节（约 7 个汉字）";
        return;
      }
      if (!/^\d+$/.test(yRaw) || !/^\d+$/.test(wRaw)) {
        presetMsg.textContent = "预设亮度须为 0~100 的整数";
        return;
      }
      const y = Number(yRaw);
      const w = Number(wRaw);
      if (y < 0 || y > 100 || w < 0 || w > 100) {
        presetMsg.textContent = "预设亮度须在 0~100 范围内";
        return;
      }
      next.push({ name, y, w });
    }
    presetMsg.textContent = "保存中…";
    try {
      const r = await fetch("/api/presets", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify(next),
      });
      if (!r.ok) { presetMsg.textContent = "保存失败：HTTP " + r.status; return; }
      const saved = await r.json();
      if (Array.isArray(saved)) presets = saved;
      renderPresets();
      editingPresets = false;
      presetEditBtn.textContent = "编辑";
      presetsBox.hidden = false;
      presetEditor.hidden = true;
      showToast("预设已保存");
    } catch (e) {
      presetMsg.textContent = "保存失败：网络错误";
    }
  });

  renderPresets();
  fetch("/api/presets").then(r => r.ok ? r.json() : null).then(arr => {
    if (Array.isArray(arr)) { presets = arr; renderPresets(); }
  }).catch(() => {});

  // —— 显示与通道 ——
  document.getElementById("swSwap").addEventListener("change", async (e) => {
    const res = await post("/api/swap?swap=" + (e.target.checked ? 1 : 0));
    if (res.ok && res.data) {
      applyState(res.data);
      showToast("通道顺序：" + (res.data.swap ? "W / Y" : "Y / W"));
    } else {
      e.target.checked = !e.target.checked;
      reportCtrlFail(res, "调换位置");
    }
  });

  document.getElementById("swFlip").addEventListener("change", async (e) => {
    const res = await post("/api/oled/flip?flip=" + (e.target.checked ? 1 : 0));
    if (res.ok && res.data) {
      applyState(res.data);
      showToast(res.data.oledFlip ? "屏幕已翻转 180°" : "屏幕已恢复正常");
    } else {
      e.target.checked = !e.target.checked;
      reportCtrlFail(res, "屏幕翻转");
    }
  });

  document.getElementById("bootStyleSeg").addEventListener("click", async (e) => {
    const btn = e.target.closest(".segBtn");
    if (!btn) return;
    const res = await post("/api/oled/boot?style=" + btn.dataset.val);
    if (res.ok && res.data) {
      applyState(res.data);
      showToast("已切换并正在 OLED 预览");
    } else {
      reportCtrlFail(res, "开屏动画");
    }
  });

  document.getElementById("oledSleepSeg").addEventListener("click", async (e) => {
    const btn = e.target.closest(".segBtn");
    if (!btn) return;
    const val = btn.dataset.val;
    const res = await post("/api/oled/sleep?sec=" + val);
    if (res.ok && res.data) {
      applyState(res.data);
      showToast(val === "0" ? "已设为常亮不熄屏" : ("自动熄屏：" + btn.textContent));
    } else {
      reportCtrlFail(res, "熄屏时间");
    }
  });

  // —— Home Assistant 本地 MQTT ——
  const haEnabled = document.getElementById("haEnabled");
  const haFields = document.getElementById("haFields");
  const haStatus = document.getElementById("haStatus");
  const haBadge = document.getElementById("haBadge");
  const haMsg = document.getElementById("haMsg");
  haEnabled.addEventListener("change", () => { haFields.hidden = !haEnabled.checked; });

  function applyHaCfg(j) {
    if (!j) return;
    haEnabled.checked = !!j.enabled;
    haFields.hidden = !j.enabled;
    document.getElementById("haHost").value = j.host || "";
    document.getElementById("haPort").value = String(j.port || 1883);
    document.getElementById("haUser").value = j.user || "";
    document.getElementById("haPrefix").value = j.prefix || "homeassistant";
    if (!j.enabled) {
      haStatus.textContent = "状态：未启用" + (j.devId ? (" · " + j.devId) : "");
      haBadge.textContent = "未启用";
    } else if (j.connected) {
      haStatus.textContent = "状态：已连接 · " + (j.devId || "");
      haBadge.textContent = "已连接";
    } else {
      haStatus.textContent = "状态：连接中 · " + (j.devId || "");
      haBadge.textContent = "连接中";
    }
  }
  fetch("/api/ha").then(r => r.ok ? r.json() : null).then(applyHaCfg).catch(() => {});

  document.getElementById("saveHa").addEventListener("click", async () => {
    let payload;
    if (!haEnabled.checked) {
      payload = { enabled: false };
    } else {
      const clearPass = document.getElementById("haClearPass").checked;
      const portRaw = document.getElementById("haPort").value.trim() || "1883";
      if (!/^\d+$/.test(portRaw)) {
        haMsg.textContent = "保存失败：端口须为 1~65535 的整数";
        return;
      }
      const portNum = Number(portRaw);
      if (portNum < 1 || portNum > 65535) {
        haMsg.textContent = "保存失败：端口须在 1~65535 范围内";
        return;
      }
      payload = {
        enabled: true,
        host: document.getElementById("haHost").value.trim(),
        port: portNum,
        user: document.getElementById("haUser").value.trim(),
        prefix: document.getElementById("haPrefix").value.trim() || "homeassistant",
      };
      if (clearPass) payload.clearPass = true;
      else payload.pass = document.getElementById("haPass").value;
    }
    haMsg.textContent = "保存中…";
    try {
      const r = await fetch("/api/ha", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify(payload),
      });
      if (!r.ok) {
        haMsg.textContent = r.status === 400
          ? "保存失败：Broker 地址、端口或前缀不合法"
          : ("保存失败：HTTP " + r.status);
        return;
      }
      const j = await r.json();
      document.getElementById("haPass").value = "";
      document.getElementById("haClearPass").checked = false;
      applyHaCfg(j);
      haMsg.textContent = "";
      showToast(payload.enabled ? "HA 配置已保存" : "已停用 HA MQTT");
    } catch (e) {
      haMsg.textContent = "保存失败：网络错误";
    }
  });

  // —— 无线遥控（BLE，支持多设备：CH592F 旋钮 / nRF52840 手势魔杖等）——
  const remoteStatus = document.getElementById("remoteStatus");
  const remoteList = document.getElementById("remoteList");
  const remoteBadge = document.getElementById("remoteBadge");
  const remotePairBtn = document.getElementById("remotePairBtn");
  const remoteUnbindBtn = document.getElementById("remoteUnbindBtn");
  const remoteMsg = document.getElementById("remoteMsg");
  const remCfgFlip = document.getElementById("remCfgFlip");
  const remCfgFlat = document.getElementById("remCfgFlat");
  const remCfgTilt = document.getElementById("remCfgTilt");
  const remCfgTap  = document.getElementById("remCfgTap");
  const remCfgTap3 = document.getElementById("remCfgTap3");
  const remCfgBtn  = document.getElementById("remCfgBtn");
  const remCfgEdge = document.getElementById("remCfgEdge");
  let remotePollTimer = null;
  let remoteLastCount = 0;
  let remoteLastPairSeq = null;

  function renderRemoteList(ids) {
    remoteList.innerHTML = "";
    ids.forEach((id) => {
      const row = document.createElement("div");
      row.className = "setRow";
      const lbl = document.createElement("div");
      lbl.className = "setLabel";
      const sp = document.createElement("span");
      sp.textContent = "ID: " + id;
      lbl.appendChild(sp);
      const del = document.createElement("button");
      del.className = "btn btnDanger";
      del.style.width = "auto";
      del.style.padding = "4px 10px";
      del.textContent = "解绑";
      del.addEventListener("click", async () => {
        if (!confirm("确定解绑遥控器 " + id + "？")) return;
        const res = await post("/api/remote/unbind?id=" + encodeURIComponent(id));
        if (res.ok && res.data) {
          applyRemoteState(res.data);
          showToast("已解绑 " + id);
        } else {
          showToast("解绑失败");
        }
      });
      row.appendChild(lbl);
      row.appendChild(del);
      remoteList.appendChild(row);
    });
  }

  function applyRemoteState(j) {
    if (!j) return;
    const ids = Array.isArray(j.ids) ? j.ids : (j.bound && j.id ? [j.id] : []);
    const max = j.max || 4;
    const full = ids.length >= max;

    renderRemoteList(ids);
    if (ids.length > 0) {
      remoteStatus.textContent = "状态：已绑定 " + ids.length + " / " + max + " 个设备";
      remoteBadge.textContent = "已绑定 " + ids.length;
      remoteUnbindBtn.hidden = false;
    } else {
      remoteStatus.textContent = "状态：未绑定";
      remoteBadge.textContent = "未绑定";
      remoteUnbindBtn.hidden = true;
    }
    if (j.pairing) {
      remoteBadge.textContent = "配对中 " + (j.remainSec || 0) + "s";
      remotePairBtn.disabled = true;
      remotePairBtn.textContent = "等待遥控器配对（" + (j.remainSec || 0) + "s）…";
      remoteMsg.textContent = "请触发遥控器配对广播（旋钮/方块长按 5 秒，或方块倒扣摇 3 下）";
      if (!remotePollTimer) remotePollTimer = setInterval(pollRemoteState, 1000);
    } else {
      remotePairBtn.disabled = full;
      remotePairBtn.textContent = full ? "已达绑定上限（" + max + "）" : "配对无线遥控（30s）";
      if (remotePollTimer) {
        clearInterval(remotePollTimer);
        remotePollTimer = null;
        const pairSeq = (typeof j.lastPairSeq === "number") ? j.lastPairSeq : null;
        const pairedOk = (pairSeq !== null && remoteLastPairSeq !== null)
          ? (pairSeq > remoteLastPairSeq)
          : (ids.length > remoteLastCount);
        remoteMsg.textContent = pairedOk
          ? "配对成功，已保存至设备"
          : "配对窗口已结束，未检测到新设备";
      }
    }
    remoteLastCount = ids.length;
    if (typeof j.lastPairSeq === "number") remoteLastPairSeq = j.lastPairSeq;
    if (j.cfg) {
      remCfgFlip.value = String(j.cfg.flip ?? 1);
      remCfgFlat.value = String(j.cfg.flatRot ?? 1);
      remCfgTilt.value = String(j.cfg.tiltRot ?? 3);
      remCfgTap.value  = String(j.cfg.doubleTap ?? 1);
      remCfgTap3.value = String(j.cfg.tripleTap ?? 2);
      remCfgBtn.value  = String(j.cfg.btnClick ?? 4);
      remCfgEdge.value = String(j.cfg.edgePreset ?? 0);
    }
  }

  async function saveRemoteCfg() {
    const body = {
      flip: Number(remCfgFlip.value),
      flatRot: Number(remCfgFlat.value),
      tiltRot: Number(remCfgTilt.value),
      doubleTap: Number(remCfgTap.value),
      tripleTap: Number(remCfgTap3.value),
      btnClick: Number(remCfgBtn.value),
      edgePreset: Number(remCfgEdge.value),
    };
    try {
      const r = await fetch("/api/remote/config", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify(body),
      });
      if (r.ok) {
        applyRemoteState(await r.json());
        showToast("遥控手势映射已保存");
      } else {
        showToast("保存映射失败");
      }
    } catch {
      showToast("保存映射失败");
    }
  }
  [remCfgFlip, remCfgFlat, remCfgTilt, remCfgTap, remCfgTap3, remCfgBtn, remCfgEdge]
    .forEach(el => el.addEventListener("change", saveRemoteCfg));

  // —— 双路选中快捷切换（单路 <-> 双路往返，保持记忆原单路） ——
  const selBothBtn = document.getElementById("selBothBtn");
  if (selBothBtn) {
    selBothBtn.addEventListener("click", async () => {
      const target = (lastState && lastState.selected === 2) ? lastSingleSel : 2;
      const res = await post("/api/select?idx=" + target);
      if (res.ok && res.data) applyState(res.data);
      else reportCtrlFail(res, "切换双路");
    });
  }

  // —— 配置导出与导入 ——
  const cfgExportBtn = document.getElementById("cfgExportBtn");
  const cfgImportBtn = document.getElementById("cfgImportBtn");
  const cfgFileInput = document.getElementById("cfgFileInput");
  if (cfgExportBtn) {
    cfgExportBtn.addEventListener("click", () => {
      window.location.href = "/api/config/export";
    });
  }
  if (cfgImportBtn && cfgFileInput) {
    cfgImportBtn.addEventListener("click", () => cfgFileInput.click());
    cfgFileInput.addEventListener("change", async () => {
      const file = cfgFileInput.files && cfgFileInput.files[0];
      cfgFileInput.value = "";
      if (!file) return;
      try {
        const text = await file.text();
        JSON.parse(text); // 先在前端校验 JSON 合法性
        const r = await fetch("/api/config/import", {
          method: "POST",
          headers: { "Content-Type": "application/json" },
          body: text,
        });
        if (r.ok) {
          showToast("配置已导入，正在刷新…");
          setTimeout(() => location.reload(), 600);
        } else if (r.status === 413) {
          showToast("导入失败：配置文件过大（上限 2 KB）");
        } else if (r.status === 400) {
          showToast("导入失败：配置格式不合法");
        } else {
          showToast("导入失败：HTTP " + r.status);
        }
      } catch {
        showToast("导入失败：无法解析 JSON 文件");
      }
    });
  }

  function pollRemoteState() {
    fetch("/api/remote").then(r => r.ok ? r.json() : null)
      .then(applyRemoteState).catch(() => {});
  }

  remotePairBtn.addEventListener("click", async () => {
    const res = await post("/api/remote/pair");
    if (res.ok && res.data) applyRemoteState(res.data);
    else showToast("开启配对失败");
  });

  remoteUnbindBtn.addEventListener("click", async () => {
    if (!confirm("确定解除全部无线遥控器绑定？")) return;
    const res = await post("/api/remote/unbind");
    if (res.ok && res.data) {
      applyRemoteState(res.data);
      showToast("已解除全部遥控器绑定");
    } else {
      showToast("解除绑定失败");
    }
  });
  pollRemoteState();

  // —— 网络配置 ——
  const useStatic = document.getElementById("useStatic");
  const staticFields = document.getElementById("staticFields");
  useStatic.addEventListener("change", () => { staticFields.hidden = !useStatic.checked; });

  const offline = document.getElementById("offline");
  const offlineWarn = document.getElementById("offlineWarn");
  function showOfflineWarn() { offlineWarn.hidden = !offline.checked; }
  offline.addEventListener("change", showOfflineWarn);

  const scanBtn = document.getElementById("scanBtn");
  const scanList = document.getElementById("scanList");
  scanBtn.addEventListener("click", async () => {
    scanBtn.disabled = true;
    const oldTxt = scanBtn.textContent;
    scanBtn.textContent = "扫描中…";
    try {
      const r = await fetch("/api/scan");
      if (!r.ok) {
        scanList.innerHTML = "";
        const d = document.createElement("div");
        d.className = "scanEmpty"; d.textContent = "扫描失败，请稍后重试";
        scanList.appendChild(d); scanList.hidden = false; return;
      }
      const arr = await r.json();
      scanList.innerHTML = "";
      if (!Array.isArray(arr) || arr.length === 0) {
        const d = document.createElement("div");
        d.className = "scanEmpty"; d.textContent = "未发现 WiFi（可手动输入 SSID）";
        scanList.appendChild(d);
      } else {
        arr.sort((a, b) => b.rssi - a.rssi).forEach(ap => {
          const item = document.createElement("div");
          item.className = "scanItem";
          const ssid = document.createElement("span");
          ssid.className = "si-ssid"; ssid.textContent = ap.ssid;
          const auth = document.createElement("span");
          auth.className = "si-auth"; auth.textContent = (ap.auth ? "🔒 " : "") + ap.rssi + "dBm";
          item.append(ssid, auth);
          item.addEventListener("click", () => {
            document.getElementById("ssid").value = ap.ssid;
            document.getElementById("password").focus();
          });
          scanList.appendChild(item);
        });
      }
      scanList.hidden = false;
    } catch (e) {
      scanList.innerHTML = "";
      const d = document.createElement("div");
      d.className = "scanEmpty"; d.textContent = "扫描失败（网络错误）";
      scanList.appendChild(d); scanList.hidden = false;
    } finally {
      scanBtn.disabled = false;
      scanBtn.textContent = oldTxt;
    }
  });

  const openNet = document.getElementById("openNet");
  document.getElementById("saveNet").addEventListener("click", async () => {
    const body = {
      ssid: document.getElementById("ssid").value,
      useStatic: useStatic.checked,
      offline: offline.checked,
      staticIp: document.getElementById("staticIp").value.trim(),
      gateway: document.getElementById("gateway").value.trim(),
      netmask: document.getElementById("netmask").value.trim(),
    };
    const pw = document.getElementById("password").value;
    if (openNet && openNet.checked) body.password = "";
    else if (pw) body.password = pw;
    const msg = document.getElementById("netMsg");
    msg.textContent = "保存中…";
    try {
      const r = await fetch("/api/net", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify(body),
      });
      if (r.status === 400) {
        const detail = await r.text().catch(() => "");
        msg.textContent = "保存失败：" + (detail.trim() || "参数无效");
      } else if (!r.ok) {
        msg.textContent = "保存失败：HTTP " + r.status;
      } else if (r.ok) {
        const j = await r.json().catch(() => null);
        if (j && j.ok) {
          if (openNet) openNet.checked = false;
          msg.textContent = (offline.checked && !body.ssid)
            ? "已进入离线模式，设备热点将关闭（按住旋钮上电可重开）"
            : "已保存，正在重连 WiFi…";
          showToast("网络配置已保存");
        } else {
          msg.textContent = "保存失败：设备写入 NVS 失败";
        }
      }
    } catch (e) {
      msg.textContent = "保存失败：网络错误";
    }
  });

  document.getElementById("clearNet").addEventListener("click", async () => {
    const clearText = offline.checked
      ? "确定清除已保存的 WiFi 配网信息？\n离线使用已开启，清除后设备热点保持关闭；重新开启请按住旋钮再上电。"
      : "确定清除已保存的 WiFi 配网信息？\n清除后设备会断开路由器并重新开启热点，需要重新配网。";
    if (!confirm(clearText)) return;
    const cmsg = document.getElementById("netMsg");
    cmsg.textContent = "正在清除配网…";
    try {
      const r = await fetch("/api/net/clear", { method: "POST" });
      if (!r.ok) { cmsg.textContent = "清除失败：HTTP " + r.status; return; }
      document.getElementById("ssid").value = "";
      document.getElementById("password").value = "";
      setTimeout(() => {
        fetch("/api/net").then(x => x.ok ? x.json() : null).then(j => {
          if (j && j.lastClear === 1) cmsg.textContent = "已清除配网";
          else if (j && j.lastClear === 0) cmsg.textContent = "清除失败：NVS 写入出错";
          else cmsg.textContent = "清除状态未确认，请刷新页面检查";
        }).catch(() => {
          cmsg.textContent = "清除状态未确认，请刷新页面检查";
        });
      }, 900);
    } catch (e) {
      cmsg.textContent = "清除失败：网络错误";
    }
  });

  fetch("/api/net").then(r => r.ok ? r.json() : null).then(cfg => {
    if (!cfg) return;
    document.getElementById("ssid").value = cfg.ssid || "";
    useStatic.checked = !!cfg.useStatic;
    staticFields.hidden = !cfg.useStatic;
    offline.checked = !!cfg.offline;
    showOfflineWarn();
    document.getElementById("staticIp").value = cfg.staticIp || "";
    document.getElementById("gateway").value = cfg.gateway || "";
    document.getElementById("netmask").value = cfg.netmask || "";
    document.getElementById("apHint").textContent = "设备热点：" + (cfg.ap || "—");
    document.getElementById("netBadge").textContent =
      cfg.offline && !cfg.ssid ? "离线" : (cfg.ssid || "未配网");
  }).catch(() => {});

  // —— 名称与上电行为 ——
  const bootMsg = document.getElementById("bootMsg");
  const bootBadge = document.getElementById("bootBadge");
  const bootNames = { 0: "恢复上次", 1: "自动全开", 2: "默认全关" };
  fetch("/api/boot").then(r => r.ok ? r.json() : null).then(j => {
    if (j && typeof j.mode === "number") {
      setSegActive("bootModeSeg", j.mode);
      bootBadge.textContent = bootNames[j.mode] || "恢复上次";
    }
  }).catch(() => {});

  document.getElementById("bootModeSeg").addEventListener("click", async (e) => {
    const btn = e.target.closest(".segBtn");
    if (!btn) return;
    const mode = parseInt(btn.dataset.val, 10);
    try {
      const res = await fetch("/api/boot?mode=" + mode, { method: "POST" });
      const j = await res.json().catch(() => null);
      if (res.ok && j && j.ok) {
        setSegActive("bootModeSeg", mode);
        bootBadge.textContent = bootNames[mode] || "";
        bootMsg.textContent = "";
        showToast("上电行为：" + (bootNames[mode] || ""));
      } else {
        bootMsg.textContent = "保存失败：设备写入失败";
      }
    } catch (err) {
      bootMsg.textContent = "保存失败：网络错误";
    }
  });

  const nameMsg = document.getElementById("nameMsg");
  let apOn = true;
  function applyDevTitle(name) {
    document.getElementById("devTitle").textContent = (name || "LAMPAS").toUpperCase();
    document.title = name || "Lampas";
  }
  fetch("/api/name").then(r => r.ok ? r.json() : null).then(j => {
    if (!j) return;
    if (j.device) { document.getElementById("devName").value = j.device; applyDevTitle(j.device); }
    if (j.ap) {
      document.getElementById("apName").value = j.ap;
      document.getElementById("apHint").textContent = "设备热点：" + j.ap;
    }
    if (typeof j.apOn === "boolean") apOn = j.apOn;
  }).catch(() => {});

  document.getElementById("saveName").addEventListener("click", async () => {
    const dev = document.getElementById("devName").value.trim();
    const ap = document.getElementById("apName").value.trim();
    nameMsg.textContent = "保存中…";
    try {
      const r = await fetch("/api/name", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ device: dev, ap: ap }),
      });
      const j = await r.json().catch(() => null);
      if (r.status === 400) {
        nameMsg.textContent = "设备名限 21 位可打印 ASCII；热点名限 32 字节可打印 ASCII";
      } else if (r.ok && j && j.ok) {
        applyDevTitle(dev || "Lampas");
        document.getElementById("apHint").textContent = "设备热点：" + (ap || "Lampas-XXXX");
        let suffix = "";
        if (ap) suffix = apOn ? "（热点将短暂重启）" : "（热点重开后生效）";
        nameMsg.textContent = "";
        showToast("名称已保存" + suffix);
      } else {
        nameMsg.textContent = "保存失败";
      }
    } catch (e) {
      nameMsg.textContent = "保存失败：网络错误";
    }
  });

  // —— 固件更新（本地流式 OTA） ——
  const otaBadge = document.getElementById("otaBadge");
  const otaInfo = document.getElementById("otaInfo");
  const otaProgWrap = document.getElementById("otaProgWrap");
  const otaFill = document.getElementById("otaFill");
  const otaProgText = document.getElementById("otaProgText");
  const otaUploadBtn = document.getElementById("otaUploadBtn");
  const otaFileInput = document.getElementById("otaFileInput");
  const otaMsg = document.getElementById("otaMsg");
  let otaMaxSize = 0;
  let otaNextPart = "";
  let otaBusy = false;

  function loadOtaInfo() {
    return fetch("/api/ota").then(r => r.ok ? r.json() : null).then(j => {
      if (!j) return null;
      otaMaxSize = j.maxSize || 0;
      otaNextPart = j.next || "";
      otaBadge.textContent = j.version || j.partition || "—";
      const kb = otaMaxSize ? Math.floor(otaMaxSize / 1024) + " KB" : "不可用";
      otaInfo.textContent =
        "版本：" + (j.version || "—") +
        " · 分区：" + (j.partition || "—") + (j.next ? (" → " + j.next) : "") +
        " · 编译：" + [j.date, j.time].filter(Boolean).join(" ") +
        " · 上限：" + kb;
      return j;
    }).catch(() => null);
  }

  function waitRebootAndReload() {
    const start = Date.now();
    const timer = setInterval(async () => {
      if (Date.now() - start > 35000) {
        clearInterval(timer);
        otaBusy = false;
        otaUploadBtn.disabled = false;
        otaMsg.textContent = "等待重启超时，请手动刷新页面确认新版本";
        return;
      }
      try {
        const r = await fetch("/api/ota", { cache: "no-store" });
        if (r.ok) {
          const j = await r.json().catch(() => null);
          if (j && j.updating === false) {
            clearInterval(timer);
            otaMsg.textContent = "新固件已上线，正在刷新页面…";
            showToast("固件升级成功");
            setTimeout(() => location.reload(), 600);
          }
        }
      } catch (e) {}
    }, 1500);
  }

  if (otaUploadBtn && otaFileInput) {
    loadOtaInfo();
    otaUploadBtn.addEventListener("click", () => {
      if (!otaBusy) otaFileInput.click();
    });
    otaFileInput.addEventListener("change", () => {
      const file = otaFileInput.files && otaFileInput.files[0];
      otaFileInput.value = "";
      if (!file || otaBusy) return;
      if (!file.name.toLowerCase().endsWith(".bin")) {
        otaMsg.textContent = "请选择编译生成的 .bin 固件文件";
        return;
      }
      if (otaMaxSize > 0 && file.size > otaMaxSize) {
        otaMsg.textContent = "固件体积超出单槽上限（" + Math.ceil(file.size / 1024) + " KB > " + Math.floor(otaMaxSize / 1024) + " KB）";
        return;
      }
      const sizeKb = (file.size / 1024).toFixed(1);
      const targetTip = otaNextPart ? ("到分区 " + otaNextPart) : "";
      if (!confirm("确定刷写固件 " + file.name + "（" + sizeKb + " KB）" + targetTip + "？\n升级期间请勿断电，完成后设备会自动重启。")) {
        return;
      }

      otaBusy = true;
      otaUploadBtn.disabled = true;
      otaProgWrap.hidden = false;
      otaFill.style.width = "0%";
      otaProgText.textContent = "0%";
      otaMsg.textContent = "正在上传并写入固件，请勿断电…";

      const xhr = new XMLHttpRequest();
      xhr.open("POST", "/api/ota");
      xhr.timeout = 120000;
      xhr.setRequestHeader("Content-Type", "application/octet-stream");
      xhr.setRequestHeader("X-Lampas-OTA", "1");
      xhr.upload.onprogress = (ev) => {
        if (!ev.lengthComputable || ev.total <= 0) return;
        const pct = Math.min(99, Math.floor((ev.loaded * 100) / ev.total));
        otaFill.style.width = pct + "%";
        otaProgText.textContent = pct + "%";
      };
      xhr.onload = () => {
        let j = null;
        try { j = JSON.parse(xhr.responseText); } catch (e) {}
        if (xhr.status >= 200 && xhr.status < 300 && j && j.ok) {
          otaFill.style.width = "100%";
          otaProgText.textContent = "100%";
          otaMsg.textContent = "固件写入并校验通过，设备正在重启…";
          setTimeout(waitRebootAndReload, 1500);
        } else {
          otaBusy = false;
          otaUploadBtn.disabled = false;
          const reason = (j && j.error) ? j.error : ("HTTP " + xhr.status);
          otaMsg.textContent = "升级失败：" + reason;
          showToast("升级失败：" + reason);
        }
      };
      const resetOtaErr = (msgText, toastText) => {
        otaBusy = false;
        otaUploadBtn.disabled = false;
        otaMsg.textContent = msgText;
        showToast(toastText);
      };
      xhr.onerror = () => resetOtaErr("升级失败：网络连接中断", "升级失败：网络中断");
      xhr.ontimeout = () => resetOtaErr("升级失败：上传超时", "升级失败：上传超时");
      xhr.onabort = () => resetOtaErr("升级已取消", "升级已取消");
      xhr.send(file);
    });
  }

  // 初始化状态与 WS
  fetch("/api/state").then(r => r.ok ? r.json() : null)
    .then(st => { if (st) applyState(st); }).catch(() => {});
  connectWS();
  setInterval(() => {
    if (otaBusy) return;   // OTA 期间暂缓轮询，避免争抢单线程 httpd
    fetch("/api/state").then(r => r.ok ? r.json() : null)
      .then(st => { if (st) applyState(st); }).catch(() => {});
  }, 3000);
})();
