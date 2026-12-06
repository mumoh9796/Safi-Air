// CO Monitor dashboard - polls the REST API (same origin) and renders tiles, charts, stats, alerts.
const API = "";                // same server that hosts this page
const $ = (id) => document.getElementById(id);
let device = null, hours = 24, coChart, envChart, patChart;

const css = (v) => getComputedStyle(document.documentElement).getPropertyValue(v).trim();
const fmt = (v, d = 1) => (v === null || v === undefined || Number.isNaN(v) ? "--" : Number(v).toFixed(d));
const tlabel = (ts) => new Date(ts * 1000).toLocaleString([], hours > 24
  ? { month: "short", day: "numeric", hour: "2-digit", minute: "2-digit" }
  : { hour: "2-digit", minute: "2-digit", second: hours <= 1 ? "2-digit" : undefined });
const ago = (ts) => { const s = Math.round(Date.now() / 1000 - ts); return s < 60 ? `${s}s ago` : s < 3600 ? `${Math.round(s / 60)} min ago` : `${Math.round(s / 3600)} h ago`; };

async function get(path) {
  const r = await fetch(API + path);
  if (!r.ok) throw new Error(`${r.status} ${path}`);
  return r.json();
}

function makeCharts() {
  const grid = css("--border"), text = css("--muted");
  const common = {
    responsive: true, maintainAspectRatio: false, animation: false, interaction: { mode: "index", intersect: false },
    plugins: { legend: { labels: { color: text, boxWidth: 12 } } },
    scales: { x: { ticks: { color: text, maxTicksLimit: 8 }, grid: { color: grid } } },
  };
  coChart = new Chart($("coChart"), {
    type: "line",
    data: { labels: [], datasets: [
      { label: "CO (ppm)", data: [], borderColor: css("--accent"), backgroundColor: css("--accent") + "22", fill: true, pointRadius: 0, tension: .25 },
      { label: "Warning 35", data: [], borderColor: css("--warn"), borderDash: [6, 4], pointRadius: 0, borderWidth: 1.5 },
      { label: "Danger 100", data: [], borderColor: css("--danger"), borderDash: [6, 4], pointRadius: 0, borderWidth: 1.5 },
    ] },
    options: { ...common, scales: { ...common.scales, y: { beginAtZero: true, ticks: { color: text }, grid: { color: grid }, title: { display: true, text: "ppm", color: text } } } },
  });
  envChart = new Chart($("envChart"), {
    type: "line",
    data: { labels: [], datasets: [
      { label: "Temperature (°C)", data: [], borderColor: css("--danger"), pointRadius: 0, tension: .25, yAxisID: "y" },
      { label: "Humidity (%RH)", data: [], borderColor: css("--accent"), pointRadius: 0, tension: .25, yAxisID: "y1" },
    ] },
    options: { ...common, scales: { ...common.scales,
      y: { position: "left", ticks: { color: text }, grid: { color: grid }, title: { display: true, text: "°C", color: text } },
      y1: { position: "right", min: 0, max: 100, ticks: { color: text }, grid: { drawOnChartArea: false }, title: { display: true, text: "%RH", color: text } } } },
  });
}

function makePatChart() {
  const grid = css("--border"), text = css("--muted");
  patChart = new Chart($("patChart"), {
    data: { labels: [...Array(24).keys()].map((h) => String(h).padStart(2, "0")), datasets: [
      { type: "bar", label: "Times CO was high (days)", data: [], backgroundColor: [], yAxisID: "y", order: 2 },
      { type: "line", label: "Average CO (ppm)", data: [], borderColor: css("--accent"), pointRadius: 2, tension: .3, yAxisID: "y1", order: 1 },
    ] },
    options: { responsive: true, maintainAspectRatio: false, animation: false, interaction: { mode: "index", intersect: false },
      plugins: { legend: { labels: { color: text, boxWidth: 12 } },
        tooltip: { callbacks: { title: (it) => `${it[0].label}:00 – ${it[0].label}:59` } } },
      scales: {
        x: { ticks: { color: text }, grid: { display: false }, title: { display: true, text: "Hour of day (local time)", color: text } },
        y: { beginAtZero: true, ticks: { color: text, precision: 0 }, grid: { color: grid }, title: { display: true, text: "times high (days)", color: text } },
        y1: { position: "right", beginAtZero: true, ticks: { color: text }, grid: { drawOnChartArea: false }, title: { display: true, text: "ppm", color: text } } } },
  });
}

async function refreshPatterns() {
  if (!device) return;
  const days = Math.max(7, Math.ceil(hours / 24));
  const p = await get(`/api/patterns?device_id=${encodeURIComponent(device)}&days=${days}`);
  $("pat-summary").textContent = p.summary;
  if (p.status === "insufficient_data") { $("pat-meta").textContent = ""; return; }
  $("pat-meta").textContent = `last ${p.days_covered} day(s) · "high" = CO ≥ ${p.threshold_ppm} ppm (background ${p.baseline_median_ppm} ppm)` +
    (p.status === "low_confidence" ? " · low confidence: less than 2 days of data" : "");
  const w = p.peak_window, inWin = (h) => w && ((h - w.start_hour + 24) % 24) < 3;
  patChart.data.datasets[0].data = p.hourly_profile.map((x) => x.times_high);
  patChart.data.datasets[0].backgroundColor = p.hourly_profile.map((x) => inWin(x.hour) ? css("--danger") : css("--warn") + "99");
  patChart.data.datasets[1].data = p.hourly_profile.map((x) => x.co_avg);
  patChart.update();
  $("pat-top").innerHTML = p.top_hours.map((t) => `<tr><td>${t.label}</td><td>${t.times_high}</td><td>${t.times_alarm}</td>
    <td>${fmt(t.co_avg)} ppm</td><td>${fmt(t.co_max)} ppm</td><td>${t.probability == null ? "--" : Math.round(t.probability * 100) + "%"}</td></tr>`).join("");
  const n = p.next_peak;
  $("pat-next").innerHTML = `
    <dt>Peak window</dt><dd>${w ? `${w.start} – ${w.end}` : "--"}</dd>
    <dt>Next expected peak</dt><dd>${n.label} (in ${n.in_hours} h)</dd>
    <dt>Chance of high CO then</dt><dd>${Math.round((n.episode_probability || 0) * 100)}%</dd>
    <dt>Expected CO then</dt><dd>${fmt(n.expected_co)} ppm</dd>
    <dt>Episodes analysed</dt><dd>${p.episodes_total} (${p.alarm_episodes_total} reached alarm level)</dd>
    <dt>Busiest weekday</dt><dd>${Object.entries(p.episodes_by_weekday).sort((a, b) => b[1] - a[1])[0].join(" · ")} episodes</dd>`;
}

async function loadDevices() {
  const list = await get("/api/devices");
  const sel = $("device");
  const prev = sel.value;
  sel.innerHTML = list.map((d) => `<option value="${d.device_id}">${d.device_id}</option>`).join("") || "<option value=''>no devices yet</option>";
  if (prev && list.some((d) => d.device_id === prev)) sel.value = prev;
  device = sel.value || null;
  return list;
}

async function refreshLatest() {
  const list = await loadDevices();
  if (!device) return;
  const d = list.find((x) => x.device_id === device) || {};
  const r = await get(`/api/readings/latest?device_id=${encodeURIComponent(device)}`);
  // show the stricter of the device's level and the cloud thresholds
  const rank = { normal: 0, warning: 1, danger: 2 };
  const cloudLvl = r.co_ppm >= 100 ? "danger" : r.co_ppm >= 35 || r.temp_c >= 50 ? "warning" : "normal";
  const lvl = rank[cloudLvl] > rank[r.level || "normal"] ? cloudLvl : (r.level || "normal");
  $("co").textContent = fmt(r.co_ppm, 1);
  const faultMsg = { no_signal: "MQ-7 NOT CONNECTED · check AO/VCC wiring", adc_saturated: "MQ-7 OVER RANGE · treated as danger" }[r.sensor_fault];
  $("co-level").innerHTML = faultMsg
    ? `<span class="pill ${r.sensor_fault === "adc_saturated" ? "danger" : "warning"}">${faultMsg}</span>`
    : `<span class="pill ${lvl}">${lvl.toUpperCase()}</span>${r.heat_alert ? ' <span class="pill warning">HEAT</span>' : ""}`;
  $("tile-co").className = "tile " + lvl;
  $("temp").textContent = fmt(r.temp_c);
  $("hum").textContent = fmt(r.humidity);
  $("hi").textContent = `heat index ${fmt(r.heat_index)} °C`;
  $("dht").textContent = r.dht_ok ? "DHT22 OK" : "DHT22 read error";
  $("status").textContent = (d.status || "unknown").toUpperCase();
  $("lastseen").textContent = d.last_seen ? `last data ${ago(d.last_seen)}` : "";
  $("link").textContent = `via ${r.via || "?"} · RSSI ${r.rssi ?? "--"} dBm`;

  const b = $("banner");
  if (lvl === "danger") { b.className = "banner danger"; b.textContent = `DANGER: CO at ${fmt(r.co_ppm, 0)} ppm. Ventilate and leave the area now.`; }
  else if (lvl === "warning") { b.className = "banner warning"; b.textContent = r.heat_alert && (r.co_ppm ?? 0) < 35 ? `Warning: rapid temperature rise (${fmt(r.temp_c)} °C). Possible fire.` : `Warning: elevated CO (${fmt(r.co_ppm, 0)} ppm). Open windows and find the source.`; }
  else b.className = "banner hidden";
}

async function refreshHistory() {
  if (!device) return;
  const q = `device_id=${encodeURIComponent(device)}&hours=${hours}`;
  const [rows, st, al] = await Promise.all([get(`/api/readings?${q}`), get(`/api/stats?${q}`), get(`/api/alerts?device_id=${encodeURIComponent(device)}&limit=30`)]);

  const labels = rows.map((r) => tlabel(r.ts));
  coChart.data.labels = labels;
  coChart.data.datasets[0].data = rows.map((r) => r.co_ppm);
  coChart.data.datasets[1].data = rows.map(() => 35);
  coChart.data.datasets[2].data = rows.map(() => 100);
  coChart.update();
  envChart.data.labels = labels;
  envChart.data.datasets[0].data = rows.map((r) => r.temp_c);
  envChart.data.datasets[1].data = rows.map((r) => r.humidity);
  envChart.update();

  $("stats-range").textContent = `last ${hours} h`;
  const lv = st.seconds_in_level || {};
  const mins = (s) => `${Math.round((s || 0) / 60)} min`;
  $("stats").innerHTML = st.count ? `
    <dt>Readings</dt><dd>${st.count}</dd>
    <dt>CO avg / max</dt><dd>${st.co_avg} / ${st.co_max} ppm</dd>
    <dt>8-h TWA exposure</dt><dd>${st.co_twa_8h} ppm (${st.twa_status})</dd>
    <dt>CO trend</dt><dd>${st.co_trend_ppm_per_h > 0 ? "+" : ""}${st.co_trend_ppm_per_h} ppm/h</dd>
    <dt>Anomalies (z&gt;3)</dt><dd>${st.anomalies}</dd>
    <dt>Time in warning / danger</dt><dd>${mins(lv.warning)} / ${mins(lv.danger)}</dd>
    <dt>Temp avg / max</dt><dd>${st.temp_avg ?? "--"} / ${st.temp_max ?? "--"} °C</dd>
    <dt>Humidity avg</dt><dd>${st.humidity_avg ?? "--"} %RH</dd>` : "<dt>No data</dt><dd>in this range</dd>";

  const via = st.delivered_via || {};
  const total = Object.values(via).reduce((a, b) => a + b, 0) || 1;
  const pct = (k) => `${via[k] || 0} (${Math.round(100 * (via[k] || 0) / total)}%)`;
  $("health").innerHTML = st.count ? `
    <dt>Via MQTT</dt><dd>${pct("mqtt")}</dd>
    <dt>Via HTTP fallback</dt><dd>${pct("http")}</dd>
    <dt>Recovered from flash buffer</dt><dd>${pct("buffer")}</dd>
    <dt>Gaps &gt; 30 s</dt><dd>${st.gaps_over_30s}</dd>
    <dt>DHT22 failure rate</dt><dd>${(st.dht_failure_rate * 100).toFixed(1)} %</dd>
    <dt>Wi-Fi RSSI</dt><dd>${st.last_rssi ?? "--"} dBm</dd>
    <dt>Free heap</dt><dd>${st.last_heap_free ? Math.round(st.last_heap_free / 1024) + " KB" : "--"}</dd>` : "";

  $("alerts").innerHTML = al.map((a) => `<tr>
    <td>${new Date(a.ts * 1000).toLocaleString()}</td>
    <td><span class="pill ${a.level}">${a.level}</span></td>
    <td>${a.prev_level || ""}</td><td>${fmt(a.co_ppm)} ppm</td><td>${fmt(a.temp_c)} °C</td>
    <td>${a.reason || ""}</td><td>${a.source}</td>
    <td>${a.acknowledged ? "✓ acked" : `<button data-ack="${a.id}">Ack</button>`}</td></tr>`).join("")
    || `<tr><td colspan="8">No alerts in the log.</td></tr>`;

  $("csv").href = `/api/export.csv?${q}`;
}

function apiKey() {
  let k = sessionStorage.getItem("apiKey");
  if (!k) { k = prompt("API key (same as API_KEY on the server):"); if (k) sessionStorage.setItem("apiKey", k); }
  return k;
}

async function post(path, body) {
  const k = apiKey(); if (!k) return null;
  const r = await fetch(API + path, { method: "POST", headers: { "Content-Type": "application/json", "X-API-Key": k }, body: body ? JSON.stringify(body) : undefined });
  if (r.status === 401) sessionStorage.removeItem("apiKey");
  return r;
}

document.addEventListener("click", async (e) => {
  const cmd = e.target.dataset.cmd, ackId = e.target.dataset.ack;
  if (cmd && device) {
    const r = await post(`/api/devices/${encodeURIComponent(device)}/command`, { command: cmd });
    if (r) $("cmd-msg").textContent = r.ok ? `Sent "${cmd}" to ${device}.` : `Failed: ${(await r.json()).detail}`;
  }
  if (ackId) { const r = await post(`/api/alerts/${ackId}/ack`); if (r && r.ok) refreshHistory(); }
});
$("device").addEventListener("change", () => { device = $("device").value; refreshLatest(); refreshHistory(); refreshPatterns(); });
$("range").addEventListener("change", () => { hours = +$("range").value; refreshHistory(); });

async function tick(fn) { try { await fn(); } catch (err) { console.warn(err); } }
makeCharts();
makePatChart();
tick(refreshLatest).then(() => { tick(refreshHistory); tick(refreshPatterns); });
setInterval(() => tick(refreshLatest), 5000);
setInterval(() => tick(refreshHistory), 15000);
setInterval(() => tick(refreshPatterns), 60000);
