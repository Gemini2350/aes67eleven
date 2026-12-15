"use strict";

const $ = id => document.getElementById(id);
let config = {};
let status = {};
/* sender browser state - declared before showPage() may call loadSenders() */
let sendersCache = [];
let lastCurSender = null;
const sndOpen = new Set();      //expanded device groups, kept across refreshes

/* ---------- navigation ---------- */
function showPage(name) {
    if (name === "ptp" || name === "matrix") name = name === "ptp" ? "settings" : "streams";
    if (!$("page-" + name)) return;
    const tabOf = {receiver: "streams", sender: "streams"}[name] || name;
    document.querySelectorAll(".tab").forEach(t => t.classList.toggle("active", t.dataset.page === tabOf));
    document.querySelectorAll(".page").forEach(p => p.classList.remove("active"));
    $("page-" + name).classList.add("active");
    history.replaceState(null, "", "#" + name);
    if (name === "settings" || name === "dashboard") loadNetwork();
    if (name === "receiver") { loadSenders(); loadSap(); }
    if (name === "player") loadPlayerFiles();
}
document.querySelectorAll(".tab").forEach(tab => { tab.onclick = () => showPage(tab.dataset.page); });
if (location.hash.length > 1) showPage(location.hash.slice(1));
window.addEventListener("hashchange", () => { if (location.hash.length > 1) showPage(location.hash.slice(1)); });

/* ---------- helpers ---------- */
const STATE_NAMES = ["Inactive", "Healthy", "Partially healthy", "Unhealthy"];
const STATE_CLASS = ["off", "ok", "warn", "bad"];
const LINK_NAMES = {1: "All up", 2: "Some down", 3: "All down"};

function pill(el, text, cls) {
    el.textContent = text;
    el.className = "pill " + cls;
}
function meterWidth(db) {
    return Math.max(0, Math.min(100, (db + 60) / 60 * 100)) + "%";
}
function fmtNs(ns) {
    if (ns === null || ns === undefined) return "–";
    const abs = Math.abs(ns);
    if (abs > 1e9) return (ns / 1e9).toFixed(3) + " s";
    if (abs > 1e6) return (ns / 1e6).toFixed(2) + " ms";
    if (abs > 1e3) return (ns / 1e3).toFixed(1) + " µs";
    return Math.round(ns) + " ns";
}

async function api(path, method, body) {
    const r = await fetch(path, {
        method: method || "GET",
        headers: body ? {"Content-Type": "application/json"} : {},
        body: body ? JSON.stringify(body) : undefined
    });
    return r.ok ? r.json().catch(() => ({})) : Promise.reject(await r.text());
}
const setConfig = updates => api("/api/config", "POST", updates).then(loadConfig);

/* ---------- websocket status feed ---------- */
function connectWs() {
    const ws = new WebSocket((location.protocol === "https:" ? "wss://" : "ws://") + location.host + "/ws");
    ws.onopen = () => $("conn-dot").classList.add("on");
    ws.onclose = () => { $("conn-dot").classList.remove("on"); setTimeout(connectWs, 2000); };
    ws.onmessage = e => {
        const msg = JSON.parse(e.data);
        if (msg.meters && !msg.version) { applyMeters(msg.meters); return; }   //20 Hz fast path
        status = msg;
        render();
    };
}

/* selected stream on the receiver/sender pages (dashboard follows selection) */
let selRx = 0, selTx = 0;
const selRxStatus = () => (status.receivers || [])[selRx] || status.receiver || {};
const selTxStatus = () => (status.senders || [])[selTx] || status.sender || {};
const txKey = k => "senders." + selTx + "." + k;
const txCfgOf = cfg => (((cfg || {}).senders) || [])[selTx] || (cfg || {}).sender || {};

function updateBank(el, vals) {
    if (!el) return;
    if (!el.dataset.built) {
        el.dataset.built = "1";
        el.innerHTML = Array.from({length: 64}, (_, i) =>
            `<div class="bar${i && i % 8 === 0 ? " g8" : ""}" title="Kanal ${i + 1}"><i></i></div>`).join("");
    }
    const bars = el.children;
    for (let i = 0; i < 64 && i < bars.length; i++) {
        const db = vals[i] ?? -120;
        bars[i].firstElementChild.style.height = meterWidth(db);
        bars[i].classList.toggle("hot", db > -3);
    }
}
function applyMeters(m) {
    updateBank($("bank-in"), m.in64 || []);
    updateBank($("bank-out"), m.out64 || []);
    //per-stream meters: one bar per stream channel, sliced out of the 64ch
    //device banks via the stream's channel map
    if (isSpeakerRx(selRx)) updateSpeakerBank($("rx-meters"), (m.rx_all || [])[selRx]);
    else updateStreamBank($("rx-meters"), selRxStatus(), m.in64 || []);
    updateStreamBank($("tx-meters"), selTxStatus(), m.out64 || []);
    updateTileMeters(m);
}

/* the speaker receiver plays on this machine's speakers, not on device channels */
const isSpeakerRx = index => !!((((status.config || {}).receivers) || [])[index] || {}).speaker;
function updateSpeakerBank(el, levels) {
    if (!el) return;
    if (el.dataset.fp !== "speaker") {
        el.dataset.fp = "speaker";
        el.innerHTML = ["L", "R"].map(side =>
            `<div class="bar" title="Speaker ${side === "L" ? "left" : "right"}"><i></i><b>${side}</b></div>`).join("");
    }
    [...el.children].forEach((bar, i) => {
        const db = (levels || [])[i] ?? -120;
        bar.firstElementChild.style.height = meterWidth(db);
        bar.classList.toggle("hot", db > -3);
    });
}

const playerChannelName = ch => `Player ${Math.floor((ch - 64) / 2) + 1} ${(ch - 64) % 2 ? "right" : "left"}`;

function updateStreamBank(el, stream, vals64) {
    if (!el) return;
    const map = stream.channel_map || [];
    const fp = JSON.stringify(map);
    if (el.dataset.fp !== fp) {
        el.dataset.fp = fp;
        //null = this stream channel is not routed, 64..71 = a file player
        //directly (both possible through IS-08)
        el.innerHTML = map.map(ch => ch == null
            ? `<div class="bar" title="Not routed"><i></i><b>–</b></div>`
            : ch >= 64
            ? `<div class="bar" title="${playerChannelName(ch)}"><i></i><b>P${Math.floor((ch - 64) / 2) + 1}${(ch - 64) % 2 ? "R" : "L"}</b></div>`
            : `<div class="bar" title="Device channel ${ch + 1}"><i></i><b>${ch + 1}</b></div>`).join("")
            || `<span class="sub">no channels</span>`;
    }
    const bars = el.children;
    for (let i = 0; i < map.length && i < bars.length; i++) {
        if (!bars[i].firstElementChild) continue;
        const db = vals64[map[i]] ?? -120;
        bars[i].firstElementChild.style.height = meterWidth(db);
        bars[i].classList.toggle("hot", db > -3);
    }
}

/* ---------- render ---------- */
let buildSeen = null;
function render() {
    /* the kiosk browser never reloads on its own - pick up new ui builds */
    if (status.build) {
        if (buildSeen && status.build !== buildSeen) { location.reload(); return; }
        buildSeen = status.build;
    }
    const ptp = status.ptp || {};
    const rx = selRxStatus();
    const tx = selTxStatus();
    const mon = status.monitors || {};
    renderSelectors();
    renderMatrixPage();
    renderPlayers();
    renderStreams();
    renderTags();
    renderSap();
    {
        //a service from before sap: no switches that would do nothing
        document.querySelectorAll(".sap-row").forEach(row => { row.style.display = status.sap ? "" : "none"; });
        const sap = status.sap || {};
        const n = sap.announcing || 0, d = sap.discovered || 0;
        $("set-sap-tx").textContent = !status.sap || !sap.announce ? "" : n ? `announcing ${n} stream${n === 1 ? "" : "s"}` : "no sender on air";
        $("set-sap-rx").textContent = !status.sap || !sap.listen ? ""
            : sap.port_busy ? "port 9875 is in use by another program"
            : `${d} stream${d === 1 ? "" : "s"} found`;
    }

    /* dashboard */
    pill($("d-ptp-state"), ptp.synced ? "Locked" : (ptp.masters && ptp.masters.length ? "Syncing…" : "No master"),
         ptp.synced ? "ok" : "warn");
    const gm = (ptp.masters || []).find(m => m.selected);
    $("d-ptp-gm").textContent = gm ? gm.grandmaster : "–";
    $("d-ptp-offset").textContent = ptp.synced ? fmtNs(ptp.correction_ns) : "–";

    const nmos = status.nmos || {};
    $("d-nmos-registry").textContent = nmos.registry || "no registry";
    $("d-nmos-status").textContent = "Node " + (nmos.node_id || "").slice(0, 8) + "…";
    //same traffic light as on the setup page: green only for a real registration
    if (nmos.server_up === false)          pill($("d-nmos-state"), "Port in use", "bad");
    else if (nmos.status === "registered") pill($("d-nmos-state"), "Registered", "ok");
    else if (nmos.status === "registration failed") pill($("d-nmos-state"), "Failed", "bad");
    else                                   pill($("d-nmos-state"), nmos.status || "searching…", "warn");
    if ($("set-nmos-pill")) {
        if (nmos.server_up === false) {
            pill($("set-nmos-pill"), "Port in use", "bad");
            $("set-nmos-status").textContent =
                `Node API cannot bind port ${(status.config?.nmos || {}).http_port || 8080} — ` +
                `another service is using it. Pick a different node API port.`;
        } else if (nmos.status === "registered") {
            pill($("set-nmos-pill"), "Registered", "ok");
            $("set-nmos-status").textContent = "registered with " + (nmos.registry || "");
        } else if ((nmos.status || "").includes("failed")) {
            pill($("set-nmos-pill"), "Failed", "bad");
            $("set-nmos-status").textContent =
                "registration failed — registry not reachable at " +
                ((status.config?.nmos || {}).registry_override || "(discovered address)");
        } else {
            pill($("set-nmos-pill"), nmos.status || "searching…", "warn");
            $("set-nmos-status").textContent = nmos.status === "no registry found"
                ? "no registry found via DNS-SD — enter one manually" +
                  (nmos.discovery_note ? " (" + nmos.discovery_note + ")" : "")
                : (nmos.status || "starting…");
        }
        /* IS-09: what the network's System API gives, and what it replaces */
        const sys = nmos.system || {};
        const words = {"in use": "in use", "none announced": "none announced", "not reachable": "not reachable",
                       "searching": "searching…", "off": "off"};
        $("set-system-state").textContent = words[sys.status] || "";
        let text = "";
        if (sys.status === "in use") {
            const parts = [];
            if (sys.heartbeat_interval != null) parts.push(`heartbeat every ${sys.heartbeat_interval} s`);
            if (sys.ptp_domain != null) parts.push(`PTP domain ${sys.ptp_domain}`);
            if (sys.announce_receipt_timeout != null) parts.push(`announce receipt timeout ${sys.announce_receipt_timeout}`);
            text = `System API ${sys.url}: ` + (parts.join(" · ") || "no values for this node");
            if (sys.syslog || sys.syslogv2) text += " · its syslog server is not used";
        } else if (sys.status === "none announced") {
            text = "no System API announced — this node's own settings apply" + (sys.note ? " (" + sys.note + ")" : "");
        } else if (sys.status === "not reachable") {
            text = "System API not reachable — this node's own settings apply" + (sys.note ? " (" + sys.note + ")" : "");
        }
        $("set-system-status").textContent = text;
    }
    renderDashStreams(mon);

    /* receiver page */
    const rmon = (mon.receivers || [])[selRx] || mon.receiver || {};
    pill($("rx-overall"), STATE_NAMES[rmon.overall || 0], STATE_CLASS[rmon.overall || 0]);
    const rxLegs = (rx.legs || []).map((leg, i) =>
        `${i ? "SEC" : "PRI"} ${leg.multicast} (${leg.received} rx · ${leg.lost} lost)`).join(" · ");
    $("rx-mini").textContent = rx.running
        ? `${rx.receiving ? "receiving" : "no signal"} · ${rx.session_name || ""} · ` +
          `${rx.played || 0} pkts · ${rx.concealed || 0} concealed` + (rxLegs ? " · " + rxLegs : "") +
          (rmon.overall_message ? " · " + rmon.overall_message : "")
        : "not connected";

    /* keep the gain slider in sync with changes made from other browsers,
       unless the user is moving it right now */
    if (rx.gain_db !== undefined && Date.now() - gainTouchedAt > 1500
        && parseFloat($("rx-gain").value) !== rx.gain_db) {
        $("rx-gain").value = rx.gain_db;
        $("rx-gain-val").textContent = rx.gain_db + " dB";
    }

    drawBufferChart(rx.buffer_history || [], rx.critical_ms || 2, rx.running && rx.receiving);
    renderPatchRows();

    /* local monitor: bound to ONE receiver (monitor.stream) */
    const lmon = status.monitor || {};
    const monCfg = (status.config || {}).monitor || {};
    monitorMine = !!monCfg.enabled && (monCfg.stream || 0) === selRx;
    const monElsewhere = !!monCfg.enabled && !monitorMine;
    $("rx-monitor").textContent = "Monitor: " + (monitorMine ? (lmon.running ? "on" : "starting…")
                                  : (monElsewhere ? `RX ${(monCfg.stream || 0) + 1}` : "off"));
    $("rx-monitor").classList.toggle("primary", monitorMine && !!lmon.running);
    $("rx-monitor").title = `Listen to RX ${selRx + 1} locally · device: ` + (lmon.device || monCfg.device || "default");
    //the speaker receiver is not on the device channels the monitor taps - and plays locally anyway
    $("rx-monitor").style.display = isSpeakerRx(selRx) ? "none" : "";

    /* the connected badge in the sender list follows is-05/registry state
       live, e.g. when an external controller patches this receiver */
    const curSender = (status.nmos || {}).connected_sender_id;
    if (curSender !== lastCurSender) {
        lastCurSender = curSender;
        if (sendersCache.length) renderSenders();
    }


    /* sender page */
    pill($("tx-state"), tx.running ? (tx.waiting_for_ptp ? "Waiting for PTP" : "Sending") : "Off",
         tx.running ? (tx.waiting_for_ptp ? "warn" : "ok") : "off");
    const txLegs = (tx.legs || []).map((leg, i) =>
        `${i ? "SEC" : "PRI"} ${leg.multicast}:${leg.port}` + (leg.enabled === false ? " (RTP off)" : "")).join(" · ");
    $("tx-mini").textContent = tx.running
        ? `${tx.packets_sent || 0} pkts · avg ${(tx.late_avg_us || 0).toFixed(0)} µs` + (txLegs ? " · " + txLegs : "")
        : "stopped";

    /* transport fields follow config changes made via nmos/is-05,
       unless the user is editing them right now */
    const cfg = status.config;
    if (cfg && Date.now() - cfgTouchedAt > 1500) {
        config = cfg;
        const sync = (el, v) => { v = v ?? ""; if (document.activeElement !== el && el.value != v) el.value = v; };
        const txc = txCfgOf(cfg);
        sync($("tx-mc1"), txc.multicast_primary);
        sync($("tx-mc2"), txc.multicast_secondary);
        sync($("tx-port"), txc.port);
        if (document.activeElement !== $("tx-leg1")) $("tx-leg1").checked = txc.leg1_enabled !== false;
        if (document.activeElement !== $("tx-leg2")) $("tx-leg2").checked = txc.leg2_enabled !== false;
    }

    /* ptp page */
    pill($("ptp-state"), ptp.synced ? "Locked" : "Not synced", ptp.synced ? "ok" : "warn");
    ptpClock = ptp.synced && ptp.time_ms ? {ms: ptp.time_ms, at: performance.now(), utc: ptp.utc_offset ?? 37} : null;
    $("ptp-identity").textContent = ptp.identity || "–";
    /* the System API's domain wins: the node's own fields wait until it is gone */
    const systemDomain = ptp.domain_source === "system";
    for (const id of ["ptp-domain", "ptp-domain-auto"]) {
        $(id).disabled = systemDomain;
        $(id).parentElement.title = systemDomain ? "Set by the network's System API (IS-09)" : "";
    }
    $("ptp-active-domain").textContent = (ptp.domain ?? "–") +
        (systemDomain ? " (System API)" : ptp.domain_auto ? " (auto)" : "") +
        ((ptp.domains_seen || []).length > 1 ? " · seen: " + ptp.domains_seen.join(", ") : "");
    $("ptp-offset").textContent = ptp.synced ? fmtNs(ptp.correction_ns) : "–";
    $("ptp-delay").textContent = fmtNs(ptp.mean_path_delay_ns);
    /* meta bmca: do amber and blue agree on the grandmaster? */
    const meta = ptp.meta;
    $("ptp-meta").style.display = meta ? "" : "none";
    if (meta) {
        const ok = meta.match === true;
        $("ptp-meta").innerHTML = `Meta BMCA: <span class="pill amber">A</span> ${esc(meta.amber_gm) || "–"}
            · <span class="pill blue">B</span> ${esc(meta.blue_gm) || "–"}
            <span class="pill ${meta.match === null ? "warn" : ok ? "ok" : "bad"}">${
                meta.match === null ? esc(meta.detail) : ok ? (meta.detail ? "same GM · " + esc(meta.detail) : "match") : "GM MISMATCH"}</span>`;
    }

    const tbody = $("ptp-masters").querySelector("tbody");
    tbody.innerHTML = (ptp.masters || []).map(m =>
        `<tr class="${m.selected ? "selected" : ""}">
         <td>${m.selected ? '<span class="crown">★ Master</span>' : ""}</td>
         <td>${m.port_identity}<br><span class="sub">${m.address}</span></td>
         <td>${m.grandmaster}</td>
         <td>${m.priority1}</td><td>${m.clock_class}</td><td>${m.priority2}</td><td>${m.steps_removed}</td>
         <td>${m.nets ? (m.nets.amber ? '<span class="pill amber">A</span>' : "") +
                (m.nets.blue ? ' <span class="pill blue">B</span>' : "") +
                (m.net_match === false ? ' <span class="pill bad">≠</span>' : "") : ""}</td>
         <td class="sub">${m.bmca}</td></tr>`).join("")
        || `<tr><td colspan="9" class="sub">no announce messages on domain ${ptp.domain}</td></tr>`;
    drawChart(ptp.offset_history || []);
}

/* ---------- receiver buffer chart ---------- */
function drawBufferChart(history, criticalMs, live) {
    const canvas = $("rx-buffer-chart");
    if (!canvas) return;
    const ctx = canvas.getContext("2d");
    const w = canvas.width = canvas.clientWidth;
    const h = canvas.height;
    ctx.clearRect(0, 0, w, h);
    ctx.font = "11px sans-serif";
    if (history.length < 2) {
        ctx.fillStyle = "#8b93a7";
        ctx.fillText(live ? "collecting…" : "no active reception", 6, 14);
        return;
    }

    /* quantized scale so the chart does not rescale on every sample */
    const need = Math.max(criticalMs * 2, 10, ...history.map(s => s[1])) * 1.15;
    const STEPS = [10, 20, 30, 50, 75, 100, 150, 200, 300, 500];
    const top = STEPS.find(v => v >= need) || Math.ceil(need / 500) * 500;
    const y = ms => h - 4 - (ms / top) * (h - 20);
    const x = i => i / (history.length - 1) * w;

    /* min/max band: network jitter shows as band width and dips */
    ctx.beginPath();
    history.forEach((s, i) => { i ? ctx.lineTo(x(i), y(s[1])) : ctx.moveTo(x(i), y(s[1])); });
    for (let i = history.length - 1; i >= 0; i--) ctx.lineTo(x(i), y(history[i][0]));
    ctx.closePath();
    ctx.fillStyle = "rgba(47,111,237,.16)";
    ctx.fill();

    /* last-value line */
    ctx.strokeStyle = "#2f6fed";
    ctx.lineWidth = 1.5;
    ctx.beginPath();
    history.forEach((s, i) => { i ? ctx.lineTo(x(i), y(s[2])) : ctx.moveTo(x(i), y(s[2])); });
    ctx.stroke();

    /* critical line: below this the playout starts concealing */
    ctx.fillStyle = "rgba(231,76,60,.12)";
    ctx.fillRect(0, y(criticalMs), w, h - 4 - y(criticalMs));
    ctx.strokeStyle = "#e74c3c";
    ctx.setLineDash([5, 4]);
    ctx.beginPath(); ctx.moveTo(0, y(criticalMs)); ctx.lineTo(w, y(criticalMs)); ctx.stroke();
    ctx.setLineDash([]);

    const last = history[history.length - 1];
    ctx.fillStyle = "#e74c3c";
    ctx.fillText("critical < " + criticalMs.toFixed(0) + " ms", 6, y(criticalMs) - 5);
    ctx.fillStyle = "#8b93a7";
    ctx.fillText("now " + last[2].toFixed(1) + " ms · min " + last[0].toFixed(1) + " · max " + last[1].toFixed(1)
        + " · 30 s window · scale 0–" + top + " ms", 6, 14);
}

/* ---------- monitor matrix ---------- */
/* ---------- ptp clock ---------- */
let ptpClock = null;    //snapshot of the last status push, extrapolated locally
setInterval(() => {
    const el = $("ptp-time");
    if (!ptpClock) { el.textContent = "PTP time: – (not synced)"; return; }
    const p = n => String(n).padStart(2, "0");
    const tai = new Date(ptpClock.ms + (performance.now() - ptpClock.at));
    const utc = new Date(tai.getTime() - ptpClock.utc * 1000);
    el.textContent = `${tai.getUTCFullYear()}-${p(tai.getUTCMonth() + 1)}-${p(tai.getUTCDate())} `
        + `${p(tai.getUTCHours())}:${p(tai.getUTCMinutes())}:${p(tai.getUTCSeconds())} TAI`
        + ` · ${p(utc.getUTCHours())}:${p(utc.getUTCMinutes())}:${p(utc.getUTCSeconds())} UTC (TAI−${ptpClock.utc}s)`;
}, 250);

/* ---------- offset chart ---------- */
function drawChart(history) {
    const canvas = $("ptp-chart");
    const ctx = canvas.getContext("2d");
    const w = canvas.width = canvas.clientWidth;
    const h = canvas.height;
    ctx.clearRect(0, 0, w, h);
    if (history.length < 2) return;

    const values = history.map(p => p[1]);
    const max = Math.max(1000, ...values.map(Math.abs));
    const Y = v => h / 2 - (v / max) * (h / 2 - 6);
    ctx.strokeStyle = "#e3e6eb";
    ctx.beginPath(); ctx.moveTo(0, h / 2); ctx.lineTo(w, h / 2); ctx.stroke();

    /* raw measurements: dim scatter - this is timestamp noise, not the clock */
    ctx.fillStyle = "rgba(139,147,167,0.45)";
    values.forEach((v, i) => {
        ctx.fillRect(i / (values.length - 1) * w - 1, Y(v) - 1, 2, 2);
    });

    /* what the servo actually follows: smoothed line */
    let ema = values[0];
    ctx.strokeStyle = "#2f6fed";
    ctx.lineWidth = 1.5;
    ctx.beginPath();
    values.forEach((v, i) => {
        ema += (v - ema) * 0.05;
        const x = i / (values.length - 1) * w;
        i ? ctx.lineTo(x, Y(ema)) : ctx.moveTo(x, Y(ema));
    });
    ctx.stroke();

    const mean = values.reduce((a, b) => a + b, 0) / values.length;
    const std = Math.sqrt(values.reduce((a, b) => a + (b - mean) * (b - mean), 0) / values.length);
    ctx.fillStyle = "#8b93a7";
    ctx.font = "11px sans-serif";
    ctx.fillText(`±${fmtNs(max)} · raw σ ${fmtNs(std)} `, 6, 14);
}

/* ---------- nmos sender browser ---------- */
const esc = s => String(s ?? "").replace(/[&<>"]/g, c => ({"&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;"}[c]));

async function loadSenders() {
    /* refresh silently once a list is shown - collapsing to "loading…"
       makes the whole page jump */
    if (!sendersCache.length) $("rx-senders").textContent = "loading…";
    let r;
    try { r = await api("/api/action/nmos-senders", "POST", {}); }
    catch (e) { if (!sendersCache.length) $("rx-senders").textContent = "query failed"; return; }
    if (r.error) { if (!sendersCache.length) $("rx-senders").textContent = r.error; return; }
    sendersCache = r.senders || [];

    /* the group with the active connection starts expanded */
    const cur = (status.nmos || {}).connected_sender_id;
    const conn = sendersCache.find(s => s.id === cur);
    if (conn) sndOpen.add(conn.device || "(no device)");
    renderSenders();
}

/* "8 ch · L24 · 48 kHz" from whatever the registry knows about the sender's flow/source */
function senderFormat(s) {
    const parts = [];
    if (s.channels) parts.push(`${s.channels} ch`);
    const bits = s.bit_depth || (/L(\d+)/.exec(s.media_type || "") || [])[1];
    if (bits) parts.push(`L${bits}`);
    else if (s.media_type) parts.push(s.media_type.replace("audio/", ""));
    if (s.sample_rate) parts.push(`${+(s.sample_rate / 1000).toFixed(1)} kHz`);
    return parts.join(" · ");
}

function renderSenders() {
    if (!sendersCache.length) { $("rx-senders").textContent = "no audio senders in the registry"; return; }
    const filter = ($("rx-filter").value || "").trim().toLowerCase();
    const cur = (status.nmos || {}).connected_sender_id;

    const groups = new Map();
    sendersCache.forEach((s, i) => {
        if (filter && !(s.label + " " + s.device).toLowerCase().includes(filter)) return;
        const dev = s.device || "(no device)";
        if (!groups.has(dev)) groups.set(dev, []);
        groups.get(dev).push(i);
    });
    if (!groups.size) { $("rx-senders").textContent = "no sender matches the filter"; return; }

    $("rx-senders").innerHTML = [...groups.entries()].sort((a, b) => a[0].localeCompare(b[0])).map(([dev, items]) => {
        const connected = items.some(i => sendersCache[i].id === cur);
        const open = !!filter || sndOpen.has(dev);      //an active filter opens everything
        return `<div class="sndgrp">
            <div class="sndhead" data-dev="${esc(dev)}"><span class="arrow">${open ? "▾" : "▸"}</span>
                ${esc(dev)} <span class="sub">${items.length} sender${connected ? ' · <span class="pill ok">connected</span>' : ""}</span>
            </div>` +
            (open ? `<table class="kv">` + items.map(i => {
                const s = sendersCache[i];
                return `<tr${s.active === false ? ' class="snd-inactive"' : ""}>
                <td>${esc(s.label) || "(unnamed)"}${s.is_self ? ' <span class="pill off">this device</span>' : ""}
                    ${s.active === false ? ' <span class="pill off">inactive</span>' : ""}
                    ${senderFormat(s) ? `<span class="fmt-chip">${esc(senderFormat(s))}</span>` : ""}</td>
                <td style="text-align:right">${s.id === cur
                    ? '<span class="pill ok">connected</span> <button class="btn" data-off="' + i + '">Disconnect</button>'
                    : '<button class="btn" data-on="' + i + '"' + (s.manifest_href ? "" : " disabled") + '>Connect</button>'}
                </td></tr>`;
            }).join("") + `</table>` : "") + `</div>`;
    }).join("");

    document.querySelectorAll("#rx-senders .sndhead").forEach(el => {
        el.onclick = () => {
            const dev = el.dataset.dev;
            sndOpen.has(dev) ? sndOpen.delete(dev) : sndOpen.add(dev);
            renderSenders();
        };
    });
    document.querySelectorAll("#rx-senders [data-on]").forEach(btn => {
        btn.onclick = async () => {
            const s = sendersCache[+btn.dataset.on];
            btn.textContent = "Connecting…";
            const result = await api("/api/action/nmos-connect", "POST",
                {sender_id: s.id, manifest_href: s.manifest_href, stream: selRx}).catch(() => ({error: "request failed"}));
            if (result.error) alert(result.error);
            setTimeout(loadSenders, 800);
        };
    });
    document.querySelectorAll("#rx-senders [data-off]").forEach(btn => {
        btn.onclick = async () => {
            await api("/api/action/receiver-disconnect", "POST", {stream: selRx}).catch(() => {});
            setTimeout(loadSenders, 800);
        };
    });
}
$("rx-browse").onclick = loadSenders;
$("rx-filter").oninput = renderSenders;
/* keep the registry view current while the page is open */
setInterval(() => {
    if ($("page-receiver").classList.contains("active")) loadSenders();
}, 30000);

/* ---------- sap streams (discovery without nmos) ---------- */
let sapCache = [];
async function loadSap() {
    let r;
    try { r = await api("/api/action/sap-sessions", "POST", {}); }
    catch (e) { return; }       //an older service does not know sap - the card stays hidden
    sapCache = (r.sessions || []).sort((a, b) =>
        (a.name || "").localeCompare(b.name || "") || a.origin.localeCompare(b.origin));
    renderSap();
}

/* the receiver is on a sap stream when it listens to the same group and port */
function sapConnected(s) {
    const rx = selRxStatus();
    if (!rx.running) return false;
    const mine = (rx.legs || []).map(l => `${l.multicast}:${l.port}`);
    return (s.legs || []).some(l => mine.includes(`${l.multicast}:${l.port}`));
}

function renderSap() {
    const sap = status.sap;
    $("rx-sap-card").style.display = sap ? "" : "none";
    if (!sap) return;
    const host = $("rx-sap");
    if (!sap.listen) { host.textContent = "SAP discovery is off (Setup)"; host.dataset.fp = ""; return; }
    if (sap.port_busy) {
        host.textContent = "port 9875 is in use by another program - no SAP discovery";
        host.dataset.fp = "";
        return;
    }
    const filter = ($("rx-sap-filter").value || "").trim().toLowerCase();
    const list = sapCache.filter(s => !filter ||
        `${s.name} ${s.origin} ${(s.legs || []).map(l => l.multicast).join(" ")}`.toLowerCase().includes(filter));
    if (!list.length) {
        host.textContent = sapCache.length ? "no stream matches the filter" : "no streams announced";
        host.dataset.fp = "";
        return;
    }
    const clockId = id => (id || "").toLowerCase().replace(/[:-]/g, "");
    const gm = clockId((((status.ptp || {}).masters || []).find(m => m.selected) || {}).grandmaster);
    const rows = list.map(s => {
        const fmt = `${s.channels} ch · L${s.bits} · ${+(s.sample_rate / 1000).toFixed(1)} kHz · ${s.ptime_ms} ms`;
        const addr = (s.legs || []).map(l => `${l.multicast}:${l.port}`).join(" · ");
        //a stream on another grandmaster plays, but with clicks or drift
        const otherClock = gm && s.grandmaster && clockId(s.grandmaster) !== gm;
        return {s, connected: sapConnected(s), html: `<td>${esc(s.name) || "(unnamed)"}
                <span class="fmt-chip">${esc(fmt)}</span>
                ${otherClock ? '<span class="pill warn" title="Announced with another PTP grandmaster than the one this device follows">other clock</span>' : ""}
                <div class="sub">${esc(addr)} · from ${esc(s.origin)}</div></td>`};
    });
    const fp = JSON.stringify(rows.map(r => [r.s.id, r.connected, r.html]));
    if (host.dataset.fp === fp) return;
    host.dataset.fp = fp;
    host.innerHTML = `<table class="kv">` + rows.map((r, i) => `<tr>${r.html}
        <td style="text-align:right">${r.connected
            ? '<span class="pill ok">connected</span> <button class="btn" data-sap-off>Disconnect</button>'
            : `<button class="btn" data-sap-on="${i}">Connect</button>`}</td></tr>`).join("") + `</table>`;
    host.querySelectorAll("[data-sap-on]").forEach(btn => {
        btn.onclick = async () => {
            btn.textContent = "Connecting…";
            await api("/api/action/receiver-connect", "POST",
                      {sdp: rows[+btn.dataset.sapOn].s.sdp, stream: selRx}).catch(() => {});
        };
    });
    host.querySelectorAll("[data-sap-off]").forEach(btn => {
        btn.onclick = () => api("/api/action/receiver-disconnect", "POST", {stream: selRx}).catch(() => {});
    });
}
$("rx-sap-filter").oninput = renderSap;
setInterval(() => {
    if ($("page-receiver").classList.contains("active")) loadSap();
}, 5000);

/* ---------- receiver controls ---------- */
$("rx-connect").onclick = () => {
    const sdp = $("rx-sdp").value.trim();
    if (sdp) api("/api/action/receiver-connect", "POST", {sdp, stream: selRx});
};
$("rx-disconnect").onclick = () => api("/api/action/receiver-disconnect", "POST", {stream: selRx});
let gainTouchedAt = 0;
let gainSendTimer = null;
$("rx-gain").oninput = () => {
    gainTouchedAt = Date.now();
    $("rx-gain-val").textContent = $("rx-gain").value + " dB";
    /* apply while dragging, throttled - the final value goes out in onchange */
    if (!gainSendTimer) {
        gainSendTimer = setTimeout(() => {
            gainSendTimer = null;
            api("/api/config", "POST", {"receiver.gain_db": parseFloat($("rx-gain").value)}).catch(() => {});
        }, 120);
    }
};
$("rx-gain").onchange = () => setConfig({"receiver.gain_db": parseFloat($("rx-gain").value)});

let monitorMine = false;
$("rx-monitor").onclick = () => setConfig(monitorMine
    ? {"monitor.enabled": false}
    : {"monitor.enabled": true, "monitor.stream": selRx});

/* dashboard: one chip per stream - green when healthy, shows what flows */
function renderDashStreams(mon) {
    const el = $("d-streams");
    if (!el) return;
    const cfgSenders = ((status.config || {}).senders) || [];
    const Chip = (s, type) => {
        const m = ((type === "rx" ? mon.receivers : mon.senders) || [])[s.index] || {};
        let cls = "off", what = "off";
        if (s.running) {
            const health = m.overall === 3 ? "bad" : (m.overall === 2 ? "warn" : "ok");
            if (type === "rx") {
                cls = s.receiving ? health : "bad";
                what = s.receiving ? (s.session_name || "connected") : "no signal";
            } else {
                cls = s.waiting_for_ptp ? "warn" : health;
                const label = (cfgSenders[s.index] || {}).label;
                const mc = (s.legs || [])[0] ? s.legs[0].multicast : "";
                what = (label ? label + " · " : "") + "→ " + mc;
            }
        }
        return `<span class="chip ${cls}" data-go="${type}:${s.index}"><span class="led"></span>` +
               `${type === "rx" ? "RX" : "TX"} ${s.index + 1} <span class="what">${what}</span></span>`;
    };
    el.innerHTML = `<div class="chips">${(status.receivers || []).map(r => Chip(r, "rx")).join("")}</div>` +
                   `<div class="chips">${(status.senders || []).map(t => Chip(t, "tx")).join("")}</div>`;
    el.querySelectorAll(".chip").forEach(chip => chip.onclick = () => {
        const [type, index] = chip.dataset.go.split(":");
        if (type === "rx") { selRx = +index; showPage("receiver"); } else { selTx = +index; showPage("sender"); }
        loadConfig();
        render();
    });
}

/* ---------- stream selectors (receiver/sender pages) ---------- */
function renderSelectors() {
    const Build = (el, list, sel, prefix, type) => {
        if (!el) return;
        const fp = JSON.stringify(list.map(s => [s.index, s.running, s.receiving]));
        if (el.dataset.fp === fp && el.dataset.sel == sel) return;
        el.dataset.fp = fp;
        el.dataset.sel = sel;
        el.innerHTML = list.map(s =>
            `<button class="btn ${s.index === sel ? "primary" : ""}" data-sel="${s.index}">
             ${prefix} ${s.index + 1}${s.running ? " ●" : ""}</button>`).join("")
            + `<button class="btn" data-addstream title="Add a ${prefix} stream">+</button>`
            + (list.length ? `<button class="btn" data-delstream title="Remove ${prefix} ${sel + 1}">✕</button>` : "");
        el.querySelectorAll("[data-sel]").forEach(btn => btn.onclick = () => {
            if (prefix === "RX") { selRx = +btn.dataset.sel; } else { selTx = +btn.dataset.sel; }
            loadConfig();
            render();
        });
        //inline add form - prompt()/confirm() dialogs are blocked in some
        //browsers/webviews and then the buttons appear dead
        el.querySelector("[data-addstream]").onclick = () => {
            const old = el.querySelector(".addform");
            if (old) { old.remove(); return; }
            const form = document.createElement("span");
            form.className = "addform";
            form.innerHTML = `
                <label class="inline">Channels <select data-ch>${[1,2,3,4,5,6,7,8].map(n =>
                    `<option ${n === 2 ? "selected" : ""}>${n}</option>`).join("")}</select></label>
                <label class="inline">from device ch <input data-start size="3" value="1"></label>
                <button class="btn primary" data-ok>Add</button>`;
            el.appendChild(form);
            form.querySelector("[data-ok]").onclick = async () => {
                const channels = parseInt(form.querySelector("[data-ch]").value, 10);
                const start = parseInt(form.querySelector("[data-start]").value, 10);
                if (!start || start < 1 || start > 64) {
                    form.querySelector("[data-start]").style.borderColor = "#e74c3c";
                    return;
                }
                const r = await api("/api/action/stream-add", "POST",
                    {type, channels, channel_offset: start - 1}).catch(alert);
                form.remove();
                if (r && r.ok !== undefined) {
                    if (prefix === "RX") { selRx = r.index; } else { selTx = r.index; }
                }
            };
        };
        const del = el.querySelector("[data-delstream]");
        if (del) del.onclick = async () => {
            if (del.dataset.armed !== "1") {
                del.dataset.armed = "1";
                del.textContent = `Remove ${prefix} ${sel + 1}?`;
                del.classList.add("danger");
                setTimeout(() => {
                    del.dataset.armed = "0";
                    del.textContent = "✕";
                    del.classList.remove("danger");
                }, 4000);
                return;
            }
            await api("/api/action/stream-remove", "POST", {type, index: sel}).catch(alert);
            if (prefix === "RX") { selRx = 0; } else { selTx = 0; }
        };
    };
    Build($("rx-select"), status.receivers || [], selRx, "RX", "receiver");
    Build($("tx-select"), status.senders || [], selTx, "TX", "sender");
}

/* single-stream patch row on the receiver/sender pages */
function renderPatchRows() {
    const BuildRow = (el, stream, type) => {
        if (!el) return;
        if (!stream) { el.innerHTML = "<span class='sub'>no stream selected</span>"; delete el.dataset.fp; return; }
        const fp = JSON.stringify([stream.index, stream.channel_map, stream.running]);
        if (el.dataset.fp === fp) return;
        el.dataset.fp = fp;
        const map = stream.channel_map || [];
        let html = "<table><tr><th></th>";
        for (let ch = 0; ch < 64; ch++) {
            html += `<th>${ch % 8 === 0 ? ch + 1 : (ch % 4 === 0 ? "·" : "")}</th>`;
        }
        html += `</tr><tr><td class="name"><span class="pill ${stream.running ? "ok" : "off"}">` +
                `${type === "sender" ? "TX" : "RX"} ${stream.index + 1}</span></td>`;
        for (let ch = 0; ch < 64; ch++) {
            const pos = map.indexOf(ch);
            html += `<td class="mx-cell ${pos >= 0 ? "set" : ""} ${pos >= 0 && stream.running ? "live" : ""}"` +
                    ` data-ch="${ch}" title="device channel ${ch + 1}">${pos >= 0 ? pos + 1 : ""}</td>`;
        }
        html += "</tr></table>";
        el.innerHTML = html;
        el.querySelectorAll(".mx-cell").forEach(cell => cell.onclick = async () => {
            const ch = +cell.dataset.ch;
            let m = (stream.channel_map || []).slice();
            const pos = m.indexOf(ch);
            if (pos >= 0) { m.splice(pos, 1); }
            else if (m.length >= 8) { alert("Max 8 channels per stream (AES67)"); return; }
            else { m.push(ch); }
            if (!m.length) { alert("At least 1 channel required"); return; }
            await api("/api/action/stream-map", "POST",
                      {type, index: stream.index, channel_map: m}).catch(alert);
        });
    };
    BuildRow($("rx-patch"), (status.receivers || [])[selRx], "receiver");
    BuildRow($("tx-patch"), (status.senders || [])[selTx], "sender");
}

/* ---------- graphical 64ch matrix ---------- */
function renderMatrixPage() {
    const BuildGrid = (el, list, type) => {
        if (!el) return;
        const fp = JSON.stringify(list.map(s => [s.index, s.channel_map, s.running]));
        if (el.dataset.fp === fp) {
            //update live state only
            list.forEach(s => (s.channel_map || []).forEach(ch => {
                const cell = el.querySelector(`[data-cell="${s.index}:${ch}"]`);
                if (cell) cell.classList.toggle("live", !!s.running);
            }));
            return;
        }
        el.dataset.fp = fp;
        let html = "<table><tr><th></th>";
        for (let ch = 0; ch < 64; ch++) {
            html += `<th>${ch % 8 === 0 ? ch + 1 : (ch % 4 === 0 ? "·" : "")}</th>`;
        }
        html += "</tr>";
        for (const s of list) {
            const map = s.channel_map || [];
            const name = s.session_name || s.source || "";
            html += `<tr><td class="name"><span class="pill ${s.running ? "ok" : "off"}">` +
                    `${type === "sender" ? "TX" : "RX"} ${s.index + 1}</span>${name}</td>`;
            for (let ch = 0; ch < 64; ch++) {
                const pos = map.indexOf(ch);
                html += `<td class="mx-cell ${pos >= 0 ? "set" : ""} ${pos >= 0 && s.running ? "live" : ""}"` +
                        ` data-cell="${s.index}:${ch}" data-stream="${s.index}" data-ch="${ch}"` +
                        ` title="${type} ${s.index + 1} · device channel ${ch + 1}">` +
                        `${pos >= 0 ? pos + 1 : ""}</td>`;
            }
            html += "</tr>";
        }
        html += "</table>";
        el.innerHTML = html;
        el.querySelectorAll(".mx-cell").forEach(cell => cell.onclick = async () => {
            const idx = +cell.dataset.stream;
            const ch = +cell.dataset.ch;
            const stream = list.find(x => x.index === idx);
            if (!stream) return;
            let map = (stream.channel_map || []).slice();
            const pos = map.indexOf(ch);
            if (pos >= 0) { map.splice(pos, 1); }
            else if (map.length >= 8) { alert("Max 8 channels per stream (AES67)"); return; }
            else { map.push(ch); }
            if (!map.length) { alert("Mindestens 1 Kanal - zum Löschen des Streams ✕ auf dem Dashboard"); return; }
            await api("/api/action/stream-map", "POST", {type, index: idx, channel_map: map}).catch(alert);
        });
    };
    BuildGrid($("mx-tx"), status.senders || [], "sender");
    BuildGrid($("mx-rx"), status.receivers || [], "receiver");
}

/* ---------- sender controls (source is always the AES67 device) ---------- */
$("tx-start").onclick = () => setConfig({
    [txKey("enabled")]: true,
    [txKey("label")]: $("tx-label").value.trim(),
    [txKey("source")]: "device",
    [txKey("multicast_primary")]: $("tx-mc1").value,
    [txKey("multicast_secondary")]: $("tx-mc2").value,
    [txKey("port")]: parseInt($("tx-port").value, 10)
});
$("tx-stop").onclick = () => setConfig({[txKey("enabled")]: false});
$("tx-apply").onclick = async () => {
    cfgTouchedAt = Date.now();
    await setConfig({
        [txKey("multicast_primary")]: $("tx-mc1").value.trim(),
        [txKey("multicast_secondary")]: $("tx-mc2").value.trim(),
        [txKey("port")]: parseInt($("tx-port").value, 10) || 5004
    });
    $("tx-apply-info").textContent = "applied";
    setTimeout(() => { $("tx-apply-info").textContent = ""; }, 2500);
};
let cfgTouchedAt = 0;
["tx-mc1", "tx-mc2", "tx-port"].forEach(id => { $(id).oninput = () => { cfgTouchedAt = Date.now(); }; });
$("tx-leg1").onchange = () => { cfgTouchedAt = Date.now(); setConfig({[txKey("leg1_enabled")]: $("tx-leg1").checked}); };
$("tx-leg2").onchange = () => { cfgTouchedAt = Date.now(); setConfig({[txKey("leg2_enabled")]: $("tx-leg2").checked}); };
$("tx-show-sdp").onclick = async () => {
    const result = await api("/api/action/sender-sdp", "POST", {stream: selTx});
    $("tx-sdp").textContent = result.sdp || result.error || "sender is not running";
    $("tx-sdp").style.display = "";
    $("tx-copy-sdp").style.display = result.sdp ? "" : "none";
};
$("tx-copy-sdp").onclick = () => navigator.clipboard.writeText($("tx-sdp").textContent);

/* ---------- interface setup ---------- */
async function loadNetwork() {
    //shown twice: overview (status at a glance) and setup (next to the selectors)
    const hosts = [$("net-ifs"), $("d-net-ifs")].filter(Boolean);
    let ifs;
    try { ifs = (await api("/api/action/network-status", "POST", {})).interfaces || []; }
    catch (e) { hosts.forEach(el => { el.textContent = "network state unavailable"; }); return; }

    //status only - interface addressing is managed in macos system settings
    const html = ifs.map(f => `
        <div class="netif">
            <div class="row">
                <span class="pill ${f.role}">${f.role.toUpperCase()}</span>
                <span class="ifname">${f.interface}</span>
                <span class="pill ${f.link ? "ok" : "bad"}">${f.link ? "Link" : "No link"}</span>
                <span class="cur">${f.address || "no address"}</span>
            </div>
        </div>`).join("") || `<div class="sub">no interfaces configured</div>`;
    hosts.forEach(el => { if (el.dataset.html !== html) { el.dataset.html = html; el.innerHTML = html; } });
}
//link state changes without a page switch (cable pulled, dhcp) - keep the overview current
setInterval(() => { if ($("page-dashboard").classList.contains("active")) loadNetwork(); }, 5000);

/* ---------- settings ---------- */
$("set-save").onclick = async () => {
    const regHost = $("set-reg-host").value.trim();
    //empty port = 8010, the placeholder shown in the field
    const regPort = parseInt($("set-reg-port").value, 10) || 8010;
    const override = regHost ? `${$("set-reg-scheme").value}://${regHost}:${regPort}` : "";
    //one name field for the unit: it sets the node label and the device label
    //(two separate nmos annotations - controllers may still change either one)
    const updates = {
        "device.label": $("set-label").value,
        "node.label": $("set-label").value,
        "network.interface_primary": $("set-if1").value,
        "network.interface_secondary": $("set-if2").value,
        "receiver.playout_delay_ms": parseInt($("set-delay").value, 10),
        ...(status.sap ? {"sap.announce": $("set-sap-announce").checked,
                          "sap.listen": $("set-sap-listen").checked} : {}),
        "nmos.registry_override": override,
        "nmos.http_port": parseInt($("set-nmos-port").value, 10) || 8080
    };
    //these settings only take full effect after a service restart - do it
    const RESTART_KEYS = ["network.interface_primary", "network.interface_secondary",
                          "nmos.registry_override", "nmos.http_port"];
    const before = config;
    const get = key => key.split(".").reduce((o, k) => (o || {})[k], before);
    const needsRestart = RESTART_KEYS.some(k => String(get(k) ?? "") !== String(updates[k] ?? ""));
    //only what changed: an unchanged interface must not restart ptp and the
    //senders, an unchanged playout delay must not restart the receivers
    for (const key of Object.keys(updates)) {
        if (String(get(key) ?? "") === String(updates[key] ?? "")) delete updates[key];
    }
    await setConfig(updates);
    if (needsRestart) {
        $("set-save-info").textContent = "restarting service…";
        await api("/api/action/daemon-restart", "POST", {}).catch(() => {});
        //the service goes down and comes back as a new process: reload when
        //it answers again (or after 30 s, whatever happened)
        const started = Date.now();
        let wentDown = false;
        const waitForService = () => {
            const again = () => setTimeout(waitForService, 500);
            if (Date.now() - started > 30000) { location.reload(); return; }
            fetch("/api/status", {cache: "no-store"}).then(r => {
                if (!r.ok) throw 0;
                //still the old instance while it winds down (a few seconds)
                if (wentDown || Date.now() - started > 10000) location.reload(); else again();
            }).catch(() => { wentDown = true; again(); });
        };
        setTimeout(waitForService, 1000);
    } else {
        $("set-save-info").textContent = "applied";
        setTimeout(() => { $("set-save-info").textContent = ""; }, 3000);
    }
};
$("ptp-domain").onchange = () => setConfig({"ptp.domain": parseInt($("ptp-domain").value, 10)});
$("ptp-domain-auto").onchange = () => setConfig({"ptp.domain_auto": $("ptp-domain-auto").checked});
$("set-system-api").onchange = () => setConfig({"nmos.use_system_api": $("set-system-api").checked});

/* interface dropdowns from the live interface list */
async function loadInterfaceOptions() {
    let ifs = [];
    try { ifs = (await api("/api/action/list-interfaces", "POST", {})).interfaces || []; }
    catch (e) { /* keep empty - options are added from config below */ }
    const fill = (el, current, allowOff) => {
        if (!el) return;
        let html = allowOff ? `<option value="">off</option>` : "";
        let seen = false;
        for (const f of ifs) {
            if (f.name === current) seen = true;
            html += `<option value="${f.name}">${f.name}${f.ip ? " · " + f.ip : ""}</option>`;
        }
        if (current && !seen) html += `<option value="${current}">${current} (not present)</option>`;
        el.innerHTML = html;
        el.value = current || "";
    };
    fill($("set-if1"), (config.network || {}).interface_primary || "en0", false);
    fill($("set-if2"), (config.network || {}).interface_secondary || "", true);
}

async function loadConfig() {
    config = await api("/api/config");
    const txc2 = txCfgOf(config);
    $("tx-label").value = txc2.label || "";
    $("tx-leg1").checked = txc2.leg1_enabled !== false;
    $("tx-leg2").checked = txc2.leg2_enabled !== false;
    $("tx-mc1").value = txc2.multicast_primary || "";
    $("tx-mc2").value = txc2.multicast_secondary || "";
    $("tx-port").value = txc2.port || 5004;
    $("rx-gain").value = config.receiver.gain_db;
    $("rx-gain-val").textContent = config.receiver.gain_db + " dB";
    $("set-label").value = config.device.label;
    loadInterfaceOptions();
    $("set-delay").value = config.receiver.playout_delay_ms;
    $("set-sap-announce").checked = (config.sap || {}).announce !== false;
    $("set-sap-listen").checked = (config.sap || {}).listen !== false;
    {
        const m = /^(https?):\/\/([^:\/]+)(?::(\d+))?/.exec(config.nmos.registry_override || "");
        $("set-reg-scheme").value = m ? m[1] : "http";
        $("set-reg-host").value = m ? m[2] : (config.nmos.registry_override || "");
        $("set-reg-port").value = m && m[3] ? m[3] : "";
        $("set-nmos-port").value = config.nmos.http_port || 8080;
    }
    $("ptp-domain").value = config.ptp.domain;
    $("ptp-domain-auto").checked = config.ptp.domain_auto !== false;
    $("set-system-api").checked = config.nmos.use_system_api !== false;
    $("set-version").textContent = "AES67eleven " + (status.version || "");
}

/* ---------- player page ---------- */
function fmtTime(s) {
    if (!s && s !== 0) return "–";
    s = Math.max(0, Math.round(s));
    return Math.floor(s / 60) + ":" + String(s % 60).padStart(2, "0");
}

function loadPlayerFiles() {
    api("/api/files").then(files => {
        document.querySelectorAll(".pl-filesel").forEach(sel => {
            const keep = sel.value;
            sel.innerHTML = `<option value="">– file –</option>` +
                files.map(f => `<option>${f}</option>`).join("");
            if (files.includes(keep)) sel.value = keep;
        });
    }).catch(() => {});
}

/* a patch from before the pair selector (or set through the api) that is not
   one of the fixed pairs stays visible as an extra entry until it is changed */
function syncPair(el, left, right) {
    const off = left < 0 || right < 0;
    const isPair = left % 2 === 0 && right === left + 1;
    const custom = el.querySelector("option[data-custom]");
    if (off || isPair) {
        if (custom) custom.remove();
        el.value = off ? "-1" : String(left);
        return;
    }
    const label = (left + 1) + " / " + (right + 1);
    const opt = custom || el.insertBefore(document.createElement("option"), el.firstChild);
    opt.dataset.custom = "1";
    opt.value = "custom";
    opt.textContent = label;
    el.value = "custom";
}

function renderPlayers() {
    const decks = status.players || [];
    const host = $("pl-decks");
    if (!host || !decks.length) return;

    if (!host.dataset.built) {
        host.dataset.built = "1";
        //stereo pairs 1+2, 3+4 ... - the value is the left channel (0-based)
        const pairOpts = `<option value="-1">Off</option>` + Array.from({length: 32}, (_, i) =>
            `<option value="${i * 2}">${i * 2 + 1} + ${i * 2 + 2}</option>`).join("");
        host.innerHTML = decks.map((d, n) => `
            <div class="card wide pl-deck" id="pl-${n}">
                <h2>Player ${n + 1} <span class="sub pl-file"></span></h2>
                <div class="row">
                    <select class="pl-filesel" title="Selecting a file loads it right away"></select>
                    <button class="btn primary pl-play">Play</button>
                    <button class="btn pl-stop">Stop</button>
                    <label class="inline"><input type="checkbox" class="pl-loop"> Loop</label>
                    <label class="inline" title="Load and play this file automatically when the service starts"><input type="checkbox" class="pl-auto"> Auto-play</label>
                    <label class="inline">Gain <input class="pl-gain" size="4"> dB</label>
                    <label class="inline" title="Device channel pair the player mixes onto (left + right). Off: the player only reaches senders it is routed to through IS-08.">Channels <select class="pl-pair">${pairOpts}</select></label>
                </div>
                <div class="pl-progress"><div class="pl-fill"></div></div>
                <div class="sub pl-time">–</div>
            </div>`).join("");

        decks.forEach((d, n) => {
            const card = $("pl-" + n);
            const deckStatus = () => (status.players || [])[n] || {};
            card.querySelector(".pl-filesel").onchange = async e => {
                const file = e.target.value;
                if (!file) return;
                await api("/api/action/player-load", "POST", {player: n, file}).catch(alert);
            };
            card.querySelector(".pl-play").onclick = () =>
                api("/api/action/player-ctrl", "POST",
                    {player: n, command: deckStatus().playing ? "pause" : "play"}).catch(alert);
            card.querySelector(".pl-stop").onclick = () =>
                api("/api/action/player-ctrl", "POST", {player: n, command: "stop"}).catch(alert);
            card.querySelector(".pl-loop").onchange = e =>
                api("/api/action/player-set", "POST", {player: n, loop: e.target.checked});
            card.querySelector(".pl-auto").onchange = e =>
                api("/api/action/player-set", "POST", {player: n, autostart: e.target.checked});
            card.querySelector(".pl-gain").onchange = e =>
                api("/api/action/player-set", "POST", {player: n, gain_db: parseFloat(e.target.value) || 0});
            card.querySelector(".pl-pair").onchange = e => {
                const left = parseInt(e.target.value, 10);
                if (isNaN(left)) return;
                api("/api/action/player-set", "POST",
                    {player: n, ch_left: left, ch_right: left < 0 ? -1 : left + 1});
            };
            card.querySelector(".pl-progress").onclick = e => {
                const d = deckStatus();
                if (!d.duration_s) return;
                const rect = e.currentTarget.getBoundingClientRect();
                const frac = (e.clientX - rect.left) / rect.width;
                api("/api/action/player-seek", "POST", {player: n, seconds: frac * d.duration_s});
            };
        });
        loadPlayerFiles();
    }

    decks.forEach((d, n) => {
        const card = $("pl-" + n);
        if (!card) return;
        card.querySelector(".pl-file").textContent = d.file || "no file loaded";
        card.querySelector(".pl-play").textContent = d.playing ? "Pause" : "Play";
        const frac = d.duration_s ? d.position_s / d.duration_s : 0;
        card.querySelector(".pl-fill").style.width = (frac * 100).toFixed(1) + "%";
        card.querySelector(".pl-time").textContent =
            d.file ? fmtTime(d.position_s) + " / " + fmtTime(d.duration_s) : "–";
        const SYNC = [[".pl-filesel", el => { if (d.file && [...el.options].some(o => o.value === d.file)) el.value = d.file; }],
                      [".pl-loop", el => { el.checked = !!d.loop; }],
                      [".pl-auto", el => { el.checked = !!d.autostart; }],
                      [".pl-gain", el => { el.value = d.gain_db; }],
                      [".pl-pair", el => syncPair(el, d.ch_left, d.ch_right)]];
        for (const [cls, apply] of SYNC) {
            const el = card.querySelector(cls);
            if (document.activeElement !== el) apply(el);
        }
    });
}

$("pl-upload").onchange = async e => {
    const file = e.target.files[0];
    if (!file) return;
    $("pl-upload-info").textContent = "uploading…";
    try {
        const r = await fetch("/api/files/" + encodeURIComponent(file.name),
                              {method: "PUT", body: file});
        const answer = r.ok ? null : await r.json().catch(() => null);
        $("pl-upload-info").textContent = r.ok ? "uploaded " + file.name
            : "upload failed" + (answer && answer.error ? ": " + answer.error : "");
    } catch (err) {
        $("pl-upload-info").textContent = "upload failed";
    }
    e.target.value = "";
    loadPlayerFiles();
};


/* ---------- nmos tags (IS-13) ----------
   every nmos resource owns its tags. the editors patch through the annotation
   api: it merges per tag name (null removes one), persists the result and
   updates the registry - without touching the stream */
const annotationBase = () =>
    `http://${location.hostname}:${(status.nmos || {}).port || 8081}/x-nmos/annotation/v1.0/node`;
const userTags = tags => (tags && typeof tags === "object" && !Array.isArray(tags)) ? tags : {};
const tagValues = values => Array.isArray(values) ? values.map(String) : [];
const parseTagValues = text => text.split(",").map(v => v.trim()).filter(Boolean);

/* the unit as a whole: node and device get the same tags, like the label */
let deviceIdCache = null;
async function deviceTagPaths() {
    if (!deviceIdCache) {
        const list = await fetch(annotationBase() + "/devices").then(r => r.json());
        deviceIdCache = String(list[0] || "").replace(/\/$/, "");
    }
    return ["self", "devices/" + deviceIdCache];
}

async function patchTags(paths, tags) {
    for (const path of await paths()) {
        const r = await fetch(`${annotationBase()}/${path}`, {
            method: "PATCH", headers: {"Content-Type": "application/json"},
            body: JSON.stringify({tags})
        });
        if (!r.ok) {
            const answer = await r.json().catch(() => null);
            throw new Error((answer && answer.error) || `rejected (${r.status})`);
        }
    }
}

/* key: which resource the editor shows, paths: () => annotation paths to patch */
function renderTagEditor(host, key, tags, paths) {
    if (!host) return;
    tags = userTags(tags);
    const fp = key + JSON.stringify(tags);
    if (host.dataset.fp === fp) return;
    //never rebuild under the cursor (a controller may change tags meanwhile)
    if (host.dataset.fp && host.contains(document.activeElement)) return;
    host.dataset.fp = fp;

    host.innerHTML = Object.keys(tags).map(name => {
        const values = tagValues(tags[name]);
        //a comma inside a value cannot be written as a comma separated list
        const fixed = values.some(v => v.includes(","));
        return `<div class="tg-row" data-name="${esc(name)}">
            <input class="tg-name" value="${esc(name)}" spellcheck="false" title="Tag name">
            <input class="tg-values" value="${esc(values.join(", "))}" spellcheck="false" ${fixed
                ? `readonly title="A value contains a comma - change it through IS-13"`
                : `title="Values, comma separated"`}>
            <button class="btn sm tg-del" title="Remove this tag">✕</button>
        </div>`;
    }).join("") + `
        <div class="tg-row tg-new">
            <input class="tg-name" placeholder="New tag" spellcheck="false">
            <input class="tg-values" placeholder="Values, comma separated" spellcheck="false">
            <button class="btn sm tg-add">Add</button>
        </div>
        <div class="sub tg-info"></div>`;

    const info = host.querySelector(".tg-info");
    const say = text => { info.textContent = text; info.classList.toggle("bad", !!text); };
    let busy = false;
    const commit = async (patch, focusNew) => {
        if (busy) return false;
        busy = true;
        say("");
        try {
            await patchTags(paths, patch);
        } catch (e) {
            busy = false;
            say(e instanceof TypeError ? "NMOS annotation API not reachable" : e.message);
            return false;
        }
        //show the stored result right away instead of waiting for the next status push
        if (host.contains(document.activeElement)) document.activeElement.blur();
        host.dataset.fp = "";
        status = await api("/api/status").catch(() => status);
        render();
        if (focusNew) host.querySelector(".tg-new .tg-name").focus();
        return true;
    };

    host.querySelectorAll(".tg-row[data-name]").forEach(row => {
        const name = row.dataset.name;
        const nameEl = row.querySelector(".tg-name");
        const valuesEl = row.querySelector(".tg-values");
        const valuesBefore = valuesEl.value;
        nameEl.onchange = async () => {
            const renamed = nameEl.value.trim();
            if (!renamed || renamed === name) { nameEl.value = name; return; }
            if (renamed in tags) { nameEl.value = name; say(`tag ${renamed} exists already`); return; }
            if (!await commit({[name]: null, [renamed]: tagValues(tags[name])})) nameEl.value = name;
        };
        valuesEl.onchange = async () => {
            if (valuesEl.readOnly) return;
            if (!await commit({[name]: parseTagValues(valuesEl.value)})) valuesEl.value = valuesBefore;
        };
        row.querySelector(".tg-del").onclick = () => commit({[name]: null});
    });

    const newRow = host.querySelector(".tg-new");
    const newName = newRow.querySelector(".tg-name");
    const add = () => {
        const name = newName.value.trim();
        if (!name) { newName.focus(); return; }
        if (name in tags) { say(`tag ${name} exists already`); return; }
        commit({[name]: parseTagValues(newRow.querySelector(".tg-values").value)}, true);
    };
    newRow.querySelector(".tg-add").onclick = add;
    newRow.querySelectorAll("input").forEach(el => { el.onkeydown = e => { if (e.key === "Enter") add(); }; });
}

function renderTags() {
    const tx = selTxStatus(), rx = selRxStatus();
    if (tx.id) renderTagEditor($("tx-tags"), "senders/" + tx.id, streamCfg(STREAM_KINDS[0], selTx).tags, () => ["senders/" + tx.id]);
    if (rx.id) renderTagEditor($("rx-tags"), "receivers/" + rx.id, streamCfg(STREAM_KINDS[1], selRx).tags, () => ["receivers/" + rx.id]);
    renderTagEditor($("set-tags"), "device", ((status.config || {}).device || {}).tags, deviceTagPaths);
}

/* ---------- streams page: one tile per sender/receiver ---------- */
const STREAM_KINDS = [
    {type: "sender", key: "senders", host: "st-tx", tag: "TX", bank: "out64", page: "sender"},
    {type: "receiver", key: "receivers", host: "st-rx", tag: "RX", bank: "in64", page: "receiver"}
];
const streamCfg = (kind, index) => (((status.config || {})[kind.key]) || [])[index] || {};
const isContiguous = map => map.length > 0 && map.every((ch, i) => ch != null && ch < 64 && ch === map[0] + i);
const blockMap = (start, channels) => Array.from({length: channels}, (_, i) => start + i);

/* lowest start channel where a block of n channels is unused by streams of the same kind */
function firstFreeStart(list, channels) {
    const used = new Set();
    list.forEach(s => (s.channel_routes ? s.channel_routes.flat() : s.channel_map || []).forEach(ch => used.add(ch)));
    for (let start = 0; start + channels <= 64; start++) {
        if (blockMap(start, channels).every(ch => !used.has(ch))) return start;
    }
    return 0;
}

/* labels go through IS-13 (persists + updates the registry without restarting the stream).
   every nmos resource has its own label, so renaming a sender tile names its
   source and flow explicitly as well - the node does not derive one from another */
async function setStreamLabel(kind, s, label) {
    const patch = async (path, value) => {
        const r = await fetch(`${annotationBase()}/${path}`, {
            method: "PATCH", headers: {"Content-Type": "application/json"},
            body: JSON.stringify({label: value || null})
        });
        //the node refused the value (too long, ...): that is an answer, not an outage
        if (!r.ok) throw Object.assign(new Error("annotation patch rejected"), {rejected: true});
    };
    const withSuffix = suffix => label ? `${label} ${suffix}` : "";
    try {
        await patch(`${kind.key}/${s.id}`, label);
        if (kind.type === "sender") {
            if (s.source_id) await patch(`sources/${s.source_id}`, withSuffix("source"));
            if (s.flow_id) await patch(`flows/${s.flow_id}`, withSuffix("flow"));
        }
    } catch (e) {
        if (e.rejected) return;     //keep the previous label, the tile shows it again
        //annotation api unreachable from this browser: store through the config api
        const updates = {[`${kind.key}.${s.index}.label`]: label};
        if (kind.type === "sender") {
            updates[`${kind.key}.${s.index}.source_label`] = withSuffix("source");
            updates[`${kind.key}.${s.index}.flow_label`] = withSuffix("flow");
        }
        await setConfig(updates);
    }
}

function tileHtml(kind, s) {
    const chOpts = [1, 2, 3, 4, 5, 6, 7, 8].map(n => `<option value="${n}">${n}</option>`).join("");
    const speaker = kind.type === "receiver" && isSpeakerRx(s.index);
    const route = speaker
        ? `<div class="t-route">
                <label class="switch" title="Speakers on or off - the receiver stays connected"><input type="checkbox" class="t-spk"><span></span></label>
                <span class="t-range t-spk-text"></span>
           </div>`
        : `<div class="t-route">
                <label>${kind.type === "sender" ? "Channels" : "Max channels"}
                    <select class="t-ch">${chOpts}</select></label>
                <label>Start ch <input class="t-start" type="number" min="1" max="64"></label>
                <span class="t-range"></span>
            </div>`;
    const actions = kind.type === "sender"
        ? `<button class="btn sm go t-toggle">Start</button>`
        : `<button class="btn sm primary t-connect">Connect…</button>
           <button class="btn sm t-disc">Disconnect</button>`;
    return `
        <div class="tile ${kind.type}" data-tile="${s.index}">
            <div class="tile-head">
                <span class="tag ${kind.tag.toLowerCase()}">${kind.tag} ${s.index + 1}</span>
                <input class="t-label" placeholder="Label" spellcheck="false" maxlength="255">
                <span class="t-state"><i class="led"></i><span class="t-state-text"></span></span>
            </div>
            <div class="t-fmt"></div>
            <div class="t-addr"></div>
            <div class="t-tags"></div>
            ${route}
            <div class="bank small t-meters"></div>
            <div class="t-actions">
                ${actions}
                <button class="btn sm t-details">Details</button>
                <button class="btn sm t-del right" title="Remove this ${kind.type}">✕</button>
            </div>
        </div>`;
}

function wireTiles(kind, host) {
    const current = index => (status[kind.key] || [])[index] || {};
    const remap = async (index, start, channels) => {
        channels = Math.max(1, Math.min(8, channels));
        start = Math.max(0, Math.min(64 - channels, start));
        await api("/api/action/stream-map", "POST",
                  {type: kind.type, index, channel_map: blockMap(start, channels)}).catch(alert);
    };
    host.querySelectorAll("[data-tile]").forEach(tile => {
        const index = +tile.dataset.tile;
        const map = () => current(index).channel_map || [0];
        const start = () => { const first = map()[0]; return first != null && first < 64 ? first : 0; };
        tile.querySelector(".t-label").onchange = e => setStreamLabel(kind, current(index), e.target.value.trim());
        const spk = tile.querySelector(".t-spk");
        if (spk) {
            spk.onchange = () => setConfig({[`receivers.${index}.speaker_on`]: spk.checked});
        } else {
            tile.querySelector(".t-ch").onchange = e => remap(index, start(), +e.target.value);
            tile.querySelector(".t-start").onchange = e => remap(index, (parseInt(e.target.value, 10) || 1) - 1, map().length);
        }
        tile.querySelector(".t-details").onclick = () => {
            if (kind.type === "sender") { selTx = index; } else { selRx = index; }
            loadConfig();
            showPage(kind.page);
            render();
        };
        const toggle = tile.querySelector(".t-toggle");
        if (toggle) toggle.onclick = () =>
            setConfig({[`senders.${index}.enabled`]: !current(index).running});
        const connect = tile.querySelector(".t-connect");
        if (connect) connect.onclick = () => { selRx = index; loadConfig(); showPage("receiver"); render(); };
        const disc = tile.querySelector(".t-disc");
        if (disc) disc.onclick = () => api("/api/action/receiver-disconnect", "POST", {stream: index}).catch(alert);
        const del = tile.querySelector(".t-del");
        del.onclick = async () => {
            if (del.dataset.armed !== "1") {
                del.dataset.armed = "1";
                del.textContent = "Remove?";
                del.classList.add("danger");
                setTimeout(() => { del.dataset.armed = "0"; del.textContent = "✕"; del.classList.remove("danger"); }, 4000);
                return;
            }
            await api("/api/action/stream-remove", "POST", {type: kind.type, index}).catch(alert);
        };
    });
    const addSpeaker = host.querySelector("[data-add-speaker]");
    if (addSpeaker) addSpeaker.onclick = () =>
        api("/api/action/stream-add", "POST", {type: "receiver", speaker: true}).catch(alert);
    host.querySelector("[data-add]").onclick = async () => {
        const list = status[kind.key] || [];
        await api("/api/action/stream-add", "POST",
                  {type: kind.type, channels: 2, channel_offset: firstFreeStart(list, 2)}).catch(alert);
    };
}

function updateTile(kind, tile, s) {
    if (!tile) return;
    const cfg = streamCfg(kind, s.index);
    const map = s.channel_map || [];
    const setIfIdle = (el, value) => { if (document.activeElement !== el && el.value != value) el.value = value; };
    setIfIdle(tile.querySelector(".t-label"), cfg.label || "");
    const spk = tile.querySelector(".t-spk");
    if (spk) {
        const on = cfg.speaker_on !== false;
        const out = status.speaker || {};
        if (document.activeElement !== spk) spk.checked = on;
        tile.querySelector(".t-spk-text").textContent = !on ? "Speakers off"
            : out.running ? `→ ${out.device_name || "speakers"}`
            : s.running ? "→ speakers not available" : "→ this Mac's speakers";
    } else {
        setIfIdle(tile.querySelector(".t-ch"), map.length || 1);
        setIfIdle(tile.querySelector(".t-start"), (map[0] != null && map[0] < 64 ? map[0] : 0) + 1);
        //a receiver channel can land on several device channels (IS-08)
        const fanned = (s.channel_routes || []).some(r => r.length > 1);
        tile.querySelector(".t-range").textContent = !map.length ? "" :
            isContiguous(map) && !fanned ? `→ device ch ${map[0] + 1}–${map[map.length - 1] + 1}` : "→ custom map";
    }

    let cls = "off", text, fmt, addr;
    const legs = (s.legs || []).filter(l => l.multicast).map(l => `${l.multicast}:${l.port}`).join(" · ");
    if (kind.type === "sender") {
        text = s.running ? (s.waiting_for_ptp ? "Waiting for PTP" : "On air") : "Stopped";
        cls = s.running ? (s.waiting_for_ptp ? "warn" : "ok") : "off";
        fmt = `L${s.bits || cfg.bits || 24} / 48 kHz / ${map.length} ch`;
        addr = legs || `${cfg.multicast_primary || "–"}:${cfg.port || 5004}`;
        const toggle = tile.querySelector(".t-toggle");
        toggle.textContent = s.running ? "Stop" : "Start";
        toggle.classList.toggle("go", !s.running);
    } else {
        text = s.receiving ? "Receiving" : (s.running ? "No signal" : "Idle");
        cls = s.receiving ? "ok" : (s.running ? "warn" : "off");
        fmt = s.running ? `L${s.bits || 24} / 48 kHz / ${s.channels || "?"} ch` : "not connected";
        if (spk) tile.querySelector(".tag").textContent = `${kind.tag} ${s.index + 1} · Speaker`;
        addr = s.running ? [s.session_name, legs].filter(Boolean).join(" · ") : "";
        //one primary action at a time - four buttons do not fit a tile
        tile.querySelector(".t-disc").style.display = s.running ? "" : "none";
        tile.querySelector(".t-connect").style.display = s.running ? "none" : "";
    }
    const state = tile.querySelector(".t-state");
    state.className = "t-state " + cls;
    state.querySelector(".t-state-text").textContent = text;
    tile.querySelector(".t-fmt").textContent = fmt;
    const addrEl = tile.querySelector(".t-addr");
    addrEl.textContent = addr;
    addrEl.title = addr;

    const tagsEl = tile.querySelector(".t-tags");
    const tagsHtml = Object.entries(userTags(cfg.tags)).map(([name, values]) =>
        `<span class="chip" title="${esc(name)}"><b>${esc(name.replace(/^urn:x-nmos:tag:/, ""))}</b> ${
            esc(tagValues(values).join(", "))}</span>`).join("");
    if (tagsEl.dataset.html !== tagsHtml) { tagsEl.dataset.html = tagsHtml; tagsEl.innerHTML = tagsHtml; }
}

function renderStreams() {
    for (const kind of STREAM_KINDS) {
        const host = $(kind.host);
        if (!host) continue;
        const list = status[kind.key] || [];
        //one receiver may play on this machine's speakers (not on the gateway)
        const speakers = kind.type === "receiver" ? list.map(s => isSpeakerRx(s.index)) : [];
        const canAddSpeaker = kind.type === "receiver" && (status.speaker || {}).available === true && !speakers.includes(true);
        const fp = JSON.stringify([list.map(s => s.id), speakers, canAddSpeaker]);
        if (host.dataset.fp !== fp) {
            host.dataset.fp = fp;
            host.innerHTML = list.map(s => tileHtml(kind, s)).join("") +
                `<div class="tile add" data-add="${kind.type}"><span class="plus">+</span>Add ${kind.type}</div>` +
                (canAddSpeaker ? `<div class="tile add" data-add-speaker title="A receiver that plays on this Mac's speakers instead of the device channels"><span class="plus">+</span>Add speaker receiver</div>` : "");
            wireTiles(kind, host);
        }
        list.forEach(s => updateTile(kind, host.querySelector(`[data-tile="${s.index}"]`), s));
        const count = $(kind.host + "-count");
        if (count) count.textContent = list.length;
    }
    /* titles of the detail pages */
    const title = (el, kind, sel) => {
        if (!el) return;
        const label = streamCfg(kind, sel).label;
        el.textContent = `${kind.tag} ${sel + 1}` + (label ? ` · ${label}` : "");
    };
    title($("tx-title"), STREAM_KINDS[0], selTx);
    title($("rx-title"), STREAM_KINDS[1], selRx);
}

function updateTileMeters(m) {
    for (const kind of STREAM_KINDS) {
        const host = $(kind.host);
        if (!host || !host.offsetParent) continue;      //page hidden - skip the 20 Hz work
        (status[kind.key] || []).forEach(s => {
            const tile = host.querySelector(`[data-tile="${s.index}"]`);
            if (!tile) return;
            if (kind.type === "receiver" && isSpeakerRx(s.index)) updateSpeakerBank(tile.querySelector(".t-meters"), (m.rx_all || [])[s.index]);
            else updateStreamBank(tile.querySelector(".t-meters"), s, m[kind.bank] || []);
        });
    }
}

document.querySelectorAll("[data-back]").forEach(btn => { btn.onclick = () => showPage("streams"); });

loadConfig();
loadNetwork();
connectWs();
