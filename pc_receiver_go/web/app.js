(() => {
  "use strict";
  const $ = (selector) => document.querySelector(selector);
  const fields = {receiveMode: $("#receive-mode"), bind: $("#bind"), port: $("#port"), output: $("#output"), ftpPort: $("#ftp-port"), ftpPassivePort: $("#ftp-passive-port"), ftpUsername: $("#ftp-username"), ftpPassword: $("#ftp-password"), p4Host: $("#p4-host"), p4Port: $("#p4-port"), senderID: $("#sender-id"), repeat: $("#repeat"), timeout: $("#timeout")};
  let initialized = false, lastPreviewURL = "", lastLogSignature = "", lifecycle, toastTimer;

  async function api(path, options = {}) {
    const response = await fetch(path, {cache: "no-store", ...options, headers: options.body ? {"Content-Type": "application/json"} : {}});
    const data = await response.json().catch(() => ({}));
    if (!response.ok) throw new Error(data.error || `요청 실패 (${response.status})`);
    return data;
  }
  function toast(message, error = false) {
    const node = $("#toast"); node.textContent = message; node.classList.toggle("error", error); node.classList.add("show");
    clearTimeout(toastTimer); toastTimer = setTimeout(() => node.classList.remove("show"), 2600);
  }
  function connectLifecycle() { if (!lifecycle) lifecycle = new EventSource("/api/lifecycle"); }
  connectLifecycle();
  window.addEventListener("pagehide", () => { fetch("/api/ui/closing", {method: "POST", keepalive: true}).catch(() => {}); lifecycle?.close(); lifecycle = null; });
  window.addEventListener("pageshow", connectLifecycle);

  function setForm(config) {
    fields.receiveMode.value = config.receive_mode ?? "tcp"; fields.bind.value = config.bind ?? ""; fields.port.value = config.port ?? ""; fields.output.value = config.output ?? "";
    fields.ftpPort.value = config.ftp?.port ?? ""; fields.ftpPassivePort.value = config.ftp?.passive_port ?? ""; fields.ftpUsername.value = config.ftp?.username ?? ""; fields.ftpPassword.value = "";
    fields.p4Host.value = config.p4_remote?.host ?? ""; fields.p4Port.value = config.p4_remote?.port ?? "";
    fields.senderID.value = config.s3_sender?.sender_id ?? ""; fields.repeat.value = config.s3_sender?.repeat ?? ""; fields.timeout.value = config.s3_sender?.timeout ?? "";
  }
  function configPatch() { const ftp = {port: fields.ftpPort.value.trim(), passive_port: fields.ftpPassivePort.value.trim(), username: fields.ftpUsername.value.trim()}; if (fields.ftpPassword.value) ftp.password = fields.ftpPassword.value; return {receive_mode: fields.receiveMode.value, bind: fields.bind.value.trim(), port: fields.port.value.trim(), ftp, output: fields.output.value.trim(), p4_remote: {host: fields.p4Host.value.trim(), port: fields.p4Port.value.trim()}, s3_sender: {sender_id: fields.senderID.value.trim(), repeat: fields.repeat.value.trim(), timeout: fields.timeout.value.trim(), config_port: "5003"}}; }
  async function saveConfig() { await api("/api/config", {method: "POST", body: JSON.stringify(configPatch())}); }
  function renderLogs(logs = []) {
    const shown = logs.slice(-12), signature = shown.map((item) => `${item.time}|${item.message}`).join("\n"); if (signature === lastLogSignature) return; lastLogSignature = signature;
    const list = $("#log-list"); if (!shown.length) { list.innerHTML = '<p class="empty-log">아직 기록된 활동이 없습니다.</p>'; return; }
    list.replaceChildren(...shown.map((item) => { const row = document.createElement("div"); row.className = "log-entry"; const time = document.createElement("time"); time.textContent = item.time; const message = document.createElement("span"); message.textContent = item.message; row.append(time, message); return row; })); list.scrollTop = list.scrollHeight;
  }
  function render(state) {
    if (!initialized) { setForm(state.config); initialized = true; }
    const configured = state.config.provisioning_complete || state.config.legacy_config || (state.config.receive_mode === "ftp" && state.config.ftp?.password_configured);
    $("#setup-overlay").hidden = configured; $("#p4-status").textContent = state.config.p4_device_id ? "설정됨" : (configured ? "Legacy" : "미설정");
    $("#wifi-status").textContent = state.config.p4_ssid || "상태 미확인"; $("#server-status").textContent = state.server_status; $("#remote-status").textContent = state.remote_status; $("#ready-label").textContent = state.server_running ? "READY" : "RECEIVER";
    $("#preview-caption").textContent = state.preview_caption;
    if (state.preview_url && state.preview_url !== lastPreviewURL) { lastPreviewURL = state.preview_url; const image = $("#preview-image"); image.onload = () => { image.hidden = false; $("#preview-empty").hidden = true; }; image.onerror = () => toast("JPEG 미리보기를 표시하지 못했습니다.", true); image.src = state.preview_url; }
    renderLogs(state.logs);
  }
  async function poll() { try { render(await api("/api/state")); } catch { $("#server-status").textContent = "UI 연결 끊김"; } finally { setTimeout(poll, 700); } }
  $("#settings-button").addEventListener("click", () => $("#settings-dialog").showModal());
  $("#save-button").addEventListener("click", async () => { try { await saveConfig(); $("#settings-dialog").close(); toast("설정을 저장했습니다."); } catch (error) { toast(error.message, true); } });
  document.querySelectorAll("[data-command]").forEach((button) => button.addEventListener("click", async () => { try { await saveConfig(); await api("/api/remote", {method: "POST", body: JSON.stringify({command: button.dataset.command})}); } catch (error) { toast(error.message, true); } }));
  $("#s3-button").addEventListener("click", async () => { try { await saveConfig(); await api("/api/s3", {method: "POST"}); } catch (error) { toast(error.message, true); } });
  function toggleFullscreen(off = false) { if (off) document.body.classList.remove("preview-fullscreen"); else document.body.classList.toggle("preview-fullscreen"); }
  $("#fullscreen-button").addEventListener("click", () => toggleFullscreen()); $("#preview-stage").addEventListener("dblclick", () => toggleFullscreen()); document.addEventListener("keydown", (event) => { if (event.key === "Escape") toggleFullscreen(true); });
  poll();
})();
