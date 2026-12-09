const $ = (id) => document.getElementById(id);

function fmtBytes(n) {
  n = Number(n || 0);
  if (n <= 0) return "0 B";
  const units = ["B", "KiB", "MiB", "GiB", "TiB"];
  let i = 0;
  while (n >= 1024 && i < units.length - 1) {
    n /= 1024;
    i++;
  }
  const digits = n >= 100 || i === 0 ? 0 : n >= 10 ? 1 : 2;
  return `${n.toFixed(digits)} ${units[i]}`;
}

function fmtTime(iso) {
  if (!iso) return "—";
  const d = new Date(iso);
  if (Number.isNaN(d.getTime())) return iso;
  return d.toLocaleString();
}

function relTime(iso) {
  if (!iso) return "—";
  const d = new Date(iso);
  if (Number.isNaN(d.getTime())) return iso;
  const delta = d.getTime() - Date.now();
  const abs = Math.abs(delta);
  const min = Math.round(abs / 60000);
  const hour = Math.round(abs / 3600000);
  const day = Math.round(abs / 86400000);
  let text = min < 90 ? `${min}m` : hour < 48 ? `${hour}h` : `${day}d`;
  return delta >= 0 ? `in ${text}` : `${text} ago`;
}

async function api(path, opts = {}) {
  const res = await fetch(path, {
    headers: { "Content-Type": "application/json", ...(opts.headers || {}) },
    ...opts,
  });
  const data = await res.json().catch(() => ({}));
  if (!res.ok) throw new Error(data.error || res.statusText);
  return data;
}

function renderKpis(status, archives) {
  const usedPct = status.disk && status.disk.available && status.disk.total
    ? Math.round((status.disk.used / status.disk.total) * 100)
    : null;
  const cards = [
    ["Scheduler", status.enabled ? "Enabled" : "Disabled", status.timer?.available
      ? (status.timer.active ? "systemd timer active" : "systemd timer inactive")
      : "config flag only"],
    ["Sources", `${status.enabled_sources || 0} / ${status.source_count || 0}`, `${status.due_count || 0} due now`],
    ["Archive store", status.archive_target || "—", usedPct != null ? `${usedPct}% used · ${fmtBytes(status.disk.free)} free` : "path not mounted"],
    ["Stored backups", String(status.archive_count || 0), fmtBytes(status.backup_bytes)],
    ["Last run", relTime(status.last_run), fmtTime(status.last_run)],
    ["Next due", relTime(status.next_due), status.due_count ? "Backup overdue" : "On schedule"],
  ];
  $("kpis").innerHTML = cards.map(([label, value, hint]) => `
    <div class="kpi">
      <div class="label">${label}</div>
      <div class="value">${value}</div>
      <div class="hint">${hint || ""}</div>
    </div>`).join("");
}

function sourceRow(src, busy) {
  const badge = `<span class="pill ${src.status}">${src.status}</span>`;
  return `<tr>
    <td>
      <div class="path">${src.source}</div>
      ${src.pattern !== src.source ? `<div class="muted">${src.pattern}</div>` : ""}
      ${badge}
    </td>
    <td class="path">${src.archive_prefix}</td>
    <td>${src.full_backup_interval} / ${src.incremental_interval}</td>
    <td>${relTime(src.last_run_time)}<div class="muted">${src.last_archive_name || ""}</div></td>
    <td>${src.next_kind} · ${relTime(src.next_due)}</td>
    <td>
      <div class="row-actions">
        <button class="btn tiny primary" data-act="backup" data-source="${encodeURIComponent(src.source)}" ${busy ? "disabled" : ""}>Now</button>
        <button class="btn tiny ghost" data-act="${src.enabled ? "disable" : "enable"}" data-index="${src.index}">${src.enabled ? "Disable" : "Enable"}</button>
        <button class="btn tiny ghost" data-act="edit" data-index="${src.index}">Edit</button>
        <button class="btn tiny ghost" data-act="delete" data-index="${src.index}">Remove</button>
      </div>
    </td>
  </tr>`;
}

function renderSources(sources, busy) {
  $("sources-body").innerHTML = sources.length
    ? sources.map((s) => sourceRow(s, busy)).join("")
    : `<tr><td colspan="6" class="empty">No backup paths configured.</td></tr>`;
}

function renderJob(jobs) {
  const job = (jobs || []).find((j) => j.status === "running") || (jobs || [])[0];
  if (!job || job.status !== "running") {
    $("job-active").classList.add("hidden");
    $("job-empty").classList.remove("hidden");
    $("job-kind").textContent = job && job.status ? `Last: ${job.status}` : "";
    return;
  }
  $("job-empty").classList.add("hidden");
  $("job-active").classList.remove("hidden");
  $("job-kind").textContent = job.kind || "auto";
  $("job-source").textContent = job.source || "";
  $("job-phase").textContent = job.phase || "Running";
  $("job-bar").style.width = `${Math.max(2, job.percent || 0)}%`;
  $("job-percent").textContent = `${Math.round(job.percent || 0)}%`;
  $("job-files").textContent = job.files_total ? `${job.files_done}/${job.files_total} files` : "";
  $("job-bytes").textContent = job.bytes_total ? `${fmtBytes(job.bytes_done)} / ${fmtBytes(job.bytes_total)}` : "";
  $("job-log").textContent = (job.log || []).slice(-20).join("\n");
  $("job-log").scrollTop = $("job-log").scrollHeight;
}

function renderHistogram(buckets) {
  const el = $("histogram");
  const empty = $("histogram-empty");
  if (!buckets || !buckets.length) {
    el.innerHTML = "";
    empty.classList.remove("hidden");
    return;
  }
  empty.classList.add("hidden");
  const max = Math.max(...buckets.map((b) => Number(b.bytes) || 0), 1);
  el.innerHTML = buckets.map((b) => {
    const h = Math.max(4, Math.round((Number(b.bytes) / max) * 150));
    return `<div class="bar-col" title="${b.name}: ${fmtBytes(b.bytes)}">
      <div class="bar ${b.kind}" style="height:${h}px"></div>
      <div class="bar-label">${b.label}</div>
    </div>`;
  }).join("");
}

function renderArchives(archives) {
  $("archives-body").innerHTML = (archives || []).slice(0, 20).map((a) => `
    <tr>
      <td class="path">${a.name}<div class="muted">${a.path}</div></td>
      <td><span class="pill ${a.kind === "full" ? "enabled" : "idle"}">${a.kind}</span></td>
      <td class="path">${a.source || "—"}</td>
      <td>${fmtBytes(a.on_disk_bytes)}</td>
      <td>${fmtBytes(a.uncompressed_bytes)}</td>
      <td>${a.files || "—"}</td>
    </tr>`).join("") || `<tr><td colspan="6" class="empty">No archives discovered under the store path.</td></tr>`;
}

function fillDefaults(cfg) {
  const form = $("defaults-form");
  form.archive_target.value = cfg.archive_target || "";
  form.full_backup_interval.value = cfg.full_backup_interval || "";
  form.incremental_interval.value = cfg.incremental_interval || "";
  form.parallelism.value = cfg.parallelism || 2;
  form.hpack_path.value = cfg.hpack_path || "";
  form.log_file.value = cfg.log_file || "";
  form.archive_prefix.value = cfg.archive_prefix || "";
  form.zip_prefix.value = cfg.zip_prefix || "";
}

async function refresh() {
  const [status, sources, archives, logs, cfg] = await Promise.all([
    api("/api/status"),
    api("/api/sources"),
    api("/api/archives"),
    api("/api/logs"),
    api("/api/config"),
  ]);
  const pill = $("status-pill");
  pill.textContent = status.busy ? "Running" : (status.enabled ? "Enabled" : "Disabled");
  pill.className = `pill ${status.busy ? "running" : (status.enabled ? "enabled" : "disabled")}`;
  $("config-path").textContent = status.config_path || "";
  $("btn-enable").disabled = !!status.enabled;
  $("btn-disable").disabled = !status.enabled;
  $("btn-backup").disabled = !!status.busy;
  renderKpis(status, archives.archives || []);
  renderSources(sources, status.busy);
  renderJob(status.jobs || []);
  renderHistogram(archives.histogram || []);
  renderArchives(archives.archives || []);
  fillDefaults(cfg);
  $("log-path").textContent = logs.path || "";
  $("agent-log").textContent = (logs.lines || []).join("\n") || logs.error || "";
  $("agent-log").scrollTop = $("agent-log").scrollHeight;
  window.__paths = cfg.paths || [];
}

async function post(path, body) {
  await api(path, { method: "POST", body: body ? JSON.stringify(body) : "{}" });
  await refresh();
}

$("btn-enable").onclick = () => post("/api/enable");
$("btn-disable").onclick = () => post("/api/disable");
$("btn-backup").onclick = () => post("/api/backup", {});

$("sources-body").onclick = async (ev) => {
  const btn = ev.target.closest("button[data-act]");
  if (!btn) return;
  const act = btn.dataset.act;
  const index = btn.dataset.index;
  try {
    if (act === "backup") {
      await post("/api/backup", { source: decodeURIComponent(btn.dataset.source) });
    } else if (act === "enable" || act === "disable") {
      await post(`/api/sources/${index}/${act}`);
    } else if (act === "delete") {
      if (!confirm("Remove this backup path from the configuration?")) return;
      await api(`/api/sources/${index}`, { method: "DELETE" });
      await refresh();
    } else if (act === "edit") {
      openSourceDialog(Number(index));
    }
  } catch (err) {
    alert(err.message);
  }
};

function openSourceDialog(index) {
  const form = $("source-form");
  const path = Number.isInteger(index) ? (window.__paths || [])[index] : null;
  $("source-dialog-title").textContent = path ? "Edit backup path" : "Add backup path";
  form.index.value = Number.isInteger(index) ? String(index) : "";
  form.source.value = path?.source || "";
  form.full_backup_interval.value = path?.full_backup_interval || "";
  form.incremental_interval.value = path?.incremental_interval || "";
  form.archive_target.value = path?.archive_target || "";
  $("source-dialog").showModal();
}

$("btn-add-source").onclick = () => openSourceDialog();
$("source-cancel").onclick = () => $("source-dialog").close();

$("source-form").onsubmit = async (ev) => {
  ev.preventDefault();
  const form = ev.target;
  const payload = {
    source: form.source.value.trim(),
    full_backup_interval: form.full_backup_interval.value.trim(),
    incremental_interval: form.incremental_interval.value.trim(),
    archive_target: form.archive_target.value.trim(),
  };
  Object.keys(payload).forEach((k) => { if (!payload[k]) delete payload[k]; });
  const index = form.index.value;
  try {
    if (index === "") {
      await api("/api/sources", { method: "POST", body: JSON.stringify(payload) });
    } else {
      await api(`/api/sources/${index}`, { method: "PUT", body: JSON.stringify(payload) });
    }
    $("source-dialog").close();
    await refresh();
  } catch (err) {
    alert(err.message);
  }
};

$("defaults-form").onsubmit = async (ev) => {
  ev.preventDefault();
  const form = ev.target;
  try {
    const cfg = await api("/api/config");
    cfg.archive_target = form.archive_target.value.trim();
    cfg.full_backup_interval = form.full_backup_interval.value.trim();
    cfg.incremental_interval = form.incremental_interval.value.trim();
    cfg.parallelism = Number(form.parallelism.value || 2);
    cfg.hpack_path = form.hpack_path.value.trim();
    cfg.log_file = form.log_file.value.trim();
    cfg.archive_prefix = form.archive_prefix.value.trim();
    cfg.zip_prefix = form.zip_prefix.value.trim();
    await api("/api/config", { method: "PUT", body: JSON.stringify(cfg) });
    await refresh();
  } catch (err) {
    alert(err.message);
  }
};

function listenEvents() {
  const es = new EventSource("/api/events");
  es.addEventListener("update", (ev) => {
    try {
      const data = JSON.parse(ev.data);
      renderJob(data.jobs || []);
      if (data.busy) $("btn-backup").disabled = true;
    } catch (_) { /* ignore */ }
  });
  es.onerror = () => {
    es.close();
    setTimeout(listenEvents, 3000);
  };
}

refresh().catch((err) => {
  $("status-pill").textContent = "Error";
  $("status-pill").className = "pill disabled";
  $("config-path").textContent = err.message;
});
listenEvents();
setInterval(() => refresh().catch(() => {}), 8000);
