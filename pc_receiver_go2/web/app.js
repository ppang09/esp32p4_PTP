(() => {
  "use strict";

  const $ = (selector) => document.querySelector(selector);
  const fields = {
    bind: $("#bind"),
    port: $("#port"),
    output: $("#output"),
    token: $("#token"),
    p4Host: $("#p4-host"),
    p4Port: $("#p4-port"),
    p4Key: $("#p4-key"),
    senderID: $("#sender-id"),
    repeat: $("#repeat"),
    timeout: $("#timeout"),
  };

  let initialized = false;
  let lastPreviewURL = "";
  let lastLogSignature = "";
  let toastTimer;
  let lifecycle;

  function connectLifecycle() {
    if (lifecycle) return;
    lifecycle = new EventSource("/api/lifecycle");
  }

  connectLifecycle();

  window.addEventListener("pagehide", () => {
    fetch("/api/ui/closing", {method: "POST", keepalive: true}).catch(() => {});
    if (lifecycle) {
      lifecycle.close();
      lifecycle = null;
    }
  });

  window.addEventListener("pageshow", () => {
    connectLifecycle();
  });

  function showToast(message, error = false) {
    const toast = $("#toast");
    toast.textContent = message;
    toast.classList.toggle("error", error);
    toast.classList.add("show");
    clearTimeout(toastTimer);
    toastTimer = setTimeout(() => toast.classList.remove("show"), 2600);
  }

  async function api(path, options = {}) {
    const response = await fetch(path, {
      cache: "no-store",
      ...options,
      headers: options.body ? {"Content-Type": "application/json"} : {},
    });
    const data = await response.json().catch(() => ({}));
    if (!response.ok) throw new Error(data.error || `요청 실패 (${response.status})`);
    return data;
  }

  function setForm(config) {
    fields.bind.value = config.bind ?? "";
    fields.port.value = config.port ?? "";
    fields.output.value = config.output ?? "";
    fields.token.value = config.token ?? "";
    fields.p4Host.value = config.p4_remote?.host ?? "";
    fields.p4Port.value = config.p4_remote?.port ?? "";
    fields.p4Key.value = config.p4_remote?.key ?? "";
    fields.senderID.value = config.s3_sender?.sender_id ?? "";
    fields.repeat.value = config.s3_sender?.repeat ?? "";
    fields.timeout.value = config.s3_sender?.timeout ?? "";
  }

  function collectConfig() {
    return {
      bind: fields.bind.value.trim(),
      port: fields.port.value.trim(),
      output: fields.output.value.trim(),
      token: fields.token.value.trim(),
      p4_remote: {
        host: fields.p4Host.value.trim(),
        port: fields.p4Port.value.trim(),
        key: fields.p4Key.value,
      },
      s3_sender: {
        sender_id: fields.senderID.value.trim(),
        repeat: fields.repeat.value.trim(),
        timeout: fields.timeout.value.trim(),
        config_port: "5003",
      },
    };
  }

  async function saveConfig(notify = false) {
    await api("/api/config", {method: "POST", body: JSON.stringify(collectConfig())});
    if (notify) showToast("설정을 저장했습니다.");
  }

  function renderLogs(logs) {
    logs = logs || [];
    const signature = logs.map((item) => `${item.time}|${item.message}`).join("\n");
    if (signature === lastLogSignature) return;
    lastLogSignature = signature;
    const list = $("#log-list");
    if (!logs.length) {
      list.innerHTML = '<p class="empty-log">아직 기록된 활동이 없습니다.</p>';
      return;
    }
    list.replaceChildren(...logs.map((item) => {
      const row = document.createElement("div");
      row.className = "log-entry";
      const time = document.createElement("span");
      time.className = "log-time";
      time.textContent = item.time;
      const message = document.createElement("span");
      message.className = "log-message";
      message.textContent = item.message;
      row.append(time, message);
      return row;
    }));
    list.scrollTop = list.scrollHeight;
  }

  function render(state) {
    if (!initialized) {
      setForm(state.config);
      initialized = true;
    }
    $("#server-status").textContent = state.server_status;
    $("#status-dot").classList.toggle("running", state.server_running);
    $("#server-button").classList.toggle("running", state.server_running);
    $("#server-button-label").textContent = state.server_running ? "서버 중지" : "서버 시작";
    $("#remote-status").textContent = state.remote_status;
    document.querySelectorAll("[data-command], #s3-button").forEach((button) => {
      button.disabled = state.remote_busy;
    });
    $("#preview-caption").textContent = state.preview_caption;
    if (state.preview_url && state.preview_url !== lastPreviewURL) {
      lastPreviewURL = state.preview_url;
      const image = $("#preview-image");
      image.onload = () => {
        image.hidden = false;
        $("#preview-empty").hidden = true;
        const dimensions = `${image.naturalWidth.toLocaleString()} × ${image.naturalHeight.toLocaleString()}`;
        $("#preview-caption").textContent = `${state.preview_caption} · ${dimensions}`;
      };
      image.onerror = () => showToast("JPEG 미리보기를 표시하지 못했습니다.", true);
      image.src = state.preview_url;
    }
    renderLogs(state.logs);
  }

  async function poll() {
    try {
      render(await api("/api/state"));
    } catch (error) {
      $("#server-status").textContent = "UI 연결 끊김";
    } finally {
      setTimeout(poll, 700);
    }
  }

  $("#server-button").addEventListener("click", async () => {
    const isRunning = $("#server-button").classList.contains("running");
    try {
      if (isRunning) {
        await api("/api/server/stop", {method: "POST"});
      } else {
        await saveConfig();
        await api("/api/server/start", {method: "POST"});
      }
    } catch (error) {
      showToast(error.message, true);
    }
  });

  $("#save-button").addEventListener("click", async () => {
    try {
      await saveConfig(true);
    } catch (error) {
      showToast(error.message, true);
    }
  });

  document.querySelectorAll("[data-command]").forEach((button) => {
    button.addEventListener("click", async () => {
      try {
        await saveConfig();
        await api("/api/remote", {
          method: "POST",
          body: JSON.stringify({command: button.dataset.command}),
        });
      } catch (error) {
        showToast(error.message, true);
      }
    });
  });

  $("#s3-button").addEventListener("click", async () => {
    try {
      await saveConfig();
      await api("/api/s3", {method: "POST"});
    } catch (error) {
      showToast(error.message, true);
    }
  });

  function toggleFullscreen(forceOff = false) {
    if (forceOff) {
      document.body.classList.remove("preview-fullscreen");
    } else {
      document.body.classList.toggle("preview-fullscreen");
    }
  }

  $("#fullscreen-button").addEventListener("click", () => toggleFullscreen());
  $("#preview-stage").addEventListener("dblclick", () => toggleFullscreen());
  document.addEventListener("keydown", (event) => {
    if (event.key === "Escape") toggleFullscreen(true);
    if (event.key === "F11") {
      event.preventDefault();
      toggleFullscreen();
    }
  });

  poll();
})();
